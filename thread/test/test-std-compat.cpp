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

#include "../../test/gtest.h"

#include <numeric>
#include <photon/thread/workerpool.h>
#include <photon/thread/std-compat.h>
#include <photon/common/alog.h>

#define DO_LOG(...) do {                                    \
    std::hash<photon_std::thread::id> hasher;               \
    auto id = hasher(photon_std::this_thread::get_id());    \
    LOG_DEBUG("THREAD ID(`): ", id, __VA_ARGS__);           \
} while(0)

void func(int* x) {
    DO_LOG("sleep 1 second");
    photon_std::this_thread::sleep_for(std::chrono::seconds(1));
    (*x)++;
}

struct A {
    void func(int* x) {
        DO_LOG("sleep 1 second");
        photon_std::this_thread::sleep_for(std::chrono::seconds(1));
        (*x)++;
    }
};

TEST(std, thread) {
    photon_std::work_pool_init(8);
    DEFER(photon_std::work_pool_fini());

    // type 1
    int x = 0;
    photon_std::thread t1(func, &x);
    t1.join();

    // type 2
    auto t2 = photon_std::thread([&x]() {
        DO_LOG("sleep 1 second");
        photon_std::this_thread::sleep_for(std::chrono::seconds(1));
        x++;
    });
    t2.join();

    // type 3
    A a;
    photon_std::thread t3(&A::func, &a, &x);
    t3.detach();

    // wait all threads finished
    photon::thread_sleep(2);
    ASSERT_EQ(3, x);
}

TEST(std, unique_lock) {
    photon_std::work_pool_init(8);
    DEFER(photon_std::work_pool_fini());

    {
        photon_std::unique_lock<photon_std::mutex> a;
        ASSERT_FALSE(a.owns_lock());
    }

    photon_std::mutex mu;
    photon_std::thread th([&]{
        {
            // sleep 1 second, should fail to get lock
            photon_std::this_thread::sleep_for(std::chrono::seconds(1));
            photon_std::unique_lock<photon_std::mutex> lock(mu, std::try_to_lock);
            ASSERT_FALSE(lock.owns_lock());
        }
        {
            // still got 2 seconds remaining, keeps failing
            photon_std::unique_lock<photon_std::mutex> lock(mu, std::defer_lock);
            ASSERT_FALSE(lock.try_lock_until(std::chrono::system_clock::now() + std::chrono::seconds(1)));
        }
        {
            // try with extra 2 seconds, should succeed
            photon_std::unique_lock<photon_std::mutex> lock(mu, std::defer_lock);
            ASSERT_TRUE(lock.try_lock_for(std::chrono::seconds(2)));
        }
    });

    {
        // hold mutex for 3 seconds
        auto lock = photon_std::unique_lock<photon_std::mutex>(mu);
        photon_std::this_thread::sleep_for(std::chrono::seconds(3));
    }

    th.join();
}

TEST(std, unique_lock_move_assign) {
    photon_std::mutex mu1, mu2;

    {
        // assigning over an owning lock releases the old mutex
        photon_std::unique_lock<photon_std::mutex> a(mu1);
        photon_std::unique_lock<photon_std::mutex> b(mu2);
        a = std::move(b);
        ASSERT_EQ(&mu2, a.mutex());
        ASSERT_TRUE(a.owns_lock());
        ASSERT_EQ(nullptr, b.mutex());
        ASSERT_FALSE(b.owns_lock());
        ASSERT_TRUE(mu1.try_lock());
        mu1.unlock();
    }

    {
        // assigning from an empty lock releases the old mutex and owns nothing
        photon_std::unique_lock<photon_std::mutex> a(mu1);
        photon_std::unique_lock<photon_std::mutex> b(mu2, std::defer_lock);
        a = std::move(b);
        ASSERT_EQ(&mu2, a.mutex());
        ASSERT_FALSE(a.owns_lock());
        ASSERT_EQ(nullptr, b.mutex());
        ASSERT_TRUE(mu1.try_lock());
        mu1.unlock();
    }

    {
        // self move-assignment is a no-op (LWG 4172)
        photon_std::unique_lock<photon_std::mutex> a(mu1);
        auto* pa = &a;
        a = std::move(*pa);
        ASSERT_EQ(&mu1, a.mutex());
        ASSERT_TRUE(a.owns_lock());
    }
}

TEST(std, cv) {
    photon_std::work_pool_init(8);
    DEFER(photon_std::work_pool_fini());

    photon_std::mutex mu;
    photon_std::condition_variable cv;

    photon_std::thread th([&] {
        DO_LOG("sleep 1 second");
        photon_std::this_thread::sleep_for(std::chrono::seconds(1));
        photon_std::lock_guard<photon_std::mutex> lock(mu);
        cv.notify_one();
    });

    {
        photon_std::unique_lock<photon_std::mutex> lock(mu);
        cv.wait(lock);
        DO_LOG("wait done");
    }

    th.join();
}

TEST(std, cv_timeout) {
    photon_std::work_pool_init(8);
    DEFER(photon_std::work_pool_fini());

    photon_std::mutex mu;
    photon_std::condition_variable cv;

    photon_std::thread th([&]{
        DO_LOG("sleep 1 second");
        photon_std::this_thread::sleep_for(std::chrono::seconds(1));
        photon_std::lock_guard<photon_std::mutex> lock(mu);
        cv.notify_all();
    });

    photon_std::thread th2([&]{
        photon_std::unique_lock<photon_std::mutex> lock(mu);
        ASSERT_EQ(std::cv_status::timeout, cv.wait_for(lock, std::chrono::milliseconds(100)));
        DO_LOG("wait timeout done");
    });

    photon_std::thread th3([&]{
        photon_std::unique_lock<photon_std::mutex> lock(mu);
        ASSERT_EQ(std::cv_status::no_timeout, cv.wait_for(lock, std::chrono::milliseconds(2100)));
        DO_LOG("wait no_timeout done");
    });

    th.join();
    th2.join();
    th3.join();
}

TEST(std, exception) {
    photon_std::mutex mu;
    photon_std::unique_lock<photon_std::mutex> lock;
    try {
        lock.lock();
    } catch (std::system_error& err) {
        ASSERT_EQ(EPERM, err.code().value());
    }
}

void accumulate(std::vector<int>::iterator first,
                std::vector<int>::iterator last,
                photon_std::promise<int> accumulate_promise)
{
    int sum = std::accumulate(first, last, 0);
    accumulate_promise.set_value(sum); // Notify future
}

void do_work(photon_std::promise<void> barrier)
{
    photon_std::this_thread::sleep_for(std::chrono::seconds(1));
    barrier.set_value();
}

TEST(std, promise_future) {
    std::vector<int> numbers = {1, 2, 3, 4, 5, 6};
    photon_std::promise<int> accumulate_promise;
    photon_std::future<int> accumulate_future = accumulate_promise.get_future();
    photon_std::thread work_thread(accumulate, numbers.begin(), numbers.end(),
                            std::move(accumulate_promise));

    // future::get() will wait until the future has a valid result and retrieves it.
    // Calling wait() before get() is not needed
    // accumulate_future.wait(); // wait for result
    auto result = accumulate_future.get();
    LOG_DEBUG(VALUE(result));
    work_thread.join(); // wait for thread completion

    // Demonstrate using promise<void> to signal state between threads.
    photon_std::promise<void> barrier;
    photon_std::future<void> barrier_future = barrier.get_future();
    photon_std::thread new_work_thread(do_work, std::move(barrier));
    barrier_future.wait();
    new_work_thread.join();
}

namespace {
using namespace std::chrono_literals;
using Mutex = photon_std::mutex;
using Lock = photon_std::unique_lock<Mutex>;

template<class F>
void interrupt_waiter(F fn, bool shutdown = true) {
    auto th = photon::thread_create11(fn);
    auto join = photon::thread_enable_join(th);
    // Allow the default mutex to exhaust its 100 yield retries.
    for (int i = 0; i < 110 && photon::thread_stat(th) == photon::READY; ++i)
        photon::thread_yield_to(th);
    EXPECT_EQ(photon::SLEEPING, photon::thread_stat(th));
    if (shutdown)
        photon::thread_shutdown(th);
    else
        photon::thread_interrupt(th, EINTR);
    photon::thread_join(join);
}

template<class F>
void expect_error(int code, F fn) {
    try {
        fn();
        ADD_FAILURE() << "expected system_error " << code;
    } catch (const std::system_error& e) {
        EXPECT_EQ(code, e.code().value());
    }
}

TEST(std, migration) {
    Mutex mu;
    photon_std::condition_variable cv;
    bool ready = false;
    // Existing RAII types can stay in place when changing the primitives.
    std::unique_lock<Mutex> lock(mu);
    photon_std::thread other([&] {
        std::lock_guard<Mutex> guard(mu);
        ready = true;
        cv.notify_one();
    });
    EXPECT_TRUE(cv.wait_for(lock, 1s, [&] { return ready; }));
    lock.unlock();
    other.join();
    expect_error(EINVAL, [&] { other.join(); });

    struct BasicLockable {
        bool held = false;
        void lock() { held = true; }
        void unlock() { held = false; }
    } basic;
    {
        photon_std::lock_guard<BasicLockable> guard(basic);
        EXPECT_TRUE(basic.held);
    }
    EXPECT_FALSE(basic.held);
    Mutex second;
    {
        Lock a(mu, photon_std::defer_lock);
        Lock b(second, photon_std::defer_lock);
        photon_std::lock(a, b);
        EXPECT_TRUE(a.owns_lock() && b.owns_lock());
    }
#if __cplusplus >= 201703L
    {
        photon_std::unique_lock a(mu);
        photon_std::lock_guard b(second);
        EXPECT_TRUE(a.owns_lock());
    }
    photon_std::scoped_lock both(mu, second);
    EXPECT_TRUE(mu.locked() && second.locked());
#endif
}

TEST(std, shutdown_after_cv_notification) {
    Mutex mu;
    photon_std::condition_variable cv;
    auto th = photon::thread_create11([&] {
        Lock lock(mu);
        EXPECT_NO_THROW(cv.wait(lock));
        EXPECT_TRUE(lock.owns_lock());
        // The notification already won. Shutdown prevents the next park.
        expect_error(EPERM, [&] { cv.wait_for(lock, 1s); });
        EXPECT_TRUE(lock.owns_lock());
    });
    auto join = photon::thread_enable_join(th);
    photon::thread_yield_to(th);
    ASSERT_EQ(photon::SLEEPING, photon::thread_stat(th));
    cv.notify_one();
    ASSERT_EQ(photon::READY, photon::thread_stat(th));
    photon::thread_shutdown(th);
    photon::thread_join(join);
}

TEST(std, shutdown_during_cv_relock) {
    Mutex mu;
    photon_std::condition_variable cv;
    auto th = photon::thread_create11([&] {
        Lock lock(mu);
        expect_error(EPERM, [&] { cv.wait(lock); });
        EXPECT_TRUE(lock.owns_lock());
        EXPECT_TRUE(mu.locked());
    });
    auto join = photon::thread_enable_join(th);
    photon::thread_yield_to(th);
    ASSERT_EQ(photon::SLEEPING, photon::thread_stat(th));
    {
        Lock holder(mu);
        cv.notify_one();
        // Wait until the notified thread is queued for the mutex.
        for (int i = 0; i < 110 && photon::thread_stat(th) == photon::READY; ++i)
            photon::thread_yield_to(th);
        EXPECT_EQ(photon::SLEEPING, photon::thread_stat(th));
        photon::thread_shutdown(th);
    }
    // The mutex is available. A shutdown interrupt during relock should
    // finish on the next turn without parking for a retry timer.
    photon::thread_yield_to(th);
    EXPECT_EQ(photon::DONE, photon::thread_stat(th));
    photon::thread_join(join);
    EXPECT_FALSE(mu.locked());
}

TEST(std, interrupted_ownership) {
    Mutex mu;
    Lock owner(mu);
    photon_std::condition_variable cv;
    interrupt_waiter([&] {
        expect_error(EPERM, [&] {
            Lock lock(mu);
            ADD_FAILURE() << "entered critical section without ownership";
            cv.wait_for(lock, 1ms);
        });
    });
    interrupt_waiter([&] {
        expect_error(EPERM, [&] { photon_std::lock_guard<Mutex> guard(mu); });
    });
    EXPECT_TRUE(mu.locked());
    photon_std::thread third([&] {
        Lock lock(mu, std::try_to_lock);
        EXPECT_FALSE(lock.owns_lock());
    });
    third.join();
}

// Drive the waiter past the mutex yield retries and back into the wait
// queue after each interrupt. Only the final release can complete the wait.
template<class Wait, class Release>
void retry_interrupted(Wait wait, Release release) {
    auto th = photon::thread_create11([&] { EXPECT_NO_THROW(wait()); });
    auto join = photon::thread_enable_join(th);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 110 && photon::thread_stat(th) == photon::READY; ++j)
            photon::thread_yield_to(th);
        if (photon::thread_stat(th) != photon::SLEEPING) {
            ADD_FAILURE() << "wait ended before release";
            break;
        }
        if (i < 2) photon::thread_interrupt(th, EINTR);
    }
    release();
    photon::thread_join(join);
}

TEST(std, eintr_retries) {
    Mutex mu;
    Lock owner(mu);
    retry_interrupted([&] {
        std::lock_guard<Mutex> guard(mu);
        EXPECT_FALSE(owner.owns_lock());
    }, [&] { owner.unlock(); });

    photon_std::recursive_mutex recursive;
    std::unique_lock<decltype(recursive)> hold(recursive);
    retry_interrupted([&] {
        std::unique_lock<decltype(recursive)> lock(recursive, 1s);
        EXPECT_TRUE(lock.owns_lock());
    }, [&] { hold.unlock(); });

    photon_std::promise<int> p;
    auto future = p.get_future();
    retry_interrupted([&] { EXPECT_EQ(42, future.get()); }, [&] { p.set_value(42); });
}

TEST(std, eintr_deadline) {
    Mutex mu;
    Lock owner(mu);
    auto th = photon::thread_create11([&] {
        Lock lock(mu, std::defer_lock);
        EXPECT_NO_THROW(EXPECT_FALSE(lock.try_lock_for(10ms)));
    });
    auto join = photon::thread_enable_join(th);
    // Interrupt a yield, then defer resumption until the original deadline
    // has passed. A retry with a fresh timeout would acquire the free lock.
    photon::thread_yield_to(th);
    photon::thread_interrupt(th, EINTR);
    auto end = std::chrono::steady_clock::now() + 12ms;
    while (std::chrono::steady_clock::now() < end) photon::spin_wait();
    owner.unlock();
    photon::thread_join(join);
}

TEST(std, timed_mutex_retry_and_handoff) {
    enum { yielding, notified, granted };
    for (auto mode : {yielding, notified, granted}) {
        Mutex mu;
        Lock owner(mu);
        auto th = photon::thread_create11([&] {
            Lock lock(mu, std::defer_lock);
            EXPECT_EQ(mode == granted, lock.try_lock_for(20ms));
        });
        auto join = photon::thread_enable_join(th);
        photon::thread_yield_to(th);
        if (mode != yielding) {
            for (int i = 0; i < 110 && photon::thread_stat(th) == photon::READY; ++i)
                photon::thread_yield_to(th);
            EXPECT_EQ(photon::SLEEPING, photon::thread_stat(th));
            if (mode == notified) photon::thread_interrupt(th, -1);
        }
        // Only an actual handoff before the deadline survives late resumption.
        owner.unlock();
        auto end = std::chrono::steady_clock::now() + 22ms;
        while (std::chrono::steady_clock::now() < end) photon::spin_wait();
        photon::thread_join(join);
        EXPECT_FALSE(mu.locked());
    }
}

TEST(std, nonpositive_sleep_yields) {
    auto check = [](auto sleep) {
        bool ran = false;
        auto th = photon::thread_create11([&] { ran = true; });
        auto join = photon::thread_enable_join(th);
        sleep();
        EXPECT_TRUE(ran);
        photon::thread_join(join);
    };
    check([] { photon_std::this_thread::sleep_for(0us); });
    check([] { photon_std::this_thread::sleep_for(-1us); });
    check([] { photon_std::this_thread::sleep_until(std::chrono::steady_clock::now() - 1s); });
}

TEST(std, eintr_sleep_and_future) {
    interrupt_waiter([] {
        auto start = std::chrono::steady_clock::now();
        photon_std::this_thread::sleep_for(3ms);
        EXPECT_GE(std::chrono::steady_clock::now() - start, 2ms);
    }, false);
    photon_std::promise<void> p;
    auto f = p.get_future();
    interrupt_waiter([&] {
        EXPECT_NO_THROW(EXPECT_EQ(std::future_status::timeout, f.wait_for(3ms)));
    }, false);
    p.set_value();
    f.get();
}

TEST(std, shutdown_before_park) {
    Mutex mu;
    Lock owner(mu);
    auto th = photon::thread_create11([&] {
        Lock lock(mu, std::defer_lock);
        expect_error(EPERM, [&] { lock.try_lock_for(1s); });
        EXPECT_FALSE(lock.owns_lock());
        photon::thread_shutdown(photon::CURRENT, false);
        EXPECT_FALSE(lock.try_lock_for(1ms));
    });
    auto join = photon::thread_enable_join(th);
    photon::thread_yield_to(th);
    ASSERT_EQ(photon::READY, photon::thread_stat(th));
    photon::thread_shutdown(th);
    photon::thread_join(join);
}

TEST(std, expired_absolute_deadline) {
    auto past = std::chrono::steady_clock::time_point::min();
    photon_std::promise<void> p;
    auto f = p.get_future();
    auto sender = photon::thread_enable_join(photon::thread_create11([&] { p.set_value(); }));
    EXPECT_EQ(std::future_status::timeout, f.wait_until(past));
    photon::thread_join(sender);
    EXPECT_EQ(std::future_status::ready, f.wait_until(past));
    Mutex mu;
    Lock lock(mu, past);
    EXPECT_TRUE(lock.owns_lock());
}

TEST(std, mixed_precision_deadlines) {
    using namespace std::chrono;
    auto check = [](auto last) {
        using Time = decltype(last);
        EXPECT_EQ(0, photon_std::detail::remaining(Time::min()).count());

        photon_std::promise<void> p;
        auto f = p.get_future();
        auto sender = photon::thread_enable_join(photon::thread_create11([&] { p.set_value(); }));
        EXPECT_EQ(std::future_status::ready, f.wait_until(last));
        photon::thread_join(sender);

        Mutex mu;
        Lock lock(mu);
        photon_std::condition_variable cv;
        auto notify = photon::thread_enable_join(photon::thread_create11([&] {
            Lock guard(mu);
            cv.notify_one();
        }));
        EXPECT_EQ(std::cv_status::no_timeout, cv.wait_until(lock, last));
        lock.unlock();
        photon::thread_join(notify);
    };
    check(steady_clock::time_point::max());
    check(time_point<steady_clock, milliseconds>::max());
    check(time_point<steady_clock, seconds>::max());
}

TEST(std, zero_timeout_and_adopt) {
    Mutex mu;
    bool returned = false;
    mu.lock();
    {
        photon_std::lock_guard<Mutex> owner(mu, std::adopt_lock);
        photon_std::thread other([&] {
            Lock lock(mu, std::defer_lock);
            EXPECT_FALSE(lock.try_lock_for(0us));
            EXPECT_FALSE(lock.try_lock_until(std::chrono::steady_clock::now() - 1s));
            returned = true;
        });
        photon::thread_yield();
        EXPECT_TRUE(returned);
        other.join();
    }
    {
        photon_std::lock_guard<Mutex> guard(mu, 0);
        EXPECT_EQ(0, guard.try_lock());
        EXPECT_EQ(0, guard.try_lock());
        EXPECT_TRUE(guard.locked());
    }
    EXPECT_FALSE(mu.locked());
    EXPECT_EQ(2u, photon_std::__duration_to_microseconds(1001ns));
}

TEST(std, owning_recursive_guard) {
    photon_std::recursive_mutex mu;
    {
        photon_std::lock_guard<decltype(mu)> guard(mu);
        EXPECT_EQ(0, guard.try_lock());
    }
    photon_std::thread other([&] {
        photon_std::unique_lock<decltype(mu)> lock(mu, std::try_to_lock);
        EXPECT_TRUE(lock.owns_lock());
    });
    other.join();
}

TEST(std, recursive_shutdown) {
    photon_std::recursive_timed_mutex mu;
    photon_std::unique_lock<decltype(mu)> owner(mu);
    ASSERT_TRUE(mu.try_lock_for(0us));
    mu.unlock();
    interrupt_waiter([&] { expect_error(EPERM, [&] { mu.lock(); }); });
}

TEST(std, cv_shutdown_and_interrupt) {
    Mutex mu;
    photon_std::condition_variable cv;
    Lock deferred(mu, std::defer_lock);
    expect_error(EPERM, [&] { cv.wait(deferred); });
    expect_error(EPERM, [&] { cv.wait_for(deferred, 1ms); });
    interrupt_waiter([&] {
        Lock lock(mu);
        expect_error(EPERM, [&] { cv.wait(lock, [] { return false; }); });
        EXPECT_TRUE(lock.owns_lock());
        EXPECT_TRUE(mu.locked());
        // A second wait while shutting down must leave ownership intact.
        expect_error(EPERM, [&] { cv.wait_for(lock, 1s); });
        EXPECT_TRUE(mu.locked());
    });
    interrupt_waiter([&] {
        Lock lock(mu);
        EXPECT_EQ(std::cv_status::no_timeout, cv.wait_for(lock, 1s));
        EXPECT_TRUE(lock.owns_lock());
    }, false);
    EXPECT_FALSE(mu.locked());
}

TEST(std, shared_mutex) {
    photon_std::shared_timed_mutex mu;
    using Reader = photon_std::shared_lock<decltype(mu)>;
    using Writer = photon_std::unique_lock<decltype(mu)>;
    {
        Reader first(mu);
        photon_std::thread other([&] {
            Writer writer(mu, std::defer_lock);
            EXPECT_FALSE(writer.try_lock_for(0us));
            EXPECT_FALSE(writer.try_lock_for(1ms));
            Reader second(mu, std::try_to_lock);
            EXPECT_TRUE(second.owns_lock());
        });
        other.join();
        interrupt_waiter([&] { expect_error(EPERM, [&] { Writer writer(mu); }); });
    }
    {
        Writer writer(mu);
        retry_interrupted([&] {
            Reader reader(mu, std::defer_lock);
            EXPECT_FALSE(reader.try_lock_for(0us));
            reader.lock();
            EXPECT_TRUE(reader.owns_lock());
        }, [&] { writer.unlock(); });
    }
    Reader reader(mu, std::chrono::steady_clock::now() + 1s);
    EXPECT_TRUE(reader.owns_lock());
}

TEST(std, shared_mutex_expired_wakeup) {
    using Shared = photon_std::shared_timed_mutex;
    for (bool writer : {true, false}) {
        Shared mu;
        photon_std::unique_lock<Shared> owner(mu);
        auto first = photon::thread_create11([&] {
            photon_std::unique_lock<Shared> lock(mu, std::defer_lock);
            EXPECT_FALSE(lock.try_lock_for(20ms));
        });
        auto join = photon::thread_enable_join(first);
        photon::thread_yield_to(first);
        auto next = photon::thread_create11([&] {
            if (writer) {
                photon_std::unique_lock<Shared> lock(mu, 1s);
                EXPECT_TRUE(lock.owns_lock());
            } else {
                photon_std::shared_lock<Shared> lock(mu, 1s);
                EXPECT_TRUE(lock.owns_lock());
            }
        });
        auto follow = photon::thread_enable_join(next);
        photon::thread_yield_to(next);
        owner.unlock();
        EXPECT_EQ(photon::READY, photon::thread_stat(first));
        EXPECT_EQ(photon::SLEEPING, photon::thread_stat(next));
        auto end = std::chrono::steady_clock::now() + 22ms;
        while (std::chrono::steady_clock::now() < end) photon::spin_wait();
        photon::thread_join(join);
        photon::thread_join(follow);
    }
}

TEST(std, future_timeout_and_consumption) {
    photon_std::promise<std::unique_ptr<int>> p;
    auto f = p.get_future();
    EXPECT_THROW(p.get_future(), std::future_error);
    EXPECT_EQ(std::future_status::timeout, f.wait_for(0us));
    EXPECT_EQ(std::future_status::timeout, f.wait_for(1ms));
    interrupt_waiter([&] { expect_error(EPERM, [&] { f.wait(); }); });
    EXPECT_TRUE(f.valid());
    photon_std::thread producer([&] { p.set_value(std::make_unique<int>(42)); });
    EXPECT_EQ(std::future_status::ready, f.wait_for(1s));
    EXPECT_EQ(std::future_status::ready, f.wait_for(0us));
    EXPECT_EQ(42, *f.get());
    EXPECT_FALSE(f.valid());
    EXPECT_THROW(f.get(), std::future_error);
    producer.join();
}

TEST(std, future_abandon_and_exception) {
    photon_std::promise<void> p;
    auto f = p.get_future();
    photon_std::thread producer([&] { p = photon_std::promise<void>(); });
    EXPECT_THROW(f.get(), std::future_error);
    EXPECT_FALSE(f.valid());
    producer.join();
    auto next = p.get_future();
    p.set_exception(std::make_exception_ptr(std::runtime_error("failed")));
    EXPECT_THROW(next.get(), std::runtime_error);
    EXPECT_FALSE(next.valid());
}

TEST(std, future_retry_and_references) {
    struct Value {
        int n;
        explicit Value(int v) : n(v) {
            if (!v) throw std::runtime_error("invalid");
        }
    };
    photon_std::promise<Value> p;
    auto f = p.get_future();
    EXPECT_THROW(p.set_value(0), std::runtime_error);
    EXPECT_EQ(std::future_status::timeout, f.wait_for(0us));
    p.set_value(42);
    EXPECT_THROW(p.set_value(1), std::future_error);
    EXPECT_EQ(42, f.get().n);

    photon_std::promise<int&> ref;
    auto result = ref.get_future();
    int n = 1;
    ref.set_value(n);
    EXPECT_EQ(&n, &result.get());
}

TEST(std, concurrent_setter_after_exception) {
    struct Value {
        int n;
        explicit Value(int v) : n(v) {
            if (v) return;
            photon::thread_yield();
            throw std::runtime_error("invalid");
        }
    };
    photon_std::promise<Value> p;
    auto f = p.get_future();
    auto first = photon::thread_create11([&] {
        EXPECT_THROW(p.set_value(0), std::runtime_error);
    });
    auto join = photon::thread_enable_join(first);
    photon::thread_yield_to(first);
    EXPECT_NO_THROW(p.set_value(42));
    photon::thread_join(join);
    ASSERT_EQ(std::future_status::ready, f.wait_for(0us));
    EXPECT_EQ(42, f.get().n);
    try {
        p.set_exception(std::make_exception_ptr(std::runtime_error("late")));
        FAIL() << "duplicate setter succeeded";
    } catch (const std::future_error& e) {
        EXPECT_EQ(std::make_error_code(std::future_errc::promise_already_satisfied), e.code());
    }
}

TEST(std, future_cross_context) {
    photon_std::promise<int> p;
    auto f = p.get_future();
    std::thread producer([&] { p.set_value(42); });
    EXPECT_EQ(42, f.get());
    producer.join();

    photon_std::promise<void> done;
    auto result = done.get_future();
    photon::semaphore timed_out;
    std::thread consumer([&] {
        EXPECT_EQ(std::future_status::timeout, result.wait_for(1ms));
        timed_out.signal(1);
        result.get();
        EXPECT_FALSE(result.valid());
    });
    EXPECT_EQ(0, timed_out.wait(1));
    done.set_value();
    consumer.join();
}

} // namespace

int main(int argc, char** arg) {
    photon::init(photon::INIT_EVENT_DEFAULT, 0);
    DEFER(photon::fini());
    ::testing::InitGoogleTest(&argc, arg);
    return RUN_ALL_TESTS();
}