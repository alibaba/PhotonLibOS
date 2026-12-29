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

// Implementations of the harness.h helpers. Test-local: every blk test target
// compiles this file (see blk/test/CMakeLists.txt); it is not part of the
// library and not installed.

#include "harness.h"

#include "../utils.h"                     // blk::run_off_vcpu

#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>   // report() logs a std::string
#include <photon/common/utility.h>          // DEFER
#include <photon/fs/localfs.h>              // TestImage
#include <photon/thread/thread.h>           // thread_usleep, now

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>              // __NR_close_range, see drop_inherited_fds
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>            // _NSGetExecutablePath: no /proc there
#endif

// POSIX names this but leaves the declaration to the implementation, and not
// every <unistd.h> supplies it.
extern char** environ;

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>

#ifndef O_DIRECT
#define O_DIRECT 0   // macOS has none; the node transports are Linux-only, and
                     // test-nbd.cpp compiles this file on every platform
#endif

namespace photon {
namespace blk {
namespace test {

// ---------------------------------------------------------------------------
// file-local helpers
// ---------------------------------------------------------------------------

namespace {

constexpr uint32_t STRESS_CANON_TID = 0xffffffffu;

// DISJOINT mode: content owned by one thread, so a read-back must match the
// reader's own (tid, seq) exactly.
uint32_t stress_fill(uint32_t tid, uint32_t seq) {
    return ((tid * 31 + seq * 7 + 1) & 0xff) | 1;   // never 0: zeros = a hole
}

// SHARED mode: content is a function of the slot ONLY, never of the writer, so
// concurrent writes to one slot are byte-identical and ANY interleaving of
// them is a valid outcome. Without that, reading back another writer's block
// (or a mix of two writers' blocks) is legitimate block-layer behavior and
// would be indistinguishable from corruption.
uint32_t stress_canon_fill(uint64_t off, uint32_t len) {
    uint64_t h = (off >> 12) * 0x9e3779b97f4a7c15ull + (uint64_t)len * 0x2545f4914f6cdd1dull;
    return (uint32_t)((h >> 32) & 0xfe) | 1;
}

uint64_t stress_now_us() {
    struct timespec ts;
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

// The two modes share their bookkeeping, so it lives here: the workers only
// report IOs, bytes and the first error.
struct StressCounters {
    std::atomic<uint64_t> ios{0}, bytes{0};
    std::atomic<int> failures{0};
    // The claim on errbuf, not a lock around it. Two workers can fail at the same
    // instant -- an absent node makes every worker's open fail -- and a plain
    // `if (errbuf[0]) return;` in front of the snprintf is a data race in the C++
    // sense even though its outcome looks harmless: both can pass the test and both
    // can then write the same bytes. Claiming a flag first leaves exactly one writer,
    // which keeps the first-writer-wins reading `first_error` has always had.
    // errbuf itself needs no synchronisation: it is written only by the claimer and
    // read only after every worker has been joined.
    //
    // Not a photon::mutex: these are std::threads inside a posix_spawn'ed child doing
    // raw ::pwrite, and photon may not be initialised there at all.
    std::atomic<bool> noted{false};
    char errbuf[320] = {};
    void note(const std::string& msg, uint64_t a = 0, uint64_t b = 0) {
        bool unclaimed = false;
        if (!noted.compare_exchange_strong(unclaimed, true))
            return;
        snprintf(errbuf, sizeof(errbuf), "%s (a=%llu b=%llu)", msg.c_str(),
                 (unsigned long long)a, (unsigned long long)b);
    }
};

int stress_open(const StressCfg& c, StressCounters& cnt) {
    int fd = open_node(c.node, O_RDWR | (c.direct ? O_DIRECT : 0));
    if (fd < 0 && c.direct && (errno == EINVAL || errno == EOPNOTSUPP))
        fd = open_node(c.node, O_RDWR);   // this node rejects O_DIRECT
    if (fd < 0) {
        cnt.note(std::string("open failed: ") + strerror(errno), (uint64_t)errno);
        cnt.failures++;
    }
    return fd;
}

// DISJOINT: thread t owns [base + t*region, +region) and mixes block sizes, so
// every read-back must return its own last write -- any other owner, offset or
// fill is a misrouted or torn IO.
StressResult stress_disjoint(const StressCfg& c, uint64_t span) {
    StressResult res;
    StressCounters cnt;
    static const size_t SIZES[] = {4096, 16384, 65536, 262144};
    std::vector<size_t> sizes;
    for (auto s : SIZES)
        if (s <= c.max_block) sizes.push_back(s);
    if (sizes.empty()) sizes.push_back(4096);

    uint64_t region = (span / (uint64_t)c.threads) & ~(uint64_t)4095;
    if (region < sizes.back() || region < sizeof(StressBlockHdr) + 8) {
        res.failures = 1;
        res.first_error = "the per-thread region is too small for the block sizes";
        return res;
    }

    std::vector<std::thread> ths;
    for (int t = 0; t < c.threads; t++)
        ths.emplace_back([&, t] {
            StressRnd rnd((c.seed ? c.seed : 0x9e3779b9u) ^ ((uint64_t)t * 0x2545f491u));
            int fd = stress_open(c, cnt);
            if (fd < 0) return;
            size_t cap = sizes.back();
            void* wbuf = nullptr;
            void* rbuf = nullptr;
            if (posix_memalign(&wbuf, 4096, cap) || posix_memalign(&rbuf, 4096, cap)) {
                cnt.note(std::string("posix_memalign failed: ") + strerror(errno));
                cnt.failures++;
                ::close(fd);
                return;
            }
            uint64_t base = c.base_off + (uint64_t)t * region;
            for (int i = 0; i < c.iters; i++) {
                size_t bs = std::min<size_t>(sizes[rnd.below(sizes.size())], region);
                uint64_t off = base + rnd.below((region - bs) / 4096 + 1) * 4096;
                stress_format(wbuf, bs, off, (uint32_t)t, (uint32_t)i + 1);
                if (::pwrite(fd, wbuf, bs, (off_t)off) != (ssize_t)bs) {
                    cnt.note(std::string("pwrite failed: ") + strerror(errno), off, bs);
                    cnt.failures++;
                    break;
                }
                if (c.flush && (i % 8) == 7 && ::fsync(fd) < 0) {
                    cnt.note(std::string("fsync failed: ") + strerror(errno), off, bs);
                    cnt.failures++;
                    break;
                }
                memset(rbuf, 0, bs);
                if (::pread(fd, rbuf, bs, (off_t)off) != (ssize_t)bs) {
                    cnt.note(std::string("pread failed: ") + strerror(errno), off, bs);
                    cnt.failures++;
                    break;
                }
                uint32_t tid = 0, seq = 0;
                int v = stress_validate(rbuf, bs, off, &tid, &seq);
                if (v == 0 && (tid != (uint32_t)t || seq != (uint32_t)i + 1))
                    v = EILSEQ;   // another thread's block inside OUR region
                if (v != 0) {
                    cnt.note(std::string("read-back does not validate: ") + strerror(v) +
                             " (owner tid=" + std::to_string(tid) + " seq=" +
                             std::to_string(seq) + ")", off, bs);
                    cnt.failures++;
                    break;
                }
                cnt.ios++;
                cnt.bytes += bs;
            }
            free(wbuf);
            free(rbuf);
            ::close(fd);
        });
    for (auto& th : ths) th.join();

    res.ios = cnt.ios.load();
    res.bytes = cnt.bytes.load();
    res.failures = cnt.failures.load();
    res.first_error = cnt.errbuf;
    return res;
}


// SHARED: one grid of fixed-size canonical slots that every thread hammers.
// The grid is poisoned first, so a lost first write is caught; afterwards all
// writes to a slot are byte-identical, which is what makes a read-back
// verifiable under unrestricted overlap.
StressResult stress_shared(const StressCfg& c, uint64_t span) {
    StressResult res;
    StressCounters cnt;
    size_t slot = (size_t)(c.max_block & ~(size_t)4095);
    if (slot < sizeof(StressBlockHdr) + 8) {
        res.failures = 1;
        res.first_error = "the slot size is too small for a block header";
        return res;
    }
    // bound the grid: the poison pass writes all of it, and contention wants
    // more threads than slots, not more slots
    uint64_t nslots = std::min<uint64_t>(span / slot, 32);
    if (nslots < 2) {
        res.failures = 1;
        res.first_error = "the span holds fewer than two slots";
        return res;
    }

    void* wbuf = nullptr;
    void* rbuf = nullptr;
    if (posix_memalign(&wbuf, 4096, slot) || posix_memalign(&rbuf, 4096, slot)) {
        res.failures = 1;
        res.first_error = std::string("posix_memalign failed: ") + strerror(errno);
        free(wbuf);
        free(rbuf);
        return res;
    }
    stress_format_poison(wbuf, slot);
    int fd = stress_open(c, cnt);
    if (fd >= 0) {
        for (uint64_t k = 0; k < nslots; k++) {
            off_t off = (off_t)(c.base_off + k * slot);
            if (::pwrite(fd, wbuf, slot, off) != (ssize_t)slot) {
                cnt.note(std::string("poison pwrite failed: ") + strerror(errno),
                         (uint64_t)off, slot);
                cnt.failures++;
                break;
            }
        }
        if (::fsync(fd) < 0 && !cnt.failures) {
            cnt.note(std::string("poison fsync failed: ") + strerror(errno));
            cnt.failures++;
        }
        ::close(fd);
    }
    if (cnt.failures.load()) {
        res.failures = cnt.failures.load();
        res.first_error = cnt.errbuf;
        free(wbuf);
        free(rbuf);
        return res;
    }

    std::vector<std::thread> ths;
    for (int t = 0; t < c.threads; t++)
        ths.emplace_back([&, t] {
            StressRnd rnd((c.seed ? c.seed : 0x2545f491u) ^ ((uint64_t)t * 0x9e3779b9u));
            int myfd = stress_open(c, cnt);
            if (myfd < 0) return;
            void* wb = nullptr;
            void* rb = nullptr;
            if (posix_memalign(&wb, 4096, slot) || posix_memalign(&rb, 4096, slot)) {
                cnt.note(std::string("posix_memalign failed: ") + strerror(errno));
                cnt.failures++;
                ::close(myfd);
                return;
            }
            for (int i = 0; i < c.iters; i++) {
                uint64_t off = c.base_off + rnd.below(nslots) * slot;
                stress_format_canonical(wb, slot, off);
                if (::pwrite(myfd, wb, slot, (off_t)off) != (ssize_t)slot) {
                    cnt.note(std::string("pwrite failed: ") + strerror(errno), off, slot);
                    cnt.failures++;
                    break;
                }
                if (c.flush && (i % 8) == 7 && ::fsync(myfd) < 0) {
                    cnt.note(std::string("fsync failed: ") + strerror(errno), off, slot);
                    cnt.failures++;
                    break;
                }
                memset(rb, 0, slot);
                if (::pread(myfd, rb, slot, (off_t)off) != (ssize_t)slot) {
                    cnt.note(std::string("pread failed: ") + strerror(errno), off, slot);
                    cnt.failures++;
                    break;
                }
                // concurrent writers of this slot produce identical bytes, so
                // an exact match is required -- anything else is the device's
                if (memcmp(wb, rb, slot) != 0) {
                    cnt.note(stress_diagnose(rb, slot, off), off, slot);
                    cnt.failures++;
                    break;
                }
                cnt.ios++;
                cnt.bytes += slot;
            }
            free(wb);
            free(rb);
            ::close(myfd);
        });
    for (auto& th : ths) th.join();

    free(wbuf);
    free(rbuf);
    res.ios = cnt.ios.load();
    res.bytes = cnt.bytes.load();
    res.failures = cnt.failures.load();
    res.first_error = cnt.errbuf;
    return res;
}

}  // namespace

// ---------------------------------------------------------------------------
// off-vcpu primitives
// ---------------------------------------------------------------------------

void run_off_vcpu(TempDelegate<void> fn) {
    // The hop exists so a blocking callable does not stall the vcpu that has to
    // serve the IO it is waiting on. A caller with no photon thread has no vcpu
    // to stall -- and cannot take the hop either. blk::run_off_vcpu hands the
    // result back on a photon::semaphore, and semaphore::wait writes through
    // photon::CURRENT to record what this waiter wants before it tests whether the
    // count is already available. CURRENT is a null __thread pointer in a thread
    // photon never initialized, so the hand-back dereferences null rather than
    // waiting, and a count that was already signalled does not save it: the write
    // comes first. Reading CURRENT in the guard below is safe: it takes the
    // pointer's value and dereferences nothing.
    if (!photon::CURRENT) {
        fn();
        return;
    }
    // qualified: unqualified lookup from photon::blk::test finds THIS function
    blk::run_off_vcpu([&] { fn(); return 0; });
}

int open_node(const std::string& node, int mode, int tries) {
    int fd = -1;
    for (int i = 0; i < tries; i++) {
        fd = ::open(node.c_str(), mode);
        if (fd >= 0 || errno != ENXIO)
            break;
        ::usleep(5000);
    }
    return fd;
}

std::string sh_off_vcpu(const std::string& cmd, int* rc) {
    std::string out;
    int code = -1;
    run_off_vcpu([&] {
        FILE* p = ::popen(cmd.c_str(), "r");
        if (!p) return;
        char buf[4096];
        size_t n;
        while ((n = ::fread(buf, 1, sizeof(buf), p)) > 0)
            out.append(buf, n);
        code = ::pclose(p);
    });
    if (rc) *rc = code;
    return out;
}

// ---------------------------------------------------------------------------
// consumer-side process isolation
// ---------------------------------------------------------------------------

// argv[1] of a consumer child: the sentinel every suite's main() dispatches on,
// ahead of photon::init() and of InitGoogleTest(). Not file-local, because a case
// that spawns a consumer child of its own has to spell it -- and spelling it
// wrong is not a failure the child reports. A child that does not see the
// sentinel is this suite running again inside a child, and every case in it that
// spawns one of its own does the same.
const char CONS_CHILD_ARG[] = "--photon-blk-consumer";

namespace {

constexpr uint32_t CONSUMER_MAGIC = 0x434f4e53u;   // "CONS"

// The fd the result channel arrives on. Both sides of the spawn agree on it here;
// the number also travels in argv, so the child does not have to.
constexpr int CONS_CHANNEL_FD = 3;

// The body a suite installed for CONS_MODE_SUITE, or null. One slot and not a table:
// a suite binary is one suite, and a second body would be a second mode tag whose only
// difference is which of them the argv names. Read in the child (which installed it in
// its own main(), before consumer_child_main() ran) and in the parent, which refuses to
// spawn without one -- so a null here is never a silent "nothing to do".
ConsumerSuiteBody g_suite_body = nullptr;

// The exit code a spawn leaves behind when the exec itself failed: the child
// never became our program, so it never mapped the channel and there is no
// report to read. 127 cannot be confused with a verdict, because a verdict
// always comes with the magic written.
constexpr int CONS_EXIT_EXEC_FAILED = 127;

// A stress phase is not one IO: it is `threads` workers each doing `iters`
// write+read-back pairs against a device this very process is serving. Measured
// across every phase the suites run, the slowest is 0.6 s, so this is a budget
// three orders of magnitude above the work -- not the single-IO one, and not a
// tight one either, because a budget that expires mid-phase abandons a child
// still holding the node. That is the outcome the isolation exists to make
// survivable rather than to make cheap, so it is worth waiting to avoid.
constexpr uint64_t CONSUMER_STRESS_TIMEOUT_US = 10ull * 60 * 1000 * 1000;

// The channel's layout, derived from (mode, len) by the ONE function below, which
// is what both sides call -- the parent with the mode and length it is handing
// over, the child with the mode and length from its argv. Everything is
// page-aligned: an O_DIRECT consumer gets buffers it can hand to the kernel as
// they are.
size_t page_align(size_t n) {
    return (n + 4095) & ~(size_t)4095;
}
// The stress POD's offset, aligned for its widest member: ConsumerReport is 20
// bytes, so without this a uint64_t field of it would sit on a 4-byte boundary.
size_t channel_stress_off() {
    constexpr size_t A = alignof(ConsumerStressReport);
    return (sizeof(ConsumerReport) + A - 1) & ~(A - 1);
}
// The writer POD's, after both of the PODs it follows and aligned the same way.
size_t channel_writer_off() {
    constexpr size_t A = alignof(ConsumerWriterReport);
    size_t end = channel_stress_off() + sizeof(ConsumerStressReport);
    return (end + A - 1) & ~(A - 1);
}
// All three report PODs share this one region, in every mode. Reserving the two a
// given child never writes costs it nothing: the three together are still well
// under the page this region was already rounded up to. Derived from the offsets
// rather than from a sum of the sizes, because the offsets are the thing the two
// sides have to agree on and a sum of sizes silently drops the alignment padding
// in front of a POD that follows a narrower one.
size_t channel_report_bytes() {
    return page_align(channel_writer_off() + sizeof(ConsumerWriterReport));
}
// A stress child allocates its own IO buffers -- each of its workers
// posix_memaligns a pair -- so the channel carries no payload for it.
size_t channel_io_bytes(int mode, size_t len) {
    switch (mode) {
    // Named, and not "every mode except the two that do have a payload": a mode
    // added later then lands on the payload side by default, which is the side
    // that fails loudly (its child maps more channel than the parent sized).
    case CONS_MODE_STRESS:
        return 0;
    case CONS_MODE_WRITER:   // posix_memaligns the block it hammers, same reason
        return 0;
    default:
        // CONS_MODE_SUITE lands here and gets the report page alone, because its
        // `len` is 0 on both sides by construction: decode_child_argv() fills in no
        // field past the channel fd for a suite tag, and consumer_spawn_suite() asks
        // for the layout with a length of 0. A suite body that needed a payload would
        // have to be a built-in mode, which is the point of leaving it at 0.
        return page_align(len);
    }
}

// NSDMI on every member: a layout whose value is wrong misplaces every offset in
// the channel, so no instance of this may ever exist uninitialized.
struct ChannelLayout {
    size_t report_bytes = 0;   // the region holding all three report PODs
    size_t stress_off = 0;     // ConsumerStressReport, inside that region
    size_t writer_off = 0;     // ConsumerWriterReport, inside that region
    size_t wbuf_off = 0;       // the caller's write payload
    size_t rbuf_off = 0;       // the child's read-back
    size_t io_bytes = 0;       // each of those two; 0 in stress and writer modes
    size_t total = 0;          // what ftruncate() and both mmap() calls take
};
ChannelLayout channel_layout(int mode, size_t len) {
    ChannelLayout l;
    l.report_bytes = channel_report_bytes();
    l.stress_off = channel_stress_off();
    l.writer_off = channel_writer_off();
    l.io_bytes = channel_io_bytes(mode, len);
    l.wbuf_off = l.report_bytes;
    l.rbuf_off = l.wbuf_off + l.io_bytes;
    l.total = l.rbuf_off + l.io_bytes;
    return l;
}

// The writer's report POD has std::atomic members, which have to be CONSTRUCTED
// rather than merely cleared: an all-zero page holds the right bytes for a
// lock-free atomic containing zero, but no object. Run by consumer_spawn() after
// it zeroes the region and before it spawns, so that both sides then see the one
// object built here -- the child cannot build it itself, since the parent is
// already reading it by the time the child's first instruction runs.
void writer_report_init(void* base, const ChannelLayout& l) {
    new ((ConsumerWriterReport*)((char*)base + l.writer_off)) ConsumerWriterReport{};
}

// One fd-backed shared object, because exec leaves the child nothing of this
// address space: what it can see is what it is handed as a descriptor. Unnamed
// on Linux; the POSIX fallback's name is unlinked the instant it is opened, so
// neither leaves a path behind to race over, to clean up after an abort, or to
// fill a filesystem.
int channel_create(size_t size) {
#ifdef __linux__
    int fd = ::memfd_create("photon-blk-consumer", MFD_CLOEXEC);
    if (fd < 0)
        LOG_ERRNO_RETURN(0, -1, "failed to create the consumer's result channel");
#else
    int fd = -1;
    for (int i = 0; i < 16 && fd < 0; i++) {
        char name[64];
        snprintf(name, sizeof(name), "/photon-blk-consumer-%d-%d", (int)::getpid(), i);
        fd = ::shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0)
            ::shm_unlink(name);
    }
    if (fd < 0)
        LOG_ERRNO_RETURN(0, -1, "failed to create the consumer's result channel");
#endif
    if (::ftruncate(fd, (off_t)size) != 0) {
        int e = errno;
        ::close(fd);
        LOG_ERROR_RETURN(e, -1, "failed to size the consumer's result channel to ` bytes", size);
    }
    return fd;
}

// The binary to spawn is this one: the consumer body lives in the harness that
// every suite already links, so re-executing the suite's own path is what makes
// the child's argv sentinel reachable from a main() that has done nothing yet.
bool self_exe(char* buf, size_t sz) {
#ifdef __linux__
    ssize_t n = ::readlink("/proc/self/exe", buf, sz - 1);
    if (n <= 0)
        LOG_ERRNO_RETURN(0, false, "failed to resolve this binary's own path");
    buf[n] = '\0';
    return true;
#elif defined(__APPLE__)
    uint32_t n = (uint32_t)sz;
    if (::_NSGetExecutablePath(buf, &n) != 0)
        LOG_ERROR_RETURN(ENAMETOOLONG, false, "this binary's own path needs ` bytes", n);
    return true;
#else
    (void)buf; (void)sz;
    LOG_ERROR_RETURN(ENOSYS, false, "no way to resolve this binary's own path here");
#endif
}

// A stress phase's decoded argv. POD, and a member of ConsumerArgs rather than a
// StressCfg, because ConsumerArgs is memset before the decode and StressCfg holds
// a std::string.
struct ConsumerStressArgs {
    int mode;                // StressMode
    int threads;             // worker OS threads the child spawns
    int iters;               // write+read-back pairs per worker
    uint64_t base_off;
    uint64_t span;           // the parent already checked it fits the device
    size_t max_block;
    int direct;              // O_DIRECT
    int flush;               // fsync every 8th iteration
    uint32_t seed;           // 0 = derive from the thread id
};

// A writer's decoded argv, in the same place and for the same reason as the stress
// one above it: ConsumerArgs is memset before the decode, so everything in it is
// POD, and what the decoder produces is not what the caller's Opts held -- three
// bools become three ints, because that is what a range check can be written
// against.
struct ConsumerWriterArgs {
    uint64_t wrap_at;            // 0 = never wrap
    size_t block;                // >= 4096, the same check start() makes
    int direct;                  // O_DIRECT, with the same fallback as before
    int advance;                 // 0 = hammer one offset
    int verify;                  // read each block back and compare
};

// Everything the child needs, all of it POD and all of it decoded from argv: the
// child shares no memory with the caller, so what does not travel in argv or in
// the channel does not exist for it.
struct ConsumerArgs {
    int mode;                // ConsumerMode: which body runs
    const char* path;        // NUL-terminated, in the child's own argv
    int channel_fd;          // where the result channel arrived
    // CONS_MODE_IO
    int flags;               // open() flags
    int open_tries;          // >= 1
    int write;               // 0 = read only
    uint64_t off;            // CONS_MODE_WRITER's too, which is why it is out here
    size_t len;
    // CONS_MODE_STRESS
    ConsumerStressArgs stress;
    // CONS_MODE_WRITER
    ConsumerWriterArgs writer;
    // both, filled in from the mapping after the census
    const void* wbuf;        // len bytes, in the channel
    void* rbuf;              // len bytes, in the channel
    ConsumerReport* rep;     // offset 0 of the channel
    ConsumerStressReport* srep;   // channel_stress_off()
    ConsumerWriterReport* wrep;   // channel_writer_off()
};

// The bound of the fd census. NOT /proc/self/fd: reading that directory needs an
// opendir(), whose own descriptor is inside the range being counted.
// fcntl(F_GETFD) per candidate is one syscall and opens nothing.
//
// Capped, because the census runs on every consumer IO and RLIMIT_NOFILE is
// commonly 1M. Two claims about what the cap bounds, kept apart because they are
// not the same one: on EVERY platform it bounds the self-check, since
// count_fds_from() below stops at it. Whether it also bounds the drop depends on
// which path drop_inherited_fds() takes: the close_range syscall covers every fd
// however high, while the loop it falls back to shares this bound. So the cap
// bounds the drop off Linux, and on a Linux whose kernel headers predate that
// syscall. A drop that does not work at all shows up at the low end, where the
// descriptors this process opens early are.
uint32_t fd_table_bound() {
    constexpr uint32_t CAP = 1u << 16;
    struct rlimit rl;
    if (::getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY)
        return CAP;
    return rl.rlim_cur > CAP ? CAP : (uint32_t)rl.rlim_cur;
}

uint32_t count_fds_from(uint32_t lo) {
    uint32_t hi = fd_table_bound(), n = 0;
    for (uint32_t i = lo; i < hi; i++)
        if (::fcntl((int)i, F_GETFD) == 0)
            n++;
    return n;
}

// Drop the whole fd table the child was born with. The exec already closed
// every descriptor that set O_CLOEXEC, but this process does not set it on
// everything it opens, and a descriptor that reaches a consumer wedged on the
// node is a reference held for as long as that consumer lives. So the drop is
// unconditional -- and the census behind it is what keeps that from being a
// comment nobody checks.
int drop_inherited_fds() {
#if defined(__linux__) && defined(__NR_close_range)
    // syscall() rather than the close_range() wrapper: the wrapper is newer than
    // the containers this gets built in, so their <unistd.h> does not declare it
    // and the file does not compile. The syscall number comes from the kernel
    // headers, which is the right thing to key on anyway -- the kernel is what
    // has to support it, not the libc. Unbounded on purpose: see fd_table_bound()
    // for why the drop must reach past the census cap. ENOSYS means those headers
    // are newer than the running kernel, so fall through to the loop.
    if (::syscall(__NR_close_range, 3u, ~0u, 0u) == 0)
        return 0;
    if (errno != ENOSYS)
        return -1;
#endif
    // Either not Linux, or Linux whose kernel headers predate close_range. Unlike
    // the syscall above, this loop is bounded -- by fd_table_bound(), so on these
    // platforms that cap bounds the drop as well as the census.
    uint32_t hi = fd_table_bound();
    for (uint32_t i = 3; i < hi; i++)
        if (::close((int)i) < 0 && errno != EBADF)
            return -1;
    return 0;
}

bool parse_u64(const char* s, uint64_t* v) {
    char* end = nullptr;
    errno = 0;
    unsigned long long x = ::strtoull(s, &end, 10);
    if (errno || !end || end == s || *end)
        return false;
    *v = (uint64_t)x;
    return true;
}

bool parse_int(const char* s, int* v, int lo, int hi) {
    uint64_t x = 0;
    if (!parse_u64(s, &x) || x > (uint64_t)hi)   // hi <= INT_MAX at every call
        return false;
    *v = (int)x;
    return *v >= lo;
}

// argc per mode. A single shared value would let a stress child read single-IO
// fields out of the wrong slots and get plausible numbers back, which is exactly
// the silent mis-decode the argv path exists to make loud.
constexpr int CONS_ARGC_IO       = 10;
constexpr int CONS_ARGC_STRESS   = 14;
constexpr int CONS_ARGC_RO_WRITE = 7;
constexpr int CONS_ARGC_WRITER   = 11;

// The child's argv: fixed order, decimal integers, node path LAST (see the table
// in harness.h). A mis-decode must not be able to read as "nothing to do", so it
// is its own exit code rather than a silent success.
bool decode_io_argv(int argc, char** argv, ConsumerArgs* a) {
    if (argc != CONS_ARGC_IO)
        return false;
    uint64_t off = 0, len = 0;
    if (!parse_int(argv[4], &a->flags, 0, INT_MAX) ||
        !parse_int(argv[5], &a->open_tries, 1, 1000000) ||
        !parse_int(argv[6], &a->write, 0, 1) ||
        !parse_u64(argv[7], &off) ||
        !parse_u64(argv[8], &len) ||
        !len || len > (1ull << 40) || !argv[9][0])
        return false;
    a->off = off;
    a->len = (size_t)len;
    a->path = argv[9];
    return true;
}

bool decode_stress_argv(int argc, char** argv, ConsumerArgs* a) {
    if (argc != CONS_ARGC_STRESS)
        return false;
    ConsumerStressArgs* s = &a->stress;
    uint64_t base_off = 0, span = 0, max_block = 0, seed = 0;
    // The span's alignment and nonzero-ness are not new restrictions: they are
    // what stress_run() derives and checks before it spawns, so any phase that
    // would have run satisfies them. base_off's alignment is StressCfg's own
    // documented contract, and an unaligned one cannot do O_DIRECT IO anyway.
    if (!parse_int(argv[4], &s->mode, (int)StressMode::DISJOINT, (int)StressMode::SHARED) ||
        !parse_int(argv[5], &s->threads, 1, 4096) ||
        !parse_int(argv[6], &s->iters, 1, 1000000) ||
        !parse_u64(argv[7], &base_off) ||
        !parse_u64(argv[8], &span) ||
        !parse_u64(argv[9], &max_block) ||
        !parse_int(argv[10], &s->direct, 0, 1) ||
        !parse_int(argv[11], &s->flush, 0, 1) ||
        !parse_u64(argv[12], &seed) ||
        (base_off & 4095) || !span || (span & 4095) || !max_block ||
        seed > 0xffffffffull || !argv[13][0])
        return false;
    s->base_off = base_off;
    s->span = span;
    s->max_block = (size_t)max_block;
    s->seed = (uint32_t)seed;
    a->path = argv[13];
    return true;
}

// CONS_MODE_RO_WRITE: off and len, then the path. No flags, no open_tries and no
// write -- this mode is always O_RDWR and always writes, and the ENXIO retry budget
// its body needs is the one open_node() already defaults to -- so this table drops
// three of the single-IO table's fields and its argc is three smaller.
bool decode_ro_write_argv(int argc, char** argv, ConsumerArgs* a) {
    if (argc != CONS_ARGC_RO_WRITE)
        return false;
    uint64_t off = 0, len = 0;
    // The same two bounds the single-IO table puts on these same two fields, and
    // for the same reasons: off has none of its own because what makes an offset
    // wrong is the node refusing it, while len also sizes the channel and so has to
    // be one this side can allocate.
    if (!parse_u64(argv[4], &off) ||
        !parse_u64(argv[5], &len) ||
        !len || len > (1ull << 40) || !argv[6][0])
        return false;
    a->off = off;
    a->len = (size_t)len;
    a->path = argv[6];
    return true;
}

// CONS_MODE_WRITER: the six fields of BackgroundWriter::Opts, then the path. All
// six because each one changes what the child does, and a field that does not
// travel is a field the parent cannot prove arrived.
bool decode_writer_argv(int argc, char** argv, ConsumerArgs* a) {
    if (argc != CONS_ARGC_WRITER)
        return false;
    ConsumerWriterArgs* w = &a->writer;
    uint64_t off = 0, wrap_at = 0, block = 0;
    // `off` and `wrap_at` have no bound of their own, for the reason the two tables
    // above give: what makes an offset wrong is the node refusing it. `block` is
    // bounded on both sides -- the lower bound is start()'s own check restated here,
    // because a builder is not the only thing that can produce an argv, and the
    // upper one is the same 2^40 as `len` above for the same reason: it is a size
    // this side has to allocate, twice over when `verify` is on.
    if (!parse_u64(argv[4], &off) ||
        !parse_u64(argv[5], &wrap_at) ||
        !parse_u64(argv[6], &block) ||
        !parse_int(argv[7], &w->direct, 0, 1) ||
        !parse_int(argv[8], &w->advance, 0, 1) ||
        !parse_int(argv[9], &w->verify, 0, 1) ||
        block < 4096 || block > (1ull << 40) || !argv[10][0])
        return false;
    a->off = off;
    w->wrap_at = wrap_at;
    w->block = (size_t)block;
    a->path = argv[10];
    return true;
}

bool decode_child_argv(int argc, char** argv, ConsumerArgs* a) {
    if (argc < 4)
        return false;
    // The tag is read ahead of the halves it chooses between, and a suite's own tag is
    // dispatched here rather than folded into the four's range: what that range bounds
    // is the per-mode argc gates below, and a suite argv has no gate on this side to
    // pass. Leaving `len` at the 0 the memset gave it is load-bearing, not an omission:
    // channel_io_bytes() has no case for a suite tag, so it sizes this child's payload
    // as page_align(0) -- nothing -- and the parent derives the same layout from the
    // same (tag, 0), which is why the two sides agree on the report page and nothing
    // else.
    int tag = -1;
    if (!parse_int(argv[2], &tag, 0, INT_MAX) ||
        !parse_int(argv[3], &a->channel_fd, 3, 65535))
        return false;
    a->mode = tag;
    if (tag == CONS_MODE_SUITE)
        return true;
    if (tag > CONS_MODE_WRITER)   // CONS_MODE_IO is 0, which parse_int's own floor is
        return false;
    if (a->mode == CONS_MODE_IO)
        return decode_io_argv(argc, argv, a);
    if (a->mode == CONS_MODE_STRESS)
        return decode_stress_argv(argc, argv, a);
    if (a->mode == CONS_MODE_WRITER)
        return decode_writer_argv(argc, argv, a);
    // Reached only with the third tag, the range check above having refused
    // anything else, so this is that tag's half of the table and not a fallback.
    return decode_ro_write_argv(argc, argv, a);
}

// One field of a child's argv echo: what the parent sent, and what the child says
// it decoded. A function of its own because two parents hand one in -- a stress
// phase echoes nine of these, CONS_MODE_RO_WRITE the two its argv carries -- and
// the mechanism is worth what it is only if every builder is held to its decoder
// the same way.
//
// It sees a swap of two fields ONLY when their values differ. StressCfg defaults
// threads and iters to the same 32, so a case built on the defaults cannot see
// those two slots exchanged; the suites' SHARED phases can, because they pass fewer
// threads than the default iteration count. What an echo therefore proves is that
// THIS case's encoding is right, not that the encoding is right -- and a case that
// witnesses a mode has to send values differing pairwise, or its witness is silent
// by construction and the mode's builder is unpinned.
struct EchoField { const char* name; uint64_t sent, got; };

// The first field whose echo disagrees, or nullptr when all of them match.
template <size_t N>
const EchoField* echo_mismatch(const EchoField (&fields)[N]) {
    for (size_t i = 0; i < N; i++)
        if (fields[i].sent != fields[i].got)
            return &fields[i];
    return nullptr;
}

// The child's IO. Records the verdict in the channel and returns the exit code,
// which mirrors `status`.
int consumer_io_body(const ConsumerArgs* a) {
    ConsumerStage stage = CONS_DONE;
    int e = 0, status = 0, fd = -1;
    for (int i = 0; i < a->open_tries; i++) {
        fd = ::open(a->path, a->flags);
        if (fd >= 0 || errno != ENXIO)
            break;
        struct timespec ts{0, 5 * 1000 * 1000};   // 5 ms: the not-ready race
        ::nanosleep(&ts, nullptr);
    }
    if (fd < 0) {
        stage = CONS_OPEN;
        e = errno;
    } else if (a->write) {
        if (::pwrite(fd, a->wbuf, a->len, (off_t)a->off) != (ssize_t)a->len) {
            stage = CONS_WRITE; e = errno;
        } else if (::fsync(fd) < 0) {
            stage = CONS_SYNC; e = errno;
        }
    }
    if (fd >= 0 && stage == CONS_DONE &&
        ::pread(fd, a->rbuf, a->len, (off_t)a->off) != (ssize_t)a->len) {
        stage = CONS_READ; e = errno;
    }
    // the comparison has to happen HERE: the read-back lands in the channel,
    // and a child that is abandoned never gets its bytes copied out to the caller
    if (stage == CONS_DONE && a->write && ::memcmp(a->wbuf, a->rbuf, a->len) != 0) {
        stage = CONS_VERIFY; status = EILSEQ;
    }
    if (fd >= 0)
        ::close(fd);
    if (stage != CONS_DONE && status == 0)
        status = e ? e : EIO;
    ConsumerReport* rep = a->rep;
    rep->status = status;
    rep->stage = (int32_t)stage;
    rep->child_errno = e;
    rep->magic = CONSUMER_MAGIC;
    return status < CONS_EXIT_DROP_FDS ? status : EIO;
}

// The child's stress phase -- the whole loop, not one IO of it. Each of the
// phase's workers opens the node for itself, so the phase is the unit that can
// end up wedged on it, and the unit whose descriptors and mappings must not be
// the daemon's.
//
// The exit code is 0 whenever the phase ran at all, however many of its IOs
// failed: what a phase has to say is how many it moved and what the first failure
// was, and that travels in ConsumerStressReport. A nonzero status is reserved for
// "this child never got as far as its phase", which is what tells the parent not
// to read the counters it is about to be handed.
int consumer_stress_body(const ConsumerArgs* a) {
    StressCfg c;
    c.node = a->path;
    c.threads = a->stress.threads;
    c.iters = a->stress.iters;
    c.base_off = a->stress.base_off;
    c.max_block = a->stress.max_block;
    c.mode = (StressMode)a->stress.mode;
    c.direct = a->stress.direct != 0;
    c.flush = a->stress.flush != 0;
    c.seed = a->stress.seed;
    // `size` and `span` stay at their defaults deliberately: the parent checked
    // the span against the device before it spawned -- a configuration check
    // needs no descriptor -- and the phases take the checked span as a parameter
    // and read neither field.
    StressResult res = c.mode == StressMode::SHARED ? stress_shared(c, a->stress.span)
                                                    : stress_disjoint(c, a->stress.span);
    ConsumerStressReport* s = a->srep;
    s->ios = res.ios;
    s->bytes = res.bytes;
    s->failures = res.failures;
    // Echo what this child decoded, so the parent can prove every field arrived
    // in the slot it sent it to -- a swap of two same-range fields decodes
    // cleanly and would otherwise be invisible (see ConsumerStressReport).
    s->echo_base_off = a->stress.base_off;
    s->echo_span = a->stress.span;
    s->echo_max_block = (uint64_t)a->stress.max_block;
    s->echo_mode = (uint32_t)a->stress.mode;
    s->echo_threads = (uint32_t)a->stress.threads;
    s->echo_iters = (uint32_t)a->stress.iters;
    s->echo_direct = (uint32_t)a->stress.direct;
    s->echo_flush = (uint32_t)a->stress.flush;
    s->echo_seed = a->stress.seed;
    size_t n = res.first_error.size();
    if (n > sizeof(s->errbuf) - 1)
        n = sizeof(s->errbuf) - 1;
    memcpy(s->errbuf, res.first_error.c_str(), n);
    s->errbuf[n] = '\0';
    ConsumerReport* rep = a->rep;
    rep->status = 0;
    rep->stage = CONS_DONE;
    rep->child_errno = 0;
    rep->magic = CONSUMER_MAGIC;   // last: it is what says the rest is final
    return 0;
}

// The child's attempt to write a node that is supposed to refuse it. The verdict is
// the pwrite's, and only the side holding the descriptor can reach one: a read that
// comes back and a write that does not is what a read-only export looks like from
// here, and telling that apart from a node that merely failed is this body's whole
// content.
//
// The bytes it writes are the ones its own read returned, so the channel's payload
// region is half used: rbuf is where the read lands, and wbuf -- where a
// caller-supplied payload would have been copied -- stays at the zeros the channel
// was born with. It is not sized away, because that would make the layout depend on
// the mode in a second place, and a layout wrong by one offset misplaces every
// region after it.
int consumer_ro_write_body(const ConsumerArgs* a) {
    ConsumerStage stage = CONS_DONE;
    int e = 0, status = 0;
    // The ENXIO retry budget is open_node()'s own default: this mode's argv carries
    // no knob for it, so there is nothing here to decode one into.
    int fd = open_node(a->path, O_RDWR);
    if (fd < 0) {
        stage = CONS_OPEN;
        e = errno;
    } else if (::pread(fd, a->rbuf, a->len, (off_t)a->off) != (ssize_t)a->len) {
        stage = CONS_READ; e = errno;
    } else if (::pwrite(fd, a->rbuf, a->len, (off_t)a->off) >= 0) {
        // >= 0 rather than == len, which is what this check has always been: a
        // short write is still a write the node took.
        stage = CONS_RO_ACCEPTED; status = EILSEQ;
    }
    if (fd >= 0)
        ::close(fd);
    if (stage != CONS_DONE && status == 0)
        status = e ? e : EIO;
    // What this child decoded off and len into, for the parent to compare against
    // what it sent. The two sit in adjacent slots with the same accepted range, so
    // a swap of them decodes cleanly and the write is then attempted at a range
    // nobody asked about -- which on a node that takes writes yields exactly the
    // verdict this body exists to produce, and looks like a pass.
    ConsumerStressReport* s = a->srep;
    s->echo_off = a->off;
    s->echo_len = (uint64_t)a->len;
    ConsumerReport* rep = a->rep;
    rep->status = status;
    rep->stage = (int32_t)stage;
    rep->child_errno = e;
    rep->magic = CONSUMER_MAGIC;   // last: it is what says the rest is final
    return status < CONS_EXIT_DROP_FDS ? status : EIO;
}

// The stages the body above can end at, i.e. the ones that prove it ran and so
// wrote an echo. Everything else is a structural exit, which leaves the report page
// at the zeros it was born with -- and comparing those would report a disagreement
// about an off nobody sent, on top of the failure that actually happened.
bool ro_write_body_ran(ConsumerStage s) {
    return s == CONS_DONE || s == CONS_OPEN || s == CONS_READ ||
           s == CONS_RO_ACCEPTED;
}

// The child's writer loop: the whole of what BackgroundWriter used to be as a
// thread of the daemon's. It is a child for the reason the other three modes are,
// and a writer is the case that reason was first measured on -- a writer wedged on
// the node holds it open, and a thread of the daemon holds the daemon's
// descriptors and shares its address space, in which every transport has the device
// mapped MAP_SHARED. So the recovery path, which begins by letting go of the
// control device, could never run: measured once at 47 hours unkillable with the
// device never recovered. An empty fd table does not close that second channel and
// neither does a fork, which copies the mappings; only a new address space does.
//
// Its counters are published as it goes rather than in the report at the end,
// because a caller waits on them from outside while this is still running:
// ConsumerReport::magic is written last precisely because it says the rest is
// final, and nothing about a running writer is.
int consumer_writer_body(const ConsumerArgs* a) {
    ConsumerWriterReport* w = a->wrep;
    ConsumerStage stage = CONS_DONE;
    int e = 0, status = 0, fd = -1;
    void* wbuf = nullptr;
    void* rbuf = nullptr;
    DEFER({ free(wbuf); free(rbuf); if (fd >= 0) ::close(fd); });
    // Ahead of any IO: the caller may already be waiting on the counters that sit
    // beside these, and the parent reads the echoes back out of this same page once
    // it has collected this child.
    w->echo_off = a->off;
    w->echo_wrap_at = a->writer.wrap_at;
    w->echo_block = (uint64_t)a->writer.block;
    w->echo_direct = (uint32_t)a->writer.direct;
    w->echo_advance = (uint32_t)a->writer.advance;
    w->echo_verify = (uint32_t)a->writer.verify;

    size_t block = a->writer.block;
    if (posix_memalign(&wbuf, 4096, block) != 0 ||
        (a->writer.verify && posix_memalign(&rbuf, 4096, block) != 0)) {
        // No enumerator names an allocation, and nothing has touched the node yet,
        // so this stays CONS_DONE with a status of its own.
        status = errno ? errno : ENOMEM;
    } else {
        fd = open_node(a->path, O_RDWR | (a->writer.direct ? O_DIRECT : 0));
        if (fd < 0 && a->writer.direct && (errno == EINVAL || errno == EOPNOTSUPP))
            fd = open_node(a->path, O_RDWR);   // this node rejects O_DIRECT
        if (fd < 0) {
            stage = CONS_OPEN;
            e = errno;
        } else {
            uint64_t off = a->off;
            while (!w->stop_flag.load(std::memory_order_relaxed)) {
                uint64_t it = w->iters.load(std::memory_order_relaxed);
                memset(wbuf, (int)((it & 0xff) | 1), block);
                if (::pwrite(fd, wbuf, block, (off_t)off) != (ssize_t)block) {
                    stage = CONS_WRITE; e = errno; break;
                }
                if (a->writer.verify) {
                    if (::pread(fd, rbuf, block, (off_t)off) != (ssize_t)block) {
                        stage = CONS_READ; e = errno; break;
                    }
                    if (memcmp(wbuf, rbuf, block)) {
                        stage = CONS_VERIFY; status = EILSEQ; break;
                    }
                }
                w->iters.fetch_add(1, std::memory_order_relaxed);
                if (a->writer.advance) {
                    off += block;
                    if (a->writer.wrap_at && off + block > a->writer.wrap_at)
                        off = a->off;
                }
            }
        }
    }
    if (stage != CONS_DONE && status == 0)
        status = e ? e : EIO;
    // One increment per failure, as the thread this replaced had: the loop breaks
    // on the first one, so there is never a second to count.
    if (status)
        w->errors.fetch_add(1, std::memory_order_relaxed);
    ConsumerReport* rep = a->rep;
    rep->status = status;
    rep->stage = (int32_t)stage;
    rep->child_errno = e;
    rep->magic = CONSUMER_MAGIC;   // last: it is what says the rest is final
    return status < CONS_EXIT_DROP_FDS ? status : EIO;
}

// The stages the writer's body can end at, i.e. the ones that prove it ran and so
// published its echoes. Everything else is a structural exit, which leaves the page
// at the zeros the channel was born with -- and comparing those would report a
// disagreement about an off nobody sent, on top of the failure that happened.
bool writer_body_ran(ConsumerStage s) {
    return s == CONS_DONE || s == CONS_OPEN || s == CONS_WRITE ||
           s == CONS_READ || s == CONS_VERIFY;
}

// The structural exit codes, which say the isolation itself is in question and
// so outrank anything an IO could report. CONS_EXIT for a plain status.
ConsumerStage exit_code_stage(int code) {
    switch (code) {
    case CONS_EXIT_DROP_FDS: return CONS_DROP_FDS;
    case CONS_EXIT_FDLEAK:   return CONS_FDLEAK;
    case CONS_EXIT_ARGV:     return CONS_ARGV;
    case CONS_EXIT_CHANNEL:  return CONS_CHANNEL;
    case CONS_EXIT_NO_BODY:  return CONS_NO_BODY;
    default:                 return CONS_EXIT;
    }
}

// Turn the child's exit status and report into the caller's verdict. Shared by
// consumer_io() and consumer_reap(), because an abandoned child's report is only
// readable once it does exit.
//
// A child that died without writing a word -- the exec failed, its argv did not
// decode, a signal took it -- has to stay distinguishable from one that reported
// failure. The channel cannot say that (an unwritten page looks the same as a
// page nobody ever mapped), so the wait status decides: the magic is only ever
// written last, next to a final status.
void consumer_decode(ConsumerIoResult& r, const ConsumerReport* rep, int st,
                     bool have_status) {
    if (!have_status) {
        r.status = EIO;
        r.stage = CONS_EXIT;
        LOG_ERROR("the consumer child ` of ` was collected before it reported",
                  (int64_t)r.pid, r.node);
        return;
    }
    if (WIFSIGNALED(st)) {
        r.status = EIO;
        r.stage = CONS_EXIT;
        r.exit_code = WTERMSIG(st);
        LOG_ERROR("the consumer child ` of ` died on signal `",
                  (int64_t)r.pid, r.node, WTERMSIG(st));
        return;
    }
    if (!WIFEXITED(st)) {
        r.status = EIO;
        r.stage = CONS_EXIT;
        LOG_ERROR("the consumer child ` of ` ended in an unexpected wait status `",
                  (int64_t)r.pid, r.node, st);
        return;
    }
    int code = WEXITSTATUS(st);
    r.exit_code = code;
    if (rep->magic == CONSUMER_MAGIC) {
        r.status = rep->status;
        r.stage = (ConsumerStage)rep->stage;
        r.child_errno = rep->child_errno;
        r.fds = rep->fds;
    } else if (code == CONS_EXIT_EXEC_FAILED) {
        r.status = EIO;
        r.stage = CONS_EXEC;
    } else {
        r.status = code;   // the exit code mirrors `status`
        r.stage = CONS_EXIT;
    }
    if (exit_code_stage(code) != CONS_EXIT) {
        r.status = EIO;
        r.stage = exit_code_stage(code);
    }
    if (r.status)
        LOG_ERROR("consumer IO on ` failed at ` (exit `), ", r.node,
                  consumer_stage_name(r.stage), code,
                  ERRNO(r.child_errno ? r.child_errno : r.status));
}

// The parent's wait, bounded. Polls instead of blocking, and on expiry gives up
// on the child rather than signalling it: a process in an uninterruptible sleep
// cannot be killed, so a signal would only queue up beside the wedge while the
// caller -- the thing the isolation exists to protect -- stays stuck.
// Returns 1 if the child exited (`*st` holds its status), 0 if the deadline
// passed with it still running, -1 if it is gone without a status to read.
int consumer_wait(pid_t pid, uint64_t timeout, int* st, uint64_t* elapsed_us,
                  uint64_t poll_ns) {
    uint64_t t0 = stress_now_us(), deadline = t0 + timeout;
    int ret = 0;
    *st = 0;
    for (;;) {
        pid_t w = ::waitpid(pid, st, WNOHANG);
        if (w == pid) {
            ret = 1;
            break;
        }
        // EINTR: keep the deadline and poll again. Anything else is ECHILD, i.e.
        // collected behind our back, so no status exists to read.
        if (w < 0 && errno != EINTR) {
            *st = 0;
            ret = -1;
            break;
        }
        if (stress_now_us() >= deadline)
            break;
        struct timespec ts{(time_t)(poll_ns / 1000000000ull), (long)(poll_ns % 1000000000ull)};
        ::nanosleep(&ts, nullptr);
    }
    *elapsed_us = stress_now_us() - t0;
    return ret;
}

// The spawn, the bounded wait and the decode that every consumer child goes
// through: consumer_io()'s, the stress driver's, the writer's, and the
// malformed-argv witnesses'. ONE copy, deliberately -- they differ in the argv they
// hand over, in what they read back out of the channel, and (for the writer, whose
// child is still running when this returns) in whether they wait at all, and in
// nothing else. A witness that spawned its own child would measure libc's exit
// codes instead of this path's mapping of them, which is the thing worth
// witnessing.
struct ConsumerSpawn {
    std::string node;                  // r.node, and the log lines
    std::vector<const char*> argv;     // argv[1..], the sentinel first; argv[0]
                                       // and the terminator are added here
    ChannelLayout layout{};            // the channel's, from channel_layout()
    const void* wbuf = nullptr;        // copied into the channel before the spawn
    size_t len = 0;                    // the write payload's; 0 copies none
    ConsumerStressReport* stress = nullptr;   // filled from the channel if reaped
    uint64_t timeout = 0;           // 0 = CONSUMER_TIMEOUT_US
    // Cleared by the one mode whose child does not end on its own: the spawn then
    // hands the pid and the channel back without waiting, and the caller's own
    // bounded stop is what collects it. `timeout` is not read in that case.
    bool wait = true;
    // A report POD that has to be constructed rather than merely cleared, which is
    // what one with std::atomic members is. Runs after the zeroing below and before
    // the spawn: see writer_report_init.
    void (*report_init)(void* base, const ChannelLayout& l) = nullptr;
};

ConsumerIoResult consumer_spawn(const ConsumerSpawn& s) {
    ConsumerIoResult r;
    r.node = s.node;
    uint64_t timeout = s.timeout ? s.timeout : CONSUMER_TIMEOUT_US;
    size_t size = s.layout.total;

    int cfd = channel_create(size);
    if (cfd < 0) {
        r.stage = CONS_MAPPING;
        r.child_errno = errno;
        r.status = errno ? errno : EIO;
        LOG_ERROR_RETURN(r.status, r, "failed to create the result channel for consumer IO on `, ",
                         s.node, ERRNO());
    }
    // The parent's own mapping is what keeps the channel alive from here on, so
    // the descriptor can go as soon as the spawn has handed it over. Until then
    // the early returns below still have to close it.
    bool spawned = false;
    DEFER(if (!spawned) ::close(cfd));
    void* base = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, cfd, 0);
    if (base == MAP_FAILED) {
        r.stage = CONS_MAPPING;
        r.child_errno = errno;
        r.status = errno ? errno : EIO;
        LOG_ERROR_RETURN(r.status, r, "failed to map the result channel for consumer IO on `, ",
                         s.node, ERRNO());
    }
    // ... unless an abandoned child may still be writing into it, in which case
    // the caller owns it until consumer_reap() or consumer_release()
    bool handed_over = false;
    DEFER(if (!handed_over) ::munmap(base, size));

    ConsumerReport* rep = (ConsumerReport*)base;
    memset(rep, 0, s.layout.report_bytes);   // magic 0 until the child's last store
    if (s.wbuf && s.len)
        memcpy((char*)base + s.layout.wbuf_off, s.wbuf, s.len);
    if (s.report_init)
        s.report_init(base, s.layout);

    char exe[PATH_MAX];
    if (!self_exe(exe, sizeof(exe))) {
        r.stage = CONS_SPAWN;
        r.child_errno = errno;
        r.status = errno ? errno : EIO;
        LOG_ERROR_RETURN(r.status, r, "cannot spawn the consumer child for ` without this binary's own path, ",
                         s.node, ERRNO());
    }

    std::vector<char*> av;
    av.reserve(s.argv.size() + 2);
    av.push_back(exe);
    for (const char* x : s.argv)
        av.push_back((char*)x);   // posix_spawn's signature; it does not write
    av.push_back(nullptr);

    // Every posix_spawn* call from here down -- the setup ones and posix_spawn
    // itself -- reports failure as its own return value; POSIX does not ask any
    // of them to set errno, so `e` is always taken from the call.
    int e = 0;
    posix_spawn_file_actions_t fa;
    if ((e = ::posix_spawn_file_actions_init(&fa)) != 0) {
        r.stage = CONS_SPAWN; r.child_errno = e; r.status = e;
        LOG_ERROR_RETURN(e, r, "failed to prepare the spawn of the consumer child for `, ",
                         s.node, ERRNO(e));
    }
    DEFER(::posix_spawn_file_actions_destroy(&fa));
    // adddup2(x, x) is a no-op by POSIX, so with the channel's own close-on-exec
    // still set the exec would close it and the child would have nothing to
    // report through. Clearing it here -- only in the collision case -- keeps
    // that from depending on how a libc spells the no-op.
    if (cfd == CONS_CHANNEL_FD)
        ::fcntl(cfd, F_SETFD, 0);
    if ((e = ::posix_spawn_file_actions_adddup2(&fa, cfd, CONS_CHANNEL_FD)) != 0) {
        r.stage = CONS_SPAWN; r.child_errno = e; r.status = e;
        LOG_ERROR_RETURN(e, r, "failed to hand the result channel to the consumer child for `, ",
                         s.node, ERRNO(e));
    }
    // Not the suite's stdout/stderr. A consumer child that outlives the suite --
    // which is what an abandoned one does -- would otherwise hold the write end
    // of whatever pipe the suite is being captured through, and the capture would
    // never see EOF. It also cannot corrupt the gtest output, which it produces
    // none of: its verdict travels in the channel.
    const char* devnull = "/dev/null";
    if ((e = ::posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, devnull, O_WRONLY, 0)) != 0 ||
        (e = ::posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, devnull, O_WRONLY, 0)) != 0) {
        r.stage = CONS_SPAWN; r.child_errno = e; r.status = e;
        LOG_ERROR_RETURN(e, r, "failed to detach the consumer child of ` from this process's stdio, ",
                         s.node, ERRNO(e));
    }
    posix_spawnattr_t attr;
    if ((e = ::posix_spawnattr_init(&attr)) != 0) {
        r.stage = CONS_SPAWN; r.child_errno = e; r.status = e;
        LOG_ERROR_RETURN(e, r, "failed to prepare the spawn of the consumer child for `, ",
                         s.node, ERRNO(e));
    }
    DEFER(::posix_spawnattr_destroy(&attr));
    // Not the caller's signal mask: a blocked signal the consumer inherits is
    // one it can never handle, and nothing about a consumer IO wants one.
    sigset_t no_signals;
    sigemptyset(&no_signals);
    if ((e = ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK)) != 0 ||
        (e = ::posix_spawnattr_setsigmask(&attr, &no_signals)) != 0) {
        r.stage = CONS_SPAWN; r.child_errno = e; r.status = e;
        LOG_ERROR_RETURN(e, r, "failed to prepare the spawn of the consumer child for `, ",
                         s.node, ERRNO(e));
    }

    pid_t pid = -1;
    if ((e = ::posix_spawn(&pid, exe, &fa, &attr, av.data(), environ)) != 0) {
        r.stage = CONS_SPAWN;
        r.child_errno = e;
        r.status = e;
        LOG_ERROR_RETURN(e, r, "failed to spawn the consumer child for `, ", s.node, ERRNO(e));
    }
    spawned = true;
    ::close(cfd);   // promptly: the collision case above cleared its CLOEXEC

    r.pid = pid;
    if (!s.wait) {
        // The child outlives this call by design, so there is no status to decode
        // and the channel is the caller's from here on: it is where the counters a
        // caller waits on live, so it has to stay mapped for as long as the child
        // may still be writing them. `status` and `stage` keep their defaults and
        // mean nothing here -- the caller's own bounded stop is what collects this
        // child, and collecting it is what produces a verdict.
        handed_over = true;
        r.shm = base;
        r.shm_size = size;
        return r;
    }
    int st = 0;
    uint64_t elapsed = 0;
    int w = consumer_wait(pid, timeout, &st, &elapsed, 2 * 1000 * 1000);
    r.elapsed_us = elapsed;
    if (w == 0) {
        // Abandoned, still running, deliberately not killed.
        handed_over = true;
        r.hung = true;
        r.status = ETIMEDOUT;
        r.stage = CONS_TIMEOUT;
        r.shm = base;
        r.shm_size = size;
        LOG_ERROR_RETURN(ETIMEDOUT, r, "consumer IO on ` did not finish within ` us; abandoning pid ` (an uninterruptible sleeper cannot be killed)",
                         s.node, timeout, (int64_t)pid);
    }
    r.reaped = w > 0;
    consumer_decode(r, rep, st, w > 0);
    if (r.reaped && s.stress)
        *s.stress = *(const ConsumerStressReport*)((char*)base + s.layout.stress_off);
    return r;
}

// The parent's half of a stress phase: hand the config over in argv, wait for the
// child with a deadline of its own, and read the counters back out of the
// channel. Everything that touches the node happens in the child.
//
// `abandoned`, when given, receives this phase's whole result whether or not the
// child had to be given up on: a clean phase writes it too, with the pid it spawned
// and `shm` null, the mapping having been dropped inside consumer_spawn(). Only a
// child the deadline gave up on arrives with its channel still mapped, carrying the
// ownership of both pid and channel so that a caller can still reap it later -- so
// `shm`, not `pid`, is what says there is a child still to reap. StressResult is
// returned by value and carries two scalars out of the same event, and a scalar is
// not enough: a wedged child cannot be reaped without its channel, and
// consumer_reap() refuses one that has been released. The shape is device_io()'s
// `report` and expect_write_rejected()'s fourth parameter, not a new one.
StressResult stress_in_child(const StressCfg& c, uint64_t span,
                             ConsumerIoResult* abandoned) {
    StressResult res;
    // argv, in decode_stress_argv's order, path last
    char a_mode[4], a_fd[12], a_sm[4], a_th[12], a_it[12], a_base[24], a_span[24];
    char a_blk[24], a_direct[4], a_flush[4], a_seed[16];
    snprintf(a_mode, sizeof(a_mode), "%d", (int)CONS_MODE_STRESS);
    snprintf(a_fd, sizeof(a_fd), "%d", CONS_CHANNEL_FD);
    snprintf(a_sm, sizeof(a_sm), "%d", (int)c.mode);
    snprintf(a_th, sizeof(a_th), "%d", c.threads);
    snprintf(a_it, sizeof(a_it), "%d", c.iters);
    snprintf(a_base, sizeof(a_base), "%llu", (unsigned long long)c.base_off);
    snprintf(a_span, sizeof(a_span), "%llu", (unsigned long long)span);
    snprintf(a_blk, sizeof(a_blk), "%llu", (unsigned long long)c.max_block);
    snprintf(a_direct, sizeof(a_direct), "%d", c.direct ? 1 : 0);
    snprintf(a_flush, sizeof(a_flush), "%d", c.flush ? 1 : 0);
    snprintf(a_seed, sizeof(a_seed), "%u", c.seed);

    ConsumerStressReport srep;
    memset(&srep, 0, sizeof(srep));
    ConsumerSpawn s;
    s.node = c.node;
    s.argv = {CONS_CHILD_ARG, a_mode, a_fd, a_sm, a_th, a_it, a_base, a_span, a_blk,
              a_direct, a_flush, a_seed, c.node.c_str()};
    s.layout = channel_layout(CONS_MODE_STRESS, 0);
    s.stress = &srep;
    s.timeout = CONSUMER_STRESS_TIMEOUT_US;
    ConsumerIoResult r = consumer_spawn(s);
    res.child_pid = r.pid;
    // Not a copy of a census this parent may not have: r.fds is
    // CONS_FDS_UNMEASURED unless the child wrote a final report to read one out of.
    res.child_fds = r.fds;
    if (abandoned)
        *abandoned = r;
    else if (r.shm)
        consumer_release(r);   // nobody can reap a child whose pid was not kept
    if (r.status != 0 || r.stage != CONS_DONE) {
        // The phase never ran, or its counters are not readable. Name the culprit
        // instead of reporting the zeros a channel is born with, which would read
        // as "a clean phase that moved no IO".
        res.failures = 1;
        res.first_error = std::string("the consumer child never reported a stress phase: ") +
                          consumer_stage_name(r.stage);
        LOG_ERROR_RETURN(EIO, res, "` stress: the consumer child ` never reported the phase, stage `, status `, exit `",
                         c.node, (int64_t)r.pid, consumer_stage_name(r.stage), r.status, r.exit_code);
    }
    // The child echoed back every scalar it decoded. Comparing them is what pins
    // the builder to the decoder: a swap of two same-range fields decodes cleanly,
    // so neither the range checks nor the counters could see it, and the phase
    // would have run a configuration nobody sent.
    const EchoField echo[] = {
        {"stress_mode", (uint64_t)c.mode, srep.echo_mode},
        {"threads", (uint64_t)c.threads, srep.echo_threads},
        {"iters", (uint64_t)c.iters, srep.echo_iters},
        {"base_off", c.base_off, srep.echo_base_off},
        {"span", span, srep.echo_span},
        {"max_block", (uint64_t)c.max_block, srep.echo_max_block},
        {"direct", (uint64_t)(c.direct ? 1 : 0), srep.echo_direct},
        {"flush", (uint64_t)(c.flush ? 1 : 0), srep.echo_flush},
        {"seed", c.seed, srep.echo_seed},
    };
    if (const EchoField* f = echo_mismatch(echo)) {
        res.failures = 1;
        res.first_error = std::string("the consumer child decoded ") + f->name +
                          " as " + std::to_string(f->got) + ", but the parent sent " +
                          std::to_string(f->sent);
        LOG_ERROR_RETURN(EILSEQ, res, "` stress: the child's argv echo disagrees on `: sent `, decoded `",
                         c.node, f->name, f->sent, f->got);
    }
    res.ios = srep.ios;
    res.bytes = srep.bytes;
    res.failures = srep.failures;
    res.first_error.assign(srep.errbuf, strnlen(srep.errbuf, sizeof(srep.errbuf)));
    return res;
}

}  // namespace

const char* consumer_stage_name(ConsumerStage s) {
    switch (s) {
    case CONS_DONE:     return "done";
    case CONS_OPEN:     return "open";
    case CONS_WRITE:    return "pwrite";
    case CONS_SYNC:     return "fsync";
    case CONS_READ:     return "pread";
    case CONS_VERIFY:   return "the read-back comparison";
    case CONS_RO_ACCEPTED: return "the node taking a write it had to refuse";
    case CONS_DROP_FDS: return "dropping the inherited fd table";
    case CONS_FDLEAK:   return "the fd-table self-check";
    case CONS_ARGV:     return "decoding its argv";
    case CONS_CHANNEL:  return "mapping the result channel";
    case CONS_EXEC:     return "the exec of the consumer child";
    case CONS_EXIT:     return "the child's exit";
    case CONS_SPAWN:    return "posix_spawn";
    case CONS_MAPPING:  return "creating the result channel";
    case CONS_TIMEOUT:  return "the caller's deadline";
    case CONS_NO_BODY:  return "looking for a suite child body that was never installed";
    }
    return "?";
}

int consumer_child_main(int argc, char** argv) {
    if (argc < 2 || ::strcmp(argv[1], CONS_CHILD_ARG) != 0)
        return CONS_NOT_A_CHILD;

    ConsumerArgs a;
    memset(&a, 0, sizeof(a));
    if (!decode_child_argv(argc, argv, &a))
        _exit(CONS_EXIT_ARGV);

    ChannelLayout l = channel_layout(a.mode, a.len);
    // (a) map the channel from the descriptor the spawn handed us ...
    void* base = ::mmap(nullptr, l.total, PROT_READ | PROT_WRITE, MAP_SHARED, a.channel_fd, 0);
    if (base == MAP_FAILED)
        _exit(CONS_EXIT_CHANNEL);
    // (b) ... then drop the fd table, which closes that descriptor. The mapping
    // is what survives the drop, and that is why the verdict travels in a
    // mapping rather than in the descriptor it arrived on.
    if (drop_inherited_fds() != 0)
        _exit(CONS_EXIT_DROP_FDS);
    // (c) verified, not assumed: the census is the only thing that turns the
    // drop from a comment into a checked property. It runs after (b) and before
    // any IO, so what it counts is what the child was BORN with, not what the
    // IO opened.
    ConsumerReport* rep = (ConsumerReport*)base;
    uint32_t left = count_fds_from(3);
    if (left != 0) {
        rep->stage = CONS_FDLEAK;
        rep->fds = left;
        rep->status = EIO;
        rep->magic = CONSUMER_MAGIC;
        _exit(CONS_EXIT_FDLEAK);
    }
    a.rep = rep;
    a.srep = (ConsumerStressReport*)((char*)base + l.stress_off);
    a.wrep = (ConsumerWriterReport*)((char*)base + l.writer_off);
    // A stress child has no payload region, so leaving these pointing one past
    // its mapping would be a trap for whoever next adds a read to that body.
    if (l.io_bytes) {
        a.wbuf = (char*)base + l.wbuf_off;
        a.rbuf = (char*)base + l.rbuf_off;
    }
    // (d) the body, and (e) the exit -- dispatched on the same tag
    // decode_child_argv just dispatched on, because a mode routed to the wrong body
    // would run its IO against fields decoded out of another mode's slots.
    if (a.mode == CONS_MODE_SUITE) {
        // A tag with no body is a structural failure of the isolation rather than a
        // verdict, so it gets a structural exit code and cannot fall through to one of
        // the four below: every one of those reads fields no decoder filled in.
        if (!g_suite_body) {
            rep->stage = CONS_NO_BODY;
            rep->status = EIO;
            rep->magic = CONSUMER_MAGIC;
            _exit(CONS_EXIT_NO_BODY);
        }
        ConsumerSuiteChild sc;
        sc.argc = argc;
        sc.argv = argv;
        sc.rep = rep;
        sc.shm = base;
        sc.shm_size = l.total;
        // The body fills in its own `stage` and `child_errno` and returns the status;
        // publishing is the harness's, so the one ordering rule of the channel (magic
        // last, because it says the rest is final) has one writer rather than one per
        // suite. The clamp is the built-in bodies' own: a verdict must not be able to
        // read as a structural exit code.
        int st = g_suite_body(sc);
        if (st >= CONS_EXIT_DROP_FDS)
            st = EIO;
        rep->status = st;
        rep->magic = CONSUMER_MAGIC;
        _exit(st);
    }
    if (a.mode == CONS_MODE_STRESS)
        _exit(consumer_stress_body(&a));
    if (a.mode == CONS_MODE_RO_WRITE)
        _exit(consumer_ro_write_body(&a));
    if (a.mode == CONS_MODE_WRITER)
        _exit(consumer_writer_body(&a));
    _exit(consumer_io_body(&a));
}

ConsumerIoResult consumer_io(const std::string& node, const void* wbuf,
                             size_t len, uint64_t off, const ConsumerIoOpts& o) {
    // argv, in decode_io_argv's order. Decimal integers and the path last, so
    // nothing here needs quoting and nothing can be ambiguous about where a
    // field ended.
    char a_mode[4], a_fd[12], a_flags[16], a_tries[16], a_write[4], a_off[24], a_len[24];
    snprintf(a_mode, sizeof(a_mode), "%d", (int)CONS_MODE_IO);
    snprintf(a_fd, sizeof(a_fd), "%d", CONS_CHANNEL_FD);
    snprintf(a_flags, sizeof(a_flags), "%d",
             (o.read_only ? O_RDONLY : O_RDWR) | (o.direct ? O_DIRECT : 0));
    snprintf(a_tries, sizeof(a_tries), "%d", o.open_tries > 0 ? o.open_tries : 1);
    snprintf(a_write, sizeof(a_write), "%d", o.read_only ? 0 : 1);
    snprintf(a_off, sizeof(a_off), "%llu", (unsigned long long)off);
    snprintf(a_len, sizeof(a_len), "%llu", (unsigned long long)len);

    ConsumerSpawn s;
    s.node = node;
    s.argv = {CONS_CHILD_ARG, a_mode, a_fd, a_flags, a_tries, a_write, a_off, a_len,
              node.c_str()};
    s.layout = channel_layout(CONS_MODE_IO, len);
    s.wbuf = wbuf;
    s.len = len;
    s.timeout = o.timeout;
    return consumer_spawn(s);
}

ConsumerIoResult consumer_spawn_argv(const std::vector<std::string>& argv, uint64_t timeout) {
    ConsumerIoResult refused;
    // Name the node, not the sentinel: the path is argv's last element by
    // contract, and the refusal below prints the offending first element itself.
    refused.node = argv.empty() ? std::string("?") : argv.back();
    // Refused rather than spawned: see CONS_CHILD_ARG for what a child that does
    // not see the sentinel is.
    if (argv.empty() || argv[0] != CONS_CHILD_ARG) {
        refused.status = EINVAL;
        refused.stage = CONS_ARGV;
        LOG_ERROR_RETURN(EINVAL, refused, "a consumer child's argv must start with the sentinel `, not `",
                         CONS_CHILD_ARG, argv.empty() ? "?" : argv[0].c_str());
    }

    ConsumerSpawn s;
    // The report page alone. A child whose argv does not decode never reaches an
    // IO region, and one that does would size it from the very argv this call is
    // malformed on purpose -- so there is no length here that could be right.
    s.layout = channel_layout(CONS_MODE_IO, 0);
    s.node = refused.node;
    s.timeout = timeout;
    for (const auto& a : argv)
        s.argv.push_back(a.c_str());
    return consumer_spawn(s);
}

void consumer_set_suite_body(ConsumerSuiteBody body) {
    g_suite_body = body;
}

ConsumerIoResult consumer_spawn_suite(const std::vector<std::string>& args,
                                      const std::string& node, uint64_t timeout) {
    ConsumerIoResult refused;
    refused.node = node;
    // Refused in the parent rather than sent: a child that finds no body exits with a
    // structural code the caller would then have to tell apart from a verdict, and the
    // parent is the side that knows whether it installed one.
    if (!g_suite_body) {
        refused.status = EINVAL;
        refused.stage = CONS_NO_BODY;
        LOG_ERROR_RETURN(EINVAL, refused, "no suite child body is installed, so no ` child can be spawned", node.c_str());
    }
    char a_mode[8], a_fd[12];
    snprintf(a_mode, sizeof(a_mode), "%d", (int)CONS_MODE_SUITE);
    snprintf(a_fd, sizeof(a_fd), "%d", CONS_CHANNEL_FD);

    ConsumerSpawn s;
    s.node = node;
    s.argv = {CONS_CHILD_ARG, a_mode, a_fd};
    for (const auto& x : args)
        s.argv.push_back(x.c_str());
    // LAST, as every consumer argv puts its node: elements pass through verbatim, so a
    // path needs no quoting and a suite decoder can count on the position.
    s.argv.push_back(node.c_str());
    // The report page alone. A suite tag carries no length, so channel_io_bytes() sizes
    // no payload for it -- and the child derives the same layout from the same (tag, 0),
    // which is what keeps the two sides reading one another's page at one offset.
    s.layout = channel_layout(CONS_MODE_SUITE, 0);
    s.timeout = timeout;
    return consumer_spawn(s);
}

bool consumer_reap(ConsumerIoResult& r, uint64_t timeout) {
    if (r.reaped)
        return true;
    if (r.pid <= 0)
        LOG_ERROR_RETURN(EINVAL, false, "there is no consumer child to wait for");
    ConsumerReport* rep = (ConsumerReport*)r.shm;
    if (!rep)
        LOG_ERROR_RETURN(EINVAL, false, "the consumer child ` of ` has no result channel left",
                         (int64_t)r.pid, r.node);
    int st = 0, w = 0;
    uint64_t elapsed = 0;
    // off the vcpu: it is the same bounded WNOHANG/nanosleep poll
    run_off_vcpu([&] {
        w = consumer_wait(r.pid, timeout ? timeout : CONSUMER_TIMEOUT_US,
                          &st, &elapsed, 10 * 1000 * 1000);
    });
    r.elapsed_us += elapsed;
    if (w == 0)
        LOG_ERROR_RETURN(ETIMEDOUT, false, "the abandoned consumer child ` of ` is still running after ` us more",
                         (int64_t)r.pid, r.node, elapsed);
    r.reaped = w > 0;
    // Only a collected child is known to have stopped running. -1 means it is gone
    // without a status to read, which says nothing about when it stopped, so
    // `hung` is left as it was and consumer_decode's own log carries the diagnosis.
    if (r.reaped)
        r.hung = false;
    consumer_decode(r, rep, st, w > 0);
    consumer_release(r);
    return r.reaped;
}

void consumer_release(ConsumerIoResult& r) {
    if (r.shm) {
        ::munmap(r.shm, r.shm_size);
        r.shm = nullptr;
        r.shm_size = 0;
    }
}

// ---------------------------------------------------------------------------
// single-shot device IO and the deterministic pattern
// ---------------------------------------------------------------------------

std::vector<char> pattern(uint8_t seed, size_t n) {
    std::vector<char> b(n);
    for (size_t i = 0; i < n; i++)
        b[i] = (char)(seed + i * 131);
    return b;
}

int device_io(const std::string& node, const void* wbuf, size_t len,
              uint64_t off, const DeviceIoOpts& o) {
    // The read-back lands in the result channel and the comparison against
    // `wbuf` runs in the child, which is the only side that sees both.
    ConsumerIoResult r;
    run_off_vcpu([&] {
        ConsumerIoOpts c;
        c.read_only = o.read_only;
        c.direct = o.direct;
        c.timeout = o.timeout;
        r = consumer_io(node, wbuf, len, off, c);
    });
    if (o.report)
        *o.report = r;
    else if (r.hung)
        consumer_release(r);   // nobody can reap a child whose pid was not kept
    if (r.status == 0 && o.backend && !o.read_only) {
        std::vector<char> bbuf(len);
        iovec iov{bbuf.data(), len};
        if (o.backend->preadv(&iov, 1, (off_t)off) != (ssize_t)len)
            return EIO;
        if (memcmp(wbuf, bbuf.data(), len))
            return EILSEQ;
    }
    return r.status;
}

// ---------------------------------------------------------------------------
// block formats
// ---------------------------------------------------------------------------

void stress_format(void* buf, size_t len, uint64_t off, uint32_t tid, uint32_t seq) {
    StressBlockHdr h{off, (uint32_t)len, tid, seq, stress_fill(tid, seq)};
    memcpy(buf, &h, sizeof(h));
    memset((char*)buf + sizeof(h), (int)h.fill, len - sizeof(h));
}

int stress_validate(const void* buf, size_t len, uint64_t off,
                    uint32_t* tid, uint32_t* seq) {
    if (len < sizeof(StressBlockHdr) + 8)
        return EINVAL;
    StressBlockHdr h;
    memcpy(&h, buf, sizeof(h));
    if (h.off != off || h.len != len || h.fill != stress_fill(h.tid, h.seq))
        return EILSEQ;
    const uint8_t* p = (const uint8_t*)buf + sizeof(h);
    size_t n = len - sizeof(h);
    uint8_t word[8];
    memset(word, (int)h.fill, sizeof(word));
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
        if (memcmp(p + i, word, 8) != 0)
            return EILSEQ;
    for (; i < n; i++)
        if (p[i] != (uint8_t)h.fill)
            return EILSEQ;
    if (tid) *tid = h.tid;
    if (seq) *seq = h.seq;
    return 0;
}

void stress_format_canonical(void* buf, size_t len, uint64_t off) {
    StressBlockHdr h{off, (uint32_t)len, STRESS_CANON_TID, 0,
                     stress_canon_fill(off, (uint32_t)len)};
    memcpy(buf, &h, sizeof(h));
    memset((char*)buf + sizeof(h), (int)h.fill, len - sizeof(h));
}

void stress_format_poison(void* buf, size_t len) {
    StressBlockHdr h{~0ull, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xee};
    memcpy(buf, &h, sizeof(h));
    memset((char*)buf + sizeof(h), 0xee, len - sizeof(h));
}

std::string stress_diagnose(const void* got, size_t len, uint64_t off) {
    StressBlockHdr h;
    memcpy(&h, got, sizeof(h));
    if (h.off == ~0ull && h.fill == 0xee)
        return "the slot still holds its poison block: the write was lost";
    if (h.off != off || h.len != len)
        return "a foreign block (off=" + std::to_string(h.off) + ", len=" +
               std::to_string(h.len) + "): misrouted IO";
    if (h.fill != stress_canon_fill(h.off, h.len))
        return "the header disagrees with its own fill: corrupted IO";
    return "the header is right but the payload is not: torn IO";
}

// ---------------------------------------------------------------------------
// the stress driver
// ---------------------------------------------------------------------------

void StressResult::report(const char* what, const StressCfg& c) const {
    LOG_INFO("` stress: ` threads x ` iters, ` IOs, ` MiB, ` us, ` failures, first=`",
             what, c.threads, c.iters, DEC(ios).comma(true),
             DEC(bytes >> 20).comma(true), DEC(elapsed_us).comma(true),
             failures, first_error);
}


// Runs on the CALLING OS THREAD: it spawns the child that runs the phase and
// then polls for it with a deadline of its own. From a coroutine use
// stress_off_vcpu() below.
StressResult stress_run(const StressCfg& c, ConsumerIoResult* abandoned) {
    StressResult res;
    uint64_t span = (c.span ? c.span : (c.size > c.base_off ? c.size - c.base_off : 0))
                    & ~(uint64_t)4095;
    // A configuration check rather than IO: it reads no descriptor, so it stays
    // here -- a bad config should not cost a spawn, and it should not come back
    // wearing the stage of a child that ran and then hit it.
    if (!c.size || span < 4096 || c.base_off + span > c.size) {
        res.failures = 1;
        res.first_error = "the span does not fit the device";
        return res;
    }
    uint64_t t0 = stress_now_us();
    res = stress_in_child(c, span, abandoned);
    // Measured here, around the spawn, so it now includes the spawn and the exec
    // of the child that ran the phase as well as the phase itself.
    res.elapsed_us = stress_now_us() - t0;
    return res;
}


// Coroutine-safe wrapper: the spawn and the bounded wait both run on an OS thread
// while this vcpu keeps serving the device under test.
StressResult stress_off_vcpu(const StressCfg& c, ConsumerIoResult* abandoned) {
    StressResult res;
    run_off_vcpu([&] { res = stress_run(c, abandoned); });
    return res;
}

int stress_node_both_modes(const std::string& node, uint64_t size, const char* label,
                           int shared_threads) {
    std::string l_disjoint = std::string(label) + " disjoint";
    std::string l_shared = std::string(label) + " shared";
    StressCfg s;
    s.node = node;
    s.size = size;
    s.flush = true;
    auto disjoint = stress_off_vcpu(s);
    disjoint.report(l_disjoint.c_str(), s);

    s.mode = StressMode::SHARED;
    s.threads = shared_threads;
    s.flush = false;
    auto shared = stress_off_vcpu(s);
    shared.report(l_shared.c_str(), s);

    int failures = disjoint.failures + shared.failures;
    if (disjoint.failures)
        LOG_ERROR("` stress: `", l_disjoint, disjoint.first_error);
    if (shared.failures)
        LOG_ERROR("` stress: `", l_shared, shared.first_error);
    // a phase that completed no IO at all passed nothing, whatever its counter
    if (!disjoint.ios || !shared.ios) {
        LOG_ERROR("` stress moved no IO (disjoint ` / shared `)", label,
                  disjoint.ios, shared.ios);
        failures++;
    }
    return failures;
}

// ---------------------------------------------------------------------------
// fixture scaffolding
// ---------------------------------------------------------------------------

// A prerequisite a host does not meet is a FAILED case, never a skipped one: a
// skip is invisible in the pass count, so a suite whose every case found no kernel
// module, or no root, reports "N passed" having run nothing (tcmu did exactly that
// on a host without target_core_mod, and read as a green run). The reason is still
// recorded, because the fixture bodies that check skip_reason keep working.
void SkippableTest::report_skip(const char* why) {
    LOG_ERROR("[ FAILED ] prerequisite not met, the case cannot run: ", why);
    ADD_FAILURE() << "prerequisite not met, the case cannot run: " << why;
    skip_reason = why;
}

int TestImage::create(const char* p, uint64_t size) {
    path = p;
    ::unlink(p);
    lfs = fs::new_localfs_adaptor();
    if (!lfs)
        LOG_ERROR_RETURN(ENOMEM, -1, "failed to create the localfs adaptor");
    file = lfs->open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (!file) {
        int e = errno;
        LOG_ERROR("failed to create the test image `, ", p, ERRNO());
        delete lfs;
        lfs = nullptr;
        errno = e;
        return -1;
    }
    if (file->ftruncate(size) < 0) {
        int e = errno;
        LOG_ERROR("failed to size the test image ` to `, ", p, size, ERRNO());
        release();
        errno = e;
        return -1;
    }
    return 0;
}

void TestImage::release() {
    if (file) { delete file; file = nullptr; }
    if (lfs) { delete lfs; lfs = nullptr; }
}

// the unlink happens here, not in release(): the suites sweep their transport's
// residue in TearDown (which may still open the image), and only then remove it
TestImage::~TestImage() {
    release();
    if (!path.empty())
        ::unlink(path.c_str());
}

int expect_write_rejected(const std::string& node, uint64_t off, size_t len,
                          ConsumerIoResult* report) {
    ConsumerIoResult r;
    ConsumerStressReport srep;
    memset(&srep, 0, sizeof(srep));
    run_off_vcpu([&] {
        // argv, in decode_ro_write_argv's order, path last
        char a_mode[4], a_fd[12], a_off[24], a_len[24];
        snprintf(a_mode, sizeof(a_mode), "%d", (int)CONS_MODE_RO_WRITE);
        snprintf(a_fd, sizeof(a_fd), "%d", CONS_CHANNEL_FD);
        snprintf(a_off, sizeof(a_off), "%llu", (unsigned long long)off);
        snprintf(a_len, sizeof(a_len), "%llu", (unsigned long long)len);
        ConsumerSpawn s;
        s.node = node;
        s.argv = {CONS_CHILD_ARG, a_mode, a_fd, a_off, a_len, node.c_str()};
        s.layout = channel_layout(CONS_MODE_RO_WRITE, len);
        // The report page's second POD, which is where a child's echoed argv scalars
        // live in every mode and not only in a stress phase's.
        s.stress = &srep;
        r = consumer_spawn(s);
    });
    const EchoField echo[] = {
        {"off", off, srep.echo_off},
        {"len", (uint64_t)len, srep.echo_len},
    };
    const EchoField* bad = (r.reaped && ro_write_body_ran(r.stage))
                               ? echo_mismatch(echo) : nullptr;
    if (bad) {
        // The child's own account goes with it, as stress_in_child drops its
        // counters on the same finding: whatever that child did, it was not the IO
        // this parent asked for, so its verdict is not one a caller can act on.
        r.status = EBADMSG;
        r.stage = CONS_ARGV;
    }
    if (report)
        *report = r;
    else if (r.hung)
        consumer_release(r);   // nobody can reap a child whose pid was not kept
    if (bad)
        LOG_ERROR_RETURN(EBADMSG, EBADMSG, "` write-rejected: the child's argv echo disagrees on `: sent `, decoded `",
                         node, bad->name, bad->sent, bad->got);
    return r.status;
}

// ---------------------------------------------------------------------------
// the restart-window writer
// ---------------------------------------------------------------------------

int BackgroundWriter::start(const std::string& node, const Opts& o) {
    if (running)
        LOG_ERROR_RETURN(EALREADY, -1, "the background writer is already running");
    if (o.block < 4096)
        LOG_ERROR_RETURN(EINVAL, -1, "the writer's block size must be at least 4096");
    final_iters = 0;
    final_errors = 0;
    w = nullptr;
    sent = o;
    // argv, in decode_writer_argv's order, path last
    char a_mode[4], a_fd[12], a_off[24], a_wrap[24], a_blk[24];
    char a_direct[4], a_advance[4], a_verify[4];
    snprintf(a_mode, sizeof(a_mode), "%d", (int)CONS_MODE_WRITER);
    snprintf(a_fd, sizeof(a_fd), "%d", CONS_CHANNEL_FD);
    snprintf(a_off, sizeof(a_off), "%llu", (unsigned long long)o.off);
    snprintf(a_wrap, sizeof(a_wrap), "%llu", (unsigned long long)o.wrap_at);
    snprintf(a_blk, sizeof(a_blk), "%llu", (unsigned long long)o.block);
    snprintf(a_direct, sizeof(a_direct), "%d", o.direct ? 1 : 0);
    snprintf(a_advance, sizeof(a_advance), "%d", o.advance ? 1 : 0);
    snprintf(a_verify, sizeof(a_verify), "%d", o.verify ? 1 : 0);

    ConsumerSpawn s;
    s.node = node;
    s.argv = {CONS_CHILD_ARG, a_mode, a_fd, a_off, a_wrap, a_blk,
              a_direct, a_advance, a_verify, node.c_str()};
    s.layout = channel_layout(CONS_MODE_WRITER, 0);
    s.report_init = writer_report_init;
    s.wait = false;   // this writer outlives the call; stop() is what collects it
    r = consumer_spawn(s);
    if (r.pid <= 0 || !r.shm) {
        // A new abstraction level, so a new line: consumer_spawn named the spawn
        // failure, this names the writer that did not start because of it.
        int e = r.status ? r.status : EIO;
        consumer_release(r);
        LOG_ERROR_RETURN(e, -1, "the background writer on ` never started", node);
    }
    w = (ConsumerWriterReport*)((char*)r.shm + s.layout.writer_off);
    running = true;
    return 0;
}

bool BackgroundWriter::stop(ConsumerIoResult* abandoned, uint64_t timeout) {
    if (!running)
        return true;   // a writer already stopped was not abandoned by this call
    running = false;
    ConsumerWriterReport* wr = w;
    w = nullptr;   // the channel is about to go; nothing may read through it after
    uint64_t budget = timeout ? timeout : CONSUMER_TIMEOUT_US;
    wr->stop_flag.store(1, std::memory_order_relaxed);
    // Off the vcpu and bounded. The writer leaves its loop only once the IO it is
    // inside has returned, and that IO is served by this very process -- so a wait
    // that blocked the vcpu would be waiting on the thing it was blocking. Never a
    // signal: an uninterruptible sleeper cannot be killed, and a writer on a daemon
    // that stopped serving is sitting in exactly that.
    //
    // Relaxed on both sides of the channel is enough and is what the thread this
    // replaced used: these are progress counters with no data depending on them, so
    // there is nothing to order. What DOES order them is the wait itself -- a child
    // that has been collected cannot write again, so every value below is final.
    int st = 0, ww = 0;
    uint64_t elapsed = 0;
    run_off_vcpu([&] {
        ww = consumer_wait(r.pid, budget, &st, &elapsed, 10 * 1000 * 1000);
    });
    r.elapsed_us += elapsed;
    // The last moment these can be read, and both are read after stop() returns.
    final_iters = wr->iters.load(std::memory_order_relaxed);
    final_errors = wr->errors.load(std::memory_order_relaxed);
    if (ww == 0) {
        r.hung = true;
        r.status = ETIMEDOUT;
        r.stage = CONS_TIMEOUT;
        // Logged here rather than left to the caller: the destructor calls stop()
        // too, and nothing there could report what it got back.
        LOG_ERROR("the background writer on ` did not stop within ` us; abandoning pid ` (an uninterruptible sleeper cannot be killed)",
                  r.node, budget, (int64_t)r.pid);
        if (abandoned) {
            *abandoned = r;
            r.pid = -1;      // ownership moved: nothing here may reap or release it
            r.shm = nullptr;
            r.shm_size = 0;
        } else {
            consumer_release(r);   // nobody can reap a child whose pid was not kept
        }
        return false;
    }
    r.reaped = ww > 0;
    // Only a collected child is known to have stopped running. -1 means it is gone
    // without a status to read, which says nothing about when it stopped.
    if (r.reaped)
        r.hung = false;
    consumer_decode(r, (const ConsumerReport*)r.shm, st, ww > 0);
    // The child echoed back every scalar it decoded, and comparing them is what pins
    // this builder to that decoder: a swap of two same-range fields decodes cleanly,
    // so nothing the writer then DID could have shown it. Compared only when the
    // body that publishes them ran -- a structural exit leaves the page at the zeros
    // the channel was born with, and a disagreement about an off nobody sent would
    // sit on top of the failure that actually happened.
    if (r.reaped && writer_body_ran(r.stage)) {
        const EchoField echo[] = {
            {"off", sent.off, wr->echo_off},
            {"wrap_at", sent.wrap_at, wr->echo_wrap_at},
            {"block", (uint64_t)sent.block, wr->echo_block},
            {"direct", (uint64_t)(sent.direct ? 1 : 0), wr->echo_direct},
            {"advance", (uint64_t)(sent.advance ? 1 : 0), wr->echo_advance},
            {"verify", (uint64_t)(sent.verify ? 1 : 0), wr->echo_verify},
        };
        if (const EchoField* f = echo_mismatch(echo)) {
            final_errors++;
            LOG_ERROR("the background writer on ` decoded ` as `, but the parent sent `",
                      r.node, f->name, f->got, f->sent);
        }
    }
    consumer_release(r);
    return r.reaped;
}

uint64_t BackgroundWriter::iters() const {
    return w ? w->iters.load(std::memory_order_relaxed) : final_iters;
}

int BackgroundWriter::errors() const {
    return w ? w->errors.load(std::memory_order_relaxed) : final_errors;
}

bool BackgroundWriter::wait_iters(uint64_t n, uint64_t timeout) {
    uint64_t deadline = photon::now + timeout;
    while (iters() < n) {
        if (photon::now >= deadline)
            return false;
        photon::thread_usleep(1000);
    }
    return true;
}

// ---------------------------------------------------------------------------
// vcpu placement observation
// ---------------------------------------------------------------------------

// The vcpu set is written from several OS threads at once (one per pool vcpu),
// so it needs a real lock. photon::mutex, not std::mutex: the callers are
// coroutines, and a std::mutex would stall a whole vcpu for the duration.
// The critical section is a linear scan of a <= 64-element vector plus at most
// one push_back, so contention is not a concern either way.
void RecordingFile::record() {
    // Before the gate, and that ordering is the whole use of the counter: it has
    // to count what ARRIVED, including everything the gate is holding.
    arrivals.fetch_add(1, std::memory_order_relaxed);
    // Ahead of m_lock, deliberately: the gate's whole point is that every gated IO
    // parks AT THE SAME TIME, so a caller can observe a device with its in-flight
    // count pinned at a cap. Waiting under the mutex would let them through one at
    // a time and the pinned state would never exist.
    if (gated) {
        // wait_interruptible, not wait: tearing a serving queue down interrupts
        // every coroutine still parked in the backend and expects it to leave at
        // that point, and semaphore::wait is documented as the uninterruptible
        // wrapper -- it swallows the interrupt and parks again, so a tag held here
        // never leaves and the teardown waiting for it never ends. An interrupt
        // only reaches this point while the device is going away, when where the IO
        // ran is no longer an observation worth keeping.
        if (gate.wait_interruptible(1) < 0)
            return;
    }
    auto* v = photon::get_vcpu();
    SCOPED_LOCK(m_lock);
    for (auto* x : m_vcpus)
        if (x == v) return;
    m_vcpus.push_back(v);
}

// The accessors copy under the lock instead of handing out a reference: while
// the caller iterates, a pool vcpu could still be inside record()'s push_back.
std::vector<photon::vcpu_base*> RecordingFile::vcpus() {
    SCOPED_LOCK(m_lock);
    return m_vcpus;
}

size_t RecordingFile::vcpu_count() {
    SCOPED_LOCK(m_lock);
    return m_vcpus.size();
}

bool RecordingFile::ran_on(photon::vcpu_base* v) {
    SCOPED_LOCK(m_lock);
    for (auto* x : m_vcpus)
        if (x == v) return true;
    return false;
}

void RecordingFile::reset() {
    SCOPED_LOCK(m_lock);
    m_vcpus.clear();
}

photon::fs::IFileSystem* RecordingFile::filesystem() { return m_file->filesystem(); }
ssize_t RecordingFile::pread (void* buf, size_t count, off_t offset) { record(); return m_file->pread(buf, count, offset); }
ssize_t RecordingFile::preadv(const struct iovec* iov, int iovcnt, off_t offset) { record(); return m_file->preadv(iov, iovcnt, offset); }
ssize_t RecordingFile::pwrite(const void* buf, size_t count, off_t offset) { record(); return m_file->pwrite(buf, count, offset); }
ssize_t RecordingFile::pwritev(const struct iovec* iov, int iovcnt, off_t offset) { record(); return m_file->pwritev(iov, iovcnt, offset); }
ssize_t RecordingFile::pwritev2(const struct iovec* iov, int iovcnt, off_t offset, int flags) { record(); return m_file->pwritev2(iov, iovcnt, offset, flags); }
ssize_t RecordingFile::read  (void* buf, size_t count) { record(); return m_file->read(buf, count); }
ssize_t RecordingFile::readv (const struct iovec* iov, int iovcnt) { record(); return m_file->readv(iov, iovcnt); }
ssize_t RecordingFile::write (const void* buf, size_t count) { record(); return m_file->write(buf, count); }
ssize_t RecordingFile::writev(const struct iovec* iov, int iovcnt) { record(); return m_file->writev(iov, iovcnt); }
off_t RecordingFile::lseek(off_t offset, int whence) { return m_file->lseek(offset, whence); }
int RecordingFile::fsync() { record(); return m_file->fsync(); }
int RecordingFile::fdatasync() { record(); return m_file->fdatasync(); }
int RecordingFile::fchmod(mode_t mode) { return m_file->fchmod(mode); }
int RecordingFile::fchown(uid_t owner, gid_t group) { return m_file->fchown(owner, group); }
int RecordingFile::fstat(struct stat* buf) { return m_file->fstat(buf); }
int RecordingFile::ftruncate(off_t length) { record(); return m_file->ftruncate(length); }
int RecordingFile::fallocate(int mode, off_t offset, off_t len) { record(); return m_file->fallocate(mode, offset, len); }
int RecordingFile::close() { return m_file->close(); }

TestPool::TestPool(size_t n)
    : pool(new photon::WorkPool(n, TEST_EVENT_ENGINE, TEST_IO_ENGINE)) {}

TestPool::~TestPool() {
    delete pool;
}

int count_mq_dirs(const std::string& name) {
    char path[256];
    snprintf(path, sizeof(path), "/sys/block/%s/mq", name.c_str());
    DIR* d = opendir(path);
    if (!d)
        return -1;
    DEFER(closedir(d));
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d)))
        if (e->d_type == DT_DIR && e->d_name[0] != '.')
            n++;
    return n;
}

}  // namespace test
}  // namespace blk
}  // namespace photon
