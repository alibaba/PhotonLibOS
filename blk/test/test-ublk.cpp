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

// Built only on Linux (the ublk transport is LINUX-gated). Requires root and
// the ublk_drv module (the fixture tries modprobe); without them every case
// prints a skip notice and returns (see test::SkippableTest).

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // O_DIRECT
#endif

#include "../blk.h"
// For the devlock primitives alone, which the ungated case pinning the probe-vs-claim
// asymmetry calls directly. The transport itself is reached through the shipped library,
// not through a textual include of ../ublk.cpp -- see ublk_cmd_buf_geometry below.
#include "../utils.h"

#include "../../test/gtest.h"
#include "harness.h"

#include <photon/photon.h>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/iovector.h>
#include <photon/common/utility.h>
#include <photon/fs/localfs.h>
#include <photon/thread/thread.h>
#include <photon/thread/thread11.h>
#include <photon/thread/workerpool.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <dirent.h>
#include <chrono>
#include <vector>

namespace photon {
namespace blk {

// The one internal of blk/ublk.cpp this file reaches, and it reaches it by DECLARATION
// rather than by include. The descriptor-ring mapping geometry is pure arithmetic on a
// page size, but the page size that matters is the one the mmap is issued with -- and a
// 4 KiB host cannot make a wrong 4 KiB assumption visible, which is exactly how the bug
// this pins survived: at 64 KiB pages the length is short and the queue stride is not
// even page-aligned. So the arithmetic takes its page size as an argument and a case here
// states the geometry of pages this host does not have.
//
// Declared rather than included because the alternative is including ../ublk.cpp textually
// the way test-vduse.cpp includes ../vduse.cpp, and that would make EVERY case in this
// suite exercise a copy built with this target's flags instead of the shipped library.
// One declared function is the smaller divergence, and it is the only symbol here that is
// not in a header: everything else goes through UblkController.
void ublk_cmd_buf_geometry(uint16_t depth, uint16_t qid, size_t page,
                           size_t* sz, off_t* off);

static const char IMG_PATH[]       = "/tmp/photon-blk-ublk.img";
static const char IMG2_PATH[]      = "/tmp/photon-blk-ublk2.img";
static constexpr uint64_t IMG_SIZE = 64ull << 20;
static const char TEST_IDENTITY[]  = "photon-ublk-test";   // informational (ublk keys on dev_id)

static constexpr uint64_t IO_OFF = 1ull << 20;   // 1 MiB
static constexpr size_t   IO_LEN = 256ull << 10; // 256 KiB

// parse the dev_id out of "/dev/ublkb<N>"
static uint32_t node_dev_id(const char* node) {
    const char* p = strrchr(node, 'b');
    return p ? (uint32_t)atoi(p + 1) : UINT32_MAX;
}

// get_device_node() yields nullptr when there is no node, and a started ublk
// device always has one -- assert that here rather than letting a nullptr reach
// a std::string, which is UB and not a readable test failure
static std::string node_of(IBlkDevice* d) {
    const char* n = d->get_device_node();
    EXPECT_NE(nullptr, n);
    return n ? n : "";
}

// The lock directory every controller in this suite is built on. Stated here rather
// than left to a library default, because there is no default: a directory two
// applications share lets each one's orphan scan adopt the other's devices. Every
// tombstone path this file checks is built from it, so the suite cannot drift onto
// one directory for its controllers and probe another.
static const char SUITE_LOCKS[] = "/run/photon-blk";

// The geometry every config in this file starts from. At file scope rather than a
// fixture member because two fixtures need it: the gated one, and the ungated one
// covering what a constructed device already knows before anything reaches the
// kernel. One definition, so the two cannot drift onto different geometries.
static BlkDevInfo make_info() {
    BlkDevInfo i;
    i.identity = TEST_IDENTITY;
    i.size = IMG_SIZE;
    i.sector_size_shift = 9;
    i.features = FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_WRITE_ZEROES;
    return i;
}

// Everything a start() that was refused after it had already talked to the
// kernel could leave behind, as one sortable listing: the ublk nodes under /dev,
// and each of this suite's flock files marked HELD or FREE. The lock FILE is
// expected to survive -- devlock_release() unlocks and closes, it never unlinks,
// and the orphan scan keys on "file exists and is free" -- so what must not
// survive is a lock still held, which would wedge every later run.
static std::string residue() {
    return test::sh_off_vcpu(
        "{ ls -1 /dev 2>/dev/null | grep '^ublk';"
        "  for f in " + std::string(SUITE_LOCKS) +
        "/ublk-*.lock; do [ -e \"$f\" ] || continue;"
        "    flock -n \"$f\" -c true 2>/dev/null && echo \"FREE $f\" || echo \"HELD $f\"; done;"
        "} | sort");
}

// How many descriptors this process holds. What it is for: a claim or a control
// channel that a call takes and forgets to give back is invisible to every other
// oracle in this suite, because the tombstone it locked has usually been unlinked
// by then -- a flock on a deleted inode shows up in no listing, and residue() reads
// the directory, not the fd table. Counting the table does. Measured the same way on
// both sides so the descriptor opendir() itself takes cancels out.
static int fd_count() {
    DIR* d = ::opendir("/proc/self/fd");
    if (!d)
        return -1;
    int n = 0;
    while (readdir(d))
        n++;
    ::closedir(d);
    return n;
}

// The kernel's own count of requests outstanding on the node, reads plus writes.
// An oracle that reads nothing this suite wrote, which is what makes it able to
// say "that IO really is still out there" rather than "our bookkeeping says so".
static uint64_t node_inflight(const std::string& node) {
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    std::string path = "/sys/block/" + kname + "/inflight";
    char buf[64] = {};
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    unsigned long rd = 0, wr = 0;
    if (n <= 0 || sscanf(buf, "%lu %lu", &rd, &wr) != 2)
        return 0;
    return rd + wr;
}

// The kernel's nr_cpu_ids, which is what ublk_drv clamps ADD_DEV's nr_hw_queues to:
// setup_nr_cpu_ids() sets it to find_last_bit(cpu_possible_mask) + 1, and this file
// prints exactly that mask. So the POSSIBLE count is the oracle and the online one is
// not -- sysconf(_SC_NPROCESSORS_ONLN) and std::thread::hardware_concurrency() both
// report online, which a host carrying present-but-offline cpus makes smaller, so a
// case keyed on either would run on a host where the clamp does not bite and read its
// own request back as the kernel's answer. 0 if the file cannot be read.
static uint32_t possible_cpus() {
    int fd = ::open("/sys/devices/system/cpu/possible", O_RDONLY);
    if (fd < 0)
        return 0;
    char buf[256] = {};
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0)
        return 0;
    // a cpu list ("0-7", "0-3,8-11"): the highest index is the last number in it,
    // whatever the list's shape
    uint32_t last = 0, v = 0;
    bool in_num = false;
    for (const char* p = buf; ; p++) {
        if (*p >= '0' && *p <= '9') {
            v = v * 10 + (uint32_t)(*p - '0');
            in_num = true;
            continue;
        }
        if (in_num) { last = v; v = 0; in_num = false; }
        if (*p == '\0' || *p == '\n')
            break;
    }
    return last + 1;
}

// This thread's own CPU time, in milliseconds. CLOCK_THREAD_CPUTIME_ID rather than
// getrusage(RUSAGE_SELF): the oracle has to see exactly the vcpu that serves the queue
// and nothing else -- not the consumer child device_io spawns, not the off-vcpu helper
// thread, not photon's ancillary threads. That is what lets a case read "the pump was
// busy-polling" off it, provided the case first establishes the pump is on this thread.
static uint64_t thread_cpu_ms() {
    struct timespec ts = {};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / (1000 * 1000);
}

// Sleep `ms` on the vcpu and report the CPU this thread burned doing it. A coroutine
// busy-polling on this vcpu spends nearly all of the wall time; one blocked in the
// kernel's event wait spends none of it.
static uint64_t thread_cpu_ms_during(uint64_t ms) {
    uint64_t t0 = thread_cpu_ms();
    photon::thread_usleep(ms * 1000);
    return thread_cpu_ms() - t0;
}

// One unsigned sysfs word. UINT64_MAX is "this oracle could not answer" -- absent file,
// unreadable, empty -- which a case must never read as a value.
static uint64_t sysfs_u64(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return UINT64_MAX;
    char buf[64] = {};
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0)
        return UINT64_MAX;
    return (uint64_t)strtoull(buf, nullptr, 10);
}

// What the queue advertises for zeroing, in BYTES. This is the oracle that makes a
// BLKZEROOUT attributable, and the zeroing cases need one because the backend cannot tell
// the two dispatches apart: with a nonzero limit blkdev_issue_zeroout sends
// REQ_OP_WRITE_ZEROES -- the op whose persist is under test -- and with a zero limit it
// FALLS BACK to writing zero pages through the ordinary write path, which lands the same
// bytes and, in write-through, costs the same single fdatasync. A WRITE_ZEROES whose
// zero_range the backend did not support also falls back to pwritev inside zero_fill, so
// counting writes proves nothing either.
//
// Both spellings are read because the name and the unit moved together: the kernels this
// suite has run on expose write_zeroes_max_sectors in 512-byte units, and Linux v7.2.3
// exposes write_zeroes_max_bytes already scaled -- block/blk-sysfs.c binds that attribute
// to queue_max_write_zeroes_sectors through QUEUE_SYSFS_LIMIT_SHOW_SECTORS_TO_BYTES.
static uint64_t node_write_zeroes_bytes(const std::string& node) {
    std::string q = "/sys/block/" +
                    (node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node) + "/queue/";
    uint64_t bytes = sysfs_u64(q + "write_zeroes_max_bytes");
    if (bytes != UINT64_MAX)
        return bytes;
    uint64_t sectors = sysfs_u64(q + "write_zeroes_max_sectors");
    return sectors == UINT64_MAX ? UINT64_MAX : sectors << 9;
}

// The zeroing phase the durability cases below measure. Seed the range THROUGH THE BACKEND
// first, so that "it reads zero afterwards" is a fact about the request rather than about
// a range that was already zero; then issue exactly ONE BLKZEROOUT of it off the vcpu and
// nothing else -- no write through the node before it and no fsync after it, so the
// probe's counters can only describe the zeroing. device_io is not usable here for the
// reason unpersisted_writes() gives: its consumer child fsyncs the node after every write,
// and on a device that advertised a volatile cache that fsync arrives as a FLUSH, i.e. one
// datasync a control case would read as a failure of the very thing it exists to rule out.
// Returns 0, or the errno BLKZEROOUT answered with.
static int one_write_zeroes(const std::string& node, fs::IFile* backend,
                            uint64_t off, size_t len) {
    std::vector<char> seed(len, 0x5c);
    if (backend->pwrite(seed.data(), seed.size(), (off_t)off) != (ssize_t)len)
        return errno ? errno : EIO;
    int result = 0;
    test::run_off_vcpu([&] {
        int fd = test::open_node(node, O_RDWR);
        if (fd < 0) { result = errno ? errno : EIO; return; }
        DEFER(::close(fd));
        uint64_t range[2] = {off, len};
        if (::ioctl(fd, BLKZEROOUT, range) < 0)
            result = errno ? errno : EIO;
    });
    return result;
}

// Read a range back THROUGH THE BACKEND, not through the node: the question is what the
// zeroing left in the file the device serves, and the node's own page cache would answer
// it out of memory that the request never had to touch.
static bool backend_range_is_zero(fs::IFile* backend, uint64_t off, size_t len) {
    std::vector<char> buf(len, 0x7e);
    struct iovec iov{buf.data(), buf.size()};
    if (backend->preadv(&iov, 1, (off_t)off) != (ssize_t)len)
        return false;
    return iovector_view(&iov, 1).is_zero();
}

// The one zeroing range the cases below use. 4096 is inside every limit the device
// advertises -- max_write_zeroes_sectors is capped at 1 << 22 and basic.max_sectors at
// max_io_buf_bytes >> 9 -- so blkdev_issue_zeroout builds exactly one bio for it and the
// datasync counts below can be equalities rather than lower bounds. Aligned to any logical
// block size this suite configures, which blkdev_issue_zeroout requires.
static constexpr uint64_t ZERO_OFF = IO_OFF;
static constexpr size_t   ZERO_LEN = 4096;

// Forwards to the wrapped file and counts the three things an FUA dispatch can be told
// apart by. It is NOT the harness's test::CountingFile, which counts destructions for
// the ownership contract; this one counts syncs, and the two are named differently
// because both appear in this file.
//
// `writes` and `datasyncs` are what ublk's FUA path does now: pwritev, then fdatasync.
// `dsync_writes` is the prohibition half and must stay zero, because IFile::pwritev2 is
// not pure virtual and its base default drops `flags` -- a durability request sent that
// way reached only the backends that overrode it, and every other one discarded it
// while still reporting success.
class SyncCountingFile : public fs::IFile {
public:
    fs::IFile* const f;
    std::atomic<uint64_t> writes{0};
    std::atomic<uint64_t> datasyncs{0};
    std::atomic<uint64_t> dsync_writes{0};
    explicit SyncCountingFile(fs::IFile* file) : f(file) {}

    int close() override { return 0; }   // ownership stays with the fixture
    ssize_t read(void*, size_t) override { errno = ENOSYS; return -1; }
    ssize_t readv(const iovec*, int) override { errno = ENOSYS; return -1; }
    ssize_t write(const void*, size_t) override { errno = ENOSYS; return -1; }
    ssize_t writev(const iovec*, int) override { errno = ENOSYS; return -1; }
    fs::IFileSystem* filesystem() override { return nullptr; }
    ssize_t pread(void* buf, size_t count, off_t off) override { return f->pread(buf, count, off); }
    ssize_t preadv(const iovec* iov, int n, off_t off) override { return f->preadv(iov, n, off); }
    ssize_t pwrite(const void* buf, size_t count, off_t off) override { return f->pwrite(buf, count, off); }
    ssize_t pwritev(const iovec* iov, int n, off_t off) override {
        writes++;
        return f->pwritev(iov, n, off);
    }
    ssize_t pwritev2(const iovec* iov, int n, off_t off, int flags) override {
        if (flags & RWF_DSYNC)
            dsync_writes++;
        return f->pwritev2(iov, n, off, flags);
    }
    off_t lseek(off_t off, int whence) override { return f->lseek(off, whence); }
    int fsync() override { return f->fsync(); }
    int fdatasync() override {
        datasyncs++;
        return f->fdatasync();
    }
    int fchmod(mode_t m) override { return f->fchmod(m); }
    int fchown(uid_t u, gid_t g) override { return f->fchown(u, g); }
    int fstat(struct stat* st) override { return f->fstat(st); }
    int ftruncate(off_t len) override { return f->ftruncate(len); }
};

// A backend that hands back one byte other than the one it was given, at one
// offset. What it exists for: a consumer child's read-back comparison is the only
// thing standing between a device that returns wrong data and a suite that reports
// success, and every node these suites export returns right data -- so without a
// backend that does not, the comparison's own sensitivity is never exercised and
// CONS_VERIFY is an enumerator nothing asserts on.
//
// File-local, and one offset rather than all of them: the kernel reads a new device
// while it is scanning it, and corrupting those reads would change what the device
// looks like, which is not what is under test. UINT64_MAX is "corrupt nothing", so a
// case can bring the node up honest and turn the fault on once it is up.
class CorruptingFile : public test::RecordingFile {
public:
    explicit CorruptingFile(fs::IFile* f) : test::RecordingFile(f) {}
    uint64_t corrupt_at = UINT64_MAX;
    ssize_t preadv(const struct iovec* iov, int iovcnt, off_t offset) override {
        ssize_t r = test::RecordingFile::preadv(iov, iovcnt, offset);
        // Only the fragment that starts AT the offset, so a request the kernel
        // split on the way down is corrupted once and not once per fragment.
        if (r > 0 && iovcnt > 0 && (uint64_t)offset == corrupt_at)
            ((char*)iov[0].iov_base)[0] ^= 0xff;
        return r;
    }
};

// The construction-time half of this suite: what a caller can learn from a config
// and from a device that has been built but not started.
//
// Ungated, and that is the whole point of splitting it out. new_device() runs
// validate() -- pure by its own contract, no I/O and no kernel access -- and a
// constructor that only derives fields from the config, and start() rejects a null
// backend before it opens the control device. So none of this needs root or
// ublk_drv. Behind UblkTest's gate CI executed none of it: the runners there are
// unprivileged containers on a 5.10 node kernel, which predates ublk entirely, so
// the gate could never open no matter how the suite was written.
//
// The controller still gets SUITE_LOCKS rather than a writable stand-in. Nothing
// here opens it, and if a case ever starts to, a non-root run fails loudly instead
// of passing against a directory only some machines happen to permit. The one case
// below that does touch a lock directory -- the devlock primitive pin -- uses a
// scratch directory under /tmp for exactly that reason, and never SUITE_LOCKS.
class UblkConfigTest : public ::testing::Test {
public:
    UblkController* ctl = nullptr;

    void SetUp() override {
        ctl = new_ublk_controller(SUITE_LOCKS);
        ASSERT_NE(nullptr, ctl);
    }

    void TearDown() override {
        delete ctl;
        ctl = nullptr;
    }
};

// Whether list_orphans() reports `id` within 15s. On a kernel that quiesces a device
// only once the task that issued its FETCH commands -- the worker of the pool the
// device was served from -- has exited, and notices that within its monitor period of
// 5s, a test that detached a device ends that task (by destroying the pool, with the
// device object, see DeleteBeforePoolExit) and then waits here for the quiesce instead
// of assuming it. Elsewhere the quiesce is done by the time detach() returns, and
// the first poll answers.
static bool listed_as_orphan(UblkController* ctl, uint32_t id) {
    for (int i = 0; i < 30; i++) {
        for (auto& r : ctl->list_orphans())
            if (r.identity == std::to_string(id))
                return true;
        photon::thread_usleep(500'000);
    }
    return false;
}

// Deletes a device object at the end of the scope it is declared in, when `on` --
// declared right after the pool the device was served from, so that the object is
// always gone before that pool is (blk.h's pool contract), whichever way the scope is
// left. detach_reattach says when that is the shape a detached device must take.
struct DeleteBeforePoolExit {
    IBlkDevice*& dev;
    bool on;
    ~DeleteBeforePoolExit() {
        if (on && dev) {
            delete dev;
            dev = nullptr;
        }
    }
};

class UblkTest : public test::SkippableTest {
public:
    test::TestImage img;
    fs::IFile* file = nullptr;
    // The default lock dir, and the only route this fixture has to a device: every
    // new_device() and every list_orphans() below goes through it, which is the
    // point of the controller -- a recovery loop cannot scan one dir and claim in
    // another.
    UblkController* ctl = nullptr;

    void SetUp() override {
        if (geteuid() != 0)
            return report_skip("ublk test requires root");
        if (::access("/dev/ublk-control", F_OK) != 0) {
            ::system("modprobe ublk_drv 2>/dev/null");
            photon::thread_usleep(100 * 1000);
            if (::access("/dev/ublk-control", F_OK) != 0)
                return report_skip("ublk_drv module not available");
        }
        ctl = new_ublk_controller(SUITE_LOCKS);
        ASSERT_NE(nullptr, ctl);
        sweep_orphans();
        ASSERT_EQ(0, img.create(IMG_PATH, IMG_SIZE));
        file = img.file;
    }

    void TearDown() override {
        img.release();
        sweep_orphans();
        delete ctl;
        ctl = nullptr;
    }

    // How this kernel quiesces a DETACHED device, which decides what a case may do
    // with one. blk.h's pool contract is the other half: a device object may not
    // outlive its pool, because the shutdown() of a detached object re-attaches --
    // and serves -- first, on that pool.
    //    1   once the cdev closes (7.0 does): the device needs no pool, so its object
    //        simply stays alive, detached, for as long as a case needs the registration
    //    0   only once the task that issued its FETCH commands has exited (6.6: its
    //        monitor quiesces on PF_EXITING): the device is served from a pool of its
    //        own, the object is destroyed WITH that pool, and the pool's exit is what
    //        quiesces it
    //   -1   the probe itself failed. A start() or detach() that failed says nothing
    //        about the kernel, so a case that cannot tell the two apart fails here
    //        rather than skipping on an answer it never got.
    //
    // Probed once: a device served from a pool of its own is detached, and the orphan
    // list is polled while the pool -- and so the daemon task -- is still alive. The
    // pool's exit then quiesces the device on either kernel, so the probe leaves
    // nothing behind for the fixture's sweep.
    int quiesces_on_close() {
        static int cached = -1;
        if (cached >= 0)
            return cached;
        auto failed = [&](const char* what, int e) {
            quiesce_probe_failure = std::string(what) + " failed, errno " + std::to_string(e);
            return -1;
        };
        uint32_t id = UINT32_MAX;
        {
            test::TestPool pool(1);
            UblkController::Config cfg(make_info());
            cfg.pool = pool;
            cfg.mgmt_timeout = 100'000;
            auto dev = ctl->new_device(cfg);
            if (!dev)
                return failed("new_device()", errno);
            DEFER(delete dev);
            if (dev->start(file) < 0)
                return failed("start()", errno);
            const char* n = dev->get_device_node();
            if (!n || (id = node_dev_id(n)) == UINT32_MAX)
                return failed("the device has no node", 0);
            if (dev->detach(true) < 0)
                return failed("detach()", errno);
            if (listed_as_orphan(ctl, id))
                return cached = 1;
        }
        // An empty list can also mean the scan failed. Require a positive
        // observation after the daemon task exits before caching this result.
        if (!listed_as_orphan(ctl, id))
            return failed("orphan discovery after pool exit", 0);
        return cached = 0;
    }
    std::string quiesce_probe_failure;

    // quiesces_on_close() for a case that branches on it, with a failed probe recorded
    // as a failure of that case rather than read as an answer about the kernel.
    int quiesces_on_close_checked() {
        int q = quiesces_on_close();
        if (q < 0)
            ADD_FAILURE() << "the quiesce probe failed: " << quiesce_probe_failure;
        return q;
    }

    // remove leftovers from crashed runs. Two forms: QUIESCED orphans
    // (list_orphans), and DEAD residues (crashed mid-create) which the
    // orphan list deliberately excludes. For every /dev/ublkcN whose flock
    // exists and is free, start() with a dummy backend (a DEAD residue is
    // DEL'd and recreated, a QUIESCED one recovered), then shutdown(). A
    // missing lock file usually means a device that is not ours -- this
    // walks a kernel-enumerated namespace -- but it is not proof of that:
    // our own residue from the auto-assigned-id create has no lock file
    // between ADD_DEV and the claim, and neither loop here reaches it. A
    // held lock means a live server.
    //
    // Owns its controller rather than using ctl: a skipped SetUp returns
    // before ctl exists, and TearDown still runs.
    void sweep_orphans() {
        auto c = new_ublk_controller(SUITE_LOCKS);   // the same scope as ctl
        if (!c)
            return;
        DEFER(delete c);
        std::vector<uint32_t> ids;
        // QUIESCED orphans: recover with their recorded config (start()
        // validates size against the registration)
        for (auto& rec : c->list_orphans()) {
            auto id = (uint32_t)atoi(rec.identity.c_str());
            ids.push_back(id);
            auto f = lfs_open_dummy();
            UblkController::Config cfg(rec);   // dev_id falls back to the decimal identity
            auto d = c->new_device(cfg);
            if (!d) { delete f; continue; }
            if (d->start(f, true) == 0)
                d->shutdown();
            else
                delete f;
            delete d;
        }
        if (DIR* d = ::opendir("/dev")) {
            struct dirent* e;
            while ((e = readdir(d))) {
                if (strncmp(e->d_name, "ublkc", 5) != 0 || !isdigit(e->d_name[5]))
                    continue;
                uint32_t id = (uint32_t)atoi(e->d_name + 5);
                std::string lp = std::string(SUITE_LOCKS) + "/ublk-" + std::to_string(id) + ".lock";
                int fd = ::open(lp.c_str(), O_RDONLY);
                if (fd < 0)
                    continue;
                bool free = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
                if (free) ::flock(fd, LOCK_UN);
                ::close(fd);
                if (free && std::find(ids.begin(), ids.end(), id) == ids.end())
                    ids.push_back(id);
            }
            ::closedir(d);
        }
        for (uint32_t id : ids) {
            auto f = lfs_open_dummy();
            UblkController::Config cfg;
            cfg.info.identity = std::to_string(id);
            cfg.dev_id = id;
            cfg.info.size = 4 << 10;
            cfg.info.features = FEATURE_FLUSH;
            auto d = c->new_device(cfg);
            if (!d) { delete f; continue; }
            if (d->start(f, true) == 0)
                d->shutdown();
            else
                delete f;
            delete d;
        }
    }
    fs::IFile* lfs_open_dummy() {
        auto l = fs::new_localfs_adaptor();
        if (!l) return nullptr;
        auto f = l->open(IMG_PATH, O_RDWR | O_CREAT, 0644);
        delete l;
        return f;
    }

    // run blocking device IO off the photon vcpu, in a spawned consumer child;
    // harness.h's device_io is the authoritative statement of what it returns
    int device_io(const std::string& node, const std::vector<char>& wbuf,
                  bool verify_backend, uint64_t off = IO_OFF) {
        test::DeviceIoOpts o;
        o.backend = verify_backend ? file : nullptr;
        return test::device_io(node, wbuf.data(), wbuf.size(), off, o);
    }

    std::vector<char> pattern(uint8_t seed, size_t n = IO_LEN) { return test::pattern(seed, n); }

    // UPDATE_SIZE is a kernel command rather than a transport choice: a driver without
    // it masks UBLK_F_UPDATE_SIZE off ADD_DEV's reply, and info().resize_effect follows
    // that (see blk.h). The resize cases then have nothing of OURS to test.
    const char* resize_unavailable(IBlkDevice* d) {
        return d->get_info().resize_effect == BlkResizeEffect::Unsupported
                   ? "this kernel has no UPDATE_SIZE command, so resize() is Unsupported here"
                   : nullptr;
    }
};

// The capability half of BlkDevInfo: what lets a caller branch on behaviour instead of
// inferring it from which factory built the object. The axes are properties of the
// transport, so they are already correct on a constructed device.
TEST_F(UblkConfigTest, capabilities_descriptor) {
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    const BlkDevInfo& i = dev->get_info();

    // The registration survives detach() in QUIESCED and a later start() re-attaches
    // through START_USER_RECOVERY, so the backlog is kernel-side. start() compares the
    // registered size, sector shift and attrs against this config and refuses a mismatch
    // with EINVAL, which is what makes adoption Full rather than partial.
    EXPECT_EQ(BlkBacklog::KernelSide, i.backlog);
    EXPECT_EQ(BlkAdoption::Full, i.adoption);
    // shutdown() gates on TRY_STOP_DEV, which answers EBUSY for as long as an initiator
    // holds the node and then gives up with EBUSY after mgmt_timeout, leaving the
    // device alone -- shutdown_busy is the case that pins it. That DEL_DEV itself has no
    // liveness check is destroy_orphan()'s contract, a different operation, and citing
    // it here is what had this axis answering one level below the question blk.h asks.
    // This is the transport's best case: start() refines it to WaitsForAttached on a
    // kernel without TRY_STOP_DEV, which is what shutdown_busy reads before it holds a
    // node open.
    EXPECT_EQ(BlkShutdownRefusal::RefusesWhenAttached, i.shutdown_refusal);
    // UPDATE_SIZE goes through the control channel and a refusal there fails resize()
    EXPECT_EQ(BlkResizeEffect::NotifiedOrFailed, i.resize_effect);
    // The one transport where detach(false) really does skip the I/O wait: stop_serving
    // drains in_flight only when asked to flush, and queue teardown abandons rather than
    // waits. What is left is the QUIESCED poll, bounded by mgmt_timeout because it
    // waits on the kernel and not on a backend. Every other transport answers false.
    EXPECT_EQ(true, i.detach_no_wait);
    EXPECT_EQ(FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_WRITE_ZEROES, i.offered);
    EXPECT_EQ(0ull, i.negotiated);   // no registration yet
}

// `negotiated` is the one descriptor member start() has to fill in, so it is the half
// of the descriptor that does need the kernel -- and the half the ungated case above
// can only pin at its initial value.
TEST_F(UblkTest, capabilities_negotiated_is_filled_by_start) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);

    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    // Spelled out rather than derived from `features & offered`, which is how the
    // implementation computes it and would therefore agree with itself if it were wrong.
    EXPECT_EQ(FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_WRITE_ZEROES,
              dev->get_info().negotiated);
}

TEST_F(UblkConfigTest, config_validation) {
    // the pure geometry checks are construction-time now: no object at all
    UblkController::Config bad(make_info());
    bad.info.size = 0;
    errno = 0;
    EXPECT_EQ(nullptr, ctl->new_device(bad));
    EXPECT_EQ(EINVAL, errno);

    bad = UblkController::Config(make_info());
    bad.info.sector_size_shift = 8;
    errno = 0;
    EXPECT_EQ(nullptr, ctl->new_device(bad));
    EXPECT_EQ(EINVAL, errno);

    bad = UblkController::Config(make_info());
    bad.info.size = IMG_SIZE + 1;   // not sector-aligned
    errno = 0;
    EXPECT_EQ(nullptr, ctl->new_device(bad));
    EXPECT_EQ(EINVAL, errno);

    // A null backend is start()'s to reject: it is not part of the config. The
    // rejection is the second statement of start(), ahead of the control device
    // being opened, so it needs no kernel -- and it leaves nothing behind, since
    // `backend` is only assigned once the argument is known good.
    UblkController::Config good(make_info());
    auto dev = ctl->new_device(good);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    errno = 0;
    EXPECT_EQ(-1, dev->start(nullptr));
    EXPECT_EQ(EINVAL, errno);
}

// The serving loop speaks only the plain ublk data plane: FETCH hands the kernel a
// buffer address and COMMIT carries the result. The flags below negotiate a different
// protocol it does not implement, so each must be refused at construction, before
// ADD_DEV, so that no object exists to strand anything -- and refused again on an
// adoption, which the second half of this case cannot reach (see below). What each one
// breaks:
//   NEED_GET_DATA  a WRITE's FETCH completes with a positive result tag_loop reads as
//                  fatal: it exits, stranding the request and burning the tag.
//   USER_COPY      data moves by pread/pwrite on the cdev, with a zero FETCH address the
//                  loop never sends.
//   BATCH_IO       the driver installs a different char-device fops whose uring_cmd
//                  answers anything but REGISTER/UNREGISTER_IO_BUF with -EOPNOTSUPP, and
//                  the UAPI states that FETCH_REQ and COMMIT_AND_FETCH_REQ -- the whole
//                  of tag_loop -- are not supported under it. ADD_DEV accepts the bit, so
//                  without this refusal the result is a registered device that serves
//                  nothing.
//   AUTO_BUF_REG   the uring_cmd's sqe->addr is read as a ublk_auto_buf_reg instead of a
//                  buffer address, and the driver fails both FETCH and COMMIT unless the
//                  ring carries a matching sparse buffer table.
//   ZONED          adds REPORT_ZONES and ZONE_APPEND, which serve_req's switch has no case
//                  for: they fall through to its -EOPNOTSUPP.
//   SHMEM_ZC       a request matching a registered shmem buffer arrives with
//                  UBLK_IO_F_SHMEM_ZC and an addr encoding a buffer index rather than an
//                  address, which nothing here decodes.
// The values are from <linux/ublk_cmd.h>; this TU cannot see ublk.cpp's private copy of
// the UAPI.
//
// The ADOPTION half -- attach_existing()'s check of the negotiated flags -- is honestly
// untestable from here and deliberately has no case: validate() now refuses to create such
// a registration, so reaching that check would need a raw UBLK_U_CMD_ADD_DEV issued behind
// the validator's back, which no public API in this suite can do. It is guarded by the same
// constant, and the constant is what this case pins.
TEST_F(UblkConfigTest, unimplemented_data_plane_flags_are_refused) {
    constexpr uint64_t NEED_GET_DATA  = 1ULL << 2;
    constexpr uint64_t USER_COPY      = 1ULL << 7;
    constexpr uint64_t ZONED          = 1ULL << 8;
    constexpr uint64_t AUTO_BUF_REG   = 1ULL << 11;
    constexpr uint64_t BATCH_IO       = 1ULL << 15;
    constexpr uint64_t SHMEM_ZC       = 1ULL << 19;
    // INTEGRITY (1 << 16) is absent from this list on purpose and is covered twice over:
    // it requires USER_COPY, which is refused, and the driver itself rejects it without
    // USER_COPY (ublk_ctrl_add_dev() in drivers/block/ublk_drv.c, Linux v7.2.3), so there
    // is no registration carrying it that this transport could be asked to serve.
    const uint64_t refused[] = {
        NEED_GET_DATA, USER_COPY, ZONED, AUTO_BUF_REG, BATCH_IO, SHMEM_ZC,
        NEED_GET_DATA | USER_COPY,
        BATCH_IO | ZONED,                       // more than one at a time
        USER_COPY | (1ULL << 16),               // INTEGRITY, via the USER_COPY it requires
    };
    for (uint64_t f : refused) {
        UblkController::Config bad(make_info());
        bad.flags = f;
        errno = 0;
        EXPECT_EQ(nullptr, ctl->new_device(bad)) << "flags=" << f;
        EXPECT_EQ(EINVAL, errno) << "flags=" << f;
    }
    // control: a config that asks for no exotic data plane still constructs, so the
    // refusals above key on the flags and are not a blanket reject.
    UblkController::Config good(make_info());
    good.flags = 0;
    auto dev = ctl->new_device(good);
    EXPECT_NE(nullptr, dev);
    delete dev;

    // And the control-plane bits stay ACCEPTED, which is the other half of a blacklist and
    // the one a whitelist would get wrong: none of these changes what a FETCH/COMMIT pair
    // means, so refusing them would only make a kernel feature this daemon has no opinion
    // about unusable through cfg.flags. BUF_REG_OFF_DAEMON is the pointed case -- it only
    // widens who may issue REGISTER_IO_BUF, a command this daemon never issues, and the
    // driver force-sets it in the negotiated flags of EVERY device it creates -- the same
    // ublk_ctrl_add_dev(), Linux v7.2.3 -- so putting it in the mask would refuse every
    // adoption on such a kernel rather than every unservable one. Whether the kernel
    // accepts a given COMBINATION of these is ADD_DEV's business, not validate()'s.
    constexpr uint64_t UNPRIVILEGED_DEV      = 1ULL << 5;
    constexpr uint64_t USER_RECOVERY         = 1ULL << 3;
    constexpr uint64_t USER_RECOVERY_REISSUE = 1ULL << 4;
    constexpr uint64_t USER_RECOVERY_FAIL_IO = 1ULL << 9;
    constexpr uint64_t UPDATE_SIZE           = 1ULL << 10;
    constexpr uint64_t QUIESCE               = 1ULL << 12;
    constexpr uint64_t PER_IO_DAEMON         = 1ULL << 13;
    constexpr uint64_t BUF_REG_OFF_DAEMON    = 1ULL << 14;
    constexpr uint64_t SAFE_STOP_DEV         = 1ULL << 17;
    constexpr uint64_t NO_AUTO_PART_SCAN     = 1ULL << 18;
    const uint64_t accepted[] = {
        UNPRIVILEGED_DEV, USER_RECOVERY, USER_RECOVERY_REISSUE, USER_RECOVERY_FAIL_IO,
        UPDATE_SIZE, QUIESCE, PER_IO_DAEMON, BUF_REG_OFF_DAEMON, SAFE_STOP_DEV,
        NO_AUTO_PART_SCAN,
        USER_RECOVERY | USER_RECOVERY_REISSUE | UPDATE_SIZE | QUIESCE | BUF_REG_OFF_DAEMON,
    };
    for (uint64_t f : accepted) {
        UblkController::Config ok(make_info());
        ok.flags = f;
        errno = 0;
        auto d = ctl->new_device(ok);
        EXPECT_NE(nullptr, d) << "a control-plane flag was refused: flags=" << f
                              << " errno=" << errno;
        delete d;
    }
}

// The descriptor-ring mapping geometry, table-tested over page sizes this host does not
// have. Every assertion below is transcribed from the driver, which is the authority on
// both numbers and the reason neither may be written with a 4096 in it. Read out of
// Linux v7.2.3; all four functions named are in drivers/block/ublk_drv.c:
//   length   round_up(depth * sizeof(ublksrv_io_desc), PAGE_SIZE), which is what
//            __ublk_queue_cmd_buf_size() computes and what ublk_ch_mmap() requires the
//            mapping's length to EQUAL -- not a multiple of, not at least.
//   offset   qid * round_up(UBLK_MAX_QUEUE_DEPTH * sizeof(desc), PAGE_SIZE), because
//            ublk_ch_mmap() recovers q_id by DIVIDING the offset by
//            ublk_max_cmd_buf_size(), UBLKSRV_CMD_BUF_OFFSET being 0, and that stride is
//            __ublk_queue_cmd_buf_size(UBLK_MAX_QUEUE_DEPTH).
//   alignment  mmap(2) itself rejects an offset that is not a multiple of the page, which
//            is where a 64 KiB host used to fail before the driver was ever reached:
//            4096 * 24 = 98304 = 2^15 * 3 is page-aligned at 4 KiB and at 16 KiB and not
//            at 64 KiB.
// sizeof(ublksrv_io_desc) is 24 -- static_asserted against the UAPI copy in ublk.cpp -- and
// UBLK_MAX_QUEUE_DEPTH is 4096; both are restated here because this TU cannot see that
// copy, and restated as literals so a change to either breaks this case loudly instead of
// silently agreeing with the implementation.
//
// Ungated: pure arithmetic on injected arguments, so it runs wherever this binary builds
// and is the one case of this round that CI can witness. At the commit before the fix it is
// red on every host, as an undefined symbol -- the function did not exist and the arithmetic
// sat inline in queue_setup with a 4096 in it, which no CI host could have shown up because
// every one of them has a 4 KiB page.
TEST_F(UblkConfigTest, cmd_buf_geometry_follows_the_host_page_size) {
    constexpr size_t DESC = 24;        // sizeof(ublksrv_io_desc)
    constexpr size_t MAXD = 4096;      // UBLK_MAX_QUEUE_DEPTH
    const size_t pages[] = {4096, 16384, 65536};
    const struct { uint16_t depth; uint16_t qid; } rows[] = {
        {128, 0}, {128, 1}, {128, 2}, {128, 63},   // the default depth, and the queue ids
                                                   // a multiqueue config actually uses
        {1, 1},                                    // the shortest ring: still one page
        {170, 3},                                  // 170 * 24 = 4080, inside one page
        {171, 3},                                  // 171 * 24 = 4104, past it
        {(uint16_t)MAXD, 1},                       // the deepest ring the ABI allows
    };
    for (size_t page : pages) {
        // the driver's own stride, computed independently of the implementation
        const size_t stride = (MAXD * DESC + page - 1) / page * page;
        for (auto& r : rows) {
            size_t sz = 0;
            off_t off = -1;
            ublk_cmd_buf_geometry(r.depth, r.qid, page, &sz, &off);
            const size_t want_sz = ((size_t)r.depth * DESC + page - 1) / page * page;
            EXPECT_EQ(want_sz, sz) << "page=" << page << " depth=" << r.depth << " qid=" << r.qid;
            EXPECT_EQ(0ul, (unsigned long)(off % (off_t)page))
                << "page=" << page << " qid=" << r.qid << ": mmap would reject this offset";
            EXPECT_EQ((off_t)r.qid, (off_t)(off / (off_t)stride))
                << "page=" << page << " qid=" << r.qid
                << ": ublk_ch_mmap would recover a different queue id and map its descriptors";
        }
    }
}

// The asymmetry destroy_orphan()'s absent-registration branch is ordered around, pinned on
// its own. devlock_free() is a three-valued PROBE (-1 absent / 0 held / 1 free) that creates
// nothing; devlock_acquire() is a two-valued CLAIM whose own open(O_CREAT) collapses
// "absent" into success, and whose O_RDWR refuses a directory that the probe just called
// free. That is why the branch probes FIRST and then claims: classifying with the claim
// would plant a tombstone for a dev_id that was never a device, unlink it again and report
// success about nothing, where blk.h pins ENOENT for exactly that case -- while classifying
// with the probe alone leaves the whole window open, because a probe gives the flock back
// before it returns and so cannot authorise a removal.
//
// Ungated and rootless: a scratch directory under /tmp and no kernel state, so it runs
// wherever this binary builds. What it pins is the PRIMITIVE, not the interleaving the fix
// closes -- no harness primitive here can park a second process exactly between a starter's
// devlock_acquire and its ADD_DEV, so that half is fixed by argument and is cross-process by
// nature. This case is green before and after the change, by construction.
TEST_F(UblkConfigTest, devlock_probe_and_claim_disagree_on_a_directory_and_on_nothing) {
    static const char DIR[] = "/tmp/photon-blk-ublk-devlock";
    ::system(("rm -rf " + std::string(DIR)).c_str());
    DEFER(::system(("rm -rf " + std::string(DIR)).c_str()));
    ASSERT_EQ(0, ::mkdir(DIR, 0755));
    ScopeDir lock_dir(DIR);
    const std::string gone = std::string(DIR) + "/ublk-0.lock";
    const std::string dir  = std::string(DIR) + "/ublk-1.lock";

    // an ABSENT path: -1 from the probe, and a file the claim would create
    EXPECT_EQ(-1, devlock_free(lock_dir, "ublk-0.lock"));
    int fd = -1;
    ASSERT_EQ(0, devlock_acquire(lock_dir, "ublk-0.lock", &fd));
    EXPECT_LE(0, fd);
    devlock_release(fd);
    fd = -1;
    EXPECT_EQ(0, ::access(gone.c_str(), F_OK))
        << "the claim did not create the file the probe had just reported absent";
    // ... and now that it exists, the same probe reads it as free, which is the answer the
    // absent branch takes for "our own litter"
    EXPECT_EQ(1, devlock_free(lock_dir, "ublk-0.lock"));
    ASSERT_EQ(0, devlock_unlink(lock_dir, "ublk-0.lock"));
    EXPECT_EQ(-1, devlock_free(lock_dir, "ublk-0.lock"));

    // a DIRECTORY: free to the probe, EISDIR to the claim and to the unlink alike. So the
    // branch propagates the acquire's EISDIR rather than falling through to a removal that
    // was never going to happen -- the same errno it answered before the claim existed, one
    // step earlier and with no file created.
    ASSERT_EQ(0, ::mkdir(dir.c_str(), 0755));
    EXPECT_EQ(1, devlock_free(lock_dir, "ublk-1.lock")) << "a directory reads as free to the probe";
    errno = 0;
    EXPECT_EQ(-1, devlock_acquire(lock_dir, "ublk-1.lock", &fd));
    EXPECT_EQ(EISDIR, errno) << "the claim is what refuses a directory";
    EXPECT_EQ(-1, fd) << "a refused claim must not hand back a descriptor";
    errno = 0;
    EXPECT_EQ(-1, devlock_unlink(lock_dir, "ublk-1.lock"));
    EXPECT_EQ(EISDIR, errno);
}

// A ScopeDir pins the directory's INODE, not its name, and that is the point: a
// directory renamed underneath cannot redirect an operation. The cost is that a pin
// outlives the name -- a removed directory's inode lives on while a descriptor holds
// it, and a tombstone created through that descriptor would be one no scan by name
// ever finds. So open() compares the pin against the name on every call and re-pins
// when they have parted. Rootless: a scratch directory under /tmp, removed (empty,
// so it can be) and re-created between two opens; the second descriptor must be on
// the directory at the name now, not on the one the first open pinned. Without the
// comparison both descriptors are on the old inode and the first assertion reddens.
TEST_F(UblkConfigTest, scope_dir_repins_after_the_directory_is_replaced) {
    static const char DIR[] = "/tmp/photon-blk-ublk-scopedir";
    ::system(("rm -rf " + std::string(DIR)).c_str());
    DEFER(::system(("rm -rf " + std::string(DIR)).c_str()));
    ASSERT_EQ(0, ::mkdir(DIR, 0755));
    ScopeDir dir(DIR);
    int a = dir.open(true);
    ASSERT_GE(a, 0);
    DEFER(::close(a));
    struct stat before, after, by_name;
    ASSERT_EQ(0, ::fstat(a, &before));

    ASSERT_EQ(0, ::rmdir(DIR));        // an external wipe of the scope directory
    ASSERT_EQ(0, ::mkdir(DIR, 0755));  // and a new one under the same name
    int b = dir.open(false);
    ASSERT_GE(b, 0);
    DEFER(::close(b));
    ASSERT_EQ(0, ::fstat(b, &after));
    ASSERT_EQ(0, ::stat(DIR, &by_name));
    EXPECT_TRUE(before.st_ino != after.st_ino) << "the second open went through the stale pin";
    EXPECT_TRUE(after.st_dev == by_name.st_dev && after.st_ino == by_name.st_ino)
        << "the second open is not on the directory at the name";

    // the two `create` answers on a directory that is gone: a scan gets -1/ENOENT and
    // creates nothing, a claim makes the directory
    ASSERT_EQ(0, ::rmdir(DIR));
    errno = 0;
    EXPECT_EQ(-1, dir.open(false));
    EXPECT_EQ(ENOENT, errno);
    EXPECT_NE(0, ::access(DIR, F_OK)) << "a scan created the scope directory";
    int c = dir.open(true);
    ASSERT_GE(c, 0);
    ::close(c);
    EXPECT_EQ(0, ::access(DIR, F_OK)) << "a claim did not create the scope directory";
}

// Reaching a KNOWN name in the scope directory must not need read permission on
// the directory. An owner may make it write+search only (0300), and the path-based
// code reached <dir>/<name> there with exactly those bits; a pin opened O_RDONLY
// refuses that directory outright (EACCES), turning every claim in it into a
// failure. So the pin asks for no more than the name, and the probe below still
// opens the tombstone FILE, which is ours and 0600. Meaningful only as a non-root
// user -- root bypasses the mode bits -- which is how this suite runs; the
// chmod would otherwise be a no-op and the case pass without proving anything.
TEST_F(UblkConfigTest, scope_dir_reaches_a_known_name_without_read_permission) {
    static const char DIR[] = "/tmp/photon-blk-ublk-scopedir-0300";
    ::system(("rm -rf " + std::string(DIR)).c_str());
    DEFER(::system(("rm -rf " + std::string(DIR)).c_str()));
    ASSERT_EQ(0, ::mkdir(DIR, 0755));
    ASSERT_EQ(0, ::chmod(DIR, 0300));
    ScopeDir lock_dir(DIR);
    int fd = -1;
    ASSERT_EQ(0, devlock_acquire(lock_dir, "ublk-0.lock", &fd)) << "errno=" << errno;
    EXPECT_GE(fd, 0);
    DEFER(devlock_release(fd));
    EXPECT_EQ(0, devlock_free(lock_dir, "ublk-0.lock")) << "a held tombstone did not read as held";
    EXPECT_EQ(0, devlock_unlink(lock_dir, "ublk-0.lock"));
    EXPECT_EQ(-1, devlock_free(lock_dir, "ublk-0.lock")) << "the unlinked tombstone is still visible";
}

TEST_F(UblkTest, a_second_start_on_the_same_object_is_ealready) {
    if (skip_reason) return;
    UblkController::Config good(make_info());
    auto dev = ctl->new_device(good);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);

    ASSERT_EQ(0, dev->start(file));
    errno = 0;
    EXPECT_EQ(-1, dev->start(file));
    EXPECT_EQ(EALREADY, errno);
    ASSERT_EQ(0, dev->shutdown());
}

// blk.h's start() contract, the half test::CountingFile exists to witness: an OWNED
// backend is deleted on shutdown, not only by the destructor. Both shutdowns must
// succeed for the release to be owed -- ublk's propagates a DEL_DEV failure, and a
// registration that survives is one this server can re-serve, so it keeps its backend.
TEST_F(UblkTest, shutdown_releases_a_backend_it_owns) {
    if (skip_reason) return;
    // Served from a pool of its own: the detach() below leaves the registration
    // quiesced only once the daemon task exits, which is the pool's worker (see
    // listed_as_orphan()); the pool's exit at the end of the test ends it before
    // the fixture sweeps.
    test::TestPool pool(1);
    UblkController::Config cfg(make_info());
    cfg.pool = pool;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);

    std::atomic<int> destroyed{0};
    ASSERT_EQ(0, dev->start(new test::CountingFile(file, &destroyed), /*ownership=*/true));
    EXPECT_EQ(0, destroyed.load());
    ASSERT_EQ(0, dev->shutdown());
    EXPECT_EQ(1, destroyed.load());

    // Usable again, which is the transition the leak hid behind: a second start()
    // registers a second device and serves a second backend, instead of overwriting
    // a pointer to a live one.
    ASSERT_EQ(0, dev->start(new test::CountingFile(file, &destroyed), true));
    EXPECT_EQ(1, destroyed.load());
    ASSERT_EQ(0, dev->shutdown());
    EXPECT_EQ(2, destroyed.load());

    // An UNOWNED backend stays the caller's to delete.
    fs::IFile* mine = new test::CountingFile(file, &destroyed);
    ASSERT_EQ(0, dev->start(mine));
    ASSERT_EQ(0, dev->shutdown());
    EXPECT_EQ(2, destroyed.load());
    delete mine;
    EXPECT_EQ(3, destroyed.load());

    // detach() is the other way back into start(), and it is the leg that still
    // leaked after shutdown()->start() was fixed. detach keeps the registration on
    // purpose, and it cannot release the backend either: it doubles as the rollback
    // path of a failed start, where the caller owns it. So start() is the only place
    // that can release what an earlier session owned -- and both halves below are
    // load-bearing, because releasing in detach() instead would pass the second and
    // break the first.
    ASSERT_EQ(0, dev->start(new test::CountingFile(file, &destroyed), true));
    EXPECT_EQ(3, destroyed.load());
    ASSERT_EQ(0, dev->detach(false));
    EXPECT_EQ(3, destroyed.load()) << "detach released a backend it is meant to keep";
    ASSERT_EQ(0, dev->start(new test::CountingFile(file, &destroyed), true));
    EXPECT_EQ(4, destroyed.load()) << "start() overwrote the owned backend detach had kept";
    ASSERT_EQ(0, dev->shutdown());
    EXPECT_EQ(5, destroyed.load());
}

// The same-pointer half of that contract, which the case above cannot reach: it restarts
// with a FRESH CountingFile every time, so a start() that unconditionally released an owned
// backend looked correct to it. detach(true) deliberately retains backend AND own_backend,
// and blk.h releases an owned backend only at shutdown() or at destruction -- or back to the
// caller on a FAILED start(). detach() is none of those, so start(A, true) -> detach(true)
// -> start(A, true) is a valid sequence in which the caller re-asserts ONE ownership rather
// than transferring a second one. Deleting A at that re-entry and storing the freed pointer
// back as owned left every later request using a dead object and made the next release
// delete it a second time. The counter is the only thing that tells the two apart.
//
// Note what the second start() does here, and it is the same as in the case above: cfg.dev_id
// is the auto-assign sentinel and cfg.info.identity is not a decimal dev_id, so the second
// start() ADD_DEVs a SECOND kernel device rather than adopting the detached one, which the
// fixture's TearDown sweep then removes. That does not weaken the case -- the backend
// ownership it asserts is entirely inside this object -- but it does mean one extra dev_id
// per run.
//
// The shape is test-vhost-user's repassing_an_owned_backend_after_detach_never_deletes_it_
// twice; ublk needs no node cleanup between the two starts, because a detached registration
// is not something a second start() has to clear out of the way.
//
// Gated, and CI never runs it: it needs root and ublk_drv.
TEST_F(UblkTest, repassing_an_owned_backend_after_detach_never_deletes_it_twice) {
    if (skip_reason) return;
    // Served from a pool of its own: the detach() below leaves the registration
    // quiesced only once the daemon task exits, which is the pool's worker (see
    // listed_as_orphan()); the pool's exit at the end of the test ends it before
    // the fixture sweeps.
    test::TestPool pool(1);
    UblkController::Config cfg(make_info());
    cfg.pool = pool;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);

    std::atomic<int> destroyed{0};
    auto* bk = new test::CountingFile(file, &destroyed);
    ASSERT_EQ(0, dev->start(bk, /*ownership=*/true));
    ASSERT_EQ(0, dev->detach(true));   // retains backend AND own_backend
    ASSERT_EQ(0, dev->start(bk, /*ownership=*/true));   // the SAME pointer again
    EXPECT_EQ(0, destroyed.load()) << "a re-passed backend was deleted on re-entry";
    // ... and what the retained pointer refers to is still a LIVE object rather than a freed
    // one, which is the half a counter alone cannot see: one real I/O through the node,
    // served through that backend and verified against the image behind it.
    EXPECT_EQ(0, device_io(node_of(dev), pattern(0x9d), /*verify_backend=*/true));
    EXPECT_EQ(0, dev->shutdown());
    EXPECT_EQ(1, destroyed.load()) << "the owned backend must die exactly once";
}

TEST_F(UblkTest, basic_io) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.queues = 2;
    cfg.queue_depth = 64;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());
    EXPECT_EQ(0, ::access(node.c_str(), F_OK));
    EXPECT_EQ(0, device_io(node, pattern(0x5a), /*verify_backend=*/true));
    // and a second range, crossing queues' tags
    EXPECT_EQ(0, device_io(node, pattern(0xa5), true, IMG_SIZE - IO_OFF - IO_LEN));
}

// Every other case here pins sector_size_shift = 9, where the ublk 512-byte wire ABI
// and the logical block size are the same number -- which is exactly why the shift bug
// this guards survived review. At 12 (4 KiB logical blocks) they differ 8x, and the
// ABI's nr_sectors / start_sector / dev_sectors are 512-byte counts that must NOT be
// scaled by the logical shift. Capacity and IO placement are the two observable halves,
// and mirror the reviewer's probe: a requested 64 MiB came back 8 MiB, and a 4 KiB
// write at 4 KiB landed as 32 KiB at 32 KiB.
TEST_F(UblkTest, sector_shift_12_places_io_and_reports_true_capacity) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.info.sector_size_shift = 12;   // 4 KiB logical block
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    // The kernel sets capacity from dev_sectors, a 512-byte count. Deriving it with
    // the logical shift instead reported 1/8 of IMG_SIZE.
    uint64_t cap = 0;
    test::run_off_vcpu([&] {
        int fd = ::open(node.c_str(), O_RDONLY);
        if (fd >= 0) { if (::ioctl(fd, BLKGETSIZE64, &cap) < 0) cap = 0; ::close(fd); }
    });
    EXPECT_EQ(IMG_SIZE, cap);

    // One logical block written at one logical block's offset must land at that byte
    // offset in the backend with that length. Scaling the ABI sectors by the logical
    // shift sent 4 KiB at 4 KiB to 32 KiB at 32 KiB instead, so the backend's copy at
    // 4 KiB stayed empty and the verify reads back a mismatch.
    EXPECT_EQ(0, device_io(node, pattern(0x5a, 4096), /*verify_backend=*/true, 4096));
}

// High-concurrency stress across MULTIPLE hardware queues: the kernel spreads
// the O_DIRECT threads over the queues, so this drives several per-queue
// cascading engines and their tag coroutines at once (basic_io only crosses
// tags inside one queue). Mixed block sizes exercise the iov/segment paths;
// the self-describing blocks attribute any misrouted or torn IO.
TEST_F(UblkTest, concurrent_stress) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    long cpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    cfg.queues = (uint32_t)std::min<long>(4, cpus > 0 ? cpus : 1);   // ublk: <= nr_cpus
    cfg.queue_depth = 128;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());

    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "ublk"));
}

TEST_F(UblkTest, read_only) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.read_only = true;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    // the kernel-level RO flag must be set (UBLK_ATTR_READ_ONLY)
    {
        std::string ro_path = "/sys/block/" + node.substr(5) + "/ro";
        char b[8] = {};
        int fd = ::open(ro_path.c_str(), O_RDONLY);
        ASSERT_GE(fd, 0);
        ASSERT_GT(::read(fd, b, sizeof(b) - 1), 0);
        ::close(fd);
        EXPECT_EQ('1', b[0]);
    }

    EXPECT_EQ(0, test::expect_write_rejected(node, 0, 4096));
}

TEST_F(UblkTest, discard_write_zeroes) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    int result = -1;
    test::run_off_vcpu([&] {
        auto wbuf = pattern(0x3c);
        int fd = ::open(node.c_str(), O_RDWR);
        if (fd < 0) { result = errno ? errno : EIO; return; }
        DEFER(::close(fd));
        if (::pwrite(fd, wbuf.data(), wbuf.size(), IO_OFF) != (ssize_t)wbuf.size()) {
            result = errno ? errno : EIO; return;
        }
        ::fsync(fd);
        uint64_t range[2] = {IO_OFF, wbuf.size()};
        if (::ioctl(fd, BLKDISCARD, range) < 0) { result = errno ? errno : EIO; return; }
        std::vector<char> rbuf(wbuf.size(), 0x7e);
        if (::pread(fd, rbuf.data(), rbuf.size(), IO_OFF) != (ssize_t)rbuf.size()) {
            result = errno ? errno : EIO; return;
        }
        static const std::vector<char> zeros(wbuf.size(), 0);
        if (memcmp(rbuf.data(), zeros.data(), rbuf.size())) { result = EILSEQ; return; }
        // write again, then BLKZEROOUT
        if (::pwrite(fd, wbuf.data(), wbuf.size(), IO_OFF) != (ssize_t)wbuf.size()) {
            result = errno ? errno : EIO; return;
        }
        ::fsync(fd);
        if (::ioctl(fd, BLKZEROOUT, range) < 0) { result = errno ? errno : EIO; return; }
        if (::pread(fd, rbuf.data(), rbuf.size(), IO_OFF) != (ssize_t)rbuf.size()) {
            result = errno ? errno : EIO; return;
        }
        result = memcmp(rbuf.data(), zeros.data(), rbuf.size()) ? EILSEQ : 0;
    });
    ASSERT_EQ(0, result);
    // the backend range must read back zero too (trim punched a hole /
    // zero_range wrote zeros)
    std::vector<char> bbuf(IO_LEN, 0x7e);
    struct iovec iov{bbuf.data(), bbuf.size()};
    ASSERT_EQ((ssize_t)IO_LEN, file->preadv(&iov, 1, IO_OFF));
    EXPECT_TRUE(iovector_view(&iov, 1).is_zero());
}

TEST_F(UblkTest, detach_reattach) {
    if (skip_reason) return;
    std::string node;
    uint32_t id;
    IBlkDevice* dev = nullptr;
    // The kernel decides the shape (quiesces_on_close()): where only the daemon task's
    // exit quiesces the device, it is served from a pool of its own and the object dies
    // with that pool -- the object may not outlive it (blk.h) -- and the pool's exit is
    // what makes the task go away without ending the process. Where the cdev's close
    // quiesces it, the device needs no pool and the object simply stays detached.
    const bool exit_only = quiesces_on_close_checked() == 0;
    DEFER(delete dev);
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev, exit_only};
        UblkController::Config cfg(make_info());
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg.mgmt_timeout = 1'000'000;   // the quiesce comes with the pool's exit, not before
        dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));
        node = node_of(dev);
        id = node_dev_id(node.c_str());
        ASSERT_NE(UINT32_MAX, id);
        ASSERT_EQ(0, device_io(node, pattern(0x11), true));

        // detach keeps the registration: the block node survives, quiesced
        ASSERT_EQ(0, dev->detach(true));
    }
    EXPECT_EQ(0, ::access(node.c_str(), F_OK));
    ASSERT_TRUE(listed_as_orphan(ctl, id));

    // re-attach by dev_id (the recovery identity). It travels in the CONFIG, not
    // in the object -- an object's identity is fixed at construction -- so this
    // is a fresh device built from the id we discovered.
    test::TestPool pool2(1);
    UblkController::Config cfg2(make_info());
    cfg2.dev_id = id;
    cfg2.pool = pool2;
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    ASSERT_EQ(0, dev2->start(file));
    DEFER(dev2->shutdown());
    EXPECT_EQ(node, node_of(dev2));
    std::vector<char> rbuf(IO_LEN);
    int rc = -1;
    test::run_off_vcpu([&] {
        int fd = ::open(node.c_str(), O_RDONLY);
        if (fd < 0) { rc = errno ? errno : EIO; return; }
        DEFER(::close(fd));
        rc = ::pread(fd, rbuf.data(), rbuf.size(), IO_OFF) == (ssize_t)rbuf.size() ? 0 : EIO;
    });
    ASSERT_EQ(0, rc);
    EXPECT_EQ(0, memcmp(pattern(0x11).data(), rbuf.data(), IO_LEN));
    // Once the new owner has removed the device, the original object finds it
    // gone (GET_DEV_INFO answers ENODEV): nothing is left to stop, and the
    // shutdown succeeds rather than reporting an error. Only where that object
    // still exists: on a kernel that quiesces only on the daemon task's exit it
    // died with its pool (above). A fresh object is no stand-in -- an object's
    // dev_id comes from its own start(), never from its config.
    ASSERT_EQ(0, dev2->shutdown());
    if (dev) {
        EXPECT_EQ(0, dev->shutdown());
    }
}

// BlkAdoption::Full is documented as checking the geometry AND the registered feature
// set. FEATURE_DISCARD and FEATURE_WRITE_ZEROES are not in basic.attrs -- they are an
// optional param type plus the two caps inside it -- so a drift in either direction used
// to pass the comparison while start() went on to publish cfg.info.negotiated from the
// REQUEST and the kernel queue kept the registration's limits. SET_PARAMS is refused once
// a device has been used, so an adoption cannot close that gap; blk.h's `negotiated`
// contract for ublk is that a refusal there fails start(), which is what this pins.
//
// Gated, and CI cannot run it: it needs root and ublk_drv.
TEST_F(UblkTest, adoption_refuses_a_feature_set_the_registration_does_not_have) {
    if (skip_reason) return;
    constexpr uint64_t F   = FEATURE_FLUSH;
    constexpr uint64_t D   = FEATURE_FLUSH | FEATURE_DISCARD;
    constexpr uint64_t DW  = FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_WRITE_ZEROES;
    constexpr uint64_t W   = FEATURE_FLUSH | FEATURE_WRITE_ZEROES;
    struct Row { uint64_t created, adopted; const char* what; };
    const Row rows[] = {
        {F,  DW, "ask for more than the registration has"},
        {DW, F,  "ask for less than the registration has"},
        {D,  W,  "swap one capability for another"},
    };
    const bool exit_only = quiesces_on_close_checked() == 0;
    for (const auto& row : rows) {
        std::string node;
        uint32_t id = UINT32_MAX;
        IBlkDevice* dev = nullptr;
        DEFER(delete dev);   // the device is gone by then: dev3's shutdown removed it
        {
            test::TestPool pool(1);
            DeleteBeforePoolExit with_pool{dev, exit_only};
            UblkController::Config cfg(make_info());
            cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
            cfg.mgmt_timeout = 1'000'000;
            cfg.info.features = row.created;
            dev = ctl->new_device(cfg);
            ASSERT_NE(nullptr, dev) << row.what;
            ASSERT_EQ(0, dev->start(file)) << row.what;
            node = node_of(dev);
            id = node_dev_id(node.c_str());
            ASSERT_NE(UINT32_MAX, id) << row.what;
            ASSERT_EQ(0, dev->detach(true)) << row.what;
        }
        ASSERT_TRUE(listed_as_orphan(ctl, id)) << row.what;

        // Non-vacuity, and on both sides of the comparison. The row's own premise first:
        // a row whose two sets were equal would make the refusal below prove nothing.
        ASSERT_NE(row.created, row.adopted) << row.what;
        // Then the registration's side, read back out of the kernel through the control
        // channel rather than off our own descriptor: the orphan record's features come
        // from the same GET_PARAMS reply the adoption validates against, so this shows
        // what the refusal is actually refusing.
        bool listed = false;
        for (auto& r : ctl->list_orphans()) {
            if (r.identity != std::to_string(id))
                continue;
            listed = true;
            EXPECT_EQ(row.created, r.features) << row.what;
        }
        ASSERT_TRUE(listed) << row.what;

        UblkController::Config cfg2(make_info());
        cfg2.info.features = row.adopted;
        cfg2.dev_id = id;
        auto dev2 = ctl->new_device(cfg2);
        ASSERT_NE(nullptr, dev2) << row.what;
        DEFER(delete dev2);
        errno = 0;
        EXPECT_EQ(-1, dev2->start(file)) << row.what;
        EXPECT_EQ(EINVAL, errno) << row.what;
        // the refused start() published nothing: a negotiated set is a claim about a
        // session, and there is no session
        EXPECT_EQ(0ull, dev2->get_info().negotiated) << row.what;

        // The refusal left the registration alone, so a config matching it still adopts.
        // This is also the leg that removes the device the row created, and the control
        // that the refusal above keys on the feature set and is not a blanket reject of
        // every adoption.
        UblkController::Config cfg3(make_info());
        cfg3.info.features = row.created;
        cfg3.dev_id = id;
        auto dev3 = ctl->new_device(cfg3);
        ASSERT_NE(nullptr, dev3) << row.what;
        DEFER(delete dev3);
        DEFER(dev3->shutdown());
        ASSERT_EQ(0, dev3->start(file)) << row.what;
        EXPECT_EQ(node, node_of(dev3)) << row.what;
    }
}

TEST_F(UblkTest, orphan_list) {
    if (skip_reason) return;
    std::string node;
    uint32_t id;
    IBlkDevice* dev = nullptr;
    DEFER(delete dev);   // after the adoption below: the device is gone by then
    const bool exit_only = quiesces_on_close_checked() == 0;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev, exit_only};
        UblkController::Config cfg(make_info());
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));
        node = node_of(dev);
        id = node_dev_id(node.c_str());
        ASSERT_NE(UINT32_MAX, id);
        ASSERT_EQ(0, device_io(node, pattern(0x22), true));
        ASSERT_EQ(0, dev->detach(true));
    }
    ASSERT_TRUE(listed_as_orphan(ctl, id));

    bool found = false;
    BlkDevInfo rec;
    for (auto& i : ctl->list_orphans()) {
        if (i.identity == std::to_string(id)) {
            found = true;
            rec = i;
        }
    }
    ASSERT_TRUE(found);
    EXPECT_EQ(IMG_SIZE, rec.size);
    EXPECT_EQ(9, (int)rec.sector_size_shift);
    EXPECT_EQ(FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_WRITE_ZEROES, rec.features);

    // recover via the orphan record alone (identity parses back to dev_id)
    UblkController::Config cfg2(rec);
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    ASSERT_EQ(0, dev2->start(file));
    EXPECT_EQ(node, node_of(dev2));
}

// Start a device and leave it quiesced with its flock free, which is what a
// daemon that died mid-life leaves behind, and hand back the dev_id.
//
// The device object is handed back too, except with `exit_only` (quiesces_on_close()
// == 0): where the kernel quiesces only once the daemon task has exited, the device is
// served from a pool of its own and the object is destroyed with that pool -- an
// object may not outlive its pool (blk.h), since its shutdown() re-attaches on it --
// and the pool's exit is what quiesces the device. Where the object does come back,
// its destructor re-claims the flock, so it will RE-CREATE the tombstone file on the
// way out. Every assertion about a tombstone being gone therefore has to be made
// before that runs, and a stale lock file is what residue() already expects rather
// than residue -- devlock_release() never unlinks.
static std::string detach_into_orphan(UblkController* ctl, fs::IFile* file,
                                      const BlkDevInfo& info, IBlkDevice** dev_out,
                                      bool exit_only) {
    *dev_out = nullptr;
    IBlkDevice* dev = nullptr;
    uint32_t id = UINT32_MAX;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev, exit_only};
        UblkController::Config cfg(info);
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg.mgmt_timeout = 1'000'000;
        dev = ctl->new_device(cfg);
        if (!dev)
            return "";
        if (dev->start(file) < 0) {
            delete dev;
            dev = nullptr;   // with_pool still holds it by reference
            return "";
        }
        {
            const char* n = dev->get_device_node();
            std::string node = n ? n : "";
            id = node.empty() ? UINT32_MAX : node_dev_id(node.c_str());
        }
        if (id == UINT32_MAX || dev->detach(true) < 0) {
            dev->shutdown();
            delete dev;
            dev = nullptr;
            return "";
        }
    }
    if (!listed_as_orphan(ctl, id)) {
        if (dev) {
            dev->shutdown();
            delete dev;
        }
        return "";
    }
    *dev_out = dev;
    return std::to_string(id);
}

TEST_F(UblkTest, destroy_orphan_removes_a_dead_registration) {
    if (skip_reason) return;
    IBlkDevice* dev = nullptr;
    std::string id = detach_into_orphan(ctl, file, make_info(), &dev,
                                        quiesces_on_close_checked() == 0);
    ASSERT_FALSE(id.empty()) << "could not fabricate an orphan";
    DEFER(delete dev);   // null where the object died with its pool: see detach_into_orphan
    std::string cn = "/dev/ublkc" + id;
    std::string bn = "/dev/ublkb" + id;
    std::string lp = std::string(SUITE_LOCKS) + "/ublk-" + id + ".lock";

    // BEFORE, read independently of our own state
    ASSERT_EQ(0, ::access(cn.c_str(), F_OK));
    ASSERT_EQ(0, ::access(lp.c_str(), F_OK));
    BlkDevInfo rec;
    bool found = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == id) { rec = i; found = true; }
    ASSERT_TRUE(found) << "the quiesced device was not reported as an orphan";
    EXPECT_EQ(IMG_SIZE, rec.size);

    // Descriptor count taken here, once the scan above has finished with its own
    // control channel, and read again the moment destroy_orphan() returns -- so the
    // pair brackets exactly the descriptors that call takes: the claim it opens, and
    // the control channel it inits and finis. Neither may outlive it.
    int fds_before = fd_count();
    ASSERT_LT(0, fds_before);

    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    int destroyed = (rc == 0) ? 1 : 0;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_EQ(1, destroyed) << "nothing was destroyed";
    EXPECT_EQ(fds_before, fd_count())
        << "destroy_orphan kept a descriptor: the claim it took, or the control channel it opened";

    // AFTER. Three separate observations, because the scan's gate is the kernel
    // registration: once /dev/ublkcN is gone readdir never yields it again,
    // whatever the tombstone does. So "the list no longer reports it" cannot
    // witness a leaked tombstone, and the tombstone is asserted on its own --
    // before the device's destructor re-creates it (see detach_into_orphan).
    EXPECT_NE(0, ::access(cn.c_str(), F_OK)) << "the kernel registration survived";
    EXPECT_NE(0, ::access(bn.c_str(), F_OK)) << "the block node survived";
    EXPECT_NE(0, ::access(lp.c_str(), F_OK)) << "the tombstone survived";
    for (auto& i : ctl->list_orphans())
        EXPECT_NE(id, i.identity);
}

TEST_F(UblkTest, destroy_orphan_refuses_a_live_device) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);
    uint32_t id = node_dev_id(node.c_str());
    ASSERT_NE(UINT32_MAX, id);
    std::string sid = std::to_string(id);
    std::string cn = "/dev/ublkc" + sid;

    // live, so a server holds the flock and the scan does not report it
    for (auto& i : ctl->list_orphans())
        EXPECT_NE(sid, i.identity);

    // A record from an earlier scan can predate this server taking over.
    BlkDevInfo stale;
    stale.identity = sid;
    stale.size = IMG_SIZE;
    stale.sector_size_shift = 9;
    errno = 0;
    int rc = ctl->destroy_orphan(stale);
    int e = errno;
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(EBUSY, e) << "a live device must be refused, not destroyed";

    // Exercise the state check independently of the flock. Give the
    // controller a free claim while the kernel still reports our device LIVE.
    char dir[] = "/tmp/photon-ublk-claim-XXXXXX";
    ASSERT_NE(nullptr, ::mkdtemp(dir));
    DEFER(::rmdir(dir));
    auto other = new_ublk_controller(dir);
    ASSERT_NE(nullptr, other);
    DEFER(delete other);
    std::string claim = std::string(dir) + "/ublk-" + sid + ".lock";
    DEFER(::unlink(claim.c_str()));
    errno = 0;
    EXPECT_EQ(-1, other->destroy_orphan(stale));
    EXPECT_EQ(EBUSY, errno);
    EXPECT_EQ(0, ::access(claim.c_str(), F_OK));

    // nothing was torn down, and the proof is that it still works: one real I/O
    // through the node, verified against the backend image
    EXPECT_EQ(0, ::access(cn.c_str(), F_OK)) << "a live device's registration was destroyed";
    EXPECT_EQ(0, device_io(node, pattern(0x44), true));
    for (auto& i : ctl->list_orphans())
        EXPECT_NE(sid, i.identity);
}

TEST_F(UblkTest, destroy_orphan_validates_the_identity) {
    if (skip_reason) return;
    IBlkDevice* dev = nullptr;
    std::string id = detach_into_orphan(ctl, file, make_info(), &dev,
                                        quiesces_on_close_checked() == 0);
    ASSERT_FALSE(id.empty()) << "could not fabricate an orphan";
    DEFER(delete dev);
    std::string cn = "/dev/ublkc" + id;
    ASSERT_EQ(0, ::access(cn.c_str(), F_OK));

    // The victim: what each spelling below would name if it were parsed
    // permissively. Measured rather than assumed -- the numeric parse this call
    // uses is strtoul-based, and strtoul skips leading white space and accepts an
    // optional sign, so " 7" and "+7" both parse to 7. atoi(), which list_orphans()
    // can afford because it reads a kernel-enumerated dirent it has already
    // checked with isdigit(), turns "garbage" into 0 -- a valid dev_id.
    //
    // Owned strings, not c_str() of temporaries: two of these are built from the
    // dev_id this case fabricated, so they have to outlive the initializer.
    const std::vector<std::pair<std::string, const char*>> bad = {
        {"+" + id, "a leading sign parses to the device it spells"},
        {"  " + id, "leading white space parses to the device it spells"},
        {"garbage", "atoi() would make this dev 0, somebody else's device"},
        {"4294967295", "Config::dev_id's auto-assign sentinel, not a device"},
        {"4294967296", "one past what fits in the 32-bit dev_id"},
        {"", "nothing to name"},
    };
    int refused = 0;
    for (auto& b : bad) {
        BlkDevInfo d;
        d.identity = b.first;
        d.size = IMG_SIZE;
        d.sector_size_shift = 9;
        errno = 0;
        int rc = ctl->destroy_orphan(d);
        int e = errno;
        EXPECT_EQ(-1, rc) << "identity [" << b.first << "]: " << b.second;
        EXPECT_EQ(EINVAL, e) << "identity [" << b.first << "]: " << b.second;
        if (rc == -1 && e == EINVAL)
            refused++;
    }
    EXPECT_EQ((int)bad.size(), refused) << "not every unusable identity was refused";
    // and the device they all would have named is untouched
    EXPECT_EQ(0, ::access(cn.c_str(), F_OK)) << "a rejected identity destroyed the device it parsed to";
    bool still = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == id) still = true;
    EXPECT_TRUE(still) << "the orphan stopped being reported after a refused destroy";

    // The correct spelling of the same dev_id still works, so the rejections above
    // are about the spellings and not about the device having become undestroyable.
    BlkDevInfo good;
    good.identity = id;
    good.size = IMG_SIZE;
    good.sector_size_shift = 9;
    errno = 0;
    int rc = ctl->destroy_orphan(good);
    int e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_NE(0, ::access(cn.c_str(), F_OK));
}

TEST_F(UblkTest, destroy_orphan_refuses_a_directory_tombstone) {
    if (skip_reason) return;
    IBlkDevice* dev = nullptr;
    std::string id = detach_into_orphan(ctl, file, make_info(), &dev,
                                        quiesces_on_close_checked() == 0);
    ASSERT_FALSE(id.empty()) << "could not fabricate an orphan";
    DEFER(delete dev);
    std::string cn = "/dev/ublkc" + id;
    std::string lp = std::string(SUITE_LOCKS) + "/ublk-" + id + ".lock";

    // A DIRECTORY where the tombstone should be. devlock_free() opens O_RDONLY and
    // flocks, and both succeed on a directory fd, so the scan still reads this
    // entry as free and reports it; it is devlock_acquire()'s O_CREAT|O_RDWR that
    // refuses one. That asymmetry is what makes the entry listed but unadoptable,
    // and both halves are measured below rather than assumed.
    ASSERT_EQ(0, ::unlink(lp.c_str()));
    ASSERT_EQ(0, ::mkdir(lp.c_str(), 0755));
    DEFER(::rmdir(lp.c_str()));

    BlkDevInfo rec;
    bool found = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == id) { rec = i; found = true; }
    ASSERT_TRUE(found) << "a directory tombstone should still read as free to the scan";

    // adoption cannot proceed, at the very open devlock_acquire() performs
    errno = 0;
    int fd = ::open(lp.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    int oe = errno;
    EXPECT_EQ(-1, fd) << "the tombstone path was claimable after all";
    EXPECT_EQ(EISDIR, oe);
    if (fd >= 0) ::close(fd);

    // Here destroy_orphan() refuses too, and removes NOTHING -- which is not the
    // same as tcmu, and the difference is forced rather than chosen: on ublk the
    // claim IS the liveness gate (DEL_DEV is unconditional), so a tombstone that
    // cannot be opened means liveness cannot be established, and the only safe
    // answer is to touch nothing. The registration stays, so the scan keeps
    // reporting it and the operator keeps seeing the same EISDIR until they clear
    // the directory themselves.
    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(EISDIR, e) << "a directory tombstone is operator state: report it, do not delete it";
    EXPECT_EQ(0, ::access(cn.c_str(), F_OK)) << "the registration was removed without the liveness gate";
    EXPECT_EQ(0, ::access(lp.c_str(), F_OK)) << "the directory was deleted on the operator's behalf";
    bool still = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == id) still = true;
    EXPECT_TRUE(still) << "a refused destroy should leave the orphan reportable";

    // Once the operator clears it, the same call succeeds and takes both halves.
    ASSERT_EQ(0, ::rmdir(lp.c_str()));
    errno = 0;
    rc = ctl->destroy_orphan(rec);
    e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_NE(0, ::access(cn.c_str(), F_OK));
    EXPECT_NE(0, ::access(lp.c_str(), F_OK));
}

// The two answers devlock_free() gives when the kernel has NO registration for the
// dev_id, and why they are not the same answer. A tombstone nobody holds is our own
// litter and goes with the device it outlived. One a LIVE SERVER holds is not this
// call's to take even though there is nothing in the kernel for it to stand for:
// that server is between claiming the name and ADD_DEV, and unlinking the file would
// leave the device it then creates with no tombstone -- which list_orphans() skips,
// so it would stop being reported by every later scan.
//
// The dev_id is one no ublk device can have been given, so this is about the
// tombstone alone and cannot collide with a real registration.
TEST_F(UblkTest, destroy_orphan_leaves_a_claimed_tombstone_alone) {
    if (skip_reason) return;
    const std::string sid = "4000000000";
    std::string cn = "/dev/ublkc" + sid;
    std::string lp = std::string(SUITE_LOCKS) + "/ublk-" + sid + ".lock";
    ASSERT_NE(0, ::access(cn.c_str(), F_OK)) << "this dev_id unexpectedly exists";

    BlkDevInfo rec;
    rec.identity = sid;
    rec.size = IMG_SIZE;
    rec.sector_size_shift = 9;

    // Claim it from this process: that is what makes it a live server's rather than
    // litter. A process that dies drops its flock, so "held" always means live.
    int fd = ::open(lp.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    ASSERT_GE(fd, 0);
    DEFER({ if (fd >= 0) ::close(fd); ::unlink(lp.c_str()); });
    ASSERT_EQ(0, ::flock(fd, LOCK_EX | LOCK_NB));

    errno = 0;
    EXPECT_EQ(-1, ctl->destroy_orphan(rec));
    EXPECT_EQ(EBUSY, errno) << "a tombstone a live server holds is not this call's to remove";
    EXPECT_EQ(0, ::access(lp.c_str(), F_OK)) << "the claimed tombstone was deleted";

    // Let go, and the same call takes the identical file away as litter and reports
    // success -- so the refusal above was about the claim and not about the dev_id.
    ::flock(fd, LOCK_UN);
    ::close(fd);
    fd = -1;
    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_NE(0, ::access(lp.c_str(), F_OK)) << "a tombstone outliving its device survived";
}

// blk.h's claim about ublk's list_orphans(), pinned end to end: identity ->
// Config(record) -> new_device() -> start(backend) is the COMPLETE recovery recipe here, and
// the reason it can be is that this listing reads the registered UBLK_ATTR_READ_ONLY back
// into BlkDevInfo::read_only. ublk grades its adoption Full, so validate_params() compares
// want_attrs() -- which ORs that bit in from cfg.read_only -- against the registration and
// answers EINVAL on a mismatch, and nothing can repair the registration afterwards because
// SET_PARAMS is refused once the device has been used. A listing that omitted the bit
// therefore made a read-only orphan unadoptable through the very listing whose job is to
// recover it: at the commit before the fix, the read-only row below failed with EINVAL.
//
// Both rows are load-bearing. The writable one is the control that the bit is READ rather
// than set: a listing that reported read_only for everything would adopt the read-only
// orphan and fail here instead.
//
// Gated, and CI never runs it: the refusal this exercises lives in validate_params(), which
// needs a live registration, so the case needs root and ublk_drv.
TEST_F(UblkTest, orphan_record_carries_read_only_so_the_documented_recipe_adopts_it) {
    if (skip_reason) return;
    const struct { bool read_only; const char* what; } rows[] = {
        {true,  "a read-only registration"},
        {false, "a writable registration"},
    };
    for (auto& row : rows) {
        BlkDevInfo want = make_info();
        want.read_only = row.read_only;
        IBlkDevice* dev = nullptr;
        std::string id = detach_into_orphan(ctl, file, want, &dev,
                                            quiesces_on_close_checked() == 0);
        ASSERT_FALSE(id.empty()) << row.what << ": could not fabricate an orphan";
        DEFER(delete dev);

        BlkDevInfo rec;
        bool found = false;
        for (auto& i : ctl->list_orphans())
            if (i.identity == id) { rec = i; found = true; }
        ASSERT_TRUE(found) << row.what << ": the quiesced device was not reported";
        EXPECT_EQ(row.read_only, rec.read_only) << row.what;
        // the rest of the record is still what the registration says, so the readback did
        // not come at the cost of the fields orphan_list already pins
        EXPECT_EQ(IMG_SIZE, rec.size) << row.what;
        EXPECT_EQ(9, (int)rec.sector_size_shift) << row.what;

        // the documented recipe, verbatim: not one field of the record edited
        UblkController::Config cfg(rec);
        EXPECT_EQ(row.read_only, cfg.read_only) << row.what;
        auto dev2 = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev2) << row.what;
        DEFER(delete dev2);
        DEFER(dev2->shutdown());
        errno = 0;
        ASSERT_EQ(0, dev2->start(file)) << row.what << ": errno " << errno;
        EXPECT_EQ("/dev/ublkb" + id, node_of(dev2)) << row.what;
    }
}

TEST_F(UblkTest, resize_dev) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    if (const char* why = resize_unavailable(dev)) {
        // The descriptor is not just a label: on such a kernel resize() answers from
        // our own capability check, with EOPNOTSUPP, instead of failing inside the
        // transport on an ioctl the kernel has never heard of.
        errno = 0;
        EXPECT_EQ(-1, dev->resize(96ull << 20));
        EXPECT_EQ(EOPNOTSUPP, errno);
        return report_skip(why);
    }
    std::string node = node_of(dev);

    constexpr uint64_t NEW_SIZE = 96ull << 20;
    ASSERT_EQ(0, file->ftruncate(NEW_SIZE));
    ASSERT_EQ(0, dev->resize(NEW_SIZE));

    uint64_t sz = 0;
    test::run_off_vcpu([&] {
        int fd = ::open(node.c_str(), O_RDONLY);
        if (fd < 0) return;
        DEFER(::close(fd));
        if (::ioctl(fd, BLKGETSIZE64, &sz) < 0)
            sz = 0;
    });
    EXPECT_EQ(NEW_SIZE, sz);

    // IO past the old size now works
    EXPECT_EQ(0, device_io(node, pattern(0x66), true, IMG_SIZE + IO_OFF));

    // shrink is rejected
    errno = 0;
    EXPECT_EQ(-1, dev->resize(IMG_SIZE));
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UblkTest, resize_recover) {
    if (skip_reason) return;
    constexpr uint64_t NEW_SIZE = 96ull << 20;
    std::string node;
    uint32_t id;
    IBlkDevice* dev = nullptr;
    DEFER(delete dev);   // after the adoption below: the device is gone by then
    const bool exit_only = quiesces_on_close_checked() == 0;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev, exit_only};
        UblkController::Config cfg(make_info());
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg.mgmt_timeout = 1'000'000;
        dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));
        if (const char* why = resize_unavailable(dev))
            return report_skip(why);
        node = node_of(dev);
        id = node_dev_id(node.c_str());
        ASSERT_NE(UINT32_MAX, id);

        ASSERT_EQ(0, file->ftruncate(NEW_SIZE));
        ASSERT_EQ(0, dev->resize(NEW_SIZE));
        ASSERT_EQ(0, dev->detach(true));
    }
    ASSERT_TRUE(listed_as_orphan(ctl, id));

    // UPDATE_SIZE writes the new capacity back into the kernel params, so
    // the orphan record carries it and the recovery validates against it
    bool found = false;
    BlkDevInfo rec;
    for (auto& i : ctl->list_orphans())
        if (i.identity == std::to_string(id)) { found = true; rec = i; }
    ASSERT_TRUE(found);
    EXPECT_EQ(NEW_SIZE, rec.size);

    UblkController::Config cfg2(rec);
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    ASSERT_EQ(0, dev2->start(file));
    EXPECT_EQ(node, node_of(dev2));
    EXPECT_EQ(0, device_io(node, pattern(0x67), true, IMG_SIZE + IO_OFF));
}

// The resize and orphan-scan paths convert between bytes and the ABI's 512-byte
// sectors too: UPDATE_SIZE takes a 512-byte count, dev_sectors is one, and
// list_orphans() scales the registered dev_sectors back to bytes. At a 4 KiB logical
// block all three must use the fixed 9. If the capacity conversion (above) and the
// scan conversion disagree -- one 512-based, one logical-based -- the orphan reports
// 8x the true size, which is why the sites move together.
TEST_F(UblkTest, sector_shift_12_resize_and_orphan_report_true_byte_size) {
    if (skip_reason) return;
    constexpr uint64_t NEW_SIZE = 96ull << 20;   // a multiple of the 4 KiB block
    std::string node;
    uint32_t id;
    IBlkDevice* dev = nullptr;
    DEFER(delete dev);   // its shutdown() removes the orphan it leaves
    const bool exit_only = quiesces_on_close_checked() == 0;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev, exit_only};
        UblkController::Config cfg(make_info());
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg.mgmt_timeout = 1'000'000;
        cfg.info.sector_size_shift = 12;
        dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));
        if (const char* why = resize_unavailable(dev))
            return report_skip(why);
        node = node_of(dev);
        id = node_dev_id(node.c_str());
        ASSERT_NE(UINT32_MAX, id);

        ASSERT_EQ(0, file->ftruncate(NEW_SIZE));
        ASSERT_EQ(0, dev->resize(NEW_SIZE));

        uint64_t cap = 0;
        test::run_off_vcpu([&] {
            int fd = ::open(node.c_str(), O_RDONLY);
            if (fd >= 0) { if (::ioctl(fd, BLKGETSIZE64, &cap) < 0) cap = 0; ::close(fd); }
        });
        EXPECT_EQ(NEW_SIZE, cap);
        // IO past the old 64 MiB end reaches the grown region at the right byte offset
        EXPECT_EQ(0, device_io(node, pattern(0x66, 4096), true, IMG_SIZE + 4096));

        ASSERT_EQ(0, dev->detach(true));
    }
    ASSERT_TRUE(listed_as_orphan(ctl, id));
    bool found = false;
    BlkDevInfo rec;
    for (auto& i : ctl->list_orphans())
        if (i.identity == std::to_string(id)) { found = true; rec = i; }
    ASSERT_TRUE(found);
    EXPECT_EQ(NEW_SIZE, rec.size);
    EXPECT_EQ(12, (int)rec.sector_size_shift);

    // The orphan does not outlive the case. Where the object that detached the
    // device died with its pool (see detach_reattach), a fresh one adopts the
    // registration -- an object's dev_id comes from its own start(), never from
    // its config, so shutdown() alone would touch nothing -- and removes it.
    if (!dev) {
        UblkController::Config cfg2(rec);   // the registration's own geometry
        dev = ctl->new_device(cfg2);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));
        ASSERT_EQ(0, dev->shutdown());
        EXPECT_NE(0, ::access(node.c_str(), F_OK));
    }
}

TEST_F(UblkTest, shutdown_busy) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    std::string node = node_of(dev);

    // TRY_STOP_DEV is what turns "held" into an answer instead of a wait. Without it
    // STOP_DEV waits for the opener to close, and the opener this case arranges is the
    // very call that would be waiting -- a deadlock inside the kernel, not a refusal we
    // could observe. info().shutdown_refusal is start()'s report of which contract this
    // kernel is under, and this case only exists for the refusing one.
    if (dev->get_info().shutdown_refusal != BlkShutdownRefusal::RefusesWhenAttached)
        return report_skip("this kernel has no TRY_STOP_DEV, so shutdown() waits for the holder instead of refusing");

    int fd = -1;
    test::run_off_vcpu([&] { fd = ::open(node.c_str(), O_RDONLY); });
    ASSERT_GE(fd, 0);

    errno = 0;
    EXPECT_EQ(-1, dev->shutdown());   // held open -> EBUSY, nothing torn down
    EXPECT_EQ(EBUSY, errno);
    EXPECT_EQ(0, ::access(node.c_str(), F_OK));

    ::close(fd);
    EXPECT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(node.c_str(), F_OK));
}

// The daemon and the holder share one mapping across exec. Only the daemon
// knows which id START_DEV acquired. Only the holder knows when mount succeeded
// and when it began the successful umount. CLOCK_MONOTONIC is common to both.
static constexpr uint64_t DAEMON_MGMT_TIMEOUT  = 100'000;
static constexpr uint64_t DAEMON_MOUNT_WAIT    = 15'000'000;
static constexpr uint64_t DAEMON_HOLD          = 3'000'000;
static constexpr uint64_t DAEMON_SPAWN_TIMEOUT = 40'000'000;

struct ShutdownHandshake {
    std::atomic<uint32_t> dev_id{UINT32_MAX};
    std::atomic<bool> mounted{false};
    std::atomic<bool> ready{false};
    std::atomic<int> refused{0};
    std::atomic<uint64_t> completed{0};
    uint64_t release = 0;   // holder only

    static uint64_t now_ns() {
        struct timespec ts;
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    }

    void record_success() { completed = now_ns(); }
    void begin_release() { release = now_ns(); }
    bool waited_for_release() const { return release && completed.load() >= release; }
};

TEST(UblkShutdown, delayed_report_cannot_hide_early_success) {
    ShutdownHandshake h;
    h.mounted = true;
    h.ready = true;
    h.record_success();
    // Delay the verdict until after the holder has actually gone away.
    ::usleep(1000);
    h.begin_release();
    h.mounted = false;
    EXPECT_FALSE(h.waited_for_release());

    ShutdownHandshake normal;
    normal.begin_release();
    normal.record_success();
    EXPECT_TRUE(normal.waited_for_release());
}

// Run shutdown in a separate process: a timed-out STOP_DEV can leave a
// daemon stuck at exit even after it has reported a result to the parent.
static int shutdown_daemon_body(const test::ConsumerSuiteChild& c) {
    if (c.argc != 5)
        return EINVAL;
    int fd = ::open(c.argv[4], O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return errno;
    DEFER(::close(fd));
    void* mem = ::mmap(nullptr, sizeof(ShutdownHandshake), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED)
        return errno;
    DEFER(::munmap(mem, sizeof(ShutdownHandshake)));
    auto& h = *(ShutdownHandshake*)mem;
    int rc = photon::init(test::TEST_EVENT_ENGINE, test::TEST_IO_ENGINE);
    if (rc)
        return rc;
    DEFER(photon::fini());
    auto* ctl = new_ublk_controller(SUITE_LOCKS);
    if (!ctl)
        return ENOMEM;
    DEFER(delete ctl);
    auto* f = fs::open_localfile_adaptor(IMG_PATH, O_RDWR);
    if (!f)
        return errno;
    DEFER(delete f);
    UblkController::Config cfg(make_info());
    cfg.mgmt_timeout = DAEMON_MGMT_TIMEOUT;
    auto* dev = ctl->new_device(cfg);
    if (!dev)
        return errno;
    DEFER(delete dev);
    if (dev->start(f) < 0)
        return errno;
    const char* node = dev->get_device_node();
    if (!node)
        return ENODEV;
    h.dev_id = node_dev_id(node);
    for (uint64_t waited = 0; waited < DAEMON_MOUNT_WAIT && !h.mounted; waited += 10'000)
        photon::thread_usleep(10'000);
    if (!h.mounted)
        return ETIMEDOUT;

    // This observer runs on the same vcpu as the attempt. It can see running
    // only after shutdown has yielded, so READY cannot precede the first call.
    bool running = false, done = false;
    int answer = 0;
    auto th = photon::thread_create11([&] {
        DEFER(done = true);
        for (uint64_t waited = 0; ; waited += 50'000) {
            running = true;
            if (dev->shutdown() == 0) {
                h.record_success();   // before yielding, joining or reporting
                return;
            }
            int e = errno;
            running = false;
            if (e == EBUSY && h.mounted) {
                ++h.refused;
                h.ready = true;
            }
            if (e != EBUSY || waited >= 2 * DAEMON_HOLD) {
                answer = e ? e : EIO;
                return;
            }
            photon::thread_usleep(50'000);
        }
    });
    if (!th)
        return ENOMEM;
    photon::thread_enable_join(th);
    while (!done && !h.ready) {
        if (running && h.mounted)
            h.ready = true;
        else
            photon::thread_usleep(10'000);
    }
    photon::thread_join((photon::join_handle*)th);
    return answer;
}

// STOP_DEV and DEL_DEV are issued without a deadline, and this is what that buys: the
// daemon above is told the command is over only when the kernel is done with it, and
// exits normally. The parent mounts a file system on the disk, keeps it mounted well
// past mgmt_timeout and lets go on its own; the daemon, which calls shutdown() once the
// disk is mounted, must then succeed and exit. On 6.6.102, which has no TRY_STOP_DEV,
// the daemon exited 1-2 ms after the release: its shutdown() waited for the unmount.
// With the deadline in place, that shutdown() answered EINTR 2.8 s before the release,
// while the kernel went on waiting, and the child hung at exit (as reported). On a
// kernel whose TRY_STOP_DEV refuses a mounted disk (7.0), the daemon's shutdown()
// answers EBUSY until the release instead.
//
// The holder is a mounted file system, as in the incident.
//
// A red here costs one ublk dev_id and may leave a child that cannot be killed, so
// measure the D-state census after any failure.
TEST_F(UblkTest, shutdown_waits_for_the_node_s_last_opener_past_mgmt_timeout) {
    if (skip_reason) return;
    // Format only the fixture's regular file. A probe id released before the
    // daemon starts can be reused by an unrelated disk.
    // A read-only mount holds the same opener without dirtying an ext4
    // journal that STOP_DEV would abort on kernels without TRY_STOP_DEV.
    int mkfs = -1;
    test::run_off_vcpu([&] {
        mkfs = ::system((std::string("mkfs.ext4 -q -F ") + IMG_PATH).c_str());
    });
    if (mkfs != 0)
        return report_skip("mkfs.ext4 not available here");

    char path[] = "/tmp/photon-ublk-shutdown-XXXXXX";
    int fd = ::mkstemp(path);
    ASSERT_GE(fd, 0);
    DEFER({ ::close(fd); ::unlink(path); });
    ASSERT_EQ(0, ::ftruncate(fd, sizeof(ShutdownHandshake)));
    void* mem = ::mmap(nullptr, sizeof(ShutdownHandshake), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ASSERT_NE(MAP_FAILED, mem);
    DEFER(::munmap(mem, sizeof(ShutdownHandshake)));
    auto& h = *new (mem) ShutdownHandshake;
    char mnt[] = "/tmp/photon-ublk-mnt-XXXXXX";
    ASSERT_NE(nullptr, ::mkdtemp(mnt));
    DEFER(::rmdir(mnt));

    test::ConsumerIoResult res;
    int mount_err = 0, release_err = 0;
    bool attempt_seen = false;
    test::run_off_vcpu([&] {
        std::atomic<bool> exited{false};
        std::thread daemon([&] {
            res = test::consumer_spawn_suite({}, path, DAEMON_SPAWN_TIMEOUT);
            exited = true;
        });
        DEFER(daemon.join());
        for (int i = 0; i < 1500 && h.dev_id == UINT32_MAX && !exited; ++i)
            ::usleep(10'000);
        if (h.dev_id == UINT32_MAX || exited)
            return;
        std::string node = "/dev/ublkb" + std::to_string(h.dev_id.load());
        // devtmpfs can lag START_DEV briefly.
        for (int i = 0; i < 500; ++i) {
            if (::mount(node.c_str(), mnt, "ext4", MS_RDONLY, nullptr) == 0) {
                h.mounted = true;
                break;
            }
            mount_err = errno;
            if (exited || (mount_err != ENOENT && mount_err != ENXIO))
                return;
            ::usleep(10'000);
        }
        if (!h.mounted)
            return;
        mount_err = 0;
        for (int i = 0; i < 1500 && !h.ready && !exited; ++i)
            ::usleep(10'000);
        attempt_seen = h.ready;
        if (attempt_seen)
            std::this_thread::sleep_for(std::chrono::microseconds(DAEMON_HOLD));
        // shutdown may legitimately finish inside umount. Compare with the
        // beginning of the successful syscall, excluding any EBUSY retries.
        for (int i = 0; i < 50; ++i) {
            h.begin_release();
            if (::umount(mnt) == 0) {
                h.mounted = false;
                return;
            }
            release_err = errno;
            if (release_err != EBUSY)
                break;
            ::usleep(100'000);
        }
        ::umount2(mnt, MNT_DETACH);
    });

    ASSERT_FALSE(res.hung) << "the daemon did not exit";
    ASSERT_TRUE(res.reaped);
    ASSERT_NE(UINT32_MAX, h.dev_id.load()) << "daemon failed to start, status " << res.status;
    if ((mount_err == EPERM || mount_err == ENODEV) && res.status == ETIMEDOUT)
        return report_skip("ext4 mount not available here");
    ASSERT_EQ(0, mount_err);
    ASSERT_FALSE(h.mounted) << "umount failed, errno " << release_err;
    EXPECT_EQ(0, res.status) << "daemon failed, errno " << res.child_errno;
    std::string cdev = "/dev/ublkc" + std::to_string(h.dev_id.load());
    EXPECT_NE(0, ::access(cdev.c_str(), F_OK));
    EXPECT_TRUE(attempt_seen) << "no shutdown() attempt was seen while the disk was mounted";
    EXPECT_TRUE(h.waited_for_release()) << "shutdown completed at " << h.completed.load()
                                        << " ns, holder release began at " << h.release << " ns";
    LOG_INFO("shutdown() was refused ` times while the disk was mounted", h.refused.load());
}

TEST_F(UblkTest, detach_then_shutdown) {
    if (skip_reason) return;
    std::string node;
    IBlkDevice* dev = nullptr;
    DEFER(delete dev);
    const bool exit_only = quiesces_on_close_checked() == 0;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev, exit_only};
        UblkController::Config cfg(make_info());
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg.mgmt_timeout = 1'000'000;
        dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));
        node = node_of(dev);
        ASSERT_EQ(0, dev->detach(true));
    }
    uint32_t id = node_dev_id(node.c_str());
    ASSERT_NE(UINT32_MAX, id);
    ASSERT_TRUE(listed_as_orphan(ctl, id));
    EXPECT_EQ(0, ::access(node.c_str(), F_OK));   // quiesced, node survives

    // shutdown from the detached state re-claims the free flock, then
    // destroys the registration. Where the object that detached the device died
    // with its pool (see detach_reattach), a fresh object has to adopt the
    // registration first -- an object's dev_id comes from its own start(), never
    // from its config -- and is then shut down like any started device; the
    // detached half is the one kernel's.
    if (!dev) {
        UblkController::Config cfg(make_info());
        cfg.dev_id = id;
        dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));
    }
    EXPECT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(node.c_str(), F_OK));
    EXPECT_EQ(0, dev->shutdown());   // idempotent
}

// The re-attach that shutdown() does above SERVES: the quiesce reissued the IO that
// was in flight at the detach, and only a live daemon completes it. That serving has
// to run on the device's pool, never on the caller's vcpu -- the io engine the backend
// needs is the pool's (blk.h, CONTRACT 2). Here the backend needs libaio and this
// suite's own vcpu has no io engine at all (TEST_IO_ENGINE), so a re-attach that moved
// the serving onto the caller answered the reissued IO with a crash in serve_req().
// The gate parks one IO in the backend across the detach, and the RecordingFile says
// which vcpu served every IO, the reissued one included.
//
// Only where the cdev's close quiesces the device: elsewhere the pool would have to
// die for the device to quiesce, and the object may not outlive it.
static constexpr uint64_t READER_BUDGET = 15'000'000;   // the consumer's IO, parked and then reissued
TEST_F(UblkTest, shutdown_of_a_detached_device_reattaches_on_its_pool) {
    if (skip_reason) return;
    if (quiesces_on_close_checked() != 1)
        return report_skip("the kernel quiesces only once the daemon task has exited, so a detached device served from a pool cannot be shut down while that pool lives");
    photon::WorkPool pool(1, test::TEST_EVENT_ENGINE, INIT_IO_LIBAIO);
    auto* aio = fs::open_localfile_adaptor(IMG_PATH, O_RDWR, 0, fs::ioengine_libaio);
    ASSERT_NE(nullptr, aio);
    DEFER(delete aio);
    test::RecordingFile rec(aio);
    UblkController::Config cfg(make_info());
    cfg.pool = &pool;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);   // before the pool, which is declared above it
    // Park a single direct read. On kernels without TRY_STOP_DEV a
    // subsequent fsync or read-back can race STOP_DEV and get EIO even
    // when the reissued request completed on the right vcpu.
    auto wbuf = pattern(0x5c, 4096);
    ASSERT_EQ((ssize_t)wbuf.size(), file->pwrite(wbuf.data(), wbuf.size(), IO_OFF));
    // START_DEV can synchronously read the partition table even on
    // kernels that quiesce on close. Only gate I/O after it has returned.
    ASSERT_EQ(0, dev->start(&rec));
    std::string node = node_of(dev);
    uint64_t baseline = rec.arrivals.load();
    rec.gated = true;
    test::DeviceIoOpts o;
    o.read_only = true;
    o.direct = true;
    o.timeout = READER_BUDGET;
    std::atomic<int> io_rc{-1};
    auto reader = photon::thread_create11([&] {
        io_rc = test::device_io(node, wbuf.data(), wbuf.size(), IO_OFF, o);
    });
    if (!reader)
        rec.release_gate(4096);
    ASSERT_NE(nullptr, reader);
    photon::thread_enable_join(reader);
    for (int i = 0; i < 5000 && rec.arrivals.load() == baseline; i++)
        photon::thread_usleep(1000);
    uint64_t parked = rec.arrivals.load();
    photon::vcpu_base* caller = photon::get_vcpu();

    // drop the serving side under the IO, then shut the device down from the detached
    // state. The gate would park the reissued IO again at the re-attach and the
    // shutdown with it, so open it first. EXPECT rather than ASSERT: the reader is
    // joined below, and an early return would leave it on objects this scope owns.
    EXPECT_EQ(0, dev->detach(false));
    rec.release_gate(4096);
    EXPECT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(node.c_str(), F_OK));
    photon::thread_join((photon::join_handle*)reader);
    EXPECT_EQ(0, io_rc.load());

    EXPECT_GT(parked, baseline) << "the consumer's IO never reached the backend";
    // every backend IO ran on the pool's one vcpu, the reissued one included -- and
    // there was one: the gate had parked the IO before it was recorded
    EXPECT_GT(rec.arrivals.load(), parked) << "the re-attach served nothing";
    EXPECT_EQ(1u, rec.vcpu_count());
    EXPECT_FALSE(rec.ran_on(caller)) << "a backend IO ran on the calling vcpu";
}

TEST_F(UblkTest, adopted_device_left_alone) {
    if (skip_reason) return;
    std::string node;
    uint32_t id;
    IBlkDevice* dev1 = nullptr;
    DEFER(delete dev1);
    const bool exit_only = quiesces_on_close_checked() == 0;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev1, exit_only};
        UblkController::Config cfg(make_info());
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg.mgmt_timeout = 1'000'000;
        dev1 = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev1);
        ASSERT_EQ(0, dev1->start(file));
        node = node_of(dev1);
        id = node_dev_id(node.c_str());
        ASSERT_NE(UINT32_MAX, id);
        ASSERT_EQ(0, dev1->detach(true));   // flock released: up for adoption
    }
    ASSERT_TRUE(listed_as_orphan(ctl, id));

    // a second server adopts the registration and serves it
    UblkController::Config cfg2(make_info());
    cfg2.dev_id = id;
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    ASSERT_EQ(0, dev2->start(file));
    DEFER(dev2->shutdown());
    ASSERT_EQ(0, device_io(node, pattern(0x33), true));

    // dev1 must stand down: its shutdown() finds the flock held by dev2 and
    // leaves the live device alone (DEL_DEV is unconditional -- without the
    // re-claim it would yank the disk out from under dev2). Where the object that
    // detached the device died with its pool (see detach_reattach) there is no
    // detached object left to stand down, and this half is the one kernel's.
    if (dev1) {
        EXPECT_EQ(0, dev1->shutdown());
        EXPECT_EQ(0, ::access(node.c_str(), F_OK));
        EXPECT_EQ(0, device_io(node, pattern(0x34), true));
    }

    // a failed start on a THIRD object must not roll back into DEL_DEV either
    UblkController::Config cfg3(make_info());
    cfg3.dev_id = id;
    auto dev3 = ctl->new_device(cfg3);
    ASSERT_NE(nullptr, dev3);
    DEFER(delete dev3);
    errno = 0;
    EXPECT_EQ(-1, dev3->start(file));
    EXPECT_EQ(EBUSY, errno);
    EXPECT_EQ(0, ::access(node.c_str(), F_OK));
    EXPECT_EQ(0, device_io(node, pattern(0x35), true));
}

TEST_F(UblkTest, restart_window_io) {
    if (skip_reason) return;
    // The drop below leaves IO in flight on purpose. A kernel that quiesces only
    // on the daemon task's exit (6.6) then never quiesces: its quiesce waits for
    // the started requests to end, and the ones the dead daemon had fetched
    // never do. Ending the daemon task does not help here, so the case is
    // only expressible where the cdev's close quiesces the device.
    if (quiesces_on_close_checked() != 1)
        return report_skip("the kernel quiesces only on the daemon's exit, so a drop with IO in flight leaves the device LIVE");
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    std::string node = node_of(dev);
    uint32_t id = node_dev_id(node.c_str());
    ASSERT_NE(UINT32_MAX, id);

    test::BackgroundWriter w;
    ASSERT_EQ(0, w.start(node, {IO_OFF, IMG_SIZE - IO_OFF, 64 << 10}));
    DEFER(w.stop());   // safety net; the explicit stop below is what normally runs

    // let IO run, then drop the server mid-flight and re-attach: with
    // USER_RECOVERY_REISSUE the initiator must see no error
    photon::thread_usleep(100 * 1000);
    ASSERT_EQ(0, dev->detach(false));
    UblkController::Config cfg2(make_info());
    cfg2.dev_id = id;
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    ASSERT_EQ(0, dev2->start(file));   // a fresh object adopts it by dev_id
    DEFER(dev2->shutdown());
    photon::thread_usleep(100 * 1000);
    EXPECT_EQ(0, w.errors());
    // stop the writer BEFORE the DEFERs fire: it holds the device open, and
    // shutdown() would (correctly) EBUSY against it
    w.stop();
}

// The isolation's only oracle: a consumer wedged on the node must not make the
// device unrecoverable. (a) the caller gets its deadline back instead of the
// wedge, (b) this process goes on asserting, and (c) -- the load-bearing one --
// the daemon takes the registration back and destroys it while the consumer is
// still stuck on it, and the consumer then drains on its own.
//
// (c) is what a consumer inside this process measurably cost once: it shares one
// fd table with the daemon, and that process was unkillable for two days with a
// device that was never recovered.
//
// A red here costs one ublk dev_id and may leave a process that cannot be killed,
// so do not re-run it in a loop and measure the D-state census after any failure.
TEST_F(UblkTest, consumer_hang_is_contained) {
    if (skip_reason) return;
    test::RecordingFile rec(file);
    UblkController::Config cfg(make_info());
    // The consumer drains only once the re-attached daemon has completed its IO,
    // and shutdown() bounds its wait for the node's last opener with this knob.
    // The default is a 2 s budget in total, tuned for a holder that will never
    // leave; here one is expected to, and 2 s is not much against a re-attach.
    cfg.mgmt_timeout = 20ull * 1000 * 1000;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    DEFER(dev->shutdown());
    // Declared AFTER the shutdown DEFER so it runs BEFORE it: a re-attached
    // daemon that finds the gate shut parks on it again and never completes the
    // IO, which is the hang this case is supposed to be immune to.
    DEFER(rec.release_gate(1));
    if (quiesces_on_close_checked() != 1)
        return report_skip("cannot re-attach with the original daemon task still alive");
    ASSERT_EQ(0, dev->start(&rec));

    // (c) requires the teardown to let the wedged consumer's IO finish while the
    // consumer still holds the node. That is a TRY_STOP-shaped stop: on a kernel
    // without it, STOP_DEV goes through ublk_stop_dev's no-server path, which
    // force-aborts outstanding requests, so the consumer's fsync answers EIO and
    // "the IO it was doing comes back successful" is not something this kernel can
    // deliver (measured on a 6.6-capability surface: fsync EIO, consumer exit 5).
    if (dev->get_info().shutdown_refusal != BlkShutdownRefusal::RefusesWhenAttached)
        return report_skip("no TRY_STOP_DEV: the stop force-aborts the wedged consumer's IO, so (c) cannot hold");

    // Let START_DEV finish any synchronous partition scan first.
    rec.gated = true;
    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());
    uint32_t id = node_dev_id(node.c_str());
    ASSERT_NE(UINT32_MAX, id);
    std::string cdev = "/dev/ublkc" + std::to_string(id);

    // Drop the serving side from underneath the consumer's IO -- on the vcpu,
    // since that is where the serving coroutines are, and only once the kernel
    // says that IO is outstanding.
    std::atomic<uint64_t> parked{0};
    std::atomic<int> drc{-1};
    std::atomic<uint64_t> detach_us{0};
    auto helper = photon::thread_create11([&] {
        // Let the consumer get there first. Dropping the serving side before it
        // has the node open would leave shutdown()'s TRY_STOP with no opener to
        // wait for, and the registration would go out from under a consumer that
        // was never given the chance to wedge on it.
        photon::thread_usleep(300 * 1000);
        for (int i = 0; i < 2000 && !parked.load(); i++) {
            uint64_t n = node_inflight(node);
            if (n)
                parked.store(n);
            else
                photon::thread_usleep(1000);
        }
        uint64_t t0 = photon::now;
        int rc = dev->detach(false);
        // Published before `drc`: that is the flag the body below waits on, so
        // seeing it means the duration is visible too.
        detach_us.store(photon::now - t0);
        drc.store(rc);
    });
    photon::thread_enable_join(helper);

    // 3 s: far above a served IO, which takes milliseconds, and far below what a
    // suite can afford to lose to one consumer.
    static constexpr uint64_t BUDGET_US = 3ull * 1000 * 1000;
    auto wbuf = pattern(0x5a);
    test::DeviceIoOpts o;
    o.timeout = BUDGET_US;
    test::ConsumerIoResult rep;
    o.report = &rep;
    int rc = test::device_io(node, wbuf.data(), wbuf.size(), IO_OFF, o);

    // The drop may still be running when the deadline expires. It is bounded --
    // detach's own quiesce wait is -- so wait it out instead of racing it.
    for (int i = 0; i < 10000 && drc.load() < 0; i++)
        photon::thread_usleep(1000);
    LOG_INFO("detach(false) returned ` after ` us, with the consumer still wedged",
             drc.load(), detach_us.load());

    // (a) the caller is back at its deadline and the consumer is not: still
    // alive, and deliberately not signalled -- an uninterruptible sleeper cannot
    // be killed, and a queued signal would only sit next to the wedge.
    EXPECT_EQ(ETIMEDOUT, rc);
    EXPECT_TRUE(rep.hung);
    EXPECT_FALSE(rep.reaped);
    EXPECT_EQ(test::CONS_TIMEOUT, rep.stage);
    EXPECT_GE(rep.elapsed_us, BUDGET_US);
    EXPECT_GT(rep.pid, 0);
    EXPECT_EQ(0, ::kill(rep.pid, 0));
    EXPECT_GE(parked.load(), 1u);   // the kernel counted the IO before the drop
    EXPECT_EQ(0, drc.load());

    // (b) this process is still here and still asserting, and the registration
    // survived the drop. The kernel's outstanding-request count is deliberately
    // NOT sampled here: a drop that worked takes the queue out of dispatch, so a
    // non-zero count at this point would mean the drop did NOT take. `parked`
    // above is that same oracle read at the one moment it can witness anything --
    // before the drop -- and (a)'s hung/CONS_TIMEOUT/kill() are what say the
    // consumer was still stuck right through it.
    EXPECT_EQ(0, ::access(node.c_str(), F_OK));

    // The observation that is not ours: who holds the control device, and who
    // holds the node. Logged rather than asserted, because requiring `fuser` is
    // not something this suite may do -- but a consumer that held the control
    // device would show up here and in (c) below.
    std::string hc = test::sh_off_vcpu("fuser -v " + cdev + " 2>&1 | tr '\\n' ' '");
    std::string hn = test::sh_off_vcpu("fuser -v " + node + " 2>&1 | tr '\\n' ' '");
    LOG_INFO("consumer child ` still wedged; holders of `: ` | holders of `: `",
             (int64_t)rep.pid, cdev, hc, node, hn);

    // (c) Open the gate so the re-attached daemon can complete the IO it
    // inherits, then destroy the device underneath the still-wedged consumer.
    rec.release_gate(1);
    EXPECT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(node.c_str(), F_OK));
    // ... which is what lets the consumer finish: reaped, drained, and reporting
    // the IO it was doing when the serving side vanished as successful.
    EXPECT_TRUE(test::consumer_reap(rep, 30ull * 1000 * 1000));
    EXPECT_FALSE(rep.hung);
    EXPECT_TRUE(rep.reaped);
    EXPECT_EQ(0, rep.status);
    EXPECT_EQ(test::CONS_DONE, rep.stage);
    EXPECT_EQ(0u, rep.fds);
    photon::thread_join((photon::join_handle*)helper);
    test::consumer_release(rep);   // a no-op once reaped; the net for when not
}

// The writer's twin of the case above, and the reason a bounded stop() has to
// return something. A writer is the one consumer that never ends on its own, so
// the caller's deadline is the only thing that can bound it -- and a deadline
// expiring has to be a failure a case can assert on, not a silence that looks
// exactly like a clean stop.
//
// It also has to hand the wedged child over, pid AND result channel together: a
// pid on its own cannot be reaped, because consumer_reap() refuses a child whose
// channel has been released, and a writer this process gave up on would then be
// uncollectable by construction. That is what the out-parameter below is for.
//
// A red here costs one ublk dev_id and may leave a process that cannot be killed,
// so do not re-run it in a loop and measure the D-state census after any failure.
TEST_F(UblkTest, writer_hang_is_contained) {
    if (skip_reason) return;
    test::RecordingFile rec(file);
    UblkController::Config cfg(make_info());
    // As above: shutdown() bounds its wait for the node's last opener with this
    // knob, and here one is expected to leave -- as soon as the gate opens.
    cfg.mgmt_timeout = 20ull * 1000 * 1000;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    test::ConsumerIoResult abandoned;
    DEFER(test::consumer_release(abandoned));   // a no-op once it has been reaped
    DEFER(delete dev);
    DEFER(dev->shutdown());
    // Declared AFTER the shutdown DEFER so it runs BEFORE it, as above: a daemon
    // that finds the gate shut parks on it again and never completes the IO.
    DEFER(rec.release_gate(4096));
    ASSERT_EQ(0, dev->start(&rec));

    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());

    // Declared last so it is destroyed FIRST: on any early return its own stop()
    // gives the writer its bounded deadline before the DEFERs above start taking
    // the device apart. On the path this case actually takes it is already stopped.
    test::BackgroundWriter w;
    ASSERT_EQ(0, w.start(node, {IO_OFF, IMG_SIZE - IO_OFF, 64 << 10}));

    // UNGATED first, and one completed block before the gate shuts. Not tidiness:
    // stop() sets its flag before it waits, so a child that has not got going yet
    // reads that flag on its first pass through the loop and exits having written
    // nothing -- which is a clean stop, not a wedge, and this case would pass by
    // measuring nothing. A completed block is also what says the node is ready, so
    // the writer below is parked in the backend and not in an open that will not
    // resolve.
    ASSERT_TRUE(w.wait_iters(1));
    rec.gated = true;

    // Its next write parks in the backend and the kernel counts it. What "wedged"
    // has to mean here is a counter that has STOPPED, and that needs two windows
    // rather than one: the write already past the gate when it shut is not held by
    // it and completes normally, so a snapshot taken at that instant is one behind
    // the writer's last completed block. The first window is for that write to
    // finish, the second is the measurement -- 200 ms is two orders of magnitude
    // over what one of these writes takes when nothing is holding it.
    uint64_t parked = 0;
    for (int i = 0; i < 5000 && !parked; i++) {
        parked = node_inflight(node);
        if (!parked)
            photon::thread_usleep(1000);
    }
    EXPECT_GE(parked, 1u);
    photon::thread_usleep(200 * 1000);
    uint64_t frozen = w.iters();
    EXPECT_GT(frozen, 0u);
    photon::thread_usleep(200 * 1000);
    EXPECT_EQ(frozen, w.iters());

    // (a) The caller gets its deadline back instead of the wedge. 3 s: far above a
    // served IO, which takes milliseconds, and far below what a suite can afford to
    // lose to one writer.
    static constexpr uint64_t BUDGET_US = 3ull * 1000 * 1000;
    EXPECT_FALSE(w.stop(&abandoned, BUDGET_US));
    EXPECT_TRUE(abandoned.hung);
    EXPECT_FALSE(abandoned.reaped);
    EXPECT_EQ(test::CONS_TIMEOUT, abandoned.stage);
    EXPECT_EQ(ETIMEDOUT, abandoned.status);
    EXPECT_GE(abandoned.elapsed_us, BUDGET_US);
    // Still alive, and deliberately not signalled: an uninterruptible sleeper
    // cannot be killed, and a queued signal would only sit next to the wedge.
    EXPECT_GT(abandoned.pid, 0);
    EXPECT_EQ(0, ::kill(abandoned.pid, 0));
    // The counters stay readable right through the give-up: what the writer got to
    // before it wedged is still there to read, and giving up on it did not cost the
    // caller that. The census is still the "there was none" value -- a wedged writer
    // has produced no final report, and the zeros the channel was born with must not
    // read as a clean one.
    EXPECT_EQ(frozen, w.iters());
    EXPECT_EQ(test::CONS_FDS_UNMEASURED, abandoned.fds);

    // (b) this process is still here and still asserting, and the registration
    // survived the wedge.
    EXPECT_EQ(0, ::access(node.c_str(), F_OK));

    // (c) ... and the child is collectable, because the hand-over carried its
    // channel with it. Opening the gate lets the write it is parked in return, and
    // the loop that returns to it sees the stop flag the give-up already set -- so
    // it drains on its own, the daemon gets the node back, and only then is there a
    // status to read.
    rec.release_gate(4096);
    EXPECT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(node.c_str(), F_OK));
    EXPECT_TRUE(test::consumer_reap(abandoned, 30ull * 1000 * 1000));
    EXPECT_FALSE(abandoned.hung);
    EXPECT_TRUE(abandoned.reaped);
    EXPECT_EQ(0, abandoned.status);
    EXPECT_EQ(test::CONS_DONE, abandoned.stage);
    // The real census, which only a collected child has one to give.
    EXPECT_EQ(0u, abandoned.fds);
}

// CONS_VERIFY's only witness. The comparison a consumer child does between what it
// wrote and what came back is what makes every `EXPECT_EQ(0, device_io(...))` in
// every suite mean something, and no node those suites export has ever disagreed
// with itself -- so the comparison could be deleted, or inverted, or its stage and
// status misassigned, and all of them would stay green. This is the case that says
// otherwise: a backend that serves one wrong byte, and the verdict it produces.
//
// It needs a transport, which is why it is here and not in test-harness.cpp: with no
// daemon between the caller and the node there is nothing to make disagree. Measured
// rather than assumed -- a regular file is coherent by construction, and the three
// pseudo-devices that would answer a read with something other than what was written
// to them (/dev/zero, /dev/null, /dev/urandom) all refuse the fsync that
// consumer_io_body() does between its write and its read-back, so they stop at
// CONS_SYNC and never reach the comparison.
TEST_F(UblkTest, a_read_back_that_disagrees_is_reported_as_a_verify_failure) {
    if (skip_reason) return;
    CorruptingFile rec(file);
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    DEFER(dev->shutdown());
    ASSERT_EQ(0, dev->start(&rec));
    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());

    auto wbuf = pattern(0x6c);
    test::DeviceIoOpts o;
    // O_DIRECT, so the read-back really comes down to this backend instead of being
    // answered out of the page cache the write just filled -- a cached answer agrees
    // with what was written by construction and would prove nothing.
    o.direct = true;
    test::ConsumerIoResult rep;
    o.report = &rep;

    // Honest first, and through the very same call: this is the arm that says the
    // red below is the corruption and not the node, the offset, or the O_DIRECT.
    ASSERT_EQ(0, test::device_io(node, wbuf.data(), wbuf.size(), IO_OFF, o));
    ASSERT_EQ(test::CONS_DONE, rep.stage);

    rec.corrupt_at = IO_OFF;
    EXPECT_EQ(EILSEQ, test::device_io(node, wbuf.data(), wbuf.size(), IO_OFF, o));
    // CONS_VERIFY and not CONS_READ: the read came back whole, it is what came back
    // that was wrong. That distinction is the reason the enumerator exists --
    // CONS_READ names a syscall that failed -- and this is the assertion that pins
    // it to the right one.
    EXPECT_EQ(test::CONS_VERIFY, rep.stage);
    EXPECT_EQ(EILSEQ, rep.status);
    EXPECT_EQ(EILSEQ, rep.exit_code);   // the exit code mirrors the status
    EXPECT_EQ(0, rep.child_errno);      // no syscall failed; the comparison did
    EXPECT_TRUE(rep.reaped);
    EXPECT_FALSE(rep.hung);
    EXPECT_EQ(0u, rep.fds);

    // ... and the node was never the problem: the same IO, with the backend honest
    // again, is clean. Without this arm a red above would be indistinguishable from
    // a case that simply cannot do IO through this device.
    rec.corrupt_at = UINT64_MAX;
    EXPECT_EQ(0, test::device_io(node, wbuf.data(), wbuf.size(), IO_OFF, o));
    EXPECT_EQ(test::CONS_DONE, rep.stage);
    EXPECT_EQ(0, rep.status);
}

// was `dedicated_vcpu`. The assertion is the PLACEMENT, not merely that IO
// works: the pool-wide cursor must hand the two queues two different vcpus,
// and neither may be the caller's, or BlkConfig::pool is decoration.
//
// Both hardware queues have to receive IO for two vcpus to show up, and the
// kernel maps queues by CPU -- the same mechanism `concurrent_stress` above
// relies on. Hence the stress driver rather than two sequential single-thread
// IOs, which would both land on queue 0.
TEST_F(UblkTest, pool_placement_n_less_than_m) {
    if (skip_reason) return;
    if (std::thread::hardware_concurrency() < 2)
        return report_skip("needs >= 2 CPUs to spread IO over both queues");
    test::TestPool pool(4);
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    UblkController::Config cfg(make_info());
    cfg.queues = 2;
    cfg.pool = pool;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());

    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "pool n<m", 8));

    EXPECT_EQ(2u, rec.vcpu_count());
    EXPECT_FALSE(rec.ran_on(caller));
}

// n > m: four queues into a two-vcpu pool. Every pool vcpu must be used -- that
// is what "the cursor wraps" means -- and IO must still be correct, which is the
// half that a placement-only assertion would miss.
TEST_F(UblkTest, pool_placement_n_greater_than_m) {
    if (skip_reason) return;
    if (std::thread::hardware_concurrency() < 4)
        return report_skip("needs >= 4 CPUs to spread IO over four queues");
    test::TestPool pool(2);
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    UblkController::Config cfg(make_info());
    cfg.queues = 4;
    cfg.pool = pool;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());

    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "pool n>m", 8));

    EXPECT_EQ(2u, rec.vcpu_count());
    EXPECT_FALSE(rec.ran_on(caller));
}

// The pool == nullptr row of the config table: behavior must be exactly what it
// is today. "Exactly" is measurable -- one vcpu, and it is the caller's.
TEST_F(UblkTest, pool_null_serves_on_the_caller_vcpu) {
    if (skip_reason) return;
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    UblkController::Config cfg(make_info());
    cfg.queues = 2;
    cfg.pool = nullptr;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());

    EXPECT_EQ(0, device_io(node_of(dev), pattern(0x77), /*verify_backend=*/true));
    EXPECT_EQ(1u, rec.vcpu_count());
    EXPECT_TRUE(rec.ran_on(caller));
}

// n queues with no pool -- the quadrant the config table has that no case
// covered. The kernel must still see n hardware queues, and all n must be
// served from the caller's vcpu.
TEST_F(UblkTest, multiqueue_without_a_pool) {
    if (skip_reason) return;
    // ADD_DEV clamps the queue count to nr_cpu_ids, so four queues is a request this
    // host has to be able to satisfy for the count below to be the one asked for
    if (possible_cpus() < 4)
        return report_skip("needs >= 4 possible CPUs for ADD_DEV to grant four queues");
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    UblkController::Config cfg(make_info());
    cfg.queues = 4;
    cfg.pool = nullptr;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());

    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    EXPECT_EQ(4, test::count_mq_dirs(kname));
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "mq, no pool", 8));
    EXPECT_EQ(1u, rec.vcpu_count());
    EXPECT_TRUE(rec.ran_on(caller));
}

// ADD_DEV NEGOTIATES the queue count: ublk_drv clamps nr_hw_queues to nr_cpu_ids and
// copies the clamped dev_info back, and the tag set it built has that many queues. So
// the reply, not the request, is what make_queues() has to serve -- serving the request
// mmaps descriptor rings for queue ids the device does not have, and ublk_ch_mmap bounds
// the mapping at nr_hw_queues and answers EINVAL, which failed start() on the first queue
// past the clamp. The clamp is on POSSIBLE cpus, which is why this asks for the transport's
// own maximum: on any host smaller than that the clamp is guaranteed to bite, and a case
// keyed on the online count could silently ask for a number the kernel grants unchanged.
//
// Gated, and CI cannot run it: it needs root and ublk_drv.
TEST_F(UblkTest, add_dev_serves_the_queue_count_the_kernel_negotiated) {
    if (skip_reason) return;
    // utils.h's MAX_QUEUES is the most this transport asks for; this file includes
    // blk.h and harness.h only, so the number is spelled out here.
    constexpr uint32_t ASKED = 64;
    uint32_t possible = possible_cpus();
    ASSERT_GT(possible, 0u) << "cannot read /sys/devices/system/cpu/possible";
    if (possible >= ASKED)
        return report_skip("this host has >= 64 possible CPUs, so ADD_DEV cannot clamp");

    UblkController::Config cfg(make_info());
    cfg.queues = ASKED;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    // the defect: this came back -1/EINVAL, from the descriptor mmap of the first queue
    // id past the clamp
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());

    // blk-mq's own directories, i.e. the kernel's answer rather than anything this
    // library recorded, and strictly fewer than what was asked for -- without that
    // second half the equality below could hold by the request never having been
    // clamped at all.
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    int mq = test::count_mq_dirs(kname);
    ASSERT_GT(mq, 0);
    EXPECT_EQ((int)possible, mq);
    EXPECT_LT((uint32_t)mq, ASKED);
    // and the device still serves on the geometry it actually got
    EXPECT_EQ(0, device_io(node, pattern(0x5a), /*verify_backend=*/true));
}

// An empty pool must degrade to the caller's vcpu, not divide by zero:
// WorkPool's cursor is `vcpu_index++ % size`, so size 0 there is a SIGFPE --
// migrate_to_pool's short-circuit is the only thing standing in the way.
TEST_F(UblkTest, empty_pool_falls_back_to_the_caller_vcpu) {
    if (skip_reason) return;
    photon::WorkPool empty(0);   // no vcpus, so no engines to match
    ASSERT_EQ(0, empty.get_vcpu_num());
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    UblkController::Config cfg(make_info());
    cfg.queues = 2;
    cfg.pool = &empty;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());

    EXPECT_EQ(0, device_io(node_of(dev), pattern(0x99), true));
    EXPECT_EQ(1u, rec.vcpu_count());
    EXPECT_TRUE(rec.ran_on(caller));
}

// check_pool_engines' integration half: the helper is unit-tested on its own, this
// proves the transport actually asks. A pool whose vcpus cannot host the serving
// coroutines is a configuration error, so start() refuses it rather than serve
// pathologically.
//
// The refusal is NOT up front here: start() has already added the kernel device,
// taken the flock and built the queues, so it arrives as a rollback whose del_dev
// discards its return value and is therefore best effort. The residue comparison
// is what turns "best effort" into something observable, and it is taken inside
// the case because the fixture's TearDown sweep runs afterwards and would clean up
// a leak before any outside check could see it.
TEST_F(UblkTest, pool_without_an_event_engine_is_refused) {
    if (skip_reason) return;
    const std::string residue_before = residue();
    photon::WorkPool bad(2);      // ev_engine defaults to 0: no engine at all
    test::RecordingFile rec(file);

    UblkController::Config cfg(make_info());
    cfg.queues = 2;
    cfg.pool = &bad;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    errno = 0;
    EXPECT_EQ(-1, dev->start(&rec));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(0u, rec.vcpu_count());
    EXPECT_EQ(residue_before, residue());
}

// Two devices on one pool must not pile onto the same vcpu: the cursor is
// pool-wide, so B's first queue continues where A's last one stopped. A
// single-threaded IO per device is enough to show it -- what matters is that
// the two vcpus differ, not how many of each device's queues got traffic.
TEST_F(UblkTest, two_devices_share_one_pool) {
    if (skip_reason) return;
    test::TestPool pool(4);
    test::RecordingFile rec_a(file);
    // device B needs its OWN backend and its OWN probe: sharing `file` would
    // let each verify read the other's writes, and sharing one RecordingFile
    // would mix the two devices' placements into one set. Declared before
    // rec_b: reverse destruction drops rec_b first, img2 second.
    test::TestImage img2;
    ASSERT_EQ(0, img2.create(IMG2_PATH, IMG_SIZE));
    DEFER(img2.release());
    test::RecordingFile rec_b(img2.file);

    UblkController::Config cfg_a(make_info());
    cfg_a.queues = 2;
    cfg_a.pool = pool;
    auto dev_a = ctl->new_device(cfg_a);
    ASSERT_NE(nullptr, dev_a);
    DEFER(delete dev_a);
    ASSERT_EQ(0, dev_a->start(&rec_a));
    DEFER(dev_a->shutdown());
    EXPECT_EQ(0, device_io(node_of(dev_a), pattern(0x11), true));

    UblkController::Config cfg_b(make_info());
    cfg_b.info.identity = std::string(TEST_IDENTITY) + "-b";
    cfg_b.queues = 2;
    cfg_b.pool = pool;
    auto dev_b = ctl->new_device(cfg_b);
    ASSERT_NE(nullptr, dev_b);
    DEFER(delete dev_b);
    ASSERT_EQ(0, dev_b->start(&rec_b));
    DEFER(dev_b->shutdown());
    // the fixture's device_io helper verifies against the fixture's `file`, so
    // device B goes through test::device_io directly with its own backend
    auto wbuf = pattern(0x22);
    test::DeviceIoOpts o;
    o.backend = img2.file;
    EXPECT_EQ(0, test::device_io(node_of(dev_b), wbuf.data(), wbuf.size(), IO_OFF, o));

    ASSERT_GE(rec_a.vcpu_count(), 1u);
    ASSERT_GE(rec_b.vcpu_count(), 1u);
    for (auto* v : rec_a.vcpus())
        EXPECT_FALSE(rec_b.ran_on(v)) << "both devices' queues landed on one vcpu";
}

TEST_F(UblkTest, fua) {
    if (skip_reason) return;
    // FUA cannot be triggered from the raw node itself: O_DSYNC degenerates
    // to a write plus a separate FLUSH. It is filesystems that put REQ_FUA on
    // writes -- jbd2 writes every ext4 journal commit record with FUA, and
    // the flag only survives to the daemon because we advertised
    // UBLK_ATTR_FUA.
    //
    // What SyncCountingFile can and cannot see now that durability is pwritev plus
    // fdatasync rather than one pwritev2(RWF_DSYNC) call: it CANNOT attribute a sync
    // to the write that asked for it. A FLUSH op produces the same fdatasync, and the
    // kernel is free to put one straight after a write, so no ordering observable from
    // the backend separates the two. The ext4 sequence below is therefore a regression
    // guard -- advertising FUA must not break a real filesystem workload, and that
    // workload's writes and syncs must reach the backend -- and not an FUA
    // discriminator. The per-request discrimination lives in
    // NbdTest.an_fua_write_is_durable_before_its_reply, where the client sets the flag
    // itself rather than leaving it to a filesystem.
    //
    // dsync_writes is the half that IS decisive, and it decides in the negative: it has
    // to stay zero, which is what keeps the pwritev2 base default from swallowing a
    // durability request here again.
    SyncCountingFile cf(file);
    UblkController::Config cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&cf));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    // control: a raw-node buffered write + fsync dispatches plain writes plus a FLUSH
    // op. Both counters have to move here, or the two comparisons after the ext4
    // sequence would be comparing a zero against a zero and reporting a pass.
    EXPECT_EQ(0, device_io(node, pattern(0xe1), /*verify_backend=*/false));
    uint64_t w0 = cf.writes.load(), d0 = cf.datasyncs.load();
    EXPECT_GT(w0, 0u);
    EXPECT_GT(d0, 0u) << "the fsync's FLUSH never reached the backend";
    EXPECT_EQ(0u, cf.dsync_writes.load());

    // the mkfs/mount/umount sequence must run off the vcpu: it does IO
    // through the device this daemon (on the vcpu) serves
    static const char MNT[] = "/tmp/photon-blk-ublk-mnt";
    int rc = -1;
    test::run_off_vcpu([&] {
        std::string mkfs = "mkfs.ext4 -q -F " + node + " >/dev/null 2>&1";
        if (::system(mkfs.c_str()) != 0) { rc = -2; return; }
        if (::mkdir(MNT, 0755) != 0 && errno != EEXIST) { rc = -2; return; }
        if (::mount(node.c_str(), MNT, "ext4", 0, nullptr) != 0) { rc = -2; return; }
        int f = ::open((std::string(MNT) + "/f").c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (f < 0) { ::umount2(MNT, MNT_DETACH); rc = errno; return; }
        auto wbuf = pattern(0xe1);
        if (::write(f, wbuf.data(), wbuf.size()) != (ssize_t)wbuf.size()) {
            int e = errno;
            ::close(f);
            ::umount2(MNT, MNT_DETACH);
            rc = e;
            return;
        }
        ::close(f);
        // EBUSY here is a reader the kernel has not released yet (the scan of the
        // just-written superblock, udev); it clears on its own, so wait for it
        int e = 0;
        for (int i = 0; i < 50 && (e = ::umount(MNT)) != 0 && errno == EBUSY; i++)
            ::usleep(100 * 1000);
        if (e != 0) { ::umount2(MNT, MNT_DETACH); rc = errno; return; }
        rc = 0;
    });
    DEFER(::rmdir(MNT));
    if (rc == -2)
        return report_skip("mkfs.ext4 or mount not available here");
    ASSERT_EQ(0, rc);
    EXPECT_GT(cf.writes.load(), w0);
    EXPECT_GT(cf.datasyncs.load(), d0);
    EXPECT_EQ(0u, cf.dsync_writes.load());
}

// The write phase the durability cases below measure: O_DIRECT writes that the
// child never asks to be persisted. StressCfg::flush is false, so this phase is the
// only source of I/O the probe's counters can describe. device_io is NOT usable here
// and the reason is the one test-vduse's write_back_when_flush_is_negotiated records:
// its consumer child fsyncs the node after every write, and on a device that
// advertised a volatile write cache that fsync arrives as a FLUSH -- so the control
// below would count one datasync and read as a failure of the thing it exists to
// rule out. For the same reason the mode stays DISJOINT (the default): SHARED's
// poison pass fsyncs unconditionally, `flush` or not. One definition here, so the
// cases cannot drift onto two different phases and compare counters that never meant
// the same thing.
static test::StressResult unpersisted_writes(const std::string& node) {
    test::StressCfg sc;
    sc.node = node;
    sc.size = IMG_SIZE;
    sc.threads = 2;
    sc.iters = 4;
    return test::stress_off_vcpu(sc);
}

// `fua` above pins the durability the kernel ASKS for. The three cases below pin the
// other half: what the device owes when the kernel has no way to ask.
//
// make_info() sets FEATURE_FLUSH, so every other case in this suite registers
// UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA and the features=0 configuration was
// entirely uncovered. Without FEATURE_FLUSH want_attrs() advertises neither cache bit,
// the kernel calls blk_queue_write_cache(q, false, false), and the block layer then
// believes every completion is already durable -- it issues no UBLK_IO_OP_FLUSH and
// sets no UBLK_IO_F_FUA. serve_req() has to make that belief true itself, which is the
// shared virtio engine's write_through (utils.h) reached from a ublk config instead of
// from a declined VIRTIO_BLK_F_FLUSH.
//
// The control comes first and is not decoration. Without it the experiment also passes
// on a build that syncs unconditionally, and an unconditional sync is the exact
// regression advertising the volatile cache exists to avoid: one extra syscall per
// write on every device in the FEATURE_FLUSH configuration, which is the default one.

// CONTROL: FEATURE_FLUSH present, so a volatile write cache is advertised and an
// ordinary WRITE's completion promises nothing about stable storage. Nothing asked for
// persistence, so nothing may have persisted.
TEST_F(UblkTest, write_back_when_flush_is_configured) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());   // FEATURE_FLUSH | DISCARD | WRITE_ZEROES
    test::BackendProbe probe(file);   // declared before dev: it does not own what it
                                      // wraps, and the device's last IO must land
                                      // while it is alive
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    test::StressResult sr = unpersisted_writes(node);
    // the success counter first: a phase that wrote nothing would satisfy every count
    // below by doing nothing at all
    ASSERT_GT(sr.ios, 0u) << sr.first_error;
    ASSERT_EQ(0, sr.failures) << sr.first_error;
    EXPECT_GT(probe.writes.load(), 0);
    EXPECT_EQ(0, probe.datasyncs.load());
    EXPECT_EQ(0, probe.syncs.load());
    // the descriptor half of the same fact: the mode is derived from the feature set
    // this config asked for and start() published, not from anything guessed later
    EXPECT_EQ(FEATURE_FLUSH, dev->get_info().negotiated & FEATURE_FLUSH);
}

// EXPERIMENT: no FEATURE_FLUSH, so no cache bit was advertised and no flush command
// exists. Every WRITE has to be durable before its completion, which makes the two
// counts equal -- an equality rather than a `> 0`, so a device that synced once and
// then stopped is caught too.
TEST_F(UblkTest, write_through_when_flush_is_not_configured) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.info.features = 0;   // nothing asked for, so nothing advertised
    test::BackendProbe probe(file);
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    test::StressResult sr = unpersisted_writes(node);
    ASSERT_GT(sr.ios, 0u) << sr.first_error;
    ASSERT_EQ(0, sr.failures) << sr.first_error;
    EXPECT_GT(probe.writes.load(), 0);
    EXPECT_EQ(probe.writes.load(), probe.datasyncs.load());
    EXPECT_EQ(0, probe.syncs.load());
    EXPECT_EQ(0ull, dev->get_info().negotiated & FEATURE_FLUSH);
}

// The failure half of the experiment, and the only guard on "a persist that failed must
// not be reported as a completed write". harness.h's fail_syncs still COUNTS the
// attempt, so the two counters separate "tried and failed" from "never tried" -- and
// that distinction is the whole case: a device that skipped the sync would leave both
// at 0 and hand the consumer a success for bytes that are in the backend's page cache
// and nowhere else. The completion is the device's word that the bytes are durable, so
// the word has to be withdrawn, and a ublk case can only see the withdrawal as the
// consumer child's own failed pwrite.
TEST_F(UblkTest, a_failed_write_through_persist_fails_the_write) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.info.features = 0;   // the mode where an ordinary WRITE owes the persist
    test::BackendProbe probe(file);
    probe.fail_syncs = true;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    test::StressResult sr = unpersisted_writes(node);
    // The write REACHED the backend and its persist was ASKED FOR -- one of each per
    // thread, because the first failure ends that thread's phase. `writes` is also the
    // non-vacuity guard: without it an open() that never got a node would satisfy every
    // count below by doing nothing at all.
    EXPECT_GT(probe.writes.load(), 0);
    EXPECT_EQ(probe.writes.load(), probe.datasyncs.load());
    EXPECT_EQ(0, probe.syncs.load());
    // ... and the failure reached the consumer as a failed pwrite, not as a completion
    // that claimed durable bytes. ios counts only validated write+read-back pairs, so 0
    // says no write was accepted.
    EXPECT_GT(sr.failures, 0);
    EXPECT_EQ(0u, sr.ios);
}

// The three cases above are about an ordinary WRITE. These three are the same question one
// operation over, and the answer used to be different: WRITE_ZEROES completes as soon as
// zero_fill() returns, which for a buffered backend means the zeroes -- whether they came
// from zero_range's hole punch or from the fallback's pwritev of a zero buffer -- can still
// be sitting in the page cache when the completion goes back. A completion is the device's
// word that the bytes are where it promised, and in the write-through mode the kernel has no
// way to ask again: with neither cache bit advertised it strips REQ_PREFLUSH and, FUA being
// unsupported, REQ_FUA before the request reaches us and sends no compensating flush, so
// that word was the only promise made.
//
// DISCARD is NOT here and that is not an omission either: Linux never attaches a durability
// ask to a discard (blk_alloc_discard_bio() in block/blk-lib.c allocates REQ_OP_DISCARD with
// neither flag; Linux v7.2.3), so a discard's completion has never been a durability promise
// and there is nothing for write_through to make true. serve_req says the same at its own case.
//
// Same control/experiment/failure shape as the write trio, and the same reason for it: without
// the control an unconditional sync passes all three, and an unconditional sync is the exact
// regression advertising the volatile cache exists to avoid.

// CONTROL: FEATURE_FLUSH present, so a volatile write cache is advertised and a zeroing's
// completion promises nothing about stable storage. Nothing asked for persistence, so nothing
// may have persisted.
TEST_F(UblkTest, write_zeroes_is_write_back_when_flush_is_configured) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.info.features = FEATURE_FLUSH | FEATURE_WRITE_ZEROES;
    test::BackendProbe probe(file);   // declared before dev: it does not own what it wraps,
                                      // and the device's last IO must land while it is alive
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    // Attribution first, and it is what makes the counts below mean anything: if the queue
    // advertised no zeroing offload, BLKZEROOUT would be served by the block layer writing
    // zero pages and this case would have measured the ordinary WRITE path instead.
    uint64_t wz = node_write_zeroes_bytes(node);
    ASSERT_NE(UINT64_MAX, wz) << "no zeroing limit to read, so the phase below is unattributed";
    ASSERT_GT(wz, 0u) << "the queue advertises no zeroing offload";

    ASSERT_EQ(0, one_write_zeroes(node, file, ZERO_OFF, ZERO_LEN));
    // the non-vacuity guard: a zeroing that reached nothing would satisfy every count below
    // by doing nothing at all
    EXPECT_TRUE(backend_range_is_zero(file, ZERO_OFF, ZERO_LEN))
        << "the zeroing never reached the backend";
    EXPECT_EQ(0, probe.datasyncs.load());
    EXPECT_EQ(0, probe.syncs.load());
    EXPECT_EQ(FEATURE_FLUSH, dev->get_info().negotiated & FEATURE_FLUSH);
}

// EXPERIMENT: no FEATURE_FLUSH, so no cache bit was advertised, no flush command exists and
// no FUA can be set. One zeroing has to be durable before its completion, which makes the
// count exactly one -- an equality rather than a `> 0`, so a device that synced for some
// other reason, or synced twice, is caught too.
TEST_F(UblkTest, write_zeroes_is_write_through_when_flush_is_not_configured) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.info.features = FEATURE_WRITE_ZEROES;   // nothing asked for FLUSH, so nothing advertised
    test::BackendProbe probe(file);
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    uint64_t wz = node_write_zeroes_bytes(node);
    ASSERT_NE(UINT64_MAX, wz) << "no zeroing limit to read, so the phase below is unattributed";
    ASSERT_GT(wz, 0u) << "the queue advertises no zeroing offload";

    ASSERT_EQ(0, one_write_zeroes(node, file, ZERO_OFF, ZERO_LEN));
    EXPECT_TRUE(backend_range_is_zero(file, ZERO_OFF, ZERO_LEN))
        << "the zeroing never reached the backend";
    EXPECT_EQ(1, probe.datasyncs.load());
    EXPECT_EQ(0, probe.syncs.load());   // fdatasync, not the heavier fsync
    EXPECT_EQ(0ull, dev->get_info().negotiated & FEATURE_FLUSH);
}

// The failure half, and the only guard on "a zeroing whose persist failed must not be
// reported as durable". harness.h's fail_syncs still COUNTS the attempt, so the two counters
// separate "tried and failed" from "never tried" -- and that distinction is the whole case:
// a device that skipped the sync would leave both at 0 and hand the consumer a success for
// zeroes that are in the backend's page cache and nowhere else. The withdrawal is visible
// only as the consumer's own failed BLKZEROOUT.
TEST_F(UblkTest, a_failed_write_zeroes_persist_fails_the_zeroing) {
    if (skip_reason) return;
    UblkController::Config cfg(make_info());
    cfg.info.features = FEATURE_WRITE_ZEROES;   // the mode where a zeroing owes the persist
    test::BackendProbe probe(file);
    probe.fail_syncs = true;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);

    uint64_t wz = node_write_zeroes_bytes(node);
    ASSERT_NE(UINT64_MAX, wz) << "no zeroing limit to read, so the phase below is unattributed";
    ASSERT_GT(wz, 0u) << "the queue advertises no zeroing offload";

    errno = 0;
    int rc = one_write_zeroes(node, file, ZERO_OFF, ZERO_LEN);
    EXPECT_EQ(EIO, rc) << "a zeroing whose persist failed was completed as if it were durable";
    // the persist was ASKED FOR, which is what separates this from a skipped one. The block
    // layer falls back to writing zero pages on an -EOPNOTSUPP, and before 7.0 on any other
    // error too (block/blk-lib.c), so on those kernels the zero-page retry asks for the
    // persist a second time and fails the same way: at least one attempt, never a success.
    EXPECT_GE(probe.datasyncs.load(), 1);
    EXPECT_EQ(0, probe.syncs.load());
}

// One controller = one scope. This one builds a SECOND controller on a custom dir
// and checks that its device and its orphan list agree on it, while the fixture's
// controller -- on SUITE_LOCKS -- sees neither.
TEST_F(UblkTest, custom_lock_dir) {
    if (skip_reason) return;
    static const char LOCKS[] = "/tmp/photon-blk-ublk-test-locks";
    ::system(("rm -rf " + std::string(LOCKS)).c_str());

    // No default directory to fall back on: a null or empty one is a refusal. What
    // this pins is that the two independent scopes below really are two, rather
    // than one shared default that both controllers happen to name.
    errno = 0;
    EXPECT_EQ(nullptr, new_ublk_controller(nullptr));
    EXPECT_EQ(EINVAL, errno);
    errno = 0;
    EXPECT_EQ(nullptr, new_ublk_controller(""));
    EXPECT_EQ(EINVAL, errno);

    // The bound is enforced at construction, not by silent truncation: a truncated
    // copy would be a DIFFERENT directory, the exact divergence a controller exists
    // to make impossible. 256 is utils.h's internal SCOPE_DIR_BUF, which the tests
    // do not include.
    std::string too_long = std::string("/tmp/") + std::string(256, 'x');
    errno = 0;
    EXPECT_EQ(nullptr, new_ublk_controller(too_long.c_str()));
    EXPECT_EQ(ENAMETOOLONG, errno);

    auto ctl2 = new_ublk_controller(LOCKS);
    ASSERT_NE(nullptr, ctl2);
    DEFER(delete ctl2);

    std::string node;
    uint32_t id;
    IBlkDevice* dev = nullptr;
    // deleted at the end, after the device is gone: a detached object's shutdown()
    // re-attaches to settle the device first, which would adopt -- and remove --
    // the orphan this test is about to look at
    DEFER(delete dev);
    const bool exit_only = quiesces_on_close_checked() == 0;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev, exit_only};
        UblkController::Config cfg(make_info());
        cfg.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg.mgmt_timeout = 1'000'000;
        dev = ctl2->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        ASSERT_EQ(0, dev->start(file));   // acquire_lock mkdirs the dir itself
        node = node_of(dev);
        id = node_dev_id(node.c_str());
        ASSERT_NE(UINT32_MAX, id);
        // the lock landed exactly in the custom dir; a previous test may have
        // left a stale SUITE_LOCKS lock file behind for this (reused) id, which
        // would fool the SUITE_LOCKS probe below -- remove it
        std::string lp = std::string(LOCKS) + "/ublk-" + std::to_string(id) + ".lock";
        EXPECT_EQ(0, ::access(lp.c_str(), F_OK));
        ::unlink((std::string(SUITE_LOCKS) + "/ublk-" + std::to_string(id) + ".lock").c_str());

        ASSERT_EQ(0, dev->detach(true));   // the lock is free from here on
    }
    ASSERT_TRUE(listed_as_orphan(ctl2, id));

    // visible through the custom dir, invisible through SUITE_LOCKS
    bool found = false;
    for (auto& i : ctl2->list_orphans())
        if (i.identity == std::to_string(id)) found = true;
    EXPECT_TRUE(found);
    for (auto& i : ctl->list_orphans())
        EXPECT_NE(std::to_string(id), i.identity);

    // sweep_orphans probes only SUITE_LOCKS, so this test must remove
    // its own device: re-attach through the same controller and shut down
    UblkController::Config cfg2(make_info());
    cfg2.dev_id = id;
    auto dev2 = ctl2->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    ASSERT_EQ(0, dev2->start(file));
    ASSERT_EQ(0, dev2->shutdown());
    EXPECT_NE(0, ::access(node.c_str(), F_OK));
}

TEST_F(UblkTest, timeout_knobs) {
    if (skip_reason) return;
    // mgmt_timeout bounds shutdown()'s TRY_STOP retry window against a
    // persistent holder
    UblkController::Config cfg(make_info());
    cfg.mgmt_timeout = 100ull * 1000;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    std::string node = node_of(dev);

    // The retry half below is only expressible where the kernel can ANSWER "is it
    // held": without TRY_STOP_DEV the stop waits for the opener inside STOP_DEV, and
    // this case is the opener -- the deadlock CI sat in for the whole ctest timeout
    // (reproduced on a 6.6-capability VM). The quiesce half does not depend on it.
    if (dev->get_info().shutdown_refusal == BlkShutdownRefusal::RefusesWhenAttached) {
        int fd = -1;
        test::run_off_vcpu([&] { fd = ::open(node.c_str(), O_RDONLY); });
        ASSERT_GE(fd, 0);

        auto t0 = std::chrono::steady_clock::now();
        errno = 0;
        EXPECT_EQ(-1, dev->shutdown());
        EXPECT_EQ(EBUSY, errno);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
        EXPECT_GE(ms, 50);      // it retried, not failed on the first EBUSY
        EXPECT_LT(ms, 1500);    // the 100ms knob, not the 2s default

        ::close(fd);
        ASSERT_EQ(0, dev->shutdown());
    } else {
        report_skip("no TRY_STOP_DEV on this kernel: the mgmt_timeout half cannot be exercised; the quiesce half still runs");
    }

    // detach() keeps the registration and the kernel quiesces asynchronously; the
    // device then turns into a listed orphan, which is what a recovery loop adopts.
    // (This half used to zero the quiesce budget so detach() would decline the wait.
    // That knob is folded into mgmt_timeout, where 0 means "refuse to wait at all"
    // -- a value no start() could survive -- so the default budget is used here.)
    uint32_t id = UINT32_MAX;
    IBlkDevice* dev2 = nullptr;
    DEFER(delete dev2);   // the device is gone by then: dev3 removed it
    const bool exit_only = quiesces_on_close_checked() == 0;
    {
        test::TestPool pool(1);
        DeleteBeforePoolExit with_pool{dev2, exit_only};
        UblkController::Config cfg2(make_info());
        cfg2.pool = exit_only ? (photon::WorkPool*)pool : nullptr;
        cfg2.mgmt_timeout = 100ull * 1000;
        dev2 = ctl->new_device(cfg2);
        ASSERT_NE(nullptr, dev2);
        ASSERT_EQ(0, dev2->start(file));
        id = node_dev_id(node_of(dev2).c_str());
        ASSERT_NE(UINT32_MAX, id);
        ASSERT_EQ(0, dev2->detach(true));
    }
    bool orphaned = false;
    for (int i = 0; i < 500 && !orphaned; i++) {
        for (auto& r : ctl->list_orphans())
            if (r.identity == std::to_string(id)) orphaned = true;
        if (!orphaned)
            photon::thread_usleep(10 * 1000);
    }
    EXPECT_TRUE(orphaned);
    UblkController::Config cfg3(make_info());
    cfg3.dev_id = id;
    auto dev3 = ctl->new_device(cfg3);
    ASSERT_NE(nullptr, dev3);
    DEFER(delete dev3);
    ASSERT_EQ(0, dev3->start(file));
    ASSERT_EQ(0, dev3->shutdown());
}

// BlkConfig::spin_us has three modes that select what the pump does when idle:
//   0          — block immediately (zero idle CPU)
//   UINT32_MAX — spin forever (lowest latency, burns a vCPU)
//   other      — spin for that many µs after last work, then block
// All three must produce correct I/O; a broken predicate (wrong comparison,
// dropped UINT32_MAX case) will hang or fail in at least one mode.
TEST_F(UblkTest, spin_us_modes) {
    if (skip_reason) return;
    const uint32_t modes[] = {0, UINT32_MAX, 50000};
    for (uint32_t sp : modes) {
        UblkController::Config cfg(make_info());
        cfg.spin_us = sp;
        auto dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev) << "spin_us=" << sp;
        DEFER(delete dev);
        ASSERT_EQ(0, dev->start(file)) << "spin_us=" << sp;
        DEFER(dev->shutdown());
        std::string node = node_of(dev);
        ASSERT_FALSE(node.empty()) << "spin_us=" << sp;
        EXPECT_EQ(0, device_io(node, pattern((uint8_t)(sp & 0xff)), true))
            << "I/O failed under spin_us=" << sp;
        dev->shutdown();
    }
}

// spin_us' finite mode is documented as busy-polling for that many microseconds AFTER
// THE LAST COMPLETION, then blocking. The queue pump cannot witness a completion itself:
// CascadingEventEngine::wait_for_events returns the number of fd-interest events it
// delivered, and a queue ring registers none -- every cqe it reaps belongs to a parked
// tag coroutine, which it resumes without counting anything. So the return value it used
// to key the window on was always 0 here, the window opened once at queue setup and never
// again, and a queue that had served I/O a second ago was already blocking. The tags now
// stamp the queue's window themselves; this measures the CONTRACT rather than the counter.
//
// The oracle is this thread's CPU time, and the case is built so that the pump is on this
// thread: an idle pump past its window blocks and costs it nothing, while one whose window
// a completion just rearmed busy-polls and costs it nearly the whole wall second. The
// placement that makes the clock valid is asserted below, not assumed.
//
// Gated, and CI cannot run it: it needs root and ublk_drv.
TEST_F(UblkTest, finite_spin_rearms_after_a_completion) {
    if (skip_reason) return;
    constexpr uint64_t SPIN_US = 3 * 1000 * 1000;
    test::RecordingFile rec(file);
    UblkController::Config cfg(make_info());
    cfg.pool = nullptr;   // the queue's pump and tags then live on THIS thread
    cfg.spin_us = (uint32_t)SPIN_US;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());
    std::string node = node_of(dev);
    ASSERT_FALSE(node.empty());

    // Phase 1 -- the control. Idle past the window that opens at queue setup, then
    // measure. A rearmed pump and one that never rearmed are BOTH blocking here, so what
    // this establishes is that the oracle can read "not spinning" at all: that spin_us is
    // not being honoured as UINT32_MAX, and that nothing else on this thread burns CPU.
    // The quiet loop is not decoration -- udev's probe of a fresh block device is I/O like
    // any other and stamps the window, so a fixed sleep could measure a spin the pump is
    // entitled to be in. Bounded, and a host that will not leave the node alone fails the
    // assertion below rather than looping.
    photon::thread_usleep(SPIN_US + 2 * 1000 * 1000);
    uint64_t idle_ms = 0;
    for (int i = 0; i < 20; i++) {
        idle_ms = thread_cpu_ms_during(500);
        if (idle_ms < 100)
            break;   // quiet: the pump is blocking, which is what this phase measures
    }

    // Phase 2 -- one completion through the device, then measure inside the window that
    // completion must have rearmed. The ASSERT is also the non-vacuity control on this
    // phase: no I/O would mean no completion and nothing to rearm with.
    ASSERT_EQ(0, device_io(node, pattern(0x5a), /*verify_backend=*/true));
    uint64_t spin_ms = thread_cpu_ms_during(1000);

    // The serving coroutines really ran on this thread, which is the whole licence for
    // reading a per-thread clock as a statement about the pump.
    EXPECT_EQ(1u, rec.vcpu_count());
    EXPECT_TRUE(rec.ran_on(photon::get_vcpu()));

    EXPECT_LT(idle_ms, 200u) << "the pump never blocked, so the spin_ms below measured nothing";
    EXPECT_GT(spin_ms, 500u) << "the pump did not rearm its spin window after the completion";
}

}  // namespace blk
}  // namespace photon

int main(int argc, char** argv) {
    // A consumer child is this binary re-executed with a sentinel in argv[1]:
    // dispatch it before photon::init() and before gtest sees that argument. The
    // daemon body goes in first: the child is this same binary, and dispatches it.
    photon::blk::test::consumer_set_suite_body(&photon::blk::shutdown_daemon_body);
    int cons = photon::blk::test::consumer_child_main(argc, argv);
    if (cons != photon::blk::test::CONS_NOT_A_CHILD)
        return cons;
    if (photon::init(photon::blk::test::TEST_EVENT_ENGINE,
                     photon::blk::test::TEST_IO_ENGINE))
        return -1;
    DEFER(photon::fini());
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
