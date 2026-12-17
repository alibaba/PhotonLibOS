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
#include <string.h>
#include <photon/common/alog.h>
#include <photon/photon.h>
#include <photon/thread/stack-allocator.h>
#include <photon/thread/thread-pool.h>
#include <photon/thread/thread11.h>
#include <photon/thread/workerpool.h>
#include "../asan.h"

using namespace photon;

static constexpr uint64_t N = 10000;

void do_test(int pool_mode, const PhotonOptions& options) {
    init(INIT_EVENT_DEFAULT, INIT_IO_NONE, options);
    WorkPool pool(4, INIT_EVENT_DEFAULT, INIT_IO_NONE, pool_mode);
    semaphore sem(0);
    auto start = now;
    for (uint64_t i = 0; i < N; i++) {
        pool.async_call(new auto([&] { sem.signal(1); }));
    }
    sem.wait(N);
    LOG_TEMP("Spent ` us", now - start);
    fini();
}
/*
TEST(Normal, NoPool) {
    do_test(0, {});
}

TEST(Normal, ThreadPool) {
    do_test(64, {});
}
*/
TEST(PooledAllocator, PooledStack) {
    PhotonOptions opt;
    opt.use_pooled_stack_allocator = true;
    do_test(0, opt);
}

TEST(PooledAllocator, BypassThreadPool) {
    PhotonOptions opt;
    opt.use_pooled_stack_allocator = true;
    opt.bypass_threadpool = true;
    do_test(64, opt);
}

TEST(PooledAllocator, ReuseUnpoisonsStaleShadow) {
    PhotonOptions opt;
    opt.use_pooled_stack_allocator = STACK_ALLOCATOR_POOLED;
    ASSERT_EQ(init(INIT_EVENT_DEFAULT, INIT_IO_NONE, opt), 0);
    DEFER(fini());

    const size_t sz = 64 * 1024;
    void* p1 = pooled_stack_alloc(nullptr, sz);
    ASSERT_NE(p1, nullptr);
    char* top_region = (char*)p1 + sz - 512;
    char* mid_region = (char*)p1 + sz / 2;
    ASAN_POISON_STACK(top_region, 128);
#ifdef __SANITIZE_ADDRESS__
    EXPECT_NE(__asan_address_is_poisoned(top_region), 0);
    EXPECT_EQ(__asan_address_is_poisoned(mid_region), 0);
#endif
    pooled_stack_dealloc(nullptr, p1, sz);
#ifdef __SANITIZE_ADDRESS__
    EXPECT_NE(__asan_address_is_poisoned(top_region), 0);
    EXPECT_NE(__asan_address_is_poisoned(mid_region), 0);
#endif
    void* p2 = pooled_stack_alloc(nullptr, sz);
    ASSERT_EQ(p1, p2);
#ifdef __SANITIZE_ADDRESS__
    EXPECT_EQ(__asan_region_is_poisoned(p2, sz), nullptr);
#endif
    memset(top_region, 0x5a, 128);
    memset(mid_region, 0x5a, 128);
    pooled_stack_dealloc(nullptr, p2, sz);

    // Coroutine reuse across normal return and thread_exit.
    for (int i = 0; i < 32; i++) {
        auto th = thread_create11(sz, [i] {
            char buf[256];
            memset(buf, i & 0xff, sizeof(buf));
            if (i & 1) thread_exit(nullptr);
        });
        ASSERT_NE(th, nullptr);
        thread_enable_join(th);
        thread_join((join_handle*)th);
    }
    pooled_stack_trim_current_vcpu(0);
}

int main(int argc, char** arg) {
    ::testing::InitGoogleTest(&argc, arg);
    set_log_output_level(ALOG_WARN);
    return RUN_ALL_TESTS();
}
