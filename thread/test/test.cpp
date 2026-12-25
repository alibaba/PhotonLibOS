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

#include <inttypes.h>
#include <errno.h>
#include <math.h>
#include <string>
#include <stdlib.h>
#include <queue>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <unistd.h>
#include <sys/time.h>
#include <gflags/gflags.h>
#include "../../test/gtest.h"
#include <photon/common/alog-audit.h>

#define private public
#include "../thread.cpp"
#include "../thread11.h"
#include "../../test/ci-tools.h"
#include "../future.h"

#include <photon/common/lockfree_queue.h>

using namespace std;
using namespace photon;

DEFINE_int32(vcpus, 1, "total # of vCPUs");

thread_local semaphore aSem(4);
void* asdf(void* arg)
{
    LOG_DEBUG("Hello world, in photon thread-`! step 1", (uint64_t)arg);
    photon::thread_usleep(rand() % 1000 + 1000*500);
    LOG_DEBUG("Hello world, in photon thread-`! step 2", (uint64_t)arg);
    photon::thread_usleep(rand() % 1000 + 1000*500);
    LOG_DEBUG("Hello world, in photon thread-`! step 3", (uint64_t)arg);
    aSem.signal(1);
    return arg;
}

struct fake_context
{
    uint64_t a,b,c,d,e,f,g,h;
};

void fake_context_switch(fake_context* a, fake_context* b)
{
    a->a = b->a;
    a->b = b->b;
    a->c = b->c;
    a->d = b->d;
    a->e = b->e;
    a->f = b->f;
    a->g = b->g;
    a->h = b->h;
}

uint64_t isqrt(uint64_t n)
{
    if (n == 0)
        return 0;

    uint64_t x =  1ULL << (sizeof(n) * 8 / 2);
    while (true)
    {
        auto y = (x + n / x) / 2;
        if (y >= x)
            return x;
        x = y;
    }
}

inline uint64_t now_time()
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000 * 1000 + tv.tv_usec;
}

__attribute__((noinline))
void test_sat_add()
{
    uint64_t a = -1, b = 10;
    auto c = sat_add(a, b);
    LOG_DEBUG(c);
}

bool check(SleepQueue& sleepq)
{
    for (size_t i = 0; (i << 1) + 1 < sleepq.q.size(); i++) {
        size_t l = (i << 1) + 1;
        size_t r = l + 1;
        assert(sleepq.q[i]->ts_wakeup <= sleepq.q[l]->ts_wakeup);
        if (r < sleepq.q.size())
            assert(sleepq.q[i]->ts_wakeup <= sleepq.q[r]->ts_wakeup);
    }
    return true;
}

void print_heap(SleepQueue& sleepq)
{
    LOG_INFO("    ");
    int i = 0, k = 1;
    for (auto it : sleepq.q) {
        printf("%llu(%d)", (unsigned long long)it->ts_wakeup, it->idx.load());
        i++;
        if (i == k) {
            printf("\n");
            i = 0;
            k <<= 1;
        } else printf(" ");
    }
    printf("\n");
}

void sleepq_perf(SleepQueue& sleepq, const vector<photon::thread*>& items)
{
    auto size = items.size() / 1000;
    LOG_INFO("============ performance test ==============");
    {
        update_now();
        SCOPE_AUDIT("BUILD HEAP (push) `K items into sleepq.", size);
        for (auto &it : items)
            sleepq.push(it);
        update_now();
    }
    LOG_INFO("--------------------------------------------");
    // print_heap(sleepq);
    check(sleepq);

    auto pops = items;
    shuffle(pops.begin(), pops.end());
    pops.resize(pops.size()/2);
    {
        update_now();
        SCOPE_AUDIT("RANDOM POP `K items in sleepq", size/2);
        for (auto& th : pops)
            sleepq.pop(th);
        update_now();
    }
    LOG_INFO("--------------------------------------------");
    // print_heap();
    check(sleepq);

    LOG_INFO("REBUILD HEAP");
    while (!sleepq.empty())
        sleepq.pop_front();
    for (auto& th : items)
        sleepq.push(th);
    LOG_INFO("--------------------------------------------");

    {
        update_now();
        SCOPE_AUDIT("POP FRONT `K items.", size);
        while (!sleepq.empty())
            sleepq.pop_front();
        update_now();
    }
    LOG_INFO("============================================");
}

TEST(Sleep, queue)  //Sleep_queue_Test::TestBody
{
    const int heap_size  = 1000000;
    const int rand_limit = 100000000;

    auto seed = /* time(0); */10007;
    srand(seed);
    SleepQueue sleepq;
    sleepq.q.reserve(heap_size);
    vector<photon::thread*> items;

    LOG_INFO("ITEMS WITH SAME VALUE.");
    for (int i = 0; i < heap_size; i++){
        auto th = new photon::thread();
        th->ts_wakeup = 1000;/* rand() % 100000000 */;
        items.emplace_back(th);
    }
    sleepq_perf(sleepq, items);

    LOG_INFO("ITEMS WITH RANDOM VALUE.");
    for (auto th: items)
        th->ts_wakeup = rand() % rand_limit;
    sleepq_perf(sleepq, items);

    LOG_INFO("sleepq test done.");
    for (auto th : items)
        delete th;
}

thread_local photon::condition_variable aConditionVariable;
thread_local photon::mutex aMutex;

void* thread_test_function(void* arg)
{
    LOG_DEBUG(VALUE(CURRENT), " before lock");
    photon::scoped_lock aLock(aMutex);
    LOG_DEBUG(VALUE(CURRENT), " after lock");

    uint32_t* result = (uint32_t*)arg;

    *result += 100;
//    for(uint32_t i = 0; i < 100; ++i)
//    {
//        (*result)++;
//    }

    LOG_DEBUG(VALUE(CURRENT), " before sleep");
    photon::thread_usleep(100);
    LOG_DEBUG(VALUE(CURRENT), " after sleep");

    *result += 100;
//    for(uint32_t i = 0; i < 100; ++i)
//    {
//        (*result)++;
//    }

    LOG_DEBUG(VALUE(CURRENT), " before yield");
    photon::thread_yield_to(nullptr);
    LOG_DEBUG(VALUE(CURRENT), " after yield");

    *result += 100;
//    for(uint32_t i = 0; i < 100; ++i)
//    {
//        (*result)++;
//    }

    aConditionVariable.notify_one();
    aConditionVariable.notify_all();

    LOG_DEBUG(VALUE(CURRENT), " after notified, about to release lock and exit");
    return arg;
}

void wait_for_completion(int vcpu_id = -1)
{
    auto current = CURRENT;
    auto& sleepq = current->get_vcpu()->sleepq;
    while (true)
    {
        photon::thread_usleep(1);
        if (current->prev() == current->next())
        {
            if (sleepq.empty()) break;
            auto len = sleepq.front()->ts_wakeup - now;
            if (len > 1000*1000) len = 1000*1000;
            LOG_DEBUG("sleep ` us", len);
            ::usleep(len);
        }
    }
}

TEST(ThreadTest, HandleNoneZeroInput)
{
    uint32_t result = 0;
    auto th1 = photon::thread_create(&thread_test_function, (void*)&result);
    wait_for_completion();
    _unused(th1);

    // EXPECT_EQ(photon::states::DONE, thread_stat(th1));
    photon::thread_yield();
    photon::thread_yield_to(nullptr);
    photon::thread_usleep(0);
    photon::thread_usleep(1000);

    auto th2 = photon::thread_create(&thread_test_function, (void*)&result);
    auto th3 = photon::thread_create(&thread_test_function, (void*)&result);
    _unused(th2);
    _unused(th3);

    LOG_DEBUG("before aConditionVariable.wait_no_lock");
    EXPECT_EQ(0, aConditionVariable.wait_no_lock(1000*1000*1000));
    LOG_DEBUG("after aConditionVariable.wait_no_lock");

//    thread_interrupt(th2,0);

    wait_for_completion();

    EXPECT_EQ(900U, result);

}

TEST(ListTest, HandleNoneZeroInput)
{
    struct listElement :
        public intrusive_list_node<listElement> { };

    listElement* aList = nullptr;
    for (int i = 0; i < 10; ++i)
    {
        listElement* newElement = new listElement();
        if (!aList)
        {
            aList = newElement;
        }
        else
        {
            aList->insert_tail(newElement);
        }
    }

    listElement::iterator it = aList->begin();

    int deleteCount = 0;
    std::vector<listElement*> delete_vector;

    for ( ;it != aList->end(); ++it)
    {
        ++deleteCount;
        delete_vector.push_back(*it);
    }

    for (auto e : delete_vector)
    {
        delete e;
    }

    EXPECT_EQ(10, deleteCount);
}

thread_local static int volatile running = 0;
void* thread_pong(void* depth)
{
#ifdef RANDOMIZE_SP
    if (depth)
        return thread_pong((void*)((uint64_t)depth - 1));
#endif
    running = 1;
    while (running)
        thread_yield_fast();
    return nullptr;
}

int DevNull(void*, int);
void test_thread_switch(uint64_t nth, uint64_t stack_size)
{
    const uint64_t total = 100*1000*1000;
    uint64_t count = total / nth;

    for (uint64_t i = 0; i < nth - 2; ++i)
        photon::thread_create(&thread_pong, (void*)(uint64_t)(rand() % 32), stack_size);

    for (uint64_t i = 0; i < count; ++i)
        thread_yield_fast();

    auto t0 = now_time();
    for (uint64_t i = 0; i < count; ++i)
        thread_yield_fast();

    auto t1 = now_time();

    for (uint64_t i = 0; i < count; ++i)
        DevNull(&i, 0);

    auto t2 = now_time();

    auto d1 = t1 - t0;
    auto d2 = (t2 - t1) * nth;
    LOG_INFO("threads `, stack-size `, time `, loop time `, ", nth, stack_size, d1, d2);
    LOG_INFO("single context switch: ` ns (` M/s)",
             double((d1 - d2)*1000) / total, total / double(d1 - d2));

    running = 0;
    wait_for_completion();
}

TEST(Perf, ThreadSwitch)
{
    test_thread_switch(10, 16 * PAGE_SIZE);
    return;

    const uint64_t stack_size = 8 * 1024 * 1024;
    LOG_INFO(VALUE(stack_size));
    test_thread_switch(2, stack_size);
    test_thread_switch(10, stack_size);
    test_thread_switch(100, stack_size);
    test_thread_switch(1000, stack_size);
    test_thread_switch(10000, stack_size);
    test_thread_switch(100000, stack_size);

    for (uint64_t ss = 5; ss <= 13; ++ss)
    {
        test_thread_switch(100000, (1<<ss) * 1024);
    }
}

TEST(Perf, ThreadSwitchWithStandaloneTSUpdater)
{
    timestamp_updater_init();
    DEFER(timestamp_updater_fini());
    test_thread_switch(10, 16 * PAGE_SIZE);
    return;
}

TEST(Thread, IdlerRefreshesSleepingDeadlinesWithFastYield)
{
    for (bool standalone : {false, true}) {
        if (standalone) { ASSERT_EQ(0, timestamp_updater_init()); }
        DEFER(if (standalone) timestamp_updater_fini());
        bool stop = false, watchdog = false;
        auto spinner = thread_create11([&] {
            auto limit = now_time() + 1000000;
            while (!stop) {
                // This coroutine deliberately never refreshes photon::now.
                if (now_time() >= limit) { watchdog = true; break; }
                thread_yield_fast();
            }
        });
        ASSERT_NE(nullptr, spinner);
        auto join = thread_enable_join(spinner);
        DEFER({ stop = true; thread_join(join); });
        for (int i = 0; i < 8; ++i) {
            __update_now();
            auto deadline = now + 1000;
            ASSERT_EQ(0, thread_usleep(1000));
            EXPECT_GE(now, deadline);
            ASSERT_FALSE(watchdog);
        }
    }
}

thread_local int shot_count;
thread_local photon::condition_variable shot_cond;
uint64_t on_timer_asdf(void* arg)
{
    shot_count++;
    LOG_DEBUG(VALUE(arg), VALUE(shot_count));
    shot_cond.notify_one();
    return 0;
}

void wait_for_shot()
{
    LOG_DEBUG("wait for a timer to occur ", VALUE(now));
    auto t0 = now;
    shot_cond.wait_no_lock();
    auto delta_time = now - t0;
    LOG_DEBUG("ok, the timer fired ", VALUE(now), VALUE(delta_time));
}

TEST(Timer, OneShot)
{
    shot_count = 0;
    // since last test is perf, will not update photon::now
    // all timers may trigger before wait_for_shot() called.
    // photon::now should be update.
    photon::thread_yield();
    Timer timer1(-1, {&on_timer_asdf, &shot_cond}, true);
    timer1.reset(1000*1000);
    Timer timer2(-1, {&shot_cond, &on_timer_asdf}, false);
    timer2.reset(500*1000);
    wait_for_shot();
    wait_for_shot();
    EXPECT_EQ(shot_count, 2);
}

void test_reuse(Timer& timer)
{
    timer.reset(100*1000);
    wait_for_shot();
    timer.reset(300*1000);
    wait_for_shot();
}

TEST(Timer, Reuse)
{
    {
        Timer timer(1000*1000, {&on_timer_asdf, &shot_count});
        wait_for_shot();
        test_reuse(timer);
    }
    {
        Timer timer(-1, {&on_timer_asdf, nullptr});
        test_reuse(timer);
    }
}

thread_local uint64_t t0;
thread_local int timer_count;
uint64_t on_timer(void* arg)
{
    EXPECT_EQ(arg, &timer_count);
    auto t1 = now_time();
    auto delta_t = t1 - t0;
    t0 = t1;
    LOG_INFO(VALUE(delta_t));
    LOG_INFO(VALUE(timer_count));
    if (timer_count == 0)
    {
        timer_count = -1;
        return -1;
    }
    return timer_count-- * (100*1000);
}

TEST(Timer, Reapting)
{
    timer_count = 5;
    t0 = now_time();
    Timer timer(1000*1000, {&on_timer, &timer_count});
    // auto timer = timer_create(1000*1000, &on_timer, &timer_count, TIMER_FLAG_REPEATING);
    // _unused(timer);
    while(timer_count >= 0)
        thread_usleep(1000);
    // timer_destroy(timer_arg.ptimer);
}

TEST(Timer, Reapting2)
{
    timer_count = 5;
    t0 = now_time();
    auto cb = [](void* arg) -> uint64_t {
        LOG_INFO("timer callback");
        auto t1 = now_time();
        auto delta_t = t1 - t0;
        EXPECT_GT(delta_t, 1 * 1000 * 1000);
        EXPECT_LT(delta_t, 2 * 1000 * 1000);
        t0 = t1;
        LOG_INFO(VALUE(delta_t));
        LOG_INFO(VALUE(timer_count));
        auto& timer_count = *(int*)arg;
        timer_count--;
        return 0;
    };
    Timer timer(1000*1000, {cb, &timer_count});
    while(timer_count >= 0) {
        usleep(200000); // 200ms. Simulate the situation of cpu usage
        std::cout << "ready to yield" << std::endl;
        photon::thread_yield();
    }
}

TEST(Thread, function)
{
    photon::join_handle* th1 = photon::thread_enable_join(photon::thread_create(&asdf, (void*)0));
    photon::join_handle* th2 = photon::thread_enable_join(photon::thread_create(&asdf, (void*)1));
    photon::join_handle* th3 = photon::thread_enable_join(photon::thread_create(&asdf, (void*)2));

    photon::thread_yield();
    photon::thread_usleep(0);
    photon::thread_usleep(1000);

    LOG_DEBUG("before join");
    photon::thread_join(th1);
    photon::thread_join(th2);
    photon::thread_join(th3);
    LOG_DEBUG("after join");
}

TEST(thread11, example)
{
    __Example_of_Thread11__ example;
    example.asdf();
}

class Marker : public string
{
public:
    using string::string;
    Marker(const Marker& rhs) : string(rhs)
    {
        auto r = (void*)&rhs;
        LOG_DEBUG(VALUE(this), "(&)", VALUE(r));
    }
    Marker(Marker&& rhs) : string((string&&)rhs)
    {
        auto r = (void*)&rhs;
        LOG_DEBUG(VALUE(this), "(&&)", VALUE(r));
    }
    void operator = (const Marker& rhs)
    {
        auto r = (void*)&rhs;
        LOG_DEBUG(VALUE(this), "=(&)", VALUE(r));
        string::operator=(rhs);
    }
    void operator = (Marker&& rhs)
    {
        auto r = (void*)&rhs;
        LOG_DEBUG(VALUE(this), "=(&&)", VALUE(r));
        string::operator=(rhs);
    }

    void randwrite(void* file, size_t nwrites);

//    ~Marker()                                   { LOG_DEBUG(VALUE(this), "~()"); }
};

thread_local Marker a("asdf"), b("bbsitter"), c("const");
thread_local Marker aa(a.c_str()), cc(c.c_str());

void Marker::randwrite(void* file, size_t nwrites)
{
    EXPECT_EQ(this, &c);
    EXPECT_EQ(file, (void*)1234567);
    EXPECT_EQ(1244ULL, nwrites);
}

int test_thread(Marker x, Marker& y, Marker z, int n)
{
    LOG_DEBUG(' ', n);
    EXPECT_EQ(x, a);
    EXPECT_EQ(&y, &b);
    EXPECT_EQ(z, cc);
    EXPECT_EQ(c, "");
    return 0;
}

int test_thread2(Marker x, Marker& y, Marker&& z, int n)
{
    LOG_DEBUG(' ', n);
    EXPECT_EQ(x, aa);
    EXPECT_EQ(a, "");
    EXPECT_EQ(&y, &b);
    EXPECT_EQ(&z, &c);
    EXPECT_EQ(c, cc);
    return 0;
}

TEST(thread11, test)
{
    LOG_DEBUG(VALUE(&a), VALUE(&b), VALUE(&c));
    {
        LOG_DEBUG(' ');
        test_thread(a, b, std::move(c), 30);
        a.assign(aa); c.assign(cc);
    }
    {
        LOG_DEBUG(' ');
        auto th = thread_create11(&test_thread, a, b, std::move(c), 31);
        auto jh = thread_enable_join(th);
        thread_join(jh);
        a.assign(aa); c.assign(cc);
    }

    {
        int n = 42;
        LOG_DEBUG(' ');
        test_thread2(std::move(a), (b), std::move(c), std::move(n));
        a.assign(aa); c.assign(cc);
    }
    {
        int n = 43;
        LOG_DEBUG(' ');
        auto th = thread_create11(&test_thread2, std::move(a), (b), std::move(c), std::move(n));
        auto jh = thread_enable_join(th);
        thread_join(jh);
        a.assign(aa); c.assign(cc);
    }

    {
        LOG_DEBUG(' ');
        auto th = thread_create11(&Marker::randwrite, &c, (void*)1234567, 1244);
        auto jh = thread_enable_join(th);
        thread_join(jh);
    }
    {
        // int n = 11;
        auto th = thread_create11(&Marker::randwrite, &c, (void*)1234567, 1244);
        auto jh = thread_enable_join(th);
        thread_join(jh);
    }
}

TEST(thread11, dtor)
{
    struct Foo {
        Foo() { LOG_DEBUG("ctor ", this); }
        Foo(const Foo&) { LOG_DEBUG("copy ctor ", this); }
        Foo(Foo&&) = delete;
        ~Foo() { LOG_DEBUG("dtor ", this); }
        int x = 100;
    };
    Foo foo;
    LOG_DEBUG("thread_create11");
    auto th = thread_create11([foo]{
        LOG_DEBUG(&foo, ":thread");
        LOG_DEBUG(foo.x);
    });
    auto jh = thread_enable_join(th);
    thread_join(jh);
    LOG_DEBUG("end");
}

void semaphore_test_hold(semaphore* sem, int &step) {
    int ret = 0;
    step++;
    EXPECT_EQ(1, step);
    sem->signal(1);
    LOG_DEBUG("+1");
    ret = sem->wait(2);
    EXPECT_EQ(0, ret);
    LOG_DEBUG("-2");
    step++;
    EXPECT_EQ(3, step);
    sem->signal(3);
    LOG_DEBUG("+3");
    ret = sem->wait(4);
    EXPECT_EQ(0, ret);
    step++;
    EXPECT_EQ(5, step);
    LOG_DEBUG("-4");
}

void semaphore_test_catch(semaphore* sem, int &step) {
    int ret = 0;
    ret = sem->wait(1);
    EXPECT_EQ(0, ret);
    LOG_DEBUG("-1");
    step++;
    EXPECT_EQ(2, step);
    sem->signal(2);
    LOG_DEBUG("+2");
    ret = sem->wait(3);
    EXPECT_EQ(0, ret);
    LOG_DEBUG("-3");
    step++;
    EXPECT_EQ(4, step);
    sem->signal(4);
    LOG_DEBUG("+4");
}

TEST(Semaphore, interrupt_does_not_grant) {
    semaphore sem;
    bool done = false;
    auto th = thread_create11([&] {
        EXPECT_EQ(0, sem.wait_interruptible(1, 1000000));
        done = true;
    });
    auto join = thread_enable_join(th);
    thread_yield();
    thread_interrupt(th, -1);
    thread_yield();
    EXPECT_FALSE(done);
    sem.signal(1);
    thread_join(join);
    EXPECT_TRUE(done);
    EXPECT_EQ(0u, sem.count());
}

TEST(Semaphore, interrupted_head_releases_available_permits) {
    semaphore sem;
    auto th = thread_create11([&] {
        EXPECT_EQ(-1, sem.wait_interruptible(3, 1000000));
        EXPECT_EQ(EINTR, errno);
    });
    auto first = thread_enable_join(th);
    auto next = thread_enable_join(thread_create11([&] {
        EXPECT_EQ(0, sem.wait_interruptible(2, 1000000));
    }));
    thread_yield();
    sem.signal(2);
    EXPECT_EQ(2u, sem.count());
    thread_interrupt(th, EINTR);
    thread_join(first);
    thread_join(next);
    EXPECT_EQ(0u, sem.count());
}

TEST(Semaphore, poll_cannot_claim_a_later_signal) {
    semaphore sem;
    bool ran = false;
    auto sender = thread_enable_join(thread_create11([&] {
        ran = true;
        sem.signal(1);
    }));
    EXPECT_EQ(-1, sem.wait(1, 0));
    EXPECT_EQ(ETIMEDOUT, errno);
    EXPECT_FALSE(ran);
    thread_join(sender);
    EXPECT_EQ(0, sem.wait(1, 0));
    EXPECT_EQ(0u, sem.count());
}

TEST(Semaphore, grant_precedes_wakeup) {
    semaphore sem;
    auto th = thread_create11([&] {
        EXPECT_EQ(0, sem.wait_interruptible(1, 1000000));
    });
    auto join = thread_enable_join(th);
    thread_yield_to(th);
    EXPECT_EQ(SLEEPING, thread_stat(th));
    sem.signal(1);
    EXPECT_EQ(READY, thread_stat(th));
    EXPECT_EQ(0u, sem.count());
    thread_interrupt(th, EINTR);
    EXPECT_EQ(-1, sem.wait(1, 0));
    EXPECT_EQ(ETIMEDOUT, errno);
    thread_join(join);
    EXPECT_EQ(0u, sem.count());
}

TEST(Semaphore, remote_batch_debits_only_completed_requests) {
    semaphore sem;
    auto first = thread_create11([&] {
        EXPECT_EQ(0, sem.wait_interruptible(2, 1000000));
    });
    auto second = thread_create11([&] {
        EXPECT_EQ(0, sem.wait_interruptible(3, 1000000));
    });
    auto last = thread_create11([&] {
        EXPECT_EQ(-1, sem.wait_interruptible(4, 1000000));
        EXPECT_EQ(EINTR, errno);
    });
    auto a = thread_enable_join(first);
    auto b = thread_enable_join(second);
    auto c = thread_enable_join(last);
    thread_yield();
    std::thread([&] { sem.signal(6); }).join();
    EXPECT_EQ(STANDBY, thread_stat(first));
    EXPECT_EQ(STANDBY, thread_stat(second));
    EXPECT_EQ(SLEEPING, thread_stat(last));
    EXPECT_EQ(1u, sem.count());
    thread_interrupt(last, EINTR);
    sem.signal(3);
    thread_join(a);
    thread_join(b);
    thread_join(c);
    EXPECT_EQ(4u, sem.count());
}

TEST(Semaphore, timeout_releases_eligible_follower) {
    semaphore sem;
    auto first = thread_enable_join(thread_create11([&] {
        EXPECT_EQ(-1, sem.wait_interruptible(3, 1000));
        EXPECT_EQ(ETIMEDOUT, errno);
    }));
    auto second = thread_enable_join(thread_create11([&] {
        EXPECT_EQ(0, sem.wait_interruptible(2, 1000000));
    }));
    thread_yield();
    sem.signal(2);
    thread_join(first);
    thread_join(second);
    EXPECT_EQ(0u, sem.count());
}

TEST(Semaphore, arrivals_respect_queued_demand) {
    for (bool ordered : {true, false}) {
        semaphore sem(1, ordered);
        auto head = thread_create11([&] {
            EXPECT_EQ(0, sem.wait_interruptible(2, 1000000));
        });
        auto join = thread_enable_join(head);
        thread_yield_to(head);
        ASSERT_EQ(SLEEPING, thread_stat(head));
        EXPECT_EQ(1u, sem.count());
        if (ordered) {
            EXPECT_EQ(-1, sem.wait(1, 0));
            EXPECT_EQ(ETIMEDOUT, errno);
        } else {
            EXPECT_EQ(0, sem.wait(1, 0));
            sem.signal(1);
        }
        EXPECT_EQ(1u, sem.count());
        sem.signal(1);
        EXPECT_EQ(0u, sem.count());
        thread_join(join);
    }
}

TEST(Semaphore, concurrent_completions_publish_results) {
    for (bool early : {true, false}) {
        semaphore sem;
        int result[128] = {};
        auto waiter = thread_create11([&] {
            EXPECT_EQ(0, sem.wait(128, 1000000));
            for (int i = 0; i < 128; ++i)
                EXPECT_EQ(i + 1, result[i]);
        });
        auto join = thread_enable_join(waiter);
        if (!early) thread_yield_to(waiter);
        std::thread workers[4];
        for (int i = 0; i < 4; ++i) {
            workers[i] = std::thread([&, i] {
                for (int j = i; j < 128; j += 4) {
                    result[j] = j + 1;
                    sem.signal(1);
                }
            });
        }
        if (!early) thread_join(join);
        for (auto& w : workers) w.join();
        if (early) thread_join(join);
        EXPECT_EQ(0u, sem.count());
    }
}

TEST(Semaphore, partial_batch_racing_interrupt) {
    semaphore sem(1);
    auto first = thread_create11([&] {
        EXPECT_EQ(0, sem.wait_interruptible(2));
    });
    auto second = thread_create11([&] {
        EXPECT_EQ(-1, sem.wait_interruptible(3));
        EXPECT_EQ(EINTR, errno);
    });
    auto a = thread_enable_join(first);
    auto b = thread_enable_join(second);
    thread_yield();
    // Hold the same lock as an interrupt arriving during a signal.
    // The sender can pin the first request but must retry the second.
    second->lock.lock();
    std::thread sender([&] { sem.signal(4); });
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!first->lock.locked() && std::chrono::steady_clock::now() < until)
        spin_wait();
    EXPECT_TRUE(first->lock.locked());
    prelocked_thread_interrupt(second, EINTR);
    second->lock.unlock();
    sender.join();
    thread_join(a);
    thread_join(b);
    EXPECT_EQ(3u, sem.count());
}

TEST(Semaphore, full_width_balance) {
    semaphore sem(UINT64_MAX);
    EXPECT_EQ(0, sem.wait(UINT64_MAX));
    auto join = thread_enable_join(thread_create11([&] {
        EXPECT_EQ(0, sem.wait(UINT64_MAX, 1000000));
    }));
    thread_yield();
    sem.signal(UINT64_MAX - 1);
    EXPECT_EQ(UINT64_MAX - 1, sem.count());
    sem.signal(1);
    EXPECT_EQ(0u, sem.count());
    thread_join(join);
}

TEST(Semaphore, mixed_counts_keep_resume_policy) {
    for (bool ordered : {true, false}) {
        semaphore sem(1, ordered);
        ASSERT_EQ(0, sem.wait(1));
        auto big = thread_create11([&] {
            EXPECT_EQ(-1, sem.wait_interruptible(2));
            EXPECT_EQ(EINTR, errno);
        });
        auto first = thread_enable_join(big);
        thread_yield_to(big);
        auto small = thread_create11([&] { EXPECT_EQ(0, sem.wait(1)); });
        auto second = thread_enable_join(small);
        thread_yield_to(small);
        sem.signal(1);
        EXPECT_EQ(SLEEPING, thread_stat(big));
        EXPECT_EQ(ordered ? SLEEPING : READY, thread_stat(small));
        EXPECT_EQ(ordered ? 1u : 0u, sem.count());
        thread_interrupt(big, EINTR);
        thread_join(first);
        thread_join(second);
        EXPECT_EQ(0u, sem.count());
    }
}

TEST(Semaphore, basic) {
    int step = 0;
    semaphore sem(0);
    auto th1 = thread_create11(semaphore_test_catch, &sem, step);
    auto th2 = thread_create11(semaphore_test_hold, &sem, step);
    auto jh1 = thread_enable_join(th1);
    auto jh2 = thread_enable_join(th2);
    thread_join(jh1);
    thread_join(jh2);
}

thread_local int cnt = 0, cnt2 = 0;
void semaphore_heavy(semaphore& sem, int tid) {
//    LOG_DEBUG("enter");
    cnt++;
    cnt2++;
    sem.wait(tid);
    sem.signal(tid + 1);
    cnt--;
}

TEST(Semaphore, heavy) {
    semaphore sem(0);
    const int thread_num = 100000;
    for (int i=1; i<=thread_num;i++) {
        thread_create11(4 * PAGE_SIZE, semaphore_heavy, sem, i);
    }
    LOG_DEBUG("created ` threads", thread_num);
    sem.signal(1);
    auto ret = sem.wait(thread_num+2, 1);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ETIMEDOUT, errno);
    ret = sem.wait(thread_num+1);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(0ULL, sem.m_count);
    wait_for_completion();
}

using Ring = photon::common::RingChannel<
    LockfreeSPSCRingQueue<Delegate<void>, 16>>;

void test_disposable_semaphore(Ring* ring, uint64_t count, uint64_t slat, uint64_t oplat) {
    while (count--) {
        disposable_semaphore sem;
        auto op = [oplat, &sem]() {
            if (oplat) ::usleep(oplat); // operation latency
            sem.signal();               // completion signal
        };
        ring->send(op);
        if (slat) ::usleep(slat);       // submission latency
        int ret = sem.wait(1000*1000);  // wait for completion
        EXPECT_EQ(0, ret);
        if (ret) return;
    }
}

TEST(disposable_semaphore, basic) {
    Ring ring;
    std::thread worker([&]() {
        vcpu_init();
        while(auto cb = ring.recv(0, 0)) cb();
        vcpu_fini();
    });

    test_disposable_semaphore(&ring, 10000, 0, 100);
    test_disposable_semaphore(&ring, 10000, 100, 0);
    test_disposable_semaphore(&ring, 10000, 00, 00);

    ring.send({});
    worker.join();
}

TEST(Sleep, sleep_only_thread) {    //Sleep_sleep_only_thread_Test::TestBody
    // If current thread is only thread and sleeping
    // it should be able to avoid crash during long time sleep
    auto start = photon::now;
    photon::thread_sleep(2);
    auto dt = photon::now - start;
    EXPECT_GT(dt, 1ULL*1024*1024);
    EXPECT_LE(dt, 3ULL*1024*1024);
}

thread_local uint64_t rw_count;
thread_local bool writing = false;
thread_local photon::rwlock rwl;

void *rwlocktest(void* args) {
    uint64_t carg = (uint64_t) args;
    auto mode = carg & ((1ULL<<32) -1);
    auto id = carg >> 32;
    // LOG_DEBUG("locking ", VALUE(id), VALUE(mode));
    rwl.lock(mode);
    LOG_DEBUG("locked ", VALUE(id), VALUE(mode));
    EXPECT_EQ(id, rw_count);
    rw_count ++;
    if (mode == photon::RLOCK)
        EXPECT_FALSE(writing);
    else
        writing = true;
    photon::thread_usleep(100*1000);
    if (mode == photon::WLOCK)
        writing = false;
    LOG_DEBUG("unlocking ", VALUE(id), VALUE(mode));
    rwl.unlock();
    // LOG_DEBUG("unlocked ", VALUE(id), VALUE(mode));
    return NULL;
}

TEST(RWLock, grant_leading_readers_before_writer) {
    rwlock lock;
    ASSERT_EQ(0, lock.lock(WLOCK));
    int readers = 0;
    bool wrote = false;
    auto read = [&] {
        ASSERT_EQ(0, lock.lock(RLOCK));
        EXPECT_FALSE(wrote);
        ++readers;
        lock.unlock();
    };
    auto a = thread_enable_join(thread_create11(read));
    auto b = thread_enable_join(thread_create11(read));
    auto w = thread_enable_join(thread_create11([&] {
        ASSERT_EQ(0, lock.lock(WLOCK));
        EXPECT_EQ(2, readers);
        wrote = true;
        lock.unlock();
    }));
    thread_yield();
    lock.unlock();
    // Neither reader has run yet. Both shares have already been assigned.
    EXPECT_EQ(2, lock.state);
    EXPECT_EQ(0, readers);
    ASSERT_EQ(0, lock.lock(RLOCK));
    EXPECT_TRUE(wrote);
    lock.unlock();
    thread_join(a);
    thread_join(b);
    thread_join(w);
}

TEST(RWLock, new_writers_cannot_overtake_queued_reader) {
    rwlock lock;
    ASSERT_EQ(0, lock.lock(WLOCK));
    bool read = false;
    auto reader = thread_enable_join(thread_create11([&] {
        ASSERT_EQ(0, lock.lock(RLOCK));
        read = true;
        lock.unlock();
    }));
    thread_yield();
    lock.unlock();
    // Reacquire immediately, before the reader has been scheduled. If this
    // succeeds ahead of the reader, a loop of writers could starve it.
    ASSERT_EQ(0, lock.lock(WLOCK));
    EXPECT_TRUE(read);
    lock.unlock();
    thread_join(reader);
}

TEST(RWLock, interrupted_writer_passes_turn_to_next_writer) {
    rwlock lock;
    ASSERT_EQ(0, lock.lock(RLOCK));
    auto th = thread_create11([&] {
        EXPECT_EQ(-1, lock.lock(WLOCK));
        EXPECT_EQ(EINTR, errno);
    });
    auto victim = thread_enable_join(th);
    bool wrote = false;
    auto writer = thread_enable_join(thread_create11([&] {
        ASSERT_EQ(0, lock.lock(WLOCK));
        wrote = true;
        lock.unlock();
    }));
    thread_yield();
    thread_interrupt(th, EINTR);
    lock.unlock();
    // An empty wait queue must not let a newcomer overtake the chosen writer.
    ASSERT_EQ(0, lock.lock(RLOCK));
    EXPECT_TRUE(wrote);
    lock.unlock();
    thread_join(victim);
    thread_join(writer);
}

TEST(RWLock, checklock) {
    std::vector<photon::join_handle*> handles;
    rw_count = 0;
    writing = false;
    for (uint64_t i=0; i<100;i++) {
        uint64_t arg = (i << 32) | (rand()%10 < 7 ? photon::RLOCK : photon::WLOCK);
        handles.emplace_back(
            photon::thread_enable_join(
                photon::thread_create(&rwlocktest, (void*)arg)
            )
        );
    }
    for (auto &x : handles)
        photon::thread_join(x);
    EXPECT_EQ(100ULL, rw_count);
}

void* interrupt(void* th) {
    photon::thread_interrupt((photon::thread*)th, EALREADY);
    return 0;
}

TEST(RWLock, interrupt) {
    rwlock rwl;
    int ret = rwl.lock(photon::WLOCK); // write lock
    EXPECT_EQ(0, ret);
    ret = rwl.lock(photon::RLOCK, 1000ULL); // it should not be locked
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ETIMEDOUT, errno);
    photon::thread_create(&interrupt, photon::CURRENT);
    ret = rwl.lock(photon::RLOCK);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EALREADY, errno);
}

TEST(RWLock, smp) {
    rwlock lock;
    std::vector<std::thread> ths;
    for (int i=0 ;i< 10;i++) {
        ths.emplace_back([&]{
            photon::vcpu_init();
            DEFER(photon::vcpu_fini());
            for (int i = 0; i < 100; i++){
                auto ret = lock.lock(WLOCK);
                // LOG_INFO("Locked");
                EXPECT_EQ(0, ret);
                EXPECT_EQ(-1, lock.state);
                // LOG_INFO("Unlock");
                lock.unlock();
            }
        });
    }
    for (auto&x: ths) {
        x.join();
    }
}

void run_all_tests(uint32_t i)
{
#define RUN_TEST(A, B) LOG_DEBUG("vCPU #", i, ": "#A":"#B); A##_##B##_Test().TestBody();
    RUN_TEST(Sleep, queue);
    RUN_TEST(Sleep, sleep_only_thread);
    RUN_TEST(ThreadTest, HandleNoneZeroInput);
    RUN_TEST(ListTest, HandleNoneZeroInput);
    RUN_TEST(Perf, ThreadSwitch);
    RUN_TEST(Timer, OneShot);
    RUN_TEST(Timer, Reuse);
    RUN_TEST(Timer, Reapting);
    RUN_TEST(Thread, function);
    RUN_TEST(thread11, example);
    RUN_TEST(thread11, test);
    RUN_TEST(Semaphore, basic);
    RUN_TEST(Semaphore, heavy);
    // RUN_TEST(ThreadPool, test);
    RUN_TEST(RWLock, checklock);
    RUN_TEST(RWLock, interrupt);
    wait_for_completion(i);
#undef RUN_TEST
}

int running_all_tests = 0;
void vcpu_start(uint32_t i)
{
    LOG_DEBUG("vCPU #` begin", i);
    while(running_all_tests)
        run_all_tests(i);
    LOG_DEBUG("vCPU #` end", i);
}

TEST(saturated, add)
{
    uint64_t cases[][3] = {
        {10ULL, -1ULL, -1ULL},
        {10ULL, -9ULL, -1ULL},
        {1ULL, 2ULL, 3ULL},
        {10ULL, 3ULL, 13ULL},
        {100ULL, 4ULL, 104ULL},
        {1000ULL, 5ULL, 1005ULL},
    };
    for (auto& x: cases) {
        auto z = sat_add(x[0], x[1]);
        EXPECT_EQ(x[2], z);
    }
}

__attribute__((noinline))
void test_sat_sub()
{
    auto c = sat_sub(1, 2);
    DevNull(&c, sizeof(c));
}

TEST(saturated, sub)
{
    test_sat_sub();
    uint64_t cases[][3] = {
        {10ULL, 1ULL, 9ULL},
        {10ULL, 9ULL, 1ULL},
        {1ULL, 2ULL, 0ULL},
        {10ULL, 30ULL, 0ULL},
        {100ULL, 400ULL, 0ULL},
        {1000ULL, 5000ULL, 0ULL},
    };
    for (auto& x: cases) {
        auto z = sat_sub(x[0], x[1]);
        EXPECT_EQ(x[2], z);
    }
}

void* to_ctx(void*)
{
    LOG_DEBUG("target context");
    return 0;
}

void defer_ctx(void* th)
{
    LOG_DEBUG("run function by hijack-ing context ", th);
    auto p = malloc(34798);
    printf("%p\n", p);
    free(p);
}

TEST(context_switch, defer)
{
    auto th = thread_create(&to_ctx, nullptr);
    auto r = prepare_usleep(1000*1000, nullptr);
    switch_context_defer(r.from, r.to, &defer_ctx, th);
}

template<typename...Ts>
void std_threads_create_join(int N, Ts&&...xs)
{
    std::vector<std::thread> ths;
    for (int i=0; i<N; ++i)
    {
        ths.emplace_back(std::forward<Ts>(xs)...);
    }
    // for (int i=0; i<30; ++i)
    // {
    //     ::sleep(1);
    //     auto _interrupted = photon::_interrupted.load();
    //     LOG_DEBUG(VALUE(_interrupted));
    // }
    for (size_t i=0; i<ths.size(); ++i)
    {
        ths[i].join();
        LOG_DEBUG("finished ths[`].join()", i);
    }
}

void photon_do(int n, thread_entry start, void* args)
{
    photon::vcpu_init();
    photon::threads_create_join(n, start, args);
    photon::vcpu_fini();
}

struct smp_args
{
    std::atomic<int> running{0}, counter{0};
    waitq q;
};

void* test_smp_waitq_waiter(void* args_)
{
    auto args = (smp_args*)args_;
    args->running.fetch_add(1);
    uint64_t last_t = 0;
    while(args->q.wait() == 0) {
        auto c = args->counter++;
        if (photon::now - last_t > 10*1024*1024) {
            LOG_INFO("got resumed: ", c);
            last_t = photon::now;
        }
    }
    LOG_INFO("got EINTR (errno=`) and exit", errno);
    args->running.fetch_add(-1);
    return 0;
}

void test_smp_waitq_resumer(int n, smp_args* args)
{
    for (int j = 0; j < n*n*n; ++j)
    {
        ::usleep(rand()%1024 + 1024);
        args->q.resume_one();
    }
}

struct CountingEngine : photon::NullEventEngine {
    std::atomic<int> cancels{0};
    int waits = 0;

    int cancel_wait() override {
        ++cancels;
        return NullEventEngine::cancel_wait();
    }

    ssize_t wait_and_fire_events(uint64_t timeout) override {
        if (!timeout) return 0;
        std::unique_lock<std::mutex> guard(_mutex);
        ++waits;
        _cvar.notify_all();
        _cvar.wait_for(guard, std::chrono::seconds(5), [&] { return notify.load(); });
        return 0;
    }

    bool wait_until_armed() {
        std::unique_lock<std::mutex> guard(_mutex);
        return _cvar.wait_for(guard, std::chrono::seconds(5), [&] { return waits > 0; });
    }
};

TEST(smp, continuous_handoffs_exhaust_probe_budget) {
    HandoffBudget budget;
    std::atomic<bool> pending{true};
    uint64_t stamp = 0;
    for (uint32_t i = 0; i < HandoffBudget::max_checks; ++i) {
        stamp += HandoffBudget::quiet_us / 2;
        ASSERT_TRUE(budget.probe(pending, stamp));
    }
    // Repeated hits cannot pay for more spins, even across many milliseconds.
    for (int i = 0; i < 8; ++i) {
        stamp += HandoffBudget::quiet_us - 1;
        EXPECT_FALSE(budget.probe(pending, stamp));
    }
    EXPECT_FALSE(budget.probe(pending, stamp - 1));
    stamp += HandoffBudget::quiet_us;
    EXPECT_TRUE(budget.probe(pending, stamp));
    pending = false;
    EXPECT_FALSE(budget.probe(pending, stamp));
    pending = true;
    EXPECT_FALSE(budget.probe(pending, stamp));
}

TEST(smp, notification_before_sleep) {
    auto cpu = CURRENT->get_vcpu();
    CountingEngine engine;
    auto saved = cpu->master_event_engine;
    cpu->master_event_engine = &engine;
    DEFER(cpu->master_event_engine = saved);

    photon::condition_variable cv;
    semaphore sem;
    std::vector<join_handle*> joins;
    for (int i = 0; i < 8; ++i) {
        joins.push_back(thread_enable_join(thread_create11([&] {
            EXPECT_EQ(0, cv.wait_no_lock(1000000));
        })));
        joins.push_back(thread_enable_join(thread_create11([&] {
            EXPECT_EQ(0, sem.wait(1, 1000000));
        })));
    }
    auto victim = thread_create11([] {
        EXPECT_EQ(-1, thread_usleep(1000000));
        EXPECT_EQ(EINTR, errno);
    });
    joins.push_back(thread_enable_join(victim));
    thread_yield();
    std::thread([&] {
        EXPECT_EQ(8, cv.notify_all());
        sem.signal(8);
    }).join();
    EXPECT_EQ(0, engine.cancels.load());
    EXPECT_EQ(16u, get_info(INFO_STANDBY_THREAD_NUM));
    // The idler's last check must catch work posted before it armed.
    EXPECT_FALSE(cpu->wait_for_work(100000));
    EXPECT_EQ(0, engine.waits);
    std::thread([&] { thread_interrupt(victim, EINTR); }).join();
    EXPECT_EQ(0, engine.cancels.load());
    EXPECT_EQ(17u, get_info(INFO_STANDBY_THREAD_NUM));
    EXPECT_FALSE(cpu->wait_for_work(100000));
    for (auto join : joins) thread_join(join);
    EXPECT_EQ(0u, sem.count());
}

TEST(smp, interrupt_between_arm_and_wait) {
    // Deliver from another OS thread after the idler has armed but before
    // the engine enters its blocking wait. No timing assumptions needed.
    struct Engine : CountingEngine {
        photon::thread* victim = nullptr;
        ssize_t wait_and_fire_events(uint64_t timeout) override {
            if (!victim) return NullEventEngine::wait_and_fire_events(timeout);
            std::thread([&] { thread_interrupt(victim, EINTR); }).join();
            EXPECT_EQ(bool(timeout), notify.load());
            return NullEventEngine::wait_and_fire_events(timeout);
        }
    } engine;
    auto cpu = CURRENT->get_vcpu();
    auto saved = cpu->master_event_engine;
    cpu->master_event_engine = &engine;
    DEFER(cpu->master_event_engine = saved);

    for (auto timeout : {0, 100000}) {
        engine.victim = thread_create11([] {
            EXPECT_EQ(-1, thread_usleep(1000000));
            EXPECT_EQ(EINTR, errno);
        });
        auto join = thread_enable_join(engine.victim);
        thread_yield_to(engine.victim);
        EXPECT_TRUE(cpu->wait_for_work(timeout));
        EXPECT_EQ(timeout ? 1 : 0, engine.cancels.load());
        engine.victim = nullptr;
        thread_join(join);
    }
}

TEST(smp, notification_during_sleep) {
    auto cpu = CURRENT->get_vcpu();
    CountingEngine engine;
    auto saved = cpu->master_event_engine;
    cpu->master_event_engine = &engine;
    DEFER(cpu->master_event_engine = saved);

    photon::condition_variable cv;
    std::vector<join_handle*> joins;
    for (int i = 0; i < 8; ++i) {
        joins.push_back(thread_enable_join(thread_create11([&] {
            EXPECT_EQ(0, cv.wait_no_lock(1000000));
        })));
    }
    thread_yield();
    std::thread sender([&] {
        EXPECT_TRUE(engine.wait_until_armed());
        EXPECT_EQ(8, cv.notify_all());
    });
    EXPECT_TRUE(cpu->wait_for_work(1000000));
    sender.join();
    EXPECT_EQ(1, engine.cancels.load());
    for (auto join : joins) thread_join(join);
}

TEST(smp, waitq)
{
    smp_args args;
    constexpr int N = 9;
    std::thread waiter(&photon_do,
        N, &test_smp_waitq_waiter, &args);
    while(args.running.load() != N) ::usleep(1000);

    std_threads_create_join(N,
        &test_smp_waitq_resumer, N*2, &args);

    while(args.running.load() > 0)
    {
        args.q.resume_all(EINTR);
        ::usleep(1000);
    }
    waiter.join();
}

struct smp_mutex_args
{
    photon::mutex mutex;
    int n, counter = 0;
};

void* test_smp_mutex(void* args_)
{
    auto args = (smp_mutex_args*)args_;
    auto m = args->n * args->n;
    for (int i = 0; i < m*m; ++i)
    {
        photon::thread_yield();
        SCOPED_LOCK(args->mutex);
        args->counter++;
    }
    return 0;
}

smp_mutex_args* _smp_args;
TEST(smp, mutex)
{
    smp_mutex_args args;
    _smp_args = &args;
    auto n = args.n = 8;
    std_threads_create_join(n, &photon_do, n*n, &test_smp_mutex, &args);
    EXPECT_EQ(n*n*n*n*n*n*n, args.counter);
}


std::atomic<uint64_t> srw_count;
std::atomic<bool> swriting;
photon::rwlock srwl;

void *smprwlocktest(void* args) {
    uint64_t carg = (uint64_t) args;
    auto mode = carg & ((1ULL<<32) -1);
    auto id = carg >> 32;
    // LOG_DEBUG("locking ", VALUE(id), VALUE(mode));
    srwl.lock(mode);
    LOG_DEBUG("locked ", VALUE(id), VALUE(mode));
    srw_count ++;
    if (mode == photon::RLOCK)
        EXPECT_FALSE(swriting);
    else {
        swriting = true;
    }
    photon::thread_usleep(1000);
    if (mode == photon::WLOCK)
        swriting = false;
    LOG_DEBUG("unlocking ", VALUE(id), VALUE(mode));
    srwl.unlock();
    // LOG_DEBUG("unlocked ", VALUE(id), VALUE(mode));
    return NULL;
}

TEST(smp, rwlock) {
    srw_count = 0;
    swriting = false;
    std_threads_create_join(10, [&]{
        photon::vcpu_init();
        DEFER(photon::vcpu_fini());
        std::vector<photon::join_handle*> handles;
        for (uint64_t i=0; i<100;i++) {
            uint64_t arg = (i << 32) | (rand()%10 < 7 ? photon::RLOCK : photon::WLOCK);
            handles.emplace_back(
                photon::thread_enable_join(
                    photon::thread_create(&smprwlocktest, (void*)arg)
                )
            );
        }
        for (auto &x : handles)
            photon::thread_join(x);
    });
    EXPECT_EQ(1000ULL, srw_count);
}

struct smp_cvar_args
{
    photon::mutex mutex;
    photon::condition_variable cvar;
    atomic<uint64_t> sent{0}, missed{0};
    atomic<uint64_t> senders{0}, recvers{0};
    atomic<uint64_t> recvd{0};
    int n;
};

void* test_smp_cvar_recver(void* args_)
{
    auto args = (smp_cvar_args*)args_;
    args->recvers++;
    while(true)
    {
        {
            thread_yield();
            SCOPED_LOCK(args->mutex);
            int ret = args->cvar.wait(args->mutex);
            EXPECT_EQ(ret, 0);
            args->recvd++;
        }
        if (args->senders == 0) break;
        thread_usleep(rand() % 128);
    }
    args->recvers--;
    return 0;
}

void* test_smp_cvar_sender(void* args_)
{
    auto args = (smp_cvar_args*)args_;
    args->senders++;
    auto m = args->n * args->n;
    for (int i=0; i<m*m; ++i)
    {
        if (rand() % 16) {
            auto th = args->cvar.notify_one();
            if (th) args->sent++;
            else args->missed++;
        } else {
            auto n = args->cvar.notify_all();
            // LOG_DEBUG("notify_all()ed to ` threads", n);
            args->sent += n;
        }
        thread_usleep(rand() % 128);
    }
    args->senders--;
    return 0;
}

void* test_smp_cvar(void* args_)
{
    auto args = (smp_cvar_args*)args_;
    auto th = thread_create(&test_smp_cvar_recver, args);
    thread_enable_join(th);
    test_smp_cvar_sender(args);
    if (args->senders == 0)
        while(args->recvers > 0)
        {
            thread_usleep(rand() % 128);
            auto n = args->cvar.notify_all();
            args->sent += n;
        }
    thread_join((join_handle*)th);
    return 0;
}

TEST(get, info) {
    EXPECT_EQ(get_vcpu_num(), 1);
    auto expect_info = [](uint64_t run, uint64_t standby, uint64_t sleep) {
        EXPECT_EQ(get_info(INFO_RUNNABLE_THREAD_NUM), run);
        EXPECT_EQ(get_info(INFO_STANDBY_THREAD_NUM), standby);
        EXPECT_EQ(get_info(INFO_SLEEPING_THREAD_NUM), sleep);
        EXPECT_EQ(get_info(INFO_THREAD_NUM), run + sleep);
    };
    expect_info(2, 0, 0);
    photon::condition_variable cvar;
    thread_create11([&]() { cvar.wait_no_lock(); });
    expect_info(3, 0, 0);
    thread_yield();
    expect_info(2, 0, 1);
    cvar.notify_one();
    expect_info(3, 0, 0);
    thread_yield();
    expect_info(2, 0, 0);
}

TEST(smp, cvar)
{
    smp_cvar_args args;
    auto n = args.n = 18;
    std_threads_create_join(n, &photon_do, n, &test_smp_cvar, &args);
    EXPECT_EQ(args.recvd, args.sent);
    auto sent = args.sent.load();
    auto missed = args.missed.load();
    auto recvd = args.recvd.load();
    LOG_DEBUG(VALUE(sent), VALUE(missed), VALUE(recvd));
}

struct smp_semaphore_args
{
    photon::semaphore sem;
    int n;
};

void* test_smp_semaphore(void* args_)
{
    auto args = (smp_semaphore_args*)args_;
    auto m = args->n;// * args->n;
    for (int i=1; i<=m*m; ++i)
    {
        args->sem.wait(i);
        thread_usleep(rand()%64 + i*32);
        args->sem.signal(i+1);
    }
    return 0;
}

TEST(smp, semaphore)
{
    smp_semaphore_args args;
    auto n = args.n = 10ULL;
    args.sem.signal(n/2);
    std_threads_create_join(n, &photon_do,
        n*n, &test_smp_semaphore, &args);
    EXPECT_EQ(args.sem.m_count, n*n*n*n*n + n/2ULL);
}

TEST(sleep_defer, shutdown_caps_sleep_and_preserves_callback) {
    int calls = 0;
    auto th = thread_create11([&] {
        EXPECT_EQ(-1, thread_usleep_defer(1000000, [&] { ++calls; }));
        EXPECT_EQ(EPERM, errno);
        EXPECT_EQ(-1, thread_usleep(1000000));
        EXPECT_EQ(EPERM, errno);
    });
    auto join = thread_enable_join(th);
    thread_shutdown(th);
    for (int i = 0; i < 2; ++i) {
        thread_yield_to(th);
        EXPECT_EQ(SLEEPING, thread_stat(th));
        EXPECT_LE(th->ts_wakeup, photon::now + 10000);
        thread_resume(th);
    }
    thread_join(join);
    EXPECT_EQ(1, calls);
}

TEST(sleep_defer, basic) {
    for (int i = 0; i < 1000; i++) {
        auto start = photon::now;
        auto th = CURRENT;
        std::atomic_bool flag(false), ready(false);
        std::thread([th, &flag, &ready] {
            ready.store(true);
            while (!flag.load()) {
                sched_yield();
            }
            photon::thread_interrupt(th, ENXIO);
        }).detach();
        while (!ready.load()) photon::thread_yield();
        auto ret = photon::thread_usleep_defer(1000ULL * 1000, [&flag] {
            flag.store(true);
        });
        EXPECT_EQ(-1, ret);
        EXPECT_EQ(ENXIO, errno);
        EXPECT_LT(photon::now - start, 1000ULL * 1000);
    }
}

TEST(mutex, timeout_is_zero) {
    // when timeout is zero
    // mutex.lock should works like try_lock with multi thread(smp) support
    std::vector<std::thread> ths;
    photon::mutex mtx;
    std::atomic<int> cnt(0);
    for (int i=0;i<32;i++) {
        ths.emplace_back([&]{
            photon::vcpu_init();
            DEFER(photon::vcpu_fini());
            for(int j=0;j<10000;j++) {
                auto ret = mtx.lock(0);
                if (ret == 0)
                    mtx.unlock();
                if (ret != 0)
                    cnt ++;
            }
        });
    }
    for(auto &th : ths) th.join();
    LOG_INFO("Meet ` lock timeout, all work finished", cnt.load());
}

#if defined(_WIN64)
#define SAVE_REG(R) register uint64_t R asm(#R); volatile uint64_t saved_##R = R;
#define CHECK_REG(R) asm volatile ("" : "=m"(saved_##R)); if (saved_##R != R) puts(#R " differs after context switch!");
#else
#define SAVE_REG(R)
#define CHECK_REG(R)
#endif

void* waiter(void* arg) {
    auto p = (int*)arg;
    LOG_INFO("Start", VALUE(p), VALUE(*p));
    SAVE_REG(rbx);
    SAVE_REG(rsi);
    SAVE_REG(rdi);
    SAVE_REG(r12);
    SAVE_REG(r13);
    SAVE_REG(r14);
    SAVE_REG(r15);
    SAVE_REG(rbp);
    SAVE_REG(rsp);
    photon::thread_usleep(1ULL * 1000 * 1000);
    CHECK_REG(rbx);
    CHECK_REG(rsi);
    CHECK_REG(rdi);
    CHECK_REG(r12);
    CHECK_REG(r13);
    CHECK_REG(r14);
    CHECK_REG(r15);
    CHECK_REG(rbp);
    CHECK_REG(rsp);
    (*p)--;
    LOG_INFO("Fin", VALUE(p), VALUE(*p));
    return nullptr;
}

void* somework(void* arg) {
    auto vcpu = (photon::vcpu_base*)arg;
    LOG_INFO("Work on `", photon::get_vcpu());
    EXPECT_NE(vcpu, photon::get_vcpu());
    return nullptr;
}

TEST(photon, migrate) {
    vcpu_base* vcpu = nullptr;
    photon::thread *th;
    photon::semaphore sem, semdone;
    std::thread worker([&vcpu, &sem, &th, &semdone]{
        photon::vcpu_init();
        DEFER(photon::vcpu_fini());
        th = CURRENT;
        vcpu = photon::get_vcpu();
        sem.signal(1);
        LOG_TEMP("WORKER READY ", CURRENT);
        semdone.wait(1);
        LOG_TEMP("WORKER DONE ", CURRENT);
    });
    sem.wait(1);
    auto task = photon::thread_create({somework, photon::get_vcpu()});
    photon::thread_enable_join(task);
    LOG_TEMP("task READY ", task);
    auto ret = photon::thread_migrate(task, vcpu);
    LOG_TEMP("migrate DONE ", ret);
    photon::thread_join(task);
    LOG_TEMP("task join");
    semdone.signal(1);
    LOG_TEMP("worker interrupt");
    worker.join();
    LOG_TEMP("worker join");
}

TEST(photon, wait_all) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    auto start = tv.tv_sec * 1000 * 1000 + tv.tv_usec;
    int count = 0;
    for (int i = 0; i < 10; i++) {
        count++;
        thread_create(waiter, &count);
    }
    wait_all();
    gettimeofday(&tv, NULL);
    auto end = tv.tv_sec * 1000 * 1000 + tv.tv_usec;
    EXPECT_GE(end - start, 999 * 1000);
    EXPECT_LE(end - start, 1024 * 1024);
    EXPECT_EQ(0, count);
}

void wait_to_be_interrupt() {
    auto th = CURRENT;
    photon::thread_usleep_defer(
        -1ULL, [&]{
            std::thread([&]{
                photon::thread_interrupt(th);
            }).detach();
        }
    );
}

TEST(photon, yield_to_standby) {
    auto th = photon::thread_enable_join(photon::thread_create11(wait_to_be_interrupt));
    photon::thread_yield_to((photon::thread*)th);
    while(((photon::thread*)th)->state != states::STANDBY)
        ::sched_yield();
    EXPECT_EQ(states::STANDBY, ((photon::thread*)th)->state);
    photon::thread_yield_to((photon::thread*)th);
    photon::thread_join(th);
}

static char* topbuf = nullptr;
void recursive_call(int level = 1024) {
    char buf[4096];
    topbuf = &buf[0];
    strncpy(buf, "Hello, stack", 13);
    if (level)
        recursive_call(level - 1);
}

void* testwork(void*) {
    recursive_call();
    // there are 4MB stack used;
    stack_pages_gc();
    EXPECT_STRNE("Hello, stack", topbuf);
    return nullptr;
}

#if !defined(__aarch64__) && defined(__linux__)
TEST(photon, free_stack) {
    auto th = thread_enable_join(thread_create(&testwork, nullptr));
    thread_join(th);
}
#endif

void* __null_work(void*) {
    LOG_INFO("RUNNING");
    photon::thread_usleep(1ULL * 1000 * 1000);
    LOG_INFO("DONE");
    return nullptr;
}

TEST(smp, join_on_smp) {
    photon::semaphore sem(0);
    photon::condition_variable cv;
    photon::mutex mtx;
    std::vector<photon::join_handle*> jh;
    std::vector<std::thread> jt;
    jh.clear();
    for (int i=0;i<3;i++) {
        jt.emplace_back([&]{
            photon::vcpu_init();
            DEFER({
                LOG_INFO("before FINI");
                photon::vcpu_fini();
                LOG_INFO("FINI");
            });
            {
                photon::scoped_lock locker(mtx);
                jh.emplace_back(photon::thread_enable_join(photon::thread_create(__null_work, nullptr)));
                sem.signal(1);
            }
            cv.wait_no_lock();
            LOG_INFO("STD thread done, ", VALUE(::CURRENT->vcpu->nthreads.load()));
        });
    }
    sem.wait(3);
    LOG_INFO("threads ready to join");
    for (auto &x : jh) {
        photon::thread_join(x);
    }
    LOG_INFO("photon threads joined");
    cv.notify_all();
    for (auto &x : jt) {
        x.join();
    }
    LOG_INFO("std threads joined");
}

TEST(makesure_yield, basic) {
    static volatile bool mark = true;
    photon::thread_create11([&]{
        photon::thread_usleep(100*1000);
        mark=false;
    });
    while (mark) {
        SCOPE_MAKESURE_YIELD;
#ifdef __aarch64__
        asm volatile("isb" : : : "memory");
#else
        _mm_pause();
#endif
    }
    EXPECT_EQ(false, mark);
}


TEST(thread11, lambda) {
    photon::semaphore sem(0);
    photon::thread_create11([&]{
        sem.signal(1);
    });
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    auto lambda = [](photon::semaphore &sem){
        sem.signal(1);
    };
    photon::thread_create11(lambda, std::ref(sem));
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    auto lambda2 = [&sem]{
        sem.signal(1);
    };
    photon::thread_create11(lambda2);
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
}

struct simple_functor {
    void operator()(char) {}
};

struct simple_typed_functor {
    int operator()(char) { return 0; }
};

struct overloaded_functor {
    void operator()(char) {}
    void operator()(int) {}
};

struct dumb_object {};

struct static_member_function {
    static void somefunc(char) {}
};

struct member_function_bind {
    void somefunc() {}
} mf;

void func(void*, char) {}

TEST(thread11, functor_trait) {
    char x = rand();
    auto lambda = [](){};
    auto lambda2 = [x](char) {(void)x; };
    auto lambda3 = [lambda, &x]()->int { lambda(); return (int)x; };
    auto bind_obj = std::bind(&member_function_bind::somefunc, &mf);

    EXPECT_EQ(true, (is_functor<simple_functor, char>::value));
    EXPECT_EQ(true, (is_functor<simple_typed_functor, char>::value));
    EXPECT_EQ(true, (is_functor<overloaded_functor, char>::value));
    EXPECT_EQ(true, (is_functor<overloaded_functor, int>::value));
    EXPECT_EQ(true, (is_functor<decltype(lambda)>::value));
    EXPECT_EQ(true, (is_functor<typename std::add_lvalue_reference<decltype(lambda)>::type>::value));
    EXPECT_EQ(true, (is_functor<typename std::add_rvalue_reference<decltype(lambda)>::type>::value));
    EXPECT_EQ(true, (is_functor<decltype(lambda2), char>::value));
    EXPECT_EQ(true, (is_functor<decltype(lambda3)>::value));
    EXPECT_EQ(true, (is_functor<decltype(bind_obj)>::value));
    EXPECT_EQ(false, (is_functor<dumb_object>::value));
    EXPECT_EQ(false, (is_functor<static_member_function, char>::value));
    EXPECT_EQ(false, (is_functor<decltype(&static_member_function::somefunc), char>::value));
    EXPECT_EQ(false, (is_functor<size_t>::value));
}

struct invoke_functor {
    photon::semaphore &sem;
    void operator()(char) {
        sem.signal(1);
    }
};

struct invoke_typed_functor {
    photon::semaphore &sem;
    int operator()(char) {
        sem.signal(1);
        return 0;
    }
};

struct invoke_overloaded_functor {
    photon::semaphore &sem;
    void operator()(char) {
        sem.signal(1);
        LOG_DEBUG("functor overloading: ", "void(char)");
    }
    void operator()(int) {
        sem.signal(2);
        LOG_DEBUG("functor overloading: ", "void(int)");
    }
};

struct invoke_function_bind {
    photon::semaphore &sem;
    void somefunc() {
        sem.signal(1);
    }
};

TEST(thread11, functor_invoke) {
    photon::semaphore sem;
    char x = 1;
    auto lambda = [&sem](){sem.signal(1);};
    auto lambda2 = [x](photon::semaphore&sem) { sem.signal(x); };
    auto lambda3 = [lambda2, &x, &sem]()->int { lambda2(sem); return (int)x; };
    invoke_function_bind mf{sem};
    auto bind_obj = std::bind(&invoke_function_bind::somefunc, &mf);

    invoke_functor ivf1{sem};
    invoke_typed_functor ivf2{sem};
    invoke_overloaded_functor ivf3{sem};

    thread_create11(ivf1, 'x');
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    thread_create11(ivf2, 'x');
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    thread_create11(ivf3, 'x');
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    thread_create11(ivf3, 123);
    EXPECT_EQ(0, sem.wait(2, 1ULL*1000*1000));
    thread_create11(lambda);
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    thread_create11(lambda2, std::ref(sem));
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    thread_create11(lambda3);
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
    thread_create11(bind_obj);
    EXPECT_EQ(0, sem.wait(1, 1ULL*1000*1000));
}

TEST(thread11, functor_param) {
    photon::semaphore sem;
    int arr[8] = {0};
    for (int i=0;i<8;i++) {
        thread_create11([&](int x){
            arr[x] ++;
            LOG_INFO(VALUE(x));
            sem.signal(1);
        }, i);
    }
    sem.wait(8);
    for (int i=0;i<8;i++) {
        EXPECT_EQ(1, arr[i]);
    }
    memset(arr, 0, sizeof(arr));
    for (int i=0;i<8;i++) {
        thread_create11([i, &arr, &sem](){
            arr[i] ++;
            LOG_INFO(VALUE(i));
            sem.signal(1);
        });
    }
    sem.wait(8);
    for (int i=0;i<8;i++) {
        EXPECT_EQ(1, arr[i]);
    }
}

struct IntNode : intrusive_list_node<IntNode> {
    int x;
    IntNode() = default;
};

TEST(intrusive_list, split) {
    intrusive_list<IntNode> testlist;
    IntNode intarr[100];

    for (int i=0;i<100;i++) {
        intarr[i].x=i;
        testlist.push_back(&intarr[i]);
    }

    // since testlist member are on stack
    // just set to clear, without delete
    DEFER(testlist.node = nullptr);

    auto sp = testlist.split_front_exclusive(&intarr[50]);
    DEFER(sp.node = nullptr);
    int cnt = 0;
    for (auto x : sp) {
        EXPECT_EQ(cnt, x->x);
        cnt++;
    }
    EXPECT_EQ(50, cnt);
    for (auto x : testlist) {
        EXPECT_EQ(cnt, x->x);
        cnt++;
    }
    EXPECT_EQ(100, cnt);

    auto ssp = sp.split_front_inclusive(&intarr[15]);
    DEFER(ssp.node = nullptr);
    cnt = 0;
    for (auto x : ssp) {
        EXPECT_EQ(cnt, x->x);
        cnt++;
    }
    EXPECT_EQ(16, cnt);
    for (auto x : sp) {
        EXPECT_EQ(cnt, x->x);
        cnt++;
    }
    EXPECT_EQ(50, cnt);

    auto esplit = ssp.split_front_exclusive(&intarr[0]);
    DEFER(esplit.node = nullptr);
    EXPECT_EQ(nullptr, esplit.node);
    cnt = 0;
    for (auto x : ssp) {
        EXPECT_EQ(cnt, x->x);
        cnt++;
    }
    EXPECT_EQ(16, cnt);

    auto isplit = ssp.split_front_inclusive(&intarr[15]);
    DEFER(isplit.node = nullptr);
    EXPECT_EQ(nullptr, ssp.node);
    cnt = 0;
    for (auto x : isplit) {
        EXPECT_EQ(cnt, x->x);
        cnt++;
    }
    EXPECT_EQ(16, cnt);

    auto psplit = isplit.split_by_predicate([](IntNode* x){ return x->x < 3; });
    DEFER(psplit.node = nullptr);
    cnt = 0;
    for (auto x : psplit) {
        EXPECT_EQ(cnt, x->x);
        cnt++;
    }
    EXPECT_EQ(3, cnt);

}

TEST(mutex, wake_without_handoff_requeues) {
    for (bool contending : {false, true}) {
        photon::mutex m(0, contending);
        photon::scoped_lock owner(m);
        bool acquired = false;
        auto th = thread_create11([&] {
            photon::scoped_lock lock(m);
            acquired = true;
        });
        auto join = thread_enable_join(th);
        thread_yield_to(th);
        thread_interrupt(th, -1);
        thread_yield_to(th);
        EXPECT_EQ(SLEEPING, thread_stat(th));
        EXPECT_FALSE(acquired);
        owner.unlock();
        thread_join(join);
        EXPECT_TRUE(acquired);
    }
}

TEST(mutex, handoff_skips_interrupted_waiter) {
    photon::mutex m(0);
    m.lock();
    int order = 0;
    auto first = thread_enable_join(thread_create11([&] {
        EXPECT_EQ(0, m.lock());
        EXPECT_EQ(0, order++);
        m.unlock();
    }));
    auto victim = thread_create11([&] {
        EXPECT_EQ(-1, m.lock());
        EXPECT_EQ(EINTR, errno);
    });
    auto second = thread_enable_join(victim);
    auto third = thread_enable_join(thread_create11([&] {
        EXPECT_EQ(0, m.lock());
        EXPECT_EQ(1, order++);
        m.unlock();
    }));
    thread_yield();
    thread_interrupt(victim, EINTR);
    m.unlock();
    // The first waiter owns the mutex even before it runs.
    EXPECT_EQ(-1, m.try_lock());
    thread_join(first);
    thread_join(second);
    thread_join(third);
    EXPECT_EQ(2, order);
}

TEST(condition_variable, notify_as_soon_as_sleeping) {
    photon::condition_variable cv;
    auto waiter = CURRENT;
    std::atomic<bool> stop{false};
    // Once SLEEPING is visible, the notifier must find the first waiter
    // even if the vCPU has not finished switching stacks.
    std::thread notifier([&] {
        for (int i = 0; !stop.load(); ++i) {
            while (thread_stat(waiter) != SLEEPING) {
                if (stop.load()) return;
                spin_wait();
            }
            if (i % 2) {
                ASSERT_EQ(1, cv.notify_all());
            } else {
                ASSERT_EQ(waiter, cv.notify_one());
            }
        }
    });
    DEFER({ stop = true; notifier.join(); });
    for (int i = 0; i < 128; ++i) {
        ASSERT_EQ(0, cv.wait_no_lock(1000000));
        EXPECT_EQ(nullptr, cv.notify_one());
        EXPECT_EQ(0, cv.notify_all());
    }
}

TEST(condition_variable, notify_and_interrupt_reacquire_mutex) {
    photon::condition_variable cv;
    photon::mutex m(0);
    int finished = 0;
    auto waiter = [&](int reason) {
        SCOPED_LOCK(m);
        int ret = cv.wait(m);
        int err = errno;
        EXPECT_EQ(reason ? -1 : 0, ret);
        if (reason) { EXPECT_EQ(reason, err); }
        EXPECT_EQ(CURRENT, m.owner.load());
        ++finished;
    };
    auto a = thread_create11(waiter, 0);
    auto b = thread_create11(waiter, EINTR);
    auto first = thread_enable_join(a);
    auto second = thread_enable_join(b);
    thread_yield();
    {
        SCOPED_LOCK(m);
        EXPECT_EQ(a, cv.notify_one());
        thread_interrupt(b, EINTR);
        thread_yield();
        EXPECT_EQ(0, finished);
    }
    thread_join(first);
    thread_join(second);
    EXPECT_EQ(2, finished);
}

TEST(interrupt, ready_preserves_first_reason) {
    auto victim = thread_create11([] {
        EXPECT_EQ(EINTR, thread_yield());
        EXPECT_EQ(0, thread_yield());
    });
    auto join = thread_enable_join(victim);
    thread_yield_to(victim);
    ASSERT_EQ(states::READY, thread_stat(victim));
    std::thread([&] {
        thread_interrupt(victim, EINTR);
        thread_interrupt(victim, ESHUTDOWN);
    }).join();
    thread_join(join);
}

TEST(interrupt, mutex) {
    photon::mutex mtx(0);
    // lock first
    mtx.lock();
    auto th = photon::CURRENT;
    int reason = rand();
    while (reason == 0) reason = rand();
    photon::thread_create11([th, reason]() {
        // any errno except 0 is able to stop waiting
        photon::thread_interrupt(th, reason);
    });
    // this time will goto sleep
    auto ret = mtx.lock();
    ERRNO err;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(reason, err.no);
    mtx.unlock();
}

TEST(interrupt, condition_variable) {
    photon::condition_variable cond;
    auto th = photon::CURRENT;
    int reason = rand();
    while (reason == 0) reason = rand();
    photon::thread_create11([th, reason]() {
        // any errno except 0 is able to stop waiting
        photon::thread_interrupt(th, reason);
    });
    auto ret = cond.wait_no_lock();
    ERRNO err;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(reason, err.no);
}

TEST(interrupt, semaphore) {
    photon::semaphore sem(0);
    auto th = photon::CURRENT;
    int reason = rand();
    while (reason == 0) reason = rand();
    photon::thread_create11([th, reason]() {
        // any errno except 0 is able to stop waiting
        photon::thread_interrupt(th, reason);
    });
    auto ret = sem.wait_interruptible(1); // nobody
    ERRNO err;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(reason, err.no);
}


TEST(condition_variable, pred) {
    photon::condition_variable cond;
    int flag = 0;
    photon::thread_create11([&cond, &flag]() {
        // any errno except 0 is able to stop waiting
        flag = 1;
        cond.notify_one();
        // first notify should not wake up condition variable
        photon::thread_usleep(1000 * 1000);
        flag = 2;
        cond.notify_one();

    });
    auto ret = cond.wait_no_lock([&flag](){ return flag == 2;});
    EXPECT_EQ(0, ret);
    EXPECT_EQ(2, flag);
    ret = cond.wait_no_lock([&flag](){ return flag == 3; }, 1000);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ETIMEDOUT, errno);
    flag = 0;
    photon::mutex mtx;
    SCOPED_LOCK(mtx);
    photon::thread_create11([&cond, &flag, &mtx]() {
        // any errno except 0 is able to stop waiting
        {
            SCOPED_LOCK(mtx);
            flag = 1;
            cond.notify_one();
        }
        // first notify should not wake up condition variable
        photon::thread_usleep(1000 * 1000);
        {
            SCOPED_LOCK(mtx);
            flag = 2;
            cond.notify_one();
        }
    });
    ret = cond.wait(mtx, [&flag](){ return flag == 2;});
    EXPECT_EQ(0, ret);
    EXPECT_EQ(2, flag);
    ret = cond.wait(mtx, [&flag](){ return flag == 3; }, 1000);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ETIMEDOUT, errno);
}

const int PROMISE_VALUE = 1024;
static void _promise_worker(Promise<int> promise) {
    thread_usleep(1000 * 10);
    LOG_DEBUG("set value as ", PROMISE_VALUE);
    promise.set_value(PROMISE_VALUE);
}

static void* promise_worker(void* arg) {
    auto fut = (Future<int>*) arg;
    _promise_worker(fut->get_promise());
    return 0;
}

static void* ws_basic(void* arg) {
    auto& stolen = *(bool*)arg;
    EXPECT_FALSE(stolen);
    LOG_INFO("this work (thread) has been stolen");
    stolen = true;
    return nullptr;
}

TEST(WorkStealing, basic) {
    bool running = true, ready = false, stolen = false;
    std::thread vcpu([&](){
        vcpu_init(VCPU_ENABLE_ACTIVE_WORK_STEALING);
        while(running) {
            ready = true;
            thread_usleep(1000);
        }
        DEFER(vcpu_fini());
    });
    while(!ready)
        thread_usleep(1000);
    auto th = thread_create(&ws_basic, &stolen, 0, 0,
            THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
    thread_pause_work_stealing(true, th);
    ::usleep(1000 * 10);    // emulate a busy work of 10ms
    EXPECT_FALSE(stolen);

    thread_pause_work_stealing(false, th);
    for (int i = 0; i < 100; i++) {
        if (stolen) break;
        ::usleep(1000 * 10);    // emulate a busy work of 10ms
    }
    EXPECT_TRUE(stolen);

    thread_join((join_handle*)th);
    running = false;
    vcpu.join();
}

// Busy-wait WITHOUT scheduling photon threads on this vCPU (by sleeping the
// OS thread directly), so that READY threads stay in runq/standbyq and
// remain candidates for work-stealing.
static bool wait_blocked(const std::function<bool()>& cond, uint64_t timeout_ms) {
    for (uint64_t i = 0; i < timeout_ms; i++) {
        if (cond()) return true;
        ::usleep(1000);
    }
    return cond();
}

// Wait while allowing this vCPU to schedule its own photon threads.
static bool wait_sched(const std::function<bool()>& cond, uint64_t timeout_ms) {
    for (uint64_t i = 0; i < timeout_ms * 10; i++) {
        if (cond()) return true;
        photon::thread_usleep(100);
    }
    return cond();
}

// An idling vCPU (typically an active stealer). Its main photon thread
// sleeps in 1ms slices, so its idle worker keeps trying work-stealing.
struct IdlingVCpu {
    std::thread os_thread;
    std::atomic<bool> ready{false};
    std::atomic<bool> stop{false};
    vcpu_base* vcpu = nullptr;

    explicit IdlingVCpu(uint64_t flags = VCPU_ENABLE_ACTIVE_WORK_STEALING) {
        os_thread = std::thread([this, flags] {
            photon::vcpu_init(flags);
            DEFER(photon::vcpu_fini());
            vcpu = photon::get_vcpu();
            ready.store(true, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire))
                photon::thread_usleep(1000);
        });
        while (!ready.load(std::memory_order_acquire))
            ::usleep(100);
    }
    ~IdlingVCpu() {
        stop.store(true, std::memory_order_release);
        os_thread.join();
    }
};

// Spawn an OS thread that initializes a vCPU with `flags`, runs `body` on
// that vCPU, and finalizes the vCPU when `body` returns.
static std::thread spawn_vcpu(uint64_t flags, std::function<void()> body) {
    return std::thread([flags, body] {
        photon::vcpu_init(flags);
        DEFER(photon::vcpu_fini());
        body();
    });
}

struct WorkerRec {
    std::atomic<bool> done{false};
    vcpu_base* ran_on = nullptr;
};

static void* record_worker(void* arg) {
    auto r = (WorkerRec*)arg;
    r->ran_on = photon::get_vcpu();
    r->done.store(true, std::memory_order_release);
    return nullptr;
}

static bool all_done(WorkerRec* recs, int n) {
    for (int i = 0; i < n; i++)
        if (!recs[i].done.load(std::memory_order_acquire)) return false;
    return true;
}

// READY threads with THREAD_ENABLE_WORK_STEALING in a busy vCPU's runq
// must be stolen by an active stealer, with correct nthreads bookkeeping.
TEST(WorkStealing, steal_from_runq) {
    auto main_vcpu = photon::get_vcpu();
    auto n0 = ((vcpu_t*)main_vcpu)->nthreads.load();
    IdlingVCpu stealer;
    constexpr int N = 8;
    WorkerRec recs[N];
    photon::thread* ths[N];
    for (int i = 0; i < N; i++) {
        ths[i] = thread_create(&record_worker, &recs[i], 0, 0,
                               THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
        ASSERT_NE(nullptr, ths[i]);
    }
    ASSERT_TRUE(wait_blocked([&] { return all_done(recs, N); }, 5000));
    for (auto& r : recs)
        EXPECT_EQ(stealer.vcpu, r.ran_on);
    // the victim's thread count dropped as soon as the threads were stolen
    EXPECT_EQ(n0, ((vcpu_t*)main_vcpu)->nthreads.load());
    for (auto th : ths)
        thread_join((join_handle*)th);
    // the stealer's count returns to baseline (main + idle worker) after exits
    EXPECT_TRUE(wait_sched([&] {
        return ((vcpu_t*)stealer.vcpu)->nthreads.load() == 2;
    }, 2000));
}

TEST(WorkStealing, steal_from_runq_multiple_stealers) {
    auto main_vcpu = photon::get_vcpu();
    IdlingVCpu s1, s2;
    constexpr int N = 16;
    WorkerRec recs[N];
    photon::thread* ths[N];
    for (int i = 0; i < N; i++) {
        ths[i] = thread_create(&record_worker, &recs[i], 0, 0,
                               THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
        ASSERT_NE(nullptr, ths[i]);
    }
    ASSERT_TRUE(wait_blocked([&] { return all_done(recs, N); }, 10000));
    for (auto& r : recs) {
        ASSERT_NE(nullptr, r.ran_on);
        EXPECT_NE(main_vcpu, r.ran_on);    // stolen by one of the stealers
    }
    for (auto th : ths)
        thread_join((join_handle*)th);
}

// A vCPU without VCPU_ENABLE_PASSIVE_WORK_STEALING must never be stolen from.
TEST(WorkStealing, no_steal_without_passive_flag) {
    IdlingVCpu stealer;
    auto victim = spawn_vcpu(0, [&] {
        auto my_vcpu = photon::get_vcpu();
        WorkerRec rec;
        auto th = thread_create(&record_worker, &rec, 0, 0,
                                THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
        EXPECT_FALSE(wait_blocked([&] { return rec.done.load(std::memory_order_acquire); }, 300));
        photon::thread_yield();
        EXPECT_TRUE(rec.done.load(std::memory_order_acquire));
        EXPECT_EQ(my_vcpu, rec.ran_on);
        thread_join((join_handle*)th);
    });
    victim.join();
}

// A vCPU without VCPU_ENABLE_ACTIVE_WORK_STEALING must never steal.
TEST(WorkStealing, no_steal_without_active_flag) {
    IdlingVCpu idle(0);
    auto main_vcpu = photon::get_vcpu();
    WorkerRec rec;
    auto th = thread_create(&record_worker, &rec, 0, 0,
                            THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
    EXPECT_FALSE(wait_blocked([&] { return rec.done.load(std::memory_order_acquire); }, 300));
    photon::thread_yield();
    EXPECT_TRUE(rec.done.load(std::memory_order_acquire));
    EXPECT_EQ(main_vcpu, rec.ran_on);
    thread_join((join_handle*)th);
}

// A thread without THREAD_ENABLE_WORK_STEALING must never be stolen.
TEST(WorkStealing, no_steal_without_thread_flag) {
    IdlingVCpu stealer;
    auto main_vcpu = photon::get_vcpu();
    WorkerRec rec;
    auto th = thread_create(&record_worker, &rec, 0, 0, THREAD_JOINABLE);
    EXPECT_FALSE(wait_blocked([&] { return rec.done.load(std::memory_order_acquire); }, 300));
    photon::thread_yield();
    EXPECT_TRUE(rec.done.load(std::memory_order_acquire));
    EXPECT_EQ(main_vcpu, rec.ran_on);
    thread_join((join_handle*)th);
}

// thread_pause_work_stealing() suppresses and re-enables stealing.
TEST(WorkStealing, pause_work_stealing) {
    IdlingVCpu stealer;
    WorkerRec rec;
    auto th = thread_create(&record_worker, &rec, 0, 0,
                            THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
    thread_pause_work_stealing(true, th);
    EXPECT_FALSE(wait_blocked([&] { return rec.done.load(std::memory_order_acquire); }, 300));
    thread_pause_work_stealing(false, th);
    EXPECT_TRUE(wait_blocked([&] { return rec.done.load(std::memory_order_acquire); }, 5000));
    EXPECT_EQ(stealer.vcpu, rec.ran_on);
    thread_join((join_handle*)th);
}

struct ScopedRec {
    std::atomic<bool> entered{false};
    std::atomic<bool> leave{false};
    std::atomic<bool> done{false};
    vcpu_base* vcpu_in_scope = nullptr;
};

static void* scoped_worker(void* arg) {
    auto r = (ScopedRec*)arg;
    SCOPED_PAUSE_WORK_STEALING;
    r->vcpu_in_scope = photon::get_vcpu();
    r->entered.store(true, std::memory_order_release);
    while (!r->leave.load(std::memory_order_acquire))
        photon::thread_yield();
    r->done.store(true, std::memory_order_release);
    return nullptr;
}

// SCOPED_PAUSE_WORK_STEALING protects the thread inside the scope and
// restores the flags on scope exit.
TEST(WorkStealing, scoped_pause_work_stealing) {
    auto main_vcpu = photon::get_vcpu();
    ScopedRec rec;
    auto th = thread_create(&scoped_worker, &rec, 0, 0,
                            THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
    // let the thread start and enter the scope before the stealer exists,
    // so that it deterministically starts on this vCPU
    ASSERT_TRUE(wait_sched([&] { return rec.entered.load(std::memory_order_acquire); }, 1000));
    IdlingVCpu stealer;
    // the thread is READY and yielding, but paused: it must not be stolen
    for (int i = 0; i < 300; i++) {
        ::usleep(1000);
        ASSERT_EQ(main_vcpu, photon::get_vcpu(th));
        ASSERT_FALSE(rec.done.load(std::memory_order_acquire));
    }
    rec.leave.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_sched([&] { return rec.done.load(std::memory_order_acquire); }, 5000));
    EXPECT_EQ(main_vcpu, rec.vcpu_in_scope);
    // the scope must have cleared the pause flag
    EXPECT_EQ(0, ((partial_thread*)th)->flags & THREAD_PAUSE_WORK_STEALING);
    thread_join((join_handle*)th);
}

// A sleeping thread (still in its owner's sleepq) must not be stolen,
// even after its wakeup time has expired.
TEST(WorkStealing, sleeping_thread_not_stolen) {
    IdlingVCpu stealer;
    auto main_vcpu = photon::get_vcpu();
    WorkerRec rec;
    auto th = thread_create(+[](void* arg) -> void* {
        auto r = (WorkerRec*)arg;
        photon::thread_usleep(200 * 1000);
        r->ran_on = photon::get_vcpu();
        r->done.store(true, std::memory_order_release);
        return nullptr;
    }, &rec, 0, 0, THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
    photon::thread_yield();    // let it start and fall asleep
    ASSERT_EQ(1, photon::get_info(INFO_SLEEPING_THREAD_NUM, main_vcpu));
    // busy-wait past the 200ms wakeup time; the thread must stay on this vCPU
    for (int i = 0; i < 400; i++) {
        ::usleep(1000);
        ASSERT_EQ(main_vcpu, photon::get_vcpu(th));
        ASSERT_FALSE(rec.done.load(std::memory_order_acquire));
    }
    ASSERT_EQ(1, photon::get_info(INFO_SLEEPING_THREAD_NUM, main_vcpu));
    ASSERT_TRUE(wait_sched([&] { return rec.done.load(std::memory_order_acquire); }, 5000));
    // after the owner's resume pass it is a normal READY thread and may
    // legitimately be stolen before main schedules it
    EXPECT_TRUE(rec.ran_on == main_vcpu || rec.ran_on == stealer.vcpu);
    thread_join((join_handle*)th);
}

// A sleeping thread interrupted from another vCPU goes to the owner's
// standbyq while remaining in the owner's sleepq. It must not be stolen;
// the owner must resume it locally with the interrupt error.
TEST(WorkStealing, interrupted_sleeper_not_stolen_from_standbyq) {
    IdlingVCpu stealer;
    auto main_vcpu = photon::get_vcpu();
    struct Rec {
        std::atomic<bool> sleeping{false};
        std::atomic<bool> done{false};
        vcpu_base* ran_on = nullptr;
        int ret = 0;
        int err = 0;
    } rec;
    auto th = thread_create(+[](void* arg) -> void* {
        auto r = (Rec*)arg;
        r->sleeping.store(true, std::memory_order_release);
        r->ret = photon::thread_usleep(5UL * 1000 * 1000);
        r->err = errno;
        r->ran_on = photon::get_vcpu();
        r->done.store(true, std::memory_order_release);
        return nullptr;
    }, &rec, 0, 0, THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
    ASSERT_TRUE(wait_sched([&] { return rec.sleeping.load(std::memory_order_acquire); }, 1000));
    ASSERT_EQ(1, photon::get_info(INFO_SLEEPING_THREAD_NUM, main_vcpu));
    // interrupt from a third vCPU: the thread lands on main's standbyq
    std::atomic<bool> interrupted{false};
    auto intr = spawn_vcpu(0, [&] {
        photon::thread_interrupt(th, EINTR);
        interrupted.store(true, std::memory_order_release);
    });
    ASSERT_TRUE(wait_blocked([&] { return interrupted.load(std::memory_order_acquire); }, 1000));
    intr.join();
    ASSERT_EQ(1, photon::get_info(INFO_STANDBY_THREAD_NUM, main_vcpu));
    // busy-wait: the stealer must not steal the interrupted sleeper
    for (int i = 0; i < 300; i++) {
        ::usleep(1000);
        ASSERT_EQ(main_vcpu, photon::get_vcpu(th));
        ASSERT_FALSE(rec.done.load(std::memory_order_acquire));
    }
    // the owner resumes it locally with EINTR
    ASSERT_TRUE(wait_sched([&] { return rec.done.load(std::memory_order_acquire); }, 5000));
    EXPECT_EQ(-1, rec.ret);
    EXPECT_EQ(EINTR, rec.err);
    // after the owner's resume pass it is a normal READY thread and may
    // legitimately be stolen before main schedules it
    EXPECT_TRUE(rec.ran_on == main_vcpu || rec.ran_on == stealer.vcpu);
    EXPECT_EQ(0, photon::get_info(INFO_STANDBY_THREAD_NUM, main_vcpu));
    EXPECT_EQ(0, photon::get_info(INFO_SLEEPING_THREAD_NUM, main_vcpu));
    thread_join((join_handle*)th);
}

// A READY thread migrated into a busy vCPU's standbyq (not present in any
// sleepq) can and should be stolen from the standbyq.
TEST(WorkStealing, migrated_thread_in_standbyq_can_be_stolen) {
    IdlingVCpu stealer;
    auto main_vcpu = photon::get_vcpu();
    WorkerRec rec;
    photon::thread* th = nullptr;
    std::atomic<bool> migrated{false};
    auto spawner = spawn_vcpu(0, [&] {
        th = thread_create(&record_worker, &rec, 0, 0,
                           THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
        if (photon::thread_migrate(th, main_vcpu) == 0)
            migrated.store(true, std::memory_order_release);
    });
    ASSERT_TRUE(wait_blocked([&] { return migrated.load(std::memory_order_acquire); }, 1000));
    spawner.join();
    ASSERT_TRUE(wait_blocked([&] { return rec.done.load(std::memory_order_acquire); }, 5000));
    EXPECT_EQ(stealer.vcpu, rec.ran_on);
    thread_join((join_handle*)th);
}

TEST(WorkStealing, mixed_stealable_and_unstealable) {
    IdlingVCpu stealer;
    auto main_vcpu = photon::get_vcpu();
    constexpr int N = 4;
    WorkerRec s[N], u[N];
    photon::thread* sths[N];
    photon::thread* uths[N];
    for (int i = 0; i < N; i++) {
        sths[i] = thread_create(&record_worker, &s[i], 0, 0,
                                THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
        uths[i] = thread_create(&record_worker, &u[i], 0, 0, THREAD_JOINABLE);
    }
    ASSERT_TRUE(wait_blocked([&] { return all_done(s, N); }, 5000));
    for (auto& r : s)
        EXPECT_EQ(stealer.vcpu, r.ran_on);
    for (auto& r : u)
        EXPECT_FALSE(r.done.load(std::memory_order_acquire));
    ASSERT_TRUE(wait_sched([&] { return all_done(u, N); }, 5000));
    for (auto& r : u)
        EXPECT_EQ(main_vcpu, r.ran_on);
    for (auto th : sths) thread_join((join_handle*)th);
    for (auto th : uths) thread_join((join_handle*)th);
}

// A stolen thread must live a full life-cycle on its new vCPU: sleep on the
// new vCPU's sleepq, and return a value to join() on the original vCPU.
struct LifeRec {
    std::atomic<bool> done{false};
    vcpu_base* vcpu_before_sleep = nullptr;
    vcpu_base* vcpu_after_sleep = nullptr;
};

TEST(WorkStealing, stolen_thread_full_lifecycle) {
    IdlingVCpu stealer;
    LifeRec rec;
    auto th = thread_create(+[](void* arg) -> void* {
        auto r = (LifeRec*)arg;
        r->vcpu_before_sleep = photon::get_vcpu();
        photon::thread_usleep(50 * 1000);
        r->vcpu_after_sleep = photon::get_vcpu();
        r->done.store(true, std::memory_order_release);
        return (void*)42;
    }, &rec, 0, 0, THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
    ASSERT_TRUE(wait_blocked([&] { return rec.done.load(std::memory_order_acquire); }, 5000));
    EXPECT_EQ(stealer.vcpu, rec.vcpu_before_sleep);
    EXPECT_EQ(stealer.vcpu, rec.vcpu_after_sleep);
    auto ret = thread_join((join_handle*)th);
    EXPECT_EQ((void*)42, ret);
}

// Repeated batches of stealable work with multiple stealers; every thread
// must complete exactly once regardless of where it runs.
struct StressRec {
    WorkerRec* rec;
    uint64_t nap_us;
};

TEST(WorkStealing, stress_multiple_stealers) {
    IdlingVCpu s1, s2, s3;
    long total = 0;
    for (int round = 0; round < 20; round++) {
        constexpr int N = 8;
        WorkerRec recs[N];
        StressRec args[N];
        photon::thread* ths[N];
        for (int i = 0; i < N; i++) {
            args[i] = {&recs[i], ((i + round) % 2) ? (uint64_t)((i + 1) * 100) : 0};
            ths[i] = thread_create(+[](void* arg) -> void* {
                auto a = (StressRec*)arg;
                if (a->nap_us) photon::thread_usleep(a->nap_us);
                a->rec->ran_on = photon::get_vcpu();
                a->rec->done.store(true, std::memory_order_release);
                return nullptr;
            }, &args[i], 0, 0, THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
            ASSERT_NE(nullptr, ths[i]);
        }
        ASSERT_TRUE(wait_blocked([&] { return all_done(recs, N); }, 10000));
        for (auto& r : recs) {
            EXPECT_TRUE(r.done.load(std::memory_order_acquire));
            total++;
        }
        for (auto th : ths)
            thread_join((join_handle*)th);
    }
    EXPECT_EQ(20L * 8, total);
}

// Creating/destroying passive vCPUs while a stealer is active must be safe.
TEST(WorkStealing, vcpu_churn_with_active_stealer) {
    IdlingVCpu stealer;
    for (int round = 0; round < 20; round++) {
        std::atomic<bool> body_done{false};
        auto os = spawn_vcpu(VCPU_ENABLE_PASSIVE_WORK_STEALING, [&, round] {
            WorkerRec recs[2];
            photon::thread* ths[2];
            for (int i = 0; i < 2; i++)
                ths[i] = thread_create(&record_worker, &recs[i], 0, 0,
                                       THREAD_ENABLE_WORK_STEALING | THREAD_JOINABLE);
            if (round % 2)
                ::usleep(2000);    // leave a window for stealing
            EXPECT_TRUE(wait_sched([&] { return all_done(recs, 2); }, 5000));
            for (auto th : ths)
                thread_join((join_handle*)th);
            body_done.store(true, std::memory_order_release);
        });
        os.join();
        EXPECT_TRUE(body_done.load(std::memory_order_acquire));
    }
}

TEST(future, timeout_then_retry) {
    Future<int> fut;
    EXPECT_EQ(-1, fut.wait_for(1000));
    EXPECT_EQ(ETIMEDOUT, errno);
    fut.get_promise().set_value(42);
    EXPECT_EQ(42, fut.get());

    Awaiter<StdContext> waiter;
    EXPECT_EQ(-1, waiter.suspend(0));
    EXPECT_EQ(ETIMEDOUT, errno);
    waiter.resume();
    EXPECT_EQ(0, waiter.suspend(0));
}

TEST(future, test1) {
    Future<int> fut;
    auto th = thread_create(promise_worker, &fut);
    auto jh = thread_enable_join(th);
    thread_usleep(1000 * 4);
    LOG_DEBUG("before getting the value from future");
    fut.wait();
    auto v = fut.get_value();
    LOG_DEBUG("got value ` from worker via promise/future", v);
    EXPECT_EQ(v, PROMISE_VALUE);
    thread_join(jh);
}

static std::shared_ptr<Future<int>> get_future() {
    auto fut = std::make_shared<Future<int>>();
    thread_create11(_promise_worker, fut->get_promise());
    thread_usleep(1000 * 4);
    return fut;
}

TEST(future, test2) {
    auto fut = get_future();
    LOG_DEBUG("before getting the value from future");
    auto v = fut->get_value();;
    LOG_DEBUG("got value ` from worker via promise/future", v);
    EXPECT_EQ(v, PROMISE_VALUE);
}

TEST(qrwlock, BasicLockUnlock) {
    qrwlock mtx;

    // Test exclusive lock
    EXPECT_EQ(0, mtx.lock(WLOCK));
    mtx.unlock();

    // Test shared lock
    EXPECT_EQ(0, mtx.lock(RLOCK));
    mtx.unlock();
}

TEST(qrwlock, TryLock) {
    qrwlock mtx;

    // Try lock should succeed when unlocked
    EXPECT_TRUE(mtx.try_lock(WLOCK) == 0);
    // Try lock should fail when write-locked
    EXPECT_FALSE(mtx.try_lock(WLOCK) == 0);
    EXPECT_FALSE(mtx.try_lock(RLOCK) == 0);
    mtx.unlock();

    // Try shared lock should succeed when unlocked
    EXPECT_TRUE(mtx.try_lock(RLOCK) == 0);
    // Additional shared locks should succeed
    EXPECT_TRUE(mtx.try_lock(RLOCK) == 0);
    // Write lock should fail when read-locked
    EXPECT_FALSE(mtx.try_lock(WLOCK) == 0);
    mtx.unlock();
    mtx.unlock();
}

TEST(qrwlock, BargingAndInterruptedRetry) {
    qrwlock mtx;
    ASSERT_EQ(0, mtx.lock(RLOCK));
    auto writer = thread_create11([&] {
        EXPECT_EQ(-1, mtx.lock(WLOCK, 1000000));
        EXPECT_EQ(EINTR, errno);
    });
    auto join = thread_enable_join(writer);
    thread_yield_to(writer);
    EXPECT_EQ(SLEEPING, thread_stat(writer));

    // A queued writer does not close the reader fast path.
    EXPECT_EQ(0, mtx.try_lock(RLOCK));
    EXPECT_EQ(0, mtx.unlock());
    EXPECT_EQ(SLEEPING, thread_stat(writer));
    EXPECT_EQ(0, mtx.unlock());
    EXPECT_EQ(READY, thread_stat(writer));

    // Even after notification, the writer must compete for ownership.
    EXPECT_EQ(0, mtx.try_lock(RLOCK));
    thread_yield_to(writer);
    EXPECT_EQ(SLEEPING, thread_stat(writer));
    thread_interrupt(writer, -1);
    thread_yield_to(writer);
    EXPECT_EQ(SLEEPING, thread_stat(writer));
    thread_interrupt(writer, EINTR);
    thread_join(join);
    EXPECT_EQ(1u, mtx.lock_state.load());
    EXPECT_EQ(0, mtx.unlock());
    EXPECT_EQ(0u, mtx.lock_state.load());
}

TEST(qrwlock, WakeReferenceSurvivesReacquisition) {
    qrwlock mtx;
    photon::semaphore held, release;
    auto owner = spawn_vcpu(0, [&] {
        EXPECT_EQ(0, mtx.lock(WLOCK));
        held.signal(1);
        release.wait(1);
        EXPECT_EQ(0, mtx.unlock());
    });
    held.wait(1);
    {
        // Suspend a slow writer between registration and its retry. The
        // owner cannot finish checking the queue until this guard drops.
        SCOPED_LOCK(mtx.cv_unique.q.lock);
        mtx.register_waiter(true);
        release.signal(1);
        while (mtx.lock_state.load() & qrwlock::OWNER_MASK) spin_wait();
        EXPECT_EQ(0, mtx.try_lock(WLOCK));
        mtx.register_waiter(false);
        EXPECT_EQ(0, mtx.unlock());
        // The earlier unlock still protects the queues from destruction.
        EXPECT_EQ(1u, mtx.lock_state.load() / qrwlock::WAKE_REF);
    }
    owner.join();
    EXPECT_EQ(0u, mtx.lock_state.load());
    EXPECT_EQ(0, mtx.try_lock(WLOCK));
    EXPECT_EQ(0, mtx.unlock());
}

TEST(qrwlock, ExpiredRetryDoesNotRequeue) {
    for (int mode : {RLOCK, WLOCK}) {
        qrwlock mtx;
        ASSERT_EQ(0, mtx.lock(WLOCK));
        auto th = thread_create11([&] {
            EXPECT_EQ(-1, mtx.lock(mode, 10000));
            EXPECT_EQ(ETIMEDOUT, errno);
        });
        auto join = thread_enable_join(th);
        thread_yield_to(th);
        EXPECT_EQ(SLEEPING, thread_stat(th));
        // Remove the waiter from the timer heap before its deadline.
        // It then loses the retry after the original deadline has passed.
        thread_interrupt(th, -1);
        while (photon::__update_now() < th->ts_wakeup) spin_wait();
        thread_yield_to(th);
        EXPECT_EQ(DONE, thread_stat(th));
        thread_join(join);
        EXPECT_EQ(0, mtx.unlock());
    }
}

TEST(qrwlock, CancellationAtReaderLimitDisarmsBothWakeups) {
    qrwlock mtx;
    constexpr auto limit = qrwlock::MAX_SHARED_LOCK_COUNT;
    for (uint64_t i = 0; i < limit; ++i)
        ASSERT_EQ(0, mtx.try_lock(RLOCK));

    // A reader can wake when a slot opens and a writer on final release.
    // Cancelling the last waiter must disarm both future wakeups.
    auto reader = thread_create11([&] {
        EXPECT_EQ(-1, mtx.lock(RLOCK));
        EXPECT_EQ(EINTR, errno);
    });
    auto join = thread_enable_join(reader);
    thread_yield_to(reader);
    EXPECT_EQ(2u, mtx.lock_state.load() / qrwlock::WAKE_REF);
    thread_interrupt(reader, EINTR);
    thread_join(join);
    EXPECT_EQ(limit, mtx.lock_state.load());
    for (uint64_t i = 0; i < limit; ++i)
        ASSERT_EQ(0, mtx.unlock());
    EXPECT_EQ(0u, mtx.lock_state.load());
}

TEST(qrwlock, ReaderSlotReopensBeforeLastUnlock) {
    qrwlock mtx;
    constexpr auto limit = qrwlock::MAX_SHARED_LOCK_COUNT;
    for (uint64_t i = 0; i < limit; ++i)
        ASSERT_EQ(0, mtx.try_lock(RLOCK));
    EXPECT_EQ(-1, mtx.try_lock(RLOCK));
    auto reader = thread_create11([&] {
        ASSERT_EQ(0, mtx.lock(RLOCK, 1000000));
        EXPECT_EQ(-1, mtx.try_lock(RLOCK));
        EXPECT_EQ(0, mtx.unlock());
    });
    auto join = thread_enable_join(reader);
    thread_yield_to(reader);
    EXPECT_EQ(SLEEPING, thread_stat(reader));
    EXPECT_EQ(0, mtx.unlock());
    EXPECT_EQ(READY, thread_stat(reader));
    thread_join(join);
    for (uint64_t i = 1; i < limit; ++i)
        ASSERT_EQ(0, mtx.unlock());
    EXPECT_EQ(0u, mtx.lock_state.load());
}

TEST(qrwlock, RemoteWriterWakesWriterThenReaders) {
    qrwlock mtx;
    photon::semaphore held, release;
    auto owner = spawn_vcpu(0, [&] {
        EXPECT_EQ(0, mtx.lock(WLOCK));
        held.signal(1);
        EXPECT_EQ(0, release.wait(1));
        EXPECT_EQ(0, mtx.unlock());
    });
    EXPECT_EQ(0, held.wait(1));
    int order = 0;
    auto waiter = [&](int mode) {
        auto th = thread_create11([&, mode] {
            ASSERT_EQ(0, mtx.lock(mode, 1000000));
            if (mode == WLOCK) EXPECT_EQ(0, order);
            else EXPECT_GT(order, 0);
            ++order;
            EXPECT_EQ(0, mtx.unlock());
        });
        auto join = thread_enable_join(th);
        thread_yield_to(th);
        EXPECT_EQ(SLEEPING, thread_stat(th));
        return join;
    };
    auto first = waiter(RLOCK);
    auto second = waiter(RLOCK);
    auto writer = waiter(WLOCK);
    release.signal(1);
    thread_join(writer);
    thread_join(first);
    thread_join(second);
    owner.join();
    EXPECT_EQ(3, order);
    EXPECT_EQ(0u, mtx.lock_state.load());
}

TEST(qrwlock, MultipleReaders) {
    qrwlock mtx;
    constexpr int NUM_READERS = 100;

    // Acquire many shared locks
    for (int i = 0; i < NUM_READERS; i++) {
        EXPECT_TRUE(mtx.try_lock(RLOCK) == 0);
    }

    // Write lock should fail
    EXPECT_FALSE(mtx.try_lock(WLOCK) == 0);

    // Release all shared locks
    for (int i = 0; i < NUM_READERS; i++) {
        mtx.unlock();
    }

    // Now write lock should succeed
    EXPECT_TRUE(mtx.try_lock(WLOCK) == 0);
    mtx.unlock();
}

TEST(qrwlock, ConcurrentReaders) {
    qrwlock mtx;
    std::atomic<int> active_readers{0};
    std::atomic<int> max_concurrent{0};
    std::atomic<uint64_t> total_ops{0};
    constexpr int NUM_THREADS = 32;
    constexpr int OPS_PER_THREAD = 1000;

    std::vector<photon::join_handle*> handles;
    for (int i = 0; i < NUM_THREADS; i++) {
        handles.emplace_back(photon::thread_enable_join(
            photon::thread_create11([&]() {
                for (int j = 0; j < OPS_PER_THREAD; j++) {
                    mtx.lock(RLOCK);
                    int cur = active_readers.fetch_add(1, std::memory_order_relaxed) + 1;
                    // Track max concurrent readers
                    int prev_max = max_concurrent.load(std::memory_order_relaxed);
                    while (cur > prev_max &&
                           !max_concurrent.compare_exchange_weak(prev_max, cur)) {}
                    photon::thread_yield();
                    active_readers.fetch_sub(1, std::memory_order_relaxed);
                    mtx.unlock();
                    total_ops.fetch_add(1, std::memory_order_relaxed);
                }
            })));
    }

    for (auto& h : handles) {
        photon::thread_join(h);
    }

    EXPECT_EQ(0, active_readers.load());
    EXPECT_GT(max_concurrent.load(), 1);  // Should have concurrent readers
    EXPECT_EQ(NUM_THREADS * OPS_PER_THREAD, total_ops.load());
    LOG_INFO("Max concurrent readers: `", max_concurrent.load());
}

TEST(qrwlock, ReaderWriterExclusion) {
    qrwlock mtx;
    std::atomic<bool> writing{false};
    std::atomic<int> active_readers{0};
    std::atomic<uint64_t> read_ops{0};
    std::atomic<uint64_t> write_ops{0};
    constexpr int NUM_READERS = 16;
    constexpr int NUM_WRITERS = 4;
    constexpr int OPS_PER_THREAD = 500;

    std::vector<photon::join_handle*> handles;

    // Reader threads
    for (int i = 0; i < NUM_READERS; i++) {
        handles.emplace_back(photon::thread_enable_join(
            photon::thread_create11([&]() {
                for (int j = 0; j < OPS_PER_THREAD; j++) {
                    mtx.lock(RLOCK);
                    active_readers.fetch_add(1, std::memory_order_relaxed);
                    EXPECT_FALSE(writing.load(std::memory_order_acquire));
                    photon::thread_yield();
                    EXPECT_FALSE(writing.load(std::memory_order_acquire));
                    active_readers.fetch_sub(1, std::memory_order_relaxed);
                    mtx.unlock();
                    read_ops.fetch_add(1, std::memory_order_relaxed);
                }
            })));
    }

    // Writer threads
    for (int i = 0; i < NUM_WRITERS; i++) {
        handles.emplace_back(photon::thread_enable_join(
            photon::thread_create11([&]() {
                for (int j = 0; j < OPS_PER_THREAD; j++) {
                    mtx.lock(WLOCK);
                    EXPECT_EQ(0, active_readers.load(std::memory_order_acquire));
                    writing.store(true, std::memory_order_release);
                    photon::thread_yield();
                    EXPECT_EQ(0, active_readers.load(std::memory_order_acquire));
                    writing.store(false, std::memory_order_release);
                    mtx.unlock();
                    write_ops.fetch_add(1, std::memory_order_relaxed);
                }
            })));
    }

    for (auto& h : handles) {
        photon::thread_join(h);
    }

    EXPECT_EQ(NUM_READERS * OPS_PER_THREAD, read_ops.load());
    EXPECT_EQ(NUM_WRITERS * OPS_PER_THREAD, write_ops.load());
    LOG_INFO("Read ops: `, Write ops: `", read_ops.load(), write_ops.load());
}

TEST(qrwlock, LockTimeout) {
    qrwlock mtx;

    // Acquire write lock in main coroutine
    EXPECT_EQ(0, mtx.lock(WLOCK));

    // Try to acquire read lock with timeout in another coroutine
    auto jh = photon::thread_enable_join(
        photon::thread_create11([&]() {
            EXPECT_EQ(-1, mtx.lock(RLOCK, 100 * 1000));
            EXPECT_EQ(ETIMEDOUT, errno);
        }));

    // Must yield to let the waiter run and timeout
    photon::thread_usleep(200 * 1000);  // Sleep longer than timeout

    photon::thread_join(jh);
    mtx.unlock();
    EXPECT_EQ(0u, mtx.lock_state.load());
}

TEST(qrwlock, WriteLockTimeout) {
    qrwlock mtx;

    // Acquire read lock in main coroutine
    EXPECT_EQ(0, mtx.lock(RLOCK));

    // Try to acquire write lock with timeout in another coroutine
    auto jh = photon::thread_enable_join(
        photon::thread_create11([&]() {
            EXPECT_EQ(-1, mtx.lock(WLOCK, 100 * 1000));
            EXPECT_EQ(ETIMEDOUT, errno);
        }));

    // Must yield to let the waiter run and timeout
    photon::thread_usleep(200 * 1000);  // Sleep longer than timeout

    photon::thread_join(jh);
    mtx.unlock();
    EXPECT_EQ(0u, mtx.lock_state.load());
}

int main(int argc, char** arg)
{
    if (!photon::is_using_default_engine()) return 0;
    srand(time(nullptr));
    ::testing::InitGoogleTest(&argc, arg);
    gflags::ParseCommandLineFlags(&argc, &arg, true);
    default_audit_logger.log_output = log_output_stdout;
    photon::vcpu_init(VCPU_ENABLE_PASSIVE_WORK_STEALING);
    set_log_output_level(ALOG_INFO);

    if (FLAGS_vcpus <= 1)
    {
        return RUN_ALL_TESTS();
    }

    std::vector<std::thread> ths;
    for(int i=1; i<=FLAGS_vcpus; i++) {
        ths.emplace_back([i]{
            photon::vcpu_init();
            set_log_output_level(ALOG_INFO);
            run_all_tests(i);
            photon::vcpu_fini();
        });
    }

    for (auto &x : ths) x.join();

    // return 0;
    test_sat_add();
//    test_sleepqueue();

    srand(time(0));

    //aSem.wait(1);
    aSem.wait(3);
    //aSem.wait(10);

    wait_for_completion(0);
    while(photon::vcpu_fini() != 0)
    {
        LOG_DEBUG("wait for other vCPU(s) to end");
        ::usleep(1000*1000);
    }
    LOG_DEBUG("exit");
    return 0;
}
