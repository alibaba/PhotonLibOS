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

#include <sys/time.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cstdlib>
#include <fcntl.h>
#include <unordered_map>
#include <gflags/gflags.h>
#include <photon/io/fd-events.h>
#include <photon/io/signal.h>
#include <photon/fs/localfs.h>
#include <photon/fs/filesystem.h>
#include <photon/common/checksum/crc32c.h>
#include <photon/common/io-alloc.h>
#include <photon/thread/thread11.h>
#include <photon/thread/workerpool.h>
#include <photon/io/iouring-wrapper.h>
#include <photon/common/alog.h>
#include <photon/photon.h>
#include "../../test/gtest.h"
#include "../../test/ci-tools.h"

#ifdef PHOTON_URING
// Compile only the internal engine in this translation unit. Its anonymous
// namespace keeps the test copy separate from the engine in libphoton.
#define PHOTON_IOURING_TEST_ENGINE_ONLY
#include "../iouring-wrapper.cpp"
#undef PHOTON_IOURING_TEST_ENGINE_ONLY
#endif

using namespace photon;

// Common parameters
bool stop_test = false;
uint64_t qps = 0;
DEFINE_uint64(show_loop_interval, 10, "interval seconds of show loop");
DEFINE_uint64(num_threads, 32, "num of threads");
const size_t max_io_size = 2 * 1024 * 1024;
DEFINE_string(src, "src", "src file path");
DEFINE_string(dst, "dst", "dst file path");
DEFINE_uint64(buf_size, 4096, "buffer size");
DEFINE_uint64(vcpu_num, 1, "vcpu num");

/* Helper functions */

#define ROUND_DOWN(N, S) ((N) & ~((S) - 1))

static void handle_signal(int sig) {
    LOG_INFO("try to stop test");
    stop_test = true;
}
/*
static void ignore_signal(int sig) {
    LOG_INFO("ignore signal `", sig);
}
*/
static void show_qps_loop() {
    while (!stop_test) {
        photon::thread_sleep(FLAGS_show_loop_interval);
        LOG_INFO("qps: `", qps / FLAGS_show_loop_interval);
        qps = 0;
    }
}

/* IO Tests */

enum class IOTestType {
    RAND_READ,
    RAND_WRITE,
    RAND_COPY,
    RAND_WRITE_PERF,
    RAND_READ_PERF,
};

static uint64_t random64() {
    uint64_t r1 = random();
    uint64_t r2 = random();
    return (r1 << 32) + r2;
}

static void read_integrity(const off_t max_offset, fs::IFile* src_file, fs::IFile* dst_file,
                           IOAlloc* io_alloc) {
    void* buf_src = io_alloc->alloc(max_io_size);
    DEFER(io_alloc->dealloc(buf_src));
    void* buf_dst = io_alloc->alloc(max_io_size);
    DEFER(io_alloc->dealloc(buf_dst));

    while (!stop_test) {
        size_t count = random64() % max_io_size + 1;
        off_t offset = random64() % max_offset;

        int ret = src_file->pread(buf_src, count, offset);
        if (ret != (int) count) {
            LOG_ERROR("iouring read fail, count `, offset `, ret `, errno `", count, offset, ret, ERRNO());
            FAIL();
        }

        ret = dst_file->pread(buf_dst, count, offset);
        if (ret != (int) count) {
            LOG_ERROR("psync read fail, count `, offset `, ret `, errno `", count, offset, ret, ERRNO());
            FAIL();
        }

        auto crc_src = crc32c(buf_src, count);
        auto crc_dst = crc32c(buf_dst, count);
        if (crc_src != crc_dst) {
            FAIL() << "crc mismatch";
        }
        qps++;
    }
}

static void write_integrity(const off_t max_offset, fs::IFile* src_file, fs::IFile* dst_file,
                            IOAlloc* io_alloc) {
    void* buf = io_alloc->alloc(max_io_size);
    DEFER(io_alloc->dealloc(buf));

    auto rand_file = fs::open_localfile_adaptor("/dev/urandom", O_RDONLY);
    DEFER(delete rand_file);

    while (!stop_test) {
        size_t count = random64() % max_io_size + 1;
        off_t offset = random64() % max_offset;
        if (rand_file->read(buf, count) != (int) count) {
            FAIL();
        }
        if (src_file->pwrite(buf, count, offset) != (int) count) {
            FAIL();
        }
        if (dst_file->pwrite(buf, count, offset) != (int) count) {
            FAIL();
        }
        qps++;
    }
}

static void copy_integrity(const off_t max_offset, fs::IFile* src_file, fs::IFile* dst_file,
                           IOAlloc* io_alloc) {
    void* buf = io_alloc->alloc(max_io_size);
    DEFER(io_alloc->dealloc(buf));

    while (!stop_test) {
        size_t count = 4096;
        off_t offset = random64() % max_offset;
        int ret = src_file->pread(buf, count, offset);
        if (ret != (int) count) {
            LOG_ERROR("read fail, count `, offset `, ret `, errno `", count, offset, ret, ERRNO());
            FAIL();
        }
        if (dst_file->pwrite(buf, count, offset) != (int) count) {
            LOG_ERROR("write fail, count `, offset `, ret `, errno `", count, offset, ret, ERRNO());
            FAIL();
        }
        qps++;
    }
}

static void write_perf(const off_t max_offset, fs::IFile* src_file, IOAlloc* io_alloc) {
    void* buf = io_alloc->alloc(max_io_size);
    DEFER(io_alloc->dealloc(buf));

    while (!stop_test) {
        size_t count = FLAGS_buf_size;
        off_t offset = ROUND_DOWN(random64() % max_offset, count);
        int ret = src_file->pwrite(buf, count, offset);
        if (ret != (int) count) {
            LOG_ERROR("write fail, count `, offset `, ret `, errno `", count, offset, ret, ERRNO());
            FAIL();
        }
        qps++;
    }
}

static void read_perf(const off_t max_offset, fs::IFile* src_file, IOAlloc* io_alloc) {
    void* buf = io_alloc->alloc(max_io_size);
    DEFER(io_alloc->dealloc(buf));

    while (!stop_test) {
        size_t count = FLAGS_buf_size;
        off_t offset = ROUND_DOWN(random64() % max_offset, count);
        int ret = src_file->pread(buf, count, offset);
        if (ret != (int) count) {
            LOG_ERROR("read fail, count `, offset `, ret `, errno `", count, offset, ret, ERRNO());
            FAIL();
        }
        qps++;
    }
}

static void do_io_test(IOTestType type) {
    photon::sync_signal(SIGTERM, &handle_signal);
    photon::sync_signal(SIGINT, &handle_signal);

    photon::thread_create11(show_qps_loop);

    int flags = O_RDWR;
    if (type == IOTestType::RAND_READ || type == IOTestType::RAND_COPY || type == IOTestType::RAND_READ_PERF) {
        flags = O_RDONLY;
    }
    auto src_file = fs::open_localfile_adaptor(FLAGS_src.c_str(), flags, 0644, fs::ioengine_iouring);
    ASSERT_NE(src_file, nullptr);
    DEFER(delete src_file);

    auto dst_engine = (type == IOTestType::RAND_COPY) ? fs::ioengine_iouring : fs::ioengine_psync;
    fs::IFile* dst_file = nullptr;
    if (type != IOTestType::RAND_READ_PERF && type != IOTestType::RAND_WRITE_PERF) {
        dst_file = fs::open_localfile_adaptor(FLAGS_dst.c_str(), O_RDWR, 0644, dst_engine);
        ASSERT_NE(dst_file, nullptr);
    }
    DEFER(delete dst_file);

    struct stat st_buf{};
    ASSERT_EQ(src_file->fstat(&st_buf), 0);

    AlignedAlloc io_alloc(4096);
    off_t max_offset = st_buf.st_size - max_io_size;
    ASSERT_GT(max_offset, 0);

    photon::WorkPool wp(FLAGS_vcpu_num, photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE);
    std::vector<photon::thread*> join_threads;

#ifdef TEST_IOURING_REGISTER_FILES
    int fd = (int) (uint64_t) src_file->get_underlay_object();
    for (uint64_t i = 0; i < FLAGS_vcpu_num; i++) {
        auto th = photon::thread_create11([&] {
            photon::iouring_register_files(fd);
        });
        wp.thread_migrate(th, i);
        photon::thread_enable_join(th);
        join_threads.push_back(th);
    }
    for (auto th : join_threads) {
        photon::thread_join((photon::join_handle*) th);
    }
    join_threads.clear();
#endif

    for (uint64_t i = 0; i < FLAGS_num_threads; i++) {
        photon::thread* th;
        switch (type) {
            case IOTestType::RAND_READ:
                th = photon::thread_create11(read_integrity, max_offset, src_file, dst_file, &io_alloc);
                break;
            case IOTestType::RAND_WRITE:
                th = photon::thread_create11(write_integrity, max_offset, src_file, dst_file, &io_alloc);
                break;
            case IOTestType::RAND_COPY:
                th = photon::thread_create11(copy_integrity, max_offset, src_file, dst_file, &io_alloc);
                break;
            case IOTestType::RAND_WRITE_PERF:
                th = photon::thread_create11(write_perf, max_offset, src_file, &io_alloc);
                break;
            case IOTestType::RAND_READ_PERF:
                th = photon::thread_create11(read_perf, max_offset, src_file, &io_alloc);
                size_t index = i % FLAGS_vcpu_num;
                wp.thread_migrate(th, index);
                break;
        }
        photon::thread_enable_join(th);
        join_threads.push_back(th);
    }
    for (auto th: join_threads) {
        photon::thread_join((photon::join_handle*) th);
    }
}

// Before test, manually use fio or dd to make a quick fill on src, and copy it as dst.
// Random read on these two files and compare checksums on the fly.
// Src is iouring engine while dst is psync.
TEST(integrity, DISABLED_read) {
    do_io_test(IOTestType::RAND_READ);
}

// Generate some random bytes, write to src and dst files at the same time.
// After test, manually compare their checksums.
// Src is iouring engine while dst is psync.
TEST(integrity, DISABLED_write) {
    do_io_test(IOTestType::RAND_WRITE);
}

// 4K random copy from src to dst.
// After test, compare their checksums manually.
// Both are iouring engines.
TEST(integrity, DISABLED_copy) {
    do_io_test(IOTestType::RAND_COPY);
}

// fsync and fdatasync
TEST(integrity, DISABLED_fsync) {
    const char* str = "1234";
    auto file = fs::open_localfile_adaptor(FLAGS_dst.c_str(), O_RDWR, 0644, fs::ioengine_iouring);
    ASSERT_NE(file, nullptr);
    auto ret = file->write(str, strlen(str));
    ASSERT_EQ(ret, (int) strlen(str));
    ret = file->fdatasync();
    ASSERT_EQ(ret, 0);
    ret = file->write(str, strlen(str));
    ASSERT_EQ(ret, (int) strlen(str));
    ret = file->fsync();
    ASSERT_EQ(ret, 0);
}

TEST(integrity, DISABLED_open_close_mkdir) {
    auto fs = fs::new_localfs_adaptor("", fs::ioengine_iouring);
    ASSERT_NE(fs, nullptr);
    DEFER(delete fs);

    auto file = fs->open("test_file.bin", O_CREAT | O_TRUNC);
    ASSERT_NE(file, nullptr);
    int ret = system("fuser test_file.bin");
    ASSERT_EQ(ret, 0);
    delete file;
    ret = system("fuser test_file.bin");
    ASSERT_NE(ret, 0);

    fs->rmdir("test_dir");
    ret = fs->mkdir("test_dir", 0755);
    ASSERT_EQ(ret, 0);
    fs->rmdir("test_dir");
}


// 4K random write on source file
TEST(perf, DISABLED_write) {
    do_io_test(IOTestType::RAND_WRITE_PERF);
}

// 4K random read on source file
TEST(perf, DISABLED_read) {
    do_io_test(IOTestType::RAND_READ_PERF);
}

/* Event Engine Tests */

class event_engine : public testing::Test {
protected:
    void SetUp() override {
        GTEST_ASSERT_EQ(0, photon::init(photon::INIT_EVENT_DEFAULT,
                                        photon::INIT_IO_NONE));
        engine = photon::new_default_cascading_engine();
    }
    void TearDown() override {
        delete engine;
        photon::fini();
    };

    photon::CascadingEventEngine* engine = nullptr;
};

TEST_F(event_engine, master) {
    int fd[2];
    pipe(fd);
    char buf[1];
    photon::semaphore sem;
    auto f = [&] {
        sem.wait(1);
        write(fd[1], buf, 1);
    };
    photon::thread* sub = photon::thread_create11(f);
    photon::thread_enable_join(sub);
    sem.signal(1);
    LOG_INFO("wait 1s at most");
    ASSERT_EQ(0, photon::wait_for_fd_readable(fd[0], 1000000));
    photon::thread_join((photon::join_handle*) sub);
}

TEST_F(event_engine, master_timeout) {
    int fd[2];
    pipe(fd);
    char buf[1];
    auto f = [&] {
        LOG_INFO("sleep 2s");
        photon::thread_sleep(2);
        write(fd[1], buf, 1);
    };
    photon::thread* sub = photon::thread_create11(f);
    photon::thread_enable_join(sub);
    LOG_INFO("wait 1s at most");
    ASSERT_EQ(-1, photon::wait_for_fd_readable(fd[0], 1000000));
    ASSERT_EQ(ETIMEDOUT, errno);
    photon::thread_join((photon::join_handle*) sub);
}

TEST_F(event_engine, master_interrupted) {
    int fd[2];
    pipe(fd);
    photon::semaphore sem;
    photon::thread* main = photon::CURRENT;
    auto f = [&] {
        sem.wait(1);
        LOG_INFO("start interrupt main");
        photon::thread_interrupt(main);

    };
    photon::thread* sub = photon::thread_create11(f);
    photon::thread_enable_join(sub);
    LOG_INFO("wait 1s at most");
    sem.signal(1);
    ASSERT_EQ(-1, photon::wait_for_fd_readable(fd[0], 1000000));
    ASSERT_EQ(EINTR, errno);
    photon::thread_join((photon::join_handle*) sub);
}

TEST_F(event_engine, master_interrupted_after_io) {
    int fd[2];
    pipe(fd);
    char buf[1];
    photon::semaphore sem;
    photon::thread* main = photon::CURRENT;
    auto f = [&] {
        sem.wait(1);
        write(fd[1], buf, 1);
        LOG_INFO("start interrupt main");
        photon::thread_interrupt(main);

    };
    photon::thread* sub = photon::thread_create11(f);
    photon::thread_enable_join(sub);
    LOG_INFO("wait 1s at most");
    sem.signal(1);
    ASSERT_EQ(-1, photon::wait_for_fd_readable(fd[0], 1000000));
    ASSERT_EQ(EINTR, errno);
    photon::thread_join((photon::join_handle*) sub);
}

TEST_F(event_engine, cascading_add) {
    int fd1[2];
    int fd2[2];
    pipe(fd1);
    pipe(fd2);
    char buf[1];
    photon::semaphore sem;
    auto f = [&] {
        sem.wait(1);
        write(fd1[1], buf, 1);
        write(fd2[1], buf, 1);
    };
    photon::thread* sub = photon::thread_create11(f);
    photon::thread_enable_join(sub);

    engine->add_interest({fd1[0], photon::EVENT_READ, (void*) 0x1111});
    engine->add_interest({fd2[0], photon::EVENT_READ, (void*) 0x2222});

    sem.signal(1);

    void* data[5] = {};
    ssize_t num_events = engine->wait_for_events(data, 5, -1UL);
    ASSERT_EQ(2, num_events);

    // data order is not ensured
    bool b1 = data[0] == (void*) 0x1111 && data[1] == (void*) 0x2222;
    bool b2 = data[0] == (void*) 0x2222 && data[1] == (void*) 0x1111;
    ASSERT_EQ(b1 || b2, true);

    photon::thread_join((photon::join_handle*) sub);
}

TEST_F(event_engine, cascading_epoll_ng_drain) {
    auto ng = photon::new_epoll_ng_cascading_engine();
    ASSERT_NE(nullptr, ng);
    DEFER(delete ng);
    int fd = eventfd(1, EFD_CLOEXEC);
    ASSERT_GE(fd, 0);
    DEFER(close(fd));
    ASSERT_EQ(0, ng->add_interest({fd, EVENT_READ | ONE_SHOT, (void*) 0x1111}));
    ASSERT_EQ(0, ng->add_interest({fd, EVENT_WRITE | ONE_SHOT, (void*) 0x2222}));

    void* data[2] = {};
    ASSERT_EQ(0, ng->wait_for_events(data, 0, 0));
    // A single-slot buffer must leave the other one-shot event pending.
    ASSERT_EQ(1, ng->wait_for_events(data, 1, 0));
    ASSERT_EQ(1, ng->wait_for_events(data + 1, 1, 0));
    ASSERT_TRUE((data[0] == (void*) 0x1111 && data[1] == (void*) 0x2222) ||
                (data[0] == (void*) 0x2222 && data[1] == (void*) 0x1111));
    ASSERT_EQ(0, ng->wait_for_events(data, 2, 0));
}

TEST_F(event_engine, cascading_epoll_ng_remove_pending) {
    auto ng = photon::new_epoll_ng_cascading_engine();
    ASSERT_NE(nullptr, ng);
    DEFER(delete ng);
    int fd[] = {eventfd(1, EFD_CLOEXEC), eventfd(1, EFD_CLOEXEC)};
    DEFER({ close(fd[0]); close(fd[1]); });
    for (auto& f : fd)
        ASSERT_EQ(0, ng->add_interest({f, EVENT_READ | ONE_SHOT, &f}));

    void* data;
    ASSERT_EQ(1, ng->wait_for_events(&data, 1, 0));
    auto other = data == &fd[0] ? &fd[1] : &fd[0];
    ASSERT_EQ(0, ng->rm_interest({*other, EVENT_READ | ONE_SHOT, other}));
    EXPECT_EQ(0, ng->wait_for_events(&data, 1, 0));
}

TEST_F(event_engine, cascading_timeout) {
    int fd1[2];
    pipe(fd1);
    char buf[1];
    auto f = [&] {
        photon::thread_sleep(2);
        write(fd1[1], buf, 1);
    };
    photon::thread* sub = photon::thread_create11(f);
    photon::thread_enable_join(sub);

    engine->add_interest({fd1[0], photon::EVENT_READ, (void*) 0x1111});

    void* data[5] = {};
    ssize_t num_events = engine->wait_for_events(data, 5, 1000000);
    ASSERT_EQ(0, num_events);

    photon::thread_join((photon::join_handle*) sub);
}

TEST_F(event_engine, cascading_remove) {
    int fd1[2];
    int fd2[2];
    pipe(fd1);
    pipe(fd2);
    char buf[1];
    photon::semaphore sem;

    auto sub = photon::thread_create11([&] {
        sem.wait(1);
        // 3. Remove one
        engine->rm_interest({fd1[0], photon::EVENT_READ, (void*) 0x1111});
        // 4. Write both
        write(fd1[1], buf, 1);
        write(fd2[1], buf, 1);
    });
    photon::thread_enable_join(sub);

    // 1. Add both
    engine->add_interest({fd1[0], photon::EVENT_READ, (void*) 0x1111});
    engine->add_interest({fd2[0], photon::EVENT_READ, (void*) 0x2222});

    sem.signal(1);

    // 2. Wait both
    void* data[5] = {};
    ssize_t num_events = engine->wait_for_events(data, 5, -1UL);

    // 5. Should get only one
    ASSERT_EQ(1, num_events);
    ASSERT_EQ(data[0], (void*) 0x2222);
    photon::thread_join((photon::join_handle*) sub);

    sub = photon::thread_create11([&] {
        // 7. Remove one
        engine->rm_interest({fd2[0], photon::EVENT_READ, (void*) 0x2222});
    });
    photon::thread_enable_join(sub);

    // 6. Wait one
    num_events = engine->wait_for_events(data, 5, 1000000);
    ASSERT_EQ(0, num_events);

    photon::thread_join((photon::join_handle*) sub);
}

TEST_F(event_engine, cascading_remove_inplace) {
    int fd1[2];
    pipe(fd1);
    char buf[1];

    engine->add_interest({fd1[0], photon::EVENT_READ, (void*) 0x1111});
    engine->rm_interest({fd1[0], photon::EVENT_READ, (void*) 0x2222});

    write(fd1[1], buf, 1);

    void* data[5] = {};
    ssize_t num_events = engine->wait_for_events(data, 5, 1000000);
    ASSERT_EQ(0, num_events);
}

TEST_F(event_engine, cascading_interrupt) {
    int fd1[2];
    pipe(fd1);
    photon::thread* main = photon::CURRENT;
    photon::semaphore sem;

    engine->add_interest({fd1[0], photon::EVENT_READ, (void*) 0x1111});

    auto th = photon::thread_create11([&] {
        sem.wait(1);
        photon::thread_interrupt(main);
    });
    photon::thread_enable_join(th);

    sem.signal(1);

    void* data[5] = {};
    ssize_t num_events = engine->wait_for_events(data, 5, 1000000);
    ASSERT_EQ(-1, num_events);
    ASSERT_EQ(EINTR, errno);
    photon::thread_join((photon::join_handle*) th);
}

TEST_F(event_engine, cascading_one_shot) {
    int fd1[2];
    int fd2[2];
    pipe(fd1);
    pipe(fd2);
    char buf[1];
    auto f = [&] {
        photon::thread_sleep(1);
        LOG_INFO("start write 2 fd");
        write(fd1[1], buf, 1);
        write(fd2[1], buf, 1);
        photon::thread_sleep(1);
        LOG_INFO("start write 2 fd");
        write(fd1[1], buf, 1);
        write(fd2[1], buf, 1);

    };
    photon::thread* sub = photon::thread_create11(f);
    photon::thread_enable_join(sub);

    engine->add_interest({fd1[0], photon::EVENT_READ | photon::ONE_SHOT, (void*) 0x1111});
    engine->add_interest({fd2[0], photon::EVENT_READ, (void*) 0x2222});

    void* data[5] = {};
    LOG_INFO("wait 2 events");
    ssize_t num_events = engine->wait_for_events(data, 5, 2000000);
    ASSERT_EQ(num_events, 2);
    bool b1 = data[0] == (void*) 0x1111 && data[1] == (void*) 0x2222;
    bool b2 = data[0] == (void*) 0x2222 && data[1] == (void*) 0x1111;
    ASSERT_EQ(b1 || b2, true);

    LOG_INFO("wait 1 events");
    num_events = engine->wait_for_events(data, 5, 2000000);
    ASSERT_EQ(num_events, 1);
    ASSERT_EQ(data[0], (void*) 0x2222);

    engine->rm_interest({fd2[0], photon::EVENT_READ, (void*) 0x2222});

    LOG_INFO("wait non events");
    num_events = engine->wait_for_events(data, 5, 2000000);
    ASSERT_EQ(num_events, 0);

    photon::thread_join((photon::join_handle*) sub);
}

#ifdef PHOTON_URING

// Reap one CQE per batch to exercise every completion order deterministically.
namespace {

struct CompletionRing {
    static constexpr unsigned CAPACITY = 8;
    photon::iouringEngine engine{false};
    io_uring ring{};
    io_uring_sqe sqes[CAPACITY]{};
    io_uring_cqe cqes[CAPACITY]{};
    unsigned sqHead = 0, cqHead = 0, cqTail = 0;

    CompletionRing() {
        ring.sq.khead = &sqHead;
        ring.sq.ring_mask = CAPACITY - 1;
        ring.sq.ring_entries = CAPACITY;
        ring.sq.sqes = sqes;
        ring.cq.khead = &cqHead;
        ring.cq.ktail = &cqTail;
        ring.cq.ring_mask = CAPACITY - 1;
        ring.cq.ring_entries = CAPACITY;
        ring.cq.cqes = cqes;
        engine.m_ring = &ring;
    }

    ~CompletionRing() {
        // The memory ring is owned by this fixture, not by liburing.
        engine.m_ring = nullptr;
    }

    void complete(unsigned sqeIndex, int result) {
        auto& cqe = cqes[cqTail & (CAPACITY - 1)];
        cqe = {};
        cqe.user_data = sqes[sqeIndex].user_data;
        cqe.res = result;
        ++cqTail;
        EXPECT_EQ(0, engine.reap_events());
        photon::thread_yield();
    }
};

TEST(iouring_completion, timeout_queue_full_neutralizes_io_sqe) {
    ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    DEFER(photon::fini());
    CompletionRing fixture;
    for (unsigned i = 0; i + 1 < CompletionRing::CAPACITY; ++i) {
        auto sqe = fixture.engine._get_sqe();
        ASSERT_NE(nullptr, sqe);
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data(sqe, nullptr);
    }
    auto sqe = fixture.engine._get_sqe();
    ASSERT_NE(nullptr, sqe);
    io_uring_prep_openat(sqe, AT_FDCWD, "/dev/null", O_CLOEXEC, 0);
    auto result = fixture.engine._async_io(sqe, 1000000, IOSQE_ASYNC);
    auto error = errno;
    EXPECT_EQ(-1, result);
    EXPECT_EQ(EBUSY, error);
    EXPECT_EQ(unsigned(CompletionRing::CAPACITY), fixture.ring.sq.sqe_tail);
    // The reserved entry will still be submitted, but it must neither retain
    // operation-specific flags nor link the next request to this failed call.
    EXPECT_EQ(IORING_OP_NOP, sqe->opcode);
    EXPECT_EQ(0, sqe->flags);
    EXPECT_EQ(0U, sqe->rw_flags);
    EXPECT_EQ(0U, sqe->user_data);
    for (unsigned i = 0; i + 1 < CompletionRing::CAPACITY; ++i) {
        EXPECT_EQ(IORING_OP_NOP, fixture.sqes[i].opcode);
        EXPECT_EQ(0, fixture.sqes[i].flags);
        EXPECT_EQ(0U, fixture.sqes[i].user_data);
    }
    fixture.complete(CompletionRing::CAPACITY - 1, 0);
}

static void interrupted_completion_order(const unsigned* order, unsigned count,
                                         int ioResult, int cancelResult,
                                         bool fullQueue = false, bool timed = true) {
    CompletionRing fixture;
    bool returned = false;
    int result = 0, error = 0;
    auto waiter = photon::thread_create11([&] {
        auto sqe = fixture.engine._get_sqe();
        io_uring_prep_nop(sqe);
        auto timeout = timed ? photon::Timeout(1000000) : photon::Timeout();
        result = fixture.engine._async_io(sqe, timeout, 0);
        error = errno;
        returned = true;
    });
    auto join = photon::thread_enable_join(waiter);
    photon::thread_yield();
    EXPECT_EQ(timed ? 2U : 1U, fixture.ring.sq.sqe_tail);
    if (fullQueue)
        fixture.ring.sq.sqe_tail = CompletionRing::CAPACITY;

    photon::thread_interrupt(waiter, EINTR);
    photon::thread_yield(); // enter the cancellation drain
    EXPECT_FALSE(returned);
    if (!fullQueue) {
        EXPECT_EQ(timed ? 3U : 2U, fixture.ring.sq.sqe_tail); // async cancel
    }

    for (unsigned i = 0; i < count; ++i) {
        auto index = order[i];
        unsigned cancelIndex = timed ? 2 : 1;
        int res = index == 0 ? ioResult : (index == cancelIndex ? cancelResult : -ECANCELED);
        fixture.complete(index, res);
        if (i + 1 < count) {
            EXPECT_FALSE(returned); // stack contexts must stay alive
            // A second external interruption must not end the drain early.
            photon::thread_interrupt(waiter, ESHUTDOWN);
            photon::thread_yield();
            EXPECT_FALSE(returned);
        }
    }
    EXPECT_TRUE(returned) << "final CQE left the cancellation drain asleep";
    if (!returned) {
        // All CQEs are consumed, so an extra wake can safely rescue a broken
        // implementation and let the test report failure instead of hanging.
        photon::thread_interrupt(waiter, EINTR);
    }
    photon::thread_join(join);
    EXPECT_EQ(-1, result);
    EXPECT_EQ(EINTR, error); // preserve the original external interruption
}

TEST(iouring_completion, interrupted_all_completion_orders) {
    ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    DEFER(photon::fini());
    for (int ioResult : {1, -ECANCELED}) {
        for (int cancelResult : {0, -ENOENT, -ECANCELED}) {
            unsigned order[] = {0, 1, 2};
            do {
                SCOPED_TRACE(testing::Message() << "io=" << ioResult
                    << " cancel=" << cancelResult << " order="
                    << order[0] << order[1] << order[2]);
                interrupted_completion_order(order, 3, ioResult, cancelResult);
            } while (std::next_permutation(order, order + 3));
        }
    }
}

TEST(iouring_completion, untimed_completion_orders) {
    ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    DEFER(photon::fini());
    for (int ioResult : {1, -ECANCELED}) {
        for (int cancelResult : {0, -ENOENT, -ECANCELED}) {
            unsigned order[] = {0, 1};
            do {
                SCOPED_TRACE(testing::Message() << "io=" << ioResult
                    << " cancel=" << cancelResult << " order="
                    << order[0] << order[1]);
                interrupted_completion_order(order, 2, ioResult, cancelResult, false, false);
            } while (std::next_permutation(order, order + 2));
        }
    }
}

TEST(iouring_completion, full_submission_queue_completion_orders) {
    ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    DEFER(photon::fini());
    for (int ioResult : {1, -ECANCELED}) {
        unsigned order[] = {0, 1};
        do {
            SCOPED_TRACE(testing::Message() << "io=" << ioResult
                << " order=" << order[0] << order[1]);
            interrupted_completion_order(order, 2, ioResult, 0, true);
        } while (std::next_permutation(order, order + 2));
    }
}

TEST(iouring_completion, normal_all_completion_orders) {
    ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    DEFER(photon::fini());
    for (int ioResult : {1, -EIO, -ECANCELED}) {
        unsigned order[] = {0, 1};
        do {
            SCOPED_TRACE(testing::Message() << "io=" << ioResult
                << " order=" << order[0] << order[1]);
            CompletionRing fixture;
            bool returned = false;
            int result = 0, error = 0;
            auto waiter = photon::thread_create11([&] {
                auto sqe = fixture.engine._get_sqe();
                io_uring_prep_poll_add(sqe, 0, POLLIN);
                result = fixture.engine._async_io(sqe, 1000000, 0);
                error = errno;
                returned = true;
            });
            auto join = photon::thread_enable_join(waiter);
            photon::thread_yield();
            int timerResult = ioResult == -ECANCELED ? -ETIME : -ECANCELED;
            fixture.complete(order[0], order[0] == 0 ? ioResult : timerResult);
            EXPECT_FALSE(returned);
            // Avoid delivering a CQE to an expired stack if this regression fails
            // with break_on_failure disabled.
            if (!returned)
                fixture.complete(order[1], order[1] == 0 ? ioResult : timerResult);
            EXPECT_TRUE(returned);
            if (!returned) photon::thread_interrupt(waiter, EOK);
            photon::thread_join(join);
            EXPECT_EQ(ioResult < 0 ? -1 : ioResult, result);
            if (ioResult < 0) {
                EXPECT_EQ(ioResult == -ECANCELED ? ETIMEDOUT : EIO, error);
            }
        } while (std::next_permutation(order, order + 2));
    }
}

TEST(iouring_completion, interrupted_after_partial_normal_completion) {
    ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    DEFER(photon::fini());
    for (int ioResult : {1, -EIO, -ECANCELED}) {
        for (unsigned first : {0U, 1U}) {
            unsigned order[] = {1U - first, 2};
            do {
                SCOPED_TRACE(testing::Message() << "io=" << ioResult
                    << " first=" << first << " remaining=" << order[0] << order[1]);
                CompletionRing fixture;
                bool returned = false;
                int result = 0, error = 0;
                auto waiter = photon::thread_create11([&] {
                    auto sqe = fixture.engine._get_sqe();
                    io_uring_prep_poll_add(sqe, 0, POLLIN);
                    result = fixture.engine._async_io(sqe, 1000000, 0);
                    error = errno;
                    returned = true;
                });
                auto join = photon::thread_enable_join(waiter);
                photon::thread_yield();
                int timerResult = ioResult == -ECANCELED ? -ETIME : -ECANCELED;
                fixture.complete(first, first == 0 ? ioResult : timerResult);
                EXPECT_FALSE(returned);
                if (returned) {
                    photon::thread_join(join);
                    continue; // do not deliver CQEs to expired stack contexts
                }
                photon::thread_interrupt(waiter, EINTR);
                photon::thread_yield();
                EXPECT_EQ(3U, fixture.ring.sq.sqe_tail);
                EXPECT_FALSE(returned);
                for (unsigned index : order) {
                    fixture.complete(index, index == 0 ? ioResult :
                        (index == 1 ? timerResult : -ENOENT));
                    if (index == order[0]) {
                        EXPECT_FALSE(returned);
                        photon::thread_interrupt(waiter, ESHUTDOWN);
                        photon::thread_yield();
                        EXPECT_FALSE(returned);
                    }
                }
                EXPECT_TRUE(returned);
                if (!returned) photon::thread_interrupt(waiter, EOK);
                photon::thread_join(join);
                EXPECT_EQ(-1, result);
                EXPECT_EQ(EINTR, error);
            } while (std::next_permutation(order, order + 2));
        }
    }
}

TEST(iouring_completion, normal_untimed_completion) {
    ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    DEFER(photon::fini());
    for (int ioResult : {1, -EIO}) {
        CompletionRing fixture;
        bool returned = false;
        int result = 0, error = 0;
        auto waiter = photon::thread_create11([&] {
            auto sqe = fixture.engine._get_sqe();
            io_uring_prep_poll_add(sqe, 0, POLLIN);
            result = fixture.engine._async_io(sqe, photon::Timeout(), 0);
            error = errno;
            returned = true;
        });
        auto join = photon::thread_enable_join(waiter);
        photon::thread_yield();
        EXPECT_EQ(1U, fixture.ring.sq.sqe_tail);
        fixture.complete(0, ioResult);
        EXPECT_TRUE(returned);
        if (!returned) photon::thread_interrupt(waiter, EOK);
        photon::thread_join(join);
        EXPECT_EQ(ioResult < 0 ? -1 : ioResult, result);
        if (ioResult < 0) {
            EXPECT_EQ(EIO, error);
        }
    }
}

} // namespace

#endif

int main(int argc, char** arg) {
    srand(time(nullptr));
    set_log_output_level(ALOG_INFO);
    testing::InitGoogleTest(&argc, arg);
    testing::FLAGS_gtest_break_on_failure = true;
    gflags::ParseCommandLineFlags(&argc, &arg, true);
    return RUN_ALL_TESTS();
}
