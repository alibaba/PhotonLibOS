/*
Copyright 2022 The Photon Authors

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

#pragma once

#include <thread>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <future>
#include <type_traits>
#include <memory>
#include <condition_variable>
#include <system_error>

#include <photon/photon.h>
#include <photon/thread/thread11.h>
#include <photon/thread/thread-local.h>
#include <photon/thread/future.h>

namespace photon_std {

using cv_status = ::std::cv_status;
using defer_lock_t = ::std::defer_lock_t;
using try_to_lock_t = ::std::try_to_lock_t;
using adopt_lock_t = ::std::adopt_lock_t;
using ::std::adopt_lock;
using ::std::defer_lock;
using ::std::try_to_lock;
using ::std::shared_lock;
using ::std::lock;
using ::std::try_lock;
using ::std::future_status;
using ::std::future_error;
using ::std::future_errc;
#if __cplusplus >= 201703L
using ::std::scoped_lock;
#endif

void __throw_system_error(int err_num, const char* msg);

template<typename Rep, typename Period>
inline uint64_t __duration_to_microseconds(const ::std::chrono::duration<Rep, Period>& d) {
    using namespace ::std::chrono;
    if (!(d > d.zero())) return 0;
    // Compare in floating point so a large duration cannot overflow while
    // converting to a common integral period. Round partial microseconds up.
    auto us = duration<long double, std::micro>(d).count();
    if (us >= duration_cast<microseconds>(hours(24 * 365 * 100)).count())
        return UINT64_MAX;
    auto whole = static_cast<uint64_t>(us);
    return whole + (us > whole);
}

namespace detail {
inline photon::Timeout after(uint64_t us) {
    // photon::now may predate work done since the last context switch.
    if (us && us != UINT64_MAX) photon::__update_now();
    return photon::Timeout(us);
}

template<class Clock, class Duration>
auto remaining(const std::chrono::time_point<Clock, Duration>& t) {
    auto now = Clock::now();
    using Delta = decltype(t - now);
    using Wide = std::chrono::duration<long double, typename Delta::period>;
    // Preserve small differences between nearby native clock ticks.
    if (std::is_same<Duration, typename Clock::duration>::value &&
        now.time_since_epoch().count() >= 0)
        return t <= now ? Wide::zero() : Wide(t - now);

    // Even a comparison can overflow when chrono converts a coarse
    // time_point::max() to finer ticks. Widen before that conversion.
    auto delta = Wide(t.time_since_epoch()) - Wide(now.time_since_epoch());
    return delta > Wide::zero() ? delta : Wide::zero();
}

template<class Rep, class Period>
std::chrono::steady_clock::time_point deadline(const std::chrono::duration<Rep, Period>& d) {
    using namespace std::chrono;
    auto now = steady_clock::now();
    auto us = __duration_to_microseconds(d);
    auto limit = steady_clock::time_point::max();
    if (us >= uint64_t(duration_cast<microseconds>(limit - now).count()))
        return limit;
    return now + duration_cast<steady_clock::duration>(microseconds(us));
}

// Retry only ordinary interruption. Preserve the original absolute deadline
// and let shutdown (EPERM) and other failures reach the caller.
template<class F>
inline int retry_eintr(photon::Timeout deadline, F wait) {
    for (;;) {
        int ret = wait(deadline);
        if (likely(ret == 0) || errno != EINTR) return ret;
        if (deadline.expiration() != UINT64_MAX &&
            photon::__update_now() >= deadline.expiration()) {
            errno = ETIMEDOUT;
            return -1;
        }
    }
}

inline void check_result(int ret) {
    if (unlikely(ret != 0))
        __throw_system_error(errno, "synchronization interrupted");
}

inline bool timed_result(int ret) {
    if (ret == 0) return true;
    if (errno != ETIMEDOUT) check_result(ret);
    return false;
}

template<class Mutex>
class basic_mutex : public Mutex {
    int acquire(photon::Timeout timeout) {
        return retry_eintr(timeout, [this](photon::Timeout deadline) {
            return Mutex::template lock_impl<true>(deadline);
        });
    }
public:
    // Keep the explicit Photon timeout overload and the integer success
    // result used by photon::locker. A failed blocking lock must throw.
    int lock(photon::Timeout timeout) { return Mutex::lock(timeout); }
    int lock() {
        check_result(acquire({}));
        return 0;
    }
    bool try_lock() { return Mutex::try_lock() == 0; }

    template<class Rep, class Period>
    bool try_lock_for(const std::chrono::duration<Rep, Period>& d) {
        // Avoid a clock read when there is no wait.
        if (try_lock()) return true;
        auto us = __duration_to_microseconds(d);
        return us && timed_result(acquire(after(us)));
    }

    template<class Clock, class Duration>
    bool try_lock_until(const std::chrono::time_point<Clock, Duration>& t) {
        return try_lock_for(detail::remaining(t));
    }
};
} // namespace detail

class thread {
public:
    thread() = default;

    ~thread() {
        if (joinable()) {
            ::std::terminate();
        }
    }

    thread(const thread&) = delete;
    thread& operator=(const thread&) = delete;

    thread(thread&& other) noexcept {
        m_th = other.m_th;
        other.m_th = nullptr;
    }

    thread& operator=(thread&& other) noexcept {
        if (joinable()) {
            ::std::terminate();
        }
        m_th = other.m_th;
        other.m_th = nullptr;
        return *this;
    }

    template<typename Function, typename... Args>
    explicit thread(Function&& f, Args&& ... args) {
        m_th = photon::thread_create11(::std::forward<Function>(f), ::std::forward<Args>(args)...);
        photon::thread_enable_join(m_th, true);
        do_migrate();
    }

    bool joinable() const {
        return m_th != nullptr;
    }

    class id {
    public:
        id() = default;
        id(photon::thread* th_id) : th_id_(th_id) {}
        bool operator==(const id& rhs) const { return th_id_ == rhs.th_id_; }
        bool operator!=(const id& rhs) const { return !(rhs == *this); }
        uint64_t value() const { return uint64_t(th_id_); }
    private:
        photon::thread* th_id_ = nullptr;
    };

    id get_id() const noexcept {
        return m_th;
    }

    static unsigned int hardware_concurrency() noexcept {
        return photon::get_vcpu_num();
    }

    void join() {
        if (!joinable())
            __throw_system_error(EINVAL, "thread::join: not joinable");
        if (m_th == photon::CURRENT)
            __throw_system_error(EDEADLK, "thread::join: cannot join self");
        photon::thread_join((photon::join_handle*) m_th);
        m_th = nullptr;
    }

    void detach() {
        if (!joinable())
            __throw_system_error(EPERM, "thread::detach: thread is not able to detach");
        photon::thread_enable_join(m_th, false);
        m_th = nullptr;
    }

    void swap(photon_std::thread& other) noexcept {
        ::std::swap(this->m_th, other.m_th);
    }

private:
    void do_migrate();
    photon::thread* m_th = nullptr;
};

class mutex : public detail::basic_mutex<photon::mutex> {};
class recursive_mutex : public detail::basic_mutex<photon::recursive_mutex> {};
using timed_mutex = mutex;
using recursive_timed_mutex = recursive_mutex;

class shared_mutex : private photon::qrwlock {
    int acquire_slow(int mode, photon::Timeout timeout) {
        return detail::retry_eintr(timeout, [this, mode](photon::Timeout deadline) {
            return lock_slow<true>(mode, deadline);
        });
    }

    template<class Rep, class Period>
    bool timed_acquire(int mode, const std::chrono::duration<Rep, Period>& d) {
        if (qrwlock::try_lock(mode) == 0) return true;
        auto us = __duration_to_microseconds(d);
        return us && detail::timed_result(acquire_slow(mode, detail::after(us)));
    }

public:
    int lock() {
        if (!try_lock()) detail::check_result(acquire_slow(photon::WLOCK, {}));
        return 0;
    }
    bool try_lock() { return qrwlock::try_lock(photon::WLOCK) == 0; }
    void unlock() { qrwlock::unlock(); }
    void lock_shared() {
        if (!try_lock_shared()) detail::check_result(acquire_slow(photon::RLOCK, {}));
    }
    bool try_lock_shared() { return qrwlock::try_lock(photon::RLOCK) == 0; }
    void unlock_shared() { qrwlock::unlock(); }

    template<class Rep, class Period>
    bool try_lock_for(const std::chrono::duration<Rep, Period>& d) {
        return timed_acquire(photon::WLOCK, d);
    }
    template<class Rep, class Period>
    bool try_lock_shared_for(const std::chrono::duration<Rep, Period>& d) {
        return timed_acquire(photon::RLOCK, d);
    }
    template<class Clock, class Duration>
    bool try_lock_until(const std::chrono::time_point<Clock, Duration>& t) {
        return try_lock_for(detail::remaining(t));
    }
    template<class Clock, class Duration>
    bool try_lock_shared_until(const std::chrono::time_point<Clock, Duration>& t) {
        return try_lock_shared_for(detail::remaining(t));
    }
};
using shared_timed_mutex = shared_mutex;

// Keep the existing Photon guard extensions for locks returning int.
// Standard BasicLockable types with void lock() use the standard guard.
template<class Mutex, class Result = decltype(std::declval<Mutex&>().lock())>
class lock_guard : public photon::locker<Mutex> {
    using base = photon::locker<Mutex>;
public:
    using mutex_type = Mutex;
    // GCC 14 can crash during C++23 deduction from inherited constructors.
    explicit lock_guard(Mutex& m, uint64_t do_lock = 2) : base(m, do_lock) {}
    explicit lock_guard(Mutex* m, uint64_t do_lock = 2) : base(m, do_lock) {}
    lock_guard(Mutex& m, adopt_lock_t) : base(m, 0) { this->m_locked = true; }
    int try_lock() {
        if (this->m_locked) return 0;
        auto result = this->m_mutex->try_lock();
        this->m_locked = acquired(result);
        return this->m_locked ? 0 : -1;
    }
private:
    static bool acquired(bool result) { return result; }
    static bool acquired(int result) { return result == 0; }
};

template<class Mutex>
class lock_guard<Mutex, void> : public std::lock_guard<Mutex> {
public:
    using std::lock_guard<Mutex>::lock_guard;
};

template<class Mutex>
class unique_lock : public std::unique_lock<Mutex> {
    using base = std::unique_lock<Mutex>;
public:
    using base::base;
    unique_lock() noexcept = default;
    unique_lock(unique_lock&&) noexcept = default;
    unique_lock& operator=(unique_lock&& other) noexcept {
        // Older standard libraries release ownership on self-move.
        if (this != &other) base::operator=(std::move(other));
        return *this;
    }
};

#if __cpp_deduction_guides >= 201606
template<class Mutex, class... Args>
lock_guard(Mutex&, Args...) -> lock_guard<Mutex>;
template<class Mutex, class... Args>
unique_lock(Mutex&, Args...) -> unique_lock<Mutex>;
#endif

class condition_variable : public photon::condition_variable {
    void wait_once(std::unique_lock<mutex>& lock, photon::Timeout timeout) {
        if (!lock.owns_lock())
            __throw_system_error(EPERM, "condition_variable::wait: not locked");
        // On every return the caller owns the mutex. An ordinary EINTR
        // behaves like a spurious wakeup. Never hide shutdown in a loop.
        if (wait_interruptible(lock.mutex(), timeout) < 0 &&
            errno != ETIMEDOUT && errno != EINTR)
            __throw_system_error(errno, "condition_variable::wait interrupted");
    }

public:
    void wait(std::unique_lock<mutex>& lock) {
        wait_once(lock, {});
    }

    template<class Predicate>
    void wait(std::unique_lock<mutex>& lock, Predicate stop_waiting) {
        while (!stop_waiting()) {
            wait(lock);
        }
    }

    template<class Rep, class Period>
    cv_status wait_for(std::unique_lock<mutex>& lock, const ::std::chrono::duration<Rep, Period>& d) {
        return wait_until(lock, detail::deadline(d));
    }

    template<class Rep, class Period, class Predicate>
    bool wait_for(std::unique_lock<mutex>& lock, const ::std::chrono::duration<Rep, Period>& d,
                  Predicate stop_waiting) {
        return wait_until(lock, detail::deadline(d), ::std::move(stop_waiting));
    }

    template<class Clock, class Duration>
    cv_status wait_until(std::unique_lock<mutex>& lock, const ::std::chrono::time_point<Clock, Duration>& t) {
        wait_once(lock, detail::after(__duration_to_microseconds(detail::remaining(t))));
        return detail::remaining(t).count() > 0 ? cv_status::no_timeout : cv_status::timeout;
    }

    template<class Clock, class Duration, class Predicate>
    bool wait_until(std::unique_lock<mutex>& lock, const ::std::chrono::time_point<Clock, Duration>& t,
                    Predicate stop_waiting) {
        while (!stop_waiting()) {
            if (wait_until(lock, t) == cv_status::timeout)
                return stop_waiting();
        }
        return true;
    }
};

namespace this_thread {

inline void yield() noexcept {
    photon::thread_yield();
}

inline thread::id get_id() noexcept {
    return photon::CURRENT;
}

template<class Rep, class Period>
inline void sleep_for(const ::std::chrono::duration<Rep, Period>& d) {
    auto timeout = __duration_to_microseconds(d);
    if (!timeout) return yield();
    detail::retry_eintr(detail::after(timeout), [](photon::Timeout deadline) {
        return photon::thread_usleep(deadline);
    });
}

template<class Clock, class Duration>
inline void sleep_until(const ::std::chrono::time_point<Clock, Duration>& t) {
    sleep_for(detail::remaining(t));
}

/**
 * @brief Migrate current thread to a random vcpu
 */
void migrate();

}   // namespace this_thread

/**
 * @brief Initialize work pool for multi-vcpu environment
 * @note Should be called at the beginning of the main function, after photon::init().
 * @param vcpu_num The maximum vcpu number for the newly created threads, starts from 1. The main thread doesn't count.
 */
int work_pool_init(int vcpu_num = 1, int event_engine = photon::INIT_EVENT_DEFAULT & (~photon::INIT_EVENT_SIGNAL),
                   int io_engine = 0);

/**
 * @brief Destroy work pool
 */
int work_pool_fini();

namespace detail {
template<class T>
struct future_result {
    std::unique_ptr<T> value;
    template<class U>
    void set(U&& v) { value = std::make_unique<T>(std::forward<U>(v)); }
    T take() { return std::move(*value); }
};

template<class T>
struct future_result<T&> {
    T* value = nullptr;
    void set(T& v) { value = std::addressof(v); }
    T& take() { return *value; }
};

template<>
struct future_result<void> {
    void set() {}
    void take() {}
};

// A future has one consumer. Registration survives a timeout, so a producer
// never needs to dereference an object on the consumer's stack.
class future_signal : private photon::semaphore {
    enum class state { idle, coroutine, native, ready };
    std::atomic<state> status{state::idle};
    std::unique_ptr<photon::Awaiter<photon::StdContext>> native;

public:
    void publish() {
        auto prev = status.exchange(state::ready, std::memory_order_acq_rel);
        if (prev == state::coroutine) signal(1);
        if (prev == state::native) native->resume();
    }

    std::future_status wait(uint64_t us) {
        auto prev = status.load(std::memory_order_acquire);
        if (prev == state::ready) return std::future_status::ready;
        if (!us) return std::future_status::timeout;

        auto target = photon::CURRENT ? state::coroutine : state::native;
        if (target == state::native && !native)
            native = std::make_unique<photon::Awaiter<photon::StdContext>>();
        // Either publication wins this race or it sees the registered
        // destination. Both signals retain an early notification.
        if (!status.compare_exchange_strong(prev, target, std::memory_order_acq_rel)) {
            if (prev == state::ready) return std::future_status::ready;
            __throw_system_error(EBUSY, "future already has a waiter");
        }
        int ret = target == state::coroutine
            ? retry_eintr(after(us), [this](photon::Timeout deadline) {
                return wait_impl<true>(1, deadline);
            })
            : native->suspend(us);
        if (ret < 0 && (errno != ETIMEDOUT || us == UINT64_MAX))
            check_result(ret);
        return status.load(std::memory_order_acquire) == state::ready
            ? std::future_status::ready : std::future_status::timeout;
    }
};

[[noreturn]] void throw_future_error(std::future_errc error);

template<class T>
struct future_state : future_signal, future_result<T> {
    std::atomic<bool> retrieved{false};
    enum class setter { empty, constructing, done };
    std::atomic<setter> result{setter::empty};
    std::exception_ptr error;

    bool satisfied() const {
        return result.load(std::memory_order_relaxed) == setter::done;
    }

    template<class F>
    void fulfill(F store) {
        // A throwing constructor leaves the promise available to another
        // setter. It may yield to that setter on the same vCPU.
        auto expected = setter::empty;
        while (!result.compare_exchange_strong(expected, setter::constructing,
                                               std::memory_order_acquire)) {
            if (expected == setter::done)
                throw_future_error(std::future_errc::promise_already_satisfied);
            if (photon::CURRENT) photon::thread_yield();
            else std::this_thread::yield();
            expected = setter::empty;
        }
        try {
            store();
        } catch (...) {
            result.store(setter::empty, std::memory_order_release);
            throw;
        }
        result.store(setter::done, std::memory_order_release);
        publish();
    }
};
} // namespace detail

template<typename T> class promise;

template<typename T>
class future {
    friend class promise<T>;
    using State = detail::future_state<T>;
    std::shared_ptr<State> state;

    explicit future(const std::shared_ptr<State>& s) : state(s) {}

public:
    future() noexcept = default;
    future(future&&) noexcept = default;
    future& operator=(future&&) noexcept = default;
    bool valid() const noexcept { return bool(state); }

    T get() {
        if (wait() != std::future_status::ready)
            __throw_system_error(ETIMEDOUT, "future interrupted before publication");
        auto s = std::move(state);
        if (!s->satisfied())
            detail::throw_future_error(std::future_errc::broken_promise);
        if (s->error) std::rethrow_exception(s->error);
        return s->take();
    }

    std::future_status wait(uint64_t timeout = UINT64_MAX) const {
        if (!valid()) detail::throw_future_error(std::future_errc::no_state);
        return state->wait(timeout);
    }

    template<class Rep, class Period>
    std::future_status wait_for(const std::chrono::duration<Rep, Period>& d) const {
        return wait(__duration_to_microseconds(d));
    }

    template<class Clock, class Duration>
    std::future_status wait_until(const std::chrono::time_point<Clock, Duration>& t) const {
        return wait_for(detail::remaining(t));
    }
};

template<typename T>
class promise {
    using State = detail::future_state<T>;
    std::shared_ptr<State> state = std::make_shared<State>();

    State& checked() {
        if (!state) detail::throw_future_error(std::future_errc::no_state);
        return *state;
    }

public:
    promise() = default;
    promise(promise&&) noexcept = default;
    promise& operator=(promise&& other) noexcept {
        promise(std::move(other)).swap(*this);
        return *this;
    }

    ~promise() {
        if (state && !state->satisfied())
            state->publish();
    }

    future<T> get_future() {
        if (checked().retrieved.exchange(true, std::memory_order_relaxed))
            detail::throw_future_error(std::future_errc::future_already_retrieved);
        return future<T>(state);
    }
    void swap(promise& other) noexcept { state.swap(other.state); }

    template<typename... Args>
    void set_value(Args&&... args) {
        checked().fulfill([&] { state->set(std::forward<Args>(args)...); });
    }
    void set_exception(std::exception_ptr error) {
        if (!error) __throw_system_error(EINVAL, "empty promise exception");
        checked().fulfill([&] { state->error = std::move(error); });
    }
};

}   // namespace photon_std

namespace std {

inline void swap(photon_std::thread& lhs, photon_std::thread& rhs) noexcept {
    lhs.swap(rhs);
}

template<class Mutex>
inline void swap(photon_std::unique_lock<Mutex>& lhs, photon_std::unique_lock<Mutex>& rhs) noexcept {
    lhs.swap(rhs);
}

template<>
struct hash<photon_std::thread::id> {
    size_t operator()(const photon_std::thread::id& x) const {
        hash<uint64_t> hasher;
        return hasher(x.value());
    }
};

}
