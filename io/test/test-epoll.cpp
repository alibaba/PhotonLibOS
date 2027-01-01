// Tests for the epoll event engines (io/epoll.cpp, io/epoll-ng.cpp): what a
// single event poll owes to a zero-timeout wait_for_fd() caller. Such a caller
// gets exactly one poll, so anything a poll leaves behind is a missed event for
// it. Covers the misses a poll used to have: the idler yielding before its
// first poll on a fresh vCPU, a batch of ready fds larger than the engine's
// epoll_wait buffer, and a sleeper's defer func pushing the idler behind the
// waiter.
#include <photon/photon.h>
#include <photon/io/fd-events.h>
#include <photon/thread/thread.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <atomic>

#include "../../test/gtest.h"

static int fresh_vcpu_ret;  // wait_for_fd_readable(fd, 0) right after init, see main()

TEST(FreshVcpu, zero_timeout_wait_reports_ready_fd) {
    EXPECT_EQ(fresh_vcpu_ret, 0);
}

namespace {
struct Waiter {
    int fd, ret;
    std::atomic<int>* done;
    static void* run(void* p) {
        auto w = (Waiter*)p;
        w->ret = photon::wait_for_fd_readable(w->fd, 0);
        w->done->fetch_add(1);
        return nullptr;
    }
};
}  // namespace

TEST(ManyReadyFds, one_poll_reports_all_zero_timeout_waiters) {
    const int N = 32;  // more than the engine reaps per epoll_wait
    Waiter w[N];
    std::atomic<int> done{0};
    for (int i = 0; i < N; i++) {
        w[i] = {eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC), -2, &done};  // already readable
        ASSERT_GE(w[i].fd, 0);
    }
    // Each waiter registers its interest then yields to the next waiter, so all
    // N are waiting when the idler finally runs and polls.
    for (int i = 0; i < N; i++)
        ASSERT_NE(photon::thread_create(&Waiter::run, &w[i]), nullptr);
    while (done < N)
        photon::thread_usleep(1000);
    for (int i = 0; i < N; i++) {
        EXPECT_EQ(w[i].ret, 0) << "waiter " << i;
        close(w[i].fd);
    }
}

// A sleeper using thread_usleep_defer() used to push the idler behind the
// waiter; the waiter then resumed and gave up before the idler's poll.
TEST(DeferredSleeper, waiter_is_polled_before_it_resumes) {
    photon::thread_yield();  // warm up: the idler is parked inside its loop
    struct Worker {
        int fd;
        int ret;
        photon::disposable_semaphore done;
    } w{eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC), -2};
    ASSERT_GE(w.fd, 0);
    auto th = photon::thread_enable_join(photon::thread_create(+[](void* p) -> void* {
        auto w = (Worker*)p;
        w->ret = photon::wait_for_fd_readable(w->fd, 0);
        w->done.signal();
        return nullptr;
    }, &w));
    ASSERT_NE(th, nullptr);
    photon::thread_yield();  // the worker registers its interest and yields
    EXPECT_EQ(w.done.wait(1000000), 0);
    photon::thread_join(th);
    EXPECT_EQ(w.ret, 0);
    close(w.fd);
}

int main(int argc, char** argv) {
    auto efd = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) return 1;
#ifdef TEST_ENGINE_EPOLL_NG
    auto engine = photon::INIT_EVENT_EPOLL_NG;
#else
    auto engine = photon::INIT_EVENT_EPOLL;
#endif
    if (photon::init(engine, photon::INIT_IO_NONE) < 0)
        return 1;
    fresh_vcpu_ret = photon::wait_for_fd_readable(efd, 0);
    close(efd);
    DEFER(photon::fini());
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
