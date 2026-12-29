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
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unordered_map>
#include <gflags/gflags.h>
#include <photon/io/fd-events.h>
#include <photon/common/utility.h>
#include <photon/common/alog-stdstring.h>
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

const auto IOURING_FLAGS = INIT_EVENT_IOURING | INIT_EVENT_IOURING_SQPOLL;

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

    WorkPool wp(FLAGS_vcpu_num, IOURING_FLAGS, INIT_IO_NONE);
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
        GTEST_ASSERT_EQ(0, init(IOURING_FLAGS, INIT_IO_NONE));
        engine = photon::new_epoll_cascading_engine();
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
    ssize_t num_events = engine->wait_for_events(data, 5, -1ULL);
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
    ssize_t num_events = engine->wait_for_events(data, 5, -1ULL);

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

// iouring_uring_cmd's cmd_len bound is the only thing standing between a caller
// and memcpy'ing past sqe->cmd into the NEXT sqe slot, which io_uring_submit then
// hands to the kernel as an unrelated operation. sqe_cmd_capacity() is
// sizeof(io_uring_sqe) - offsetof(io_uring_sqe, cmd) = 64 - 48 = 16 on a default
// ring and 80 on an SQE128 one; ublk's control plane uses the latter and so
// exercises the ACCEPTING side on every command it sends. Nothing exercised the
// rejecting side, so pin it from both directions on the master ring.
//
// The discriminator has to be errno, not the return value -- both paths return -1.
// An eventfd has no ->uring_cmd, so a command that clears the bound is submitted
// and comes back EOPNOTSUPP from io_uring_cmd(); one stopped by the bound never
// reaches the ring at all and reports EINVAL. An off-by-one in either direction
// flips a case.
//
// Gated on PHOTON_URING: iouring_uring_cmd is declared unconditionally in
// iouring-wrapper.h but defined only when io/iouring-wrapper.cpp is compiled, so
// these are the only tests in the file that would not link without it.
#ifdef PHOTON_URING
TEST(uring_cmd, cmd_len_bound) {
    ASSERT_EQ(0, photon::init(INIT_EVENT_IOURING, INIT_IO_NONE));
    DEFER(photon::fini());

    // A null cascading engine makes iouring_uring_cmd cast this vcpu's master
    // engine to the iouring one without asking, so the calls below are only safe
    // when io_uring is what actually got installed -- and asking for it is not
    // the same as getting it: ci-tools rewrites the event-engine bits of every
    // photon::init() from PHOTON_CI_EV_ENGINE, so a CI step that selects another
    // engine leaves this process a master engine with no ring behind it. Ask the
    // engine to name itself rather than trusting the flag we passed.
    // Notice-and-return rather than GTEST_SKIP, which the gtest a host finds may
    // predate (see test-iouring-uaf.cpp).
    auto installed = photon::get_vcpu()->master_event_engine->get_engine_name();
    if (installed != "iouring")
        LOG_ERROR_RETURN(0, , "uring_cmd needs the io_uring event engine, this vcpu has `", installed);

    int fd = eventfd(0, EFD_CLOEXEC);
    ASSERT_GE(fd, 0);
    DEFER(close(fd));

    uint8_t cmd[128] = {};
    errno = 0;
    EXPECT_EQ(-1, iouring_uring_cmd(fd, 0, cmd, 16, {}, nullptr));
    EXPECT_EQ(EOPNOTSUPP, errno);
    errno = 0;
    EXPECT_EQ(-1, iouring_uring_cmd(fd, 0, cmd, 17, {}, nullptr));
    EXPECT_EQ(EINVAL, errno);
}

// Drives every iouring_* entry point that reaches a ring through get_ring, and
// expects each to refuse. Nothing it passes is ever touched: get_ring identifies
// the engine before any prep function runs, which is what lets one list cover all
// of them with a dead fd and a path that does not exist -- each of which would also
// fail on its own, differently, if it were ever reached.
//
// errno is the discriminator, and it has to be ENOSYS for the assertion to differ
// from a refusal reached some other way. With the check taken out, the calls still
// return -1 in places: iouring_register_files() answers EINVAL for fd < 0 and again
// EINVAL when the kernel has no fixed-file table, and neither needs the ring, so it
// reports a clean-looking failure through a pointer that was never an iouringEngine.
// ENOSYS is what only get_ring's refusal produces.
static void expect_entry_points_refuse(CascadingEventEngine* cee, const char* phase) {
    int fd = -1;
    char buf[16] = {};
    iovec iov{buf, sizeof(buf)};
    msghdr msg{};
    sockaddr_storage addr{};
    socklen_t addrlen = sizeof(addr);
    uint8_t cmd[16] = {};

    auto refused = [&](const char* name, int64_t ret) {
        int err = errno;    // before EXPECT_EQ's own machinery can disturb it
        EXPECT_EQ(-1, ret) << name << " must refuse, " << phase;
        EXPECT_EQ(ENOSYS, err) << name << " must report ENOSYS, " << phase;
    };

    refused("iouring_splice",           iouring_splice(fd, 0, fd, 0, 0, 0, {}, cee));
    refused("iouring_pread",            iouring_pread(fd, buf, sizeof(buf), 0, 0, {}, cee));
    refused("iouring_pwrite",           iouring_pwrite(fd, buf, sizeof(buf), 0, 0, {}, cee));
    refused("iouring_preadv",           iouring_preadv(fd, &iov, 1, 0, 0, {}, cee));
    refused("iouring_pwritev",          iouring_pwritev(fd, &iov, 1, 0, 0, {}, cee));
    refused("iouring_send",             iouring_send(fd, buf, sizeof(buf), 0, {}, cee));
    refused("iouring_send_zc",          iouring_send_zc(fd, buf, sizeof(buf), 0, {}, cee));
    refused("iouring_sendmsg",          iouring_sendmsg(fd, &msg, 0, {}, cee));
    refused("iouring_sendmsg_zc",       iouring_sendmsg_zc(fd, &msg, 0, {}, cee));
    refused("iouring_recv",             iouring_recv(fd, buf, sizeof(buf), 0, {}, cee));
    refused("iouring_recvmsg",          iouring_recvmsg(fd, &msg, 0, {}, cee));
    refused("iouring_connect",          iouring_connect(fd, (sockaddr*) &addr, addrlen, {}, cee));
    refused("iouring_accept",           iouring_accept(fd, (sockaddr*) &addr, &addrlen, {}, cee));
    refused("iouring_fsync",            iouring_fsync(fd, {}, cee));
    refused("iouring_fdatasync",        iouring_fdatasync(fd, {}, cee));
    refused("iouring_open",             iouring_open("/nonexistent", 0, 0, {}, cee));
    refused("iouring_mkdir",            iouring_mkdir("/nonexistent", 0, {}, cee));
    refused("iouring_close",            iouring_close(fd, {}, cee));
    refused("iouring_uring_cmd",        iouring_uring_cmd(fd, 0, cmd, sizeof(cmd), {}, cee));
    refused("iouring_register_files",   iouring_register_files(fd, cee));
    refused("iouring_unregister_files", iouring_unregister_files(fd, cee));
}

// get_ring used to static_cast whatever engine it was handed to iouringEngine and
// dereference the result. With a master engine that is not io_uring, that reads
// another class's fields at this class's offsets, so every iouring_* entry point
// faults instead of failing -- which is how CI's `Test epoll_ng` step lost this
// whole binary to a SegFault.
//
// Pinning it needs a master engine that is definitely not io_uring, and asking
// init() for one is not how to get one: ci-tools rewrites the event-engine bits of
// every photon::init() from PHOTON_CI_EV_ENGINE (test/ci-tools.cpp), so a test that
// inits with INIT_EVENT_EPOLL quietly runs on io_uring under the `Test io_uring`
// step and never reaches the path it claims to. Two moves make this the same under
// all four steps, with no skip gate needed: INIT_EVENT_NONE is the one request
// ci-tools leaves alone (it rewrites only when the argument names an engine), and the
// master engine is then installed past init(), where the override cannot follow.
// That also covers all three of get_ring's rejections -- no engine at all, a
// different master engine, and a cascading engine of the wrong kind.
TEST(wrong_engine, entry_points_refuse) {
    // Phase 1: no engine installed, i.e. the empty name. As unusable as the wrong
    // one -- there is no ring either way -- and get_ring refuses it too.
    ASSERT_EQ(0, photon::init(INIT_EVENT_NONE, INIT_IO_NONE));
    DEFER(photon::fini());

    auto installed = photon::get_vcpu()->master_event_engine->get_engine_name();
    LOG_INFO("phase 1 master event engine: '`'", installed);
    ASSERT_TRUE(installed.empty());
    expect_entry_points_refuse(nullptr, "no master event engine installed");

    // Phase 2: a real master engine of the wrong kind. This is the case CI hit.
    ASSERT_EQ(0, photon::fd_events_init(photon::new_epoll_master_engine()));
    installed = photon::get_vcpu()->master_event_engine->get_engine_name();
    LOG_INFO("phase 2 master event engine: '`'", installed);
    ASSERT_TRUE(installed == "epoll");
    expect_entry_points_refuse(nullptr, "master event engine is epoll");

    // Phase 3: get_ring's other arm -- a cascading engine passed explicitly, the way
    // blk's ublk and the fuse iouring session loop pass theirs.
    auto* cee = photon::new_epoll_cascading_engine();
    ASSERT_NE(cee, nullptr);
    DEFER(delete cee);
    expect_entry_points_refuse(cee, "cascading engine is epoll");

    // iouring_abandon is the 22nd: the one entry point whose contract demands a
    // non-null cascading engine, so only this phase can exercise it. It returns
    // void, leaving errno as the thing to assert on.
    errno = 0;
    iouring_abandon(cee);
    int err = errno;
    EXPECT_EQ(ENOSYS, err);
}

// Reap one CQE per batch to exercise every completion order deterministically.
namespace {

class iouring_completion : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(0, photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE));
    }
    void TearDown() override { photon::fini(); }
};

static photon::iouring_args cascading_args(unsigned depth) {
    photon::iouring_args args;
    args.is_master = false;
    args.queue_depth = depth;
    args.register_files = false;
    return args;
}

struct CompletionRing {
    static constexpr unsigned CAPACITY = 8;
    photon::iouringEngine engine;
    photon::iouringEngine::SubmitWaitFunc saved_submit = engine.m_submit_wait_func;
    io_uring ring{};
    io_uring_sqe sqes[CAPACITY]{};
    io_uring_cqe cqes[CAPACITY]{};
    unsigned sqHead = 0, sqTail = 0, sqFlags = 0;
    unsigned cqHead = 0, cqTail = 0;

    CompletionRing() {
        // Completions are injected directly. Only submit when publishing the SQ tail.
        engine.m_submit_wait_func = [](io_uring* ring, __kernel_timespec* ts) {
            return ts ? 0 : io_uring_submit(ring);
        };
        ring.sq.kflags = &sqFlags;
        ring.sq.khead = &sqHead;
        ring.sq.ktail = &sqTail;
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
        engine.m_submit_wait_func = saved_submit;
        // The memory ring is owned by this fixture, not by liburing.
        engine.m_ring = nullptr;
    }

    void interrupt(photon::thread* waiter) {
        // Let liburing publish the SQ tail without a real ring.
        ring.flags = IORING_SETUP_SQPOLL;
        photon::thread_interrupt(waiter, EINTR);
        photon::thread_yield();
        EXPECT_EQ(ring.sq.sqe_tail, sqTail);
    }

    void complete(unsigned sqeIndex, int result) {
        auto& cqe = cqes[cqTail & (CAPACITY - 1)];
        cqe = {};
        cqe.user_data = sqes[sqeIndex].user_data;
        cqe.res = result;
        ++cqTail;
        EXPECT_EQ(cqe.user_data ? 1 : 0, engine.wait_and_fire_events(0));
        photon::thread_yield();
    }
};

TEST_F(iouring_completion, inline_reap_leaves_fd_event_for_waiter) {
    CompletionRing fixture;
    fixture.engine.m_args.is_master = false;
    photon::iouringEngine::eventCtx ctx{{0, photon::EVENT_READ, &fixture}, false, {false, true}};
    fixture.sqFlags = IORING_SQ_CQ_OVERFLOW;
    // Only the fd event goes into data[], even when the same batch wakes a waiter.
    photon::iouringEngine::ioCtx io(false, false);
    fixture.cqes[1].user_data = (__u64) &ctx.io_ctx;
    fixture.cqes[2].user_data = (__u64) &io;
    fixture.cqTail = 3;
    fixture.ring.flags = IORING_SETUP_SQPOLL;
    fixture.ring.sq.sqe_tail = CompletionRing::CAPACITY;
    fixture.engine.m_submit_wait_func = [](io_uring* ring, __kernel_timespec*) {
        // While the CQ overflows, SQPOLL frees one slot per round of reaping;
        // once the overflow is gone it consumes every SQE.
        if (*ring->sq.kflags & IORING_SQ_CQ_OVERFLOW) {
            if (*ring->cq.khead && *ring->sq.khead < 2) ++*ring->sq.khead;
        } else {
            *ring->sq.khead = CompletionRing::CAPACITY;
        }
        return 1;
    };
    ASSERT_NE(nullptr, fixture.engine._get_sqe(2));
    // The fd event at the CQ head now blocks inline progress, but _get_sqe must
    // keep yielding rather than give up: the fd event is for the waiter below.
    bool acquired = false;
    auto submitter = photon::thread_create11([&] { acquired = fixture.engine._get_sqe(2) != nullptr; });
    ASSERT_NE(nullptr, submitter);
    auto join = photon::thread_enable_join(submitter);
    // A failed assertion must not leave the submitter spinning on a dead fixture.
    DEFER({
        fixture.sqFlags = 0;
        photon::thread_join(join);
    });
    // Long enough to exhaust the yields and reach the logged sleep backoff.
    for (int i = 0; i < 12; ++i)
        photon::thread_yield();
    EXPECT_FALSE(acquired);
    ASSERT_EQ(1U, fixture.cqHead);
    void* data = nullptr;
    ASSERT_EQ(1, fixture.engine.wait_for_events(&data, 1, 0));
    EXPECT_EQ(&fixture, data);
    EXPECT_TRUE(io.done);
    EXPECT_EQ(3U, fixture.cqHead);
    // The kernel drains the overflow once the reaped CQ has room for it; the
    // submitter may be inside its backoff sleep, so wait for it to come round.
    fixture.sqFlags = 0;
    for (int i = 0; i < 100 && !acquired; ++i)
        photon::thread_usleep(100);
    EXPECT_TRUE(acquired);
}

TEST_F(iouring_completion, timeout_queue_full_neutralizes_io_sqe) {
    CompletionRing fixture;
    fixture.ring.sq.sqe_tail = CompletionRing::CAPACITY - 1;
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
    fixture.complete(CompletionRing::CAPACITY - 1, 0);
}

TEST_F(iouring_completion, async_io_rejects_undersized_sq) {
    CompletionRing fixture;
    fixture.ring.flags = IORING_SETUP_SQPOLL;
    fixture.ring.sq.ring_entries = 1;
    fixture.ring.sq.ring_mask = 0;
    // Even an untimed request checks for two slots before prep.
    auto result = fixture.engine.async_io([](io_uring_sqe*) {
        FAIL() << "prep called on a one-entry SQ";
    }, photon::Timeout(), 0);
    int error = errno;
    EXPECT_EQ(-1, result);
    EXPECT_EQ(EBUSY, error);
    EXPECT_EQ(0U, fixture.ring.sq.sqe_tail);
}

TEST_F(iouring_completion, sqpoll_waits_for_two_slots) {
    photon::iouringEngine engine;
    auto args = cascading_args(2);
    args.setup_sqpoll = true;
    ASSERT_EQ(0, engine.init(args));
    // Start with one free slot, then a full SQ. Neither can fit a linked pair.
    for (unsigned pending : {1U, 2U}) {
        auto sqe = io_uring_get_sqe(engine.m_ring);
        ASSERT_NE(nullptr, sqe);
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data(sqe, nullptr);
        ASSERT_EQ(pending, io_uring_sq_ready(engine.m_ring));
        sqe = engine._get_sqe(2);
        ASSERT_NE(nullptr, sqe);
        EXPECT_EQ(1U, io_uring_sq_space_left(engine.m_ring));
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data(sqe, nullptr);
    }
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
    if (fullQueue) {
        // Fail the SQPOLL wakeup so the waiter must drain without a cancel.
        fixture.ring.sq.sqe_tail = CompletionRing::CAPACITY;
        fixture.ring.enter_ring_fd = -1;
        fixture.sqFlags = IORING_SQ_NEED_WAKEUP;
    }

    fixture.interrupt(waiter);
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

TEST_F(iouring_completion, interrupted_all_completion_orders) {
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

TEST_F(iouring_completion, untimed_completion_orders) {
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

TEST_F(iouring_completion, full_submission_queue_completion_orders) {
    for (int ioResult : {1, -ECANCELED}) {
        unsigned order[] = {0, 1};
        do {
            SCOPED_TRACE(testing::Message() << "io=" << ioResult
                << " order=" << order[0] << order[1]);
            interrupted_completion_order(order, 2, ioResult, 0, true);
        } while (std::next_permutation(order, order + 2));
    }
}

TEST_F(iouring_completion, normal_all_completion_orders) {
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

TEST_F(iouring_completion, interrupted_after_partial_normal_completion) {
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
                fixture.interrupt(waiter);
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

TEST_F(iouring_completion, normal_untimed_completion) {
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

static void cancel_waiters_on_kernel_ring(int fd, unsigned count, bool eager, bool timed,
                                          unsigned depth = 8) {
    SCOPED_TRACE(testing::Message() << "eager_submit=" << eager
        << " timed=" << timed << " count=" << count << " depth=" << depth);
    photon::iouringEngine engine;
    auto args = cascading_args(depth);
    args.eager_submit = eager;
    ASSERT_EQ(0, engine.init(args));
    auto* ring = engine.m_ring;
    std::vector<photon::thread*> waiters;
    waiters.reserve(count);
    unsigned finished = 0;
    DEFER({
        // On failure stop reaping before releasing any outstanding waiters.
        if (finished != count) {
            engine.abandon();
            for (auto th : waiters) photon::thread_interrupt(th, EINTR);
        }
        for (auto th : waiters) photon::thread_join((photon::join_handle*) th);
    });

    for (unsigned i = 0; i < count; ++i) {
        auto th = photon::thread_create11([&] {
            auto timeout = timed ? photon::Timeout(10000000) : photon::Timeout();
            int ret = engine.async_io(&io_uring_prep_poll_add, timeout, 0, fd, POLLIN);
            int error = errno;
            EXPECT_EQ(-1, ret);
            EXPECT_EQ(EINTR, error);
            ++finished;
        });
        ASSERT_NE(nullptr, th);
        photon::thread_enable_join(th);
        waiters.push_back(th);
        ASSERT_EQ(0, photon::thread_yield_to(th));
        if (!eager) {
            ASSERT_EQ(timed ? 2 : 1, io_uring_submit(ring));
        }
    }

    // Also exercise a full SQ at the start of a cancellation burst.
    if (!eager && count > depth) {
        while (auto* sqe = io_uring_get_sqe(ring)) {
            io_uring_prep_nop(sqe);
            io_uring_sqe_set_data(sqe, nullptr);
        }
    }
    for (auto th : waiters) photon::thread_interrupt(th, EINTR);
    photon::thread_yield();
    // Every cancel must be submitted before the pump runs, even on an idle ring.
    ASSERT_EQ(0U, io_uring_sq_ready(ring));
    photon::Timeout deadline(1000000);
    while (finished < count && !deadline.expired()) {
        ASSERT_EQ(0, engine.wait_for_events(nullptr, 0, 1000));
        photon::thread_yield();
    }
    ASSERT_EQ(count, finished) << "CQ overflow=" << io_uring_cq_has_overflow(ring);
}

TEST_F(iouring_completion, immediate_cancel_on_kernel_ring) {
    int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(fd, 0);
    DEFER(::close(fd));
    cancel_waiters_on_kernel_ring(fd, 1, false, false, 2);
    for (bool eager : {true, false}) {
        cancel_waiters_on_kernel_ring(fd, 32, eager, false);
        cancel_waiters_on_kernel_ring(fd, 31, eager, true);
    }
}

TEST_F(iouring_completion, reap_overflow_on_kernel_ring) {
    photon::iouringEngine engine;
    ASSERT_EQ(0, engine.init(cascading_args(8)));
    auto* ring = engine.m_ring;
    // Submit one more NOP than fits in the CQ.
    for (unsigned i = 0; i <= ring->cq.ring_entries; ++i) {
        auto* sqe = io_uring_get_sqe(ring);
        ASSERT_NE(nullptr, sqe);
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data(sqe, nullptr);
        ASSERT_EQ(1, io_uring_submit(ring));
    }
    engine.reap_events();
    EXPECT_EQ(ring->cq.ring_entries + 1, *ring->cq.khead);
    EXPECT_FALSE(io_uring_cq_has_overflow(ring));
    EXPECT_EQ(0U, io_uring_cq_ready(ring));
}

TEST_F(iouring_completion, eager_normal_completion_on_kernel_ring) {
    photon::iouringEngine engine;
    auto args = cascading_args(8);
    args.eager_submit = true;
    ASSERT_EQ(0, engine.init(args));
    // Leave one slot free. The next poll and its timeout must be submitted together.
    while (io_uring_sq_space_left(engine.m_ring) > 1) {
        auto* sqe = engine._get_sqe();
        ASSERT_NE(nullptr, sqe);
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data(sqe, nullptr);
    }
    bool stop = false;
    auto pump = photon::thread_create11([&] {
        void* data[1];
        while (!stop)
            engine.wait_for_events(data, 1, 1000);
    });
    ASSERT_NE(nullptr, pump);
    auto join = photon::thread_enable_join(pump);
    DEFER({
        stop = true;
        photon::thread_interrupt(pump);
        photon::thread_join(join);
    });
    int fds[2];
    ASSERT_EQ(0, ::pipe(fds));
    DEFER({ ::close(fds[0]); ::close(fds[1]); });
    char buf = 0;
    for (int i = 0; i < 32; ++i) {
        int result = engine.async_io(&io_uring_prep_poll_add, 1000, 0, fds[0], POLLIN);
        int error = errno;
        ASSERT_EQ(-1, result);
        ASSERT_EQ(ETIMEDOUT, error);
        ASSERT_EQ(1, ::write(fds[1], &buf, 1));
        ASSERT_GT(engine.async_io(&io_uring_prep_poll_add, 1000000, 0, fds[0], POLLIN), 0);
        ASSERT_EQ(1, ::read(fds[0], &buf, 1));
        result = engine.async_io(&io_uring_prep_read, 1000000, 0, -1, &buf, 1, 0);
        error = errno;
        ASSERT_EQ(-1, result);
        ASSERT_EQ(EBADF, error);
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
