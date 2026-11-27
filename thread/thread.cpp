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

#define protected public
#include <photon/thread/thread.h>
#include <photon/thread/timer.h>
#include <photon/common/intrusive_list.h>
#undef protected

#include <memory.h>
#include <sys/time.h>
#include <unistd.h>
#include <cstddef>
#include <cassert>
#include <cerrno>
#include <vector>
#include <new>
#include <thread>
#include <mutex>
#include <condition_variable>

#ifdef _WIN64
#include <processthreadsapi.h>
#include <stdlib.h>
#else
#include <sys/mman.h>
#endif

#include <photon/io/fd-events.h>
#include <photon/common/timeout.h>
#include <photon/common/alog.h>
#include <photon/common/alog-functionptr.h>
#include <photon/thread/thread-key.h>
#include <photon/thread/arch.h>
#include "asan.h"

/* notes on the scheduler:

1. runq (denoted by CURRENT) and sleepq are compeltely private,
   i.e. they are *not* accessed by other vcpus;

2. accessing runq and sleepq doesn't need locking, but a thread
   needs locking in order to get in / out of runq, so as to prevent
   racing among thread_usleep() and thread_interrupt()s;

3. always lock struct thread before waitq, so as to avoid deadlock;

4. standbyq, all waitqs, and struct thread *may* be accessed by
   other vcpus at anytime;

5. for thread_interrupt()s that crosses vcpus, threads are pushed
   to standbyq (with locking, of course) of target vcpu, setting to
   state READY; they will be moved to runq (and popped from sleepq)
   by target vcpu in resume_thread(), when its runq becomes empty;
*/

// Define assembly section header for clang and gcc
#if defined(__APPLE__)
#define DEF_ASM_FUNC(name) ".text\n" \
                           ".globl "#name"\n" \
                           ".private_extern "#name"\n" \
                           #name": "
#elif defined(_WIN64)
#define DEF_ASM_FUNC(name) ".text\n .p2align 4\n" \
                           ".globl "#name"\n" \
                           ".def "#name"; .scl 2; .type 32; .endef\n" \
                           #name": "
#else
#define DEF_ASM_FUNC(name) ".section .text."#name",\"axG\",@progbits,"#name",comdat\n" \
                           ".globl "#name"\n" \
                           ".hidden "#name"\n" \
                           ".type "#name", @function\n" \
                           #name": "
#endif

namespace photon
{
    inline uint64_t min(uint64_t a, uint64_t b) { return (a<b) ? a : b; }
    class NullEventEngine : public MasterEventEngine {
    public:
        std::mutex _mutex;
        std::condition_variable _cvar;
        std::atomic_bool notify{false};

        __attribute__((noinline))
        int wait_for_fd(int fd, uint32_t interests, Timeout timeout) override {
            return -1;
        }

        __attribute__((noinline))
        int cancel_wait() override {
            {
                std::unique_lock<std::mutex> lock(_mutex);
                notify.store(true, std::memory_order_release);
            }
            _cvar.notify_all();
            return 0;
        }

        // The empty name, meaning no engine at all. init() installs a master
        // engine only when the request names one, and fd_events_fini() puts this
        // back, so this covers both the window before that install and after it.
        std::string_view get_engine_name() const override { return {}; }

        __attribute__((noinline))
        ssize_t wait_and_fire_events(uint64_t timeout) override {
            DEFER(notify.store(false, std::memory_order_release));
            if (!timeout) return 0;
            timeout = min(timeout, 1000 * 100ULL);
            std::unique_lock<std::mutex> lock(_mutex);
            if (notify.load(std::memory_order_acquire)) {
                return 0;
            }
            _cvar.wait_for(lock, std::chrono::microseconds(timeout));
            return 0;
        }
    };

    // The default allocator must work before any dynamic initialization runs:
    // with static linking the initialization order across translation units is
    // unspecified, so a photon thread may be created before this TU's
    // constructors. These two are therefore constant-initialized into .data
    // (guarded by test-lib-data) and stay the hot path.
    static Delegate<void*, size_t> photon_thread_alloc(
        &default_photon_thread_stack_alloc, nullptr);
    static Delegate<void, void*, size_t> photon_thread_dealloc(
        &default_photon_thread_stack_dealloc, nullptr);

    // The installed allocator as a whole. The two delegates above are only ever
    // assigned together, extracted from this facade, so a stack can never be
    // freed by an allocator other than the one that created it. This also
    // carries the optional trim()/stats() of whichever allocator is installed.
    static StackAllocator photon_thread_stack_allocator;

    struct vcpu_t;
    struct thread;
    class Stack
    {
    public:
        template<typename F>
        void init(void* ptr, F ret2func, thread* th)
        {
            _ptr = ptr;
            assert((uint64_t)_ptr % 16 == 0);
            push(0);
            push(0);
            push(ret2func);
            push(th);   // rbp <== th
        }
        void** pointer_ref()
        {
            return &_ptr;
        }
        void push(uint64_t x)
        {
            *--(uint64_t*&)_ptr = x;
        }
        template<typename T>
        void push(const T& x)
        {
            push((uint64_t)x);
        }
        uint64_t pop()
        {
            return *((uint64_t*&)_ptr)++;
        }
        uint64_t& operator[](int i)
        {
            return static_cast<uint64_t*>(_ptr)[i];
        }
        void* _ptr;
    };

    struct thread_list;
    struct thread : public intrusive_list_node<thread> {
        volatile vcpu_t* vcpu;
        Stack stack;
// offset 32B
        int idx = -1;                       /* index in the sleep queue array */
        int error_number = 0;
        thread_list* waitq = nullptr;       /* the q if WAITING in a queue */
        uint32_t flags = 0;
        uint16_t state = states::READY;
        spinlock lock, _;                   // Current usage of thread.lock:
                                            //  interrupt()
                                            //  die()
                                            //  resume_threads()
                                            //  prepare_usleep()
                                            //  thread_join()
                                            //  ScopedLockHead
                                            //  try_work_stealing()?
        uint64_t ts_wakeup = 0;             /* Wakeup time when thread is sleeping */
// offset 64B
        union {
            void* arg = nullptr;            /* will be reused as thread local */
            void* tls;                      /* storage after thread started  */
        };
        union {
            thread_entry start;
            uint64_t semaphore_count;
            uint64_t rwlock_mark;
            void* retval;
        };
        char* buf = nullptr;
        char* stackful_alloc_top;
        size_t stack_size;
// offset 96B
        condition_variable cond;            /* used for join */

        enum shift {
            joinable = 0,
            enable_work_stealing = 1,
            pause_work_stealing = 2,
            shutting_down = 3,              // the thread should cancel what is doing, and quit
        };                                  // current job ASAP; not allowed to sleep or block more
                                            // than 10ms, otherwise -1 will be returned and errno == EPERM
        bool is_bit(int i) { return flags & (1<<i); }
        void clear_bit(int i) { flags &= ~(1<<i); }
        void set_bit(int i) { flags |= (1<<i); }
        void set_bit(int i, bool flag) { if (likely(flag)) set_bit(i); else clear_bit(i); }
        bool is_joinable() { return is_bit(shift::joinable); }
        void set_joinable(bool flag = true) { set_bit(shift::joinable, flag); }
        bool is_shutting_down() { return is_bit(shift::shutting_down); }
        void set_shutting_down(bool flag = true) { set_bit(shift::shutting_down, flag); }
        bool allow_work_stealing() {
            auto f = __atomic_load_n(&flags, __ATOMIC_ACQUIRE);
            return (f & (THREAD_ENABLE_WORK_STEALING | THREAD_PAUSE_WORK_STEALING)) ==
                   THREAD_ENABLE_WORK_STEALING;
        }
        // threads still present in a sleepq (idx != -1) must only be resumed
        // by their own vCPU, so they can not be stolen
        bool stealable() { return allow_work_stealing() && idx == -1; }
        int set_error_number() {
            if (likely(error_number)) {
                errno = error_number;
                error_number = 0;
                return -1;
            }
            return 0;
        }

        struct stack_alloc_header {
            uint32_t size;
            uint32_t reserved;
        };

        static_assert(sizeof(stack_alloc_header) == sizeof(uint64_t),
                      "stack_alloc_header size not fit");

        void* stackful_malloc(size_t size) {
            auto ret = stackful_alloc_top;
            stackful_alloc_top += size;
            auto head = (stack_alloc_header*)stackful_alloc_top;
            head->size = size;
            stackful_alloc_top += sizeof(stack_alloc_header);
            return ret;
        }

        void stackful_free(void* ptr) {
            assert(((uint64_t)ptr) < ((uint64_t)stackful_alloc_top));
            auto rc = stackful_alloc_top - sizeof(stack_alloc_header);
            (void)rc;
            assert(ptr == (rc - ((stack_alloc_header*)rc)->size));
            stackful_alloc_top = (char*)ptr;
        }

        void init_main_thread_stack() {
#ifdef __APPLE__
            auto self = pthread_self();
            stack_size = pthread_get_stacksize_np(self);
            stackful_alloc_top = (char*) pthread_get_stackaddr_np(self);
#elif defined(_WIN64)
            ULONG_PTR stack_low, stack_high;
            GetCurrentThreadStackLimits(&stack_low, &stack_high);
            stackful_alloc_top = (char*)stack_low;
            stack_size = stack_high - stack_low;
#elif defined(__linux__)
            pthread_attr_t gattr;
            pthread_getattr_np(pthread_self(), &gattr);
            pthread_attr_getstack(&gattr,
                (void**)&stackful_alloc_top, &stack_size);
            pthread_attr_destroy(&gattr);
#else
            static_assert(false, "unsupported platform");
#endif
        }

        void die() __attribute__((always_inline, noreturn));
        // `waitq_locked` tells that the caller is already holding this->waitq->lock,
        // as photon::spinlock is NOT recursive
        void dequeue_ready_atomic(states newstat = states::READY,
                                  bool waitq_locked = false);
        vcpu_t* get_vcpu() {
            return (vcpu_t*)vcpu;
        }
        bool operator < (const thread &rhs) {
            return this->ts_wakeup < rhs.ts_wakeup;
        }
        void dispose() {
            assert(state == states::DONE);
            // `buf` and `stack_size` will always store on register
            // when calling deallocating.
            ASAN_UNPOISON_STACK(buf, stack_size);
            photon_thread_dealloc(buf, stack_size);
        }
    };

#ifdef __SANITIZE_ADDRESS__
    static void asan_start(void** save, thread* to) {
        void* bottom = to->buf ? to->buf : to->stackful_alloc_top;
        __sanitizer_start_switch_fiber(save, bottom,
                                       to->stack_size);
    }

    static void asan_finish(void* save) {
        __sanitizer_finish_switch_fiber(save, nullptr, nullptr);
    }

#define ASAN_START() asan_finish((void*)nullptr);

#define ASAN_SWITCH(to)      \
        void* __save;                  \
        asan_start(&__save, to);       \
        DEFER({ asan_finish(__save); });

#define ASAN_DIE_SWITCH(to)  \
        asan_start(nullptr, to);

#else
#define ASAN_START(ptr)
#define ASAN_SWITCH(to)
#define ASAN_DIE_SWITCH(to)
#endif

    __attribute__((used, visibility("hidden")))
    void _asan_start() asm("_asan_start");

    void _asan_start() { ASAN_START(); }

    #pragma GCC diagnostic ignored "-Winvalid-offsetof"
    static_assert(offsetof(thread, vcpu) == offsetof(partial_thread, vcpu), "...");
    static_assert(offsetof(thread,  tls) == offsetof(partial_thread,  tls), "...");
    static_assert(offsetof(thread,flags) == offsetof(partial_thread,flags), "...");

    struct thread_list : public intrusive_list<thread>
    {
        spinlock lock;
        thread_list() = default;
        thread_list(thread* head) {
            this->node = head;
        }
        thread* eject_whole_atomic() {
            if (!node) return nullptr;
            SCOPED_LOCK(lock);
            return eject_whole();
        }
        thread* eject_whole() {
            auto p = node;
            node = nullptr;
            return p;
        }
    };

    class SleepQueue
    {
    public:
        std::vector<thread *> q;
        thread* front() const
        {
            assert(!q.empty());
            return q.front();
        }
        bool empty() const
        {
            return q.empty();
        }

        int push(thread *obj)
        {
            q.push_back(obj);
            obj->idx = q.size() - 1;
            up(obj->idx);
            return 0;
        }

        thread* pop_front()
        {
            auto ret = q[0];
            if (q.size() == 1) {
                q.pop_back();
                ret->idx = -1;
                return ret;
            }
            q[0] = q.back();
            q[0]->idx = 0;
            q.pop_back();
            down(0);
            ret->idx = -1;
            return ret;
        }

        int pop(thread *obj)
        {
            auto id = obj->idx;
            if (id == -1) return -1;
            if ((size_t)id == q.size() - 1){
                q.pop_back();
                obj->idx = -1;
                return 0;
            }

            if (q.size() == 1) {
                assert(id == 0);
                q.pop_back();
                obj->idx = -1;
                return 0;
            }
            q[id] = q.back();
            q[id]->idx = id;
            q.pop_back();
            if (!up(id)) down(id);
            obj->idx = -1;
            return 0;
        }

        void update_node(int idx, thread *&obj)
        {
            q[idx] = obj;
            q[idx]->idx = idx;
        }

        // compare m_nodes[idx] with parent node.
        bool up(int idx)
        {
            assert(!q.empty());
            auto tmp = q[idx];
            bool ret = false;
            while (idx != 0){
                auto cmpIdx = (idx - 1) >> 1;
                if (*tmp < *q[cmpIdx]) {
                    update_node(idx, q[cmpIdx]);
                    idx = cmpIdx;
                    ret = true;
                    continue;
                }
                break;
            }
            if (ret) update_node(idx, tmp);
            return ret;
        }

        // compare m_nodes[idx] with child node.
        bool down(int idx)
        {
            assert(!q.empty());
            auto tmp = q[idx];
            size_t cmpIdx = (idx << 1) + 1;
            bool ret = false;
            while (cmpIdx < q.size()) {
                if (cmpIdx + 1 < q.size() && *q[cmpIdx + 1] < *q[cmpIdx]) cmpIdx++;
                if (*q[cmpIdx] < *tmp){
                    update_node(idx, q[cmpIdx]);
                    idx = cmpIdx;
                    cmpIdx = (idx << 1) + 1;
                    ret = true;
                    continue;
                }
                break;
            }
            if (ret) update_node(idx, tmp);
            return ret;
        }
    };

    // A special spinlock that distinguishes a foreground vCPU among
    // background vCPUs, and makes the foreground as fast as possible.
    // Generic spinlock uses atomic exchange to obtain the lock, which
    // depends on bus lock and costs much CPU cycles than this design.
    class asymmetric_spinLock {
        // Keeping both bytes in `vcpu_t`'s hot cache line 0 avoids touching a
        // second cache line on every `AtomicRunQ` critical section.
        std::atomic_bool foreground_locked {false},
                         background_locked {false};

        void wait_while(std::atomic_bool& x) {
            while (unlikely(x.load(std::memory_order_seq_cst))) {
                do { spin_wait(); }
                while(likely(x.load(std::memory_order_relaxed)));
            }
        }

    public:
        void foreground_lock() {
            // Sequential consistency prevents StoreLoad reordering between
            // publishing `foreground_locked` and observing `background_locked`
            // (classic Dekker mutual exclusion with `background_try_lock`).
            foreground_locked.store(true, std::memory_order_seq_cst);

            // wait if (unlikely) background locked
            wait_while(background_locked);
        }
        bool background_try_lock() {
            while(true) {
                // wait if (unlikely) foreground locked
                wait_while(foreground_locked);

                // try lock
                if (background_locked.exchange(true, std::memory_order_seq_cst))
                    return false;   // avoid wait while holding the lock

                // check to make sure it is still unlocked
                if (likely(!foreground_locked.load(std::memory_order_seq_cst)))
                    return true;

                // otherwise release lock, wait, and repeat again
                background_locked.store(false, std::memory_order_release);
                spin_wait();
            }
            return true;
        }
        void foreground_unlock() {
            foreground_locked.store(false, std::memory_order_release);
        }
        void background_unlock() {
            background_locked.store(false, std::memory_order_release);
        }
    };

    struct vcpu_t0 : public vcpu_base {
// offset 16B
        SleepQueue sleepq;  // sizeof(sleepq) should be 24: ptr, size and capcity
// offset 40B
        asymmetric_spinLock runq_lock;
        uint8_t flags = 0;
        uint8_t state = states::RUNNING;
        std::atomic<uint32_t> nthreads{1};
// offset 48B
        thread* idle_worker = nullptr;
        // threads scheduled by other vCPUs are added to standbyq by those vCPUs,
        // then moved to runq later by this vCPU at some proper occasion.
        thread_list standbyq;
    };
    // the should locate in a same cache line, to
    // ensure consistent access from another vcpu
    static_assert(offsetof(vcpu_t0, sleepq) / 64 ==
                  offsetof(vcpu_t0, nthreads) / 64, "");
    struct vcpu_t : public vcpu_t0, intrusive_list_node<vcpu_t> {
// offset 64B
        // vcpu_t *prev, *next;  // embedded in intrusive_list_node
        template<typename T>
        void move_to_standbyq_atomic(T x)
        {
            _move_to_standbyq_atomic(x);
            master_event_engine->cancel_wait();
        }
        void _move_to_standbyq_atomic(thread_list* lst)
        {
            SCOPED_LOCK(standbyq.lock);
            auto head = lst->front();
            auto tail = lst->back();
            standbyq.push_back(std::move(*lst));
            for (auto th = head; th != tail; th = th->next()) {
                assert(this == th->vcpu);
                th->lock.unlock();
            }
            assert(this == tail->vcpu);
            tail->lock.unlock();
        }
        void _move_to_standbyq_atomic(thread* th)
        {
            assert(this == th->vcpu);
            SCOPED_LOCK(standbyq.lock);
            standbyq.push_back(th);
        }

        NullEventEngine _default_event_engine;
        bool is_master_event_engine_default() {
            return &_default_event_engine == master_event_engine;
        }
        void reset_master_event_engine_default() {
            auto& mee = master_event_engine;
            if (&_default_event_engine == mee) return;
            delete mee;
            mee = &_default_event_engine;
        }

        // a spinlock, because try_work_stealing() iterates the list in the idler
        // context, where yielding is not allowed (the runq may contain nothing else)
        static spinlock vcpu_list_lock;    // lock when add, remove, or iterate
        static intrusive_list<vcpu_t, false> pvcpu;
        vcpu_t(uint8_t flags_) {
            flags = flags_;
            master_event_engine = &_default_event_engine;
        }
        void go_online() {  // publish after fully initialized
            SCOPED_LOCK(vcpu_list_lock);
            pvcpu.push_back(this);
        }
        void go_offline() { // by removing this from list
            SCOPED_LOCK(vcpu_list_lock);
            pvcpu.erase(this);
        }
    };
    spinlock vcpu_t::vcpu_list_lock;
    intrusive_list<vcpu_t, false> vcpu_t::pvcpu;

    class RunQ {
    public:
        thread** pc = &CURRENT;
        mutable thread* current;
        RunQ() {
            asm volatile ("" : "=r"(pc) : "0"(pc));
            current = *pc;
        }
    };

    struct Switch { thread *from, *to; };

    class AtomicRunQ : public RunQ {
    public:
        vcpu_t* vcpu;
        mutable asymmetric_spinLock* plock;
        AtomicRunQ(const RunQ& runq = RunQ()) : RunQ(runq) {
            vcpu = current->get_vcpu();
            if (unlikely(vcpu->flags & VCPU_ENABLE_PASSIVE_WORK_STEALING)) {
                (plock = &vcpu->runq_lock) -> foreground_lock();
            } else {
                plock = nullptr;
            }
        }
        mutable bool update_current = false;
        void set_current(thread* th) const {
            current = th;
            update_current = true;
        }
        ~AtomicRunQ() {
            if (update_current)
                *pc = current;
            if (unlikely(plock != nullptr))
                plock->foreground_unlock();
        }
        static void prefetch_context(thread* from, thread* to)
        {
#ifdef CONTEXT_PREFETCHING
            const int CACHE_LINE_SIZE = 64;
            auto f = *from->stack.pointer_ref();
            __builtin_prefetch(f, 1);
            // __builtin_prefetch((char*)f + CACHE_LINE_SIZE, 1);
            auto t = *to->stack.pointer_ref();
            __builtin_prefetch(t, 0);
            // __builtin_prefetch((char*)t + CACHE_LINE_SIZE, 0);
#endif
        }
        Switch remove_current(states new_state) const {
            assert(!current->single());
            auto from = current;
            auto to = from->remove_from_list();
            set_current(to);
            prefetch_context(from, to);
            from->state = new_state;
            to->state = states::RUNNING;
            return {from, to};
        }
        Switch _do_goto(thread* to) const {
            auto from = current;
            prefetch_context(from, to);
            // Leave `from->state == states::RUNNING` until the outgoing RSP is
            // saved and execution has switched onto `to`'s stack (via either
            // `_photon_switch_context_ready` or a `switch_context_defer`
            // callback), so no stealer can resume `from` mid-switch.
            to->state = states::RUNNING;
            set_current(to);
            return {from, to};
        }
        Switch goto_next() const {
            assert(!current->single());
            return _do_goto(current->next());
        }
        Switch try_goto(thread* th) const {
            assert(th->vcpu == vcpu);
            th->remove_from_list();
            current->insert_before(th);
            return _do_goto(th);
        }
        bool single() const {
            return current->single();
        }
        bool size_1or2() const {
            return current->next() == current->prev();
        }
        void insert_tail(thread* th) const {
            current->insert_tail(th);
        }
        void insert_list_before(thread* th) const {
            current->insert_list_before(th);
        }
        void insert_list_before(thread_list& list) const {
            current->insert_list_before(list.node);
            list.node = nullptr;
        }
        void remove_from_list(thread* th) const {
            assert(th->state == states::READY);
            assert(th->vcpu == vcpu);
            assert(th != current);
            th->remove_from_list();
        }
        bool defer_to_new_thread() const {
            auto idle_worker = vcpu->idle_worker;
            if (current->next() == idle_worker) {
                if (idle_worker->next() == current) {
                    // if defer_func is executed in idle_worker and it yields,
                    // photon will be broken. so we should return true and
                    // create a new thread to execute the defer func.
                    return true;
                }

                // postpone idle worker
                auto next = idle_worker->remove_from_list();
                next->insert_after(idle_worker);
            }
            return false;
        }
    };

    inline void thread::dequeue_ready_atomic(states newstat, bool waitq_locked)
    {
        assert("this is not in runq, and this->lock is locked");
        if (waitq) {
            assert(waitq->front());
            SCOPED_LOCK(waitq->lock, (!waitq_locked) * 2);
            waitq->erase(this);
            waitq = nullptr;
        } else {
            assert(this->single());
        }
        state = newstat;
    }

    __thread thread* CURRENT;

    static void spinlock_unlock(void* m_);

    inline void prepare_switch(thread* from, thread* to) {
        assert(from->vcpu == to->vcpu);
        assert(to->state == states::RUNNING);
        auto& cnt = to->get_vcpu()->switch_count;
        (*(uint64_t*)&cnt)++;   // increment of volatile variable is deprecated
    }

    // the offsets are used in _photon_thread_stub() and _photon_switch_context_ready() assembly code
    static_assert(offsetof(thread, arg)   == 0x40, "...");
    static_assert(offsetof(thread, start) == 0x48, "...");
    static_assert(states::READY == 0, "...");
    static_assert(sizeof(std::declval<thread>().state) == sizeof(uint16_t), "...");
    static_assert(offsetof(thread, state) - offsetof(thread, stack) == 0x1c, "...");

#if defined(__has_feature)
#   if __has_feature(thread_sanitizer)
#       ifndef __SANITIZE_THREAD__
#           define __SANITIZE_THREAD__
#       endif
#   endif
#endif

    static void mark_thread_ready(void* th_) {
        auto th = (thread*)th_;
        __atomic_store_n(&th->state, static_cast<uint16_t>(states::READY),
                         __ATOMIC_RELEASE);
    }

    // switch_context() and switch_context_defer() hide a function call inside
    // an asm statement, so the compiler can not see what happens across it:
    // other photon threads run in between, and they may change any register
    // and any memory. So, besides the GPRs, the asm statements must declare
    // as clobbered all the vector / mask / flag registers that are not
    // preserved by the switch, as well as "memory". Otherwise the compiler
    // may keep a value in e.g. %xmm0 across the switch, and get garbage back.
    //
    // Note that the ABI's caller-saved (volatile) registers, e.g. all xmm on
    // x86-64 SysV, are NOT implied clobbered here, as the compiler does not
    // treat an asm statement as a call. Nor does the C++ call of these inline
    // functions help: once inlined, there is no call boundary at all; and
    // even if not, -fipa-ra (enabled at -O2) lets the caller keep values in
    // the volatile registers that the callee, as told by these very clobber
    // lists, does not use. On the other hand, the callee-saved ones (xmm6-15
    // on Win64, v8-v15 on aarch64) must be listed too, as the switch does not
    // save them like a real callee would do.
    //
    // See the GCC manual, Extended Asm, "Clobbers and Scratch Registers", and
    // Optimize Options, "-fipa-ra".
#if defined(__x86_64__)
#ifdef __AVX512F__
#define VECTOR_CLOBBERS_AVX512                                              \
    "xmm16", "xmm17", "xmm18", "xmm19", "xmm20", "xmm21", "xmm22", "xmm23", \
    "xmm24", "xmm25", "xmm26", "xmm27", "xmm28", "xmm29", "xmm30", "xmm31", \
    "k0", "k1", "k2", "k3", "k4", "k5", "k6", "k7",
#else
#define VECTOR_CLOBBERS_AVX512
#endif
#define VECTOR_CLOBBERS VECTOR_CLOBBERS_AVX512                              \
    "xmm0", "xmm1", "xmm2",  "xmm3",  "xmm4",  "xmm5",  "xmm6",  "xmm7",    \
    "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
#elif defined(__aarch64__) || defined(__arm64__)
#ifdef __ARM_FEATURE_SVE
#define VECTOR_CLOBBERS_SVE                                                 \
    "p0", "p1", "p2",  "p3",  "p4",  "p5",  "p6",  "p7",                    \
    "p8", "p9", "p10", "p11", "p12", "p13", "p14", "p15",
#else
#define VECTOR_CLOBBERS_SVE
#endif
#define VECTOR_CLOBBERS VECTOR_CLOBBERS_SVE                                 \
    "v0",  "v1",  "v2",  "v3",  "v4",  "v5",  "v6",  "v7",                  \
    "v8",  "v9",  "v10", "v11", "v12", "v13", "v14", "v15",                 \
    "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",                 \
    "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"
#endif

#if defined(__x86_64__)
#if !defined(_WIN64)
    asm(
DEF_ASM_FUNC(_photon_switch_context) // (void** rdi_to, void** rsi_from)
R"(
        push    %rbp
        mov     %rsp, (%rsi)
        mov     (%rdi), %rsp
        pop     %rbp
        ret
)"

DEF_ASM_FUNC(_photon_switch_context_ready) // (void** rdi_to, void** rsi_from)
R"(
        push    %rbp
        mov     %rsp, (%rsi)
        mov     (%rdi), %rsp
        movw    $0, 0x1c(%rsi)
        pop     %rbp
        ret
)"

DEF_ASM_FUNC(_photon_switch_context_defer) // (void* rdi_arg, void (*rsi_defer)(void*), void** rdx_to, void** rcx_from)
R"(
        push    %rbp
        mov     %rsp, (%rcx)
        mov     (%rdx), %rsp
        pop     %rbp
        jmp     *%rsi
)"

DEF_ASM_FUNC(_photon_switch_context_defer_die) // (void* rdi_arg, void (*rsi_defer)(void*), void** rdx_to_th)
R"(
        mov     (%rdx), %rsp
        pop     %rbp
        jmp     *%rsi
)"

DEF_ASM_FUNC(_photon_thread_stub)
R"(
        mov     %rbp, %rbx
        xor     %rbp, %rbp
)"
#ifdef __SANITIZE_ADDRESS__
R"(
        call _asan_start
)"
#endif
R"(
        mov     0x40(%rbx), %rdi
        movq    %rbp, 0x40(%rbx)
        call    *0x48(%rbx)
        mov     %rax, 0x48(%rbx)
        mov     %rbx, %rdi
        call    _photon_thread_die
)"
    );

    inline void switch_context(thread* from, thread* to) {
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("rsi") = from->stack.pointer_ref();
        register auto t asm("rdi") = _t_;
        asm volatile("call _photon_switch_context"  // (to, from)
                     : "+r"(t), "+r"(f)
                     :  // "0"(t), "1"(f)
                     : "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11",
                       "r12", "r13", "r14", "r15", VECTOR_CLOBBERS, "memory");
    }

    inline void switch_context_defer(thread* from, thread* to,
                                     void (*defer)(void*), void* arg) {
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("rcx") = from->stack.pointer_ref();
        register auto t asm("rdx") = _t_;
        register auto a asm("rdi") = arg;
        register auto d asm("rsi") = defer;
        asm volatile(
            "call _photon_switch_context_defer"  // (arg, defer, to, from)
            : "+r"(t), "+r"(f), "+r"(a), "+r"(d)
            :  // "0"(t), "1"(f), "2"(a), "3"(d)
            : "rax", "rbx", "r8", "r9", "r10", "r11", "r12", "r13", "r14",
              "r15", VECTOR_CLOBBERS, "memory");
    }

    inline void switch_context_ready(thread* from, thread* to) {
#ifdef __SANITIZE_THREAD__
        switch_context_defer(from, to, &mark_thread_ready, from);
#else
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("rsi") = from->stack.pointer_ref();
        register auto t asm("rdi") = _t_;
        asm volatile("call _photon_switch_context_ready"  // (to, from)
                     : "+r"(t), "+r"(f)
                     :  // "0"(t), "1"(f)
                     : "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11",
                       "r12", "r13", "r14", "r15", VECTOR_CLOBBERS, "memory");
#endif
    }
#else // _WIN64
    asm(
DEF_ASM_FUNC(_photon_switch_context) // (void** rcx_to, void** rdx_from)
R"(
        push    %rbp
        mov     %rsp, (%rdx)
        mov     (%rcx), %rsp
        pop     %rbp
        ret
)"

DEF_ASM_FUNC(_photon_switch_context_ready) // (void** rcx_to, void** rdx_from)
R"(
        push    %rbp
        mov     %rsp, (%rdx)
        mov     (%rcx), %rsp
        movw    $0, 0x1c(%rdx)
        pop     %rbp
        ret
)"

DEF_ASM_FUNC(_photon_switch_context_defer) // (void* rcx_arg, void (*rdx_defer)(void*), void** r8_to, void** r9_from)
R"(
        push    %rbp
        mov     %rsp, (%r9)
        mov     (%r8), %rsp
        pop     %rbp
        jmp     *%rdx
)"

DEF_ASM_FUNC(_photon_switch_context_defer_die) // (void* rcx_arg, void (*rdx_defer)(void*), void** r8_to)
R"(
        mov     (%r8), %rsp
        pop     %rbp
        jmp     *%rdx
)"

// Reserve 32 bytes of shadow space for the calls to
// the thread entry and _photon_thread_die.
DEF_ASM_FUNC(_photon_thread_stub)
R"(
        sub     $32, %rsp
        mov     0x40(%rbp), %rcx
        movq    $0, 0x40(%rbp)
        call    *0x48(%rbp)
        mov     %rax, 0x48(%rbp)
        mov     %rbp, %rcx
        call    _photon_thread_die
)"
    );

    inline void switch_context(thread* from, thread* to) {
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("rdx") = from->stack.pointer_ref();
        register auto t asm("rcx") = _t_;
        asm volatile("call _photon_switch_context"  // (to, from)
                     : "+r"(t), "+r"(f)
                     :  // "0"(t), "1"(f)
                     : "rax", "rbx", "rsi", "rdi", "r8", "r9",
                       "r10", "r11", "r12", "r13", "r14", "r15",
                       VECTOR_CLOBBERS, "memory");
    }

    inline void switch_context_defer(thread* from, thread* to,
                                     void (*defer)(void*), void* arg) {
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("r9") = from->stack.pointer_ref();
        register auto t asm("r8") = _t_;
        register auto a asm("rcx") = arg;
        register auto d asm("rdx") = defer;
        asm volatile(
            "call _photon_switch_context_defer"  // (arg, defer, to, from)
            : "+r"(t), "+r"(f), "+r"(a), "+r"(d)
            :  // "0"(t), "1"(f), "2"(a), "3"(d)
            : "rax", "rbx", "rsi", "rdi", "r10",
              "r11", "r12", "r13", "r14", "r15",
              VECTOR_CLOBBERS, "memory");
    }

    inline void switch_context_ready(thread* from, thread* to) {
#ifdef __SANITIZE_THREAD__
        switch_context_defer(from, to, &mark_thread_ready, from);
#else
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("rdx") = from->stack.pointer_ref();
        register auto t asm("rcx") = _t_;
        asm volatile("call _photon_switch_context_ready"  // (to, from)
                     : "+r"(t), "+r"(f)
                     :  // "0"(t), "1"(f)
                     : "rax", "rbx", "rsi", "rdi", "r8", "r9",
                       "r10", "r11", "r12", "r13", "r14", "r15",
                       VECTOR_CLOBBERS, "memory");
#endif
    }
#endif // _WIN64

#elif defined(__aarch64__) || defined(__arm64__)

    asm(
DEF_ASM_FUNC(_photon_switch_context) // (void** x0_from, void** x1_to)
R"(
        stp x29, x30, [sp, #-16]!
        mov x29, sp
        str x29, [x0]
        ldr x29, [x1]
        mov sp, x29
        ldp x29, x30, [sp], #16
        ret
)"

DEF_ASM_FUNC(_photon_switch_context_ready) // (void** x0_from, void** x1_to)
R"(
        stp x29, x30, [sp, #-16]!
        mov x29, sp
        str x29, [x0]
        ldr x29, [x1]
        mov sp, x29
        add x2, x0, #0x1c
        stlrh wzr, [x2]
        ldp x29, x30, [sp], #16
        ret
)"

DEF_ASM_FUNC(_photon_switch_context_defer) // (void* x0_arg, void (*x1_defer)(void*), void** x2_to, void** x3_from)
R"(
        stp x29, x30, [sp, #-16]!
        mov x29, sp
        str x29, [x3]
        ldr x29, [x2]
        mov sp, x29
        ldp x29, x30, [sp], #16
        br x1
)"

DEF_ASM_FUNC(_photon_switch_context_defer_die) // (void* x0_arg, void (*x1_defer)(void*), void** x2_to_th)
R"(
        ldr x29, [x2]
        mov sp, x29
        ldp x29, x30, [sp], #16
        br x1
)"

DEF_ASM_FUNC(_photon_thread_stub)
R"(
        mov x28, x29
        mov x29, xzr
)"
#ifdef __SANITIZE_ADDRESS__
R"(
        bl _asan_start           //; asan_start()
)"
#endif
R"(
        ldp x0, x1, [x28, #0x40] //; load arg, start into x0, x1
        str xzr, [x28, #0x40]    //; set arg as 0
        blr x1                   //; start(x0)
        str x0, [x28, #0x48]     //; retval = result
        mov x0, x28              //; move th to x0
        b _photon_thread_die     //; _photon_thread_die(th)
)"
    );

#ifdef __clang__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winline-asm"
#endif

    inline void switch_context(thread* from, thread* to) {
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("x0") = from->stack.pointer_ref();
        register auto t asm("x1") = _t_;
        asm volatile("bl _photon_switch_context"
                     : "+r"(t), "+r"(f)
                     :  // "0"(t), "1"(f)
                     :  // Callee saved register, make it as clobber to save
                     "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26",
                     "x27", "x28", "x29", "x30",
                     // Caller saved register, might change, should save
                     "x2", "x3", "x4", "x5", "x6", "x7", "x8",
                     // Corouptable register, may change ,should save
                     "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
                     "x17", "x18", VECTOR_CLOBBERS, "cc", "memory");
    }

    inline void switch_context_defer(thread* from, thread* to,
                                     void (*defer)(void*), void* arg) {
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("x3") = from->stack.pointer_ref();
        register auto t asm("x2") = _t_;
        register auto d asm("x1") = defer;
        register auto a asm("x0") = arg;
        asm volatile("bl _photon_switch_context_defer"
                     : "+r"(t), "+r"(f), "+r"(a), "+r"(d)
                     :  // "0"(t), "1"(f), "2"(a), "3"(d)
                     : "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26",
                       "x27", "x28", "x29", "x30", "x4", "x5", "x6", "x7", "x8",
                       "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
                       "x17", "x18", VECTOR_CLOBBERS, "cc", "memory");
    }

    inline void switch_context_ready(thread* from, thread* to) {
#ifdef __SANITIZE_THREAD__
        switch_context_defer(from, to, &mark_thread_ready, from);
#else
        ASAN_SWITCH(to);
        prepare_switch(from, to);
        auto _t_ = to->stack.pointer_ref();
        register auto f asm("x0") = from->stack.pointer_ref();
        register auto t asm("x1") = _t_;
        asm volatile("bl _photon_switch_context_ready"
                     : "+r"(t), "+r"(f)
                     :  // "0"(t), "1"(f)
                     : "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26",
                       "x27", "x28", "x29", "x30", "x2", "x3", "x4", "x5", "x6",
                       "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                       "x15", "x16", "x17", "x18", VECTOR_CLOBBERS, "cc", "memory");
#endif
    }
#ifdef __clang__
#pragma GCC diagnostic pop
#endif

#endif  // x86 or arm

    extern "C" __attribute__((noreturn))
    void _photon_switch_context_defer_die(void* arg, uint64_t defer_func_addr, void** to)
    asm("_photon_switch_context_defer_die");

    __attribute__((noreturn))
    inline void thread::die() {
        deallocate_tls(&tls);
        // if CURRENT is idle stub and during vcpu_fini
        // main thread waiting for idle stub joining, now idle might be only
        // thread in run-queue. To keep going, wake up waiter before remove
        // current from run-queue.
        lock.lock();
        state = states::DONE;
        cond.notify_one();
        get_vcpu()->nthreads--;
        auto sw = AtomicRunQ().remove_current(states::DONE);
        assert(this == sw.from);
        uint64_t func;
        void* arg;
        if (!is_joinable()) {
            auto f = &thread::dispose;
            func = (uint64_t&)f;
            arg = this;
        } else {
            func = (uint64_t)&spinlock_unlock;
            arg = &lock;
        }
        auto ref = sw.to->stack.pointer_ref();
        ASAN_DIE_SWITCH(sw.to);
        _photon_switch_context_defer_die(arg, func, ref);
        __builtin_unreachable();
    }

    extern "C" __attribute__((noreturn, used, visibility("hidden")))
    void _photon_thread_die(thread* th) asm("_photon_thread_die");
    void _photon_thread_die(thread* th) {
        assert(th == CURRENT);
        th->die();
        __builtin_unreachable();
    }

    // the function is written in assembly to make use of the fact
    // that CURRENT is passed in via rbp/x29 as the first argument,
    // eliminating a TLS access.
    extern "C" __attribute__((noreturn))
    void _photon_thread_stub() asm("_photon_thread_stub");

    thread* thread_create(thread_entry start, void* arg, uint64_t stack_size,
                uint32_t reserved_space, uint64_t flags) {
        if (!stack_size)
            stack_size = DEFAULT_STACK_SIZE;
        if (unlikely((uint64_t)reserved_space > stack_size / 2))
            LOG_ERROR_RETURN(EINVAL, nullptr, VALUE(reserved_space), "must be <= half of ", VALUE(stack_size));
        uint64_t FLAGS = THREAD_JOINABLE | THREAD_ENABLE_WORK_STEALING;
        if (unlikely(flags & ~FLAGS))
            LOG_ERRNO_RETURN(EINVAL, nullptr, "invalid flags", HEX(flags));
        RunQ rq;
        if (unlikely(!rq.current))
            LOG_ERROR_RETURN(ENOSYS, nullptr, "Photon not initialized in this vCPU (OS thread)");
        thread_local uint64_t random_index = 0;
        size_t randomizer = (random_index++ % 512) * 8;
        // stack contains struct, randomizer space, and reserved_space
        size_t least_stack_size = sizeof(thread) + randomizer + 63 + reserved_space;
        // at least a whole page for mprotect
        least_stack_size += PAGE_SIZE;
        // and make sure it's at least 16K and aligned to page size
        least_stack_size = align_up(std::max(size_t(16ULL * 1024), least_stack_size), PAGE_SIZE);
        stack_size = align_up(stack_size, PAGE_SIZE);
        if (unlikely(stack_size < least_stack_size)) {
            LOG_WARN(VALUE(stack_size), " is less than minimal value `, use the minimal value instead", least_stack_size);
            stack_size = least_stack_size;
        }
        char* ptr = (char*)photon_thread_alloc(stack_size);
        if (unlikely(!ptr))
            LOG_ERROR_RETURN(ENOMEM, nullptr, "stack allocation failed");
        uint64_t p = (uint64_t)ptr + stack_size - sizeof(thread) - randomizer;
        p = align_down(p, 64);
        auto th = new ((char*)p) thread;
        th->buf = ptr;
        th->stackful_alloc_top = ptr + PAGE_SIZE;
        th->start = start;
        th->stack_size = stack_size;
        th->arg = arg;
        th->flags = flags;
        auto sp = align_down(p - reserved_space, 64);
        th->stack.init((void*)sp, &_photon_thread_stub, th);
        AtomicRunQ arq(rq);
        th->vcpu = arq.vcpu;
        arq.vcpu->nthreads++;
        arq.insert_tail(th);
        return th;
    }

#if defined(__x86_64__) && defined(__linux__) && defined(ENABLE_MIMIC_VDSO)
#include <sys/auxv.h>
    struct MimicVDSOTimeX86 {
        static constexpr size_t BASETIME_MAX = 12;
        static constexpr size_t REALTIME_CLOCK = 2;
        static constexpr size_t US_PER_SEC = 1ULL * 1000 * 1000;
        static constexpr size_t NS_PER_US = 1ULL * 1000;

        struct vgtod_ts {
            volatile uint64_t sec;
            volatile uint64_t nsec;
        };

        struct vgtod_data {
            unsigned int seq;

            int vclock_mode;
            volatile uint64_t cycle_last;
            uint64_t mask;
            uint32_t mult;
            uint32_t shift;

            struct vgtod_ts basetime[BASETIME_MAX];

            int tz_minuteswest;
            int tz_dsttime;
        };

        vgtod_data* vp = nullptr;
        uint64_t last_now = 0;

        MimicVDSOTimeX86() {
            vp = get_vvar_addr();
        }

        static vgtod_data* get_vvar_addr() {
            // quickly parse /proc/self/maps to find [vvar] mapping
            auto mmapsfile = fopen("/proc/self/maps", "r");
            if (!mmapsfile) {
                return nullptr;
            }
            DEFER(fclose(mmapsfile));
            size_t len = 0;
            char* line = nullptr;
            // getline will alloc buffer and realloc when line point to nullptr
            // so always free before return once
            DEFER(free(line));
            while ((getline(&line, &len, mmapsfile)) != EOF) {
                if (strstr(line, "[vvar]"))
                    return (vgtod_data*)(strtol(line, NULL, 16) + 0x80);
            }
            return nullptr;
        }

        __attribute__((always_inline)) static inline uint64_t rdtsc64() {
            uint32_t low, hi;
            asm volatile("rdtsc" : "=a"(low), "=d"(hi) : :);
            return ((uint64_t)hi << 32) | low;
        }

        operator bool() const { return vp; }

        uint64_t get_now(bool accurate = false) {
            if (!vp) {
                return -1;
            }
            uint64_t sec, ns, last;
            do {
                last = vp->cycle_last;
                sec = vp->basetime[REALTIME_CLOCK].sec;
                ns = vp->basetime[REALTIME_CLOCK].nsec;
            } while (unlikely(last != vp->cycle_last));
            if (unlikely(accurate)) {
                auto rns = ns;
                auto cycles = rdtsc64();
                if (likely(cycles > last))
                    rns += ((cycles - last) * vp->mult) >> vp->shift;
                return last_now = sec * US_PER_SEC + rns / NS_PER_US;
            }
            auto ret = sec * US_PER_SEC + ns / NS_PER_US;
            if (ret < last_now) return last_now;
            return last_now = ret;
        }
    } __mimic_vdso_time_x86;
#endif

    volatile uint64_t now;
    static std::atomic<pthread_t> ts_updater(0);
    static inline uint64_t update_now()
    {
#if defined(__x86_64__) && defined(__linux__) && defined(ENABLE_MIMIC_VDSO)
        if (likely(__mimic_vdso_time_x86))
            return photon::now = __mimic_vdso_time_x86.get_now();
#endif
        struct timespec tv;
#ifdef CLOCK_BOOTTIME
        clock_gettime(CLOCK_BOOTTIME, &tv);
#else
        clock_gettime(CLOCK_MONOTONIC, &tv);
#endif
        auto _now = tv.tv_sec * 1000ull * 1000ull + tv.tv_nsec / 1000ull;
        now = _now;     // can not ```return now = ...;``` in debug
        return _now;    // mode because ```now``` is a volatile variable
    }
    __attribute__((always_inline))
    static inline uint32_t _rdtsc()
    {
    #if defined(__x86_64__)
        uint32_t low, hi;
        asm volatile(
            "rdtsc"
            : "=a"(low), "=d"(hi)
            :
            :);
        // assume working in 2Ghz, therefore 1ms ~ 2M = 1<<21
        // keep higher bits of tsc is enough
        return (hi << 12) | (low >> 20);
    #elif defined(__aarch64__)
        uint64_t val;
        uint64_t freq;
        asm volatile("mrs %0, cntvct_el0" : "=r" (val));
        asm volatile("mrs %0, cntfrq_el0" : "=r" (freq));
        // cycles * microsec_per_sec / frequency = microsec
        return (val << 10) / freq;
    #endif
    }
    static uint32_t last_tsc = 0;
    static inline bool if_update_now(bool accurate = false) {
#if defined(__x86_64__) && defined(__linux__) && defined(ENABLE_MIMIC_VDSO)
        if (likely(__mimic_vdso_time_x86)) {
            return photon::now = __mimic_vdso_time_x86.get_now(accurate);
        }
#endif
        if (likely(ts_updater.load(std::memory_order_relaxed))) {
            return true;
        }
        if (unlikely(accurate)) {
            update_now();
            return true;
        }
        uint32_t tsc = _rdtsc();
        if (unlikely(last_tsc != tsc)) {
            last_tsc = tsc;
            update_now();
            return true;
        }
        return false;
    }
    uint64_t __update_now() {
        last_tsc = _rdtsc();
        return update_now();
    }
    int timestamp_updater_init() {
        if (!ts_updater) {
            std::thread([&]{
                pthread_t current_tid = pthread_self(), pid = 0;
                if (!ts_updater.compare_exchange_weak(pid, current_tid, std::memory_order_acq_rel))
                    return;
                while (current_tid == ts_updater.load(std::memory_order_relaxed)) {
                    usleep(500);
                    update_now();
                }
            }).detach();
            return 0;
        }
        LOG_WARN("Timestamp updater already started");
        return -1;
    }
    int timestamp_updater_fini() {
        if (ts_updater.load()) {
            ts_updater = 0;
            return 0;
        }
        LOG_WARN("Timestamp updater not launch or already stopped");
        return -1;
    }

    inline __attribute__((always_inline))
    int resume_threads_inlined(vcpu_t* vcpu, const RunQ& runq)
    {
        int count = 0;
        thread_list list;
        auto& standbyq = vcpu->standbyq;
        auto& sleepq = vcpu->sleepq;
        // threads interrupted by other vcpus were not popped from sleepq
        if ((list.node = standbyq.eject_whole_atomic())) {
            for (auto th: list) {
                assert(th->state == states::STANDBY);
                th->state = states::READY;
                sleepq.pop(th);
                count++;
            }
        }
        if (likely(sleepq.empty())) {
            if (!count) return 0;
            else goto insert_list;
        }
        if_update_now();
        do {
            auto th = sleepq.front();
            if (th->ts_wakeup > now) break;
            SCOPED_LOCK(th->lock);
            sleepq.pop_front();
            if (likely(th->state == states::SLEEPING)) {
                th->dequeue_ready_atomic();
                list.push_back(th);
                count++;
            } else assert(({ // th got interrupted just after standbyq.eject_whole_atomic()
                SCOPED_LOCK(standbyq.lock);      // we should leave it in standbyq
                th->state == states::STANDBY &&  // and process it in batch next time
                standbyq.contains(th);
            }));
        } while(!sleepq.empty());
        if (count) {
insert_list:
            AtomicRunQ(runq).insert_list_before(list);
        }
        return count;
    }
    __attribute__((noinline))
    static int resume_threads(vcpu_t* vcpu, const RunQ& runq) {
        return resume_threads_inlined(vcpu, runq);
    }

    states thread_stat(thread* th)
    {
        return (states) th->state;
    }

    int thread_yield()
    {
        RunQ rq;
        if_update_now();
        rq.current->error_number = 0;
        Switch sw;
        {
            AtomicRunQ arq(rq);
            // Under passive work-stealing, another vCPU may have stolen the
            // last READY thread(s) from this vCPU's runq between idler's check
            // and entering `thread_yield()`.
            if (unlikely(arq.single())) {
                return 0;
            }
            sw = arq.goto_next();
        }
        switch_context_ready(sw.from, sw.to);
        return rq.current->error_number;
    }

    __attribute__((noinline))
    void thread_yield_fast() {
        Switch sw;
        {
            AtomicRunQ arq;
            if (unlikely(arq.single())) {
                return;
            }
            sw = arq.goto_next();
        }
        switch_context_ready(sw.from, sw.to);
    }

    int thread_yield_to(thread* th) {
        if (unlikely(th == nullptr)) { // yield to any thread
            return thread_yield();
        }
        RunQ rq;
        if (unlikely(th == rq.current)) { // yield to current should just update time
            if_update_now();
            return 0;
        }
        auto vcpu = rq.current->get_vcpu();
        if (unlikely((vcpu_t*)__atomic_load_n(&th->vcpu, __ATOMIC_ACQUIRE) != vcpu))
            LOG_ERROR_RETURN(EINVAL, -1, "target thread ` must be run by the same vcpu as CURRENT!", th);
        auto st = __atomic_load_n(&th->state, __ATOMIC_ACQUIRE);
        if (unlikely(st != states::READY && st != states::STANDBY))
            LOG_ERROR_RETURN(EINVAL, -1, "target thread ` must be READY!", th);

        Switch sw;
        if (unlikely(vcpu->flags & VCPU_ENABLE_PASSIVE_WORK_STEALING)) {
            for (;;) {
                if (unlikely(st == states::STANDBY)) {
                    while ((vcpu_t*)__atomic_load_n(&th->vcpu, __ATOMIC_ACQUIRE) == vcpu &&
                           __atomic_load_n(&th->state, __ATOMIC_ACQUIRE) == states::STANDBY) {
                        if (resume_threads(vcpu, rq) == 0)
                            spin_wait();
                    }
                }
                SCOPED_LOCK(th->lock);
                if (unlikely(th->vcpu != vcpu)) {
                    if_update_now();
                    return 0;
                }
                st = __atomic_load_n(&th->state, __ATOMIC_ACQUIRE);
                if (unlikely(st == states::STANDBY))
                    continue;
                if (unlikely(st != states::READY)) {
                    if_update_now();
                    return 0;
                }
                AtomicRunQ arq(rq);
                sw = (arq.current->next() == th) ? arq.goto_next() : arq.try_goto(th);
                break;
            }
        } else {
            if (unlikely(st == states::STANDBY)) {
                while (__atomic_load_n(&th->state, __ATOMIC_ACQUIRE) == states::STANDBY) {
                    if (resume_threads(vcpu, rq) == 0)
                        spin_wait();
                }
                assert(th->state == states::READY);
            }
            AtomicRunQ arq(rq);
            sw = (arq.current->next() == th) ? arq.goto_next() : arq.try_goto(th);
        }
        if_update_now();
        rq.current->error_number = 0;
        switch_context_ready(sw.from, sw.to);
        return rq.current->error_number;
    }

    __attribute__((always_inline)) inline
    Switch prepare_usleep(Timeout timeout, thread_list* waitq, RunQ rq = {})
    {
        spinlock* waitq_lock = waitq ? &waitq->lock : nullptr;
        SCOPED_LOCK(waitq_lock, ((bool) waitq) * 2);
        SCOPED_LOCK(rq.current->lock);
        assert(!AtomicRunQ(rq).single());
        auto sw = AtomicRunQ(rq).remove_current(states::SLEEPING);
        if (waitq) {
            waitq->push_back(sw.from);
            sw.from->waitq = waitq;
        }
        if_update_now(true);
        sw.from->ts_wakeup = timeout.expiration();
        sw.from->get_vcpu()->sleepq.push(sw.from);
        return sw;
    }
    inline int yield_as_sleep() {
        int ret = thread_yield();
        if (unlikely(ret)) { errno = ret; return -1; }
        return 0;
    }
    // returns 0 if slept well (at lease `useconds`), -1 otherwise
    static int thread_usleep(Timeout timeout, thread_list* waitq)
    {
        if (unlikely(timeout.expired())) {
            return yield_as_sleep();
        }

        auto r = prepare_usleep(timeout, waitq);
        switch_context(r.from, r.to);
        assert(r.from->waitq == nullptr);
        return r.from->set_error_number();
    }

    static int thread_usleep_defer(Timeout timeout,
        thread_list* waitq, defer_func defer, void* defer_arg)
    {
        auto r = prepare_usleep(timeout, waitq);
        switch_context_defer(r.from, r.to, defer, defer_arg);
        assert(r.from->waitq == nullptr);
        return r.from->set_error_number();
    }

    __attribute__((noinline))
    static int do_thread_usleep_defer(Timeout timeout,
            defer_func defer, void* defer_arg, RunQ rq) {
        auto r = prepare_usleep(timeout, nullptr, rq);
        switch_context_defer(r.from, r.to, defer, defer_arg);
        assert(r.from->waitq == nullptr);
        return r.from->set_error_number();
    }
    static int do_shutdown_usleep_defer(Timeout timeout,
                defer_func defer, void* defer_arg, RunQ rq) {
        timeout.timeout_at_most(10 * 1000);
        int ret = do_thread_usleep_defer(timeout, defer, defer_arg, rq);
        if (ret >= 0)
            errno = EPERM;
        return -1;
    }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
    int thread_usleep_defer(Timeout timeout, defer_func defer, void* defer_arg) {
        RunQ rq;
        if (unlikely(!rq.current))
            LOG_ERROR_RETURN(ENOSYS, -1, "Photon not initialized in this thread");
        if (unlikely(AtomicRunQ(rq).defer_to_new_thread())) {
            thread_create((thread_entry&)defer, defer_arg);
            return thread_usleep(timeout);
        }
        if (unlikely(rq.current->is_shutting_down()))
            return do_shutdown_usleep_defer(timeout, defer, defer_arg, rq);
        return do_thread_usleep_defer(timeout, defer, defer_arg, rq);
    }
#pragma GCC diagnostic pop

    __attribute__((noinline))
    static int do_thread_usleep(Timeout timeout, RunQ rq) {
        auto r = prepare_usleep(timeout, nullptr, rq);
        switch_context(r.from, r.to);
        assert(r.from->waitq == nullptr);
        return r.from->set_error_number();
    }
    static int do_shutdown_usleep(Timeout timeout, RunQ rq) {
        timeout.timeout_at_most(10 * 1000);
        int ret = do_thread_usleep(timeout, rq);
        if (ret >= 0)
            errno = EPERM;
        return -1;
    }
    int thread_usleep(Timeout timeout) {
        RunQ rq;
        if (unlikely(!rq.current))
            LOG_ERROR_RETURN(ENOSYS, -1, "Photon not initialized in this thread");
        if (unlikely(timeout.expired()))
            return yield_as_sleep();
        if (unlikely(rq.current->is_shutting_down()))
            return do_shutdown_usleep(timeout, rq);
        return do_thread_usleep(timeout, rq);
    }

    static void prelocked_thread_interrupt(thread* th, int error_number,
                                           bool waitq_locked = false)
    {
        vcpu_t* vcpu = th->get_vcpu();
        assert(th && th->state == states::SLEEPING);
        assert("th->lock is locked");
        assert(th != CURRENT);
        th->error_number = error_number;
        RunQ rq;
        if (unlikely(!rq.current || vcpu != rq.current->get_vcpu())) {
            th->dequeue_ready_atomic(states::STANDBY, waitq_locked);
            vcpu->move_to_standbyq_atomic(th);
        } else {
            th->dequeue_ready_atomic(states::READY, waitq_locked);
            vcpu->sleepq.pop(th);
            AtomicRunQ(rq).insert_tail(th);
        }
    }
    void thread_interrupt(thread* th, int error_number)
    {
        if (unlikely(!th))
            LOG_ERROR_RETURN(EINVAL, , "invalid parameter");
        auto state = th->state;
        if (unlikely(state != states::SLEEPING)) {
        out: // may have thread_yield()-ed
            if (state == states::READY && th->error_number == 0)
                th->error_number = error_number;
            return;
        }
        SCOPED_LOCK(th->lock);
        state = th->state;
        if (unlikely(state != states::SLEEPING)) goto out;

        prelocked_thread_interrupt(th, error_number);
    }

    static void do_stack_pages_gc(void* arg) {
#if !defined(_WIN64) && !defined(__aarch64__)
        auto th = (thread*)arg;
        assert(th->vcpu == CURRENT->vcpu);
        auto buf = th->buf;
        if (buf == nullptr) {
            // th is the main thread of the vcpu
            return;
        }
        auto rsp = (char*)th->stack._ptr;
        auto len = align_down(rsp - buf, PAGE_SIZE);
        madvise(buf, len, MADV_DONTNEED);
#endif
    }

    static void do_stack_pages_gc_ready(void* arg) {
        do_stack_pages_gc(arg);
        mark_thread_ready(arg);
    }

    int stack_pages_gc(thread* th) {
        if (unlikely(!th))
            LOG_ERROR_RETURN(EINVAL, -1, "target thread must be specified");
        RunQ rq;
        if (unlikely(!rq.current))
            LOG_ERROR_RETURN(ENOSYS, -1, "Photon not initialized in this thread");
        auto vcpu = rq.current->get_vcpu();
        if (th == rq.current) {
            Switch sw;
            {
                AtomicRunQ arq(rq);
                if (unlikely(arq.single()))
                    return 0;
                sw = arq.goto_next();
            }
            switch_context_defer(th, sw.to, &do_stack_pages_gc_ready, th);
            return 0;
        }
        SCOPED_LOCK(th->lock);
        if (unlikely(th->vcpu != vcpu))
            LOG_ERROR_RETURN(EINVAL, -1, "target thread ` must be run on CURRENT vCPU", th);
        auto st = __atomic_load_n(&th->state, __ATOMIC_ACQUIRE);
        if (unlikely(st != states::READY && st != states::SLEEPING && st != states::STANDBY))
            LOG_ERROR_RETURN(EINVAL, -1, "target thread ` cannot be GCed in ", th, VALUE(st));
        do_stack_pages_gc(th);
        return 0;
    }

    template<typename T, typename PT = T*> inline
    T* indirect_lock(volatile PT* ppt, T* end)
    {
    again:
        T* x = *ppt;
        if (!x || x == end)
            return nullptr;
        x->lock.lock();
        if (x == *ppt)
            return x;
        x->lock.unlock();
        goto again;
    }
    inline thread* indirect_lock(thread** ppt)
    {
        return indirect_lock<thread>(ppt, nullptr);
    }
    join_handle* thread_enable_join(thread* th, bool flag)
    {
        th->set_joinable(flag);
        return (join_handle*)th;
    }

    void* thread_join(join_handle* jh) {
        auto th = (thread*)jh;
        assert(th->is_joinable());
        if (!th->is_joinable())
            LOG_ERROR_RETURN(ENOSYS, nullptr, "join is not enabled for thread ", th);

        th->lock.lock();
        while (th->state != states::DONE) {
            th->cond.wait(th->lock);
        }
        auto retval = th->retval;
        th->dispose();
        return retval;
    }
    inline void thread_join(thread* th)
    {
        thread_join((join_handle*)th);
    }
    void thread_exit(void* retval) {
        CURRENT->retval = retval;
        _photon_thread_die(CURRENT);
    }

    int thread_shutdown(thread* th, bool flag)
    {
        if (!th)
            LOG_ERROR_RETURN(EINVAL, -1, "invalid thread");

        th->set_shutting_down(flag);
        if (th->state == states::SLEEPING)
            thread_interrupt(th, EPERM);
        return 0;
    }

    uint64_t threads_create_join(uint64_t n,
        thread_entry start, void* arg, uint64_t stack_size)
    {
        if (n == 0) return 0;
        thread* threads[32];
        thread** pthreads = threads;
        std::vector<thread*> _threads;
        if (n > 32)
        {
            _threads.resize(n);
            pthreads = &_threads[0];
        }
        uint64_t created = 0;
        for (uint64_t i = 0; i < n; ++i)
        {
            auto th = thread_create(start, arg, stack_size);
            if (!th) break;
            thread_enable_join(th);
            pthreads[created++] = th;
        }
        for (uint64_t i = 0; i < created; ++i) {
            thread_join(pthreads[i]);
        }
        return created;
    }

    void Timer::stub()
    {
        auto timeout = _default_timeout;
        do {
        again:
            _waiting = true;
            _wait_ready.notify_all();
            int ret = thread_usleep(timeout);
            _waiting = false;
            if (ret < 0)
            {
                int e = errno;
                if (e == ECANCELED) {
                    break;
                } else if (e == EAGAIN) {
                    timeout = _reset_timeout;
                    goto again;
                }
                else assert(false);
            }

            timeout = _on_timer.fire();
            if (!timeout)
                timeout = _default_timeout;
        } while(_repeating);
    }
    void* Timer::_stub(void* _this)
    {
        static_cast<Timer*>(_this)->stub();
        return nullptr;
    }

    int ticket_spinlock::lock() {
        const auto ticket = next.fetch_add(1, std::memory_order_relaxed);
        while (serv.load(std::memory_order_acquire) != ticket) {
#ifdef __aarch64__
            asm volatile("isb" : : : "memory");
#else
            _mm_pause();
#endif
        }
        return 0;
    }

    void ticket_spinlock::unlock() {
        const auto successor = serv.load(std::memory_order_relaxed) + 1;
        serv.store(successor, std::memory_order_release);
    }

    struct qspinlock::holder {
        std::atomic<holder*> next { nullptr };
        std::atomic<bool> got_lock { false };
    };
    static thread_local qspinlock::holder qslholder;
    int qspinlock::try_lock() {
        holder* expected = nullptr;
        bool ok = _owner_tail.compare_exchange_strong(expected,
                        &qslholder, std::memory_order_acq_rel);
        return int(ok) - 1;
    }
    int qspinlock::lock() {
        // forbid gcc to silly update h
        auto h = &qslholder; asm volatile("": "+r"(h));
        assert(h->next == nullptr);
        auto old_tail = _owner_tail.exchange(h, std::memory_order_acq_rel);
        if (!old_tail) return 0;

        h->got_lock.store(false, std::memory_order_relaxed);
        assert(old_tail->next.load(std::memory_order_acquire) == nullptr);
        old_tail->next.store(h, std::memory_order_release);
        do { spin_wait(); }
        while (h->got_lock.load(std::memory_order_acquire) == false);
        return 0;
    }
    void qspinlock::unlock() {
        // forbid gcc to silly update h
        auto h = &qslholder; asm volatile("": "+r"(h));
        while(true) {
            auto next = h->next.load(std::memory_order_acquire);
            if (next) { // resume the next waiter, if there is one
                h->next.store(nullptr, std::memory_order_release);
                next->got_lock.store(true, std::memory_order_release);
                return;
            } else {    // do unlock if there is no waiter
                auto expected = h;
                if (_owner_tail.compare_exchange_strong(expected,
                    nullptr, std::memory_order_acq_rel)) return;
                spin_wait();    // unlock failed, wait and try again
            }
        }
    }

    inline int waitq_translate_errno(int ret)
    {
        auto perrno = &errno;
        if (ret == 0)
        {
            *perrno = ETIMEDOUT;
            return -1;
        }
        return (*perrno == -1) ? 0 : -1;
    }
    int waitq::wait(Timeout timeout)
    {
        static_assert(sizeof(q) == sizeof(thread_list), "...");
        auto lst = (thread_list*)&q;
        int ret = thread_usleep(timeout, lst);
        return waitq_translate_errno(ret);
    }
    int waitq::wait_defer(Timeout timeout, void(*defer)(void*), void* arg) {
        static_assert(sizeof(q) == sizeof(thread_list), "...");
        auto lst = (thread_list*)&q;
        int ret = thread_usleep_defer(timeout, lst, defer, arg);
        return waitq_translate_errno(ret);
    }

/*
    void waitq::resume(thread* th, int error_number)
    {
        auto lst = (thread_list*)&q;
        assert(th->waitq == lst);
        if (!th || !q || th->waitq != lst)
            LOG_ERROR_RETURN(EINVAL, , " invalid arguement ", VALUE(th));

        thread_interrupt(th, error_number); // may update q
    }
*/
    struct ScopedLockHead
    {
        thread* _th;
        ScopedLockHead(waitq* waitq) :
            _th(indirect_lock(&waitq->q.th)) { }
        operator thread*()   { return _th; }
        thread* operator->() { return _th; }
        ~ScopedLockHead()    { if (_th) _th->lock.unlock(); }
    };
    thread* waitq::resume_one(int error_number)
    {
        ScopedLockHead h(this);
        if (h)
        {
            assert(h->waitq == (thread_list*)this);
            prelocked_thread_interrupt(h, error_number);
            // assert(h->waitq == nullptr);
            assert(this->q.th != h);
        }
        return h;
    }
    int waitq::resume_all(int error_number)
    {
        int r = 0;
        while (resume_one(error_number) != 0) r++;
        return r;
        // auto lst = (thread_list*)&q;
        // return thread_list_interrupt(lst, error_number);
    }
    static void spinlock_unlock(void* s_)
    {
        auto splock = (spinlock*)s_;
        splock->unlock();
    }
    int mutex::lock(Timeout timeout) {
        if (try_lock() == 0) return 0;
        for (auto re = retries; re; --re) {
            int ret = thread_yield();
            if (unlikely(ret)) { errno = ret; return -1; }
            if (try_lock() == 0) return 0;
        }
    again:
        splock.lock();
        if (try_lock() == 0) {
            splock.unlock();
            return 0;
        }

        if (timeout.expired()) {
            errno = ETIMEDOUT;
            splock.unlock();
            return -1;
        }

        int ret = thread_usleep_defer(timeout,
            (thread_list*)&q, &spinlock_unlock, &splock);
        if (likely(ret < 0 && errno == -1)) {
            auto o = owner.load(std::memory_order_acquire);
            if (unlikely(o != CURRENT)) { assert(_contending); goto again; }
        }
        return waitq_translate_errno(ret);
    }
    int mutex::try_lock()
    {
        thread* ptr = nullptr;
        bool ret = owner.compare_exchange_strong(ptr, CURRENT,
            std::memory_order_acq_rel, std::memory_order_relaxed);
        return (int)ret - 1;
    }
    inline void do_mutex_unlock(mutex* m)
    {
        SCOPED_LOCK(m->splock);
        ScopedLockHead h(m);
        m->owner.store(unlikely(m->_contending) ? nullptr : (thread*)h);
        if (h)
            prelocked_thread_interrupt(h, -1);
    }
    static void mutex_unlock(void* m_)
    {
        if (!m_) return;
        auto m = (mutex*)m_;
        assert(m->owner);   // should be locked
        do_mutex_unlock(m);
    }
    void mutex::unlock()
    {
        auto th = owner.load();
        if (unlikely(!th)) {
            if (unlikely(!CURRENT))
                return;
            LOG_ERROR_RETURN(EINVAL, , "the mutex was not locked");
        }
        if (unlikely(th != CURRENT))
            LOG_ERROR_RETURN(EINVAL, , "the mutex was not locked by current thread");
        do_mutex_unlock(this);
    }

    int recursive_mutex::lock(Timeout timeout) {
        if (owner == CURRENT || mutex::lock(timeout) == 0) {
            recursive_count++;
            return 0;
        }
        return -1;
    }

    int recursive_mutex::try_lock() {
        if (owner == CURRENT || mutex::try_lock() == 0) {
            recursive_count++;
            return 0;
        }
        return -1;
    }

    void recursive_mutex::unlock() {
        auto th = owner.load();
        if (!th) {
            LOG_ERROR_RETURN(EINVAL, , "the mutex was not locked");
        }
        if (th != CURRENT) {
            LOG_ERROR_RETURN(EINVAL, , "the mutex was not locked by current thread");
        }
        if (--recursive_count > 0) {
            return;
        }
        do_mutex_unlock(this);
    }
    int mutex_lock(void* arg) {
        return ((mutex*)arg)->lock();
    }
    int spinlock_lock(void* arg) {
        return ((spinlock*)arg)->lock();
    }
    static int cvar_do_wait(thread_list* q, void* m, Timeout timeout, int(*lock)(void*), void(*unlock)(void*)) {
        assert(m);
        if (!m)
            LOG_ERROR_RETURN(EINVAL, -1, "there must be a lock");
        int ret = thread_usleep_defer(timeout, q, unlock, m);
        auto en = ret < 0 ? errno : 0;
        while (true) {
            int lock_ret = lock(m);
            if (lock_ret == 0) break;
            LOG_ERROR("failed to get mutex lock, ` `, try again", VALUE(ret), ERRNO());
            thread_usleep(1000, nullptr);
        }
        if (ret < 0) errno = en;
        return waitq_translate_errno(ret);

    }
    int condition_variable::wait(mutex* m, Timeout timeout)
    {
        return cvar_do_wait((thread_list*)&q, m, timeout, mutex_lock, mutex_unlock);
    }
    int condition_variable::wait(spinlock* m, Timeout timeout)
    {
        return cvar_do_wait((thread_list*)&q, m, timeout, spinlock_lock, spinlock_unlock);
    }
    int semaphore::wait_interruptible(uint64_t count, Timeout timeout)
    {
        if (count == 0) return 0;
        splock.lock();
        DEFER(splock.unlock());
        auto& counter = CURRENT->semaphore_count;
        counter = count;
        DEFER(counter = 0);
        while (!try_subtract(count)) {
            int ret = waitq::wait_defer(timeout, spinlock_unlock, &splock);
            splock.lock();  // assuming errno NOT changed
            if (unlikely(ret < 0)) {    // got interrupted
                uint64_t cnt;
                if (!m_ooo_resume && (cnt = m_count.load())) {
                    auto eno = errno;
                    try_resume(cnt);
                    errno = eno;
                }
                return ret;
            }
        }
        return 0;
    }
    void semaphore::try_resume(uint64_t cnt) {
        assert(cnt);
        while(true) {
            ScopedLockHead h(this);
            if (!h) break;
            auto th = (thread*)h;
            auto& c = th->semaphore_count;
            if (c > cnt) break;
            cnt -= c;
            prelocked_thread_interrupt(th, -1);
        }
        if (!q.th || !cnt || !m_ooo_resume)
            return;
        SCOPED_LOCK(q.lock);
        for (auto th = q.th->next(); th != q.th && cnt; ) {
            // resuming th erases it from the queue, making its own next
            // point to itself, so remember the successor beforehand
            auto next = th->next();
            {
                SCOPED_LOCK(th->lock);
                auto& c = th->semaphore_count;
                if (c <= cnt) {
                    cnt -= c;
                    // q.lock is held by us, and it is not recursive
                    prelocked_thread_interrupt(th, -1, true);
                }
            }
            th = next;
        }
    }
    inline bool semaphore::try_subtract(uint64_t count) {
        while(true) {
            auto mc = m_count.load();
            if (mc < count)
                return false;
            auto new_mc = mc - count;
            if (m_count.compare_exchange_strong(mc, new_mc))
                return true;
        }
    }
    int rwlock::lock(int mode, Timeout timeout)
    {
        if (mode != RLOCK && mode != WLOCK)
            LOG_ERROR_RETURN(EINVAL, -1, "mode unknow");

        scoped_lock lock(mtx);
        auto mark = CURRENT->rwlock_mark;
        auto bkup = mark;   // backup mark
        DEFER(CURRENT->rwlock_mark = bkup);
        // mask mark bits, keep RLOCK WLOCK bit clean
        mark &= ~(RLOCK | WLOCK);
        mark |= mode;
        CURRENT->rwlock_mark = mark;
        uint64_t op = (mode == RLOCK) ? (1ULL << 63) : -1ULL;
        if (cvar.q.th || (op & state)) {
            do {
                int ret = cvar.wait(lock, timeout);
                if (ret < 0)
                    return -1; // break by timeout or interrupt
            } while (op & state);
        }
#if defined(__x86_64__)
        asm ("rol $1, %0" : "+r"(op) : "r"(op)); // rotate shift left by 1 bit
#elif defined(__aarch64__) || defined(__arm64__)
        asm ("ror %0, %0, #63" : "+r"(op) : "r"(op));
#endif
        state += op;
        return 0;
    }
    int rwlock::unlock()
    {
        assert(state != 0);
        scoped_lock lock(mtx);
        if (state>0)
            state --;
        else
            state ++;
        if (state == 0 && cvar.q.th) {
            if (cvar.q.th && (cvar.q.th->rwlock_mark & WLOCK)) {
                cvar.notify_one();
            } else
                while (cvar.q.th && (cvar.q.th->rwlock_mark & RLOCK)) {
                    cvar.notify_one();
                }
        }
        return 0;
    }
    void disposable_semaphore::defer(void* arg) {
        auto _this = (disposable_semaphore*)arg;
        _this->signal();
    }
    bool is_master_event_engine_default() {
        return CURRENT->get_vcpu()->is_master_event_engine_default();
    }
    void reset_master_event_engine_default() {
        CURRENT->get_vcpu()->reset_master_event_engine_default();
    }
    inline __attribute__((always_inline))
    thread* ws_scan_q(vcpu_t* v, vcpu_t* u, thread* first, bool possibly_running) {
        if (possibly_running)
            assert(!first->stealable());
        thread_list stolen;
        uint32_t count = 0;
        auto th = first->next();
        while(th != first) {
            if ((possibly_running &&
                 __atomic_load_n(&th->state, __ATOMIC_RELAXED) != states::READY) ||
                !th->stealable()) {
                th = th->next();
                continue;
            }
            // th->lock must only be try_lock()-ed here: this scan runs with the
            // victim's runq/standbyq lock held, while everyone else (die(),
            // thread_interrupt(), ...) takes th->lock BEFORE those locks, so
            // blocking on th->lock would deadlock (ABBA). busy threads are
            // simply skipped; the idler will rescan shortly.
            auto lk = &th->lock;
            if (lk->try_lock() < 0) {
                th = th->next();
                continue;
            }
            DEFER(lk->unlock());
            auto st = __atomic_load_n(&th->state, __ATOMIC_ACQUIRE);
            if ((possibly_running && st != states::READY) ||
                                    !th->stealable()) {
                // sleeping threads interrupted by another vCPU are inserted to
                // standby q without poping from sleeping q, they can not be stolen.
                th = th->next();
                // note that migrated threads are also inserted to standby q, but
                // they are not in a sleeping q, so they are able to be stolen.
            } else {
                auto next = th->remove_from_list();
                __atomic_store_n(&th->vcpu, v, __ATOMIC_RELEASE);
                if (!possibly_running) {
                    __atomic_store_n(&th->state, static_cast<uint16_t>(states::READY),
                                     __ATOMIC_RELEASE);
                }
                stolen.push_back(th);
                count++;
                th = next;
            }
        }
        if (count) {
            u->nthreads.fetch_sub(count, std::memory_order_relaxed);
            v->nthreads.fetch_add(count, std::memory_order_relaxed);
        }
        return stolen.eject_whole();
    }
    inline __attribute__((always_inline))
    thread* ws_scan_standbyq(vcpu_t* v, vcpu_t* u) {
        auto& q = u->standbyq;
        if (q.empty()) return nullptr;
        SCOPED_LOCK(q.lock);
        if (q.empty()) return nullptr;
        if (!q.front()->stealable())
            return ws_scan_q(v, u, q.front(), false);

        thread_list stolen;
        uint32_t count = 0;
        do {
            auto th = q.front();
            auto lk = &th->lock;
            if (lk->try_lock() < 0)
                break;  // busy -- leave it for the next scan (see ws_scan_q)
            DEFER(lk->unlock());
            if (!th->stealable())
                break;
            q.pop_front();
            __atomic_store_n(&th->vcpu, v, __ATOMIC_RELEASE);
            __atomic_store_n(&th->state, static_cast<uint16_t>(states::READY),
                             __ATOMIC_RELEASE);
            stolen.push_back(th);
            count++;
        } while (!q.empty() && q.front()->stealable());
        if (count) {
            u->nthreads.fetch_sub(count, std::memory_order_relaxed);
            v->nthreads.fetch_add(count, std::memory_order_relaxed);
        }
        return stolen.eject_whole();
    }
    inline __attribute__((always_inline))
    bool ws_runq_may_have_stealable(vcpu_t* u) {
        // `u->idle_worker` stays alive and linked in `u`'s runq while `u` is
        // in `pvcpu` (guarded by `vcpu_list_lock`). Skip dirtying `u->runq_lock`
        // when `u`'s runq has only `idle_worker` (1 node) or `{idle_worker,
        // RUNNING}` (2 nodes with `idle_worker` in READY state).
        auto idle = u->idle_worker;
        auto next = __atomic_load_n(&idle->__next_ptr, __ATOMIC_RELAXED);
        if (next == static_cast<__intrusive_list_node*>(idle))
            return false;
        auto prev = __atomic_load_n(&idle->__prev_ptr, __ATOMIC_RELAXED);
        if (next == prev &&
            __atomic_load_n(&idle->state, __ATOMIC_RELAXED) == states::READY)
            return false;
        return true;
    }
    inline __attribute__((always_inline))
    thread* ws_scan_runq(vcpu_t* v, vcpu_t* u) {
        // published vcpus always have an idle worker
        if (!ws_runq_may_have_stealable(u)) return nullptr;
        if (!u->runq_lock.background_try_lock()) return nullptr;
        DEFER(u->runq_lock.background_unlock());
        return ws_scan_q(v, u, u->idle_worker, true);
    }
    static bool try_work_stealing(vcpu_t* vcpu) {
        assert(CURRENT->get_vcpu() == vcpu);
        assert(CURRENT == vcpu->idle_worker);
        if (0 == (vcpu->flags & VCPU_ENABLE_ACTIVE_WORK_STEALING))
            return false;
        // called by the idler exactly when the runq may contain nothing else
        // to run, so the whole scan must never yield: use spinlocks only
        SCOPED_LOCK(vcpu_t::vcpu_list_lock);
        auto u = vcpu->next();
        while (u != vcpu) {
            if (u->flags & VCPU_ENABLE_PASSIVE_WORK_STEALING) {
                thread* th;
                if ((th = ws_scan_standbyq(vcpu, u)) || (th = ws_scan_runq(vcpu, u))) {
                    vcpu->idle_worker->insert_list_tail(th);
                    return true;
                }
            }
            u = u->next();
        }
        return false;
    }
    static void* idler(void*) {
        RunQ rq;
        auto last_idle = now;
        // Count switch pairs (out and back for a single runnable peer).
        // Probe after 32 switches initially and at most 2048 when quiet.
        constexpr uint32_t initial_interval = 16, max_interval = 1024;
        uint32_t interval = initial_interval;
        auto vcpu = rq.current->get_vcpu();
        uint64_t last_poll_switch = vcpu->switch_count;
        // Check `rq.current->__next_ptr` without holding `vcpu->runq_lock` so:
        //   1) `runq_lock` is never held when `try_work_stealing` acquires
        //      `vcpu_t::vcpu_list_lock` (preventing ABBA deadlock when multiple
        //      vCPUs enable both ACTIVE and PASSIVE work-stealing), and
        //   2) `idler` avoids a redundant `AtomicRunQ` lock/unlock right before
        //      `thread_yield()` (which rechecks `arq.single()` under `runq_lock`).
        auto runq_non_empty = [&rq]() {
            return __atomic_load_n(&rq.current->__next_ptr, __ATOMIC_ACQUIRE) !=
                   static_cast<__intrusive_list_node*>(rq.current);
        };
        while (vcpu->state != states::DONE) {
            while (unlikely(resume_threads_inlined(vcpu, rq) > 0) ||
                   likely(runq_non_empty())   ||
                   likely(try_work_stealing(vcpu))) {
                thread_yield();
                if (vcpu->state == states::DONE)
                    break;
                if (vcpu->switch_count - last_poll_switch < uint64_t(interval) * 2 &&
                    sat_sub(now, last_idle) < 1000ULL) continue;
                auto n = vcpu->master_event_engine->wait_and_fire_events(0);
                if (n > 0)
                    interval = initial_interval;
                else if (n == 0)
                    interval = min(interval + (interval + 1) / 2, max_interval);
                else
                    interval = max_interval;
                last_poll_switch = vcpu->switch_count;
                last_idle = now;
            }
            if (vcpu->state == states::DONE)
                break;
            // only idle stub aliving
            // other threads must be sleeping
            // fall in actual sleep
            auto usec = 10 * 1024 * 1024; // max
            auto& sleepq = vcpu->sleepq;
            if (!sleepq.empty()) usec = min(usec,
                sat_sub(sleepq.front()->ts_wakeup, now));
            vcpu->master_event_engine->wait_and_fire_events(usec);
            last_idle = now;
            interval = initial_interval;
            last_poll_switch = vcpu->switch_count;
        }
        return nullptr;
    }
    /**
     * Waiting for all current vcpu photon threads finish
     * @return 0 for all done, -1 for failure
     */
    static int wait_all(RunQ rq, vcpu_t* vcpu) {
        auto &sleepq = vcpu->sleepq;
        auto &standbyq = vcpu->standbyq;
        while (!AtomicRunQ(rq).size_1or2() || !sleepq.empty() || !standbyq.empty()) {
            if (!sleepq.empty()) {
                // sleep till all sleeping threads ends
                thread_usleep(1000ULL);
            } else {
                thread_yield();
            }
        }
        return 0;
    }

    int wait_all() {
        RunQ rq;
        return wait_all(rq, rq.current->get_vcpu());
    }

    struct migrate_args {thread* th; vcpu_base* v;};
    static int do_thread_migrate(thread* th, vcpu_base* v, bool from_running = false);
    static void do_defer_migrate(void* m_) {
        auto m = (migrate_args*)m_;
        do_thread_migrate(m->th, m->v, true);
    }
    static int defer_migrate_current(vcpu_base* v) {
        auto sw = AtomicRunQ().goto_next();
        migrate_args defer_arg{sw.from, v};
        switch_context_defer(sw.from, sw.to,
            &do_defer_migrate, &defer_arg);
        return 0;
    }
    int thread_migrate(thread* th, vcpu_base* v) {
        if (!th || !v)
            LOG_ERROR_RETURN(EINVAL, -1, "target thread / vcpu must be specified");
        RunQ rq;
        if (unlikely(!rq.current))
            LOG_ERROR_RETURN(ENOSYS, -1, "Photon not initialized in this thread");
        if (v == rq.current->vcpu)
            return 0;
        if (th == rq.current)
            return defer_migrate_current(v);
        if ((vcpu_t*)__atomic_load_n(&th->vcpu, __ATOMIC_ACQUIRE) != rq.current->vcpu)
            LOG_ERROR_RETURN(EINVAL, -1, "Try to migrate thread `, which is not on current vcpu.", th);
        if (__atomic_load_n(&th->state, __ATOMIC_ACQUIRE) != READY)
            LOG_ERROR_RETURN(EINVAL, -1, "Try to migrate thread `, which is not ready.", th);
        return do_thread_migrate(th, v);
    }
    static int do_thread_migrate(thread* th, vcpu_base* vb, bool from_running) {
        SCOPED_LOCK(th->lock);
        auto vcpu = (vcpu_t*)vb;
        {
            AtomicRunQ arq;
            assert(vb != arq.vcpu);
            if (from_running) {
                th->state = states::READY;
            }
            if (th->state != READY || th->vcpu != arq.vcpu)
                LOG_ERROR_RETURN(EINVAL, -1, "thread ` state changed during migrate", th);
            arq.remove_from_list(th);
            arq.vcpu->nthreads--;
            __atomic_store_n(&th->state, static_cast<uint16_t>(states::STANDBY),
                             __ATOMIC_RELAXED);
            __atomic_store_n(&th->vcpu, vcpu, __ATOMIC_RELEASE);
            vcpu->nthreads++;
        }
        vcpu->move_to_standbyq_atomic(th);
        return 0;
    }

    static std::atomic<uint32_t> _n_vcpu{0};
    uint64_t get_info(uint64_t type, vcpu_base* v) {
        auto vcpu = (vcpu_t*)v;
        if (!(type >> 8) && !v) {
            if (!CURRENT)
                LOG_ERROR_RETURN(ENOSYS, -1, "current vcpu not initialized");
            vcpu = CURRENT->get_vcpu();
        }
        switch (type) {
            case INFO_VCPU_NUM:
                return _n_vcpu.load(std::memory_order_relaxed);
            case INFO_THREAD_NUM:
                return vcpu->nthreads;
            case INFO_SLEEPING_THREAD_NUM:
                return vcpu->sleepq.q.size();
            case INFO_STANDBY_THREAD_NUM: {
                SCOPED_LOCK(vcpu->standbyq.lock);
                return vcpu->standbyq.count_by_loop(); }
            case INFO_RUNNABLE_THREAD_NUM: {
                int64_t n = vcpu->nthreads - vcpu->sleepq.q.size();
                assert(n > 0);
                return (uint64_t)n; }
            default:
                LOG_ERROR_RETURN(EINVAL, -1, "invalid info type ", type);
        }
    }

    inline void vcpu_destroy(thread* th, thread** pc, vcpu_t* vcpu) {
        delete th;
        *pc = nullptr;
        vcpu->~vcpu_t();
        free(vcpu);
    }

    int vcpu_init(uint64_t flags) {
        uint64_t FLAGS = VCPU_ENABLE_ACTIVE_WORK_STEALING |
                         VCPU_ENABLE_PASSIVE_WORK_STEALING;
        if (unlikely(flags & ~FLAGS))
            LOG_ERROR_RETURN(EINVAL, -1, "invalid flags ", HEX(flags));
        if (unlikely(PAGE_SIZE == 0))
            PAGE_SIZE = getpagesize();
        RunQ rq;
        if (rq.current) return -1;      // re-init has no side-effect
        char* ptr = nullptr;
        int err = posix_memalign((void**)&ptr, 64, sizeof(vcpu_t));
        if (unlikely(err))
            LOG_ERROR_RETURN(err, -1, "Failed to allocate vcpu ", ERRNO(err));

        auto th = *rq.pc = new thread;
        th->vcpu = (vcpu_t*)ptr;
        th->state = states::RUNNING;
        th->init_main_thread_stack();
        auto vcpu = new (ptr) vcpu_t(uint8_t(flags & FLAGS));
        vcpu->idle_worker = thread_create(&idler, nullptr);
        if (unlikely(!vcpu->idle_worker)) {
            vcpu_destroy(th, rq.pc, vcpu);
            return -1;  // thread_create() has logged and set errno
        }
        thread_enable_join(vcpu->idle_worker);
        vcpu->go_online();      // publish only when fully initialized
        if_update_now(true);
        return ++_n_vcpu;
    }

    int vcpu_fini() {
        RunQ rq;
        if (!rq.current)
            LOG_ERROR_RETURN(ENOSYS, -1, "vcpu not initialized");

        auto vcpu = rq.current->get_vcpu();
        wait_all(rq, vcpu);
        assert(!AtomicRunQ(rq).single());
        assert(vcpu->nthreads == 2); // idler & current alive
        deallocate_tls(&rq.current->tls);
        vcpu->go_offline();
        vcpu->state = states::DONE;  // instruct idle_worker to exit
        thread_join(vcpu->idle_worker);
        rq.current->state = states::DONE;
        vcpu_destroy(rq.current, rq.pc, vcpu);
        return --_n_vcpu;
    }

    void* stackful_malloc(size_t size) {
        return CURRENT->stackful_malloc(size);
    }

    void stackful_free(void* ptr) {
        CURRENT->stackful_free(ptr);
    }

    int set_photon_thread_stack_allocator(StackAllocator allocator) {
        // Single install path: the two hot-path delegates are extracted from
        // the facade and assigned together, so they always come from the same
        // allocator.
        auto a = DUtils::get_func<DStackAlloc, void*(size_t)>(allocator);
        auto d = DUtils::get_func<DStackDealloc, void(void*, size_t)>(allocator);
        if (!a._func || !d._func)
            LOG_ERROR_RETURN(EINVAL, -1, "stack allocator must provide both "
                             "alloc() and dealloc()");
        photon_thread_stack_allocator = allocator;
        photon_thread_alloc = a;
        photon_thread_dealloc = d;
        return 0;
    }

    void set_photon_thread_stack_allocator(
        Delegate<void *, size_t> _photon_thread_alloc,
        Delegate<void, void *, size_t> _photon_thread_dealloc) {
        // Kept for compatibility: fold the two delegates into a facade and go
        // through the same install path. Delegates binds a single object, so
        // both must belong to the same one (they always do in practice: every
        // allocator shipped with photon uses free functions).
        StackAllocator sa;
        if (!DUtils::bind_func_delegate<DStackAlloc, void*(size_t)>(
                sa, _photon_thread_alloc) ||
            !DUtils::bind_func_delegate<DStackDealloc, void(void*, size_t)>(
                sa, _photon_thread_dealloc))
            LOG_ERROR_RETURN(EINVAL, , "allocator and deallocator must belong "
                             "to the same object");
        set_photon_thread_stack_allocator(sa);
    }

    StackAllocator& get_photon_thread_stack_allocator() {
        return photon_thread_stack_allocator;
    }

}  // namespace photon

// =========================================================================
// GDB Offset Export - Global Symbols
// These symbols are directly readable by GDB, no separate tool needed.
// GDB Python script reads: gdb.parse_and_eval("gdb_offsets")
// =========================================================================

extern "C" const struct {
    // Version number for compatibility checking
    // Increment when adding/removing/modifying/reordering offset fields
    uint32_t version = 1;
    uint32_t _reserved = 0;  // Padding for alignment

    // Thread structure
    size_t thread_size = sizeof(photon::thread);
    size_t thread_offset_prev = 0;
    size_t thread_offset_next = sizeof(void*);
    size_t thread_offset_vcpu = offsetof(photon::thread, vcpu);
    size_t thread_offset_stack_ptr = offsetof(photon::thread, stack);
    size_t thread_offset_idx = offsetof(photon::thread, idx);
    size_t thread_offset_error_number = offsetof(photon::thread, error_number);
    size_t thread_offset_waitq = offsetof(photon::thread, waitq);
    size_t thread_offset_flags = offsetof(photon::thread, flags);
    size_t thread_offset_state = offsetof(photon::thread, state);
    size_t thread_offset_ts_wakeup = offsetof(photon::thread, ts_wakeup);
    size_t thread_offset_tls = offsetof(photon::thread, tls);
    size_t thread_offset_buf = offsetof(photon::thread, buf);
    size_t thread_offset_stack_size = offsetof(photon::thread, stack_size);

    // vCPU structure
    size_t vcpu_size = sizeof(photon::vcpu_t);
    size_t vcpu_offset_sleepq = offsetof(photon::vcpu_t, sleepq);
    size_t vcpu_offset_nthreads = offsetof(photon::vcpu_t, nthreads);
    size_t vcpu_offset_idle_worker = offsetof(photon::vcpu_t, idle_worker);
    size_t vcpu_offset_standbyq = offsetof(photon::vcpu_t, standbyq);
    size_t vcpu_offset_list_node_prev = offsetof(photon::vcpu_t, __prev_ptr);
    size_t vcpu_offset_list_node_next = offsetof(photon::vcpu_t, __next_ptr);
} gdb_offsets;
