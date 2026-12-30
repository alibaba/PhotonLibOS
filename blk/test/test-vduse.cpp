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

// Built only on Linux (the vduse transport is LINUX-gated). The VduseTest cases require
// root, the vduse + virtio_vdpa modules and iproute2's `vdpa` tool; without them those
// print a skip notice and return (see test::SkippableTest). VduseConfigTest and the
// VduseDevlock / iotlbBudget / iotlbReclaim cases at the bottom are ungated and run
// wherever this file builds.
//
// blk/vduse.cpp, TEXTUALLY, and it has to be here rather than further down: the
// iotlbBudget and iotlbReclaim cases need Iotlb, VduseDeviceImpl, vq_tick,
// VqVduse::begin_reading and VDUSE_STALE_FLUSH_BYTES, the derived-capacity case needs
// derive_vq_capacity, and the tombstone case needs the devlock primitives vduse.cpp
// reaches through blk/utils.h -- all of them file-local to that translation unit or
// invisible through the public header -- and the split-ring structs the rescue sentinel
// walks come from blk/utils.h through it, so everything below, the sentinel included,
// has to see those definitions.
//
// Two consequences, both measured on the linked binary rather than inferred.
//
// This executable now DEFINES the transport and imports none of it from libphoton.so
// (`nm -C` on it shows VduseDeviceImpl and new_vduse_controller defined locally;
// `nm -DC --undefined-only` shows no VduseDeviceImpl imports). Every case below
// therefore exercises a textual copy built with this target's flags, not the shipped
// library. That is inert today -- vduse.cpp and everything it includes from blk/
// reference none of the library-only defines (PHOTON_URING, ENABLE_CURL,
// PHOTON_GLOBAL_INIT_OPENSSL), and -fPIE vs -fPIC is not semantic -- but it becomes a
// silent divergence the day one of them gains such a conditional. If a case here ever
// fails in a way the library does not reproduce, check that first.
//
// And the sentinel lost a property it used to have. It still hand-rolls its own ring
// walk and never calls the engine, so it stays a diagnostic peer of the kernel's driver
// rather than a user of the engine; but its split-ring layout is now the engine's own
// copy from blk/utils.h, where it used to be an independent one in this file. A layout
// bug in the engine's copy would now break the tool whose job is to rescue from the
// engine. That was traded deliberately, for one vduse test binary instead of two.
#include "../vduse.cpp"

// The consumer side (the vdpa bus attach that turns the VDUSE registration into
// a /dev/vdX) is orchestrated by the tests themselves -- mirroring production,
// where QEMU's vhost-vdpa or an operator's `vdpa dev add` plays that role.
// CRITICAL ordering (a lesson paid for with a wedged VM): the daemon must serve
// BEFORE the consumer attaches, and the consumer must be detached BEFORE the
// daemon stops -- an unserved vduse device leaves any process touching its
// /dev/vdX in unkillable D state.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // O_DIRECT
#endif

#include "../blk.h"
// The VDUSE uapi copies, for the one registration blk cannot create (see
// raw_vduse_create). Shared with vduse.cpp instead of taken from
// <linux/vduse.h>: that header arrived in the kernel later than many build
// hosts' header packages, so a translation unit that includes it does not
// compile there at all.
#include "../vduse-uapi.h"

#include "../../test/gtest.h"
#include "harness.h"

#include <photon/photon.h>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/iovector.h>
#include <photon/common/utility.h>
#include <photon/fs/localfs.h>
#include <photon/thread/thread.h>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/fs.h>
// All three are C++-safe; <linux/virtio_ring.h> is the one that is not -- its inline
// vring_init() assigns void* to typed pointers -- which is why the split-ring structs
// the rescue sentinel walks are a hand copy in blk/utils.h, reached through the include
// of vduse.cpp above. blk/vduse-cli.cc keeps its own copy for the same reason.
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// POSIX names this but leaves the declaration to the implementation, and not every
// <unistd.h> supplies it. The rescue sentinel below hands it to posix_spawnp, which
// is the only reason this file needs it.
extern char** environ;

namespace photon {
namespace blk {

static const char IMG_PATH[]       = "/tmp/photon-blk-vduse.img";
static constexpr uint64_t IMG_SIZE = 64ull << 20;
static const char TEST_NAME[]      = "photon-vduse-test";   // the vduse device name
static const char NAME_PREFIX[]    = "photon-vduse";        // sweep filter

// The lock directory every controller in this suite is built on. Stated here rather
// than left to a library default, because there is no default: a directory two
// applications share lets each one's orphan scan adopt the other's devices. Every
// tombstone path this file checks is built from it, so the suite cannot drift onto
// one directory for its controllers and probe another.
static const char SUITE_LOCKS[] = "/run/photon-blk";

static constexpr uint64_t IO_OFF = 1ull << 20;   // 1 MiB
static constexpr size_t   IO_LEN = 256ull << 10; // 256 KiB

// The iotlb byte counters the mapping-budget cases below call -- vduse_iotlb_live_bytes,
// vduse_iotlb_stale_bytes, vduse_iotlb_flush_budget -- used to be declared here, because
// the cache's type is local to blk/vduse.cpp and appears in no header, so nothing outside
// that translation unit could read how much mapping it holds. The textual include above
// now supplies their definitions, so there is nothing left to declare; vduse.cpp's own
// comment on the seam block is where their contract lives.

// attach a vduse registration to the vdpa bus; returns the new /dev/vdX ("" on
// failure). Identifies OUR device by diffing /sys/block -- never by guessing a
// vd letter (the VM's own disks are virtio-blk too).
static std::string vdpa_attach(const char* name) {
    std::string cmd =
        "ls /sys/block | sort > /tmp/pv.before;"
        " vdpa dev add mgmtdev vduse name ";
    cmd += name;
    cmd += " 2>&1 || { echo VDUSE_TEST_ATTACH_FAIL; exit 0; };"
           " for i in $(seq 60); do"
           "  ls /sys/block | sort > /tmp/pv.after;"
           "  new=$(comm -13 /tmp/pv.before /tmp/pv.after | head -1);"
           "  [ -n \"$new\" ] && [ -b /dev/$new ] && { echo $new; exit 0; };"
           "  sleep 0.2;"
           " done;"
           " echo VDUSE_TEST_ATTACH_TIMEOUT";
    std::string out = test::sh_off_vcpu(cmd);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    if (out.empty() || out.find("VDUSE_TEST_ATTACH") != std::string::npos) {
        LOG_ERROR("vdpa attach of ` failed: `", name, out);
        return "";
    }
    return "/dev/" + out;
}

// Whether one of this suite's flock tombstones is CLAIMED right now: "HELD",
// "not-held", or "missing". Only a lock still held is residue -- the FILE surviving
// is the convention, since devlock_release() unlocks and closes and never unlinks --
// while a held lock hides a device from every later scan, because devlock_free()
// reads 0 and list_orphans() skips the entry. "missing" is its own answer rather than
// folded into not-held: a successful destroy_orphan() unlinks the tombstone, and
// reading that as "free" would turn the difference between the two outcomes into
// nothing. File-local rather than in the harness, which also compiles on macOS where
// neither this nor fd_count() below has the interface it needs.
static const char* lock_state(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return "missing";
    DEFER(::close(fd));
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0)
        return "HELD";
    ::flock(fd, LOCK_UN);
    return "not-held";
}

// The bare removal. Every caller in this file goes through vdpa_detach() below, which
// is the only place allowed to issue it.
static void vdpa_del(const char* name) {
    std::string cmd = "vdpa dev del ";
    cmd += name;
    cmd += " 2>/dev/null; true";
    test::sh_off_vcpu(cmd);
}

// Is a vdpa consumer attached to this registration? The bus directory is the kernel's
// own record, and asking it is a stat -- no genl command is sent, which is the point,
// since a genl command against an unserved registration is what wedges.
static bool vdpa_attached(const char* name) {
    std::string p = std::string("/sys/bus/vdpa/devices/") + name;
    return ::access(p.c_str(), F_OK) == 0;
}

// Serve an orphaned registration through the product path, remove its consumer while
// it is served, then let go. start() on an orphan IS the productized rescue, so this
// needs no raw uapi. list_orphans() both finds the registration and proves nothing else
// is serving it: a tombstone is claimed before the char dev is opened and released by
// detach(), so an orphan that scan lists is unserved by construction -- and a scan
// cannot see one whose tombstone is missing at all, devlock_free() answering -1 for it.
// The recorded capacity is what stops the adopt being refused for config drift.
// Returns false if the registration could not be served, leaving it as it was found.
static bool rescue_serve(const char* name) {
    auto c = new_vduse_controller(SUITE_LOCKS);
    if (!c)
        return false;
    DEFER(delete c);
    for (auto& rec : c->list_orphans()) {
        if (rec.identity != name)
            continue;
        BlkConfig cfg;
        cfg.info.identity = rec.identity;
        cfg.info.size = rec.size ? rec.size : (4 << 20);
        auto d = c->new_device(cfg);
        if (!d)
            return false;
        DEFER(delete d);
        auto l = fs::new_localfs_adaptor();
        if (!l)
            return false;
        DEFER(delete l);
        auto f = l->open(IMG_PATH, O_RDWR | O_CREAT, 0644);
        if (!f)
            return false;
        if (d->start(f, /*ownership=*/true) < 0) {
            delete f;   // a refused start leaves the backend the caller's to delete
            return false;
        }
        vdpa_del(name);
        d->shutdown();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// the rescue sentinel
//
// blk/vduse-cli.cc's `rescue` subcommand, ported into a spawned child of this
// suite so that vdpa_detach() below can clean instead of decline. The recipe it ports
// is the one that has been run by hand to recover a wedged machine, so every step
// cites the line it came from; the places that are NOT the recipe are each marked at
// the point they diverge and each says why.
//
// A child of this process and not a photon thread in it. Two reasons, and only the
// second is about isolation:
//   - The removal has to be issued by somebody other than the daemon that serves it:
//     `vdpa dev del` blocks in the kernel's queue freeze until a daemon answers the
//     requests it is waiting on. rescue_serve() gets that by adopting on this vcpu and
//     running the command off it (sh_off_vcpu); the sentinel gets it by launching the
//     command as a child of its own and going on serving.
//   - The guard only reaches a rescue once something has ALREADY gone wrong -- an
//     assertion failed and a DEFER is running on the way out, or a sweep found residue
//     a previous run left. This process is therefore the least trustworthy place to
//     recover from, and harness.h's isolation comment records the measurement: a thread
//     of this process parked in an uninterruptible sleep kept the daemon's control
//     device referenced for as long as the process existed, while releasing it is a
//     precondition of the re-attach that alone could complete the IO. A spawned child
//     holds none of this process's descriptors or mappings. And the part that decides
//     it: a child the parent's deadline ABANDONS keeps serving, whereas an in-process
//     rescue that hit a deadline would simply stop -- producing the unserved
//     registration this guard exists to prevent.
//
// WHAT IT COVERS, and what it does not. It is not a reason to relax vdpa_detach():
//   - It adopts by opening /dev/vduse/<name> itself, so it needs no tombstone and no
//     capacity record. Those two are exactly what rescue_serve()'s product path is
//     refused by: list_orphans() skips a registration whose tombstone is missing
//     (its devlock_free() != 1 continue), and start() refuses an adoption whose
//     recorded capacity its config disagrees with (validate_adopted_capacity()).
//   - It serves virtqueue INDEX 0 ONLY, and that is THIS sentinel's limit, not the
//     recipe's: vduse-cli.cc's vq_refresh() sets vi.index = vq.index, and cmd_rescue()
//     loops over every queue discover_vqs() found. What is still true is that a
//     registration's queue count has no readback ioctl: `vqprobe` exists to measure
//     whether VDUSE_VQ_GET_INFO even bounds its index (its `WHY vqprobe EXISTS`
//     block), and discover_vqs() turns that refusal into the count rescue serves by.
//     This sentinel does neither, so a MULTIQUEUE registration whose backlog sits on
//     another queue is NOT covered: the removal blocks, the sentinel keeps serving
//     it, and the parent's deadline abandons the sentinel rather than let it go.
//     That is the safe outcome, and it is not a rescue.
//   - It answers a request as a NULL device: reads come back zeroed and every status
//     byte is VIRTIO_BLK_S_OK (vduse-cli.cc's serve_vq()), which is what lets a wedged
//     partition scan see invalid partitions and give up cleanly (serve_vq()'s own
//     header comment). It is a drain, not a backend, so it must never be pointed at
//     a device whose data anybody still wants.
//   - It never destroys the registration (vduse-cli.cc's cmd_rescue(): it sets
//     RESCUE mode and releases with close(dev_fd), issuing no DESTROY_DEV). The
//     registration is not ours to destroy, and DESTROY_DEV answers EBUSY while a
//     daemon is connected anyway (cmd_destroy()'s EBUSY branch) -- so what the
//     sentinel leaves behind is a served-then-released registration with no
//     consumer, which sweep()'s adopt can take.
//   - Its descriptor walk is the recipe's deliberately lax one: capped at 32 steps but
//     never bounded against the ring size (vduse-cli.cc's "As a root-only diagnostic"
//     header paragraph). The peer here is the local kernel's virtio_vdpa driver and the
//     operator is root, so a malformed ring means the diagnosis was needed in the first
//     place. Do not copy it into the library.
// ---------------------------------------------------------------------------

// The split vring the rescue sentinel walks is blk/utils.h's copy, reached through the
// textual include of vduse.cpp at the top of this file. It used to be an independent
// copy here -- identical to utils.h's but for VRING_DESC_F_INDIRECT, which the walk does
// not test and which the recipe's does not either (serve_vq()'s "no indirect
// descriptors" note on its chain walk). Keeping two was what allowed this file to claim
// it did not reach into blk/'s internals; the include removed that option, since one
// translation unit holding both copies is four redefinition errors. What the sentinel
// still has is its own walk: it never calls the engine.

// The sentinel's step codes, written into ConsumerReport::stage. SENT_DONE is
// ConsumerStage's CONS_DONE and means the same thing; the rest start at 1000 so that
// none of them can be read as one of the harness's -- those name the steps of a
// consumer IO, and this child does no consumer IO. consumer_stage_name() answers "?"
// for them, which is why sentinel_rescue() names the step in its own log line.
enum SentinelStep : int32_t {
    SENT_DONE    = 0,
    SENT_ARGV    = 1000,   // its own argv did not decode
    SENT_OPEN,             // open("/dev/vduse/<name>")
    SENT_VQ,               // VDUSE_VQ_GET_INFO, or mapping one of the three rings
    SENT_DEL,              // posix_spawnp of the removal
    SENT_MSG,              // reading a kernel message, or replying to one
    SENT_DEL_RC,           // the removal's exit status, carried in `child_errno`
};

static const char* sentinel_step_name(int32_t s) {
    switch (s) {
    case SENT_DONE:   return "nothing failed";
    case SENT_ARGV:   return "decoding its argv";
    case SENT_OPEN:   return "opening the registration's char device";
    case SENT_VQ:     return "resolving virtqueue 0's three rings";
    case SENT_DEL:    return "launching the removal";
    case SENT_MSG:    return "a kernel message";
    case SENT_DEL_RC: return "the removal's own exit status";
    }
    return "?";
}

// `timeout`'s bound on the removal the sentinel launches. The recipe writes 10 for the
// same command (vduse-cli.cc's cleanup()) but the comment there says the 10 bounds
// nothing: `timeout` signals a D-state child, cannot reap it, and waits -- the first of
// its TWO TRAPS. This is wider in any case, because a removal that is BEING SERVED can
// legitimately take longer than one that is not, and killing it early is what leaves a
// half-attached device behind (the MEASURED RECOVERY ORDER block's steps 3 and 5).
static constexpr uint32_t SENT_DEL_TIMEOUT_SECS = 30;
// The parent's deadline for the sentinel, and it has to sit ABOVE the removal's own
// bound: a deadline that expired while the sentinel was still working abandons the only
// daemon the registration has. That is the failure mode by design -- the harness
// abandons and never signals, so a deadline that is too short costs a child left
// running, not a registration left unserved -- but it is residue either way, and this is
// the margin that keeps it from being the common case.
static constexpr uint64_t SENT_WAIT_US = (SENT_DEL_TIMEOUT_SECS + 30) * 1000000ull;
// How many 100 ms looks the parent takes for the consumer to disappear once the sentinel
// is gone. More than one because the clearing is not instantaneous: the header of
// destroy_orphan_refuses_an_attached_consumer records a census that still showed D state
// the moment the adopter exited, and reading that as failure is how a second removal
// gets issued on top of the first.
static constexpr int SENT_SETTLE_TRIES = 50;

// The sentinel's whole program: state and steps in one class, because this file has a
// suite in it and the child a case spawns cannot reach anything the parent's fixture
// holds. Every method is inline per AGENTS.md's rule for a class defined entirely
// inside a .cpp.
//
// One case drives serve_vq() directly rather than through run(): the recipe's serving
// loop is the only part of blk/vduse-cli.cc this suite can reach at all, since the tool
// itself needs root plus /dev/vduse/control and CI has neither, and the cursors that
// loop ends on are 16 bits for reasons that have nothing to do with a live kernel. That
// case builds its own rings and installs test_translate below, so nothing about the
// child's own path changes -- run() never sets it, and every step the child takes is
// still the recipe's.
class VduseSentinel {
public:
    // The report the harness publishes once run() returns. `stage` and `child_errno`
    // are this file's to fill; `status` and `magic` are the harness's, because "magic
    // last" is the channel's one ordering rule and a rule only one side has to remember
    // is a rule that gets forgotten (see ConsumerSuiteChild).
    test::ConsumerReport* rep = nullptr;
    int32_t step = SENT_DONE;

    int dev_fd = -1;
    uint32_t vq_num = 0;
    vring_desc* desc = nullptr;
    vring_avail* avail = nullptr;
    vring_used* used = nullptr;
    // uint16_t because the vring's own indices are, and these two are compared with
    // `!=` against `avail->idx` and stored into `used->idx`. Wider, serve_vq()'s exit
    // test does not hold at the wrap: with last_avail at 65535 and avail->idx at 0 the
    // loop keeps walking the ring instead of stopping after the one pending entry,
    // leaking one mmap per descriptor it walks (map_iova never unmaps, deliberately)
    // until the process hits vm.max_map_count -- and past 65535 the slot arithmetic
    // takes the remainder of the WIDE cursor while the `used->idx` store that
    // announces it truncates, so the consumer reads a used ring whose elements sit in
    // slots its own index does not describe. The recipe's GET_VQ_STATE reply truncates
    // the same way. serve_stops_at_the_avail_index_wrap is the case that pins this.
    uint16_t last_avail = 0, used_idx = 0;
    bool vq_live = false;
    // The suite's seam over the recipe's IOVA translation, and the one member here a
    // sentinel child leaves alone: a child resolves through the kernel's lazy iotlb,
    // while a case that drives serve_vq() on rings this process built has no
    // registration to ask and installs its own. Null means "ask the kernel", which is
    // what run() gets, so the child's behaviour is untouched by this existing.
    void* (*test_translate)(void* ctx, uint64_t iova, size_t len) = nullptr;
    void* test_ctx = nullptr;

    // The first failure wins, which is the rule the harness's own bodies follow: a later
    // one is usually the same cause surfacing somewhere else, and the first is the one
    // that says what to do about it. Written straight into the report rather than kept
    // here and copied at the end, because the child can be abandoned mid-run and the
    // page is the only thing of it that survives.
    void note(int32_t s, int e) {
        if (step != SENT_DONE)
            return;
        step = s;
        rep->stage = s;
        rep->child_errno = e;
    }

    // vduse-cli.cc's map_iova(). The mapping is leaked on purpose, for the reason that
    // function's own header comment gives: a request's buffer can arrive while a
    // consumer is blocked waiting for it, so there is no safe moment to unmap -- and
    // this process is one _exit() away from handing all of them back at once. That leak
    // is the kernel path's alone: an installed test_translate hands back pointers into
    // the case's own arena and maps nothing, which is what lets a case drive serve_vq()
    // in a loop without exhausting vm.max_map_count. No logging on the two failure
    // paths, unlike the recipe's: this child's stdout and stderr are /dev/null
    // (consumer_spawn redirects them so an abandoned child cannot hold a capture pipe
    // open), so the failures travel in the report instead.
    void* map_iova(uint64_t iova, size_t need) {
        if (test_translate)
            return test_translate(test_ctx, iova, need);
        vduse_iotlb_entry e;
        memset(&e, 0, sizeof(e));
        e.start = iova;
        e.last = iova + need - 1;
        int fd = ::ioctl(dev_fd, VDUSE_IOTLB_GET_FD, &e);
        if (fd < 0)
            return nullptr;
        size_t sz = e.last - e.start + 1;
        int prot = PROT_READ | ((e.perm & VDUSE_ACCESS_WO) ? PROT_WRITE : 0);
        void* base = ::mmap(nullptr, sz, prot, MAP_SHARED, fd, (off_t)e.offset);
        ::close(fd);
        if (base == MAP_FAILED)
            return nullptr;
        return (char*)base + (iova - e.start);
    }

    // vduse-cli.cc's vq_refresh() with `resume_from_used` always set, this being the
    // RESCUE side of that parameter's two uses. The recipe's copy now takes a per-queue
    // struct instead of file-scope state; this one does not. One addition, and it is not
    // the recipe's:
    // vi.num is required to be nonzero, because serve_vq() below takes two remainders
    // by it and a ready-but-countless queue would be a SIGFPE rather than a refusal.
    bool vq_refresh() {
        vduse_vq_info vi;
        memset(&vi, 0, sizeof(vi));
        vi.index = 0;   // queue 0 only: see WHAT IT COVERS above
        if (::ioctl(dev_fd, VDUSE_VQ_GET_INFO, &vi) < 0)
            return false;
        vq_live = false;
        if (!vi.ready || !vi.num || !vi.desc_addr || !vi.driver_addr || !vi.device_addr)
            return false;
        vq_num = vi.num;
        desc = (vring_desc*)map_iova(vi.desc_addr, vi.num * sizeof(vring_desc));
        avail = (vring_avail*)map_iova(vi.driver_addr, sizeof(uint16_t) * (3 + vi.num));
        used = (vring_used*)map_iova(vi.device_addr, sizeof(uint16_t) * 3 +
                                                     sizeof(vring_used_elem) * vi.num);
        if (!desc || !avail || !used)
            return false;   // map_iova failed on one of the three
        used_idx = used->idx;
        // Resume from used->idx and NOT from the kernel's avail_index, which is the whole
        // of `resume_from_used`: the kernel's value is only what the daemon that is now
        // GONE last reported, re-serving a completed request is safe because virtio-blk
        // ops are idempotent, and missing one is not (vq_refresh()'s header comment).
        last_avail = used_idx;
        vq_live = true;
        return true;
    }

    // vduse-cli.cc's serve_vq() with its logs and its PROBE-only signature fill
    // dropped -- this sentinel drains silently. The recipe's copy has since gone
    // per-queue: it takes a struct Vq, names the queue it completed in INJECT_IRQ,
    // and logs a per-queue served row in every shape but a single-queue PROBE, which
    // keeps the row probe has always printed. This one keeps a single set of
    // file-scope state, so it is queue 0's shape. Walks every available chain,
    // answers it as a null virtio-blk device and publishes the used ring.
    int serve_vq() {
        if (!vq_live)
            return 0;
        __sync_synchronize();
        // uint16_t, the width of the field it copies: see the cursor pair's declaration
        // for what a wider one does to the exit test below.
        uint16_t aidx = avail->idx;
        int served = 0;
        while (last_avail != aidx) {
            uint32_t head = avail->ring[last_avail % vq_num];
            ::virtio_blk_outhdr* hdr = nullptr;
            void* data = nullptr;
            uint32_t dlen = 0;
            uint8_t* status = nullptr;
            uint32_t d = head;
            for (int k = 0; k < 32; k++) {   // the recipe's chain cap
                vring_desc* de = &desc[d];
                void* va = map_iova(de->addr, de->len ? de->len : 1);
                if (!va)
                    // Left un-answered and `last_avail` unmoved, exactly as the recipe
                    // leaves it (serve_vq()): the next pass retries the same chain, which
                    // is the only thing that can make progress out of a mapping the
                    // kernel would not hand over the first time.
                    return served;
                if (!(de->flags & VRING_DESC_F_WRITE)) {
                    if (!hdr && de->len >= sizeof(*hdr))
                        hdr = (::virtio_blk_outhdr*)va;
                } else if (de->len == 1 && !(de->flags & VRING_DESC_F_NEXT)) {
                    status = (uint8_t*)va;
                } else if (!data) {
                    data = va;
                    dlen = de->len;   // single data buffer only
                }
                if (!(de->flags & VRING_DESC_F_NEXT))
                    break;
                d = de->next;
            }
            bool is_read = hdr && hdr->type == VIRTIO_BLK_T_IN;
            if (is_read && data)
                memset(data, 0, dlen);   // a read returns zeros; see WHAT IT COVERS
            // OUT (writes) and FLUSH need no action here, as in serve_vq()
            if (status)
                *status = VIRTIO_BLK_S_OK;
            used->ring[used_idx % vq_num].id = head;
            used->ring[used_idx % vq_num].len = (status ? 1 : 0) + ((is_read && data) ? dlen : 0);
            used_idx++;
            last_avail++;
            served++;
        }
        if (served) {
            __sync_synchronize();
            used->idx = used_idx;
            __sync_synchronize();
            uint32_t idx = 0;
            // Tolerated on failure as the recipe tolerates it (serve_vq()): the used ring
            // is already published, so the driver's own next kick finds the completions
            // and there is nothing better to do from here. The recipe passes &vq.index
            // rather than a zero, and warns that a zero would tell queue 0's consumer
            // about completions some OTHER queue published; a zero is right HERE only
            // because this sentinel serves queue 0 and no other.
            if (::ioctl(dev_fd, VDUSE_VQ_INJECT_IRQ, &idx) < 0) { }
        }
        return served;
    }

    // vduse-cli.cc's reply(). `reserved` MUST be zero -- the kernel checks it, as that
    // function's own comment and vduse-uapi.h's note on the field both say.
    int reply(uint32_t rid, uint32_t result, uint32_t vqidx, uint16_t avail_index) {
        vduse_dev_response resp;
        memset(&resp, 0, sizeof(resp));
        resp.request_id = rid;
        resp.result = result;
        resp.vq_state.index = vqidx;
        resp.vq_state.split.avail_index = avail_index;
        if (::write(dev_fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
            return errno ? errno : EIO;
        return 0;
    }

    // vduse-cli.cc's handle_one_msg(), RESCUE side only. `more` is the recipe's return
    // value inverted: true while another message may be waiting, false when the drain
    // ends. The status it returns is the reply's, which the recipe logs and drops.
    // The recipe's copy has since gone multiqueue and this one has not, in two places
    // that matter: it re-runs discover_vqs() at DRIVER_OK when it has no queues yet and
    // then refreshes every queue, and its VDUSE_GET_VQ_STATE bounds the index and
    // answers with THAT queue's cursor, calling a wrong-queue cursor "the same mistake
    // as serving the wrong queue". This copy answers any index with its one queue-0
    // cursor, which is correct only because it serves queue 0 alone.
    int handle_one_msg(bool* more) {
        *more = false;
        vduse_dev_request req;
        ssize_t r = ::read(dev_fd, &req, sizeof(req));
        if (r != (ssize_t)sizeof(req))
            // EAGAIN ends the drain, as it does in handle_one_msg(), and is not an
            // error; a real read error is.
            return (r < 0 && errno != EAGAIN) ? (errno ? errno : EIO) : 0;
        *more = true;
        switch (req.type) {
        case VDUSE_SET_STATUS:
            // Re-adopt on EVERY DRIVER_OK, not only the first handshake: that is the
            // difference the recipe calls out between its two modes (handle_one_msg()'s
            // DRIVER_OK block), and it is
            // what lets a rescue survive the consumer reset+reinit a removal performs.
            if (req.s.status & VIRTIO_CONFIG_S_DRIVER_OK)
                vq_refresh();
            if (req.s.status == 0)
                vq_live = false;   // a reset: the vring is gone until DRIVER_OK again
            return reply(req.request_id, VDUSE_REQ_RESULT_OK, 0, 0);
        case VDUSE_UPDATE_IOTLB:
            if (req.iova.start == 0 && req.iova.last == 0)
                vq_live = false;   // unmap-all: the vring is gone
            return reply(req.request_id, VDUSE_REQ_RESULT_OK, 0, 0);
        case VDUSE_GET_VQ_STATE:
            // No cast, and that is the point of the cursor's width: this reply used to
            // truncate a 32-bit cursor into the uapi's 16-bit avail_index, so the
            // kernel was told a resume point the serve loop had already walked past.
            return reply(req.request_id, VDUSE_REQ_RESULT_OK, req.vq_state.index,
                         last_avail);
        default:
            return reply(req.request_id, VDUSE_REQ_RESULT_OK, 0, 0);
        }
    }

    // The removal, LAUNCHED rather than run -- and this is the one step with no
    // single line in the recipe, because the recipe's two halves are in two processes.
    // Its measured order is `rescue &` and then `vdpa dev del` from the operator's
    // shell -- steps 1 and 3 of the MEASURED RECOVERY ORDER block: the removal blocks
    // in the kernel's queue freeze until a daemon answers the requests it is waiting
    // on, and this child IS that daemon, so running
    // it synchronously here would be waiting on itself. The recipe's own serving
    // process splits the same way when it needs a bus command, putting the whole thing
    // in a background subshell so its loop keeps running (cmd_probe()'s background
    // shell). posix_spawnp keeps
    // the pid, which a subshell would not, and the pid is what the loop below polls.
    // `timeout` is what cleanup() writes for the command, though the comment there says
    // it bounds nothing.
    //
    // No file actions and no attributes: this child's 0,1,2 are already /dev/null, which
    // is where the removal's output belongs, and it has no signal mask worth passing on.
    pid_t launch_del(const char* name) {
        char tmo[8];
        snprintf(tmo, sizeof(tmo), "%u", (unsigned)SENT_DEL_TIMEOUT_SECS);
        // posix_spawnp wants `char* const argv[]`, and a string literal is not a char*
        // in C++11, so each one is cast -- the same cast execv's callers have always
        // made. Nothing downstream writes through an argv element, which is the only
        // way that cast could matter.
        char* const av[] = {(char*)"timeout", tmo, (char*)"vdpa", (char*)"dev",
                            (char*)"del", (char*)name, nullptr};
        pid_t pid = -1;
        if (::posix_spawnp(&pid, "timeout", nullptr, nullptr, av, environ) != 0)
            return -1;
        return pid;
    }

    // The whole sentinel. Returns the status the harness publishes: 0, or an errno.
    int run(int argc, char** argv) {
        // argv[0] this binary, [1] CONS_CHILD_ARG, [2] the mode tag, [3] the channel fd
        // and [4] the registration name LAST -- the position consumer_spawn_suite() puts
        // every argv's node in.
        if (argc != 5 || !argv[4][0]) {
            note(SENT_ARGV, EINVAL);
            return EINVAL;
        }
        const char* name = argv[4];
        char path[VDUSE_NAME_MAX + 16];
        snprintf(path, sizeof(path), "/dev/vduse/%s", name);
        // vduse-cli.cc's cmd_rescue() open, plus O_CLOEXEC -- the one flag this adds, and
        // launch_del() is why: a `timeout`/`vdpa` that inherited the char device would
        // keep the registration held after this child exits, and DESTROY_DEV answers
        // EBUSY while anything is connected (cmd_destroy()'s EBUSY branch). The recipe
        // needs no such flag because it never spawns. The IOTLB descriptors map_iova()
        // takes are closed inside it and no spawn overlaps one: vq_refresh()'s three all
        // complete before launch_del() runs, and the serve loop below spawns nothing.
        // EBUSY here means a live daemon already serves it, so there is nothing to
        // rescue (cmd_rescue()'s "the char device admits a single opener" comment).
        dev_fd = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (dev_fd < 0) {
            int e = errno ? errno : EIO;
            note(SENT_OPEN, e);
            return e;
        }
        DEFER(::close(dev_fd));   // as cmd_rescue() does: this unholds the registration
        // A failure here is FATAL, and that is not the recipe's behaviour: cmd_rescue
        // logs "vq N is not live yet; messages only" per queue and serves messages anyway.
        // With no ring resolved there is no backlog this child can drain, so the removal
        // it is about to launch would block in the freeze with nothing to answer it --
        // and vdpa_detach()'s whole rule is that no removal runs against a registration
        // nothing serves. Failing here leaves the guard declining, which is what it
        // would have done without the sentinel at all.
        if (!vq_refresh()) {
            note(SENT_VQ, EIO);
            return EIO;
        }
        pid_t del = launch_del(name);
        if (del < 0) {
            int e = errno ? errno : EIO;
            note(SENT_DEL, e);
            return e;
        }
        // The recipe's serve loop in cmd_rescue() -- now a loop over every discovered
        // queue rather than one -- with its wall-clock bound replaced by the removal's
        // lifetime. `secs` there bounded a daemon an operator starts and stops; here
        // what decides when serving may stop is the removal in flight, and
        // stopping before it is the one outcome that must not happen -- a child that let
        // go of the char device while a `vdpa dev del` is blocked in the freeze has
        // produced exactly the state this guard exists to prevent. So the loop has NO
        // bound of its own: the parent's deadline is the bound, and what that deadline
        // does on expiry is abandon this child, still serving, rather than signal it.
        int del_status = 0;
        bool have_status = false;
        for (;;) {
            serve_vq();
            struct pollfd pfd = {dev_fd, POLLIN, 0};
            int n = ::poll(&pfd, 1, 100);
            if (n > 0 && (pfd.revents & POLLIN)) {
                bool more = false;
                do {
                    // Noted and then served through: a reply the kernel never got is its
                    // own msg_timeout to expire, and abandoning the loop over it would
                    // strand a removal that is still in flight.
                    int e = handle_one_msg(&more);
                    if (e)
                        note(SENT_MSG, e);
                } while (more);
            }
            pid_t w = ::waitpid(del, &del_status, WNOHANG);
            if (w == del) {
                have_status = true;
                break;
            }
            if (w < 0 && errno != EINTR)
                break;   // ECHILD: collected behind our back, so there is no status
        }
        // The removal's own verdict, and it is a report rather than a decision: the drill
        // ties rc=124 -- `timeout` having killed it -- to a HALF-ATTACHED device and says
        // rc=0 is what a served removal returns (MEASURED RECOVERY ORDER step 3), so the
        // rc alone does not settle it. Only the kernel's bus directory says whether the
        // consumer actually went, and the parent is the side that can read it.
        if (!have_status) {
            note(SENT_DEL_RC, ECHILD);
            return EIO;
        }
        if (WIFEXITED(del_status)) {
            int rc = WEXITSTATUS(del_status);
            if (rc == 0)
                return 0;
            note(SENT_DEL_RC, rc);
            return EIO;
        }
        note(SENT_DEL_RC, 128 + WTERMSIG(del_status));
        return EIO;
    }
};

// The child's entry point. Installed in main() below, ahead of consumer_child_main(),
// because that dispatch is the first thing that could need it and the child re-executes
// this binary rather than being handed a function.
static int vduse_sentinel_child(const test::ConsumerSuiteChild& c) {
    VduseSentinel s;
    s.rep = c.rep;
    return s.run(c.argc, c.argv);
}

// main() calls this ahead of consumer_child_main(), which is the first thing that could
// need the body: the sentinel child is dispatched from there, so the install has to have
// run before it. Not a namespace-scope initializer, whose order against main() is the
// one thing [basic.start.dynamic] leaves implementation-defined for a variable nothing
// odr-uses -- see consumer_set_suite_body().
static void install_vduse_sentinel() {
    test::consumer_set_suite_body(vduse_sentinel_child);
}

// The rescue the product path could not do, in a child of this process. Returns true
// only when the consumer is GONE, which is the one fact the guard needs: with it gone
// there is nothing left for a removal to freeze, and the caller may go on to adopt or
// destroy the registration. A false leaves the registration exactly as it was found --
// stranded, which wedges only the NEXT command sent to it, rather than removed, which
// wedges now.
static bool sentinel_rescue(const char* name) {
    // The identity reaches a path and a `vdpa` argv, so it gets the two checks
    // destroy_orphan() puts on one (its EINVAL refusals of a '/' and of "."/".."):
    // a '/' would name something that is not /dev/vduse/<name>, and "." or ".."
    // resolve to /dev/vduse and /dev, which both exist. No caller here can produce
    // either -- the names come from list_orphans() or from TEST_NAME -- but this is
    // the only thing between a future caller and a sentinel pointed at /dev.
    if (!name || !name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, ".."))
        LOG_ERROR_RETURN(EINVAL, false, "vduse `: refusing to rescue an identity that is not a device name", name ? name : "(null)");
    test::ConsumerIoResult r;
    // Off the vcpu, as every caller of the harness's spawn is: the wait is a
    // WNOHANG/nanosleep poll, and a poll that blocks the vcpu blocks every coroutine on
    // it, including any device this suite is serving in the case that got here. The argv
    // carries no fields of its own, so the registration name -- which consumer_spawn_suite
    // appends last, as every consumer argv's node goes -- is the whole of what the child
    // gets.
    test::run_off_vcpu([&] {
        r = test::consumer_spawn_suite(std::vector<std::string>(), name, SENT_WAIT_US);
    });
    if (r.hung) {
        // Abandoned and deliberately not signalled: it may be blocked in the kernel and a
        // signal cannot reach that. It is still serving, so no removal is in flight
        // against an unserved registration -- the only property this guard exists to
        // protect -- but it holds the single-opener char device until it exits, so an
        // adopt or a DESTROY_DEV of this registration answers EBUSY while it lives.
        test::consumer_release(r);   // nothing here keeps the pid, so nothing can reap it
        LOG_ERROR("the vduse rescue sentinel for ` did not finish within ` us; abandoning pid `, which is still serving the registration", name, SENT_WAIT_US, (int64_t)r.pid);
    } else if ((int32_t)r.stage != SENT_DONE) {
        // A stage below 1000 is the HARNESS's -- a spawn or channel failure, or a body
        // that was never installed -- and only the sentinel's own codes have names here.
        const char* what = (int32_t)r.stage >= SENT_ARGV
                               ? sentinel_step_name((int32_t)r.stage)
                               : test::consumer_stage_name(r.stage);
        LOG_ERROR("the vduse rescue sentinel for ` reported ` (status `, child errno `, exit `)", name, what, r.status, r.child_errno, r.exit_code);
    }
    // The decision is the kernel's own bus directory and not the sentinel's report, for
    // the rc=124 reason above: "the sentinel reported failure" and "the consumer went"
    // are a combination this has to accept, and so is the opposite one. The check is a
    // stat and sends no genl command, which is the property vdpa_attached() exists for.
    bool gone = false;
    test::run_off_vcpu([&] {
        for (int i = 0; i < SENT_SETTLE_TRIES && !gone; i++) {
            gone = !vdpa_attached(name);
            if (!gone)
                ::usleep(100 * 1000);
        }
    });
    // Loud on success and not only on failure: the branch this rescues was never
    // observed to catch anything, and a branch whose only trace is silence is a branch
    // nobody can tell from one that never ran.
    if (gone)
        LOG_INFO("vduse `: the rescue sentinel adopted the registration, removed its consumer while serving it, and let go", name);
    return gone;
}

// What the guard did, so that a case can assert on the branch it took instead of
// inferring it from a log line -- which is how the rescue branch below went unobserved
// across a whole green run: the only trace it left was a message nobody greps for.
enum class DetachOutcome : int {
    NoConsumer,        // nothing was attached, so there was nothing to remove
    ServedByUs,        // our own tombstone was held: a live daemon drained the removal
    AdoptedHere,       // rescue_serve() adopted it in this process, removed it, let go
    RescuedBySentinel, // the spawned sentinel did, because the product path could not
    Withheld,          // declined: `vdpa dev del` was NOT issued
};

// Remove this registration's vdpa consumer -- and never let that removal run against a
// registration nothing serves.
//
// The precondition belongs here rather than in each caller because the callers that
// matter are the ones running after an assertion failed. Removing a consumer of an
// UNSERVED vduse registration blocks forever in the kernel's queue freeze
// (blk_mq_freeze_queue_wait, under del_gendisk via virtblk_remove) waiting on a request
// only a daemon can answer, and it holds the machine-wide genl_lock while blocked, so
// nbd and tcmu stall with it; a task in D state ignores SIGKILL, and recovery is either
// a reboot or vduse-cli.cc's rescue drill. Measured, not theorised: on 2026-10-05
// orphan_recovery's adopt was refused, its DEFER issued a bare `vdpa dev del`, and
// three tasks -- that vdpa, a udev-worker closing the node, and a read-only
// `vdpa dev show` -- sat in D state for 30 minutes.
//
// Declining rather than removing is the fallback and not a fix, and it is the lesser
// rather than the harmless. This used to claim a stranded registration "only wedges the
// NEXT command sent to it"; measured 2026-10-05, with the sentinel mutated away so this
// branch was taken, two tasks (a kworker and a udev-worker) were already in D state and
// the vduse refcount was 2 -- and no genl command had been issued at all. The consumer
// publishes a /dev/vdX, udev opens it, and nothing answers. What survives that
// correction is the comparison: the removal blocks THIS caller inside the kernel's
// queue freeze holding the machine-wide genl_lock, while stranding blocks whoever
// touches the node next, and the drill above clears it. It is loud because the residue
// needs that drill. It is also the LAST branch, and staying reachable is the point of
// the two rescues ahead of it: the sentinel widened what can be cleaned, it did not
// make the decline unreachable, and a decline is still the only correct answer when
// neither rescue could serve the registration.
static DetachOutcome vdpa_detach(const char* name) {
    if (!vdpa_attached(name))
        return DetachOutcome::NoConsumer;   // nothing to remove; the bare command would
                                            // have been a silent no-op
    // A held tombstone means a live daemon is in there serving it, so the removal can
    // drain. That is the normal case: every DEFER here orders the consumer off BEFORE
    // the daemon stops, precisely so that this holds.
    std::string ln = std::string(SUITE_LOCKS) + "/vduse-" + name + ".lock";
    if (!strcmp(lock_state(ln), "HELD")) {
        vdpa_del(name);
        return DetachOutcome::ServedByUs;
    }
    // The cheaper of the two rescues first, and it stays: it goes through the product
    // path, so it adopts with the transport's own validated ring walk and its own
    // capacity and queue-count checks, and it costs no spawn. What it cannot reach is a
    // registration the product path will not take -- no tombstone for list_orphans() to
    // see, a recorded capacity its config disagrees with, or a queue probe that answers
    // EPERM, which sweep()'s own notes record having hit.
    if (rescue_serve(name))
        return DetachOutcome::AdoptedHere;
    if (sentinel_rescue(name))
        return DetachOutcome::RescuedBySentinel;
    LOG_ERROR("vduse `: a consumer is attached to a registration nothing serves, and neither adopting it here nor the rescue sentinel could serve it, so `vdpa dev del` is being withheld -- it would block in the kernel's queue freeze holding the machine-wide genl_lock. Recover the registration with blk/vduse-cli.cc's rescue drill", name);
    return DetachOutcome::Withheld;
}

// How many descriptors this process holds. What it is for: a claim or a control
// channel that a call takes and forgets to give back is invisible to a directory
// listing or an access() check once the file it locked has been unlinked -- a flock
// on a deleted inode shows up in neither. Counting the table does. Measured the same
// way on both sides so the descriptor opendir() itself takes cancels out.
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

// The raw uapi, for the one registration blk cannot create: the create path
// clamps cfg.queues, so nothing reachable through blk.h can declare a vq_num
// above the clamp. System headers only -- pulling blk/utils.h in for its virtio
// structs is what the standing rule spelled out at PEER_MAX_QUEUES below forbids.
// Both return 0 or the errno of the step that failed, captured before the control
// fd is closed, so a DEFER can test the result without depending on errno
// surviving a close(2).
//
// Nothing this creates is ever attached to the vdpa bus, so there is no /dev/vdX
// and nothing that can wedge a process in D state.
static int raw_vduse_create(const char* name, uint32_t vq_num) {
    int c = ::open("/dev/vduse/control", O_RDWR | O_CLOEXEC);
    if (c < 0) {
        int e = errno ? errno : EIO;
        LOG_ERRNO_RETURN(0, e, "raw vduse create: open /dev/vduse/control failed");
    }
    DEFER(::close(c));
    uint64_t ver = 0;   // the classic single-address-space ABI
    if (::ioctl(c, VDUSE_SET_API_VERSION, &ver) < 0) {
        int e = errno ? errno : EIO;
        LOG_ERRNO_RETURN(0, e, "raw vduse create: SET_API_VERSION failed");
    }
    alignas(vduse_dev_config) uint8_t raw[sizeof(vduse_dev_config) + sizeof(::virtio_blk_config)];
    memset(raw, 0, sizeof(raw));
    auto* cc = (vduse_dev_config*)raw;
    snprintf(cc->name, sizeof(cc->name), "%s", name);
    cc->vendor_id = 0x1af4;
    cc->device_id = VIRTIO_ID_BLOCK;
    // Both bits, and ACCESS_PLATFORM is the one that is not obvious: CREATE_DEV
    // answers EINVAL for a device that does not offer it, measured on
    // 7.0.0-31-generic with everything else in this payload held constant.
    cc->features = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_F_ACCESS_PLATFORM);
    cc->vq_num = vq_num;
    cc->vq_align = (uint32_t)sysconf(_SC_PAGESIZE);
    cc->config_size = sizeof(::virtio_blk_config);
    auto* bc = (::virtio_blk_config*)(raw + sizeof(vduse_dev_config));
    bc->capacity = 8192;   // 4 MiB @512
    bc->blk_size = 512;
    bc->num_queues = (uint16_t)vq_num;
    if (::ioctl(c, VDUSE_CREATE_DEV, cc) < 0) {
        int e = errno ? errno : EIO;
        LOG_ERRNO_RETURN(0, e, "raw vduse create: CREATE_DEV of ` with vq_num ` failed", name, vq_num);
    }
    return 0;
}

static int raw_vduse_destroy(const char* name) {
    int c = ::open("/dev/vduse/control", O_RDWR | O_CLOEXEC);
    if (c < 0) {
        int e = errno ? errno : EIO;
        LOG_ERRNO_RETURN(0, e, "raw vduse destroy: open /dev/vduse/control failed");
    }
    DEFER(::close(c));
    uint64_t ver = 0;
    ::ioctl(c, VDUSE_SET_API_VERSION, &ver);   // best effort
    char nm[VDUSE_NAME_MAX];
    memset(nm, 0, sizeof(nm));
    snprintf(nm, sizeof(nm), "%s", name);
    if (::ioctl(c, VDUSE_DESTROY_DEV, nm) < 0) {
        int e = errno ? errno : EIO;
        LOG_ERRNO_RETURN(0, e, "raw vduse destroy: DESTROY_DEV of ` failed", name);
    }
    return 0;
}

// The geometry every config in this file starts from. At file scope rather than a
// fixture member because two fixtures need it: the gated one, and the ungated one
// covering what a constructed device already knows before anything reaches the
// kernel. One definition, so the two cannot drift onto different geometries.
static BlkDevInfo make_info() {
    BlkDevInfo i;
    i.identity = TEST_NAME;
    i.size = IMG_SIZE;
    i.sector_size_shift = 9;
    i.features = FEATURE_FLUSH;
    return i;
}

// The kernel-side state a start() refused part-way through could leave behind,
// as one sortable listing: the vduse registrations, and each of this suite's
// flock files marked HELD or FREE. The lock FILE is expected to survive --
// devlock_release() unlocks and closes, it never unlinks, and the orphan scan
// keys on "file exists and is free" -- so what must not survive is a lock still
// held, which would wedge every later run.
static std::string residue() {
    return test::sh_off_vcpu(
        "{ ls -1 /dev/vduse 2>/dev/null;"
        "  for f in " + std::string(SUITE_LOCKS) +
        "/vduse-*.lock; do [ -e \"$f\" ] || continue;"
        "    flock -n \"$f\" -c true 2>/dev/null && echo \"FREE $f\" || echo \"HELD $f\"; done;"
        "} | sort");
}

// The capacity record inside one of this suite's tombstones, read with plain POSIX
// rather than through the transport. Two reasons: the suite's standing rule is that
// it must not reach into blk/'s internals to learn the values it asserts against,
// and a witness that shared the implementation's own reader would agree with it by
// construction. Returns false for anything that is not exactly one eight-byte
// record -- an empty file, a missing one, a longer one -- because "no record" has
// to be an answer the implementation can distinguish from a recorded capacity, and
// this is how the cases below tell the two apart.
static bool tombstone_capacity(const std::string& name, uint64_t* out) {
    std::string p = std::string(SUITE_LOCKS) + "/vduse-" + name + ".lock";
    int fd = ::open(p.c_str(), O_RDONLY);
    if (fd < 0)
        return false;
    DEFER(::close(fd));
    char buf[64];
    if (::read(fd, buf, sizeof(buf)) != (ssize_t)sizeof(uint64_t))
        return false;
    *out = *(const uint64_t*)buf;
    return true;
}

// The virtio bus publishes the consumer's NEGOTIATED feature set as a
// bitstring -- one char per bit, bit 0 first -- in the sysfs of the virtio
// device the gendisk hangs off. That is the kernel's record of what arrived
// over the wire, not a readback of our own config image, so it is independent
// evidence for the F_MQ gate, and it comes from a different wire field than
// the mq directory count does (the feature word vs config-space num_queues).
// Returns -1 when the attribute cannot be read.
static int virtio_feature_bit(const std::string& kname, uint32_t bit) {
    char path[256];
    snprintf(path, sizeof(path), "/sys/block/%s/device/features", kname.c_str());
    FILE* f = ::fopen(path, "r");
    if (!f)
        return -1;
    DEFER(::fclose(f));
    char buf[128] = {};
    if (!::fgets(buf, sizeof(buf), f))
        return -1;
    return strlen(buf) > bit ? (buf[bit] == '1' ? 1 : 0) : -1;
}

// What the guest reads back as this disk's serial -- the far end of the wire from our
// own `serial` member, not a readback of it.
//
// Read through sh_off_vcpu and NOT with fopen, because the attribute is not cached:
// reading it makes the kernel issue a live GET_ID and block until the device answers.
// This device is served by this process's own photon vcpu, so reading it from that
// vcpu deadlocks the daemon against itself. That is measured, not conjecture: the
// reader sat in uninterruptible sleep in the block layer's request wait, a udev worker
// that later closed the node blocked behind it, neither could be killed, and the
// machine needed a hard reset. sh_off_vcpu runs the read in a child of another OS
// thread, which leaves the vcpu free to serve the GET_ID the read asks for. kname is
// a kernel-assigned node name (vdX), never caller text.
// Returns false when the attribute is missing or unreadable, which the caller treats
// as a failed case rather than substituting a value.
static bool sysfs_serial(const std::string& kname, std::string* out) {
    std::string cmd = "cat /sys/block/";
    cmd += kname;
    cmd += "/serial 2>/dev/null || echo VDUSE_TEST_SERIAL_UNREADABLE";
    std::string s = test::sh_off_vcpu(cmd);
    if (s.find("VDUSE_TEST_SERIAL_UNREADABLE") != std::string::npos)
        return false;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    if (s.empty())
        return false;
    *out = s;
    return true;
}

// The kernel's own per-device bound on how long it waits for a daemon that has gone
// quiet, in microseconds. Read rather than spelled: the transport writes
// BlkConfig::timeout into this same attribute at start(), so what comes back is the
// value the device under test is actually running with, and it is the length of the
// stall that silencing the message loop early can produce. Returns 0 when the
// attribute is missing or unreadable, which the one caller treats as a failed case
// rather than substituting a constant -- a bound that was never measured cannot
// witness anything.
static uint64_t msg_timeout(const char* name) {
    char path[256];
    snprintf(path, sizeof(path), "/sys/class/vduse/%s/msg_timeout", name);
    FILE* f = ::fopen(path, "r");
    if (!f)
        return 0;
    DEFER(::fclose(f));
    char buf[32] = {};
    if (!::fgets(buf, sizeof(buf), f))
        return 0;
    return strtoull(buf, nullptr, 10) * 1000 * 1000;
}

// virtio-blk's multiqueue feature bit (virtio 1.2 §5.2) and the transport's
// queue clamp, spelled out here on purpose -- the suite family's standing rule
// (see test-vhost-user.cpp's PEER_MAX_QUEUES): a suite must not reach into
// blk/utils.h to learn the values it asserts against, because that is how a
// suite becomes self-consistently wrong. If the two ever disagree these tests
// go red, which is the point.
static constexpr uint32_t FEAT_BIT_BLK_MQ = 12;
static constexpr uint32_t FEAT_BIT_BLK_SEG_MAX = 2;
static constexpr uint32_t FEAT_BIT_RING_INDIRECT_DESC = 28;
static constexpr uint32_t PEER_MAX_QUEUES = 64;

// The construction-time half of this suite: what a caller can learn from a config
// and from a device that has been built but not started.
//
// Ungated, and that is the whole point of splitting it out. new_device() runs
// validate() -- pure by its own contract, no I/O and no kernel access -- and a
// constructor that only derives fields from the config, and start() rejects a null
// backend before it opens the control device. So none of this needs root, the vduse
// module or the vdpa tool. Behind VduseTest's gate CI executed none of it: the
// runners there are unprivileged containers on a 5.10 node kernel, which predates
// vduse entirely, so the gate could never open no matter how the suite was written.
//
// The controller still gets SUITE_LOCKS rather than a writable stand-in. Nothing
// here opens it, and if a case ever starts to, a non-root run fails loudly instead
// of passing against a directory only some machines happen to permit.
class VduseConfigTest : public ::testing::Test {
public:
    VduseController* ctl = nullptr;

    void SetUp() override {
        ctl = new_vduse_controller(SUITE_LOCKS);
        ASSERT_NE(nullptr, ctl);
    }

    void TearDown() override {
        delete ctl;
        ctl = nullptr;
    }
};

class VduseTest : public test::SkippableTest {
public:
    test::TestImage img;
    fs::IFile* file = nullptr;
    // The default lock dir, and the only route this fixture has to a device: every
    // new_device() and every list_orphans() below goes through it, which is the
    // point of the controller -- a recovery loop cannot scan one dir and claim in
    // another.
    VduseController* ctl = nullptr;

    void SetUp() override {
        if (geteuid() != 0)
            return report_skip("vduse test requires root");
        ::system("modprobe vduse 2>/dev/null");
        ::system("modprobe virtio_vdpa 2>/dev/null");   // separate: `modprobe a b`
                                                        // passes b as a PARAMETER of a
        if (::access("/dev/vduse/control", F_OK) != 0)
            return report_skip("vduse module not available");
        if (::system("which vdpa >/dev/null 2>&1") != 0)
            return report_skip("iproute2's vdpa tool not available");
        ctl = new_vduse_controller(SUITE_LOCKS);
        ASSERT_NE(nullptr, ctl);
        sweep();
        ASSERT_EQ(0, img.create(IMG_PATH, IMG_SIZE));
        file = img.file;
    }

    void TearDown() override {
        img.release();
        sweep();
        delete ctl;
        ctl = nullptr;
    }

    // Remove leftovers of crashed runs, then adopt+shutdown every orphan
    // registration. Owns its controller rather than using ctl: a skipped SetUp
    // returns before ctl exists, and TearDown still runs.
    //
    // Consumers are removed per registration, from inside the loop below and through
    // vdpa_detach() -- never by a blanket `vdpa dev del` ahead of the loop, which is
    // what this function used to open with. That ordering was wrong and its own header
    // said so: detaching a consumer before anything serves its registration blocks the
    // removal in the kernel's queue freeze while holding the machine-wide genl_lock.
    // Per registration loses no coverage, because a consumer can only exist for a
    // registration this loop visits -- the tombstone is planted before CREATE_DEV, and
    // the only thing that unlinks it is destroy_orphan(), which unlinks the registration
    // with it. And vdpa_detach() carries the precondition itself, so the hazardous case
    // is SERVED before it is removed rather than merely routed around here.
    //
    // Recovery from a wedge is to serve the registration again, not to kill anything:
    // a task in D state ignores SIGKILL, and serving it is what lets the removal
    // finish. The finish is not instantaneous, so a census taken the moment the server
    // exits can still show D -- reading that as failure is what prompts a second
    // detach on top of the first.
    //
    // The adopt is how this sweep normally destroys a registration: rollback()
    // destroys only what it created, and a failed start clears the state the
    // destructor keys on -- so when the adopt fails, the registration survives
    // this sweep and every later one, and each later start() on that name dies
    // the same way. destroy_orphan() below is the second way, and the one that
    // works on exactly the orphans the adopt cannot take.
    void sweep() {
        auto c = new_vduse_controller(SUITE_LOCKS);   // the same scope as ctl
        if (!c)
            return;
        DEFER(delete c);
        for (auto& rec : c->list_orphans()) {
            if (rec.identity.rfind(NAME_PREFIX, 0) != 0)
                continue;   // never touch devices we did not create
            vdpa_detach(rec.identity.c_str());
            BlkConfig cfg;
            cfg.info.identity = rec.identity;
            // The recorded capacity when the tombstone carries one: start() refuses
            // an adoption that disagrees with it, so a fixed size here would strand
            // every orphan this suite created, and a stranded vduse registration is
            // what wedges the machine. 4 MiB when it carries none, which is what
            // raw_vduse_create's registrations look like until a start() claims one
            // -- and it is the capacity that helper declares, so a sweep adopting
            // one serves the size the registration was built with.
            cfg.info.size = rec.size ? rec.size : (4 << 20);
            auto d = c->new_device(cfg);
            if (!d)
                continue;
            auto f = lfs_open_dummy();
            if (d->start(f, true) == 0)
                d->shutdown();
            else
                delete f;
            delete d;
            // The adopt is not always available. Counting an orphan's queues goes
            // through VDUSE_VQ_GET_INFO, and on this registration -- one whose
            // consumer had been removed, and whose removal had finished -- that
            // ioctl answered EPERM instead of the EINVAL the walk reads as "no such
            // index", so the adopt gave up and left the registration standing. EPERM
            // is not about the index and not about binding: vduse_dev_ioctl returns
            // it from exactly one place, its leading `if (unlikely(dev->broken))`,
            // and `broken` is set only when a message to userspace timed out
            // (drivers/vdpa/vdpa_user/vduse_dev.c). That is the state this
            // registration had been through -- bound, wedged mid-removal, drained --
            // so the refusal says the device had gone broken, and serving it was
            // never on offer. This note used to record the trigger as unestablished
            // and to rule out "unbound" only by the measurement that an unbound
            // registration answers rc=0 in range; the source settles it, and settles
            // it as something worse than unbound. The product path already logs the
            // errno that stopped its walk, in adopt_queue_count()'s
            // LOG_ERRNO_RETURN; blk/vduse-cli.cc's discover_vqs() did not, and now
            // does.
            // destroy_orphan() asks no ioctl of the queues, so it does not depend on
            // the answer. Ordered AFTER the adopt rather than instead of it: an
            // orphan whose consumer is still mid-removal can only be drained by
            // serving it, and the adopt is what serves it.
            std::string reg = std::string("/dev/vduse/") + rec.identity;
            if (::access(reg.c_str(), F_OK) == 0)
                c->destroy_orphan(rec);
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
                  bool verify_backend, uint64_t off = IO_OFF, bool read_only = false) {
        test::DeviceIoOpts o;
        o.backend = verify_backend ? file : nullptr;
        o.read_only = read_only;
        return test::device_io(node, wbuf.data(), wbuf.size(), off, o);
    }

    std::vector<char> pattern(uint8_t seed, size_t n = IO_LEN) { return test::pattern(seed, n); }
};

TEST_F(VduseConfigTest, config_validation) {
    // the pure config checks are construction-time now: no object at all
    BlkConfig bad(make_info());
    bad.info.identity = "";
    errno = 0;
    EXPECT_EQ(nullptr, ctl->new_device(bad));
    EXPECT_EQ(EINVAL, errno);

    bad = BlkConfig(make_info());
    bad.info.identity = "has/slash";
    errno = 0;
    EXPECT_EQ(nullptr, ctl->new_device(bad));
    EXPECT_EQ(EINVAL, errno);

    bad = BlkConfig(make_info());
    bad.info.size = 0;
    errno = 0;
    EXPECT_EQ(nullptr, ctl->new_device(bad));
    EXPECT_EQ(EINVAL, errno);

    bad = BlkConfig(make_info());
    bad.info.size = 4097 * 512 + 1;   // not a multiple of 512 (the capacity unit)
    errno = 0;
    EXPECT_EQ(nullptr, ctl->new_device(bad));
    EXPECT_EQ(EINVAL, errno);

    // A null backend is start()'s to reject: it is not part of the config. The
    // rejection is the second statement of start(), ahead of the control device
    // being opened, so it needs no kernel -- and it leaves nothing behind, since
    // `backend` is only assigned once the argument is known good.
    BlkConfig good(make_info());
    auto dev = ctl->new_device(good);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    errno = 0;
    EXPECT_EQ(-1, dev->start(nullptr));
    EXPECT_EQ(EINVAL, errno);
}

// The two refusals that do need a registration to refuse against, which is why they
// stayed behind the gate when the construction-time half above moved out.
TEST_F(VduseTest, start_refusals_ealready_and_ebusy) {
    if (skip_reason) return;
    BlkConfig good(make_info());
    auto dev = ctl->new_device(good);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);

    // a second start on the same object must be EALREADY
    ASSERT_EQ(0, dev->start(file));
    errno = 0;
    EXPECT_EQ(-1, dev->start(file));
    EXPECT_EQ(EALREADY, errno);
    ASSERT_EQ(0, dev->shutdown());

    // a live server holds the identity: a second object's start must be EBUSY.
    // The tombstone refuses it now, before the single-opener char dev is even
    // reached -- same errno, one step earlier.
    ASSERT_EQ(0, dev->start(file));
    auto dev2 = ctl->new_device(good);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    errno = 0;
    EXPECT_EQ(-1, dev2->start(file));
    EXPECT_EQ(EBUSY, errno);
    EXPECT_EQ(0, dev->shutdown());
}

// The capability half of BlkDevInfo: what lets a caller branch on behaviour instead of
// inferring it from which factory built the object. Every axis pinned here is a property
// of the transport, so all of them are already correct on a constructed device, before
// anything touches the kernel.
TEST_F(VduseConfigTest, capabilities_descriptor) {
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    const BlkDevInfo& i = dev->get_info();

    // The ring lives in the kernel's vduse device and outlives this process, so a later
    // start() has something to harvest. DESTROY_DEV answers EBUSY on a bound device
    // rather than tearing it down. INJECT_CONFIG_IRQ failing only logs, so a successful
    // resize() does not mean the guest was told. Adoption asks the registration for its
    // queue count and nothing else about its CONFIG -- the uapi has no config readback --
    // and the grade stays at that even though start() also refuses a capacity its own
    // tombstone record disagrees with, because a record can be missing and then the
    // geometry goes unverified. The registered feature set is never checked. start() does
    // read the ring's cursors before adopting, but those are handover state rather than
    // configuration, so they do not raise the grade either.
    EXPECT_EQ(BlkBacklog::KernelSide, i.backlog);
    EXPECT_EQ(BlkShutdownRefusal::RefusesWhenAttached, i.shutdown_refusal);
    EXPECT_EQ(BlkResizeEffect::BestEffortNotify, i.resize_effect);
    EXPECT_EQ(BlkAdoption::QueueCountOnly, i.adoption);
    // stop_serving() drains the requests it already dispatched on BOTH paths; only the
    // avail backlog is what wait_pending controls
    EXPECT_EQ(false, i.detach_no_wait);
    // Nothing has settled yet, and a fresh start() does not change that: the word the
    // adoption resync reads is only negotiated once FEATURES_OK is set, and no ioctl
    // says whether it is, so the descriptor stays at "not witnessed" rather than guess.
    EXPECT_EQ(0ull, i.negotiated);
}

// The second half of that claim, and the half that makes the publish mapping
// testable: start() with no guest attached still reports 0. It cannot be witnessed
// the other way round, because a real guest ALWAYS negotiates FLUSH here -- it is
// the only feature this transport offers -- so a writer that published FLUSH
// unconditionally would be indistinguishable after an attach. The reset is the one
// moment where the correct value and a stuck-on value differ.
TEST_F(VduseTest, negotiated_stays_unwitnessed_until_a_guest_negotiates) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);

    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    EXPECT_EQ(0ull, dev->get_info().negotiated);
}

// DISCARD and WRITE_ZEROES are served by the shared engine and offered when asked
// for, so nothing a caller asks for is left outside `offered` on this platform.
TEST_F(VduseConfigTest, discard_and_write_zeroes_are_offered_when_asked_for) {
    BlkConfig cfg(make_info());
    cfg.info.features = FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_DISCARD_AS_ZEROES | FEATURE_WRITE_ZEROES;
    auto dev = ctl->new_device(cfg);
    // accepted: validate_info checks geometry, not the feature set
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    const BlkDevInfo& i = dev->get_info();
    EXPECT_EQ(cfg.info.features, i.offered & cfg.info.features);
    EXPECT_EQ(0ull, i.features & ~i.offered);
}

// The ring capacity VDUSE_VQ_SETUP advertises is DERIVED from queue_depth rather than
// equal to it, which is what blk.h's contract for this transport now says in those
// words. The derivation fixes a defect no live run in this suite could have shown:
// VDUSE stores max_size verbatim, and Linux refuses a ring length that is not a power
// of two in vring_create_virtqueue BEFORE the halving loop that would have shrunk it
// to something allocatable -- so a depth of 3, which the factory accepts because
// blk.h promises this field is clamped rather than rejected, made the queue
// uncreatable. The floor's second half is this transport's own: bit 28 is not
// offered, so the advertised seg_max is a DIRECT chain bound and one maximum-size
// request consumes seg_max + 2 ring entries. A ring derived from a small depth alone
// could not hold a single request the config space advertises.
//
// Pure arithmetic on a file-local function, so it belongs to the ungated fixture: no
// root, no module, no registration, no device. RED at the commit before the
// derivation existed, where the answer was min(queue_depth ? queue_depth : 256, 1024)
// -- 3 for a depth of 3, and 63 for 63.
//
// The floor is read from blk/utils.h rather than spelled locally, which is a
// deliberate exception to this suite's rule that it must not learn its expected values
// from the implementation's headers: the floor IS the engine's advertised seg_max plus
// the two framing descriptors, and a second copy of that expression here is exactly
// how the two would drift apart silently. The table's own numbers are literals, so a
// change to the derivation still shows up as a value mismatch and not as a restated
// expectation.
TEST_F(VduseConfigTest, ring_capacity_is_derived_from_queue_depth) {
    struct Row { uint32_t depth, cap; };
    const Row table[] = {
        {   0,  256},   // "you choose", unchanged
        {   1,   64},   // the floor: one maximum-size advertised request must fit
        {   3,   64},   // the reviewer's case, and the one that was red
        {  63,   64},
        {  64,   64},   // already a power of two at the floor
        {  65,  128},   // rounds UP, never down
        { 100,  128},
        {1023, 1024},
        {1024, 1024},   // the clamp
        {1025, 1024},
        {5000, 1024},   // clamped BEFORE the rounding, so the doubling cannot overflow
    };
    for (auto& t : table) {
        const uint32_t r = derive_vq_capacity(t.depth);
        EXPECT_EQ(t.cap, r) << "queue_depth " << t.depth;
        EXPECT_EQ(0u, r & (r - 1))
            << "queue_depth " << t.depth << " gave " << r << ", which is not a power "
               "of two: vring_create_virtqueue refuses that length before it reduces "
               "anything, so the queue could never be created";
        EXPECT_GE(r, VIRTIO_BLK_SEG_MAX_ADVERTISED + 2)
            << "queue_depth " << t.depth << " gave a ring that cannot hold one "
               "seg_max-sized direct chain, which is a request this device advertises";
    }

    // The other half of the split: queue_depth is not consumed by the derivation, it
    // stays the engine's in-flight cap. Driven through vq_bind, which is field
    // assignment and hook binding with no ioctl in it, so it is reachable on a device
    // that was never start()ed -- and asserting it there is the point, because a
    // derivation that also overwrote the cap would raise the device's concurrency
    // behind the caller's back.
    BlkConfig cfg(make_info());
    cfg.queues = 1;
    cfg.queue_depth = 3;
    VduseDeviceImpl d(cfg, ScopeDir(SUITE_LOCKS));
    ASSERT_EQ(1u, d.vqs.size());
    d.vq_bind(0);
    EXPECT_EQ(3u, d.vqs[0]->srv.queue_depth)
        << "the in-flight cap followed the derived ring capacity instead of the "
           "caller's queue_depth";
    EXPECT_EQ(64u, derive_vq_capacity(d.vqs[0]->srv.queue_depth))
        << "the two are not independent: the cap is what the capacity is derived FROM";
}

// blk.h's start() contract, the half test::CountingFile exists to witness: an OWNED
// backend is deleted on shutdown, not only by the destructor. Both shutdowns must
// succeed for the release to be owed -- vduse's propagates a DESTROY_DEV failure, and
// a registration that survives is one an adopter can re-serve, so it keeps its backend.
TEST_F(VduseTest, shutdown_releases_a_backend_it_owns) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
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
}

TEST_F(VduseTest, basic_io) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    EXPECT_EQ(0, device_io(node, pattern(0x5a), true));
    EXPECT_EQ(0, device_io(node, pattern(0xa5), true, IMG_SIZE - IO_OFF - IO_LEN));
}

// The retained-mapping budget's observable half.
//
// vduse resolves guest addresses lazily and, when an invalidation retires a mapping,
// keeps it on a `stale` list rather than munmapping it under a request that may still
// hold its VA; vq_tick releases that list once no queue has anything in flight, and
// past VDUSE_STALE_FLUSH_BYTES it stops dispatch device-wide to force the moment
// sooner. What this case witnesses is the accounting the budget is read off, and the
// release that keeps the accounting from being a leak:
//
//   live   0 -> nonzero while the device serves -> 0 once it stops
//   stale  0 throughout
//
// Load-following, and the shape is the point rather than a stylistic choice. A single
// static number cannot separate a cache that released everything from one that had
// not yet accumulated anything -- which is exactly how a retained-mapping leak passes
// a suite that samples once. A rise and a return to the same baseline can, and the
// return is the assertion a missing release fails: dropping the flush from
// Iotlb::clear() leaves `stale` holding every mapping the device resolved, and
// dropping the invalidate from it leaves them in the lookup, so each of the two final
// zeros has a mutation of its own.
//
// What it does NOT witness, and why, is the budget's own threshold. The only writer
// that leaves anything ON `stale` is invalidate_locked() as the VDUSE_UPDATE_IOTLB
// handler calls it -- Iotlb::clear() invalidates and flushes inside one critical
// section, and invalidate() has no caller at all -- and the kernel sends that message
// from exactly one place: vduse_dev_update_iotlb(), called only by
// vduse_vdpa_set_map(), whose .set_map op only vhost-vdpa invokes (Linux v7.2.3: both
// functions in drivers/vdpa/vdpa_user/vduse_dev.c, and the three ops->set_map sites
// in drivers/vhost/vdpa.c; virtio_vdpa.c has none). This suite's consumer is
// `vdpa dev add mgmtdev vduse`, i.e. the virtio_vdpa bus driver -- so no invalidation
// arrives, `stale` stays empty, and neither the comparison against the budget nor the
// quiesce it triggers is reachable from here. The two `stale` assertions below are
// therefore a baseline and not a bound: they cannot go red on a mutation of that
// comparison, only on one that retains a mapping past teardown.
//
// What makes that message arrive, MEASURED on 7.0.0-38-generic rather than only read
// out of the source: a consumer on the vhost-vdpa bus, driven by write(2) of a
// `struct vhost_msg_v2` carrying VHOST_IOTLB_UPDATE to /dev/vhost-vdpa-N.
// vhost_chr_write_iter() hands it straight to dev->msg_handler, which for vhost-vdpa is
// vhost_vdpa_process_iotlb_msg(), and its only prerequisite is vhost_dev_check_owner()
// -- a prior VHOST_SET_OWNER, with no features, mem table or DRIVER_OK needed. Asking
// for iova 0x100000 size 4096, the daemon was told
//     UPDATE_IOTLB [0x0, 0xFFFFFFFFFFFFFFFF]
// i.e. all of memory, because vduse_vdpa_set_map() calls
// vduse_dev_update_iotlb(dev, asid, 0ULL, ULLONG_MAX) -- the shape the C4 fix was
// written against. The daemon then resolved the range it actually wanted on its own,
// via IOTLB GET_FD answering [0x100000, 0x100FFF]: the message is a "something changed,
// drop everything" signal and never carries the consumer's range.
//
// Two traps on that route, both paid for. Binding a vduse registration to vhost_vdpa
// rather than virtio_vdpa needs virtio_vdpa absent (VDUSE_CREATE_DEV goes through
// device_add, and vdpa_dev_match() returns 1 for any driver when nothing overrides it);
// `vdpa dev add` is not usable for it and answered EINVAL with virtio_vdpa unloaded.
// And vduse is a use_va device, so vhost_vdpa_va_map() walks the VMAs behind `uaddr`
// and does `goto next` -- skipping vhost_vdpa_map and therefore ops->set_map -- for any
// VMA that is not a shared file-backed one. An anonymous MAP_PRIVATE buffer gives a
// write() that returns the full message length and forwards nothing at all, which is
// silent in both directions: no error to the consumer, no message to the daemon. A
// memfd is what makes it real.
//
// The threshold itself is covered in-process by the iotlbBudget cases at the bottom of
// this file, which drive vq_tick at the cap and one byte below it with no kernel and no
// registration involved.
TEST_F(VduseTest, teardown_releases_every_mapping_the_cache_retained) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    // The baseline the return below is measured against, read where it is true
    // whatever start() goes on to do: a constructed device has never been asked for
    // an address. Read AFTER start() instead and it would also be asserting something
    // about sweep() -- a start() that adopts a leftover registration rather than
    // creating one resolves the vring during the adopt, so the cache is not empty
    // there, and the sweep's own notes record an adoption it could not complete.
    EXPECT_EQ((uint64_t) 0, vduse_iotlb_live_bytes(dev));
    EXPECT_EQ((uint64_t) 0, vduse_iotlb_stale_bytes(dev));
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state

    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    // One write and its read-back, which is what makes the device resolve a data
    // buffer and not only its vring.
    ASSERT_EQ(0, device_io(node, pattern(0x5a), true));

    // The rise, and the non-vacuity control for everything below it: a device that
    // never resolved an address returns to zero by holding nothing, and only this
    // says it held something first.
    uint64_t live = vduse_iotlb_live_bytes(dev);
    EXPECT_GT(live, (uint64_t) 0);
    EXPECT_EQ((uint64_t) 0, vduse_iotlb_stale_bytes(dev));
    // The budget's calibration, measured instead of asserted in prose. One mapping of
    // the kernel's bounce region is 64 MiB by default -- VDUSE_BOUNCE_SIZE, which
    // vduse_create_dev() in drivers/vdpa/vdpa_user/vduse_dev.c assigns to bounce_size
    // -- undivided because the same function sets nas to 1 for an api_version below
    // VDUSE_API_VERSION_1, which is the 0 this transport sets, and registered as ONE
    // iotlb entry covering [0, bounce_size-1] by vduse_domain_init_bounce_map() in
    // iova_domain.c. All of it Linux v7.2.3. Any request carrying data resolves
    // through that entry, so a
    // device that has served one such request already holds at least the flush budget
    // LIVE, which is what makes the first invalidation of that region meet
    // `stale_bytes() >= VDUSE_STALE_FLUSH_BYTES` outright rather than creep towards
    // it. One-sided, and stated as such: a budget raised past what one device holds
    // goes red here, while one lowered -- which would quiesce the device on every
    // tick -- does not, because this bounds the budget from above only.
    EXPECT_LE(vduse_iotlb_flush_budget(), live)
        << "the budget is wider than one serving device holds live";

    // The return to baseline. Detached and shut down explicitly rather than left to
    // the two DEFERs above, because the assertions that follow need both to have run;
    // each DEFER is idempotent, so the teardown still happens if an assertion fails
    // first, and the order inside it is unchanged -- consumer off, then daemon.
    vdpa_detach(TEST_NAME);
    ASSERT_EQ(0, dev->shutdown());
    EXPECT_EQ((uint64_t) 0, vduse_iotlb_live_bytes(dev));
    EXPECT_EQ((uint64_t) 0, vduse_iotlb_stale_bytes(dev));
}

// #208: what the guest reads back as this disk's serial has to identify THIS
// registration. A fixed per-transport string made every device one daemon served
// report the same serial to its guest, and that serial is what a guest uses to tell
// two disks apart. The identity is spelled out rather than read from
// make_info().identity, and the hash is recomputed here from the two published
// constants rather than called out of the engine -- the shape the vhost-user suite's
// case of the same name uses -- so a change to the engine's rule shows up here as a
// mismatch instead of being mirrored. The digest this produced was corroborated
// against a real guest readback of /sys/block/vdX/serial (72c5b4683ab92eae), so the
// rule is not resting only on this file's copy of it. What the fixed-width fill itself
// does -- all 20 bytes written, NUL past the end of the serial -- is witnessed against
// the shared engine in test-blk-vq.cpp, so this case is about the value the transport
// hands it.
TEST_F(VduseTest, get_id_reports_this_device_not_the_transport) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;

    // GET_ID answers with an FNV-1a hash of the identity, not the identity: a copy
    // truncated to the field's 20 bytes would give two devices whose identities share
    // a prefix the same serial, which is the collision the hash exists to prevent.
    char want[20] = {};
    {
        uint64_t h = 14695981039346656037ULL;   // FNV offset basis
        for (const char* p = "photon-vduse-test"; *p; p++) {
            h ^= (uint8_t)*p;
            h *= 1099511628211ULL;              // FNV prime
        }
        snprintf(want, sizeof(want), "%016llx", (unsigned long long)h);
    }
    std::string serial;
    ASSERT_TRUE(sysfs_serial(kname, &serial)) << "no serial attribute under " << kname;
    EXPECT_EQ(std::string(want), serial);
}

// The engine suite pins what write_through does and the vhost-user suite pins where
// it comes from on that transport. This pair pins the same derivation here, which
// has two sites of its own -- the FEATURES_OK handler and the adoption resync, the
// second resting on an argument the first does not need -- and neither is reachable
// from a socket test.
//
// The oracle is the stress path and not device_io, and the reason is worth keeping
// because it cost a red run to find: device_io's consumer child fsyncs the node
// after every write, so on a device that negotiated FLUSH that fsync arrives as a
// flush request and the daemon's sync count is 1 either way. The count measured a
// sync, just not the one the assertion claimed. StressCfg::flush is false by
// default, so the stress child writes without ever asking for persistence and every
// sync the daemon performs is one it decided to perform.
//
// This is the control half: FLUSH is offered, the driver negotiates it, and the
// device stays in write-back.
TEST_F(VduseTest, write_back_when_flush_is_negotiated) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    test::BackendProbe probe(file);   // declared before dev: it does not own what it
                                      // wraps, and the device's last IO must land
                                      // while it is alive
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    test::StressCfg sc;
    sc.node = node;
    sc.size = IMG_SIZE;
    sc.threads = 2;
    sc.iters = 4;
    test::StressResult sr = test::stress_off_vcpu(sc);
    // the success counter first: a phase that wrote nothing would satisfy every
    // count below by doing nothing at all
    ASSERT_GT(sr.ios, 0u) << sr.first_error;
    ASSERT_EQ(0, sr.failures) << sr.first_error;
    EXPECT_GT(probe.writes.load(), 0);
    EXPECT_EQ(0, probe.datasyncs.load());
    EXPECT_EQ(0, probe.syncs.load());
}

// The experiment half: FLUSH is not offered, so no driver can negotiate it, and a
// driver with no flush command has no way to ask for persistence. Every write has to
// be durable before its completion, which makes the two counts equal.
TEST_F(VduseTest, write_through_when_flush_is_not_offered) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    cfg.info.features = 0;   // nothing offered, so nothing for a driver to accept
    test::BackendProbe probe(file);
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&probe));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    test::StressCfg sc;
    sc.node = node;
    sc.size = IMG_SIZE;
    sc.threads = 2;
    sc.iters = 4;
    test::StressResult sr = test::stress_off_vcpu(sc);
    ASSERT_GT(sr.ios, 0u) << sr.first_error;
    ASSERT_EQ(0, sr.failures) << sr.first_error;
    // one persist per write that reached the backend, and nothing asked for any of
    // them: the child never fsyncs, and no flush command was negotiable
    EXPECT_GT(probe.writes.load(), 0);
    EXPECT_EQ(probe.writes.load(), probe.datasyncs.load());
    EXPECT_EQ(0, probe.syncs.load());
}

// High-concurrency stress through the vdpa/virtio-blk driver: many O_DIRECT
// threads keep the single virtqueue full, the driver splits the larger blocks
// into multi-descriptor chains, and every completion comes back through the
// daemon's bounce mappings. The self-describing blocks (harness.h) attribute
// any misrouted, torn or lost IO; DISJOINT additionally requires each block to
// carry its reader's own tid+seq.
// DISCARD and WRITE_ZEROES offered, so the kernel advertises them on the block
// device and routes BLKDISCARD and BLKZEROOUT to the two request types; both
// have to leave zeros where the backend held a pattern.
TEST_F(VduseTest, discard_and_write_zeroes_reach_the_backend) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    cfg.info.features = FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_DISCARD_AS_ZEROES | FEATURE_WRITE_ZEROES;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    // the kernel read the config space the device published
    std::string disk = node.substr(node.rfind('/') + 1);
    auto sysfs = [&](const char* attr) {
        return test::sh_off_vcpu("cat /sys/block/" + disk + "/queue/" + attr);
    };
    EXPECT_NE(std::string::npos, sysfs("discard_max_bytes").find_first_of("123456789"));
    EXPECT_NE(std::string::npos, sysfs("write_zeroes_max_bytes").find_first_of("123456789"));

    const off_t off = 1 << 20;
    const size_t len = 64 << 10;
    std::vector<uint8_t> pat(len), got(len);
    for (size_t i = 0; i < len; i++) pat[i] = (uint8_t)(i * 37 + 11);
    const std::vector<uint8_t> zeros(len, 0);
    int fd = -1;
    test::run_off_vcpu([&] { fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC); });
    ASSERT_GE(fd, 0);
    DEFER(::close(fd));
    // both ioctls take the range in bytes
    uint64_t range[2] = {(uint64_t) off, (uint64_t) len};

    // writes the pattern, issues `op` over the range through the kernel, and
    // reads the range back: it has to be zeros
    auto round = [&](unsigned long op, const char* what) {
        ssize_t n = -1;
        test::run_off_vcpu([&] { n = ::pwrite(fd, pat.data(), len, off); });
        ASSERT_EQ((ssize_t) len, n);
        int rc = -1;
        test::run_off_vcpu([&] { rc = ::ioctl(fd, op, range); });
        ASSERT_EQ(0, rc) << what << ": " << strerror(errno);
        test::run_off_vcpu([&] { n = ::pread(fd, got.data(), len, off); });
        ASSERT_EQ((ssize_t) len, n);
        EXPECT_EQ(0, memcmp(zeros.data(), got.data(), len)) << what;
    };
    round(BLKZEROOUT, "BLKZEROOUT");
    round(BLKDISCARD, "BLKDISCARD");
}

TEST_F(VduseTest, concurrent_stress) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse"));
}

TEST_F(VduseTest, read_only) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    cfg.read_only = true;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    // VIRTIO_BLK_F_RO makes the gendisk read-only: reads work, writes fail at
    // the block layer (EPERM), and open(O_RDWR) still succeeds (the ublk/tcmu
    // verified semantics)
    EXPECT_EQ(0, device_io(node, pattern(0x33), false, IO_OFF, /*read_only=*/true));
    EXPECT_EQ(0, test::expect_write_rejected(node, IO_OFF, 4096));
}

TEST_F(VduseTest, resize_dev) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    constexpr uint64_t NEW_SIZE = 96ull << 20;
    ASSERT_EQ(0, file->ftruncate(NEW_SIZE));
    ASSERT_EQ(0, dev->resize(NEW_SIZE));

    // the config IRQ makes the driver revalidate the capacity (asynchronously)
    uint64_t sz = 0;
    test::run_off_vcpu([&] {
        for (int i = 0; i < 100 && sz != NEW_SIZE; i++) {
            int fd = ::open(node.c_str(), O_RDONLY);
            if (fd >= 0) {
                if (::ioctl(fd, BLKGETSIZE64, &sz) < 0)
                    sz = 0;
                ::close(fd);
            }
            if (sz != NEW_SIZE)
                ::usleep(50 * 1000);
        }
    });
    EXPECT_EQ(NEW_SIZE, sz);

    // IO past the old size now works
    EXPECT_EQ(0, device_io(node, pattern(0x66), true, IMG_SIZE + IO_OFF));

    // shrink is rejected
    errno = 0;
    EXPECT_EQ(-1, dev->resize(IMG_SIZE));
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(VduseTest, shutdown_busy) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());
    // Registered BEFORE the attach, not after: vdpa_attach's timeout branch
    // returns "" with the consumer already added, so the ASSERT below is itself
    // inside the window. Firing twice is harmless -- see sweep()'s header.
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    // the vdpa consumer holds the registration: DESTROY_DEV must EBUSY with
    // nothing torn down
    errno = 0;
    EXPECT_EQ(-1, dev->shutdown());
    EXPECT_EQ(EBUSY, errno);
    EXPECT_EQ(0, ::access(("/dev/vduse/" + std::string(TEST_NAME)).c_str(), F_OK));
    EXPECT_EQ(0, device_io(node, pattern(0x77), true));   // still serving

    // The state this refusal leaves is one of the two a failed teardown has to
    // define, and it is the one where nothing was torn down: the object is still
    // serving, so it still says so and a start() must refuse. That is the mirror
    // of a DESTROY_DEV that fails AFTER serving stopped, where serving cannot be
    // put back and the same start() must instead be free to adopt the
    // registration and try again. Asserting the refusal here is what keeps the
    // two outcomes from being collapsed into one behaviour.
    errno = 0;
    EXPECT_EQ(-1, dev->start(file));
    EXPECT_EQ(EALREADY, errno);
    EXPECT_EQ(0, device_io(node, pattern(0x77), true));   // and still serving after

    vdpa_detach(TEST_NAME);   // consumer goes first, while we still serve
    EXPECT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(("/dev/vduse/" + std::string(TEST_NAME)).c_str(), F_OK));
}

TEST_F(VduseTest, orphan_recovery) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev1 = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev1);
    DEFER(delete dev1);
    ASSERT_EQ(0, dev1->start(file));
    // Registered BEFORE the attach, not after: vdpa_attach's timeout branch
    // returns "" with the consumer already added, so the ASSERT below is itself
    // inside the window. Firing twice is harmless -- see sweep()'s header.
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    ASSERT_EQ(0, device_io(node, pattern(0x11), true));

    // daemon goes away, consumer STAYS attached: the registration is an orphan
    // and the device's users would wedge on new IO until adoption
    ASSERT_EQ(0, dev1->detach(false));

    bool found = false;
    for (auto& rec : ctl->list_orphans())
        if (rec.identity == TEST_NAME)
            found = true;
    ASSERT_TRUE(found);

    // A fresh object adopts it by name and resumes from used->idx; the consumer never
    // noticed, and its backlog gets served. The combination this pins is the one
    // detach(false) actually produces: the previous daemon's cursor equals used->idx --
    // it completed everything it dispatched -- while avail->idx has moved past it,
    // because the attached consumer kept submitting into a ring nobody was reading.
    // Measured 2026-10-05 as cursor 75, used idx 75, avail idx 76: one un-fetched entry,
    // which is fresh work for the adopter rather than lost work. Requiring the two
    // indices to be equal here would make adoption impossible against any consumer still
    // submitting, which is the only kind that needs recovering.
    BlkConfig cfg2(make_info());
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // fires BEFORE dev2->shutdown: the consumer
                                     // must go while the daemon still serves
    ASSERT_EQ(0, dev2->start(file));
    EXPECT_EQ(0, device_io(node, pattern(0x22), true));   // write+read round trip
    std::vector<char> rbuf(IO_LEN);
    int rc = -1;
    test::run_off_vcpu([&] {
        int fd = ::open(node.c_str(), O_RDONLY);
        if (fd < 0) { rc = errno ? errno : EIO; return; }
        DEFER(::close(fd));
        rc = ::pread(fd, rbuf.data(), rbuf.size(), IO_OFF) == (ssize_t)rbuf.size() ? 0 : EIO;
    });
    ASSERT_EQ(0, rc);
    EXPECT_EQ(0, memcmp(pattern(0x22).data(), rbuf.data(), IO_LEN));
}

// Start, then detach so the daemon is gone but the registration stays -- that is the
// orphan -- with no vdpa consumer attached, so nothing refuses the removal.
TEST_F(VduseTest, destroy_orphan_removes_a_dead_registration) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    ASSERT_EQ(0, dev->detach(false));
    std::string reg = std::string("/dev/vduse/") + TEST_NAME;
    std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";
    ASSERT_EQ(0, ::access(reg.c_str(), F_OK));
    ASSERT_EQ(0, ::access(lp.c_str(), F_OK));

    BlkDevInfo rec;
    bool found = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == TEST_NAME) { rec = i; found = true; }
    ASSERT_TRUE(found) << "the detached device was not reported as an orphan";

    // Bracketing the call, so the pair covers exactly the descriptors it takes: the
    // claim, the probing open of the single-opener char device, and the control
    // channel it opens and hands the DESTROY_DEV to.
    int fds_before = fd_count();
    ASSERT_LT(0, fds_before);
    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_EQ(fds_before, fd_count()) << "destroy_orphan kept a descriptor";

    // Both halves, asserted separately and BEFORE the device's destructor runs:
    // shutdown() re-claims the tombstone on its way out, which re-creates the file.
    EXPECT_NE(0, ::access(reg.c_str(), F_OK)) << "the registration survived";
    EXPECT_NE(0, ::access(lp.c_str(), F_OK)) << "the tombstone survived";
    for (auto& i : ctl->list_orphans())
        EXPECT_NE(std::string(TEST_NAME), i.identity);
}

TEST_F(VduseTest, destroy_orphan_refuses_a_live_device) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    DEFER(dev->shutdown());
    ASSERT_EQ(0, dev->start(file));
    std::string reg = std::string("/dev/vduse/") + TEST_NAME;
    std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";

    // live, so this server holds the tombstone and the scan does not report it
    for (auto& i : ctl->list_orphans())
        EXPECT_NE(std::string(TEST_NAME), i.identity);

    // A record from an EARLIER scan: it can predate this server taking the name over,
    // which is the window the claim closes. Without it, DESTROY_DEV would tear down a
    // device that is being served right now.
    BlkDevInfo stale;
    stale.identity = TEST_NAME;
    errno = 0;
    int rc = ctl->destroy_orphan(stale);
    int e = errno;
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(EBUSY, e) << "a live device must be refused, not destroyed";
    EXPECT_EQ(0, ::access(reg.c_str(), F_OK)) << "a live device's registration was destroyed";
    EXPECT_STREQ("HELD", lock_state(lp)) << "the refusal did not leave the server's own claim in place";

    // nothing was torn down, and the proof is that it still works: a real round trip
    // through a consumer attached after the refusal
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    EXPECT_EQ(0, device_io(node, pattern(0x55), true));
}

// The refusal that is specific to vduse: a consumer still attached to a registration
// whose daemon is gone. Tearing that down would leave the consumer's users wedged on
// a device nothing serves, so the call has to say no and leave it recoverable.
//
// THE CLEANUP ORDER BELOW IS LOAD-BEARING. `vdpa dev del` against a registration
// nothing serves does not fail -- it wedges in D state, because removing the disk has
// to drain IO and then reset the device, and both need an answer only a daemon can
// give. Measured twice, and it blocks at one point or the other: once waiting for the
// block queue to freeze, once later waiting for the reset to be acknowledged. A task
// in D state ignores SIGKILL, so nothing outside can undo it; what does undo it is the
// same cause run in reverse. Both times, an adopter that served the registration
// cleared it -- the first wedge had stood for 19 minutes, then one sweep adopted and
// served it, resuming an avail entry it found waiting, and the disk went with both
// wedged tasks after it.
//
// The clearing is NOT instantaneous, and mistaking that for failure is how a second
// `vdpa dev del` gets issued on top of the first. A census taken the moment the
// adopter exits can still show the task in D state; it was gone by the next look, with
// no further help. So: serve it, then wait and look again before concluding anything.
//
// Hence the consumer comes off WHILE an adopter serves, exactly the ordering
// orphan_recovery documents from the other side, and never while the device is an
// orphan.
TEST_F(VduseTest, destroy_orphan_refuses_an_attached_consumer) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    // Registered BEFORE the attach, not after: vdpa_attach's timeout branch returns ""
    // with the consumer already added, so the ASSERT below is itself inside the
    // window. Firing twice is harmless -- see sweep()'s header.
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    // daemon goes away, consumer STAYS attached
    ASSERT_EQ(0, dev->detach(false));

    std::string reg = std::string("/dev/vduse/") + TEST_NAME;
    std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";
    std::string sp = std::string("/sys/bus/vdpa/devices/") + TEST_NAME;
    // The precondition, measured rather than assumed: this sysfs entry is what the
    // refusal keys on, so if it were absent the case would go green having tested
    // nothing but the happy path.
    ASSERT_EQ(0, ::access(sp.c_str(), F_OK))
        << "the consumer is not attached, so nothing below is about a consumer";

    BlkDevInfo rec;
    bool found = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == TEST_NAME) { rec = i; found = true; }
    ASSERT_TRUE(found) << "the detached device was not reported as an orphan";

    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(EBUSY, e) << "a consumer is attached; destroying would strand its users";
    EXPECT_EQ(0, ::access(reg.c_str(), F_OK)) << "the registration was destroyed under a consumer";
    // THE POINT for vduse, and the one ublk has no reachable witness for: this refusal
    // happens AFTER the claim was taken, so the claim has to come back with it. A
    // leaked one is not a lost descriptor but an unreportable device.
    EXPECT_STREQ("not-held", lock_state(lp))
        << "a refused destroy kept the claim, which hides this device from every later scan";
    bool still = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == TEST_NAME) still = true;
    EXPECT_TRUE(still) << "a refused destroy should leave the orphan reportable";

    // Adopt, and only then take the consumer off -- see the header. From here the
    // device is served, so the removal drains instead of wedging.
    BlkConfig cfg2(make_info());
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    ASSERT_EQ(0, dev2->start(file));
    vdpa_detach(TEST_NAME);
    EXPECT_NE(0, ::access(sp.c_str(), F_OK)) << "the consumer did not go";

    // With the consumer gone and the device detached again, the same call takes both
    // halves -- so what blocked it was the consumer, not the device having become
    // undestroyable.
    ASSERT_EQ(0, dev2->detach(false));
    errno = 0;
    rc = ctl->destroy_orphan(rec);
    e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_NE(0, ::access(reg.c_str(), F_OK));
    EXPECT_NE(0, ::access(lp.c_str(), F_OK));
}

TEST_F(VduseTest, destroy_orphan_validates_the_identity) {
    if (skip_reason) return;
    // A real orphan, so the rejections below can be checked against something: what
    // each spelling would have named, had it been let through.
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    ASSERT_EQ(0, dev->detach(false));
    std::string reg = std::string("/dev/vduse/") + TEST_NAME;
    ASSERT_EQ(0, ::access(reg.c_str(), F_OK));

    // Unlike tcmu there is no character mapping here: both the registration path and
    // the tombstone name take the identity VERBATIM. Without the '/' check a name
    // like "a/b" reaches devlock_unlink() as a path with a component in it, and
    // because a missing file is the goal state rather than an error, the call would
    // report SUCCESS about a device it never touched.
    const std::vector<std::pair<std::string, const char*>> bad = {
        {"", "nothing to name"},
        {std::string(300, 'x'), "past the 255-byte device name the uapi allows"},
        {"a/b", "verbatim into a path, so it names a directory that is not this one"},
        {".", "resolves to /dev/vduse itself, which exists"},
        {"..", "resolves to /dev, which exists"},
    };
    int refused = 0;
    for (auto& b : bad) {
        BlkDevInfo d;
        d.identity = b.first;
        errno = 0;
        int rc = ctl->destroy_orphan(d);
        int e = errno;
        EXPECT_EQ(-1, rc) << "identity [" << b.first << "]: " << b.second;
        EXPECT_EQ(EINVAL, e) << "identity [" << b.first << "]: " << b.second;
        if (rc == -1 && e == EINVAL)
            refused++;
    }
    EXPECT_EQ((int)bad.size(), refused) << "not every unusable identity was refused";
    // the two directories those spellings resolve to are untouched, and so is the
    // orphan this case fabricated
    EXPECT_EQ(0, ::access("/dev/vduse", F_OK));
    EXPECT_EQ(0, ::access("/dev", F_OK));
    EXPECT_EQ(0, ::access(reg.c_str(), F_OK)) << "a rejected identity destroyed the real device";
    bool still = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == TEST_NAME) still = true;
    EXPECT_TRUE(still) << "the orphan stopped being reported after a refused destroy";

    // A name that was never a device is ENOENT, not EINVAL and not a silent 0: the
    // caller asked about something and deserves to be told it is not there.
    BlkDevInfo none;
    none.identity = "photon-vduse-never-existed";
    ::unlink((std::string(SUITE_LOCKS) + "/vduse-" + none.identity + ".lock").c_str());
    errno = 0;
    EXPECT_EQ(-1, ctl->destroy_orphan(none));
    EXPECT_EQ(ENOENT, errno);

    // And the correct spelling of the same dev still works, so the rejections above
    // are about the spellings and not about the device having become undestroyable.
    BlkDevInfo rec;
    bool found = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == TEST_NAME) { rec = i; found = true; }
    ASSERT_TRUE(found);
    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_NE(0, ::access(reg.c_str(), F_OK));
}

// The two answers devlock_free() gives when there is NO registration for the name,
// and why they differ. A tombstone nobody holds is our own litter and goes with the
// device it outlived. One a LIVE SERVER holds is not this call's to take even though
// there is nothing in the kernel for it to stand for: that server is between claiming
// the name and CREATE_DEV, and unlinking the file would leave the device it then
// creates with no tombstone -- which list_orphans() skips, so it would stop being
// reported by every later scan.
TEST_F(VduseTest, destroy_orphan_leaves_a_claimed_tombstone_alone) {
    if (skip_reason) return;
    const std::string name = "photon-vduse-no-such-dev";
    std::string reg = "/dev/vduse/" + name;
    std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + name + ".lock";
    ASSERT_NE(0, ::access(reg.c_str(), F_OK)) << "this name unexpectedly exists";

    BlkDevInfo rec;
    rec.identity = name;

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
    // success -- so the refusal above was about the claim and not about the name.
    ::flock(fd, LOCK_UN);
    ::close(fd);
    fd = -1;
    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_NE(0, ::access(lp.c_str(), F_OK)) << "a tombstone outliving its device survived";
}

// The claim's other half, and the one the case above cannot reach: here the
// registration DOES exist, so the call gets past the existence probe and the
// tombstone is the only thing between it and a DESTROY_DEV against a device a live
// server owns. Without the claim that destroy succeeds, and the owner goes on
// serving a registration the kernel no longer has.
TEST_F(VduseTest, destroy_orphan_refuses_a_registration_claimed_by_another) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    // Leaves the registration standing and gives the name back: detach() is what
    // releases the tombstone, so from here somebody else can hold it.
    ASSERT_EQ(0, dev->detach(false));
    std::string reg = std::string("/dev/vduse/") + TEST_NAME;
    std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";
    ASSERT_EQ(0, ::access(reg.c_str(), F_OK));

    BlkDevInfo rec;
    bool found = false;
    for (auto& i : ctl->list_orphans())
        if (i.identity == TEST_NAME) { rec = i; found = true; }
    ASSERT_TRUE(found) << "the detached device was not reported as an orphan";

    int fd = ::open(lp.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    ASSERT_GE(fd, 0);
    DEFER({ if (fd >= 0) ::close(fd); });
    ASSERT_EQ(0, ::flock(fd, LOCK_EX | LOCK_NB));

    errno = 0;
    EXPECT_EQ(-1, ctl->destroy_orphan(rec));
    EXPECT_EQ(EBUSY, errno) << "a live server holds the claim on a device that exists";
    EXPECT_EQ(0, ::access(reg.c_str(), F_OK)) << "the registration went under its owner";

    // Let go and the identical call succeeds, so the refusal was about the claim.
    ::flock(fd, LOCK_UN);
    ::close(fd);
    fd = -1;
    errno = 0;
    int rc = ctl->destroy_orphan(rec);
    int e = errno;
    EXPECT_EQ(0, rc) << "errno " << e;
    EXPECT_NE(0, ::access(reg.c_str(), F_OK));
    EXPECT_NE(0, ::access(lp.c_str(), F_OK));
}

// The guard's rescue branch, witnessed. Every other case here leaves its tombstone
// standing, so vdpa_detach() answers ServedByUs and neither rescue is reached -- which
// is how the branch went unobserved across a whole green run: a safety net whose only
// trace is silence is indistinguishable from one that was never there. Here the
// tombstone goes first, so list_orphans() cannot see the registration, rescue_serve()
// (which adopts through the product path) declines it, and the sentinel is the only
// rescue left.
//
// From detach(false) until the sentinel opens /dev/vduse/<name> this registration is
// in the state that wedges the machine should anything send it a genl command. Nothing
// here does: what sits in that window is a stat and a file unlink, and vdpa_detach()'s
// own verdict is a stat of the bus directory. The first genl command is the sentinel
// child's `vdpa dev del`, issued after it has refreshed the ring and is serving.
TEST_F(VduseTest, detach_rescues_an_orphan_the_product_path_cannot_see) {
    if (skip_reason) return;
    const std::string reg = std::string("/dev/vduse/") + TEST_NAME;
    const std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";
    const std::string sp = std::string("/sys/bus/vdpa/devices/") + TEST_NAME;
    // Declared FIRST, so it fires LAST. DESTROY_DEV is the fifth and last step of
    // vduse-cli.cc's recovery drill, not the first: against a consumer still attached it
    // is the very call that blocks in the kernel's queue freeze holding the machine-wide
    // genl_lock. So this destroys only once the consumer is confirmed gone, and otherwise
    // leaves the registration exactly as it was found -- stranded, which wedges the NEXT
    // command sent to it rather than this one -- and says so.
    DEFER({
        if (::access(sp.c_str(), F_OK) == 0) {
            LOG_ERROR("vduse `: leaving a stranded registration with its consumer still attached, because DESTROY_DEV against it is what wedges; recover it with blk/vduse-cli.cc's rescue drill", TEST_NAME);
        } else if (::access(reg.c_str(), F_OK) == 0) {
            EXPECT_EQ(0, raw_vduse_destroy(TEST_NAME));
        }
    });
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(vdpa_detach(TEST_NAME));   // the net, for an abort before the explicit call
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    ASSERT_EQ(0, device_io(node, pattern(0x11), true));
    // The daemon goes and the consumer stays: exactly the handover detach(false)
    // documents, and the state the guard exists to refuse to remove against.
    ASSERT_EQ(0, dev->detach(false));
    ASSERT_EQ(0, ::access(sp.c_str(), F_OK)) << "the premise is a consumer still attached";
    ASSERT_EQ(0, ::unlink(lp.c_str()));
    EXPECT_STREQ("missing", lock_state(lp));

    EXPECT_TRUE(DetachOutcome::RescuedBySentinel == vdpa_detach(TEST_NAME));
    EXPECT_NE(0, ::access(sp.c_str(), F_OK)) << "the consumer is gone";
    // The sentinel closes its fd and never issues DESTROY_DEV, so the registration
    // outlives the rescue -- the drill's step 5, left to the DEFER above.
    EXPECT_EQ(0, ::access(reg.c_str(), F_OK)) << "the sentinel does not destroy what it rescued";
}

TEST_F(VduseTest, daemon_restart_io) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev1 = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev1);
    DEFER(delete dev1);
    ASSERT_EQ(0, dev1->start(file));
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());

    // a continuous writer across the daemon handover: its IO blocks in the
    // kernel during the gap and completes after the adoption -- no errors
    test::BackgroundWriter w;
    ASSERT_EQ(0, w.start(node, {IO_OFF, IMG_SIZE - IO_OFF, 64 << 10}));
    DEFER(w.stop());   // safety net; the explicit stop below is what normally runs

    photon::thread_usleep(100 * 1000);
    ASSERT_EQ(0, dev1->detach(false));   // the writer's in-flight IO now blocks
    BlkConfig cfg2(make_info());
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // fires BEFORE dev2->shutdown (the consumer
                                     // goes while the daemon still serves); the
                                     // early-registered duplicate is the safety
                                     // net for ASSERT failures before this point
    ASSERT_EQ(0, dev2->start(file));   // adoption: the backlog resumes
    photon::thread_usleep(200 * 1000);
    EXPECT_EQ(0, w.errors());
    // stop the writer BEFORE the DEFERs fire: it holds the device open, and
    // the consumer detach + shutdown must not race a live writer
    w.stop();
}

// A restart that hands back the SAME backend. detach() deliberately retains
// `backend` and `own_backend` -- a caller keeps its backend when a start fails, so
// detach-as-rollback must not delete it -- and start() therefore releases a previously
// owned backend before taking the new one. "Previously owned" is not the same as
// "different": start(bk, true) after detach(true) hands the identical pointer back, and
// a release that fires on it deletes the caller's object and then stores the freed
// pointer with ownership set again, so the new session serves through a dangling
// backend and shutdown() frees it a second time.
//
// The oracle is the descriptor count, read across two otherwise identical
// start/detach cycles. The backend here is a localfs IFile, so the destructor the buggy
// release runs closes its fd -- which is what makes the second cycle come back one
// descriptor short, BEFORE anything frees twice. Asserting on that rather than only on
// surviving shutdown is what turns the failure into a reported expectation instead of an
// allocator abort that takes the rest of the suite's cases with it.
//
// No consumer attaches, and that is deliberate: the question is who owns the IFile, not
// whether a ring is served, and the second start reaches the adoption path either way
// (detach left the registration standing for exactly that). With no ring ready, the
// adoption's resolve of it never runs, so this case says nothing about that check.
TEST_F(VduseTest, restart_with_the_same_backend_frees_it_once) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    // OWNED by the device from here on, so this case must not delete it: start(bk, true)
    // is what makes shutdown() the thing that finally releases it, and a second owner
    // would be the same defect this case exists to catch.
    auto* owned = lfs_open_dummy();
    ASSERT_NE(nullptr, owned);

    ASSERT_EQ(0, dev->start(owned, true));
    ASSERT_EQ(0, dev->detach(true));
    int fds_first_cycle = fd_count();

    ASSERT_EQ(0, dev->start(owned, true));   // the identical pointer
    ASSERT_EQ(0, dev->detach(true));
    // A release that fired on the pointer it already held closed `owned`'s fd during
    // the second start, so this is the difference between the two cycles and nothing
    // else: both starts end holding the same three descriptors and both detaches give
    // all three back.
    EXPECT_EQ(fds_first_cycle, fd_count())
        << "the second start released a backend it was handed back, not a new one";

    // The free itself. Once, here -- under the mutation this is the second one, and it
    // is reached only because the expectation above already recorded the cause.
    ASSERT_EQ(0, dev->start(owned, true));
    EXPECT_EQ(0, dev->shutdown());
}

// BlkConfig::queues decides how many virtqueues a vduse device serves, and the
// count is observable without trusting our own config: the kernel creates one
// directory per hardware queue under /sys/block/<node>/mq/ -- the node being
// the one the vdpa binding produced -- and it records the negotiated
// VIRTIO_BLK_F_MQ in the virtio device's sysfs. Both are the kernel's own view
// and they come from different wire fields (config-space num_queues vs the
// feature word), so together they are an independent oracle for fill_config's
// num_queues and for the F_MQ gate. They are not one for CREATE_DEV's vq_num:
// the consumer never reads that field back, and a vq_num LARGER than the queue
// count we serve is invisible in both attributes. An under-declared vq_num is
// caught, but through a different channel -- the kernel rejects a VQ_SETUP for
// an index it was never told about with EINVAL, which fails start(). The table
// pins the `nqueues >= 2` gate at its exact boundary (2), mirroring what
// test-vhost-user's queue_count_follows_config pins against its mock frontend.
TEST_F(VduseTest, queue_count_follows_config) {
    if (skip_reason) return;
    struct Case { uint32_t ask; int dirs; int mq; };
    static const Case cases[] = {
        {0,                   1,                    0},   // the default: one queue, no F_MQ
        {1,                   1,                    0},   // one queue must NOT offer F_MQ
        {2,                   2,                    1},   // the exact F_MQ boundary
        {4,                   4,                    1},
        {PEER_MAX_QUEUES + 5, (int)PEER_MAX_QUEUES, 1},   // clamped, not rejected
    };
    // The consumer driver caps the hardware queues it builds at a CPU count.
    // Exactly one measurement of that cap exists, taken on this suite's VM: 64
    // asked, 8 directories on 8 CPUs. That host reports the same CPU set for
    // possible, present and online, so the data point cannot say which of the
    // three the cap is, and an equality derived from it would go red -- against
    // a correct implementation -- on a host where they differ. Nor is the
    // clamp's exact value observable at all while CPUs are fewer than the
    // clamp: 64 and 69 both come back as the CPU count. The four rows at or
    // below four queues depend on none of this (four is below any plausible CPU
    // count) and stay equalities; the over-large row asserts a range instead.
    // What that row really pins is that an over-large request is served rather
    // than rejected and still offers F_MQ. Of its two directory bounds, only
    // the lower one can fire here: a clamp tightened below the CPU count comes
    // back short, while a clamp widened past it is masked by the same cap that
    // hides the exact count.
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    for (const auto& c : cases) {
        BlkConfig cfg(make_info());
        cfg.queues = c.ask;
        auto dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev) << "queues=" << c.ask;
        DEFER(delete dev);
        ASSERT_EQ(0, dev->start(file)) << "queues=" << c.ask;
        DEFER(dev->shutdown());          // fires after the detach
        DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                         // unserved device wedges its users in D state
        std::string node = vdpa_attach(TEST_NAME);
        ASSERT_FALSE(node.empty()) << "queues=" << c.ask;

        // count_mq_dirs and virtio_feature_bit take the bare kernel name; the
        // node we got back is a /dev path
        std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
        int dirs = test::count_mq_dirs(kname);
        int want_dirs = cpus > 0 && c.dirs > cpus ? (int)cpus : c.dirs;
        if (c.ask > PEER_MAX_QUEUES) {
            // The over-large row: served rather than rejected, and no wider
            // than the clamp we publish. The lower bound is cap-robust rather
            // than exact -- online is a subset of present and of possible, so
            // whichever of the three the driver caps at, it cannot build FEWER
            // than min(clamped, online) -- but it is not vacuous: a clamp
            // lowered below the CPU count comes back short and goes red. The
            // exact count stays unobservable for the reason above.
            EXPECT_GE(dirs, want_dirs) << "mq dirs, queues=" << c.ask;
            EXPECT_LE(dirs, c.dirs) << "mq dirs, queues=" << c.ask;
        } else {
            EXPECT_EQ(want_dirs, dirs) << "mq dirs, queues=" << c.ask;
        }
        EXPECT_EQ(c.mq, virtio_feature_bit(kname, FEAT_BIT_BLK_MQ)) << "F_MQ, queues=" << c.ask;
    }
}

// Adoption is the only ring refresh queues 1..n-1 ever get when the daemon
// hands over while the consumer stays bound: the kernel replays no SET_STATUS
// across the handover, so nothing re-arms needs_refresh and start()'s
// per-queue vq_refresh is the whole resync. A queue that resync skips keeps
// its desc/avail/used unresolved while the kernel -- which was told vq_num --
// keeps putting requests on it. The stress phase after the handover is the
// assertion: it drives the device from enough OS threads that the block layer
// spreads requests over every hardware queue, and an IO that lands on an
// unresolved queue never completes.
TEST_F(VduseTest, adoption_resyncs_every_queue) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    cfg.queues = 4;
    auto dev1 = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev1);
    DEFER(delete dev1);
    ASSERT_EQ(0, dev1->start(file));
    // Registered BEFORE the attach, not after: vdpa_attach's timeout branch
    // returns "" with the consumer already added, so the ASSERT below is itself
    // inside the window. Firing twice is harmless -- see sweep()'s header.
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    // The premise this test's name asserts: four hardware queues really exist.
    // Without it a mutation that pins nqueues to 1 turns this into a
    // single-queue handover that still passes, and the resync it exists to
    // protect goes unobserved. 4 is below any plausible CPU count, so this does
    // not inherit the table test's per-CPU clamp.
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    ASSERT_EQ(4, test::count_mq_dirs(kname));
    ASSERT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse-mq-fresh"));

    // daemon goes away, consumer STAYS attached: the rings are orphaned in a
    // live state and dev2's start() must pull every queue's state itself
    ASSERT_EQ(0, dev1->detach(false));

    BlkConfig cfg2(make_info());
    cfg2.queues = 4;
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // fires BEFORE dev2->shutdown: the consumer
                                     // must go while the daemon still serves
    ASSERT_EQ(0, dev2->start(file));   // adoption: resync of EVERY queue
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse-mq-adopted"));
    EXPECT_EQ(0, device_io(node, pattern(0x44), true));
}

// The case above adopts with the SAME cfg.queues the registration was created
// with. This one adopts with a deliberately different one, which is what a
// recovery loop that does not know the geometry does -- and what this fixture's
// own sweep() does on every run, since the BlkConfig it builds sets identity and
// size and never sets `queues`, so it adopts every orphan asking for one queue.
//
// create_dev is the only place a queue count is declared and it does not run on an
// adopt, and DEV_SET_CONFIG's one call site publishes capacity only, so without
// start() asking the kernel for the count the daemon would serve ONE virtqueue
// while the registration has four -- and so does the still-attached consumer,
// whose config-space num_queues came from the daemon that created it and which
// nothing re-published. The consumer keeps spreading requests over all four
// hardware queues, so the stress phase after the handover is the assertion: a
// request that lands on a queue the adopter never set up, resolved or started
// never completes, and the phase reports it as hung rather than done.
TEST_F(VduseTest, adoption_serves_the_registered_queue_count) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    cfg.queues = 4;
    auto dev1 = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev1);
    DEFER(delete dev1);
    ASSERT_EQ(0, dev1->start(file));
    // Registered BEFORE the attach, not after: vdpa_attach's timeout branch
    // returns "" with the consumer already added, so the ASSERT below is itself
    // inside the window. Firing twice is harmless -- see sweep()'s header.
    DEFER(vdpa_detach(TEST_NAME));
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    // The premise the mismatch is measured against: the consumer really built four
    // hardware queues, so there are three for a one-queue adopter to miss. 4 is
    // below any plausible CPU count, so this does not inherit the table test's
    // per-CPU clamp.
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    ASSERT_EQ(4, test::count_mq_dirs(kname));
    ASSERT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse-mismatch-fresh"));

    // daemon goes away, consumer STAYS attached: four live rings, nobody serving
    ASSERT_EQ(0, dev1->detach(false));

    // Adopt asking for ONE queue -- what sweep() asks for. The registration's own
    // count has to win.
    BlkConfig cfg2(make_info());
    cfg2.queues = 1;
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // fires BEFORE dev2->shutdown: the consumer
                                     // must go while the daemon still serves
    ASSERT_EQ(0, dev2->start(file));
    // The consumer's view did not change across the handover: still four hardware
    // queues to serve, which is what makes the stress below an oracle at all.
    EXPECT_EQ(4, test::count_mq_dirs(kname));
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse-mismatch-adopted"));
    EXPECT_EQ(0, device_io(node, pattern(0x55), true));
}

// A registration wider than this transport can hold is REFUSED, not clamped:
// serving fewer queues than the kernel declares is the defect the case above
// exists to prevent, and quietly serving the first PEER_MAX_QUEUES of a wider one
// reproduces it with a quieter log. Nothing reachable through blk.h can build such
// a registration -- the create path clamps -- so this one comes from the raw uapi,
// and its name is deliberately OUTSIDE sweep()'s NAME_PREFIX: a registration that
// can only ever be refused must not become something the fixture tries to adopt,
// and fails to clear, on every later run.
//
// This is also the only case that walks the count probe to its cap, so it is what
// pins the walk's termination and its bound: an off-by-one that stops the walk one
// index early turns the refusal into exactly the silent clamp above, and no
// narrower registration can show it.
TEST_F(VduseTest, adoption_refuses_a_registration_wider_than_the_transport) {
    if (skip_reason) return;
    static const char WIDE[] = "vduse-wide-test";
    char reg[64];
    snprintf(reg, sizeof(reg), "/dev/vduse/%s", WIDE);
    // Declared first, so it fires last: whatever the case concludes with, the
    // registration must not outlive it. Tolerant of EINVAL because a start() that
    // SUCCEEDS here is the mutation this case exists to catch, and its destructor
    // then destroys the registration itself.
    DEFER({
        int e = raw_vduse_destroy(WIDE);
        EXPECT_TRUE(e == 0 || e == EINVAL) << "leftover registration, errno " << e;
        EXPECT_NE(0, ::access(reg, F_OK)) << "leftover registration " << reg;
    });
    ASSERT_EQ(0, raw_vduse_create(WIDE, PEER_MAX_QUEUES + 1));
    ASSERT_EQ(0, ::access(reg, F_OK));

    BlkConfig cfg(make_info());
    cfg.info.identity = WIDE;
    cfg.queues = 1;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    errno = 0;
    EXPECT_EQ(-1, dev->start(file));
    EXPECT_EQ(EINVAL, errno);
    // Refused with nothing torn down: the registration is still there for whoever
    // does own it -- rollback destroys only what WE created -- and our handle on
    // the single-opener char dev is closed, so it is unheld again.
    EXPECT_EQ(0, ::access(reg, F_OK));
    int fd = ::open(reg, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    EXPECT_GE(fd, 0);
    if (fd >= 0)
        ::close(fd);
}

// The size half of what an adoption validates, and the only half vduse can validate
// at all: the uapi writes the device config and has no readback of it, so the
// registration cannot be asked what it serves. Our own tombstone is the record.
//
// Why a mismatch is refused rather than reconciled: the consumer reads the capacity
// out of the REGISTRATION's config space while the daemon bounds every request by
// its OWN, so the two disagreeing means one of them is serving a disk the other does
// not agree about. An adopter that is smaller turns every request past its bound
// into an I/O error the consumer has no way to explain; one that is larger serves
// space the consumer was never told it had. Neither is a warning.
TEST_F(VduseTest, adoption_refuses_a_capacity_drift) {
    if (skip_reason) return;
    const std::string reg = std::string("/dev/vduse/") + TEST_NAME;

    BlkConfig cfg(make_info());
    auto dev1 = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev1);
    DEFER(delete dev1);
    ASSERT_EQ(0, dev1->start(file));
    // detach, not shutdown: the registration has to survive for there to be anything
    // to adopt. No consumer is attached, so nothing here can wedge.
    ASSERT_EQ(0, dev1->detach(false));

    BlkConfig small(make_info());
    small.info.size = IMG_SIZE / 2;
    auto dev2 = ctl->new_device(small);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    errno = 0;
    EXPECT_EQ(-1, dev2->start(file));
    EXPECT_EQ(EINVAL, errno);
    // Refused with nothing torn down, as the queue-count refusal above is: rollback
    // destroys only what WE created, so the registration is still there for whoever
    // does own it.
    EXPECT_EQ(0, ::access(reg.c_str(), F_OK));
    // And the refusal left the record ALONE. This is the assertion that keeps the
    // check from being self-erasing: a write placed before the comparison would
    // record the refused size, and every later adopter would then agree with a
    // registration whose capacity it had just overwritten in the only place the fact
    // is kept.
    uint64_t rec = 0;
    EXPECT_TRUE(tombstone_capacity(TEST_NAME, &rec));
    EXPECT_EQ(IMG_SIZE, rec);

    // The agreeing size still adopts, which is what makes the refusal above a
    // comparison rather than "an orphan cannot be adopted at all".
    BlkConfig cfg3(make_info());
    auto dev3 = ctl->new_device(cfg3);
    ASSERT_NE(nullptr, dev3);
    DEFER(delete dev3);
    DEFER(dev3->shutdown());
    ASSERT_EQ(0, dev3->start(file));
}

// No record is NOT a mismatch, and this is the case that pins it. The state is
// reachable without any legacy build: acquire_lock plants the tombstone before
// start() knows whether it is creating or adopting, so a start() that fails after
// that -- the queue-count refusal above is one, and rollback destroys only what it
// created -- leaves a live registration behind an empty file. Reading that file as
// "capacity 0" would refuse every such adoption, and since this fixture's sweep()
// recovers orphans by adopting them, it would strand a registration in the kernel on
// every later run.
TEST_F(VduseTest, adoption_without_a_capacity_record_is_not_a_refusal) {
    if (skip_reason) return;
    const std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";

    BlkConfig cfg(make_info());
    auto dev1 = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev1);
    DEFER(delete dev1);
    ASSERT_EQ(0, dev1->start(file));
    ASSERT_EQ(0, dev1->detach(false));
    uint64_t rec = 0;
    ASSERT_TRUE(tombstone_capacity(TEST_NAME, &rec));   // the premise: a record exists
    ASSERT_EQ(0, ::truncate(lp.c_str(), 0));
    ASSERT_FALSE(tombstone_capacity(TEST_NAME, &rec));  // and now it does not

    BlkConfig small(make_info());
    small.info.size = IMG_SIZE / 2;
    auto dev2 = ctl->new_device(small);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    ASSERT_EQ(0, dev2->start(file));
    DEFER(dev2->shutdown());
    // The adoption wrote the record it found missing, so the NEXT adopter of this
    // registration has something to compare against.
    ASSERT_EQ(0, dev2->detach(false));
    EXPECT_TRUE(tombstone_capacity(TEST_NAME, &rec));
    EXPECT_EQ(IMG_SIZE / 2, rec);
}

// list_orphans() reports the recorded capacity, which is what makes it usable as the
// input to a recovery: start() refuses an adoption that disagrees with the record, so
// a loop that had to invent a size would strand the orphans it could otherwise have
// taken. The 0 it reports for a tombstone with no record is a distinct answer from a
// recorded capacity, and the scan still lists the device -- ownership is the flock,
// not the payload.
TEST_F(VduseTest, list_orphans_reports_the_recorded_capacity) {
    if (skip_reason) return;
    const std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    ASSERT_EQ(0, dev->detach(false));
    DEFER(dev->shutdown());

    // -1 for "not listed", so the second assertion cannot be satisfied by the device
    // dropping out of the scan instead of reporting 0.
    auto orphan_size = [&]() -> int64_t {
        for (auto& i : ctl->list_orphans())
            if (i.identity == TEST_NAME)
                return (int64_t)i.size;
        return -1;
    };
    EXPECT_EQ((int64_t)IMG_SIZE, orphan_size());
    ASSERT_EQ(0, ::truncate(lp.c_str(), 0));
    EXPECT_EQ(0, orphan_size());
}

// resize() has to move the record with the registration. One that lagged it would
// refuse the only config that describes the device as it now stands -- the drift
// check turned into a way of stranding a resized device.
TEST_F(VduseTest, resize_refreshes_the_capacity_record) {
    if (skip_reason) return;
    constexpr uint64_t NEW_SIZE = 96ull << 20;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, file->ftruncate(NEW_SIZE));
    ASSERT_EQ(0, dev->start(file));
    // No consumer attached: resize() writes the config space and only logs a failed
    // INJECT_CONFIG_IRQ, so what is under test is the record, not the guest.
    ASSERT_EQ(0, dev->resize(NEW_SIZE));
    ASSERT_EQ(0, dev->detach(false));
    uint64_t rec = 0;
    ASSERT_TRUE(tombstone_capacity(TEST_NAME, &rec));
    EXPECT_EQ(NEW_SIZE, rec);

    // The size the registration was CREATED with is now the drift.
    BlkConfig stale(make_info());
    auto dev2 = ctl->new_device(stale);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    errno = 0;
    EXPECT_EQ(-1, dev2->start(file));
    EXPECT_EQ(EINVAL, errno);

    BlkConfig grown(make_info());
    grown.info.size = NEW_SIZE;
    auto dev3 = ctl->new_device(grown);
    ASSERT_NE(nullptr, dev3);
    DEFER(delete dev3);
    DEFER(dev3->shutdown());
    ASSERT_EQ(0, dev3->start(file));
}

// The tombstone is vduse's ONLY ownership test -- the char device answers "is a
// daemon connected", never "is this ours" -- so it is also the scan's scope: a
// device locked in another dir must be invisible to a SUITE_LOCKS controller, as
// it is for ublk. One controller = one scope, so this test builds a second one.
// sweep() probes SUITE_LOCKS only and can therefore never clean up after this
// test; the shutdown DEFER does.
TEST_F(VduseTest, custom_lock_dir) {
    if (skip_reason) return;
    static const char LOCKS[] = "/tmp/photon-blk-vduse-test-locks";
    static const char NAME[]  = "photon-vduse-locks";
    ::system(("rm -rf " + std::string(LOCKS)).c_str());

    // No default directory to fall back on: a null or empty one is a refusal. What
    // this pins is that the two independent scopes below really are two, rather
    // than one shared default that both controllers happen to name.
    errno = 0;
    EXPECT_EQ(nullptr, new_vduse_controller(nullptr));
    EXPECT_EQ(EINVAL, errno);
    errno = 0;
    EXPECT_EQ(nullptr, new_vduse_controller(""));
    EXPECT_EQ(EINVAL, errno);

    // a stale tombstone in SUITE_LOCKS would fool the invisibility check below
    ::unlink((std::string(SUITE_LOCKS) + "/vduse-" + std::string(NAME) + ".lock").c_str());
    std::string node = std::string("/dev/vduse/") + NAME;
    std::string tomb = std::string(LOCKS) + "/vduse-" + NAME + ".lock";

    auto ctl2 = new_vduse_controller(LOCKS);
    ASSERT_NE(nullptr, ctl2);
    DEFER(delete ctl2);

    BlkConfig cfg(make_info());
    cfg.info.identity = NAME;
    auto dev = ctl2->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    DEFER(dev->shutdown());   // idempotent, and covers an ASSERT failing mid-test

    ASSERT_EQ(0, dev->start(file));   // acquire_lock mkdirs the dir itself
    EXPECT_EQ(0, ::access(tomb.c_str(), F_OK));

    ASSERT_EQ(0, dev->detach(false));   // registration up for adoption, lock free

    // visible through the custom dir, invisible through SUITE_LOCKS
    bool found = false;
    for (auto& i : ctl2->list_orphans())
        if (i.identity == NAME) found = true;
    EXPECT_TRUE(found);
    for (auto& i : ctl->list_orphans())
        EXPECT_NE(std::string(NAME), i.identity);

    // re-claim under the same dir and tear down: the registration must be gone
    ASSERT_EQ(0, dev->start(file));
    ASSERT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(node.c_str(), F_OK));
}

// The observable half of multiqueue: the kernel must see four hardware queues AND
// the IO must actually reach more than one of them, with the pool picking the vcpu
// each queue's serving coroutine runs on. The stress driver is what makes
// vq_refresh's per-queue vi.index and VDUSE_VQ_INJECT_IRQ's per-queue index
// load-bearing -- with vi.index hard-written to 0, every queue but the first never
// learns its own ring address and its IO times out here. Which of the four queues
// get traffic is the block layer's choice, so the placement assertion is a lower
// bound: it takes the same spread over hardware queues that the adoption resync
// case above relies on.
TEST_F(VduseTest, multiqueue_io_spreads_over_the_pool) {
    if (skip_reason) return;
    test::TestPool pool(4);
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    BlkConfig cfg(make_info());
    cfg.queues = 4;
    cfg.pool = pool;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    EXPECT_EQ(4, test::count_mq_dirs(kname));
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse mq + pool", 8));

    EXPECT_GE(rec.vcpu_count(), 2u);
    EXPECT_FALSE(rec.ran_on(caller));
}

// Four queues and no pool at all: the kernel must still see four hardware queues,
// and all four serving coroutines must stay on the vcpu that called start().
TEST_F(VduseTest, multiqueue_without_a_pool) {
    if (skip_reason) return;
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    BlkConfig cfg(make_info());
    cfg.queues = 4;
    cfg.pool = nullptr;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    EXPECT_EQ(4, test::count_mq_dirs(kname));
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse mq, no pool", 8));
    EXPECT_EQ(1u, rec.vcpu_count());
    EXPECT_TRUE(rec.ran_on(caller));
}

// n > m. multiqueue_io_spreads_over_the_pool is the n == m case -- four queues over four
// pool vcpus -- so its cursor never wraps: four draws over four vcpus visit each one
// exactly once, and a cursor that stopped advancing once it had been through them all
// would visit each one exactly once too. Here the same four draws have to come back as two
// vcpus twice over. WorkPool answers the out-of-range index migrate_to_pool always passes
// with `vcpu_index++ % size`, and on this transport vq_start is that helper's only caller
// -- start() runs it once per queue, so the number of draws is the queue count and nothing
// else in a device's life moves the cursor. That those draws are ahead of any consumer is
// a property of THIS case and not of start(): the device is created fresh here and its
// consumer attaches only after start() returns, while start()'s adoption path exists
// precisely for a device whose consumer is already attached when it runs.
//
// EXPECT_EQ, not the EXPECT_GE multiqueue_io_spreads_over_the_pool settles for, and the
// reach it adds is on the UPPER side: a queue whose migration was REFUSED keeps running on
// this vcpu, so the count reads 3 -- two pool vcpus plus one that never left. ran_on() reads
// the same fact directly rather than leaving it to be inferred, because a count of 2 is
// otherwise equally consistent with a pool half used and this vcpu making up the other half.
//
// What this cannot see, stated rather than left to be found: RecordingFile records the
// SET of vcpus that reached the backend, with nothing attributing an entry to a queue,
// so it cannot say how many queues landed on each. A cursor that saturates once it has
// been through the pool draws the two vcpus and then the second one twice more, and
// reads 2 here exactly as round-robin does. Telling those apart needs each draw observed
// on its own -- the probe reset between draws, and a neighbours-differ assertion over the
// results -- which this shape does not offer: all four draws land in one deduped set with
// nothing attributed to any of them. The saturating mutant is killed elsewhere in the tree
// rather than here, by the nbd sibling more_connections_than_pool_vcpus_use_every_vcpu,
// which resets its probe per connection and asserts that consecutive connections differ.
// two_devices_share_one_pool below pins the cursor's SCOPE instead, which is the half of
// the property that IS observable from here.
//
// Every queue has to carry IO and not merely be enabled, because vcpu_count() counts
// what reached the backend: a queue that was migrated and never driven contributes
// nothing to the set, so a case that drove queue 0 alone would read 1 against a cursor
// working perfectly. The stress driver is the spread this file already trusts --
// adoption_resyncs_every_queue rests on the same one, and there an IO that reached a
// queue nobody served would simply never complete. ASSERT on the mq directory count
// rather than EXPECT, because it is the premise of the sentence above and not a co-equal
// claim: on a host whose driver built fewer hardware queues than we serve (it caps them
// at a CPU count), the placement below would be decided by which queues the block layer
// could reach, and going red should say that instead of reading as a placement bug.
TEST_F(VduseTest, four_queues_over_a_two_vcpu_pool_use_both_vcpus) {
    if (skip_reason) return;
    test::TestPool pool(2);
    ASSERT_EQ(2, pool->get_vcpu_num());   // m, the denominator of the wrap
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    BlkConfig cfg(make_info());
    cfg.queues = 4;   // n > m: the cursor has to wrap twice
    cfg.pool = pool;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    ASSERT_EQ(4, test::count_mq_dirs(kname))
        << "fewer hardware queues than served queues: which queues carry IO would then "
           "be the block layer's reach, not the cursor's doing";
    EXPECT_EQ(0, test::stress_node_both_modes(node, IMG_SIZE, "vduse 4 queues / 2 pool vcpus", 8));

    EXPECT_EQ(2u, rec.vcpu_count());
    EXPECT_FALSE(rec.ran_on(caller));
}

// Two devices on ONE pool, one queue each. The cursor is WorkPool's own `vcpu_index`, a
// member of the pool's impl and shared by every caller, so device B's draw continues
// where device A's left off instead of restarting at the first vcpu -- which is the whole
// reason migrate_to_pool hands thread_migrate an out-of-range index rather than 0.
// Nothing else in this file can see that: no other case here asserts PLACEMENT across two
// starts -- multiqueue_shutdown_hands_over_inflight_io_promptly runs two starts against one
// pool, but hands its second device the raw backend file rather than a recording probe, so
// where that second draw landed goes unobserved -- and one device draws consecutive values
// whichever way the cursor is scoped, so a per-device cursor and a pool-wide one are the
// same observation until a second device draws.
//
// SEQUENTIAL, and that is a safety decision rather than an accident of the shape. Two
// consumers attached to two registrations at once is twice the surface this file's header
// warns about, and it would buy nothing here: on this transport the draw happens in
// vq_start, which only start() calls, so each device has already drawn before its own
// consumer exists. Phase A therefore ends with an explicit detach + shutdown -- the pair
// shutdown_busy ends with -- and a shutdown that returns 0 has issued DESTROY_DEV, so at
// every instant below there is at most one consumer and at most one registration: exactly
// the peak state of every single-device case in this file. The DEFERs stay as the backstop
// for an ASSERT firing before that explicit pair runs, both halves are idempotent, and
// vdpa_detach answers NoConsumer from a stat -- no genl command -- for a consumer already
// gone. A DEFER declared below a phase-A ASSERT is never constructed, so none of B's can
// fire against a dev_b that was never built.
//
// One queue per device is what makes the assertion exact rather than likely. Each queue is
// drawn for exactly once, by the vq_start that creates its loop coroutine. start()'s own
// engine probe draws nothing, because check_pool_engines migrates by IN-range index, which
// is the branch that skips the cursor; teardown draws nothing either, because run_on_home
// migrates to the recorded `home` vcpu directly rather than through the pool. Two devices
// are therefore two CONSECUTIVE draws, and `% 2` maps consecutive draws to different vcpus
// wherever the counter happened to stand -- so nothing here depends on a fresh pool
// starting at zero, only on nobody else drawing between the two starts.
//
// Disjointness is the strongest claim that follows from that, and it is deliberately not
// the stronger-looking "A on the pool's first vcpu, B on its second": WorkPool fills its
// vcpus vector from add_vcpu, i.e. in worker-thread startup order, so an absolute index
// would pin that order as if it were a contract. Consecutiveness is all disjointness needs,
// and one queue per device is what buys it. Nor is it weaker than it looks: a cursor scoped
// to the device restarts at the first vcpu for B and lands it where A already is, and a
// migrate_to_pool that passed an in-range index draws the first vcpu for both -- a constant
// 0 and the queue index are the same thing when each device has one queue. Either way the
// EXPECT_NE reads two equal pointers. A cursor that saturates after one cycle is NOT caught
// here: two draws never reach a third.
//
// One RecordingFile per device so each placement stays attributable; a single probe behind
// both backends would report a union, and a union of two is evidence of a split only once
// each device is known to have contributed exactly one vcpu -- the pair of counts below,
// which holds because a device's per-request coroutines are created on its loop's own vcpu
// and never migrated. Both probes wrap the fixture's image, which is safe because A's IO is
// complete and verified before B is built, and neither start() is given ownership of it.
TEST_F(VduseTest, two_devices_share_one_pool) {
    if (skip_reason) return;
    // A second name INSIDE NAME_PREFIX, so that a residue of this case is still something
    // the fixture's sweep() will adopt and clear rather than leave standing for the next
    // run's start() to die on. Distinct from TEST_NAME because the registration, its
    // tombstone and its vdpa bus device are all keyed by name.
    static const char NAME_B[] = "photon-vduse-test-b";
    test::TestPool pool(2);
    ASSERT_EQ(2, pool->get_vcpu_num());   // `% 2` is what makes consecutive draws differ
    test::RecordingFile rec_a(file);
    test::RecordingFile rec_b(file);
    auto* caller = photon::get_vcpu();

    // ---- device A: drawn for, driven, and gone again before B is built ----
    BlkConfig cfg_a(make_info());
    cfg_a.queues = 1;   // one queue = one draw, which is what makes the pair consecutive
    cfg_a.pool = pool;
    auto dev_a = ctl->new_device(cfg_a);
    ASSERT_NE(nullptr, dev_a);
    DEFER(delete dev_a);
    ASSERT_EQ(0, dev_a->start(&rec_a));
    DEFER(dev_a->shutdown());          // backstop, idempotent; fires LAST of A's three
    DEFER(vdpa_detach(TEST_NAME));     // backstop; fires BEFORE the shutdown above
    std::string node_a = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node_a.empty());
    EXPECT_EQ(0, device_io(node_a, pattern(0x11), true));
    // A's placement, read BEFORE its teardown: the claim is where the serving coroutine
    // ran, and whatever a shutdown goes on to do through the backend is not that.
    ASSERT_EQ(1u, rec_a.vcpu_count());
    EXPECT_FALSE(rec_a.ran_on(caller));
    // Consumer off while A still serves, then A's registration destroyed -- asserted
    // rather than merely done. ServedByUs is the branch that means the removal drained
    // against a live daemon. Of the other four, AdoptedHere and RescuedBySentinel mean one
    // of the two rescues ran here, against a device this case is itself serving;
    // NoConsumer means the consumer attached above has vanished on its own; Withheld means
    // both rescues ran and failed, so the removal was declined outright. Any of them is a
    // fact to stop on. The access() after it is the independent witness that B is about to
    // be the ONLY registration alive, which is the premise the sequential safety argument
    // rests on.
    EXPECT_TRUE(DetachOutcome::ServedByUs == vdpa_detach(TEST_NAME));
    ASSERT_EQ(0, dev_a->shutdown());
    EXPECT_NE(0, ::access((std::string("/dev/vduse/") + TEST_NAME).c_str(), F_OK));

    // ---- device B: the second draw on the same cursor ----
    BlkConfig cfg_b(make_info());
    cfg_b.info.identity = NAME_B;
    cfg_b.queues = 1;
    cfg_b.pool = pool;
    auto dev_b = ctl->new_device(cfg_b);
    ASSERT_NE(nullptr, dev_b);
    DEFER(delete dev_b);
    ASSERT_EQ(0, dev_b->start(&rec_b));
    DEFER(dev_b->shutdown());          // backstop, idempotent
    DEFER(vdpa_detach(NAME_B));        // backstop; fires BEFORE the shutdown above
    std::string node_b = vdpa_attach(NAME_B);
    ASSERT_FALSE(node_b.empty());
    // A range of its own, so a read-back cannot be satisfied by the bytes A left behind
    EXPECT_EQ(0, device_io(node_b, pattern(0x22), true, IO_OFF + IO_LEN));

    ASSERT_EQ(1u, rec_b.vcpu_count());
    EXPECT_FALSE(rec_b.ran_on(caller));
    EXPECT_NE(rec_a.vcpus().front(), rec_b.vcpus().front())
        << "both devices' serving coroutines landed on one pool vcpu, so the cursor is "
           "not shared across devices";
}

// The handover this suite already trusts for ONE queue (daemon_restart_io), on four
// queues over a pool: a consumer attached, a writer with completed iterations behind
// it, then detach(false) and a second daemon adopting and serving again. What it adds
// is the per-queue teardown loop on a multiqueue device -- the loop whose device-level
// `stopping` assignment C1 moved out of it -- with real in-flight requests to wait for
// and a real run_on_home hop per queue between the serving vcpus.
//
// IT DOES NOT DETECT C1, and the reason is worth stating rather than leaving to be
// found. C1's symptom is that the message loop goes quiet while the queues after the
// first are still draining, and the only thing that notices a quiet message loop is
// the kernel, waiting on a message nobody answers. Witnessing it needs a message to
// arrive inside that window and a wait that outlasts msg_timeout -- and a wait that
// outlasts msg_timeout with a consumer attached is the shape that puts a task in D
// state on this host, which no case may produce. So this asserts the weaker thing that
// IS safe: the multiqueue handover completes, and completes inside the kernel's own
// tolerance, so a teardown that spends even one msg_timeout stalled goes red. The
// ordering itself is pinned separately, by a structural check over stop_serving that
// is proven able to fail on each of the shapes it rejects.
//
// detach(false), not detach(true): vq_backlog_drain re-reads the avail index on every
// pass, so while a writer is still submitting the target keeps moving and the wait has
// no end. daemon_restart_io makes the same choice for the same reason. A quiesced
// consumer would make detach(true) bounded, but with nothing left in the ring its drain
// branch exits on the first test, so it would cover the argument being passed and not
// the wait -- not worth a third daemon.
TEST_F(VduseTest, multiqueue_shutdown_hands_over_inflight_io_promptly) {
    if (skip_reason) return;
    test::TestPool pool(4);
    test::RecordingFile rec(file);

    BlkConfig cfg(make_info());
    cfg.queues = 4;
    cfg.pool = pool;
    auto dev1 = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev1);
    DEFER(delete dev1);
    ASSERT_EQ(0, dev1->start(&rec));
    // Read after start(), which is the call that writes it: this is the value the
    // device under test is actually running with, not a constant copied from the
    // default. A kernel without the attribute fails the case instead of substituting
    // one, because a bound nobody measured cannot witness a stall.
    uint64_t bound_us = msg_timeout(TEST_NAME);
    ASSERT_NE(0u, bound_us);
    DEFER(vdpa_detach(TEST_NAME));   // registered BEFORE the attach: vdpa_attach's
                                     // timeout branch returns "" with the consumer
                                     // already added, so the ASSERT below is itself
                                     // inside the window
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    ASSERT_EQ(4, test::count_mq_dirs(kname));

    test::BackgroundWriter w;
    ASSERT_EQ(0, w.start(node, {IO_OFF, IMG_SIZE - IO_OFF, 64 << 10}));
    DEFER(w.stop());   // safety net; the explicit stop below is what normally runs
    // A writer that provably reached the device. Without the iteration count this case
    // could pass with the child never having submitted anything, and a teardown with
    // nothing in flight is not the teardown under test.
    ASSERT_TRUE(w.wait_iters(4));
    uint64_t before = w.iters();

    uint64_t t0 = photon::now;
    ASSERT_EQ(0, dev1->detach(false));
    uint64_t elapsed_us = photon::now - t0;
    LOG_INFO("vduse multiqueue handover across 4 queues: ", VALUE(elapsed_us), VALUE(bound_us));
    EXPECT_LT(elapsed_us, bound_us);

    BlkConfig cfg2(make_info());
    cfg2.queues = 4;
    cfg2.pool = pool;
    auto dev2 = ctl->new_device(cfg2);
    ASSERT_NE(nullptr, dev2);
    DEFER(delete dev2);
    DEFER(dev2->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // fires BEFORE dev2->shutdown: the consumer goes
                                     // while the daemon still serves
    ASSERT_EQ(0, dev2->start(file));   // adoption: the blocked writes resume
    ASSERT_TRUE(w.wait_iters(before + 4));
    EXPECT_EQ(0, w.errors());
    // stop the writer BEFORE the DEFERs fire: it holds the device open, and the
    // consumer detach + shutdown must not race a live writer
    w.stop();
}

// WorkPool's cursor is `vcpu_index++ % size`, so a zero-size pool is a SIGFPE the
// moment anything asks it for a vcpu; migrate_to_pool's short-circuit is the only
// thing in the way. Surviving is half the assertion, and staying on the caller's
// vcpu is the other half.
TEST_F(VduseTest, empty_pool_falls_back_to_the_caller_vcpu) {
    if (skip_reason) return;
    photon::WorkPool empty(0);   // no vcpus, so no engines to match
    test::RecordingFile rec(file);
    auto* caller = photon::get_vcpu();

    BlkConfig cfg(make_info());
    cfg.queues = 2;
    cfg.pool = &empty;
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(&rec));
    DEFER(dev->shutdown());
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon: an
                                     // unserved device wedges its users in D state
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    // the fixture helper verifies through `file`, never through `rec`: a
    // verification read runs on THIS vcpu, so routing it through the probe would
    // record the caller as one of the device's own placements
    EXPECT_EQ(0, device_io(node, pattern(0x33), true));
    EXPECT_EQ(1u, rec.vcpu_count());
    EXPECT_TRUE(rec.ran_on(caller));
}

// check_pool_engines' integration half: the helper is unit-tested on its own, this
// proves the transport actually asks. A pool whose vcpus cannot host the serving
// coroutines is a configuration error, so start() refuses it rather than serve
// pathologically -- here genuinely up front, before any queue is bound or any
// serving coroutine is spawned, though after the registration itself exists.
//
// That last part is why the residue comparison matters more here than elsewhere:
// rollback() destroys the registration only when WE created it, so an ADOPTED
// orphan survives a refusal by design and a case that reached the guard through
// the adoption path would leave a registration behind on every run. The fixture's
// sweep() clears TEST_NAME in SetUp, which is what makes this start() take the
// create path, and the comparison is taken inside the case because that same sweep
// in TearDown would otherwise clean up a leak before any outside check could see
// it. No vdpa attach: start() never got far enough to serve, so there is no
// consumer side to bring up or down.
TEST_F(VduseTest, pool_without_an_event_engine_is_refused) {
    if (skip_reason) return;
    const std::string residue_before = residue();
    photon::WorkPool bad(2);      // ev_engine defaults to 0: no engine at all
    test::RecordingFile rec(file);

    BlkConfig cfg(make_info());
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

// The refusal the review asked about -- a start that fails AFTER the kernel
// registration exists -- reached through a trigger this suite can produce on
// demand instead of the one it named. The named trigger is the open of the char
// device that follows a successful creation failing, and nothing here can make
// that open fail: the routes that would (no permission on /dev/vduse, or the
// descriptor table full) fail the FIRST open in start() as well, since both
// opens sit at the same depth in the same table, so such a case would never
// reach the registration it exists to check. The rejected pool below does reach
// it: start() has created and claimed by then, and rollback() has to undo both.
//
// Both invariants are asserted directly and not only through the listing
// compare, because what the compare can see depends on what earlier cases left
// behind:
//   - the registration this start brought into existence is destroyed again, and
//   - the claim is released, with the tombstone FILE surviving the release --
//     release unlocks and closes, and only destroy_orphan unlinks. Pinning the
//     file's existence is also what makes the listing compare deterministic
//     rather than a function of case order.
//
// The retry half then shows the name is genuinely free again. A successful
// second start does not show that by itself: had the registration leaked,
// start() would have adopted it and succeeded just the same. So the two halves
// carry different facts -- the listing carries "nothing leaked into the kernel",
// the second start carries "nothing is still claimed here".
TEST_F(VduseTest, a_refused_start_leaves_no_registration_and_no_claim) {
    if (skip_reason) return;
    const std::string reg = std::string("/dev/vduse/") + TEST_NAME;
    const std::string lp = std::string(SUITE_LOCKS) + "/vduse-" + TEST_NAME + ".lock";
    const std::string before = residue();
    {
        photon::WorkPool bad(2);      // ev_engine defaults to 0: no engine at all
        BlkConfig cfg(make_info());
        cfg.queues = 2;
        cfg.pool = &bad;
        auto dev = ctl->new_device(cfg);
        ASSERT_NE(nullptr, dev);
        DEFER(delete dev);
        errno = 0;
        EXPECT_EQ(-1, dev->start(file));
        EXPECT_EQ(EINVAL, errno);
    }
    EXPECT_NE(0, ::access(reg.c_str(), F_OK)) << "the refused start left a registration";
    EXPECT_STREQ("not-held", lock_state(lp));
    EXPECT_EQ(before, residue());

    // The config is copied into the device when it is built, so the retry needs a
    // fresh config as well as a fresh object: reusing either one would retry the
    // rejected pool and fail for the reason this case just checked.
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    DEFER(dev->shutdown());
    ASSERT_EQ(0, dev->start(file));
    EXPECT_EQ(0, ::access(reg.c_str(), F_OK));
    EXPECT_STREQ("HELD", lock_state(lp));      // claimed for as long as it serves
    ASSERT_EQ(0, dev->shutdown());
    EXPECT_NE(0, ::access(reg.c_str(), F_OK));
    EXPECT_STREQ("not-held", lock_state(lp));
    EXPECT_EQ(before, residue());
}

// The asymmetry D3 chose, pinned rather than commented. blk/vduse.cpp deliberately
// does NOT offer VIRTIO_RING_F_INDIRECT_DESC while blk/vhost-user.cpp does, for three
// reasons that live in that file's offer_features comment. Without this case the
// decision is one line of comment: adding the bit there would leave every other case
// green, because nothing else in this suite reads the feature word.
//
// The oracle is the kernel's record of what arrived over the wire
// (/sys/block/<node>/device/features), not a readback of our own config image -- the
// same independence queue_count_follows_config's F_MQ assertion relies on. Note this
// read issues no device I/O, unlike the serial attribute this suite also reads, so it
// needs no sh_off_vcpu.
//
// SEG_MAX IS offered here, and that is the half of this case with real consequences:
// it is what raises a Linux driver from one data segment per request to as many as the
// advertised count, and on this transport those segments stay in the RING (no bit 28),
// so it is also what first makes a real driver build chains as long as the engine's own
// MAX_DESC_CHAIN. Asserted here so that bound cannot be reached by accident.
TEST_F(VduseTest, indirect_desc_is_not_offered_on_this_transport) {
    if (skip_reason) return;
    BlkConfig cfg(make_info());
    auto dev = ctl->new_device(cfg);
    ASSERT_NE(nullptr, dev);
    DEFER(delete dev);
    ASSERT_EQ(0, dev->start(file));
    DEFER(dev->shutdown());          // fires LAST (declared first)
    DEFER(vdpa_detach(TEST_NAME));   // consumer off BEFORE the daemon
    std::string node = vdpa_attach(TEST_NAME);
    ASSERT_FALSE(node.empty());
    // virtio_feature_bit takes the bare kernel name; the node we got back is a /dev path
    std::string kname = node.compare(0, 5, "/dev/") == 0 ? node.substr(5) : node;
    EXPECT_EQ(0, virtio_feature_bit(kname, FEAT_BIT_RING_INDIRECT_DESC))
        << "bit 28 must not be offered on vduse; see the offer_features comment";
    EXPECT_EQ(1, virtio_feature_bit(kname, FEAT_BIT_BLK_SEG_MAX))
        << "SEG_MAX is offered on both transports";
    // and the device still serves: refusing to offer bit 28 is not refusing to work
    EXPECT_EQ(0, device_io(node, pattern(0x5a), true));
}

// The rings one case drives the rescue sentinel's serve loop with, built entirely in
// this process: no registration, no consumer, no kernel and no root, which is what
// makes this the one part of blk/vduse-cli.cc's recipe the suite can reach. IOVA space
// is the byte offset into `data`, so a descriptor's address reads as an offset and the
// translation below still bounds-checks it the way Iotlb::resolve does.
struct SentinelRing {
    // 128 is the ring size vduse-cli.cc's probe declares, and a power of two so that
    // the two remainders serve_vq() takes are the ones a real driver's ring produces.
    static constexpr uint32_t NUM = 128;
    static constexpr uint16_t HEAD = 0;
    // The one pending request is a FLUSH: two descriptors, a device-readable header and
    // the device-writable status byte, and no data buffer -- so the used element it
    // publishes has a length the case can state exactly.
    static constexpr uint64_t HDR_IOVA = 0;
    static constexpr uint64_t STATUS_IOVA = 64;
    static constexpr uint64_t DATA_BYTES = 128;
    // The cursors sit one short of the wrap, which is the only place their width is
    // observable: avail->idx has gone round to 0 while used->idx has not.
    static constexpr uint16_t WRAP_FROM = 65535;
    static constexpr uint32_t SLOT = WRAP_FROM % NUM;
    // The mutation's deadline rather than a limit the recipe has. serve_vq() treats a
    // null translation exactly as it treats a descriptor the kernel would not map and
    // returns what it has served so far, so cursors widened past 16 bits fail the
    // assertions below after a couple of thousand iterations instead of running 2^32 of
    // them and taking the whole suite's timeout with them. One FLUSH costs two
    // translations, so this is three orders of magnitude above what the case asks for --
    // and the case asserts it was never reached, which is what separates "the loop
    // ended" from "the arena refused".
    static constexpr int TRANSLATE_BUDGET = 4096;
    static constexpr size_t AVAIL_ELEMS = 3 + NUM;   // flags, idx, ring[], used_event
    static constexpr size_t USED_BYTES = sizeof(uint16_t) * 3 + sizeof(vring_used_elem) * NUM;

    // uint64_t and uint32_t rather than bytes, so that the two casts below are to a
    // pointer whose alignment the storage already has instead of one it might not.
    std::vector<uint64_t> data;
    std::vector<vring_desc> desc;
    std::vector<uint16_t> avail_mem;
    std::vector<uint32_t> used_mem;
    vring_avail* avail = nullptr;
    vring_used* used = nullptr;
    int translations = 0;

    SentinelRing() {
        data.resize(DATA_BYTES / sizeof(uint64_t), 0);
        desc.resize(NUM);
        avail_mem.resize(AVAIL_ELEMS, 0);
        used_mem.resize((USED_BYTES + sizeof(uint32_t) - 1) / sizeof(uint32_t), 0);
        avail = (vring_avail*)avail_mem.data();
        used = (vring_used*)used_mem.data();

        auto* hdr = (::virtio_blk_outhdr*)data.data();
        hdr->type = VIRTIO_BLK_T_FLUSH;
        hdr->ioprio = 0;
        hdr->sector = 0;

        desc[HEAD].addr = HDR_IOVA;
        desc[HEAD].len = sizeof(::virtio_blk_outhdr);
        desc[HEAD].flags = VRING_DESC_F_NEXT;
        desc[HEAD].next = HEAD + 1;
        desc[HEAD + 1].addr = STATUS_IOVA;
        desc[HEAD + 1].len = 1;
        desc[HEAD + 1].flags = VRING_DESC_F_WRITE;
        desc[HEAD + 1].next = 0;

        // The driver has published one entry past the wrap and its own index has gone
        // round, so exactly one completion is owed and the serve loop has to stop after
        // publishing it. Every other slot holds a chain head of 0 by construction, which
        // is what a widened cursor walks into instead.
        avail->flags = 0;
        avail->idx = 0;
        avail->ring[SLOT] = HEAD;
        used->flags = 0;
        used->idx = WRAP_FROM;
    }

    uint8_t status_byte() const {
        return *(const uint8_t*)((const uint8_t*)data.data() + STATUS_IOVA);
    }

    // Installed as the sentinel's test_translate. Bounds-checked on both ends, since a
    // descriptor's address and length are exactly as hostile here as they are in the
    // recipe -- the difference is that the answer comes out of an arena instead of an
    // mmap.
    static void* translate(void* ctx, uint64_t iova, size_t len) {
        auto* r = (SentinelRing*)ctx;
        if (++r->translations > TRANSLATE_BUDGET)
            return nullptr;
        if (len > DATA_BYTES || iova > DATA_BYTES - len)
            return nullptr;
        return (uint8_t*)r->data.data() + iova;
    }
};

// The rescue recipe's serve loop ends where the driver said it should, at the wrap.
//
// WHY THIS IS PINNED HERE AND NOT ONLY IN blk/vduse-cli.cc. That file's laxity note
// covers what a hostile ring may make its walk do -- the 32-step descriptor cap, the
// indices it does not bound against the ring size, the drain with no in-flight limit --
// and none of it covers this. The cursors are the instrument's own correctness, in the
// tool that gets copied onto a machine which is ALREADY wedged, and rescue's main loop
// stops polling for control messages while it is inside serve_vq: a serve that does not
// end is a rescue that stops answering the kernel, which bricks the device at
// msg_timeout and turns the recovery into the recovery's own failure. Widened to 32
// bits the loop also leaks one mmap per descriptor walked until vm.max_map_count, and
// publishes a used ring whose slots were chosen with the wide cursor while the
// `used->idx` store that announces them truncated.
//
// Ungated on purpose: the recipe needs root plus /dev/vduse/control, which CI has
// neither of, and this needs neither. It is also the only thing in this file that can
// reach the rescue recipe's serving loop at all -- every other case either drives the
// transport or spawns the sentinel as a child, and a child's cursors are not something
// a parent can assert on.
TEST(VduseSentinelTest, serve_stops_at_the_avail_index_wrap) {
    SentinelRing ring;
    VduseSentinel s;
    s.test_translate = &SentinelRing::translate;
    s.test_ctx = &ring;
    s.vq_num = SentinelRing::NUM;
    s.desc = ring.desc.data();
    s.avail = ring.avail;
    s.used = ring.used;
    // The state vq_refresh() leaves on the rescue side, which is where these cursors
    // come from in a real run: resume from used->idx, because the kernel's avail_index
    // is only what the daemon that is now gone last reported.
    s.used_idx = s.used->idx;
    s.last_avail = s.used_idx;
    s.vq_live = true;

    int served = s.serve_vq();

    // One completion, and the loop is out: the cursor wrapped round to meet avail->idx
    // instead of running away from it.
    EXPECT_EQ(1, served);
    EXPECT_EQ(0, (int)s.last_avail);
    EXPECT_EQ(0, (int)s.used_idx);
    EXPECT_EQ(0, (int)s.used->idx);
    // Published into the slot the 16-bit cursor names, describing the chain that was
    // really served: a FLUSH moves no data, so the length is the status byte alone.
    EXPECT_EQ((uint32_t)SentinelRing::HEAD, ring.used->ring[SentinelRing::SLOT].id);
    EXPECT_EQ(1u, ring.used->ring[SentinelRing::SLOT].len);
    EXPECT_EQ(VIRTIO_BLK_S_OK, ring.status_byte());
    // Non-vacuity, and the half that makes the four above mean something: the loop
    // ended because it was finished, not because the arena ran out of translations and
    // serve_vq() bailed on a null the way it does for a descriptor the kernel would not
    // map. Without this, a mutation that widens the cursors could look like a pass on
    // `served` alone only if it also happened to stop -- and the budget is what stops
    // it, at 2048 rather than at 1.
    //
    // Copied into a local first: gtest binds an expectation's operands by reference, and
    // this suite builds at C++14 by default, where a reference bound to a static
    // constexpr member is an odr-use that needs an out-of-line definition the class does
    // not have. Every other read of these constants above is a value read and is fine.
    const int budget = SentinelRing::TRANSLATE_BUDGET;
    EXPECT_LT(ring.translations, budget);
}

// ---------------------------------------------------------------------------
// The tombstone primitives destroy_orphan()'s absent-registration branch depends on.
//
// That branch classifies with devlock_free() and then removes under a devlock_acquire()
// claim, and the asymmetry between the two is load-bearing rather than incidental: they
// answer DIFFERENTLY about a path that is not a file, and about a path that is not there
// at all.
//
//   - a DIRECTORY: devlock_free() opens O_RDONLY and flocks, and both succeed on a
//     directory fd, so it reports 1 -- "free, ours to remove". devlock_acquire() opens
//     O_CREAT|O_RDWR, which a directory refuses, so it reports -1/EISDIR. Classifying
//     with the probe and removing on that answer would aim a removal at operator state.
//   - an ABSENT path: devlock_free() reports -1, and that is the only source of the
//     ENOENT blk.h pins for "no such device and no tombstone either". devlock_acquire()
//     CREATES the file and reports success, so it cannot tell "was litter" from "never
//     existed" -- which is why the branch keeps the probe in front of the claim.
//
// Both halves are pinned below, and neither needs a registration: the cross-process
// interleaving the claim exists for is VM-only, but the primitive asymmetry it is built
// on is not.
//
// Ungated: no root, no vduse module, no kernel. This is the one case in the file that
// opens what it names, so it uses its own scratch directory under /tmp rather than
// SUITE_LOCKS -- nothing here is a tombstone this suite's controllers could otherwise
// have planted or swept.
// ---------------------------------------------------------------------------
TEST(VduseDevlock, the_probe_and_the_claim_disagree_about_a_directory_and_about_absence) {
    static const char DIR[] = "/tmp/photon-blk-vduse-devlock-test";
    static const char LN[]  = "vduse-photon-devlock-dir.lock";
    ::system(("rm -rf " + std::string(DIR)).c_str());
    DEFER(::system(("rm -rf " + std::string(DIR)).c_str()));
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", DIR, LN);
    ASSERT_EQ(0, ::mkdir(DIR, 0755));
    ASSERT_EQ(0, ::mkdir(path, 0755));   // operator state where a tombstone should be
    ScopeDir lock_dir(DIR);

    EXPECT_EQ(1, devlock_free(lock_dir, LN))
        << "the probe cannot tell a directory from a free tombstone, so it cannot be "
           "what authorises a removal";
    int fd = -1;
    errno = 0;
    EXPECT_EQ(-1, devlock_acquire(lock_dir, LN, &fd));
    EXPECT_EQ(EISDIR, errno) << "a directory at the tombstone path has to be refused, "
                                "not fallen through on";
    EXPECT_EQ(-1, fd) << "a refused claim left an fd behind";
    // and nothing removed it on the way: a directory there is operator state, and
    // devlock_unlink() reports EISDIR rather than recursing into it
    errno = 0;
    EXPECT_EQ(-1, devlock_unlink(lock_dir, LN));
    EXPECT_EQ(EISDIR, errno);
    EXPECT_EQ(0, ::access(path, F_OK)) << "the directory was removed on the operator's behalf";

    ASSERT_EQ(0, ::rmdir(path));
    EXPECT_EQ(-1, devlock_free(lock_dir, LN))
        << "an absent tombstone is not 'free', it is absent, and the two have to stay "
           "different answers or a name that was never a device reports success";
    int fd2 = -1;
    ASSERT_EQ(0, devlock_acquire(lock_dir, LN, &fd2));
    DEFER(devlock_release(fd2));
    EXPECT_EQ(0, ::access(path, F_OK))
        << "the claim did not create the file the probe had just reported absent, so "
           "it cannot be the thing that classifies";
    EXPECT_EQ(0, devlock_free(lock_dir, LN))
        << "a claim this process holds read as free to a probe of its own";
}

// ---------------------------------------------------------------------------
// The stale-mapping budget's THRESHOLD, driven in-process.
//
// teardown_releases_every_mapping_the_cache_retained above is a baseline and not a
// bound. The only writer that leaves anything on `stale` is invalidate_locked() as the
// VDUSE_UPDATE_IOTLB handler calls it, and that message reaches a vduse daemon only
// through the vDPA `.set_map` op, every caller of which is in drivers/vhost/vdpa.c --
// while this suite's consumer is `vdpa dev add mgmtdev vduse`, i.e. the virtio_vdpa
// bus, which has no .set_map at all. So no invalidation arrives from a real
// registration here, `stale` stays empty, and vq_tick's comparison against
// VDUSE_STALE_FLUSH_BYTES is unreachable that way. These cases reach it by fabricating
// the cache state instead, which the textual include of vduse.cpp at the top of this
// file is what makes possible: Iotlb, VduseDeviceImpl and the cap constant appear in no
// header, and the three read-only observation seams report byte counts through an
// IBlkDevice* but can neither install a mapping nor drive a tick.
//
// Ungated, like VduseConfigTest and unlike everything under VduseTest: no root, no
// vduse module, no vdpa tool, no /dev/vdX. VduseDeviceImpl's constructor is pure field
// initialisation and a device built here is never start()ed, so nothing touches
// /dev/vduse/control or the vdpa bus, and the destructor reaches no ioctl either (both
// shutdown guards test fields these cases leave at their defaults). These run on CI.
//
// WHAT THEY PROVE AND WHAT THEY DO NOT. They prove the arithmetic and the decision:
// that an invalidation moves an entry to `stale` and accounts its bytes, that a range
// missing every entry accounts nothing while one merely touching an end does, and that
// vq_tick quiesces and flushes at the cap and not one byte below it. They do NOT prove
// the kernel ever sends the message, nor that the range it sends is [0, ULLONG_MAX];
// those are measured facts about a vhost-vdpa binding, recorded on the teardown case.
//
// Fabricating is sound here because stale_bytes() sums `last - start + 1` over the
// recorded ranges and never dereferences them, and flush_locked() hands munmap that same
// expression -- so one anonymous mmap registered as one Map is accounted and released
// exactly as a real IOTLB_GET_FD mapping would be, and a fabricated entry is
// indistinguishable from a genuine one to everything under test.
// ---------------------------------------------------------------------------
namespace {

// The cap under test, named rather than re-typed: a second copy of the literal would let
// the two drift, and the boundary case's whole value is that it sits ON the production
// constant.
constexpr size_t   BUDGET    = VDUSE_STALE_FLUSH_BYTES;
constexpr uint64_t FAKE_IOVA = 0x4000;

// A registered mapping backed by a real anonymous mmap, so that flush_locked()'s munmap
// has something genuine to release. Never touched after the mmap, so the pages are never
// committed -- a 64 MiB entry costs address space and nothing else. `released` is what
// keeps cleanup honest: the flush owns the range once it runs, and munmapping it a second
// time would be a bug this file introduced.
struct Fake {
    char* base = nullptr;
    size_t len = 0;
    bool released = false;

    bool make(size_t n) {
        base = (char*)::mmap(nullptr, n, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            base = nullptr;
            return false;
        }
        len = n;
        return true;
    }
    Iotlb::Map entry() const {
        return Iotlb::Map{FAKE_IOVA, FAKE_IOVA + len - 1, base, VDUSE_ACCESS_RW};
    }
    ~Fake() {
        if (base && !released)
            ::munmap(base, len);
    }
};

// Install one mapping in the lookup and then invalidate it, which is the whole of what an
// UPDATE_IOTLB does to the budget: the entry leaves `maps`, lands on `stale`, and stays
// mmapped until something flushes.
void install_then_invalidate(Iotlb& t, const Fake& f) {
    SCOPED_LOCK(t.lock);
    t.maps.push_back(f.entry());
    t.invalidate_locked(FAKE_IOVA, FAKE_IOVA + f.len - 1);
}

// SUITE_LOCKS and not a writable stand-in, for the reason VduseConfigTest states: nothing
// here opens it, and if a case ever starts to, a non-root run fails loudly instead of
// passing against a directory only some machines happen to permit.
BlkConfig budget_cfg(const char* identity) {
    BlkConfig cfg;
    cfg.info.identity = identity;
    cfg.info.size = 64ull << 20;
    cfg.info.sector_size_shift = 9;
    cfg.queues = 1;
    return cfg;
}

TEST(iotlbBudget, an_invalidation_moves_the_entry_to_stale_and_accounts_its_bytes) {
    Iotlb t;
    const size_t LEN = 2ull << 20;
    Fake f;
    ASSERT_TRUE(f.make(LEN));

    {
        SCOPED_LOCK(t.lock);
        t.maps.push_back(f.entry());
    }
    EXPECT_EQ(LEN, t.live_bytes());
    EXPECT_EQ(0u, t.stale_bytes());
    const uint64_t gen_before = t.gen;

    std::vector<Iotlb::Map> dropped;
    {
        SCOPED_LOCK(t.lock);
        t.invalidate_locked(FAKE_IOVA, FAKE_IOVA + LEN - 1, &dropped);
    }
    EXPECT_EQ(0u, t.live_bytes());
    EXPECT_EQ(LEN, t.stale_bytes());
    // The counter moved, the entry left the lookup, and the caller was told WHICH entry:
    // that list is what the handler retires queues by, so an empty one here would mean an
    // invalidation that silently left a ready queue holding rings into a mapping that is
    // no longer in the lookup.
    ASSERT_EQ(1u, dropped.size());
    EXPECT_EQ(f.base, dropped[0].base);
    EXPECT_GT(t.gen, gen_before)
        << "the generation did not move, so a resolve() already in flight would "
           "publish the mapping this just dropped";

    // Still mapped at this point -- releasing it is the flush's job, not the
    // invalidation's, and that separation is the reason a budget exists at all.
    t.flush_stale();
    EXPECT_EQ(0u, t.stale_bytes());
    f.released = true;
}

TEST(iotlbBudget, a_range_that_misses_every_entry_accounts_nothing_and_one_that_touches_an_end_does) {
    Iotlb t;
    const size_t LEN = 2ull << 20;
    Fake f;
    ASSERT_TRUE(f.make(LEN));
    {
        SCOPED_LOCK(t.lock);
        t.maps.push_back(f.entry());
    }

    std::vector<Iotlb::Map> dropped;
    {
        // Disjoint above the entry. The guard is `m.start > last || m.last < start`, so
        // this is the only shape that must account nothing.
        SCOPED_LOCK(t.lock);
        t.invalidate_locked(FAKE_IOVA + LEN, FAKE_IOVA + LEN + 4095, &dropped);
    }
    EXPECT_TRUE(dropped.empty());
    EXPECT_EQ(0u, t.stale_bytes());
    EXPECT_EQ(LEN, t.live_bytes());

    // Touching the last byte IS an intersection, and this is the half a containment test
    // gets wrong. Both ends matter in production for different reasons: the kernel's
    // unmap-all arrives as [0, ULLONG_MAX], which contains everything, while a driver
    // replacing one range arrives as something that merely overlaps.
    {
        SCOPED_LOCK(t.lock);
        t.invalidate_locked(FAKE_IOVA + LEN - 1, FAKE_IOVA + LEN - 1, &dropped);
    }
    ASSERT_EQ(1u, dropped.size());
    EXPECT_EQ(LEN, t.stale_bytes());
    EXPECT_EQ(0u, t.live_bytes());

    t.flush_stale();
    f.released = true;
}

// The cap itself. Two devices one byte apart, and the assertions differ between them: at
// the cap vq_tick quiesces every queue and releases the mappings, one byte below it does
// neither. That difference is the whole tooth -- turn `>=` into `>`, move the cap by one,
// or delete the quiesce call, and the at-cap half stops flushing while the under-cap half
// is unchanged, so neither mutation can hide behind the other.
//
// in_flight is held at 1 across the entry to vq_tick on purpose. The opportunistic flush
// above the budget check runs only when nothing is in flight and nothing is reading, so
// holding it at 1 forces the decision through the cap rather than through the free path
// -- which is also the only situation the cap exists for, since an idle device releases
// its mappings without being asked.
TEST(iotlbBudget, vq_tick_quiesces_at_the_cap_and_not_one_byte_below_it) {
    // --- one byte below the cap: nothing may be released ---------------------
    {
        VduseDeviceImpl d(budget_cfg("iotlb-under"), ScopeDir(SUITE_LOCKS));
        ASSERT_EQ(1u, d.vqs.size());
        Fake f;
        ASSERT_TRUE(f.make(BUDGET - 1));
        install_then_invalidate(d.iotlb, f);
        ASSERT_EQ(BUDGET - 1, d.iotlb.stale_bytes());

        d.vqs[0]->srv.in_flight.store(1);
        d.vq_tick(0);
        d.vqs[0]->srv.in_flight.store(0);

        EXPECT_EQ(BUDGET - 1, d.iotlb.stale_bytes())
            << "a device below the cap released its mappings, so the flush is not "
               "bounded by the cap at all";
        EXPECT_FALSE(d.vqs[0]->x.needs_refresh.load())
            << "quiesce_and_flush ran below the cap: re-arming every queue's refresh "
               "flag is the last thing it does and nothing else does it";
        EXPECT_FALSE(d.quiescing.load());
    }

    // --- exactly at the cap: quiesce, drain, release --------------------------
    {
        VduseDeviceImpl d(budget_cfg("iotlb-atcap"), ScopeDir(SUITE_LOCKS));
        ASSERT_EQ(1u, d.vqs.size());
        Fake f;
        ASSERT_TRUE(f.make(BUDGET));
        install_then_invalidate(d.iotlb, f);
        ASSERT_EQ(BUDGET, d.iotlb.stale_bytes());

        d.vqs[0]->srv.in_flight.store(1);
        // The quiesce waits for in_flight to fall, bounded by its own deadline, so
        // something has to drop it -- otherwise this case would assert on the "gave up,
        // still holding" branch, which is a legitimate outcome and not the one under
        // test. Joined rather than left running: the coroutine writes into `d`, and `d`
        // dies at the end of this block.
        //
        // The join is AFTER vq_tick and not before it, which is the whole ordering:
        // joining first would let in_flight reach 0 while nothing is looking, and vq_tick
        // would then take the opportunistic flush above the budget check and release the
        // same bytes without ever consulting the cap. The test would still pass and would
        // have measured nothing.
        struct Arg { VduseDeviceImpl* d; } arg{&d};
        auto* th = photon::thread_create([](void* a) -> void* {
            photon::thread_usleep(20 * 1000);
            static_cast<Arg*>(a)->d->vqs[0]->srv.in_flight.store(0);
            return nullptr;
        }, &arg);
        ASSERT_NE(nullptr, th);
        auto* jh = photon::thread_enable_join(th);

        d.vq_tick(0);
        photon::thread_join(jh);

        // Two independent witnesses that the cap fired rather than the free path: the
        // bytes are gone, and the queue was left needing a re-resolve. The second is what
        // separates the two flushes -- the opportunistic one above the budget check
        // releases the same bytes and re-arms nothing.
        EXPECT_EQ(0u, d.iotlb.stale_bytes())
            << "the cap was reached and the mappings were held anyway";
        EXPECT_TRUE(d.vqs[0]->x.needs_refresh.load())
            << "the mappings went but no queue was retired, so this was the "
               "opportunistic flush and the cap was never consulted";
        EXPECT_FALSE(d.quiescing.load()) << "the test-and-set was not released";
        f.released = true;   // flush_stale munmapped it from inside the quiesce
    }
}

// ---------------------------------------------------------------------------
// The reclamation GATE's placement, driven in-process.
//
// Not the budget: the threshold cases above hold in_flight at 1 to force the decision
// through the cap, and the cap is a byte count. This one is about WHERE the
// eligibility test runs, which the cap has no bearing on -- the ordinary
// opportunistic flush reaches it on every tick of a device that is anywhere below the
// budget.
//
// The interleaving is the reviewer's, and it needs three vcpus in production but only
// two coroutines here, because what makes it go is the ORDER of the lock acquisitions
// rather than the threads: queue 1's tick decides the flush is safe, parks waiting for
// the cache lock, and only then does queue 0 admit a reader and take the invalidation
// that retires it. A gate evaluated before the lock is a decision about a state the
// munmap does not see.
//
// Scope, so this case is not read as claiming more than it shows: in production the
// flusher and the reader have to be on different OS threads -- a pool with at least two
// serving vcpus and at least two queues. On one vcpu the interleaving is reachable only
// when iotlb.lock happens to be contended, since photon::mutex::lock is a non-yielding
// CAS on the fast path. This case supplies the contention by hand, which is the honest
// in-process equivalent and the reason it can run on CI at all.
// ---------------------------------------------------------------------------

// The whole of the interleaving after the helper has the lock: admit a reader on queue
// 0, then invalidate and retire it as ONE locked step, exactly as the
// VDUSE_UPDATE_IOTLB handler does. Retire preserves the reading bit -- that is the
// documented behaviour the gate depends on -- so a flush that re-checks under the lock
// sees the reader, and one that checked before taking it does not.
struct ReclaimArg {
    VduseDeviceImpl* d = nullptr;
    uint64_t iova = 0;
    uint64_t len = 0;
    // Reported back rather than asserted in here: this is a coroutine entry returning
    // void*, so a gtest ASSERT would not compile in it, and a reader that was NOT
    // admitted would make the case pass without measuring anything.
    bool admitted = false;
    photon::semaphore locked{0};   // NSDMI, not {}: semaphore's ctor is explicit
};

void* reclaim_racer(void* a) {
    auto* arg = (ReclaimArg*)a;
    auto* d = arg->d;
    auto* q0 = d->vqs[0];
    SCOPED_LOCK(d->iotlb.lock);
    arg->locked.signal(1);
    // Hands the vcpu to the case body, which is what lets queue 1's tick evaluate its
    // gate and park in the flush before the reader below exists. Without this yield the
    // helper would finish first, the gate would see the reader, and the case would pass
    // against the unfixed code having measured nothing.
    photon::thread_usleep(20 * 1000);
    arg->admitted = q0->x.begin_reading();
    std::vector<Iotlb::Map> dropped;
    d->iotlb.invalidate_locked(arg->iova, arg->iova + arg->len - 1, &dropped);
    for (uint32_t i = 0; i < d->nqueues; i++) {
        bool covered = false;
        for (auto& m : dropped)
            if (d->vqs[i]->x.rings_in(m.start, m.last)) {
                covered = true;
                break;
            }
        if (!covered)
            continue;
        d->vqs[i]->x.retire();
        d->vqs[i]->x.needs_refresh.store(true, std::memory_order_relaxed);
    }
    return nullptr;
}

TEST(iotlbReclaim, a_reader_admitted_after_the_gate_is_still_seen_by_the_flush) {
    const size_t LEN = 2ull << 20;
    BlkConfig cfg = budget_cfg("iotlb-reclaim");
    cfg.queues = 2;
    VduseDeviceImpl d(cfg, ScopeDir(SUITE_LOCKS));
    ASSERT_EQ(2u, d.vqs.size());

    Fake f;
    ASSERT_TRUE(f.make(LEN));
    {
        SCOPED_LOCK(d.iotlb.lock);
        d.iotlb.maps.push_back(f.entry());
    }
    ASSERT_EQ(LEN, d.iotlb.live_bytes());
    ASSERT_EQ(0u, d.iotlb.stale_bytes());

    // Queue 0 is the reader: published, with its avail ring recorded as the range the
    // fabricated mapping covers, so the invalidation below retires it by intersection
    // the way the handler does. Queue 1 is the flusher and records nothing.
    auto* q0 = d.vqs[0];
    q0->x.record_ring(1, FAKE_IOVA, LEN);
    ASSERT_TRUE(q0->x.publish_ready(q0->x.gen()));

    ReclaimArg arg{&d, FAKE_IOVA, LEN};
    auto* th = photon::thread_create(&reclaim_racer, &arg);
    ASSERT_NE(nullptr, th);
    auto* jh = photon::thread_enable_join(th);
    arg.locked.wait(1);   // the helper holds the cache lock from here on

    // Passes the gate (nothing is in flight, nothing is reading YET) and parks in the
    // flush, because the helper has the lock. The fixed code has not decided anything
    // at this point; the unfixed code has already decided and is about to act on it.
    d.vq_tick(1);
    photon::thread_join(jh);

    ASSERT_TRUE(arg.admitted)
        << "queue 0 was not admitted, so nothing was holding the mapping and the "
           "assertion below would have passed without measuring the gate";
    ASSERT_EQ(LEN, d.iotlb.stale_bytes())
        << "the flush released a mapping a reader admitted after the gate was "
           "evaluated was still holding, so the eligibility test is not running "
           "inside the lock the munmap runs under";
    // Only reached once the bytes are still accounted, and that ordering is what keeps
    // a red run a failure rather than a crash: on the unfixed code these pages are
    // munmapped by now, so dereferencing them would take the whole binary down and
    // every case after this one with it.
    EXPECT_EQ(0, (int)((vring_avail*)f.base)->flags)
        << "the avail ring the reader was admitted to is no longer mapped";
    EXPECT_FALSE(d.quiescing.load());
    EXPECT_TRUE(q0->x.needs_refresh.load())
        << "the invalidation did not re-arm the queue it retired";

    // Control, and the half that makes the assertion above mean something: with the
    // reader gone the identical tick DOES release the mapping, so what the first half
    // witnessed was the gate and not a flush that stopped working. A mutation that
    // deletes the release, or makes the predicate answer false unconditionally, is
    // killed here and not there.
    q0->x.end_reading();
    d.vq_tick(1);
    EXPECT_EQ(0u, d.iotlb.stale_bytes())
        << "nothing was holding a reference and the mappings were retained anyway";
    f.released = true;   // the flush above munmapped it
}

}  // namespace

}  // namespace blk
}  // namespace photon

int main(int argc, char** argv) {
    // The rescue sentinel is this same binary re-executed with the consumer sentinel in
    // argv[1] and CONS_MODE_SUITE in argv[2], so its body has to be installed before the
    // dispatch below -- and before photon::init() and InitGoogleTest(), which the
    // dispatch itself has to precede.
    photon::blk::install_vduse_sentinel();
    // A consumer child is this binary re-executed with a sentinel in argv[1]:
    // dispatch it before photon::init() and before gtest sees that argument.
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
