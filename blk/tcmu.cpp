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

// TCMU transport (LIO target_core_user backstore). Exports a photon IFile as a
// kernel SCSI disk: start() creates the configfs backstore, enables it (the
// kernel registers a /dev/uioN command ring), mmaps and serves that ring with a
// photon coroutine per SCSI command, then attaches a tcm_loop LUN so a local
// /dev/sdX appears. detach() stops serving but keeps the registration + LUN so a
// later start() (possibly another process) takes over and harvests the backlog;
// shutdown() also removes the LUN and the registration.
//
// Self-contained: the kernel UAPI <linux/target_core_user.h> is C++-hostile
// (tcmu_hdr_get_op() does an invalid enum conversion and <linux/uio.h> clashes
// with glibc's struct iovec), so the ring ABI is hand-defined below and verified
// byte-identical to the kernel struct (sizeof/offsetof cross-checked). No
// libtcmu, no libnl3. Only the SCSI opcodes a Linux tcm_loop initiator sends are
// emulated. Serving runs on one vcpu -- the caller's, or a pool vcpu when
// BlkConfig::pool is set -- and teardown runs on that same vcpu (see
// run_serve_stop), so the bookkeeping needs no cross-vcpu locking.

#include "blk.h"
#include "utils.h"

#include <photon/photon.h>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/estring.h>
#include <photon/common/iovector.h>
#include <photon/common/string_view.h>
#include <photon/common/utility.h>
#include <photon/io/fd-events.h>
#include <photon/thread/thread.h>
#include <photon/thread/thread11.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <limits.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace photon {
namespace blk {

// ----------------------------------------------------------------------------
// TCMU ring ABI (kernel <linux/target_core_user.h>, mailbox version 2),
// hand-defined: that header is a C header whose inline tcmu_hdr_get_op()
// converts an integer to an enum, which C++ rejects outright. Only the mailbox
// and the entry header are packed, as in the kernel; req/rsp/entry use NATURAL
// alignment, which is what places cdb_off at entry offset 24 and the iov array
// at 48 -- the static_asserts below pin every offset. glibc's struct iovec
// {void*,size_t} is layout-identical to the kernel's, so req's iov array feeds
// IFile::preadv/pwritev directly.
// ----------------------------------------------------------------------------

static constexpr uint16_t TCMU_MAILBOX_VERSION = 2;
static constexpr uint32_t TCMU_SENSE_BUFFERSIZE = 96;
static constexpr uint32_t TCMU_OP_MASK = 0x7;
enum : uint32_t { TCMU_OP_PAD = 0, TCMU_OP_CMD = 1, TCMU_OP_TMR = 2 };

struct tcmu_mailbox {
    uint16_t version;
    uint16_t flags;
    uint32_t cmdr_off;
    uint32_t cmdr_size;
    uint32_t cmd_head;
    uint32_t cmd_tail __attribute__((__aligned__(64)));  // own cacheline
} __attribute__((packed));
static_assert(sizeof(tcmu_mailbox) == 128, "tcmu mailbox layout");
static_assert(offsetof(tcmu_mailbox, cmd_tail) == 64, "tcmu cmd_tail offset");

// The two cursors are shared with the kernel and each has exactly one writer:
// cmd_head is published by the kernel with smp_store_release (its UPDATE_HEAD),
// cmd_tail by us. Pair them. A plain load of cmd_head can be reordered before
// the loads of the entry it announces -- the entry address comes from our own
// parse cursor, so there is no address dependency to stop it -- which is what
// broke tcmu-runner on aarch64 (issue #688: "cmd_id N not found, ring is
// broken" under fio QD=128); its libtcmu now uses this same acquire load. Our
// release on cmd_tail publishes the rsp fields written into the same shared
// entry just before it. The other mailbox fields are written once by the kernel
// before the device is exposed, so plain reads after mmap() need no ordering.
static inline uint32_t mb_head(tcmu_mailbox* mb) {
    return __atomic_load_n(&mb->cmd_head, __ATOMIC_ACQUIRE);
}
static inline uint32_t mb_tail(tcmu_mailbox* mb) {
    return __atomic_load_n(&mb->cmd_tail, __ATOMIC_ACQUIRE);
}
static inline void mb_set_tail(tcmu_mailbox* mb, uint32_t tail) {
    __atomic_store_n(&mb->cmd_tail, tail, __ATOMIC_RELEASE);
}

struct tcmu_cmd_entry_hdr {
    uint32_t len_op;     // low 3 bits = opcode, rest = entry length (8-aligned)
    uint16_t cmd_id;
    uint8_t  kflags;
    uint8_t  uflags;
} __attribute__((packed));
static_assert(sizeof(tcmu_cmd_entry_hdr) == 8, "tcmu entry header layout");

// OURS, not the kernel's. The uapi defines TCMU_UFLAG_UNKNOWN_OP (0x1),
// TCMU_UFLAG_READ_LEN (0x2) and TCMU_UFLAG_KEEP_BUF (0x4), and target_core_user.c
// only ever tests those three by name -- it never validates uflags, so a bit it does
// not know is inert to it. There is no reserved-bit convention in the header either,
// so claiming one is this file's decision alone; 0x80 rather than 0x08 because the
// kernel assigns ascending, which makes the low free bits the ones a future release
// is likelier to take.
//
// What it is for: req and rsp share a union, so an entry that has been answered is
// indistinguishable from one that has not -- except through this bit, which lives in
// the header, outside the union. Without it a successor daemon that resumes from
// cmd_tail re-dispatches an entry its predecessor already answered, reading iov_cnt
// out of {scsi_status, padding} and cdb_off out of sense_buffer[8..15]; that address
// is gigabytes outside the mapping, so it faults, and because the tail can never pass
// the entry it faults on again, every restart re-poisons the same slot. Only the
// operator writing configfs `reset_ring` gets out of that.
//
// Set BEFORE the response bytes are written, not after. Neither ordering is atomic
// against a crash, and the two windows are not equally bad: dying after the response
// but before the mark leaves the successor re-dispatching, which is the fault loop
// above; dying after the mark but before the response leaves it retiring an entry
// whose status byte may be stale, which costs one command a wrong status and still
// drains the ring. Advancing the tail is also safe whether or not the kernel had
// already expired the command -- expiry (tcmu_check_expired_ring_cmd) sets
// TCMU_CMD_BIT_EXPIRED but does not xa_erase, so the lookup in tcmu_handle_completions
// still finds it, and tcmu_handle_completion treats an expired cmd as "reclaim the
// data area and free it" rather than as a broken ring.
static constexpr uint8_t TCMU_UFLAG_RESPONDED = 0x80;

struct tcmu_cmd_req {    // natural alignment: cdb_off lands at req offset 16
    uint32_t iov_cnt;
    uint32_t iov_bidi_cnt;
    uint32_t iov_dif_cnt;
    uint64_t cdb_off;    // offset into the mmap of the CDB
    uint64_t __pad1;
    uint64_t __pad2;
    // the iov array of the request that follows inside the SAME ring entry;
    // iov_base holds an OFFSET into the mmap, not a pointer. The kernel uapi
    // spells it __DECLARE_FLEX_ARRAY(struct iovec, iov), which expands to
    // exactly this zero-size array under __cplusplus.
    struct iovec iov[0];
};
static_assert(sizeof(tcmu_cmd_req) == 40, "tcmu req layout");   // iov[0] adds nothing

struct tcmu_cmd_rsp {
    uint8_t  scsi_status;
    uint8_t  __pad1;
    uint16_t __pad2;
    uint32_t read_len;
    char     sense_buffer[TCMU_SENSE_BUFFERSIZE];
};
static_assert(sizeof(tcmu_cmd_rsp) == 104, "tcmu rsp layout");

// Not packed, unlike the kernel's: packing is layout-neutral here (hdr is 8 and
// the union is 104 with 8-byte alignment, so sizeof is 112 either way, pinned
// below), and leaving it off is what lets `e->req.iov` compile -- taking the
// address of a member of a packed struct trips -Waddress-of-packed-member, which
// is -Werror here. Safe because ring entries are 8-aligned by construction
// (cmdr_off is 128 and hdr.len is 8-aligned).
struct tcmu_cmd_entry {
    tcmu_cmd_entry_hdr hdr;
    union {
        tcmu_cmd_req req;
        tcmu_cmd_rsp rsp;
    };
};
static_assert(sizeof(tcmu_cmd_entry) == 112, "tcmu entry layout");
static_assert(offsetof(tcmu_cmd_entry, req) == 8, "tcmu req offset");
static_assert(offsetof(tcmu_cmd_entry, req.cdb_off) == 24, "tcmu cdb_off offset");
static_assert(offsetof(tcmu_cmd_entry, rsp.scsi_status) == 8, "tcmu status offset");
static_assert(offsetof(tcmu_cmd_entry, rsp.sense_buffer) == 16, "tcmu sense offset");
// the iov array sits right after req's fixed part, INSIDE hdr.len (48 + 16*n)
static_assert(offsetof(tcmu_cmd_entry, req) + sizeof(tcmu_cmd_req) == 48, "tcmu iov offset");

static inline struct iovec* tcmu_entry_iov(tcmu_cmd_entry* e) {
    return e->req.iov;
}

// ----------------------------------------------------------------------------
// SCSI constants (SAM status, sense keys, ASC/ASCQ, opcodes)
//
// Hand-defined and NOT cross-checkable the way the ring ABI above is. The only
// exported candidate, <scsi/scsi.h>, is SCSI-2 era: it has none of the SBC-3
// opcodes used below (READ_16 / WRITE_16 / UNMAP / REPORT_LUNS /
// SERVICE_ACTION_IN), and its CHECK_CONDITION is 0x01 where SAM says 0x02
// (0x01 is RECOVERED_ERROR). The kernel's correct SAM_STAT_* live in
// <scsi/scsi_proto.h>, which is not exported to /usr/include. So these are
// checked empirically instead -- the unknown_opcode case in test-tcmu.cpp puts
// SAM_CHECK_CONDITION and our own sense bytes through the real kernel and LIO
// and asserts what comes back on the wire. SAM_TASK_SET_FULL has no such witness:
// the only path that emits it is a failed coroutine creation, which no test can
// currently provoke, so its value rests on SAM-5 alone.
// ----------------------------------------------------------------------------

static constexpr uint8_t SAM_GOOD            = 0x00;
static constexpr uint8_t SAM_CHECK_CONDITION = 0x02;
static constexpr uint8_t SAM_TASK_SET_FULL   = 0x28;

static constexpr uint8_t SK_NO_SENSE        = 0x0;
static constexpr uint8_t SK_MEDIUM_ERROR    = 0x3;
static constexpr uint8_t SK_ILLEGAL_REQUEST = 0x5;
static constexpr uint8_t SK_UNIT_ATTENTION  = 0x6;
static constexpr uint8_t SK_DATA_PROTECT    = 0x7;
static constexpr uint8_t SK_ABORTED_COMMAND = 0xb;

static constexpr uint8_t ASC_INVALID_OPCODE   = 0x20;
static constexpr uint8_t ASC_INVALID_FIELD    = 0x24;
static constexpr uint8_t ASC_INVALID_PARAM    = 0x26;   // invalid field in parameter list
static constexpr uint8_t ASC_PARAM_LEN_ERROR  = 0x1a;   // parameter list length error
static constexpr uint8_t ASC_LBA_OUT_OF_RANGE = 0x21;
static constexpr uint8_t ASC_WRITE_PROTECTED  = 0x27;
static constexpr uint8_t ASC_CAPACITY_CHANGED = 0x2a;   // ASCQ 09: capacity data has changed
static constexpr uint8_t ASC_READ_ERROR       = 0x11;
static constexpr uint8_t ASC_WRITE_ERROR      = 0x0c;
static constexpr uint8_t ASC_INTERNAL_ERROR   = 0x44;   // internal target error

static constexpr uint8_t OPC_TEST_UNIT_READY       = 0x00;
static constexpr uint8_t OPC_REQUEST_SENSE         = 0x03;
static constexpr uint8_t OPC_READ_6                = 0x08;
static constexpr uint8_t OPC_WRITE_6               = 0x0a;
static constexpr uint8_t OPC_INQUIRY               = 0x12;
static constexpr uint8_t OPC_MODE_SELECT_6         = 0x15;
static constexpr uint8_t OPC_MODE_SENSE_6          = 0x1a;
static constexpr uint8_t OPC_START_STOP_UNIT       = 0x1b;
static constexpr uint8_t OPC_PREVENT_ALLOW_REMOVAL = 0x1e;
static constexpr uint8_t OPC_READ_CAPACITY_10      = 0x25;
static constexpr uint8_t OPC_READ_10               = 0x28;
static constexpr uint8_t OPC_WRITE_10              = 0x2a;
static constexpr uint8_t OPC_VERIFY                = 0x2f;
static constexpr uint8_t OPC_SYNC_CACHE_10         = 0x35;
static constexpr uint8_t OPC_WRITE_SAME_10         = 0x41;
static constexpr uint8_t OPC_UNMAP                 = 0x42;
static constexpr uint8_t OPC_MODE_SELECT_10        = 0x55;
static constexpr uint8_t OPC_MODE_SENSE_10         = 0x5a;
static constexpr uint8_t OPC_READ_16               = 0x88;
static constexpr uint8_t OPC_WRITE_16              = 0x8a;
static constexpr uint8_t OPC_VERIFY_16             = 0x8f;
static constexpr uint8_t OPC_SYNC_CACHE_16         = 0x91;
static constexpr uint8_t OPC_WRITE_SAME_16         = 0x93;
static constexpr uint8_t OPC_SERVICE_ACTION_IN_16  = 0x9e;
static constexpr uint8_t OPC_REPORT_LUNS           = 0xa0;
static constexpr uint8_t OPC_READ_12               = 0xa8;
static constexpr uint8_t OPC_WRITE_12              = 0xaa;
static constexpr uint8_t SAI_READ_CAPACITY_16      = 0x10;

static constexpr uint32_t DEFAULT_QUEUE_DEPTH = 64;

// The UNMAP and WRITE SAME limits this device advertises in VPD 0xB0. Both the
// advertisement (build_vpd_b0) and the enforcement (emul_unmap, emul_write_same)
// read these, because a device that accepts more than it advertised has told the
// initiator something false, and the two numbers drifting apart is exactly the
// kind of disagreement nothing else would catch.
static constexpr uint32_t MAX_UNMAP_LBA_COUNT   = 0x100000;
static constexpr uint32_t MAX_UNMAP_DESC_COUNT  = 32;
static constexpr uint32_t MAX_WRITE_SAME_BLOCKS = 0x100000;

// tcmu genetlink ABI names (uapi <linux/target_core_user.h>; stable literals,
// hand-defined because that header is C++-hostile -- same reason as the ring).
// The family and multicast-group names are not in that header at all, and are
// resolved against the real kernel on every suite run instead.
static const char TCMU_GENL_FAMILY[] = "TCM-USER";
static const char TCMU_MCGRP_CONFIG[] = "config";
enum : uint8_t {
    TCMU_CMD_ADDED_DEVICE          = 1,
    TCMU_CMD_REMOVED_DEVICE        = 2,
    TCMU_CMD_RECONFIG_DEVICE       = 3,
    TCMU_CMD_ADDED_DEVICE_DONE     = 4,
    TCMU_CMD_REMOVED_DEVICE_DONE   = 5,
    TCMU_CMD_RECONFIG_DEVICE_DONE  = 6,
    TCMU_CMD_SET_FEATURES          = 7,
};
enum : uint16_t {
    TCMU_ATTR_DEVICE               = 1,
    TCMU_ATTR_MINOR                = 2,
    TCMU_ATTR_DEV_CFG              = 4,
    TCMU_ATTR_DEV_SIZE             = 5,
    TCMU_ATTR_CMD_STATUS           = 7,
    TCMU_ATTR_DEVICE_ID            = 8,
    TCMU_ATTR_SUPP_KERN_CMD_REPLY  = 9,
};

// ----------------------------------------------------------------------------
// big-endian CDB field access (SCSI is big-endian on the wire; convert with
// the __builtin_bswap family -- little-endian hosts only, same as nbd.cpp)
// ----------------------------------------------------------------------------

static inline uint16_t cdb_be16(const uint8_t* p) { return __builtin_bswap16(*(const uint16_t*)p); }
static inline uint32_t cdb_be32(const uint8_t* p) { return __builtin_bswap32(*(const uint32_t*)p); }
static inline uint64_t cdb_be64(const uint8_t* p) { return __builtin_bswap64(*(const uint64_t*)p); }
static inline void put_be16(uint8_t* p, uint16_t v) { *(uint16_t*)p = __builtin_bswap16(v); }
static inline void put_be32(uint8_t* p, uint32_t v) { *(uint32_t*)p = __builtin_bswap32(v); }
static inline void put_be64(uint8_t* p, uint64_t v) { *(uint64_t*)p = __builtin_bswap64(v); }

// ----------------------------------------------------------------------------
// configfs / sysfs helpers
// ----------------------------------------------------------------------------

static int cfg_write(const char* path, const char* val) {
    int fd = ::open(path, O_WRONLY);
    if (fd < 0)
        LOG_ERROR_RETURN(0, -1, "failed to open configfs ` for write, ", path, ERRNO());
    size_t len = strlen(val);
    ssize_t n = ::write(fd, val, len);
    int err = errno;
    ::close(fd);
    if (n < 0)
        LOG_ERROR_RETURN(err, -1, "failed to write configfs `, ", path, ERRNO(err));
    if (n != (ssize_t)len)
        LOG_ERROR_RETURN(EIO, -1, "short write to configfs `, wrote ` of `", path, n, len);
    return 0;
}
// Best-effort configfs write for teardown paths that tolerate failure (the
// caller ignores the result), so it logs at DEBUG rather than ERROR. Used to
// disable a backstore the kernel may have already torn down; the subsequent
// rmdir is the real cleanup.
static void cfg_write_best(const char* path, const char* val) {
    int fd = ::open(path, O_WRONLY);
    if (fd < 0) return;
    size_t len = strlen(val);
    ssize_t n = ::write(fd, val, len);
    ::close(fd);
    if (n != (ssize_t)len)
        LOG_DEBUG("best-effort configfs write to ` wrote ` of ` (tolerated)", path, n, len);
}
static int cfg_write_u64(const char* path, uint64_t v) {
    char b[24];
    snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
    return cfg_write(path, b);
}

static int cfg_read_fd(int fd, const char* what, char* buf, size_t n) {
    ssize_t r = ::read(fd, buf, n - 1);
    int err = errno;
    ::close(fd);
    if (r < 0)
        LOG_ERROR_RETURN(err, -1, "failed to read `, ", what, ERRNO(err));
    if ((size_t)r >= n)
        LOG_ERROR_RETURN(ENOBUFS, -1, "no enough buffer");
    // strip a trailing newline
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) --r;
    buf[r] = '\0';
    return (int)r;
}
static int cfg_read(const char* path, char* buf, size_t n) {
    int fd = ::open(path, O_RDONLY);
    if (fd < 0)
        LOG_ERROR_RETURN(0, -1, "failed to open ` for read, ", path, ERRNO());
    return cfg_read_fd(fd, path, buf, n);
}
// The same through a directory descriptor, which is how a scan reads the entries of
// the directory it is iterating: `rel` is resolved against `dfd` and names the file
// as a literal ("attrib/dev_size"), so no path is spelled out per entry.
static int cfg_read_at(int dfd, const char* rel, char* buf, size_t n) {
    int fd = ::openat(dfd, rel, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        LOG_ERROR_RETURN(0, -1, "failed to open ` for read, ", rel, ERRNO());
    return cfg_read_fd(fd, rel, buf, n);
}
// reads an integer attribute (base auto: handles the hex map0/size and decimal attribs)
static uint64_t cfg_read_u64(const char* path, uint64_t dflt) {
    char b[64];
    if (cfg_read(path, b, sizeof(b)) < 0) return dflt;
    return strtoull(b, nullptr, 0);
}
static uint64_t cfg_read_u64_at(int dfd, const char* rel, uint64_t dflt) {
    char b[64];
    if (cfg_read_at(dfd, rel, b, sizeof(b)) < 0) return dflt;
    return strtoull(b, nullptr, 0);
}
// Only enabled registrations have usable block geometry. Never invent a
// 512-byte block when configfs failed to supply one, including during discovery.
// `dir` is the backstore's directory and `what` names the attribute in its logs.
static int cfg_read_block_size_at(int dir, const char* what, uint64_t* out) {
    char b[64];
    if (cfg_read_at(dir, what, b, sizeof(b)) < 0)
        return -1;
    char* end = nullptr;
    uint64_t block = strtoull(b, &end, 10);
    if (*end || block < 512 || block > 4096 || (block & (block - 1)))
        LOG_ERROR_RETURN(EIO, -1, "invalid hw_block_size at `: ", what, b);
    *out = block;
    return 0;
}
static int cfg_read_block_size(const char* bs_path, uint64_t* out) {
    int bd = ::open(bs_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (bd < 0)
        LOG_ERRNO_RETURN(0, -1, "failed to open the backstore directory `", bs_path);
    DEFER(::close(bd));
    return cfg_read_block_size_at(bd, "attrib/hw_block_size", out);
}
static int cfg_mkdir(const char* path) {
    if (::mkdir(path, 0755) == 0 || errno == EEXIST) return 0;
    LOG_ERRNO_RETURN(0, -1, "failed to mkdir `", path);
}
static bool path_exists(const char* path) { return ::access(path, F_OK) == 0; }

// ----------------------------------------------------------------------------
// identity helpers: a stable hash drives the SCSI device id, derived
// deterministically from cfg.info.identity so it survives restarts
// ----------------------------------------------------------------------------

static uint64_t fnv1a64(const char* s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ull; }
    return h;
}
// configfs names and the lock file allow only a conservative charset
static void sanitize(char* out, size_t cap, const char* s) {
    size_t n = 0;
    for (; n + 1 < cap && n < 64 && s[n]; n++) {
        char c = s[n];
        out[n] = (isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-') ? c : '_';
    }
    if (n == 0 && cap > 4) {   // nothing usable: fall back to a fixed name
        memcpy(out, "dev", 3);
        n = 3;
    }
    if (cap) out[n] = '\0';
}

// ----------------------------------------------------------------------------
// TcmuUio: owns the /dev/uioN fd, the mmap, the mailbox, the command-ring
// cursors and the completion bitmap. No SCSI knowledge -- pure ring mechanics.
// ----------------------------------------------------------------------------

struct TcmuUio {
    int fd = -1;
    void* map = nullptr;          // mmap base == mailbox base
    size_t map_size = 0;
    tcmu_mailbox* mb = nullptr;
    char* ring = nullptr;         // map + cmdr_off
    uint32_t cmdr_size = 0;
    uint32_t parse_pos = 0;       // pump's dispatch cursor (runs ahead of cmd_tail)
    uint8_t* done = nullptr;      // per-8-byte-slot completion bitmap, cmdr_size/8

    ~TcmuUio() { close(); }

    // find the /dev/uioN whose sysfs name correlates to backstore <bs_name>
    // under hba number <hbanum>. The uio name is "tcm-user/<hbanum>/<bs>/<cfg>".
    static int find(const char* hbanum, const char* bs_name, char* node, size_t n) {
        DIR* d = opendir("/sys/class/uio");
        if (!d)
            LOG_ERRNO_RETURN(0, -1, "failed to open /sys/class/uio");
        DEFER(closedir(d));
        struct dirent* e;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, "uio", 3) != 0) continue;
            // read through the descriptor opendir() holds, so an entry's name is
            // the only thing spelled out per entry
            char rel[sizeof(e->d_name) + 8], buf[512];
            snprintf(rel, sizeof(rel), "%s/name", e->d_name);
            if (cfg_read_at(dirfd(d), rel, buf, sizeof(buf)) < 0) continue;
            // buf = "tcm-user/<hbanum>/<bs_name>/<dev_config...>"; only the
            // first three fields matter (dev_config may itself contain '/').
            // `fields` must be named: the iterator points back into it
            auto fields = estring_view(buf).split("/");
            auto it = fields.begin(), end = fields.end();
            if (it == end || *it != "tcm-user") continue;
            if (++it == end || *it != hbanum) continue;
            if (++it == end || *it != bs_name) continue;
            // a /sys/class/uio entry is "uio" plus a minor number, so this never
            // truncates into our caller's node buffer; the precision just tells
            // the compiler so (dirent declares d_name as char[256])
            snprintf(node, n, "/dev/%.*s", (int)n - 6, e->d_name);
            return 0;
        }
        LOG_ERROR_RETURN(ENOENT, -1, "no uio device for tcmu backstore ` (hba `)", bs_name, hbanum);
    }

    int open(const char* devnode) {
        char sp[256];
        const char* uioname = devnode + 5;  // skip "/dev/"
        // the two map0 attributes share the directory path; write the prefix
        // once, then swap only the leaf
        int plen = snprintf(sp, sizeof(sp), "/sys/class/uio/%s/maps/map0/size", uioname);
        if (plen < 0 || (size_t)plen + 2 >= sizeof(sp))
            LOG_ERROR_RETURN(EINVAL, -1, "name too long");
        uint64_t sz = cfg_read_u64(sp, 0);
        strcpy(sp + plen - 4, "offset");    // trailing "size" --> "offset"
        uint64_t off = cfg_read_u64(sp, 0);
        if (!sz)
            LOG_ERROR_RETURN(EINVAL, -1, "uio map0 size is zero for ", devnode);

        fd = ::open(devnode, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            LOG_ERRNO_RETURN(0, -1, "failed to open ", devnode);
        map = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
        if (map == MAP_FAILED) {
            map = nullptr;
            LOG_ERRNO_RETURN(0, -1, "failed to mmap uio ", devnode);
        }
        map_size = sz;
        mb = (tcmu_mailbox*)map;
        // Version 2 is what every kernel we target publishes: upstream since v4.1,
        // and RHEL/CentOS 7.3+ ship it too (with CAP_OOOC). The ABI-v1 mailbox of
        // upstream v4.0 lays its fields out differently, so this is what turns an
        // unsupported kernel into EINVAL instead of a wild cmdr_off.
        if (mb->version != TCMU_MAILBOX_VERSION)
            LOG_ERROR_RETURN(EINVAL, -1, "tcmu mailbox version `, expected `",
                             (int)mb->version, (int)TCMU_MAILBOX_VERSION);
        cmdr_size = mb->cmdr_size;
        if (!cmdr_size || (uint64_t)mb->cmdr_off + cmdr_size > sz)
            LOG_ERROR_RETURN(EINVAL, -1, "tcmu cmd ring out of range, ", VALUE(cmdr_size));
        ring = (char*)map + mb->cmdr_off;
        done = (uint8_t*)calloc(cmdr_size / 8, 1);
        if (!done)
            LOG_ERROR_RETURN(ENOMEM, -1, "failed to allocate tcmu completion bitmap");
        // resume from the kernel's consumer position: on a fresh device this is
        // 0; on attach it harvests the backlog a previous process left behind
        parse_pos = mb_tail(mb);
        uint32_t h = mb_head(mb), t = parse_pos;   // locals: VALUE() cannot bind a packed field
        LOG_INFO("tcmu ring resume point: ", VALUE(h), VALUE(t));
        return 0;
    }

    void close() {
        if (done) { free(done); done = nullptr; }
        if (map) { ::munmap(map, map_size); map = nullptr; mb = nullptr; ring = nullptr; }
        if (fd >= 0) { ::close(fd); fd = -1; }
        cmdr_size = 0;
        parse_pos = 0;
    }

    bool has_work() { return parse_pos != mb_head(mb); }

    // clear the uio interrupt (non-blocking; EAGAIN when none is pending)
    void clear_interrupt() {
        int32_t b;
        ssize_t r = ::read(fd, &b, sizeof(b));
        (void)r;
    }
    // notify the kernel that cmd_tail advanced (process completions)
    void ring_doorbell() {
        int32_t b = 0;
        ssize_t r = ::write(fd, &b, sizeof(b));
        (void)r;
    }

    // advance cmd_tail over the contiguous run of completed entries in
    // [cmd_tail, parse_pos). The kernel only ever sees in-order completions, so
    // out-of-order coroutine completion needs no CAP_OOOC. Returns true if moved.
    bool advance_tail() {
        bool moved = false;
        // we are cmd_tail's only writer, so track it locally and publish each
        // step with a release store: the rsp fields of that entry must reach the
        // kernel before the cursor that exposes them
        uint32_t tail = mb_tail(mb);
        while (tail != parse_pos && done[tail >> 3]) {
            auto ent = (tcmu_cmd_entry*)(ring + tail);
            uint32_t len = ent->hdr.len_op & ~TCMU_OP_MASK;
            if (len == 0) {
                LOG_ERROR("corrupt tcmu entry length 0 at offset `", tail);
                break;
            }
            done[tail >> 3] = false;  // reset for the next ring cycle
            tail = (tail + len) % cmdr_size;
            mb_set_tail(mb, tail);
            moved = true;
        }
        return moved;
    }
};

// ----------------------------------------------------------------------------
// TcmuServer: serves one device's ring. Owns the backend geometry, the pump
// and the SCSI emulation. Coroutine-per-command via plain thread_create;
// dispatch depth is bounded by a counting semaphore (queue_depth).
// ----------------------------------------------------------------------------

struct TcmuServer {
    TcmuUio uio;
    fs::IFile* backend = nullptr;
    char identity[256] = {};    // capped well below this at registration time
    std::atomic<uint64_t> num_lbas{0};   // atomics: resize() can run on another
    std::atomic<uint64_t> dev_size{0};   // thread while the pump serves (pool vcpu)
    uint64_t features = 0;      // FEATURE_* the device advertises (gates LBPME/VPD 0xB0)
    uint64_t spin_us = 0;
    photon::thread* pump_th = nullptr;
    // The coroutine that will run serve_stop for this device. serve_start creates it on
    // the vcpu the pump lands on and it parks on stop_go for the life of the device, so
    // stopping needs no allocation and no migration -- the two things a stop-time hop
    // needed, and the two things that could be refused. Null means serve_owner never
    // created it, and since serve_owner creates it BEFORE the pump, that means there is
    // no pump either: the invariant run_serve_stop's in-place branch rests on.
    photon::thread* stop_th = nullptr;
    // Released by run_serve_stop to let stop_th run. Signalling a semaphore is safe
    // across vcpus, which is why the caller may be anywhere; what must not cross is the
    // stop itself, and that stays on the serving vcpu with stop_th.
    photon::semaphore stop_go{0};   // NSDMI, not {}: semaphore's ctor is explicit
    // One slot per in-flight command. photon::semaphore has no reset, but every
    // serve_stop() drains it back to full (each handle_cmd returns its token in
    // a DEFER, and serve_stop waits for in_flight == 0), so it is seeded once at the
    // first start and reused across restarts -- the nbd.cpp idiom. Handlers
    // signal on completion (one vcpu: drain_ring creates every handle_cmd on the
    // pump's vcpu and it inherits it, so the in_flight-- and the signal execute
    // without an intervening schedule point).
    photon::semaphore slots;
    uint32_t block_size = 512;
    uint32_t in_flight = 0;
    // stack for the per-command coroutines: the device copies BlkConfig::stack_size
    // into this before start(), which keeps it out of the start()/serve_start()
    // parameter chain
    uint32_t stack_size = DEFAULT_STACK_SIZE;
    uint32_t pending_wakeups = 0;   // doorbell coalescing counter
    // Which stop run_serve_stop's caller asked for, handed to stop_th (above). Atomic
    // because the two sides are on different vcpus -- the caller writes it and stop_th
    // reads it -- and the semaphore in between should not have to be argued into also
    // publishing a plain bool.
    std::atomic<bool> stop_flush{false};
    std::atomic<bool> pending_capacity_ua{false};   // one-shot UNIT ATTENTION after resize
    bool read_only = false;
    bool stopping = false;
    // Make an ordinary write durable before its GOOD, because the device told the
    // initiator there is no volatile cache to flush. Derived in start() as
    // `!(features & FEATURE_FLUSH)`: with FEATURE_FLUSH the caching page reports
    // WCE=1 and emul_sync/emul_write's FUA path are how durability is asked for, so
    // syncing every write would be a needless syscall per write; without it WCE is 0,
    // and sd_set_flush_flag() then clears BLK_FEAT_WRITE_CACHE *and* BLK_FEAT_FUA
    // together, so a Linux initiator sends neither SYNCHRONIZE CACHE nor FUA and has
    // no way to ask. Same field name, same default and same reasoning as the shared
    // virtio engine's write_through (utils.h), which nbd and ublk also follow.
    bool write_through = true;

    struct CmdArg { TcmuServer* srv; tcmu_cmd_entry* ent; };
    static void* trampoline(void* a) {
        auto arg = (CmdArg*)a;
        arg->srv->handle_cmd(arg->ent);
        delete arg;
        return nullptr;
    }

    ~TcmuServer() {
        // Cannot fail, and that is what makes the two destructions that follow safe:
        // run_serve_stop joins the coroutine that ran serve_stop, and serve_stop joins
        // the pump and waits out in_flight before it closes the uio. So nothing is left
        // that reads the ring ~TcmuUio is about to unmap, or the backend this server's
        // owner is about to delete.
        run_serve_stop(false);
    }

    // `stack` lands in the stack_size member rather than being threaded through
    // serve_start() as well; it has no default so that every caller has to say
    // what the per-command coroutines get.
    int start(const char* devnode, uint32_t queue_depth, photon::WorkPool* pool, uint32_t stack) {
        stack_size = stack;
        if (check_pool_engines(pool) < 0)
            return -1;
        return serve_start(devnode, queue_depth, pool);
    }

    // open the uio, seed the dispatch-depth semaphore, then spawn the pump and the
    // stopper -- and, if a pool was given, move the coroutine that spawns them into it
    int serve_start(const char* devnode, uint32_t queue_depth, photon::WorkPool* pool) {
        if (uio.open(devnode) < 0)
            return -1;
        if (slots.count() == 0)   // seed once; a restart finds it drained full
            slots.signal(queue_depth ? queue_depth : DEFAULT_QUEUE_DEPTH);
        stopping = false;
        in_flight = 0;
        pending_wakeups = 0;
        // tcmu has one ring per device, so this is ONE migration and not one per queue,
        // and it costs nothing when pool is null. It migrates an owner coroutine rather
        // than the pump, and that is what lands the pump and the stopper on one vcpu
        // without a second migration: thread_create leaves a coroutine on the vcpu that
        // called it, so both of the ones serve_owner creates inherit its landing vcpu.
        // Migrating them separately would not do -- migrate_to_pool draws the pool's
        // cursor once per call, so a pool with more than one vcpu would put them on two --
        // and aiming a second hop at the first one's landing vcpu is a second thing that
        // can be refused.
        OwnerArg oa{this};
        auto th = photon::thread_create(&TcmuServer::serve_owner, &oa);
        if (!th) {
            uio.close();
            LOG_ERROR_RETURN(ENOMEM, -1, "tcmu: cannot create the serving coroutine");
        }
        // enable_join BEFORE the migration: it writes a flag in the owner's own thread
        // struct, and once migrated that thread is running on another OS thread, so
        // writing it afterwards races the scheduler that owns it. thread_migrate still
        // applies -- it needs a READY thread on this vcpu, which thread_create just left,
        // and enable_join changes neither property.
        photon::thread_enable_join(th);
        migrate_to_pool(pool, th);
        oa.done.wait(1);
        photon::thread_join((photon::join_handle*)th);
        if (oa.err) {
            // Reaps whichever of the two the owner did create and closes the uio. It
            // cannot fail -- see run_serve_stop -- which is what makes this the whole
            // rollback rather than the first half of one.
            run_serve_stop(false);
            LOG_ERROR_RETURN(oa.err, -1, "tcmu: cannot start serving");
        }
        return 0;
    }

    struct OwnerArg {
        TcmuServer* s;
        photon::semaphore done{0};   // NSDMI, not {}: semaphore's ctor is explicit
        int err = 0;
    };

    // Runs on the vcpu migrate_to_pool landed it on, and creates the two coroutines that
    // have to share it. The stopper goes FIRST so that the two ways this can fail leave
    // exactly the two states run_serve_stop tells apart: a refused stopper create leaves
    // nothing running at all, and a refused pump create leaves a parked stopper that
    // run_serve_stop can wake to close the uio.
    static void* serve_owner(void* a) {
        auto* oa = (OwnerArg*)a;
        auto* s = oa->s;
        s->stop_th = photon::thread_create(&TcmuServer::serve_stop_thunk, s);
        if (!s->stop_th) {
            oa->err = ENOMEM;
        } else {
            photon::thread_enable_join(s->stop_th);
            s->pump_th = photon::thread_create11(&TcmuServer::pump, s);
            if (!s->pump_th)
                oa->err = errno ? errno : EIO;
            else
                photon::thread_enable_join(s->pump_th);
        }
        oa->done.signal(1);
        return nullptr;   // the owner leaves; the pump and the stopper it created stay
    }

    // flush=true: consume the un-dispatched ring backlog before stopping (an
    // orderly handover); either way the already-dispatched commands are drained,
    // since their coroutines write into the mmap and must finish before munmap
    void serve_stop(bool flush) {
        stopping = true;
        if (pump_th) {
            photon::thread_interrupt(pump_th);
            photon::thread_join((photon::join_handle*)pump_th);
            pump_th = nullptr;
        }
        if (flush && uio.mb)        // a never-opened uio has no ring to drain
            drain_ring();           // dispatch whatever the kernel queued
        while (in_flight)
            photon::thread_usleep(1000);
        uio.close();
    }

    static void* serve_stop_thunk(void* a) {
        auto* s = (TcmuServer*)a;
        // Parked for the whole life of the device, and deliberately the UNINTERRUPTIBLE
        // wait: nothing interrupts this coroutine -- serve_stop's interrupt is aimed at
        // the pump -- so the interruptible form would only add a spurious wakeup path
        // that no caller can use, and one that could stop a device nobody asked to stop.
        s->stop_go.wait(1);
        s->serve_stop(s->stop_flush);
        return nullptr;
    }

    // serve_stop must run where the pump ran: its flush path calls drain_ring, which
    // writes the mailbox tail that the still-running handle_cmd coroutines also write,
    // and it polls the non-atomic in_flight their DEFERs decrement. Both are single-vcpu
    // invariants, and serve_stop also sets the plain `stopping` the pump's exit test
    // reads.
    //
    // The coroutine that runs it is created by serve_start, already on that vcpu, and
    // this only wakes it. That removes the failure mode instead of handling it: a
    // stop-time hop needed an allocation (thread_create can answer ENOMEM) and a
    // migration (thread_migrate refuses a thread that is not READY, or that is not already
    // on the caller's vcpu), and neither is left to do here. Signalling a semaphore and
    // joining a thread are both cross-vcpu safe, so the caller may be anywhere --
    // including a destructor on the vcpu's main coroutine, which is the case that used to
    // have no good answer.
    //
    // Migrating the CALLER was never that answer, and this is measured rather than
    // reasoned: thread_migrate does accept CURRENT, but from a vcpu's main coroutine it
    // answers 0 and DOES NOT MOVE, because defer_migrate_current returns success
    // unconditionally and the do_defer_migrate callback that performs the move is void, so
    // the move's own verdict is discarded. A probe that self-migrated the main coroutine
    // into a pool vcpu read back its own vcpu unchanged after a 0 return, and the process
    // then died in std::thread::join with "Resource deadlock avoided". The same call from a
    // spawned coroutine works, which is why every self-migration in this repo is inside one.
    void run_serve_stop(bool flush) {
        if (!stop_th) {
            // No stopper means serve_owner never created one, and it creates the stopper
            // BEFORE the pump, so there is no pump either -- nothing on any serving vcpu,
            // and stopping here is safe. This is also the path a serve_start that never
            // ran takes, and the one a second run_serve_stop takes after the first joined
            // and cleared stop_th.
            serve_stop(flush);
            return;
        }
        stop_flush = flush;
        stop_go.signal(1);
        // Joined unconditionally: serve_owner made it joinable, and skipping this would
        // leak the coroutine and its stack. The join is what makes it safe to unmap the
        // ring, and above this to delete the backend -- serve_stop waits out in_flight
        // before it returns, and handle_cmd's in_flight-- is the DEFER declared first in
        // it, so it runs last and nothing that touches the backend follows.
        photon::thread_join((photon::join_handle*)stop_th);
        stop_th = nullptr;
    }

    // the serving loop: wait for the uio interrupt per BlkConfig::spin_us, then
    // dispatch every pending ring command to a fresh coroutine
    void pump() {
        uint64_t last_work = photon::now;
        while (!stopping) {
            if (uio.has_work()) {
                last_work = photon::now;
                uio.clear_interrupt();
                drain_ring();
                continue;
            }
            if (spin_us == UINT32_MAX ||
                (spin_us && photon::now - last_work < spin_us)) {
                photon::thread_yield();
                continue;
            }
            // spin_us exhausted (or it is 0): block on the uio interrupt
            if (photon::wait_for_fd_readable(uio.fd) < 0) {
                if (stopping) break;
                if (errno != EINTR) {
                    LOG_WARN("tcmu pump wait failed, ", ERRNO());
                    photon::thread_usleep(1000);
                }
            }
        }
    }

    // Dispatch every command in [parse_pos, cmd_head) to a fresh coroutine. The
    // pump gates this with its own while(!stopping) and serve_stop() joins the pump
    // before the flush call, so drain_ring itself must run to completion: the
    // orderly-handover flush (detach/shutdown with wait_pending) relies on it to
    // consume the un-dispatched backlog. A stopping guard here would make that
    // flush a no-op and collapse wait_pending=true into wait_pending=false.
    void drain_ring() {
        uint32_t head = mb_head(uio.mb);  // acquire: the entry loads below are addressed from parse_pos, not from head
        bool marked = false;
        while (uio.parse_pos != head) {
            auto ent = (tcmu_cmd_entry*)(uio.ring + uio.parse_pos);
            uint32_t len = ent->hdr.len_op & ~TCMU_OP_MASK;
            if (len == 0) {
                LOG_ERROR("corrupt tcmu entry length 0 at offset `, stopping drain", uio.parse_pos);
                break;
            }
            uint32_t op = ent->hdr.len_op & TCMU_OP_MASK;
            // A CMD this daemon's PREDECESSOR already answered. Its union holds a
            // response rather than a request, so dispatching it would read iov_cnt
            // out of {scsi_status, padding} and cdb_off out of sense_buffer[8..15]
            // -- see TCMU_UFLAG_RESPONDED. Retire it instead and let the kernel
            // consume the response when the tail reaches it. The bit cannot be a
            // leftover from a reused slot: queue_cmd_ring() memsets the whole entry,
            // header included, before writing it.
            bool answered = op == TCMU_OP_CMD && (ent->hdr.uflags & TCMU_UFLAG_RESPONDED);
            // take a dispatch slot BEFORE advancing parse_pos: an interruption
            // (serve_stop() interrupts the pump) must leave the entry queued, with
            // parse_pos still pointing at it, for the flush drain to pick up. An
            // already-answered entry needs no slot -- it dispatches nothing -- so it
            // is excluded, which also keeps a backlog of them from blocking behind
            // the queue-depth semaphore.
            if (op == TCMU_OP_CMD && !answered && slots.wait_interruptible(1) < 0)
                break;
            uint32_t off = uio.parse_pos;
            uio.parse_pos = (uio.parse_pos + len) % uio.cmdr_size;
            if (op == TCMU_OP_CMD && !answered) {
                // in-flight until handle_cmd completes -- set BEFORE the create, so no
                // window can leave the bit set for an entry nobody answered
                uio.done[off >> 3] = false;
                // handle_cmd's DEFER is the only thing that decrements in_flight
                // and returns the dispatch slot, so commit in_flight only once
                // the create succeeded: a nullptr return (photon's stack
                // allocation failed) would wedge serve_stop's `while (in_flight)`
                // forever and lose the slot.
                auto* arg = new CmdArg{this, ent};
                if (photon::thread_create(&TcmuServer::trampoline, arg, stack_size)) {
                    in_flight++;
                } else {
                    delete arg;
                    slots.signal(1);
                    // Answer it here; leaving it pending is not an option. The kernel's
                    // cmd_time_out completes the INITIATOR's command but does not reclaim
                    // the ring slot -- tcmu_check_expired_ring_cmd() only marks the cmd
                    // expired and detaches se_cmd, and the slot is freed when the kernel
                    // walks a DONE entry (target_core_user.c, 7.2.3). With parse_pos
                    // already past it and the bit never set, advance_tail() could not
                    // cross this entry again and the command ring would eventually fill.
                    // TASK SET FULL is the kernel's own answer for a command it could not
                    // take (tcmu_check_expired_queue_cmd), and the initiator retries it,
                    // which is the right outcome for a transient stack allocation failure.
                    // set_status also marks the entry RESPONDED, so a successor daemon
                    // retires it instead of re-dispatching it.
                    set_status(ent, SAM_TASK_SET_FULL);
                    uio.done[off >> 3] = true;
                    marked = true;
                    LOG_ERROR("tcmu: cannot create the command coroutine at ring offset `, answering TASK SET FULL", off);
                }
            } else {
                // PAD needs no response; TMR cannot appear (tmr_notification=0); and
                // an already-answered CMD carries one. Mark done so advance_tail
                // reclaims the ring space.
                uio.done[off >> 3] = true;
                marked = true;
            }
        }
        if (marked && uio.advance_tail())
            coalesced_doorbell();
    }

    // The ring stores every iov_base as an OFFSET into the mmap -- target_core_user.c
    // says so twice ("write offset relative to mb_addr", "All offsets relative to
    // mb_addr, not start of entry"). Converting those in place, which is what this
    // used to do, writes process-local virtual addresses into memory the kernel and
    // every future daemon can read, and the entry stays where it is until the
    // contiguous tail reaches it. A process that dies between the conversion and that
    // tail advance therefore leaves absolute pointers in shared memory, and its
    // successor -- which resumes from cmd_tail and maps the ring at its own address --
    // adds its base to them, putting every buffer outside its mapping. So the
    // conversion goes into a private array and the shared entry is written only at
    // response time.
    //
    // IOV_INLINE covers what the kernel actually hands over: the data area is one page
    // per block and hw_max_sectors bounds the request, so the spill is a slow path for
    // a pathological ring rather than the normal case. iov_cnt is read from shared
    // memory and now sizes an allocation, so it is bounded by the entry's own length
    // first -- hdr.len covers the 48-byte header-plus-fixed-req and 16 bytes per iov.
    static constexpr uint32_t IOV_INLINE = 64;

    void handle_cmd(tcmu_cmd_entry* ent) {
        DEFER({ in_flight--; slots.signal(1); });
        uint32_t elen = ent->hdr.len_op & ~TCMU_OP_MASK;
        uint32_t iov_cnt = ent->req.iov_cnt;
        if (elen < 48 || iov_cnt > (elen - 48) / sizeof(struct iovec)) {
            LOG_ERROR("tcmu: entry at offset ` claims ` iovecs in ` bytes, refusing it",
                      (uint32_t)((char*)ent - uio.ring), iov_cnt, elen);
            set_sense(ent, SK_ABORTED_COMMAND, ASC_INTERNAL_ERROR, 0);
            return;   // the DEFER still releases the slot
        }
        uint8_t* cdb = (uint8_t*)((char*)uio.map + ent->req.cdb_off);
        struct iovec inline_iov[IOV_INLINE];
        struct iovec* spill = nullptr;
        DEFER(delete[] spill);
        struct iovec* iov = inline_iov;
        if (iov_cnt > IOV_INLINE) {
            spill = new (std::nothrow) struct iovec[iov_cnt];
            if (!spill) {
                set_sense(ent, SK_ABORTED_COMMAND, ASC_INTERNAL_ERROR, 0);
                return;
            }
            iov = spill;
        }
        const struct iovec* src = tcmu_entry_iov(ent);
        for (uint32_t i = 0; i < iov_cnt; i++) {
            iov[i].iov_len  = src[i].iov_len;
            iov[i].iov_base = (char*)uio.map + (uintptr_t)src[i].iov_base;
        }
        size_t data_len = iovector_view(iov, iov_cnt).sum();

        emulate(cdb, iov, iov_cnt, data_len, ent);

        uint32_t off = (char*)ent - uio.ring;
        uio.done[off >> 3] = true;
        if (uio.advance_tail())
            coalesced_doorbell();
    }

    // overlaybd's aio_pending_wakeups idiom: the first completer in a batch owns
    // the doorbell, rings it, yields, and re-rings if more completed meanwhile,
    // so N completions cost 1-2 uio writes instead of N
    void coalesced_doorbell() {
        bool wake = (++pending_wakeups == 1);
        while (wake) {
            uio.ring_doorbell();
            photon::thread_yield();
            if (pending_wakeups > 1) { pending_wakeups = 1; wake = true; }
            else                     { pending_wakeups = 0; wake = false; }
        }
    }

    // ----- response writers -----

    // The only two writers of a response, and both mark the entry BEFORE touching
    // the union -- see TCMU_UFLAG_RESPONDED for why that order and not the other.
    // Nothing else in this file writes ent->rsp, so an entry is marked if and only if
    // some daemon answered it.
    void mark_responded(tcmu_cmd_entry* ent) { ent->hdr.uflags |= TCMU_UFLAG_RESPONDED; }
    void set_status(tcmu_cmd_entry* ent, uint8_t st) {
        mark_responded(ent);
        ent->rsp.scsi_status = st;
    }
    void set_sense(tcmu_cmd_entry* ent, uint8_t key, uint8_t asc, uint8_t ascq) {
        mark_responded(ent);
        ent->rsp.scsi_status = SAM_CHECK_CONDITION;
        auto s = (uint8_t*)ent->rsp.sense_buffer;
        memset(s, 0, 18);
        s[0] = 0x70;          // current, fixed format
        s[2] = key & 0x0f;
        s[7] = 10;            // additional sense length (18 - 8)
        s[12] = asc;
        s[13] = ascq;
    }
    void unknown_op(tcmu_cmd_entry* ent) {
        // Unrecognized SCSI opcode -> CHECK CONDITION with ILLEGAL_REQUEST sense.
        // Do NOT set TCMU_UFLAG_UNKNOWN_OP: we fill the sense buffer ourselves,
        // which the normal completion path copies back to the initiator, so the
        // reply does not depend on what the kernel does with that ring-level flag.
        set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_OPCODE, 0);
    }

    // ----- the SCSI opcode switch -----

    void emulate(uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, size_t data_len,
                 tcmu_cmd_entry* ent) {
        photon::thread_yield();  // don't hog the pump (overlaybd idiom)
        // A failed restart returned its backend to the caller. A detached
        // device may still need a pump to answer commands during LUN removal.
        if (!backend) {
            set_sense(ent, SK_ABORTED_COMMAND, ASC_INTERNAL_ERROR, 0);
            return;
        }
        // one-shot UNIT ATTENTION "capacity data has changed" after resize();
        // the initiator's retry path re-reads the device (it issues READ
        // CAPACITY again). INQUIRY and REQUEST SENSE must complete normally
        // while a UA is pending (SAM UA-reporting rules).
        if (cdb[0] != OPC_INQUIRY && cdb[0] != OPC_REQUEST_SENSE &&
            pending_capacity_ua.exchange(false)) {
            set_sense(ent, SK_UNIT_ATTENTION, ASC_CAPACITY_CHANGED, 0x09);
            return;
        }
        switch (cdb[0]) {
        case OPC_INQUIRY:               emul_inquiry(cdb, iov, iov_cnt, ent); return;
        case OPC_TEST_UNIT_READY:       set_status(ent, SAM_GOOD); return;
        case OPC_SERVICE_ACTION_IN_16:
            if ((cdb[1] & 0x1f) == SAI_READ_CAPACITY_16) emul_read_capacity(cdb, iov, iov_cnt, ent, true);
            else unknown_op(ent);
            return;
        case OPC_READ_CAPACITY_10:      emul_read_capacity(cdb, iov, iov_cnt, ent, false); return;
        case OPC_MODE_SENSE_6:          emul_mode_sense(cdb, iov, iov_cnt, ent, false); return;
        case OPC_MODE_SENSE_10:         emul_mode_sense(cdb, iov, iov_cnt, ent, true); return;
        case OPC_MODE_SELECT_6:
        case OPC_MODE_SELECT_10:        emul_mode_select(cdb, iov, iov_cnt, data_len, ent); return;
        case OPC_READ_6: case OPC_READ_10: case OPC_READ_12: case OPC_READ_16:
            emul_read(cdb, iov, iov_cnt, data_len, ent); return;
        case OPC_WRITE_6: case OPC_WRITE_10: case OPC_WRITE_12: case OPC_WRITE_16:
            emul_write(cdb, iov, iov_cnt, data_len, ent); return;
        case OPC_VERIFY: case OPC_VERIFY_16: emul_verify(cdb, ent); return;
        case OPC_SYNC_CACHE_10: case OPC_SYNC_CACHE_16: emul_sync(ent); return;
        case OPC_UNMAP:                 emul_unmap(cdb, iov, iov_cnt, data_len, ent); return;
        case OPC_WRITE_SAME_10:
        case OPC_WRITE_SAME_16:         emul_write_same(cdb, iov, iov_cnt, data_len, ent); return;
        case OPC_START_STOP_UNIT:
        case OPC_PREVENT_ALLOW_REMOVAL: set_status(ent, SAM_GOOD); return;  // no-op
        case OPC_REQUEST_SENSE:         emul_request_sense(cdb, iov, iov_cnt, ent); return;
        // REPORT LUNS deliberately has no case. passthrough_parse_cdb() in
        // target_core_device.c claims it before the command is ever queued to the
        // ring and answers it with spc_emulate_report_luns(), which reports the LUNs
        // actually mapped to this backstore -- something a daemon serving one
        // backstore cannot know. A hand-built reply here was dead code that was also
        // wrong (it hardcoded LUN 0), so it is gone and the opcode falls through to
        // unknown_op, which nothing can reach.
        default:                        unknown_op(ent); return;
        }
    }

    // LBA -> byte offset for the read/write/write-same/verify families
    uint64_t cdb_byte_off(uint8_t op, const uint8_t* cdb) {
        uint64_t lba;
        switch (op) {
        case OPC_READ_6: case OPC_WRITE_6:
            lba = ((uint64_t)(cdb[1] & 0x1f) << 16) | ((uint64_t)cdb[2] << 8) | cdb[3];
            break;
        case OPC_READ_16: case OPC_WRITE_16: case OPC_WRITE_SAME_16:
        case OPC_VERIFY_16:
            lba = cdb_be64(cdb + 2);
            break;
        default:  // 10/12-byte forms: 32-bit LBA at cdb[2..5]
            lba = cdb_be32(cdb + 2);
            break;
        }
        return blocks_to_bytes(lba);
    }
    // Multiply by the sector size WITHOUT wrapping. A 16-byte CDB carries a full
    // 64-bit LBA and the UNMAP parameter list is initiator data as well, so the
    // product can overflow -- and a wrapped offset sails through out_of_bounds()
    // and gets served at a bogus place (lba = 1<<55 with a 512-byte sector lands
    // on 0). Saturating to UINT64_MAX is safe: it is never a legitimate product
    // here and out_of_bounds() always rejects it.
    uint64_t blocks_to_bytes(uint64_t n) {
        return n > UINT64_MAX / block_size ? UINT64_MAX : n * block_size;
    }
    bool out_of_bounds(uint64_t off, uint64_t len) {
        return off > dev_size || len > dev_size - off;
    }

    // Transfer length in bytes that the CDB itself asks for, or 0 for an opcode
    // whose count this does not parse. The kernel sizes the ring's data area from
    // the CDB, but for a data command target_core_device.c sets SCF_SCSI_DATA_CDB
    // and returns TCM_NO_SENSE WITHOUT running target_cmd_size_check -- so a CDB
    // whose count disagrees with the data area reaches us instead of being refused
    // upstream. Bound the I/O to the CDB's own count and reject a mismatch rather
    // than trust data_len (the whole ring area) to equal what the initiator asked
    // to move. READ/WRITE(6) encode a count of 0 as 256; (10) is a be16 at cdb[7];
    // (12) a be32 at cdb[6]; (16) a be32 at cdb[10]. The four offsets are the
    // kernel's own -- transport_get_sectors_{6,10,12,16} in target_core_sbc.c --
    // and they are not a progression: (12) shares (10)'s LBA width but not its
    // count offset, because the 12-byte form has no group-number byte between the
    // LBA and the count. Reading (12)'s be32 at +7 shifts the count left by eight
    // and folds in cdb[10], the control byte, so a one-block CDB parses as 256
    // blocks and every legitimate (12) is refused as INVALID FIELD.
    uint64_t cdb_xfer_bytes(uint8_t op, const uint8_t* cdb) {
        uint64_t blocks;
        switch (op) {
        case OPC_READ_6:  case OPC_WRITE_6:
            blocks = cdb[4] ? cdb[4] : 256;
            break;
        case OPC_READ_10: case OPC_WRITE_10:
            blocks = cdb_be16(cdb + 7);
            break;
        case OPC_READ_12: case OPC_WRITE_12:
            blocks = cdb_be32(cdb + 6);
            break;
        case OPC_READ_16: case OPC_WRITE_16:
            blocks = cdb_be32(cdb + 10);
            break;
        default:
            return 0;
        }
        return blocks_to_bytes(blocks);
    }

    void emul_read(uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, size_t data_len,
                   tcmu_cmd_entry* ent) {
        // Reject a CDB whose transfer count disagrees with the ring's data area
        // BEFORE any backend I/O (see cdb_xfer_bytes): the kernel does not re-check
        // the count for a data command, so serving data_len blindly would move the
        // wrong number of bytes.
        if (cdb_xfer_bytes(cdb[0], cdb) != data_len) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        if (data_len == 0) { set_status(ent, SAM_GOOD); return; }
        uint64_t off = cdb_byte_off(cdb[0], cdb);
        if (out_of_bounds(off, data_len)) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
            return;
        }
        ssize_t r = backend->preadv(iov, iov_cnt, off);
        if (r == (ssize_t)data_len) set_status(ent, SAM_GOOD);
        else                        set_sense(ent, SK_MEDIUM_ERROR, ASC_READ_ERROR, 0);
    }

    void emul_write(uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, size_t data_len,
                    tcmu_cmd_entry* ent) {
        if (read_only) { set_sense(ent, SK_DATA_PROTECT, ASC_WRITE_PROTECTED, 0); return; }
        uint8_t op = cdb[0];
        // Bound the write to the CDB's own transfer count, not the ring's data area
        // (see cdb_xfer_bytes): the kernel does not re-check the count for a data
        // command, so a CDB that disagrees with data_len is refused before any
        // backend I/O rather than writing the wrong number of bytes.
        if (cdb_xfer_bytes(op, cdb) != data_len) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        if (data_len == 0) { set_status(ent, SAM_GOOD); return; }
        uint64_t off = cdb_byte_off(op, cdb);
        if (out_of_bounds(off, data_len)) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
            return;
        }
        bool fua = (op != OPC_WRITE_6) && (cdb[1] & 0x08);
        ssize_t w = backend->pwritev(iov, iov_cnt, off);
        if (w != (ssize_t)data_len) {
            if (errno == EROFS)      set_sense(ent, SK_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
            else                     set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
            return;   // nothing landed, so there is nothing to make durable
        }
        // Durability is pwritev + fdatasync, not pwritev2(RWF_DSYNC): pwritev2 is not
        // pure virtual and its base body discards `flags` and forwards to pwritev, so
        // a backend that does not override it would report GOOD for this command
        // before the bytes were durable. fdatasync is pure virtual, so every backend
        // answers it. Same choice and same reasoning as the shared virtio engine's
        // write-through path, nbd's FUA write and ublk's.
        //
        // Two asks reach this sync. `fua` is the initiator asking about this one
        // write. `write_through` is this device having promised there was no cache to
        // ask about: it is set exactly when FEATURE_FLUSH is absent, which is when the
        // caching page reports WCE=0 -- and sd_set_flush_flag() clears BLK_FEAT_FUA
        // along with BLK_FEAT_WRITE_CACHE when WCE is 0, so such an initiator sends
        // neither FUA nor SYNCHRONIZE CACHE and every GOOD it receives is this line's
        // word that the bytes are already durable. A backend opened O_DIRECT makes
        // the extra fdatasync redundant rather than wrong, which is the same trade the
        // virtio engine already accepts.
        if ((fua || write_through) && backend->fdatasync() < 0)
            set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
        else
            set_status(ent, SAM_GOOD);
    }

    void emul_sync(tcmu_cmd_entry* ent) {
        if (backend->fdatasync() == 0) set_status(ent, SAM_GOOD);
        else                           set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
    }

    void emul_inquiry(uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, tcmu_cmd_entry* ent) {
        bool evpd = cdb[1] & 0x01;
        uint8_t page = cdb[2];
        uint16_t alloc = cdb_be16(cdb + 3);
        uint8_t buf[256];
        int n;
        // the kernel gathers data_length bytes (the full iov) from a REUSED,
        // non-zeroed ring data area, so any byte a metadata handler does not
        // explicitly write would be stale garbage from a previous command
        iovector_view(iov, iov_cnt).memset(0);
        if (!evpd) {
            memset(buf, 0, 36);
            buf[0] = 0x00;   // peripheral qualifier 0, device type 0 (disk)
            // VERSION 0x06 = SPC-4, which is the vintage of what this device
            // actually implements (READ CAPACITY(16), VPD 0xB0/0xB2, UNMAP,
            // WRITE SAME(16)). Linux turns the raw byte into scsi_level by adding
            // one (scsi_scan.c: `sdev->scsi_level = inq_result[2] & 0x0f` then
            // `if (scsi_level >= 2) scsi_level++`), so 0x05 read as SPC-3 and 0x06
            // reads as SPC-4; both clear sd.c's `scsi_level > SCSI_SPC_2` gate, so
            // READ CAPACITY(16) is still the one selected.
            buf[2] = 0x06;
            buf[3] = 0x02;   // response data format: SPC-3
            buf[4] = 31;     // additional length (36 - 5)
            // CmdQue (byte 7 bit 1): this device serves commands concurrently --
            // one coroutine per ring entry, bounded by the queue_depth semaphore --
            // so tagged queueing is exactly what it supports. Leaving the bit clear
            // told the initiator the opposite: scsi_scan.c gates
            // `sdev->tagged_supported`/`simple_tags` on `inq_result[7] & 2`, so a
            // cleared bit made Linux report queue_type "none" and skip SCMD_TAGGED.
            // It does not cap queue depth on blk-mq (tcm_loop is not one of the
            // legacy LLDs that read simple_tags), so this was a capability lie with
            // a narrow effect rather than a throughput bug -- the same class as the
            // LBPRZ one: an advertisement that contradicts what the code does.
            buf[7] = 0x02;
            memcpy(buf + 8,  "PHOTON  ", 8);
            memcpy(buf + 16, "PHOTON BLK      ", 16);
            memcpy(buf + 32, "0001", 4);
            n = 36;
        } else if (page == 0x00) {           // supported VPD pages
            memset(buf, 0, 8);
            buf[1] = 0x00;
            buf[4] = 0x00; buf[5] = 0x83;
            n = 6;
            if (features & (FEATURE_DISCARD | FEATURE_WRITE_ZEROES))
                buf[n++] = 0xB0;             // block limits (n becomes 7)
            if (features & FEATURE_DISCARD)
                buf[n++] = 0xB2;             // logical block provisioning
            buf[3] = (uint8_t)(n - 4);       // number of supported page codes
        } else if (page == 0x83) {           // device identification (the WWID)
            n = build_vpd83(buf);
        } else if (page == 0xB0 && (features & (FEATURE_DISCARD | FEATURE_WRITE_ZEROES))) {
            n = build_vpd_b0(buf);           // block limits (unmap / write-same)
        } else if (page == 0xB2 && (features & FEATURE_DISCARD)) {
            n = build_vpd_b2(buf);           // logical block provisioning
        } else {                             // any other page: empty
            memset(buf, 0, 4);
            buf[1] = page;
            n = 4;
        }
        if ((uint16_t)n > alloc) n = alloc;
        iovector_view(iov, iov_cnt).memcpy_from(buf, n);
        set_status(ent, SAM_GOOD);
    }

    // one NAA designator derived deterministically from the identity
    int build_vpd83(uint8_t* buf) {
        uint64_t h = fnv1a64(identity);
        uint8_t naa[8];
        naa[0] = 0x50 | (uint8_t)((h >> 60) & 0x0f);   // NAA = 5 (registered IEEE)
        for (int i = 1; i < 8; i++) naa[i] = (uint8_t)(h >> (60 - 8 * i));
        memset(buf, 0, 16);
        buf[0] = 0x00;   // peripheral
        buf[1] = 0x83;   // page code
        buf[4] = 0x01;   // code set = binary
        buf[5] = 0x03;   // identifier type = NAA
        buf[7] = 8;      // identifier length
        memcpy(buf + 8, naa, 8);
        put_be16(buf + 2, 12);   // page length = descriptor bytes (16 - 4)
        return 16;
    }

    // Block Limits VPD page (0xB0). The Linux SCSI disk driver reads the unmap
    // fields at [20..35] -- which is what turns BLKDISCARD into UNMAP -- only when
    // the page is at least 64 bytes; a shorter 0xB0 page leaves discard
    // unprovisioned (measured). Transfer-length fields [6..15] stay 0 because the
    // driver reads 0 there as "no limit", so existing I/O sizing is untouched.
    // Page length 0x3C -> 64 bytes total is that minimum.
    int build_vpd_b0(uint8_t* buf) {
        memset(buf, 0, 64);
        buf[1] = 0xB0;
        put_be16(buf + 2, 0x3C);             // page length 60 -> total 64
        // WSNZ (byte 4 bit 0) = 1: a WRITE SAME count of zero is invalid, NOT
        // "zero from here to the end of the device". emul_write_same rejects a zero
        // count to match -- which is also what the kernel's own target hardcodes.
        // Linux's sd_read_block_limits never reads this byte, so nothing changes for
        // a Linux initiator; a spec-following one is simply told the truth instead
        // of being handed a silent no-op it read as "zeroed the rest".
        buf[4] = 0x01;
        if (features & FEATURE_DISCARD) {
            put_be32(buf + 20, MAX_UNMAP_LBA_COUNT);
            put_be32(buf + 24, MAX_UNMAP_DESC_COUNT);
            put_be32(buf + 28, 1);           // optimal unmap granularity (blocks)
        }
        if (features & FEATURE_WRITE_ZEROES)
            put_be64(buf + 36, MAX_WRITE_SAME_BLOCKS);
        return 64;
    }

    // Logical Block Provisioning VPD page (0xB2). The Linux SCSI disk driver reads
    // this page only when it is at least 8 bytes (4-byte header + 4 data bytes),
    // and reads byte 5: LBPU(0x80)=UNMAP, LBPWS(0x40)=WRITE SAME(16) w/ UNMAP,
    // LBPWS10(0x20). We advertise LBPU|LBPWS (both paths land in
    // emul_unmap/emul_write_same); threshold exponent 0 = no provisioning
    // threshold reported.
    int build_vpd_b2(uint8_t* buf) {
        memset(buf, 0, 8);
        buf[1] = 0xB2;
        put_be16(buf + 2, 4);                // page length 4 -> total 8
        buf[5] = 0x80 | 0x40;                // LBPU | LBPWS
        // LBPRZ (bit 2) answers the same question as RC16 byte 14: reads after an
        // unmap return zeros only while FEATURE_DISCARD_AS_ZEROES is in force
        if (features & FEATURE_DISCARD_AS_ZEROES)
            buf[5] |= 0x04;
        return 8;
    }

    void emul_read_capacity(const uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt,
                            tcmu_cmd_entry* ent, bool v16) {
        // The 10-byte form's PMI bit (cdb[8] bit 0) and its LBA field are obsolete
        // in SBC-3 but not ignorable: sbc_emulate_read_capacity rejects a nonzero
        // LBA when PMI is clear, because a nonzero LBA with PMI clear asks for the
        // capacity at a specific block, which this device does not compute. Some
        // compliance tests still send it. The 16-byte form gets no such check
        // upstream, so it gets none here either.
        if (!v16 && !(cdb[8] & 0x01) && (cdb[2] | cdb[3] | cdb[4] | cdb[5])) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        // RC16 byte layout the Linux SCSI disk driver parses: [0-7] last LBA,
        // [8-11] block length, [12] protection type + RC basis, [13] low nibble =
        // physical block exponent, [14-15] LBPME/LBPRZ + lowest-aligned LBA. Zero
        // the whole response first so bytes 12+ are 0 (PBE=0 -> physical==logical,
        // no protection, alignment 0) instead of stale ring garbage; byte 14 bits
        // 0x80 (LBPME) + 0x40 (LBPRZ) are set only when the device advertises
        // FEATURE_DISCARD -- LBPME is what makes the driver select its unmap-based
        // discard mode, and LBPRZ claims reads-after-unmap return zeros (true for a
        // punched hole; the backend's trim() must honor that), which makes the
        // driver route BLKZEROOUT to the unmap/write-same fast path instead of
        // writing zeroes itself.
        iovector_view(iov, iov_cnt).memset(0);
        uint64_t last = num_lbas ? num_lbas - 1 : 0;
        if (v16) {
            uint8_t buf[32] = {};
            put_be64(buf, last);
            put_be32(buf + 8, block_size);
            if (features & FEATURE_DISCARD)
                buf[14] = 0x80;   // LBPME
            if (features & FEATURE_DISCARD_AS_ZEROES)
                buf[14] |= 0x40;  // LBPRZ
            iovector_view(iov, iov_cnt).memcpy_from(buf, 32);
        } else {
            uint8_t buf[8] = {};
            put_be32(buf, last > 0xffffffffull ? 0xffffffffu : (uint32_t)last);
            put_be32(buf + 4, block_size);
            iovector_view(iov, iov_cnt).memcpy_from(buf, 8);
        }
        set_status(ent, SAM_GOOD);
    }

    // The caching mode page (0x08), built once and used by both MODE SENSE and
    // MODE SELECT -- which is the point of it being a function: MODE SELECT has to
    // reject a parameter list that does not match what MODE SENSE reported, and two
    // copies of the page are two chances for the advertisement and the enforcement
    // to disagree. Returns the page's total size in bytes.
    int build_caching_page(uint8_t* p) {
        p[0] = 0x08;
        // Page length 0x12 = 18 bytes of page content after the two-byte header, so
        // 20 bytes total. This was 0x0a, which described a 12-byte page: the SPC
        // caching page is 20 bytes and the kernel's own spc_emulate_caching_page
        // writes 0x12 and returns 20. Linux's sd only reads p[2] (the flags byte),
        // so the wrong length was invisible to it -- but a MODE SENSE(10) for "all
        // pages" uses the length field to find the NEXT page, and a MODE SELECT
        // comparing bytes would have compared the wrong number of them.
        p[1] = 0x12;
        memset(p + 2, 0, 18);
        // WCE (bit 2 of the flags byte) says whether a volatile write cache sits in
        // front of stable storage. Report it enabled exactly when FEATURE_FLUSH is
        // negotiated -- the same condition under which create_backstore sets the
        // kernel's emulate_write_cache attrib -- and make the rest of the device
        // agree with whichever way it is reported:
        //   WCE=1: writes land in the backend's cache and the initiator is expected
        //          to ask for durability, which it can, because it was also told
        //          SEND FLUSH/FUA -- emul_sync and emul_write's FUA path honour it.
        //   WCE=0: the initiator is told there is no cache to flush, so it will not
        //          ask. emul_write therefore makes every ordinary write durable
        //          itself (`write_through`), which is what a device claiming no
        //          volatile cache is asserting on every GOOD it returns.
        // The old code advertised WCE=0 and still acked a bare pwritev into a
        // buffered file. That is the lie this pairing removes.
        if (features & FEATURE_FLUSH)
            p[2] |= 0x04;
        return 20;
    }

    void emul_mode_sense(uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, tcmu_cmd_entry* ent,
                         bool ten) {
        uint8_t page = cdb[2] & 0x3f;
        uint8_t buf[64] = {};
        int hdr = ten ? 8 : 4;
        int n = hdr;
        iovector_view(iov, iov_cnt).memset(0);   // kernel gathers data_length bytes; no stale tail
        if (page == 0x08 || page == 0x3f)        // caching page (also for "all pages")
            n += build_caching_page(buf + n);
        // DPOFUA (bit 4 of the device-specific byte) reports that the FUA bit in
        // WRITE(10/12/16) is honoured. It is, and unconditionally: emul_write does
        // pwritev then fdatasync whenever cdb[1] & 0x08, and fdatasync is pure
        // virtual so every backend answers it.
        //
        // It does NOT give an initiator a durability path when WCE is clear, and an
        // earlier comment here claimed it did. sd_set_flush_flag() in drivers/scsi/
        // sd.c reads WCE first and, when it is 0, clears BLK_FEAT_WRITE_CACHE *and*
        // BLK_FEAT_FUA together -- DPOFUA is parsed and then discarded -- so a Linux
        // initiator facing WCE=0 sends neither SYNCHRONIZE CACHE nor FUA. The bit is
        // still reported honestly (the handler does honour FUA), it is simply inert
        // in that configuration, which is why write_through and not DPOFUA is what
        // makes a FEATURE_FLUSH-less device tell the truth.
        uint8_t devspec = 0x10;               // DPOFUA
        if (read_only)
            devspec |= 0x80;                  // write-protect
        if (ten) {
            buf[3] = devspec;                 // device-specific: WP | DPOFUA
            put_be16(buf, (uint16_t)(n - 2)); // mode data length
        } else {
            buf[2] = devspec;
            buf[0] = (uint8_t)(n - 1);
        }
        iovector_view(iov, iov_cnt).memcpy_from(buf, n);
        set_status(ent, SAM_GOOD);
    }

    // MODE SELECT. A device with no changeable parameters still has to validate the
    // parameter list rather than answer GOOD to anything: spc_emulate_modeselect
    // accepts only a list that writes back what MODE SENSE reported, and rejecting
    // anything else is what stops an initiator believing it changed something.
    void emul_mode_select(uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, size_t data_len,
                          tcmu_cmd_entry* ent) {
        bool ten = (cdb[0] == OPC_MODE_SELECT_10);
        int off = ten ? 8 : 4;
        if (data_len == 0) { set_status(ent, SAM_GOOD); return; }   // nothing to change
        if (data_len < (size_t)off + 2) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_PARAM_LEN_ERROR, 0);
            return;
        }
        if (!(cdb[1] & 0x10)) {          // PF must be set: a 4-byte page format is SCSI-1
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        std::vector<uint8_t> p(data_len);
        iovector_view(iov, iov_cnt).memcpy_to(p.data(), data_len);
        uint8_t page = p[off] & 0x3f;
        if (p[off] & 0x40) {             // SPF: a subpage we do not implement
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        if (page != 0x08) {              // the caching page is the only one we report
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        uint8_t want[20];
        int len = build_caching_page(want);
        if (data_len < (size_t)off + len) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_PARAM_LEN_ERROR, 0);
            return;
        }
        if (memcmp(p.data() + off, want, len) != 0) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_PARAM, 0);
            return;
        }
        set_status(ent, SAM_GOOD);
    }

    void emul_request_sense(const uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt,
                            tcmu_cmd_entry* ent) {
        // The DESC bit asks for the descriptor format. Everything this device builds
        // is fixed format (0x70), and spc_emulate_request_sense refuses the request
        // rather than answer it in the wrong format -- answering with fixed-format
        // bytes to a descriptor-format ask is how an initiator ends up parsing
        // garbage.
        if (cdb[1] & 0x01) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        uint8_t s[18] = {};
        s[0] = 0x70; s[2] = SK_NO_SENSE; s[7] = 10;
        iovector_view(iov, iov_cnt).memset(0);   // kernel gathers data_length bytes; no stale tail
        iovector_view(iov, iov_cnt).memcpy_from(s, 18);
        set_status(ent, SAM_GOOD);
    }

    // VERIFY: sbc_parse_cdb sets size = 0 and routes both forms to
    // sbc_emulate_noop, so there is no data phase and nothing to read back -- but it
    // does run check_lba on the range, so an out-of-range VERIFY is refused rather
    // than answered GOOD. Verified here for the same reason: this device has no
    // media to verify against beyond the backend's own error reporting, so the range
    // check is the whole of the command.
    void emul_verify(const uint8_t* cdb, tcmu_cmd_entry* ent) {
        uint8_t op = cdb[0];
        uint64_t blocks = (op == OPC_VERIFY_16) ? cdb_be32(cdb + 10) : cdb_be16(cdb + 7);
        uint64_t off = cdb_byte_off(op, cdb);
        if (out_of_bounds(off, blocks_to_bytes(blocks))) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
            return;
        }
        set_status(ent, SAM_GOOD);
    }

    // UNMAP: the initiator sends a parameter list (8-byte header + 16-byte
    // descriptors) in the data buffer; trim each range. overlaybd skips UNMAP
    // entirely (fstrim fails there); we honor it.
    void emul_unmap(const uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, size_t data_len,
                    tcmu_cmd_entry* ent) {
        if (read_only) { set_sense(ent, SK_DATA_PROTECT, ASC_WRITE_PROTECTED, 0); return; }
        // cdb[1] is the ANCHOR byte and we never set ANC_SUP, so any nonzero value
        // asks for something this device does not do. Checked before the length
        // rules because it is a CDB fault, not a parameter-list one.
        if (cdb[1]) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        if (data_len == 0) { set_status(ent, SAM_GOOD); return; }   // no descriptors: nothing to do
        if (data_len < 8 || data_len > (1u << 20)) {
            // Too short to hold the header is a parameter list length error, not an
            // invalid CDB field; the upper bound is this implementation's own guard
            // on the allocation below and is reported the same way.
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_PARAM_LEN_ERROR, 0);
            return;
        }
        std::vector<uint8_t> p(data_len);
        iovector_view(iov, iov_cnt).memcpy_to(p.data(), data_len);
        uint16_t list_len = cdb_be16(p.data() + 2);
        if ((size_t)8 + list_len > data_len) list_len = (uint16_t)(data_len - 8);
        int ndesc = list_len / 16;
        // Enforce the descriptor count this device advertised in VPD 0xB0. Accepting
        // more than was advertised is the same defect as advertising a limit and not
        // honouring it, only pointed the other way.
        if (ndesc > (int)MAX_UNMAP_DESC_COUNT) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_PARAM, 0);
            return;
        }
        for (int i = 0; i < ndesc; i++) {
            const uint8_t* d = p.data() + 8 + i * 16;
            uint64_t nblk = cdb_be32(d + 8);
            if (nblk > MAX_UNMAP_LBA_COUNT) {
                set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_PARAM, 0);
                return;
            }
            uint64_t off = blocks_to_bytes(cdb_be64(d));
            uint64_t len = blocks_to_bytes(nblk);
            // A zero-length range is a no-op, not an error -- the kernel's
            // sbc_execute_unmap guards its own execute_unmap call with `if (range)`.
            if (nblk == 0)
                continue;
            // An out-of-range descriptor fails the WHOLE command. Skipping it and
            // reporting GOOD -- what this did before -- told the initiator the range
            // was unmapped when nothing had happened to it, which matters because
            // LBPRZ is advertised: the initiator is entitled to read zeros back from
            // a range a successful UNMAP covered.
            if (out_of_bounds(off, len)) {
                set_sense(ent, SK_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
                return;
            }
            // LBPRZ is advertised (RC16 byte 14 and VPD 0xB2) exactly while
            // FEATURE_DISCARD_AS_ZEROES is in force, and it promises reads after an
            // unmap return zeros; a backend that cannot punch a hole -- trim() answers
            // EOPNOTSUPP/ENOSYS -- must then still zero the range instead of reporting
            // GOOD over untouched blocks. Without the bit UNMAP is a hint, as SBC
            // allows, and the data stays. Handled per descriptor, so ranges already
            // trimmed or zeroed above survive a later descriptor's failure, which is
            // also what the kernel does (it unwinds nothing on the error path).
            //
            // The REAL trim gets no sync, with the cache advertised on or off, and
            // that is not an omission worth "fixing": Linux never attaches a
            // durability ask to a discard -- blk_alloc_discard_bio() allocates
            // REQ_OP_DISCARD with neither REQ_PREFLUSH nor REQ_FUA (block/blk-lib.c),
            // and blk_insert_flush() turns neither into a postflush for a payload-less
            // hint -- so a discard completion has never been a durability promise.
            if (backend->trim(off, len) == 0)
                continue;
            if (errno != EOPNOTSUPP && errno != ENOSYS) {
                set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
                return;
            }
            if (!(features & FEATURE_DISCARD_AS_ZEROES))
                continue;
            if (zero_fill(backend, off, len) < 0) {
                set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
                return;
            }
            // The FALLBACK is a write, though, and a write this device acks is a
            // write it promised was durable once it advertised no cache to ask about
            // -- emul_write_same's zero path states the kernel half of that. Gated on
            // write_through ALONE, with no FUA term: UNMAP's cdb[1] is the ANCHOR bit
            // and nothing else (checked above), so there is no FUA in this CDB to
            // read, and LBPRZ is a same-power-cycle READ promise rather than a
            // durability claim -- the device's own cache advertisement is therefore
            // the whole of what this completion owes. Per descriptor, for the same
            // reason the zeroing above is.
            if (write_through && backend->fdatasync() < 0) {
                set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
                return;
            }
        }
        set_status(ent, SAM_GOOD);
    }

    // WRITE SAME: the UNMAP bit trims a range whose block is zeros (or NDOB); NDOB or
    // an all-zero block without UNMAP zero-fills (the common mkfs case); a non-zero
    // block is repeated over the range, with or without UNMAP (SBC: a device that does
    // not deallocate writes the block)
    void emul_write_same(uint8_t* cdb, struct iovec* iov, uint32_t iov_cnt, size_t data_len,
                         tcmu_cmd_entry* ent) {
        if (read_only) { set_sense(ent, SK_DATA_PROTECT, ASC_WRITE_PROTECTED, 0); return; }
        bool sixteen = (cdb[0] == OPC_WRITE_SAME_16);
        // cdb[1] flags, as SBC defines them for BOTH the 10- and 16-byte forms:
        // bits 7-5 WRPROTECT, 0x10 ANCHOR, 0x08 UNMAP, 0x04 PBDATA, 0x02 LBDATA,
        // 0x01 NDOB (16-byte form only; reserved in the 10-byte one).
        //
        // The authority for what this device rejects is SBC, not LIO, and the
        // distinction is load-bearing: a tcmu backstore's CDB is parsed by
        // passthrough_parse_cdb() in target_core_device.c, which claims only REPORT
        // LUNS and the reservation opcodes and never calls sbc_parse_cdb(). So
        // sbc_setup_write_same()'s verdicts never run for this device, and copying
        // them would be copying a peer implementation's policy rather than a
        // standard. Two places they differ, deliberately:
        //   - LIO answers LBDATA/PBDATA with UNSUPPORTED SCSI OPCODE (ASC 0x20).
        //     This is a known opcode carrying an unsupported field, so INVALID FIELD
        //     IN CDB (0x24) is the SBC answer and the one used here.
        //   - LIO rejects NDOB outright. This device supports it: NDOB means "no
        //     data-out buffer, write zeros", which is precisely what the zero-fill
        //     branch below already does, and supporting it is the device's choice.
        // Reject the unsupported bits BEFORE the UNMAP branch, which reads the same
        // byte.
        if (cdb[1] & 0xe0) {   // WRPROTECT: RC16 byte 12 advertises no protection
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        if (cdb[1] & 0x06) {   // LBDATA | PBDATA
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        if (cdb[1] & 0x10) {   // ANCHOR (reserved in the 10-byte form)
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        if (!sixteen && (cdb[1] & 0x01)) {   // NDOB does not exist in the 10-byte form
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        bool unmap = cdb[1] & 0x08;
        bool ndob = sixteen && (cdb[1] & 0x01);   // NDOB is a WRITE SAME(16) bit
        uint64_t off = cdb_byte_off(cdb[0], cdb);
        uint32_t nblocks = sixteen ? cdb_be32(cdb + 10) : cdb_be16(cdb + 7);
        // WSNZ=1 (VPD 0xB0 byte 4): a zero count is invalid, not "to the end of the
        // device" -- matching the kernel's target, which rejects count 0 for both
        // forms rather than compute the remaining range.
        if (nblocks == 0) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        // Honour the maximum this device advertised in VPD 0xB0. An initiator sizes
        // its WRITE SAME requests from that field, so exceeding it means either a
        // broken initiator or an advertisement that drifted from what is enforced.
        if (nblocks > MAX_WRITE_SAME_BLOCKS) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        uint64_t len = (uint64_t)nblocks * block_size;
        if (out_of_bounds(off, len)) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
            return;
        }
        // The data-out buffer is one logical block, and that is checked before any
        // branch reads it: a short buffer that happens to hold zeros only is not a
        // block of zeros, and clearing the range on it would read a block this device
        // never received. With UNMAP set it must not reach trim() either. NDOB has no
        // buffer at all.
        if (!ndob && data_len != block_size) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        bool zero_block = ndob || iovector_view(iov, iov_cnt).is_zero();
        if (unmap && zero_block) {
            // LBPRZ promises reads after an unmap return zeros, so a backend that
            // cannot punch a hole must still zero the range rather than report GOOD
            // over untouched blocks -- and here the zeros are the command's own data,
            // so the fallback does not depend on the bit.
            if (backend->trim(off, len) < 0) {
                if (errno != EOPNOTSUPP && errno != ENOSYS) {
                    set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
                    return;
                }
                if (zero_fill(backend, off, len) < 0) {
                    set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
                    return;
                }
            }
            // write_through alone, and no FUA term, exactly as in the zero path below:
            // SBC gives WRITE SAME no FUA bit. The persist is owed whether trim() or the
            // zeros served it: a punch hole is filesystem metadata the journal has to
            // hold before this completion, or a crash hands the old contents back over a
            // range this GOOD called zeros -- which is also why an UNMAP served by
            // trim() here is not treated like the UNMAP command (a discard) above.
            if (write_through && backend->fdatasync() < 0)
                set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
            else
                set_status(ent, SAM_GOOD);
            return;
        }
        if (zero_block) {
            if (zero_fill(backend, off, len) < 0) {
                set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
                return;
            }
            // Durability of a ZEROING completion, gated on write_through ALONE -- no
            // FUA term, unlike emul_write's `(fua || write_through)`. SBC gives WRITE
            // SAME no FUA bit: cdb[1] is WRPROTECT(7-5) | ANCHOR | UNMAP | PBDATA |
            // LBDATA | NDOB, every bit of which this handler already reads above. The
            // kernel reads that byte the same way -- sbc_setup_write_same() takes
            // 0x04/0x02 as PBDATA/LBDATA, 0x10 as ANCHOR, 0x01 as NDOB and 0x08 as
            // UNMAP, and sbc_check_dpofua() (the only place SCF_FUA is set, from
            // cdb[1] & 0x08) is called by sbc_parse_cdb() from the READ/WRITE/
            // WRITE_VERIFY/WRITE_ATOMIC/COMPARE_AND_WRITE cases only, never from
            // WRITE_SAME or WRITE_SAME_16. Linux's initiator agrees and could not
            // send one: sd_setup_write_same16_cmnd() writes cmnd[1] = 0x08 for UNMAP
            // and nothing else, and sd_setup_write_zeroes_cmnd() reads no FUA flag
            // off the request. So 0x08 in this CDB is UNMAP, which returned above,
            // and a `fua` term here would be dead code that misreads the layout.
            //
            // What is left is the promise this device made. write_through is set
            // exactly when FEATURE_FLUSH is absent, which is when the caching page
            // reports WCE=0 -- and blk_insert_flush() builds a flush policy only
            // `if (blk_queue_write_cache(q))`, then unconditionally clears
            // REQ_PREFLUSH and (FUA being unsupported too: sd_set_flush_flag() clears
            // BLK_FEAT_FUA with BLK_FEAT_WRITE_CACHE) REQ_FUA. A no-cache device
            // never receives the compensating flush or FUA a cached one would, so
            // this GOOD is the only durability promise there is -- for zeros exactly
            // as emul_write's is for bytes. Same primitive, same sense on failure.
            if (write_through && backend->fdatasync() < 0)
                set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
            else
                set_status(ent, SAM_GOOD);
            return;
        }
        // A data-out block that is not all zeros is repeated over the range, with or
        // without UNMAP: SBC has a device that does not deallocate write the block
        // (Table 237, note e), and a punch hole after writing it would destroy the very
        // data the command carries, so this device writes it and deallocates nothing.
        // The block arrives in the initiator's iovecs, possibly split over several of
        // them; those entries are laid out again and again into one array, filled
        // once, and each pwritev writes a prefix of it holding a whole number of
        // blocks. Nothing of the block is copied. The kernel hands over one page per
        // block at most, so a block split past IOV_MAX entries is a request this
        // engine cannot lay out, and it is refused rather than left to a per_call of
        // zero -- an empty pwritev that returns 0 and never advances.
        if (iov_cnt > IOV_MAX) {
            set_sense(ent, SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return;
        }
        struct iovec vec[IOV_MAX];
        uint32_t per_call = IOV_MAX / iov_cnt;   // whole blocks per pwritev
        for (uint32_t b = 0; b < per_call; b++)
            memcpy(vec + b * iov_cnt, iov, iov_cnt * sizeof(struct iovec));
        for (uint64_t left = nblocks; left > 0;) {
            uint32_t n = std::min<uint64_t>(left, per_call);
            ssize_t w = backend->pwritev(vec, n * iov_cnt, off);
            if (w != (ssize_t)(n * block_size)) {
                set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
                return;
            }
            off += n * block_size;
            left -= n;
        }
        // Durability follows the gate above, and for the same reason: no FUA exists for
        // this command, so write_through alone decides whether this GOOD is durable.
        if (write_through && backend->fdatasync() < 0)
            set_sense(ent, SK_MEDIUM_ERROR, ASC_WRITE_ERROR, 0);
        else
            set_status(ent, SAM_GOOD);
    }
};

// ----------------------------------------------------------------------------
// TcmuDeviceImpl: the IBlkDevice. configfs lifecycle + flock + tcm_loop LUN +
// a TcmuServer.
// ----------------------------------------------------------------------------

static const char* const TARGET_ROOT = "/sys/kernel/config/target";

// Bound on new_tcmu_hba's dev_config_prefix. The dev_config attrib is written and
// read back through 256-byte buffers and holds "<prefix><identity>", and a backstore
// name is at most BS_NAME_BUF-1 = 64 chars, so 63 chars of prefix cannot overflow it.
static constexpr size_t DEV_CONFIG_PREFIX_BUF = 64;

struct TcmuDeviceImpl;   // the device: defined just below

// Device <-> HBA linkage. Written by the HBA's listener vcpu, read
// by the device on whatever vcpu its caller runs on -- so every field both of those
// sides write is atomic. `dev` and `fam` are plain because each is set once in the
// device's constructor, before try_register_link publishes this struct, and neither
// is ever reassigned: later readers on any vcpu see a value nothing changes.
struct TcmuLink {
    TcmuDeviceImpl* dev = nullptr;              // back-pointer, for orphaning on
                                                // HBA teardown
    int fam = 0;                              // TCM-USER genetlink family id
    std::atomic<bool> serving{false};         // the device is serving its ring now
    std::atomic<bool> starting{false};        // start() is in flight on some vcpu. The
                                              // registry entry exists from construction, so
                                              // "a device is registered under this name" is
                                              // weaker than "a ring is being brought up" --
                                              // and only the latter may answer an ADDED
    std::atomic<uint32_t> added_id{0};        // ADDED to answer from start()
    std::atomic<uint32_t> removed_id{0};      // REMOVED to answer once serving stopped
    std::atomic<uint32_t> reconfig_id{0};     // operator RECONFIG(dev_size) awaiting
    std::atomic<uint64_t> pending_size{0};    // ... the size it asked for
    std::atomic<uint64_t> self_size{0};       // our own resize() in flight: the listener
                                              // matches it to answer our own RECONFIG
                                              // instead of queueing it back at us
};

// The HBA's device registry and its ADDED hand-over table. A class of its own,
// defined BEFORE both of its users, because those two point at each other: a
// device joins the registry from its constructor and leaves it from its
// destructor, while the HBA matches kernel events against it and builds devices
// from it -- so neither can be defined first without needing the other's
// complete type. Both vcpus touch this: the HBA's listener matches events here,
// the caller's registers and unregisters.
struct TcmuRegistry {
    static constexpr size_t BS_NAME_BUF = 65;   // backstore name, see TcmuDeviceImpl::validate()

    // A const char* key hashes and compares by ADDRESS by default, so both are
    // spelled out: the registry is keyed by backstore NAME.
    struct CStrHash {
        size_t operator()(const char* s) const { return std::hash<std::string_view>()(s); }
    };
    struct CStrEqual {
        bool operator()(const char* a, const char* b) const { return strcmp(a, b) == 0; }
    };
    // Devices by backstore name. The key BORROWS the device's own bs_name buffer
    // -- no copy, no allocation. Two invariants are therefore load-bearing: a
    // device unregisters before that buffer dies (its dtor does, and the HBA's
    // dtor clears the map), and the buffer's CONTENT is fixed once the ctor
    // derives it -- a hash table cannot tolerate a stored key changing under it.
    photon::spinlock reg_lock;
    std::unordered_map<const char*, TcmuLink*, CStrHash, CStrEqual> devs;

    // ADDED events handed to the caller, awaiting the device that will answer
    // them. A dev_id exists only inside its netlink message -- no configfs attrib
    // reads one back -- and wait_for_event() pops the event, so this table is the
    // only channel by which new_device() learns which reply the device it is about
    // to build owes. Keyed by backstore name, because that is all new_device() can
    // derive (and blk.h therefore requires info.identity to name the backstore).
    // A re-ADDED overwrites: the earlier dev_id is dead once the kernel tears that
    // registration down. Bounded, because an entry the caller neither serves nor
    // denies would otherwise outlive the backstore it names -- and a dev_id can be
    // recycled by the kernel, so a stale one must not be answered.
    static constexpr size_t MAX_PENDING_ADDED = 64;
    struct PendingAdded {
        char bs[BS_NAME_BUF];
        uint32_t dev_id;
    };
    std::vector<PendingAdded> pending_added;   // reg_lock

    // Run fn(TcmuLink&) for the link named `bs`, if there is one, ENTIRELY under
    // reg_lock, and report whether it was found. find_link() used to return
    // it->second AFTER the SCOPED_LOCK released; the listener is a separate OS
    // thread and a TcmuLink is a member of the device that ~TcmuDeviceImpl frees, so
    // that borrowed pointer could dangle by the time the listener dereferenced it --
    // a use-after-free WRITE (on_removed stores removed_id through it). fn therefore
    // runs while the entry cannot be unregistered from under it, and may touch ONLY
    // the link's atomics and copy values out: nothing here may log or block, because
    // reg_lock is a spinlock shared with the caller's vcpu (see the note below).
    template <class Fn>
    bool with_link(const char* bs, Fn fn) {
        SCOPED_LOCK(reg_lock);
        auto it = devs.find(bs);
        if (it == devs.end())
            return false;
        fn(*it->second);
        return true;
    }

    // Register `link` under bs_name UNLESS a different device already owns that
    // name; report whether `link` is now the registered owner. Refusing rather than
    // evicting is the fix for a same-named second device silently unregistering a
    // first one at construction -- before the second's start() could reach the EBUSY
    // a live first device would otherwise have produced -- and then leaving the name
    // unregistered when the second was destroyed. Runs wholly under reg_lock, so it
    // cannot log (shared spinlock, see with_link).
    bool try_register_link(TcmuLink* link, const char* bs_name) {
        if (!bs_name[0])
            return false;
        SCOPED_LOCK(reg_lock);
        auto it = devs.find(bs_name);
        if (it != devs.end()) {
            if (it->second->dev != link->dev)
                return false;   // a different live device owns this name
            // Our own stale entry. The key BORROWS this device's bs_name buffer and
            // operator[] keeps the key already stored, so erase before re-inserting
            // rather than leave the map keyed by a buffer that may die first.
            devs.erase(it);
        }
        devs[bs_name] = link;
        return true;
    }

    void unregister_link(TcmuLink* link) {
        SCOPED_LOCK(reg_lock);
        for (auto it = devs.begin(); it != devs.end(); )
            it = (it->second == link) ? devs.erase(it) : std::next(it);
    }

    // ----- the ADDED hand-over: the listener vcpu remembers, the caller's claims -----
    // Nothing below may log while holding reg_lock: it is a spinlock shared with
    // the caller's vcpu.

    // false = not remembered. The caller can still deny() the event (which
    // carries its own dev_id), but no device will be able to answer it.
    bool remember_added(const char* bs, uint32_t dev_id) {
        if (!dev_id)
            return false;   // a synthesized ADDED owes nothing
        if (strlen(bs) >= BS_NAME_BUF) {
            LOG_WARN("tcmu backstore ` is longer than the ` chars a device can serve, so it can only be denied",
                     bs, BS_NAME_BUF - 1);
            return false;
        }
        char evicted[BS_NAME_BUF] = {};
        {
            SCOPED_LOCK(reg_lock);
            for (auto& p : pending_added)
                if (strcmp(p.bs, bs) == 0) {
                    p.dev_id = dev_id;   // a re-ADDED: the earlier id is dead
                    return true;
                }
            if (pending_added.size() >= MAX_PENDING_ADDED) {
                memcpy(evicted, pending_added.front().bs, sizeof(evicted));
                pending_added.erase(pending_added.begin());
            }
            PendingAdded p{};
            // the length check above already bounds this; the precision only says so
            snprintf(p.bs, sizeof(p.bs), "%.*s", (int)sizeof(p.bs) - 1, bs);
            p.dev_id = dev_id;
            pending_added.push_back(p);
        }
        if (evicted[0]) {
            // A local, not the member: log arguments bind by reference, and that
            // odr-uses a static constexpr member, which before C++17 needs an
            // out-of-class definition -- photon has none anywhere. Not cosmetic
            // at C++14: the undefined symbol lands in libphoton.so, so every
            // executable linked against it fails, not just this one.
            const size_t cap = MAX_PENDING_ADDED;
            LOG_WARN("tcmu pending-ADDED table is full (`); dropped the entry for `",
                     cap, evicted);
        }
        return true;
    }

    // dev_id 0 drops whatever is pending under this name
    void forget_added(const char* bs, uint32_t dev_id) {
        SCOPED_LOCK(reg_lock);
        for (auto it = pending_added.begin(); it != pending_added.end(); )
            it = (strcmp(it->bs, bs) == 0 && (!dev_id || it->dev_id == dev_id))
                     ? pending_added.erase(it) : std::next(it);
    }

    uint32_t take_added(const char* bs) {
        SCOPED_LOCK(reg_lock);
        for (auto it = pending_added.begin(); it != pending_added.end(); ++it) {
            if (strcmp(it->bs, bs) != 0)
                continue;
            uint32_t id = it->dev_id;
            pending_added.erase(it);
            return id;
        }
        return 0;
    }
};

// Answer one of the kernel's *_DONE waits. A short-lived socket per reply, so a
// device may answer from any vcpu: GenlSock::transact waits on the CALLING
// vcpu's event engine, so the HBA's own socket cannot be shared. Replies
// are rare (device lifecycle), and a reply the kernel is not waiting for is
// benign (-ENODEV/-EINVAL in the ack), so failures only log at debug.
static int tcmu_send_done(int fam, uint8_t done_cmd, uint32_t dev_id, int32_t status) {
    if (!dev_id)
        return 0;   // no event tied to this device: nothing is owed
    GenlSock gs;
    if (gs.sk < 0)
        LOG_ERRNO_RETURN(0, -1, "failed to create a genetlink socket for a tcmu reply");
    char attrs[64], sink[64];
    size_t off = nla_append(attrs, 0, sizeof(attrs), TCMU_ATTR_CMD_STATUS, &status, sizeof(status));
    off += nla_append_u32(attrs, off, sizeof(attrs), TCMU_ATTR_DEVICE_ID, dev_id);
    ssize_t r = gs.transact(fam, done_cmd, attrs, off, sink, sizeof(sink));
    if (r < 0)
        LOG_DEBUG("tcmu DONE reply cmd=` dev=` status=` got `", (int)done_cmd, dev_id, status, (int)r);
    return 0;
}

struct TcmuDeviceImpl : IBlkDevice {
    static constexpr size_t WWN_BUF = 256;   // tcm_loop WWN buffer, see validate()
    static constexpr size_t BS_NAME_BUF = TcmuRegistry::BS_NAME_BUF;   // backstore name, see validate()

    TcmuHBA::Config cfg;
    fs::IFile* backend = nullptr;

    int lock_fd = -1;
    // The scope directory this device claims its tombstone in, handed over by the
    // HBA -- the same one its list_orphans() and on_added() probe. COPIED, not
    // borrowed: a device may outlive its HBA (orphan() exists for that).
    ScopeDir lock_dir;
    char lock_name[80] = {};  // "tcmu-<bs_name>.lock" inside the lock dir
    // log as (const char*), never VALUE(): alog would emit all 128 bytes
    char bs_path[128] = {};      // configfs backstore dir (≤ 103 chars)
    char bs_name[BS_NAME_BUF] = {};   // backstore name (sanitized identity)
    char hba[32] = {};           // configfs HBA dir under target/core/, our TcmuHBA's
    char hbanum[32] = {};        // hba after "user_", for the uio name lookup
    char dev_config_prefix[DEV_CONFIG_PREFIX_BUF] = {};   // our TcmuHBA's ownership tag
    char wwn[WWN_BUF] = {};      // tcm_loop WWN
    char lb_path[320] = {};      // configfs loopback/<wwn> dir (≤ 291 chars)
    char node_path[64] = {};     // "/dev/sdX" of the tcm_loop LUN; "" if none

    TcmuServer server;

    // HBA linkage: reg is null for a device whose TcmuHBA is already gone;
    // link carries the kernel dev_ids this device has to answer
    TcmuRegistry* reg = nullptr;
    TcmuLink link;
    bool kern_reply = false;    // our HBA engaged the reply protocol, so a backstore
                                // we create must NOT opt out of the kernel's wait
    bool own_backend = false;
    bool registered = false;    // this device's link is the registry's owner of bs_name
    bool started = false;
    bool created = false;       // we created the registration (vs attached an existing one)
    bool lun_attached = false;

    // The backstore name is derived here exactly as start() would, so the device
    // joins the HBA's registry under its FINAL name from birth: the key never
    // changes content, and a REMOVED or an operator RECONFIG arriving before
    // start() is matched too.
    //
    // If this device answers an ADDED the HBA handed out, its dev_id is claimed
    // by name (TcmuRegistry::take_added): the id exists only in that one netlink
    // message and wait_for_event() already popped the event, so the caller could
    // not give it back even if asked. That is why blk.h requires info.identity to
    // NAME the backstore -- the derived name is the lookup key.
    TcmuDeviceImpl(TcmuRegistry* r, int fam, const char* subtype, const char* prefix,
                   bool reply, const ScopeDir& ldir, const TcmuHBA::Config& c)
        : cfg(c), lock_dir(ldir), reg(r), kern_reply(reply) {
        link.dev = this;
        link.fam = fam;
        // both strings are the HBA's own copies, which new_tcmu_hba() required
        // and bounded, so neither can truncate
        snprintf(hba, sizeof(hba), "%s", subtype);
        if (strncmp(hba, "user_", 5) == 0 && hba[5])
            strcpy(hbanum, hba + 5);
        snprintf(dev_config_prefix, sizeof(dev_config_prefix), "%s", prefix);
        sanitize(bs_name, sizeof(bs_name), cfg.info.identity.c_str());
        // Refuse rather than evict: a second device for a name another live device
        // already owns must not unregister it (see try_register_link). Claim the
        // handed-over ADDED only if this device really became the owner -- an
        // unregistered one must not steal the owner's dev_id.
        registered = reg->try_register_link(&link, bs_name);
        if (registered)
            link.added_id = reg->take_added(bs_name);
        else
            LOG_WARN("tcmu backstore ` is already owned by another device; this one is constructed but start() will refuse it with EBUSY until that owner goes", bs_name);
        // The effective half of the descriptor; blk.h documents each axis. tcmu honours
        // all three FEATURE_* operations, so offered is the full set and a request is
        // never silently dropped here. The ring lives in the uio mapping and outlives
        // this process, which is what makes the backlog KernelSide and adoption worth
        // validating at all -- though start() checks the identity and the size and
        // nothing else, so the value is IdentityAndSize rather than Full. Among the
        // things "nothing else" covers is read-only-ness, which this transport grades
        // out of rather than validates: cfg.read_only reaches TcmuServer::read_only and
        // no configfs attrib, so a registration cannot be asked about it and
        // list_orphans() cannot report it. detach(false)
        // does NOT skip the I/O wait: serve_stop gates only its ring drain on the flag
        // and waits out in_flight unconditionally, which is the clearest case of the two
        // promises in blk.h being different promises.
        //
        // shutdown_refusal is Disconnects, NOT RefusesWhenAttached. do_shutdown unlinks
        // the tcm_loop LUN FIRST -- deliberately, while the pump still answers the
        // SYNCHRONIZE CACHE / START STOP UNIT that the kernel's disk-remove path issues
        // -- and tcm_loop_port_unlink -> scsi_remove_device ends the owned consumer's
        // session with no open/mount refusal of its own; its next request then fails.
        // loopback_lun defaults true, so on the default path the LUN this device
        // attached is gone before the backstore rmdir that is the only EBUSY source
        // runs. That rmdir's EBUSY (destroy_backstore) therefore fires only for a LUN an
        // EXTERNAL initiator attached, which shutdown() neither owns nor disconnects --
        // so the refusal is real but covers only that external case, not the owned LUN.
        cfg.info.offered = FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_DISCARD_AS_ZEROES |
                          FEATURE_WRITE_ZEROES;
        cfg.info.backlog = BlkBacklog::KernelSide;
        cfg.info.shutdown_refusal = BlkShutdownRefusal::Disconnects;
        cfg.info.resize_effect = BlkResizeEffect::NotifiedOrFailed;
        cfg.info.adoption = BlkAdoption::IdentityAndSize;
        cfg.info.detach_no_wait = false;
    }

    // clear a device's registry pointer -- the HBA is going away: stop calling into it
    static void orphan(TcmuLink* link) {
        if (link && link->dev)
            link->dev->reg = nullptr;
    }

    // the flock file name of a backstore. ONE implementation, called both by the
    // device (which claims the tombstone) and by the HBA (which probes it in the
    // orphan scans and in on_added), so the two sides cannot drift apart on who is
    // serving what. sanitize() is idempotent, so an already-sanitized name is fine.
    static void lock_file_name(const char* bs, char* out, size_t n) {
        char sn[65];
        sanitize(sn, sizeof(sn), bs);
        snprintf(out, n, "tcmu-%s.lock", sn);
    }

    // pure config validation -- no I/O, no kernel access. new_device() runs it
    // before constructing, so a constructed device is always config-valid.
    static int validate(const TcmuHBA::Config& c) {
        if (!c.info.size)
            LOG_ERROR_RETURN(EINVAL, -1, "device size must be nonzero");
        if (c.info.identity.empty())
            LOG_ERROR_RETURN(EINVAL, -1, "device identity must be non-empty");
        // The identity BECOMES the backstore dir name: sanitize() truncates into
        // bs_name, and a truncated name would not match the kernel's, so the HBA
        // could never match an ADDED to this device and the operator's enable
        // would hang. (It is also the tail of dev_config, read back into 256-byte
        // buffers -- 64 chars leaves that ample.)
        if (c.info.identity.size() >= BS_NAME_BUF)
            LOG_ERROR_RETURN(ENAMETOOLONG, -1, "device identity is too long for a tcmu backstore name (` bytes, max `)",
                             c.info.identity.size(), BS_NAME_BUF - 1);
        // the block size is the logical sector the device presents, 512..4096
        // (validate_info bounds the shift and checks the size against it);
        // start() sets it through the backstore's control file before enable,
        // and answers ENOTSUP when the kernel did not take it (see blk.h)
        if (validate_info(c.info, /*virtio=*/false) < 0)
            return -1;
        // Never derived from the identity: the tcm_loop WWN space is host-wide, so
        // two applications that chose the same identity under different HBAs would
        // compute the same WWN and hang their LUNs off one target.
        if (c.loopback_lun && c.loopback_wwn.empty())
            LOG_ERROR_RETURN(EINVAL, -1, "loopback_wwn is required when loopback_lun is set");
        if (c.loopback_wwn.size() >= WWN_BUF)
            LOG_ERROR_RETURN(ENAMETOOLONG, -1, "loopback_wwn is too long (` bytes, max `)",
                             c.loopback_wwn.size(), WWN_BUF - 1);
        return 0;
    }

    const BlkDevInfo& get_info() const override { return cfg.info; }

    // nullptr unless a tcm_loop LUN is attached and its /dev/sdX was resolved
    const char* get_device_node() override {
        return node_path[0] ? node_path : nullptr;
    }

    ~TcmuDeviceImpl() {
        // best-effort teardown for a serving OR detached device: bs_path is set
        // once start() registers and cleared only by a successful shutdown()
        if (started || bs_path[0])
            shutdown();
        // An ADDED this device claimed but never answered: it was constructed and
        // then abandoned, so start()'s DEFER never ran (a start() that ran at all
        // exchanged the id away, success and failure alike). Refuse it rather than
        // leave the operator's `echo 1 > enable` blocked until someone reaches for
        // reset_netlink -- the operator can retry against a successor.
        if (uint32_t id = link.added_id.exchange(0)) {
            LOG_WARN("tcmu device ` is going away with an unanswered ADDED (dev `); refusing it",
                     bs_name, id);
            tcmu_send_done(link.fam, TCMU_CMD_ADDED_DEVICE_DONE, id, -ENOSYS);
        }
        if (reg && registered)
            reg->unregister_link(&link);
        // do_shutdown() deliberately keeps the claim when destroy_backstore() fails --
        // an ENABLED backstore wearing a FREE tombstone is exactly what list_orphans()
        // and the HBA's initial_scan hand to the next adopter -- and a retry from here
        // can fail the same way. lock_fd is a plain member, so without this the fd and
        // its flock outlive the object until process exit, and since flock is per open
        // file description even this process's next acquire answers EWOULDBLOCK: every
        // later recovery sees a phantom owner and reports EBUSY. Serving has stopped on
        // every path that can still hold it (run_serve_stop joins the pump), so nothing
        // can reach the lock after this. devlock_release() is a no-op on -1, which leaves
        // the paths that already released it untouched. ublk's destructor does the same.
        release_lock();
        release_backend();
    }

    // Delete a backend this object owns and forget it either way. Callers are the
    // destructor, a successful shutdown() and a start() that is handed a DIFFERENT
    // backend -- see the guard at that call site for why a re-passed one must
    // survive it.
    void release_backend() {
        if (own_backend)
            delete backend;
        backend = nullptr;
        own_backend = false;
    }

    int start(fs::IFile* bk, bool ownership) override {
        if (started)
            LOG_ERROR_RETURN(EALREADY, -1, "tcmu device already started");
        // Construction refused the registration because another live device already
        // owns this backstore name (try_register_link). Serving needs that name, so
        // report the conflict the way a live owner's flock would -- EBUSY -- rather
        // than take over a backstore this device does not own.
        if (!registered)
            LOG_ERROR_RETURN(EBUSY, -1, "tcmu device ` does not own its backstore name; another device holds it", bs_name);
        if (!bk)
            LOG_ERROR_RETURN(EINVAL, -1, "backend IFile is null");

        // A backend a previous session owned and detach() kept. detach() cannot
        // release it itself: it is also the rollback path of a failed start, where
        // the caller keeps the backend, and shutdown() is the one that releases. So
        // this is the only place that can, and without it the two assignments below
        // drop the sole reference to a file this object promised to delete.
        //
        // `backend != bk` is what keeps that release from firing on the restart
        // detach(true) invites, namely start(A, true) -> detach(true) -> start(A,
        // true): detach() retains both backend and own_backend, so re-passing A is
        // the caller re-asserting ONE ownership rather than transferring a second
        // one. Deleting unconditionally here -- what this did -- freed A and then
        // stored the freed pointer straight back into backend as owned, so every
        // later probe and I/O used a dead object and shutdown()'s release deleted it
        // a second time. blk.h's contract is exactly one delete per owned backend,
        // and detach() is not one of its release points; it does not oblige a caller
        // to hand back a different object. nbd, vduse and vhost-user guard this way
        // already. A FAILED start() still hands the backend back to the caller,
        // because the failure path drops backend and own_backend without deleting.
        if (own_backend && backend && backend != bk)
            release_backend();

        // Only a device that served this registration before detach() can
        // still owe it a shutdown. Deriving a path for a first attempt gives
        // us no right to tear down a registration we could not adopt.
        const bool detached = bs_path[0] != '\0';
        backend = bk;
        own_backend = ownership;
        // Re-derive the configfs paths for each attempt. With loopback_lun
        // disabled wwn is empty and lb_path is never opened.
        snprintf(wwn, sizeof(wwn), "%s", cfg.loopback_wwn.c_str());   // bounded by validate()
        snprintf(bs_path, sizeof(bs_path), "%s/core/%s/%s", TARGET_ROOT, hba, bs_name);
        snprintf(lb_path, sizeof(lb_path), "%s/loopback/%s", TARGET_ROOT, wwn);
        lock_file_name(bs_name, lock_name, sizeof(lock_name));

        // What a failure of THIS attempt may undo is only what the attempt
        // acquires, and only once it holds the device's claim. A registration and
        // LUN that an earlier run left and detach() kept for this restart were here
        // before it, and a failed restart must leave them exactly as detach() did
        // -- in place, and still tracked here, for a later start() or shutdown()
        // to handle. Both are read from configfs under the claim, not from this
        // object's flags: `created` only says whether some run of this object made
        // the registration, and a restart that got past validate_existing() clears
        // it while the registration stays; `lun_attached` only says that some run
        // attached a LUN, and after detach() another server may have adopted the
        // device and shut it down, taking the LUN with it, while the flag stays --
        // so a restart that then rebuilds the LUN and fails part-way must undo its
        // own work rather than keep it as if it had been there. The registration's
        // read is the same one that decides between adopting and creating, so the
        // two cannot disagree.
        bool registration_kept = false, lun_kept = false;
        bool ok = false, claimed = false;
        link.starting = true;   // an ADDED arriving from here on is ours to answer
        // One may also have arrived BEFORE this start(): detach() keeps the
        // registration but frees the flock, so an operator re-enabling it hands the
        // event to the caller instead of getting an answer from the listener -- and
        // a caller that restarts THIS object already ran its constructor. Only a
        // nonzero id, so one the ctor claimed is not clobbered by a miss.
        if (uint32_t id = reg ? reg->take_added(bs_name) : 0)
            link.added_id = id;
        DEFER({
            int e = errno;
            link.starting = false;
            if (!ok) {
                if (claimed)
                    rollback(registration_kept, lun_kept);
                if (!detached || (claimed && !registration_kept)) {
                    bs_path[0] = '\0';
                    node_path[0] = '\0';
                    lun_attached = false;
                    created = false;
                }
                // Even a failure before server.start() can leave the old
                // session's pointer here. The caller can free bk immediately.
                server.backend = backend = nullptr;
                own_backend = false;
            }
            // answer the operator's blocked `echo 1 > enable` if the HBA handed
            // this device an ADDED: 0 only now that the ring is served, else the
            // failure errno so the operator's write fails with it
            tcmu_send_done(link.fam, TCMU_CMD_ADDED_DEVICE_DONE, link.added_id.exchange(0),
                           ok ? 0 : -(e ? e : EIO));
            errno = e;
        });

        if (acquire_lock() < 0)
            return -1;
        claimed = true;
        registration_kept = path_exists(bs_path);
        char lun_link[512];   // <lb_path>/tpgt_1/lun/lun_0/<bs_name>, as attach_lun() builds it
        snprintf(lun_link, sizeof(lun_link), "%s/tpgt_1/lun/lun_0/%s", lb_path, bs_name);
        lun_kept = cfg.loopback_lun && path_exists(lun_link);
        lun_attached = lun_kept;
        created = false;

        if (registration_kept) {
            if (validate_existing() < 0)
                return -1;
        } else if (create_backstore() < 0)
            return -1;

        // geometry: hw_block_size is the read-only view of what the kernel took;
        // it is 512 unless create_backstore() set another one and the kernel
        // accepted it. A kernel that ignored the option keeps 512, and a device of
        // another block size must not be served with 512: the backend would get
        // I/O the layer cannot serve. This readback is the only evidence of that
        // case, so ENOTSUP is raised here and nowhere before.
        uint64_t block = 0;
        if (cfg_read_block_size(bs_path, &block) < 0)
            return -1;
        server.block_size = (uint32_t)block;
        if (server.block_size != (1ul << cfg.info.sector_size_shift))
            LOG_ERROR_RETURN(ENOTSUP, -1, "this kernel keeps the tcmu block at ` bytes and cannot present `; serve the backend through an aligned adapter and ask for 512-byte blocks", server.block_size, 1ul << cfg.info.sector_size_shift);
        server.dev_size = cfg.info.size;
        server.num_lbas = cfg.info.size / server.block_size;
        server.backend = backend;
        snprintf(server.identity, sizeof(server.identity), "%s", cfg.info.identity.c_str());
        server.read_only = cfg.read_only;
        server.features = cfg.info.features;
        server.write_through = !(cfg.info.features & FEATURE_FLUSH);
        server.spin_us = cfg.spin_us;
        server.pending_capacity_ua = false;

        // discover the uio node (appears once the backstore is enabled)
        char node[64];
        if (find_uio(node, sizeof(node)) < 0)
            return -1;

        // SERVE THE RING BEFORE attaching the LUN: the attach triggers a SCSI
        // scan that blocks until a handler answers INQUIRY/READ CAPACITY
        if (server.start(node, cfg.queue_depth, cfg.pool, cfg.stack_size) < 0)
            return -1;

        if (cfg.loopback_lun && attach_lun() < 0)
            return -1;

        started = true;
        ok = true;
        // There is no handshake here that could decline a feature: the capability set
        // is published through the configfs attribs and the inquiry pages above, and a
        // failed publish is a failed start(). So what is in force is what was asked for
        // minus anything this transport does not offer -- which, for tcmu, is nothing.
        // An initiator that never sends UNMAP has chosen not to use a capability, not
        // negotiated it away.
        cfg.info.negotiated = cfg.info.features & cfg.info.offered;
        link.serving = true;   // the listener hands REMOVED events over from now on
        LOG_INFO("tcmu device started, ", VALUE(cfg.info.identity), VALUE(cfg.info.size),
                 make_named_value("bs_path", (const char*)bs_path), node, "loopback_lun=", (int)cfg.loopback_lun);
        return 0;
    }

    int detach(bool wait_pending) override {
        if (!started)
            return 0;
        // stop serving but KEEP the configfs registration + LUN so a later
        // start() (possibly another process) takes over and harvests the ring.
        server.run_serve_stop(/*flush=*/wait_pending);
        release_lock();
        started = false;
        link.serving = false;
        // the operator's rmdir/enable=0 is blocked on this: answer only now that
        // serving has stopped, since the kernel unregisters the uio right after
        tcmu_send_done(link.fam, TCMU_CMD_REMOVED_DEVICE_DONE, link.removed_id.exchange(0), 0);
        return 0;
    }

    // detach the LUN, stop serving, then destroy the registration. EBUSY if the
    // initiator still holds the device (the backstore rmdir refuses).
    //
    // Works from the detached state too (a prior detach() kept the registration
    // + LUN but stopped the pump): re-acquire the lock and restart the pump
    // first, because detaching the LUN makes the kernel's SCSI disk driver issue
    // its teardown commands (SYNCHRONIZE CACHE / START STOP UNIT) that only a
    // live pump answers. EBUSY from the lock means another live process took the
    // identity over -- leave its device alone.
    int shutdown() override {
        int r = do_shutdown();
        // blk.h's start() contract: an owned backend is deleted on shutdown, not
        // only by the destructor. The object outlives a shutdown() and the next
        // start() overwrites the pointer, so releasing it only at destruction leaks
        // the first backend. Gated on success because do_shutdown()'s failures leave
        // the backstore registered -- and a registration this server can re-serve
        // is a registration that still needs its backend. The destructor deletes it
        // once the object itself goes.
        if (r == 0)
            release_backend();
        return r;
    }

    int do_shutdown() {
        // An operator-driven removal: its rmdir/enable=0 is blocked inside the
        // kernel waiting for our answer, so do NOT re-serve to detach a LUN or
        // write to configfs -- that would deadlock against the very write we have
        // to unblock. Stop serving, answer, forget the registration (the operator
        // is destroying it; the LUN is already gone, since the kernel refuses to
        // remove a backstore a LUN still references).
        if (uint32_t id = link.removed_id.exchange(0)) {
            if (started) {
                // Stopped before the claim is released: run_serve_stop joins the pump
                // and waits out in_flight, and the flock is the only ownership test
                // there is, so handing it back first would advertise a free identity
                // while this object is still serving it.
                server.run_serve_stop(/*flush=*/true);
                release_lock();
                started = false;
            }
            link.serving = false;
            tcmu_send_done(link.fam, TCMU_CMD_REMOVED_DEVICE_DONE, id, 0);
            bs_path[0] = '\0';
            lun_attached = false;
            created = false;
            LOG_INFO("tcmu device ` removed by its operator", bs_name);
            return 0;
        }
        // answer a pending REMOVED on every path that leaves us not serving, so a
        // failure here cannot leave the operator's rmdir blocked forever
        DEFER(if (!started)
            tcmu_send_done(link.fam, TCMU_CMD_REMOVED_DEVICE_DONE, link.removed_id.exchange(0), 0));
        if (!started) {
            if (!bs_path[0])
                return 0;   // virgin, or already shut down: nothing tracked
            // Guarded on lock_fd: a previous shutdown() can have left this object
            // still holding the claim (see the failure path below), and flock is per
            // open file description, so acquiring again through a fresh open would
            // answer EWOULDBLOCK -- against ourselves -- and report the device as
            // held by another server.
            if (lock_fd < 0 && acquire_lock() < 0)
                return -1;
            char node[64];
            if (find_uio(node, sizeof(node)) < 0 ||
                server.start(node, cfg.queue_depth, cfg.pool, cfg.stack_size) < 0) {
                release_lock();
                return -1;
            }
            started = true;
            link.serving = true;
        }
        // remove the LUN FIRST while the server still answers the teardown
        // commands the initiator may send, then stop the ring
        if (lun_attached)
            detach_lun();
        server.run_serve_stop(/*flush=*/true);
        started = false;
        // BEFORE destroy_backstore(): our own disable/rmdir fires a REMOVED that
        // the listener must answer for us, since this vcpu is inside that write
        link.serving = false;
        // The claim outlives the teardown, not the serving. destroy_backstore() can
        // fail -- EBUSY when a LUN still references the backstore, or the node is
        // mounted -- and releasing the lock before it left an ENABLED backstore
        // wearing a FREE tombstone, which is exactly what list_orphans() and the
        // HBA's initial_scan hand to the next adopter: a fresh daemon would take over
        // a registration this one still owns and still has to remove. ublk orders it
        // the same way for the same reason (DEL_DEV, then release_lock: "the lock is
        // the only ownership test there is"), and this file's own rollback() already
        // destroys before releasing. On failure the claim stays held and the retry
        // above reuses it rather than re-acquiring.
        //
        // Holding it across the rmdir is safe against the listener: on_removed() reads
        // link.serving, which the line above already cleared, so it takes the
        // "nothing to stop" branch and answers the kernel without touching the lock.
        if (destroy_backstore() < 0)
            return -1;
        release_lock();
        bs_path[0] = '\0';  // registration gone: shutdown() is now idempotent
        return 0;
    }

    // Make the device's size new_size (the backend must already be enlarged --
    // blk.h contract). Declarative, and the answer to an operator-driven
    // RECONFIG: with one pending for this device, apply it and reply
    // RECONFIG_DEVICE_DONE -- a shrink or a misaligned size is vetoed with a
    // negative status, which fails the operator's write and leaves the old value
    // committed, because the kernel commits dev_size only after our reply.
    // Otherwise write dev_size ourselves; the HBA's listener recognizes the
    // resulting event by self_size and answers it, since THIS vcpu is blocked
    // inside the configfs write and could never answer itself. (No throwaway
    // subscription is needed for the ESRCH case: a TcmuHBA is always
    // subscribed.) Pends a one-shot UNIT ATTENTION so the initiator revalidates
    // its cached capacity; works from the detached state too.
    int resize(uint64_t new_size) override {
        if (!bs_path[0])
            LOG_ERROR_RETURN(ENODEV, -1, "tcmu resize: no registration (virgin or shut down)");
        uint64_t bs = server.block_size;
        uint64_t cur = cfg.info.size;
        int32_t veto = 0;
        if (new_size % bs)
            veto = -EINVAL;
        else if (new_size < cur)
            veto = -EINVAL;   // shrink: it would truncate the backend under us

        if (uint32_t id = link.reconfig_id.exchange(0)) {
            uint64_t want = link.pending_size.exchange(0);
            if (want != new_size) {   // a different request is waiting: leave it
                link.pending_size = want;
                link.reconfig_id = id;
                LOG_ERROR_RETURN(EBUSY, -1, "an operator reconfig of ` to ` is pending; answer that size first", bs_name, want);
            }
            if (!veto && new_size != cur)
                apply_size(new_size, bs);
            tcmu_send_done(link.fam, TCMU_CMD_RECONFIG_DEVICE_DONE, id, veto);
            if (veto)
                LOG_ERROR_RETURN(-veto, -1, "tcmu reconfig of ` vetoed: size ` (block `, cur `)",
                                 bs_name, new_size, bs, cur);
            return 0;
        }

        if (new_size % bs)
            LOG_ERROR_RETURN(EINVAL, -1, "resize size ` is not a multiple of the `-byte sector",
                             new_size, bs);
        if (new_size < cur)
            LOG_ERROR_RETURN(EINVAL, -1, "tcmu resize: shrink (` -> `) is rejected", cur, new_size);
        if (new_size == cur)
            return 0;
        link.self_size = new_size;
        DEFER(link.self_size = 0);
        char p[PATH_MAX];   // log as (const char*), never VALUE(): alog would emit all PATH_MAX bytes
        snprintf(p, sizeof(p), "%s/attrib/dev_size", bs_path);
        if (cfg_write_u64(p, new_size) < 0) {
            // no such attrib: the kernel predates the dev_size/reconfig support
            if (errno == ENOENT)
                LOG_ERROR_RETURN(ENOTSUP, -1, "tcmu resize needs the kernel's dev_size attrib (v4.13+), ",
                                 make_named_value("p", (const char*)p));
            return -1;   // already logged
        }
        apply_size(new_size, bs);
        LOG_INFO("tcmu device resized, ", VALUE(cfg.info.identity), VALUE(cur), VALUE(new_size));
        return 0;
    }

    void apply_size(uint64_t new_size, uint64_t bs) {
        server.num_lbas = new_size / bs;
        server.dev_size = new_size;
        cfg.info.size = new_size;
        server.pending_capacity_ua = true;
    }

    // ----- flock: the per-device liveness key for orphan detection -----

    int acquire_lock() {
        if (devlock_acquire(lock_dir, lock_name, &lock_fd) < 0) {
            if (errno == EBUSY)
                LOG_ERROR_RETURN(EBUSY, -1, "tcmu device ` is held by another live server", bs_name);
            return -1;   // devlock_acquire logged it
        }
        return 0;
    }
    void release_lock() {
        devlock_release(lock_fd);
        lock_fd = -1;
    }

    // ----- configfs create / validate / destroy -----

    int create_backstore() {
        char core[64], hba_dir[96];
        snprintf(core, sizeof(core), "%s/core", TARGET_ROOT);
        if (!path_exists(core))
            LOG_ERROR_RETURN(ENOENT, -1, "configfs target not mounted (missing `)", core);
        snprintf(hba_dir, sizeof(hba_dir), "%s/%s", core, hba);
        if (cfg_mkdir(hba_dir) < 0)
            return -1;
        if (cfg_mkdir(bs_path) < 0)
            return -1;
        created = true;

        char p[PATH_MAX], dev_config[256];
        // cannot truncate: DEV_CONFIG_PREFIX_BUF is chosen so the longest backstore
        // name still fits behind the prefix
        snprintf(dev_config, sizeof(dev_config), "%s%s", dev_config_prefix,
                 cfg.info.identity.c_str());
        // The per-backstore attribs are v4.13+. Older kernels take the same
        // information as an option string ("dev_config=... dev_size=...") written
        // to the LIO-generic `control` file, which this implementation does not
        // write -- so name the floor instead of failing with a bare ENOENT.
        // RHEL/CentOS 7.3-7.5 are exactly that shape despite already carrying the
        // v4.13+ uapi; 7.6+ has the full attrib set. See KERNEL FLOOR in blk.h.
        snprintf(p, sizeof(p), "%s/attrib/dev_config", bs_path);
        if (cfg_write(p, dev_config) < 0) {
            if (errno == ENOENT)
                LOG_ERROR_RETURN(ENOTSUP, -1, "no `: tcmu backstore attribs need kernel v4.13+", p);
            return -1;
        }
        snprintf(p, sizeof(p), "%s/attrib/dev_size", bs_path);
        if (cfg_write_u64(p, cfg.info.size) < 0) return -1;
        if (cfg.timeout != -1ul) {
            uint64_t secs = timeout_seconds(cfg.timeout);
            snprintf(p, sizeof(p), "%s/attrib/cmd_time_out", bs_path);
            if (cfg_write_u64(p, secs) < 0) return -1;
            // qfull_time_out is the restart-window knob: commands queue this long
            // while the daemon is down, covering an orderly restart. It exists only
            // since v4.19 (RHEL/CentOS 7.5+); before that qfull commands queue with
            // no timeout at all, so a missing attrib is weaker protection, not an
            // error.
            snprintf(p, sizeof(p), "%s/attrib/qfull_time_out", bs_path);
            if (cfg_write_u64(p, secs) < 0) {
                if (errno != ENOENT)
                    return -1;
                LOG_WARN("no ` (kernel older than v4.19): qfull commands wait without a timeout", p);
            }
        }
        if (cfg.info.features & FEATURE_FLUSH) {
            snprintf(p, sizeof(p), "%s/attrib/emulate_write_cache", bs_path);
            if (cfg_write_u64(p, 1) < 0) return -1;
        }
        // Opt out of the kernel's command-reply wait unless our HBA engaged the
        // protocol itself. The flag that arms those waits is MODULE-global -- any
        // daemon can raise it, and it has no getter -- while we only answer waits
        // we raised ourselves. Without this, another daemon's flag would make our
        // own `echo 1 > enable` below hang forever, uninterruptibly (and on RHEL,
        // whose tcmu_netlink_event waits for every command rather than only
        // ADDED, the later remove and resize writes as well). The attrib is
        // v4.15+ (RHEL/CentOS 7.6+); on v4.13/v4.14 -- and on RHEL 7.3-7.5,
        // which backported the protocol but not this attrib -- there is no
        // per-device opt-out and the caller's only protection is new_tcmu_hba's
        // defensive_reply (see blk.h).
        if (!kern_reply) {
            snprintf(p, sizeof(p), "%s/attrib/nl_reply_supported", bs_path);
            if (cfg_write(p, "-1") < 0) {
                if (errno != ENOENT)
                    return -1;
                LOG_WARN("no ` (kernel older than v4.15): this backstore cannot opt out of a foreign reply-mode daemon; pass defensive_reply=true to new_tcmu_hba if one may run on this host", p);
            }
        }

        if (cfg.info.sector_size_shift != 9) {
            // the control file takes comma-separated options; `hw_block_size=` is
            // among them on kernels that allow another block size, and a kernel
            // that does not know it ignores the line and the write succeeds --
            // start() reads hw_block_size back after enable to tell the two
            // apart. A failed write is therefore never that case: it is a real
            // error (or a missing control file, which no tcmu kernel has)
            snprintf(p, sizeof(p), "%s/control", bs_path);
            char opt[64];
            snprintf(opt, sizeof(opt), "hw_block_size=%llu\n",
                     1ull << cfg.info.sector_size_shift);
            if (cfg_write(p, opt) < 0) {
                if (errno != ENOENT)
                    return -1;
                LOG_ERROR_RETURN(ENOTSUP, -1, "no `: this kernel cannot set the tcmu block size, so a backend of 4 KiB units has to be served through an aligned adapter at 512-byte blocks", p);
            }
        }
        snprintf(p, sizeof(p), "%s/enable", bs_path);
        if (cfg_write(p, "1") < 0)
            return -1;
        return 0;
    }

    // attach to an existing registration: validate cfg.info against it (config
    // drift is a hard EINVAL)
    int validate_existing() {
        char p[PATH_MAX], b[256];
        snprintf(p, sizeof(p), "%s/attrib/dev_config", bs_path);
        if (cfg_read(p, b, sizeof(b)) < 0)
            return -1;
        if (cfg.adopt_external) {
            // an operator's backstore (targetcli/rtslib/overlaybd): dev_config is
            // theirs, so only the size is ours to validate
            LOG_INFO("adopting external tcmu backstore `, dev_config=", bs_name, b);
        } else {
            // dev_config is "<dev_config_prefix><identity>"
            size_t plen = strlen(dev_config_prefix);
            if (strncmp(b, dev_config_prefix, plen) != 0)
                LOG_ERROR_RETURN(EINVAL, -1, "backstore ` was not created by this HBA (dev_config=`); set adopt_external to serve an operator's backstore", bs_name, b);
            const char* ident = b + plen;
            if (strcmp(ident, cfg.info.identity.c_str()) != 0)
                LOG_ERROR_RETURN(EINVAL, -1, "identity drift: registration `, requested `",
                                 ident, cfg.info.identity);
        }
        snprintf(p, sizeof(p), "%s/attrib/dev_size", bs_path);
        uint64_t sz = cfg_read_u64(p, 0);
        if (sz != cfg.info.size)
            LOG_ERROR_RETURN(EINVAL, -1, "size drift: registration `, requested `", sz, cfg.info.size);
        uint64_t block = 0;
        if (cfg_read_block_size(bs_path, &block) < 0)
            return -1;
        if (block != (1ul << cfg.info.sector_size_shift))
            LOG_ERROR_RETURN(EINVAL, -1, "block size drift: registration `, requested `", block, 1ul << cfg.info.sector_size_shift);
        created = false;
        return 0;
    }

    // disable + rmdir the registration; EBUSY surfaces if a LUN still references it
    int destroy_backstore() {
        if (!bs_path[0] || !path_exists(bs_path)) {
            created = false;
            return 0;
        }
        // disable is best-effort: it may fail (e.g. the kernel already tore the
        // device down); the rmdir below is the real cleanup, so tolerate it
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/enable", bs_path);
        cfg_write_best(p, "0");
        if (::rmdir(bs_path) != 0) {
            int e = errno;
            if (e == EBUSY)
                LOG_ERROR_RETURN(EBUSY, -1, "tcmu backstore ` is still in use (LUN attached / mounted)", bs_name);
            LOG_ERRNO_RETURN(0, -1, "failed to rmdir backstore ", bs_path);
        }
        created = false;
        return 0;
    }

    // ----- uio discovery (sysfs scan; the genetlink path is P2) -----

    int find_uio(char* node, size_t n) {
        // the uio device appears when the backstore is enabled; poll briefly
        for (int i = 0; i < 3000; i++) {
            if (TcmuUio::find(hbanum, bs_name, node, n) == 0)
                return 0;
            photon::thread_usleep(1000);
        }
        LOG_ERROR_RETURN(ETIMEDOUT, -1, "uio device for backstore ` did not appear within 3s", bs_name);
    }

    // ----- tcm_loop LUN: makes a local /dev/sdX appear -----

    // The /dev/sdX of our tcm_loop LUN, resolved EXACTLY rather than by scanning
    // /sys/block for a matching SCSI vendor and size: the fabric's read-only
    // `address` attrib is "<host>:0:<tpgt>" (present since v4.13, like the rest
    // of our floor) and the loopback fabric's port link adds the scsi device at
    // (host, 0, tpgt, lun) -- and our LUN is always lun_0.
    //
    // It is NOT there the instant the LUN symlink returns. The kernel adds the
    // scsi device synchronously inside that write, but the disk registration --
    // and so the block/ link -- is handed to async work, and that work issues
    // READ CAPACITY, which this backstore's pump must answer. So poll ON the vcpu,
    // yielding to the pump, exactly as find_uio() does for the uio node. A
    // timeout costs the convenience getter only, never the export.
    void resolve_node() {
        node_path[0] = '\0';
        char p[PATH_MAX], addr[64];
        snprintf(p, sizeof(p), "%s/tpgt_1/address", lb_path);
        if (cfg_read(p, addr, sizeof(addr)) < 0)
            return;   // already logged, naming the path
        int host = -1, tpgt = -1;
        if (sscanf(addr, "%d:0:%d", &host, &tpgt) != 2) {
            LOG_ERROR("unparsable tcm_loop address ` in ", addr, p);
            return;
        }
        char blk[PATH_MAX];
        snprintf(blk, sizeof(blk), "/sys/bus/scsi/devices/%d:0:%d:0/block", host, tpgt);
        for (int i = 0; i < 3000; i++) {
            if (DIR* d = ::opendir(blk)) {
                DEFER(::closedir(d));
                struct dirent* e;
                while ((e = ::readdir(d))) {
                    if (e->d_name[0] == '.')
                        continue;
                    // a kernel disk name is at most DISK_NAME_LEN-1 = 31 chars so
                    // this never truncates; the precision just tells the compiler
                    // so (dirent declares d_name as char[256])
                    snprintf(node_path, sizeof(node_path), "/dev/%.*s",
                             (int)sizeof(node_path) - 6, e->d_name);
                    return;
                }
            }
            photon::thread_usleep(1000);
        }
        LOG_WARN("no block device appeared under ` within 3s; the tcmu block node stays unknown (the export itself is unaffected)", blk);
    }

    int attach_lun() {
        char tpgt[352], lun0[384], link[512];   // chained: lb_path/tpgt_1/lun/lun_0/<bs_name>
        snprintf(tpgt, sizeof(tpgt), "%s/tpgt_1", lb_path);
        snprintf(lun0, sizeof(lun0), "%s/lun/lun_0", tpgt);
        snprintf(link, sizeof(link), "%s/%s", lun0, bs_name);
        if (path_exists(link)) {   // already attached (e.g. re-start after detach)
            lun_attached = true;
            resolve_node();
            return 0;
        }
        // The LUN symlink makes the kernel add the scsi device synchronously inside
        // the syscall, issuing an INQUIRY this backstore's pump must answer -- so the
        // whole sequence runs off the vcpu (run_off_vcpu). Flag attached eagerly: a
        // partial failure is still unwound by rollback(). Pump is alive (server.start
        // ran before attach_lun).
        lun_attached = true;
        int ret = run_off_vcpu([&]() -> int {
            // Fabric dirs are USERSPACE-created on all supported kernels:
            // loading the module only lists the fabric, and mkdir
            // target/loopback triggers the configfs make_group that
            // materializes it (this is what rtslib/targetcli have always
            // done). EEXIST = a previous attach left it in place.
            char fab[288];
            snprintf(fab, sizeof(fab), "%s/loopback", TARGET_ROOT);
            if (cfg_mkdir(fab) < 0) return -1;
            if (cfg_mkdir(lb_path) < 0) return -1;
            if (cfg_mkdir(tpgt) < 0) return -1;
            char nx[PATH_MAX];
            snprintf(nx, sizeof(nx), "%s/nexus", tpgt);
            if (cfg_write(nx, wwn) < 0) return -1;
            if (cfg_mkdir(lun0) < 0) return -1;
            if (::symlink(bs_path, link) != 0)
                LOG_ERRNO_RETURN(0, -1, "failed to link backstore into tcm_loop lun ", link);
            return 0;
        });
        if (ret == 0)
            resolve_node();
        return ret;
    }

    // teardown reverse of attach_lun: rm symlink -> rmdir lun_0 -> rmdir tpgt_1
    // -> rmdir <wwn>. The lun/ dir cannot be rmdir'd directly (it goes with tpgt_1).
    void detach_lun() {
        char tpgt[352], lun0[384], link[512];   // same chain as attach_lun
        snprintf(tpgt, sizeof(tpgt), "%s/tpgt_1", lb_path);
        snprintf(lun0, sizeof(lun0), "%s/lun/lun_0", tpgt);
        snprintf(link, sizeof(link), "%s/%s", lun0, bs_name);
        // Unlinking the LUN tears down the scsi device, and the kernel's disk
        // remove path issues SYNCHRONIZE CACHE / START STOP UNIT that the pump
        // must answer, so keep the teardown off the vcpu like attach_lun. Pump is alive
        // here (shutdown/rollback both call detach_lun before server.stop).
        run_off_vcpu([&]() -> int {
            ::unlink(link);
            ::rmdir(lun0);
            ::rmdir(tpgt);
            ::rmdir(lb_path);
            return 0;
        });
        lun_attached = false;
        node_path[0] = '\0';   // the scsi device went with the LUN link
    }

    // ----- rollback: unwind to the virgin state so start() is retryable -----

    // Undo only this attempt's work. start() decides whether the existing
    // registration belongs to this object once the pump has been stopped.
    void rollback(bool keep_registration, bool keep_lun) {
        if (lun_attached && !keep_lun)
            detach_lun();
        // Serving stops before either of the two below can run: destroy_backstore() would
        // pull the registration out from under a live pump, and release_lock() would hand
        // the identity to a second server. The guard only keeps a device that never served
        // from walking serve_stop's empty paths.
        if (server.pump_th || server.uio.fd >= 0)
            server.run_serve_stop(true);
        if (created && !keep_registration)
            destroy_backstore();
        release_lock();
    }
};

// ----------------------------------------------------------------------------
// TcmuHBAImpl: one configfs HBA (blk.h has the API). A dedicated LISTENER
// vcpu owns the genetlink subscription and does one of two things with an event:
//   - it belongs to a device of this HBA: answer the kernel itself and do
//     NOT queue it. These are the self-inflicted ones -- our own `echo 1 >
//     enable` in start() and our own resize() dev_size write both block the
//     CALLING vcpu inside a configfs write, so nothing on that vcpu could ever
//     send the *_DONE that unblocks it.
//   - otherwise: queue it for wait_for_event(). The caller maps dev_config to a
//     backend, serves it through new_device(), and answers the kernel from there
//     (start/detach/shutdown/resize), so no callback and no resolver is needed.
// Two genl sockets on this vcpu: lsk only listens (subscribed), rsk only
// transacts (SET_FEATURES and the auto-answers) -- a reply transact on the
// listener could swallow a co-arriving notification, because transact() drops
// messages with a non-matching sequence number. Device-side answers use their
// own short-lived socket (tcmu_send_done), so a device may run on any vcpu.
// ----------------------------------------------------------------------------

struct TcmuHBAImpl : TcmuHBA {
    // log as (const char*), never VALUE(): alog would emit all 32 bytes
    char subtype[32] = {};        // the configfs HBA dir under target/core/
    char hbanum[32] = {};         // subtype after "user_"
    char dev_config_prefix[DEV_CONFIG_PREFIX_BUF] = {};   // the dev_config ownership tag
    // The HBA's one and only scope: list_orphans() and on_added() probe it, and
    // the devices new_device() builds claim their tombstones in it. new_tcmu_hba()
    // requires it and bounds it, so the copy cannot truncate.
    ScopeDir lock_dir;
    std::thread vcpu_thread;
    // the listener vcpu's two handshakes, one signal each: it publishes state
    // then signals started, and signals exited as its very last act -- after
    // vcpu_fini, from a plain std thread, which semaphore::signal supports
    photon::semaphore started_sem{0}, exited_sem{0};
    // the device registry and the ADDED hand-over table; both vcpus touch it
    TcmuRegistry reg;
    int fam = 0;                // TCM-USER family id, valid process-wide
    std::atomic<int> state{0};                  // 0 starting, 1 running, <0 = -errno
    bool netlink_reply = false;   // engage the kernel's module-global reply protocol
    bool defensive_reply = false; // answer our own HBA's events even though we did
                                  // NOT engage that protocol -- the only protection
                                  // on v4.13/v4.14, which lack the per-backstore
                                  // nl_reply_supported opt-out we otherwise use
    std::atomic<bool> stop_req{false};
    bool reply_mode = false;                    // we raised the kernel global; restore it
    bool draining = false;                      // listener loop exited: refuse, do not queue

    // events queued for wait_for_event(): produced on this vcpu, consumed on the
    // caller's (photon::semaphore signals across vcpus, one signal per event)
    photon::spinlock q_lock;
    std::deque<TcmuHBA::Event> q;
    photon::semaphore q_sem;

    // The subtype is required and bounded by new_tcmu_hba(). An over-long subtype
    // leaves hbanum empty, which start() rejects: a truncated copy would silently
    // claim a different HBA directory.
    TcmuHBAImpl(const char* st, const char* prefix, const char* ld, bool reply,
                bool defensive)
        : lock_dir(ld), netlink_reply(reply), defensive_reply(defensive) {
        if (snprintf(subtype, sizeof(subtype), "%s", st) < (int)sizeof(subtype) &&
            strncmp(subtype, "user_", 5) == 0 && subtype[5])
            strcpy(hbanum, subtype + 5);
        snprintf(dev_config_prefix, sizeof(dev_config_prefix), "%s", prefix);
    }

    // Devices are the caller's, not ours: they outlive nothing here, but a device
    // that outlives its HBA must not call into it, so orphan them all.
    ~TcmuHBAImpl() {
        stop();
        SCOPED_LOCK(reg.reg_lock);
        for (auto& kv : reg.devs)
            TcmuDeviceImpl::orphan(kv.second);
        reg.devs.clear();
        reg.pending_added.clear();   // their dev_ids die with this subscription
    }

    // ----- TcmuHBA API (caller's vcpu) -----

    int wait_for_event(TcmuHBA::Event* out, Timeout tmo) override {
        if (!out)
            LOG_ERROR_RETURN(EINVAL, -1, "tcmu wait_for_event needs an output event");
        if (q_sem.wait_interruptible(1, tmo) < 0)
            LOG_ERRNO_RETURN(0, -1, "no tcmu event");   // ETIMEDOUT on expiry, EINTR if interrupted
        SCOPED_LOCK(q_lock);
        if (q.empty())
            LOG_ERROR_RETURN(ENOENT, -1, "tcmu event queue is empty after a wakeup");
        *out = q.front();
        q.pop_front();
        return 0;
    }

    // Enumerate this HBA's orphaned devices: a photon backstore registration
    // exists under the HBA and no live server holds its flock. The returned
    // identity is the recovery key. features cannot be reconstructed from
    // configfs and is left 0 -- the recovering caller supplies the backend's
    // real feature set. read_only cannot be reconstructed either, and that gap
    // is the more dangerous of the two: see the descriptor fill below.
    std::vector<BlkDevInfo> list_orphans() override {
        std::vector<BlkDevInfo> ret;
        const size_t plen = strlen(dev_config_prefix);
        char hba[384];   // TARGET_ROOT/core/<subtype>
        snprintf(hba, sizeof(hba), "%s/core/%s", TARGET_ROOT, subtype);
        DIR* hd = opendir(hba);
        if (!hd)
            return ret;   // target not mounted, or no such HBA: no orphans
        DEFER(closedir(hd));
        struct dirent* be;
        while ((be = readdir(hd))) {
            if (be->d_name[0] == '.') continue;
            // Each entry is read through its own directory descriptor, opened off the
            // one opendir() holds, so the attributes below are literal names. The HBA
            // directory also carries attribute FILES (hba_info/hba_mode), which
            // O_DIRECTORY refuses -- the S_ISDIR test this used to do by stat().
            int bd = ::openat(dirfd(hd), be->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (bd < 0) continue;
            DEFER(::close(bd));
            char b[256];
            if (cfg_read_at(bd, "attrib/dev_config", b, sizeof(b)) < 0) continue;
            // an operator's device, not ours
            if (strncmp(b, dev_config_prefix, plen) != 0) continue;
            const char* identity = b + plen;
            // probe the flock: free => no live server => orphan. Read-only open,
            // no O_CREAT: a query must not create files.
            char name[80];
            TcmuDeviceImpl::lock_file_name(identity, name, sizeof(name));
            int lf = devlock_free(lock_dir, name);
            if (lf == 0)
                continue;   // the flock attempt failed -- normally a live server's
                            // hold, so skipping is routine and deliberately silent
            if (lf < 0) {
                // Ours: what reaches here passed the dev_config filter above,
                // and the filter is that guarantee, not the directory, which
                // holds foreign entries too. A real orphan always has its file
                // (acquire_lock precedes create_backstore in start(), and
                // release never unlinks), so -1 does not mean "not ours" -- only
                // that this caller could not use the file, and devlock_free
                // never inspects errno: a 0600 tombstone is unreadable by a
                // caller that is neither its owner nor root (nor equivalent
                // capability). The consequence is bounded -- THIS scan cannot
                // report the device. Recovery is not lost by it: initial_scan
                // gates on enable, and the dev_config it also reads gates on
                // whether the read succeeds, not on what it says. initial_scan
                // treats -1 at its probe as not held, so an unusable tombstone
                // does not by itself drop the entry; adoption opens the file to
                // write, and devlock_acquire logs that open's failure. No other
                // devlock_free call in this file warns about -1; each turns it
                // into an answer of its own.
                LOG_WARN("tcmu backstore ` is ours but its tombstone is missing or unopenable, so it cannot be reported as an orphan",
                         identity);
                continue;
            }
            BlkDevInfo info;
            info.identity = identity;
            info.size = cfg_read_u64_at(bd, "attrib/dev_size", 0);
            uint64_t block;
            if (cfg_read_block_size_at(bd, "attrib/hw_block_size", &block) < 0)
                continue;
            info.sector_size_shift = (uint8_t)__builtin_ctzll(block);
            info.features = 0;
            // read_only stays at its DEFAULT (false) because there is nothing here to
            // read it from. tcmu's write-protect is TcmuServer::read_only: start()
            // takes it from cfg.read_only and only the SCSI emulation ever consults it
            // (WRITE, UNMAP and WRITE SAME answer DATA PROTECT / WRITE PROTECTED, and
            // MODE SENSE sets the WP bit). No configfs attrib carries it, so a backstore
            // directory holds no trace of it -- unlike ublk, whose registration records
            // READ_ONLY and whose list_orphans() therefore fills the field.
            //
            // The consequence, plainly: this transport grades its adoption
            // IdentityAndSize and validate_existing() checks only dev_config's identity
            // and dev_size, so adopting a READ-ONLY orphan through the documented recipe
            // -- Config(record) -> new_device() -> start(backend) -- SUCCEEDS and then
            // serves it writable. The descriptor said false, BlkConfig seeded
            // cfg.read_only from it, and server.read_only is the only thing the
            // handlers ask. Nothing refuses and nothing logs a drift, because from this
            // device's side there is no drift to see: the registration it validated
            // against never held the fact.
            //
            // So a caller that exports read-only tcmu backstores has to retain that fact
            // OUT OF BAND -- its own record keyed by identity, exactly as it must for
            // features above -- and write it back into info.read_only before building
            // the config. Opening the backend O_RDONLY is a second line of defence and
            // not a substitute: it turns writes into failures (EROFS, which emul_write
            // reports as WRITE PROTECTED, and a failed zero_fill for UNMAP/WRITE SAME)
            // rather than into the up-front refusals a write-protected device gives.
            ret.push_back(info);
        }
        return ret;
    }

    // Remove one orphan: the configfs registration, then the tombstone that
    // stands for it. Both names come from the derivation the device itself uses --
    // sanitize() for the backstore directory, TcmuDeviceImpl::lock_file_name() for
    // the tombstone, the one definition of that mapping the device and the HBA
    // share so the two cannot drift apart. Nothing here spells a path out of
    // orphan.identity, which is caller-supplied and names something to DELETE;
    // sanitize() is what makes that safe, mapping every character outside
    // [alnum . _ -] to '_' so a '/' cannot survive into the path. sanitize() does
    // allow '.', which is why "." and ".." are rejected separately below -- they
    // are complete path components, not names.
    //
    // The flock is probed again rather than trusted from the listing, because a
    // caller's BlkDevInfo can predate another daemon adopting the registration --
    // the window this call exists to close. A probe that cannot read the tombstone
    // counts as not held, which is what initial_scan does at this same probe
    // before handing a backstore over for ADOPTION; destroying is the weaker of
    // the two actions, so it does not get the stricter rule.
    //
    // Registration first, tombstone second -- the order shutdown() tears down in.
    // The other way round would delete the tombstone of a backstore the kernel
    // then refused to rmdir, and a registration whose tombstone is missing is one
    // list_orphans() skips, so that failure would be invisible to every later
    // scan. This way round a tombstone that turns out not to be a file leaves the
    // orphan recovered and reports the litter's path instead.
    //
    // Runs on the caller's vcpu, like list_orphans() and destroy_backstore(): the
    // disable/rmdir fires a REMOVED that this HBA's listener answers for a
    // backstore no device is registered against, so the write cannot block here.
    // Nor can it block after stop(), which restores the kernel's reply global to 0
    // and so stops the kernel waiting on userspace at all.
    int destroy_orphan(const BlkDevInfo& orphan) override {
        if (orphan.identity.empty())
            LOG_ERROR_RETURN(EINVAL, -1, "tcmu destroy_orphan needs a non-empty identity");
        // validate()'s bound, for validate()'s reason: the identity BECOMES the
        // backstore directory name and sanitize() truncates it at 64 bytes, so a
        // longer one would name the PREFIX's backstore and destroy that instead of
        // what the caller asked for. The errno is this API's uniform vocabulary
        // rather than validate()'s ENAMETOOLONG, because a caller recovers across
        // four transports with one loop.
        if (orphan.identity.size() >= TcmuDeviceImpl::BS_NAME_BUF)
            LOG_ERROR_RETURN(EINVAL, -1, "tcmu identity is too long for a backstore name (` bytes, max `): ",
                             orphan.identity.size(), TcmuDeviceImpl::BS_NAME_BUF - 1, orphan.identity);
        char bs_name[TcmuDeviceImpl::BS_NAME_BUF];
        sanitize(bs_name, sizeof(bs_name), orphan.identity.c_str());
        // sanitize() maps '/' to '_', so no separator survives -- but it allows
        // '.', and "." / ".." are whole path components on their own. Left alone
        // they would name this HBA's own directory and its PARENT, both of which
        // exist, so the rmdir below would be aimed at configfs itself rather than
        // at a backstore. Rejected here rather than by the charset, because the
        // charset is right for every other name.
        if (!strcmp(bs_name, ".") || !strcmp(bs_name, ".."))
            LOG_ERROR_RETURN(EINVAL, -1, "tcmu identity ` is a path component, not a backstore name", bs_name);
        char bs_path[384];   // TARGET_ROOT/core/<subtype>/<bs_name>
        snprintf(bs_path, sizeof(bs_path), "%s/core/%s/%s", TARGET_ROOT, subtype, bs_name);
        char lock[80];
        TcmuDeviceImpl::lock_file_name(bs_name, lock, sizeof(lock));
        int lf = devlock_free(lock_dir, lock);
        if (lf == 0)
            LOG_ERROR_RETURN(EBUSY, -1, "tcmu backstore `: tombstone locked, normally by a live server; leaving it alone", bs_name);
        if (!path_exists(bs_path)) {
            // No registration, so there is no orphan to recover. lf still tells the
            // two remaining cases apart: a tombstone outliving its registration is
            // our own litter and goes with it, while one this call cannot use --
            // absent, or there and not openable by this caller, which devlock_free
            // does not tell apart -- is reported as no such backstore, and nothing
            // is removed.
            //
            // The probe stays, and it stays FIRST, because it is the only thing here
            // that can give that ENOENT: devlock_acquire is two-valued and its own
            // open(O_CREAT) collapses "absent" into success, so classifying with the
            // claim would plant a tombstone for a backstore that never existed, take
            // it out again and report success about nothing. What the probe cannot do
            // is AUTHORISE the removal below, which is what the claim is for.
            if (lf < 0)
                LOG_ERROR_RETURN(ENOENT, -1, "no tcmu backstore ` under this HBA, and no tombstone for it that this call could use", bs_name);
            // CLAIM, and hold it across the absence recheck and the unlink -- the
            // present branch below gives the mechanism in full, and it is the same
            // one: the probe takes the flock and gives it back before returning, and
            // the inode is not stable, because devlock_acquire's open(O_CREAT) is on
            // every starter path (acquire_lock). So what devlock_unlink then removes
            // BY PATH is whatever stands there when it runs -- a concurrent starter's
            // fresh lock file rather than the litter this call classified -- and a
            // later claimant locks a new inode while that starter keeps an fd on the
            // unlinked one. The backstore the starter goes on to enable then has an
            // ownership record no orphan scan can reach: list_orphans() skips a
            // registration whose tombstone is missing.
            //
            // No EISDIR fall-through here, unlike the present branch, and the
            // asymmetry is the reason rather than a preference. There, a registration
            // has already been destroyed when the directory is met, so the recovery
            // itself succeeded and blk.h pins that order for tcmu -- the EISDIR only
            // says the lock directory needs a human. Here there is nothing to
            // recover, so there is no order to pin and no success the exception could
            // preserve: this branch's only work is removing our own litter, a
            // directory at that path is not our litter, and devlock_unlink refuses one
            // on exactly that reasoning (utils.h: unlink(), never remove()). So the
            // acquire's EISDIR propagates as the failure it is, one step earlier than
            // the unlink's and with no file created -- and it is the same errno this
            // branch answered before the claim existed, so what a caller sees did not
            // change.
            int absent_fd = -1;
            if (devlock_acquire(lock_dir, lock, &absent_fd) < 0) {
                if (errno == EBUSY)
                    LOG_ERROR_RETURN(EBUSY, -1, "tcmu backstore ` has no registration yet, but its tombstone was claimed while this call was reaching it", bs_name);
                return -1;   // devlock_acquire logged it, EISDIR included
            }
            // Dropped on every exit below, errno preserved for the reason the present
            // branch gives: devlock_release() calls flock() and close(), and either
            // can set errno.
            DEFER({ int e = errno; devlock_release(absent_fd); errno = e; });
            // The load-bearing half, and it has to be AFTER the claim: a starter's
            // configfs `enable` can land in the window this claim just closed, and so
            // can an operator's targetcli backstore, which takes no tombstone of ours
            // at all. Without the recheck this call would unlink the tombstone of a
            // registration that now exists and report success about a backstore it
            // never touched, leaving that registration unreportable by every later
            // scan. Refused rather than destroyed: this branch has written nothing to
            // configfs, and a caller that retries reaches the branch below, which does
            // the whole teardown under the same claim.
            //
            // EBUSY, which blk.h's paragraph for THIS call defines as "the
            // live-identity refusal ... a server may have adopted the registration
            // since" -- exactly what was just observed -- and which is also what the
            // leading probe answers for the same hazard met a few instructions
            // earlier. ublk's and vduse's absent branches answer the same errno for
            // the same recheck, so one hazard class has one answer across all three.
            if (path_exists(bs_path))
                LOG_ERROR_RETURN(EBUSY, -1, "tcmu backstore ` was registered while this call was claiming its tombstone; leaving both alone", bs_name);
            // Unlinked while the claim is still held -- the release is deferred to
            // scope exit, after this statement -- so what goes is provably the
            // tombstone this call opened, not one a starter created in between.
            //
            // And this unlink stays, where nbd and vhost-user refuse an occupied path
            // with EEXIST instead of probing and deleting. That ruling does not
            // transfer: a socket node is the PEER's artifact, so refusing it costs
            // nothing, while a tombstone is our own orphan-discovery record and
            // destroy_orphan() is a public API whose documented job is to remove it.
            // Refusing here would strand our litter forever, and every later scan
            // would keep reporting a backstore that is gone.
            if (devlock_unlink(lock_dir, lock) < 0)
                return -1;   // devlock_unlink logged it
            return 0;
        }
        // Claim the tombstone for the whole of the teardown that follows.
        //
        // devlock_free above is a PROBE: it takes the flock and drops it before
        // returning, so between it and the rmdir below a successor daemon can claim
        // this identity and register its own backstore. What this function would then
        // tear down is the successor's -- it would rmdir a live registration and
        // unlink the lock file that holder is sitting on, and since devlock_unlink
        // removes by path, the successor's next devlock_acquire lands on a NEW inode:
        // two processes each holding a successful exclusive lock on the same name.
        // The backstore-only configuration has nothing else to catch that; configfs
        // answers EBUSY on an rmdir only while a LUN symlink references the backstore
        // (s_dependent_count), so with no tcm_loop LUN attached the kernel guards
        // nothing. ublk, vduse and vhost-user all hold their claim across destructive
        // cleanup. This was the one that probed.
        //
        // EISDIR falls through UNCLAIMED, deliberately. devlock_free reads a directory
        // standing in for the tombstone as free -- open(O_RDONLY) and flock both
        // succeed on a directory fd -- while devlock_acquire refuses one, because
        // O_CREAT|O_RDWR on a directory is EISDIR. Claiming unconditionally would
        // therefore turn "an operator put a directory in the lock dir" into a refusal
        // to remove the registration, and blk.h's contract for this call, which
        // test-tcmu.cpp pins, is that the registration goes first and the EISDIR is
        // reported afterwards. Leaving it unclaimed costs nothing: a directory is not
        // a tombstone any daemon can claim, so there is no successor to race with.
        int claim_fd = -1;
        if (devlock_acquire(lock_dir, lock, &claim_fd) < 0 && errno != EISDIR) {
            if (errno == EBUSY)
                LOG_ERROR_RETURN(EBUSY, -1, "tcmu backstore ` was claimed between the probe and here; leaving it alone", bs_name);
            return -1;   // devlock_acquire logged it
        }
        // Preserve errno across the release: every return below has already decided
        // what the caller sees, and flock/close inside devlock_release would clobber it.
        DEFER({ int e = errno; devlock_release(claim_fd); errno = e; });
        // disable is best-effort exactly as in destroy_backstore(): the kernel may
        // already have torn the device down, and the rmdir is the real cleanup.
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/enable", bs_path);
        cfg_write_best(p, "0");
        // ENOENT means it went away between the existence check and here, which is
        // the goal state rather than a failure.
        if (::rmdir(bs_path) != 0 && errno != ENOENT) {
            int e = errno;
            if (e == EBUSY)
                LOG_ERROR_RETURN(EBUSY, -1, "tcmu backstore ` is still in use: a LUN references it", bs_name);
            LOG_ERRNO_RETURN(0, -1, "failed to rmdir the tcmu backstore ", bs_path);
        }
        // The registration is already gone at this point, so a refusal here --
        // EISDIR on a directory somebody put in the lock dir, which is operator
        // state and is never removed on the operator's behalf -- is reported
        // rather than smoothed over into a success.
        if (devlock_unlink(lock_dir, lock) < 0)
            return -1;   // devlock_unlink logged it
        return 0;
    }

    IBlkDevice* new_device(const TcmuHBA::Config& cfg) override {
        if (TcmuDeviceImpl::validate(cfg) < 0)
            return nullptr;
        return new TcmuDeviceImpl(&reg, fam, subtype, dev_config_prefix, netlink_reply,
                                  lock_dir, cfg);
    }

    int deny(const TcmuHBA::Event& ev, int err) override {
        uint8_t done = tcmu_done_cmd(ev.kind);
        if (!done)
            LOG_ERROR_RETURN(EINVAL, -1, "bad tcmu event kind ", (int)ev.kind);
        // a refused ADDED must not stay claimable: a device built later for the
        // same name would answer it a second time, and the kernel may have
        // recycled that dev_id onto another backstore by then
        if (ev.kind == TcmuHBA::EventKind::ADDED)
            reg.forget_added(ev.bs_name, ev.dev_id);
        // Clear any claim the device holds on the refused event's dev_id, under the
        // registry lock (with_link): the device must not answer an event we just
        // refused. Atomics only -- deny() runs on the caller's vcpu while the
        // listener may hold reg_lock, and nothing may log or block under it.
        reg.with_link(ev.bs_name, [&](TcmuLink& l) {
            if (ev.kind == TcmuHBA::EventKind::ADDED && l.added_id.load() == ev.dev_id)
                l.added_id = 0;
            if (ev.kind == TcmuHBA::EventKind::RECONFIG && l.reconfig_id.load() == ev.dev_id) {
                l.reconfig_id = 0;
                l.pending_size = 0;
            }
        });
        return tcmu_send_done(fam, done, ev.dev_id, err ? -abs(err) : -ENOSYS);
    }

    // ----- queue -----

    void queue(const TcmuHBA::Event& ev) {
        {
            SCOPED_LOCK(q_lock);
            q.push_back(ev);
        }
        q_sem.signal(1);   // wakes the consumer on its own vcpu
    }

    // Hand an event to the caller -- unless we are draining: after the listen
    // loop exits nobody will ever consume the queue, so refuse it instead. A
    // queued-but-unread event would leave the operator's configfs write blocked
    // forever (recoverable only via reset_netlink), while -ENOSYS fails it
    // cleanly and the operator can retry against a successor.
    bool deliver(GenlSock& rsk, const TcmuHBA::Event& ev) {
        if (draining) {
            reply_done(rsk, fam, tcmu_done_cmd(ev.kind), ev.dev_id, -ENOSYS);
            return false;
        }
        queue(ev);
        return true;
    }

    static uint8_t tcmu_done_cmd(TcmuHBA::EventKind kind) {
        switch (kind) {
        case TcmuHBA::EventKind::ADDED:    return TCMU_CMD_ADDED_DEVICE_DONE;
        case TcmuHBA::EventKind::REMOVED:  return TCMU_CMD_REMOVED_DEVICE_DONE;
        case TcmuHBA::EventKind::RECONFIG: return TCMU_CMD_RECONFIG_DEVICE_DONE;
        }
        return 0;
    }

    // ----- lifecycle -----

    // 0 on success, -errno on failure (already logged), with the vcpu joined so
    // that the caller may safely delete this object
    int start() {
        if (!hbanum[0])
            LOG_ERROR_RETURN(EINVAL, -EINVAL, "tcmu subtype ` must name a TCM-USER configfs HBA directory, of the form user_<N>", subtype);
        vcpu_thread = std::thread([this] { vcpu_main(); });
        started_sem.wait(1);
        int st = state.load();
        if (st < 0) {
            join();   // already exited: instant
            LOG_ERROR_RETURN(-st, st, "failed to start the tcmu HBA's listener vcpu");
        }
        LOG_INFO("tcmu HBA started, ", make_named_value("subtype", (const char*)subtype),
                 "netlink_reply=", (int)netlink_reply, "defensive_reply=", (int)defensive_reply);
        return 0;
    }

    void stop() {
        stop_req = true;
        join();
    }

    void join() {
        if (!vcpu_thread.joinable())
            return;   // never spawned (start() failed early), or already joined
        exited_sem.wait(1);   // already exited: the join itself is instant
        vcpu_thread.join();
    }

    void vcpu_main() {
        DEFER(exited_sem.signal(1));   // registered first, so it runs last
        photon::vcpu_init();
        DEFER(photon::vcpu_fini());
        if (photon::fd_events_init(photon::INIT_EVENT_EPOLL) < 0) {
            int e = errno ? errno : EIO;
            LOG_ERROR("failed to init the tcmu HBA's event engine");
            return publish(-e);
        }
        DEFER(photon::fd_events_fini());

        GenlSock lsk, rsk;
        if (lsk.sk < 0 || rsk.sk < 0) {
            int e = errno ? errno : EIO;
            LOG_ERROR("failed to create the tcmu genetlink sockets, ", ERRNO());
            return publish(-e);
        }
        fam = lsk.resolve_family(TCMU_GENL_FAMILY);
        if (fam < 0) { publish_errno(); return; }
        int grp = lsk.resolve_mcast_group(TCMU_GENL_FAMILY, TCMU_MCGRP_CONFIG);
        if (grp < 0) { publish_errno(); return; }
        if (lsk.tune_for_notifications() < 0 || lsk.subscribe((uint32_t)grp) < 0) {
            publish_errno();
            return;
        }
        // the reply protocol is module-global; engaging it makes every tcmu
        // configure/remove/reconfig on the host wait for a *_DONE (see blk.h)
        if (netlink_reply) {
            if (set_reply_supported(rsk, fam, 1) < 0) { publish_errno(); return; }
            reply_mode = true;
        }
        // subscribe BEFORE the scan: an ADDED racing the scan lands in the socket
        // buffer, and the flock probe keeps a double report benign
        initial_scan();
        publish(1);

        while (!stop_req.load(std::memory_order_acquire)) {
            if (photon::wait_for_fd_readable(lsk.sk, 50 * 1000) < 0) {
                if (errno == ETIMEDOUT)
                    continue;   // the stop tick
                LOG_ERROR("tcmu HBA netlink wait failed, ", ERRNO());
                break;
            }
            int n = lsk.recv_notifications([&](uint16_t f, uint8_t cmd, const char* a, size_t al) {
                if (f == (uint16_t)fam)
                    on_event(rsk, cmd, a, al);
            });
            if (n < 0)
                LOG_ERROR("tcmu HBA netlink recv failed, ", ERRNO());
        }

        if (reply_mode) {
            // unblock any operator write whose event armed a kernel wait just
            // before we stopped; the wait has no timeout, so reply first. Nothing
            // will consume the queue any more, so draining also refuses events.
            draining = true;
            drain_replies(lsk, rsk, fam);
            // drain_replies only revisits notifications still resident in the socket;
            // events already queue()d for wait_for_event() are never looked at again
            // and ~TcmuHBAImpl would drop them with no *_DONE. Each armed the kernel's
            // tcmu_wait_genl_cmd_reply -- an unbounded wait_for_completion that the
            // SET_FEATURES below cannot wake -- so an operator's `echo 1 > enable`
            // would hang until reset_netlink. Swap the queue out and refuse every
            // event in it, then drop the hand-over table and each link's claim on
            // those dev_ids, so a device destroyed or resized later cannot send a
            // second *_DONE for a wait the kernel has already completed.
            std::deque<TcmuHBA::Event> drained;
            {
                SCOPED_LOCK(q_lock);
                drained.swap(q);
            }
            for (auto& ev : drained) {
                if (!ev.dev_id)
                    continue;   // synthesized by initial_scan: armed no kernel wait
                send_done(rsk, fam, tcmu_done_cmd(ev.kind), ev.dev_id, -ENOSYS);
                // at most one lock hold per event, atomics only (see with_link)
                reg.with_link(ev.bs_name, [&](TcmuLink& l) {
                    if (ev.kind == TcmuHBA::EventKind::ADDED && l.added_id.load() == ev.dev_id)
                        l.added_id = 0;
                    if (ev.kind == TcmuHBA::EventKind::RECONFIG && l.reconfig_id.load() == ev.dev_id) {
                        l.reconfig_id = 0;
                        l.pending_size = 0;
                    }
                });
            }
            {
                SCOPED_LOCK(reg.reg_lock);
                reg.pending_added.clear();   // their dev_ids die with this subscription
            }
            if (set_reply_supported(rsk, fam, 0) < 0)
                LOG_WARN("failed to restore tcmu netlink reply support, ", ERRNO());
        }
    }

    // publish the outcome and wake start(): one signal per start() attempt
    void publish(int st) {
        state = st;
        started_sem.signal(1);
    }

    void publish_errno() {
        publish(-(errno ? errno : EIO));   // the failure was logged where detected
    }

    int set_reply_supported(GenlSock& rsk, int fam, uint8_t v) {
        char attrs[16], sink[64];
        size_t off = nla_append(attrs, 0, sizeof(attrs), TCMU_ATTR_SUPP_KERN_CMD_REPLY, &v, 1);
        if (!off || rsk.transact(fam, TCMU_CMD_SET_FEATURES, attrs, off, sink, sizeof(sink)) < 0)
            // an unknown SET_FEATURES command means a kernel without the reply
            // protocol at all; netlink_reply is unavailable there, not optional
            LOG_ERROR_RETURN(errno ? errno : EIO, -1, "tcmu SET_FEATURES supp_kern_cmd_reply=` failed (the netlink reply protocol needs kernel v4.13+; pass netlink_reply=false)", (int)v);
        return 0;
    }

    // Send one *_DONE (CMD_STATUS s32 + DEVICE_ID u32 of the event answered). A
    // reply the kernel is not waiting for is benign but NOT free: it finds no
    // armed command, answers the ack with -ENODEV and logs a pr_err on its side
    // ("could not find device with dev id N"), which is why the two wrappers
    // below are gated instead of this being called unconditionally.
    void send_done(GenlSock& rsk, int fam, uint8_t done_cmd, uint32_t dev_id, int32_t status) {
        char attrs[64], sink[64];
        size_t off = nla_append(attrs, 0, sizeof(attrs), TCMU_ATTR_CMD_STATUS, &status, sizeof(status));
        off += nla_append_u32(attrs, off, sizeof(attrs), TCMU_ATTR_DEVICE_ID, dev_id);
        ssize_t r = rsk.transact(fam, done_cmd, attrs, off, sink, sizeof(sink));
        if (r < 0)
            LOG_DEBUG("tcmu DONE reply cmd=` dev=` status=` got `", (int)done_cmd, dev_id, status, (int)r);
    }

    // Answer an event of OUR OWN HBA. The kernel arms its wait whenever the
    // module-global reply flag is up, and ANOTHER daemon may have raised it --
    // the flag has no getter, so we cannot tell. We answer when we raised it
    // ourselves, or when the caller chose the defensive policy; on v4.15+ our own
    // backstores opt out per device instead (create_backstore writes
    // nl_reply_supported=-1), so no wait is ever armed for them and this stays
    // silent. Consequences of each choice are in blk.h.
    void reply_done(GenlSock& rsk, int fam, uint8_t done_cmd, uint32_t dev_id, int32_t status) {
        if (!reply_mode && !defensive_reply)
            return;
        send_done(rsk, fam, done_cmd, dev_id, status);
    }

    // Refuse an event of ANOTHER HBA. Only an instance that engaged the protocol
    // is the host's tcmu authority, so only it may do this: a merely defensive
    // one does not serve those devices, and its -ENOSYS could fail an operator's
    // write that their own daemon was about to accept.
    void deny_foreign(GenlSock& rsk, int fam, uint8_t done_cmd, uint32_t dev_id) {
        if (!reply_mode)
            return;
        send_done(rsk, fam, done_cmd, dev_id, -ENOSYS);
    }

    // drain whatever events remain after the listen loop exited and answer the
    // ones that could be blocking an operator write: events for devices that are
    // not ours are answered here, everything else deliver() refuses (draining)
    void drain_replies(GenlSock& lsk, GenlSock& rsk, int fam) {
        for (int i = 0; i < 50; i++) {   // ~50ms grace for in-transit events
            int n = lsk.recv_notifications([&](uint16_t f, uint8_t cmd, const char* a, size_t al) {
                if (f == (uint16_t)fam)
                    on_event(rsk, cmd, a, al);
            });
            if (n <= 0 && i >= 4)   // a few empty polls: nothing in flight
                break;
            photon::thread_usleep(1000);
        }
    }

    // ----- event handlers (listener vcpu only) -----

    static bool to_kind(uint8_t cmd, TcmuHBA::EventKind* k) {
        switch (cmd) {
        case TCMU_CMD_ADDED_DEVICE:    *k = TcmuHBA::EventKind::ADDED;    return true;
        case TCMU_CMD_REMOVED_DEVICE:  *k = TcmuHBA::EventKind::REMOVED;  return true;
        case TCMU_CMD_RECONFIG_DEVICE: *k = TcmuHBA::EventKind::RECONFIG; return true;
        }
        return false;
    }

    void on_event(GenlSock& rsk, uint8_t cmd, const char* attrs, size_t alen) {
        TcmuHBA::EventKind kind;
        if (!to_kind(cmd, &kind))
            return;   // not a device event
        auto dev_name = (const char*)nla_find(attrs, alen, TCMU_ATTR_DEVICE, nullptr);
        uint32_t minor = 0, dev_id = 0;
        get_u32(attrs, alen, TCMU_ATTR_MINOR, &minor);
        get_u32(attrs, alen, TCMU_ATTR_DEVICE_ID, &dev_id);
        if (!dev_name) {
            LOG_WARN("tcmu event cmd=` lacks the device name", (int)cmd);
            return;
        }
        char hban[32], bs[256];
        const char* dev_cfg = nullptr;
        if (!split_uio_name(dev_name, hban, sizeof(hban), bs, sizeof(bs), dev_cfg)) {
            LOG_WARN("tcmu event cmd=` has an unparsable device name `", (int)cmd, dev_name);
            return;
        }
        if (strcmp(hban, hbanum) != 0) {
            // Only an instance that engaged the reply protocol answers for the
            // whole host, and it must refuse what is not ours -- otherwise the
            // operator's enable would succeed and leave a device nobody serves.
            // Anyone else ignores it: that HBA's own daemon will answer.
            if (reply_mode) {
                LOG_WARN("tcmu device ` is on HBA user_`, not ours (user_`); refusing", bs, hban, hbanum);
                deny_foreign(rsk, fam, tcmu_done_cmd(kind), dev_id);
            } else {
                LOG_DEBUG("tcmu device ` is on HBA user_`, not ours (user_`); ignoring", bs, hban, hbanum);
            }
            return;
        }
        switch (kind) {
        case TcmuHBA::EventKind::ADDED:    on_added(rsk, bs, dev_cfg, minor, dev_id); break;
        case TcmuHBA::EventKind::REMOVED:  on_removed(rsk, bs, dev_id); break;
        case TcmuHBA::EventKind::RECONFIG: on_reconfig(rsk, bs, dev_id, attrs, alen); break;
        }
    }

    void on_added(GenlSock& rsk, const char* bs, const char* dev_cfg,
                  uint32_t minor, uint32_t dev_id) {
        // Read the link's state under the registry lock and copy it out (with_link):
        // a TcmuLink is a member of the device that ~TcmuDeviceImpl frees on another
        // vcpu, so the pointer find_link borrowed could dangle before this ran.
        bool bringing_up = false;
        reg.with_link(bs, [&](TcmuLink& l) {
            bringing_up = l.starting.load() || l.serving.load();
        });
        if (bringing_up) {
            // ours, and a ring is on its way up: start() is blocked in `echo 1 >
            // enable` on the caller's vcpu, so nothing there could ever send the
            // reply that unblocks it. A device that is merely CONSTRUCTED does not
            // qualify -- it registers from birth, and answering for one would
            // acknowledge a backstore nobody serves, so fall through and let the
            // caller decide.
            reply_done(rsk, fam, TCMU_CMD_ADDED_DEVICE_DONE, dev_id, 0);
            return;
        }
        char lock[80];
        TcmuDeviceImpl::lock_file_name(bs, lock, sizeof(lock));
        if (devlock_free(lock_dir, lock) == 0) {
            // the flock attempt failed. Read it as another PROCESS serving the
            // device, which a live server's hold explains in the routine case: our
            // own start() is covered by the starting flag above, which it raises
            // before taking this lock. Such a server serves the ring itself, and
            // the kernel only needs an answer to unblock the operator
            LOG_INFO("tcmu device `: tombstone locked, normally by a live server; staying out", bs);
            reply_done(rsk, fam, TCMU_CMD_ADDED_DEVICE_DONE, dev_id, 0);
            return;
        }
        TcmuHBA::Event ev{};
        ev.kind = TcmuHBA::EventKind::ADDED;
        ev.dev_id = dev_id;
        snprintf(ev.bs_name, sizeof(ev.bs_name), "%s", bs);
        snprintf(ev.dev_config, sizeof(ev.dev_config), "%s", dev_cfg);
        snprintf(ev.uio_node, sizeof(ev.uio_node), "/dev/uio%u", minor);
        // both attributes are read through the backstore's own descriptor, so the
        // path is spelled out once. Every failure from here on answers the kernel:
        // its ADDED wait is what the operator's `echo 1 > enable` is blocked on.
        char bs_path[PATH_MAX];   // TARGET_ROOT/core/<subtype>/<bs>
        snprintf(bs_path, sizeof(bs_path), "%s/core/%s/%s", TARGET_ROOT, subtype, bs);
        int bd = ::open(bs_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (bd < 0) {
            int e = errno;
            LOG_ERROR("tcmu backstore `: cannot open ` to read its registration, ", bs, bs_path, ERRNO(e));
            reply_done(rsk, fam, TCMU_CMD_ADDED_DEVICE_DONE, dev_id, -e);
            return;
        }
        DEFER(::close(bd));
        ev.size = cfg_read_u64_at(bd, "attrib/dev_size", 0);
        // the block the registration presents, so the BlkDevInfo built from the
        // event asks for the same one; a device that guessed 512 would fail
        // start() with drift on a 4 KiB backstore
        uint64_t block;
        if (cfg_read_block_size_at(bd, "attrib/hw_block_size", &block) < 0) {
            reply_done(rsk, fam, TCMU_CMD_ADDED_DEVICE_DONE, dev_id, -errno);
            return;
        }
        ev.sector_size_shift = (uint8_t)__builtin_ctzll(block);
        // Arm the hand-over BEFORE queueing: the consumer runs on another vcpu and
        // may call new_device() the instant the event is delivered, and this
        // dev_id exists nowhere else for it to be learned from.
        bool armed = reg.remember_added(bs, dev_id);
        if (!deliver(rsk, ev)) {
            if (armed)
                reg.forget_added(bs, dev_id);   // refused while draining: no device will follow
            return;
        }
        LOG_INFO("tcmu backstore ` enabled, dev_config=`, waiting to be served", bs, dev_cfg);
    }

    void on_removed(GenlSock& rsk, const char* bs, uint32_t dev_id) {
        // The registration is going away, so an ADDED still waiting to be claimed
        // named a backstore that is about to stop existing -- and its dev_id is
        // about to be free for the kernel to hand to another one.
        reg.forget_added(bs, 0);
        // Arm the device and read its state under ONE registry-lock hold (with_link):
        // the link is a member of the device, and the pointer find_link borrowed was
        // dereferenced -- and removed_id STORED through -- after the lock dropped, a
        // use-after-free write once ~TcmuDeviceImpl freed it on another vcpu.
        bool found = false, serving = false;
        reg.with_link(bs, [&](TcmuLink& l) {
            found = true;
            serving = l.serving.load();
            // arm the device BEFORE queueing: the consumer runs on another vcpu and
            // may call shutdown() the instant the event is delivered. The device
            // answers once it has stopped serving, because the kernel unregisters the
            // uio right after its wait and our mmap must be gone. An atomic store is
            // all this callback may do under the spinlock.
            if (serving)
                l.removed_id = dev_id;
        });
        if (!found) {
            reply_done(rsk, fam, TCMU_CMD_REMOVED_DEVICE_DONE, dev_id, 0);   // not ours
            return;
        }
        if (!serving) {
            // Nothing to stop: either the device is detached, or this REMOVED
            // was fired by our own shutdown()/rollback() -- whose configfs
            // write is blocked on the caller's vcpu and, in reply mode, could
            // never answer itself. So answer here.
            reply_done(rsk, fam, TCMU_CMD_REMOVED_DEVICE_DONE, dev_id, 0);
            return;
        }
        TcmuHBA::Event ev{};
        ev.kind = TcmuHBA::EventKind::REMOVED;
        ev.dev_id = dev_id;
        snprintf(ev.bs_name, sizeof(ev.bs_name), "%s", bs);
        if (!deliver(rsk, ev))
            // refused while draining: leave it to its owner. Back under the lock --
            // the link may have been freed since the arm above.
            reg.with_link(bs, [&](TcmuLink& l) { l.removed_id = 0; });
    }

    void on_reconfig(GenlSock& rsk, const char* bs, uint32_t dev_id,
                     const char* attrs, size_t alen) {
        // Existence under the registry lock (with_link, touching nothing): the
        // pointer find_link borrowed was used throughout this handler and could
        // dangle once ~TcmuDeviceImpl freed the device on another vcpu.
        if (!reg.with_link(bs, [](TcmuLink&) {})) {
            // not ours: never make an operator wait on a device we do not serve
            reply_done(rsk, fam, TCMU_CMD_RECONFIG_DEVICE_DONE, dev_id, 0);
            return;
        }
        TcmuHBA::Event ev{};
        ev.kind = TcmuHBA::EventKind::RECONFIG;
        ev.dev_id = dev_id;
        snprintf(ev.bs_name, sizeof(ev.bs_name), "%s", bs);
        size_t pl = 0;
        auto p = nla_find(attrs, alen, TCMU_ATTR_DEV_SIZE, &pl);
        if (p && pl >= sizeof(ev.size)) {
            // the event carries the NEW size: the committing store runs only
            // after the reply, so the attrib still reads the old one
            memcpy(&ev.size, p, sizeof(ev.size));
            snprintf(ev.attr, sizeof(ev.attr), "dev_size");
            // Check self_size and arm the device under ONE lock hold: resize() may be
            // changing self_size on the caller's vcpu, and the arm must be atomic with
            // the check so our own resize() is never queued back at us. Atomics only.
            bool our_own = false;
            reg.with_link(bs, [&](TcmuLink& l) {
                if (ev.size == l.self_size.load())
                    our_own = true;
                else {
                    // arm resize() to answer it BEFORE queueing: the consumer runs on
                    // another vcpu and may call resize() the instant it gets the event
                    l.pending_size = ev.size;
                    l.reconfig_id = dev_id;
                }
            });
            if (our_own) {
                // our own resize() is blocked in that very write on the caller's
                // vcpu: answer for it and do not report it back at ourselves
                reply_done(rsk, fam, TCMU_CMD_RECONFIG_DEVICE_DONE, dev_id, 0);
                return;
            }
            if (!deliver(rsk, ev)) {
                // refused while draining: leave it to its owner. Back under the lock.
                reg.with_link(bs, [&](TcmuLink& l) { l.reconfig_id = 0; l.pending_size = 0; });
                return;
            }
        } else if ((p = nla_find(attrs, alen, TCMU_ATTR_DEV_CFG, &pl))) {
            // no device method can answer this one: the caller must deny() it
            snprintf(ev.attr, sizeof(ev.attr), "dev_config");
            snprintf(ev.dev_config, sizeof(ev.dev_config), "%.*s", (int)pl, (const char*)p);
            if (!deliver(rsk, ev))
                return;
        } else {
            LOG_WARN("tcmu RECONFIG of ` carries neither dev_size nor dev_config", bs);
            reply_done(rsk, fam, TCMU_CMD_RECONFIG_DEVICE_DONE, dev_id, 0);
            return;
        }
        LOG_INFO("tcmu device ` reconfig `, size `, queued for its handler", bs, ev.attr, ev.size);
    }

    // ----- the startup scan (listener vcpu) -----

    // Synthesize ADDED events for backstores configured before we subscribed
    // (crash recovery), so one event loop covers both the backlog and whatever
    // arrives later. No DONE is owed -- that configure completed already, or
    // hung in a way nobody can answer, because the dev_id only ever existed in
    // the missed event (see blk.h on reset_netlink) -- hence dev_id stays 0 and
    // the event is marked synthesized. Backstores whose tombstone is locked are
    // skipped: there is nothing to hand over.
    void initial_scan() {
        char hba_dir[128];   // TARGET_ROOT/core/<subtype>
        snprintf(hba_dir, sizeof(hba_dir), "%s/core/%s", TARGET_ROOT, subtype);
        DIR* hd = opendir(hba_dir);
        if (!hd)
            return;
        DEFER(closedir(hd));
        struct dirent* e;
        while ((e = readdir(hd))) {
            if (e->d_name[0] == '.')
                continue;
            // read through the entry's own descriptor, off the one opendir() holds;
            // O_DIRECTORY is what skips the attribute FILES (hba_info/hba_mode)
            int bd = ::openat(dirfd(hd), e->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (bd < 0)
                continue;
            DEFER(::close(bd));
            if (cfg_read_u64_at(bd, "enable", 0) != 1)
                continue;   // not configured (or a configure is mid-flight; its
                            // ADDED is in the socket buffer and will be handled)
            char lock[80];
            TcmuDeviceImpl::lock_file_name(e->d_name, lock, sizeof(lock));
            if (devlock_free(lock_dir, lock) == 0)
                continue;   // tombstone locked: nothing to hand over
            char dc[256], node[64];
            if (cfg_read_at(bd, "attrib/dev_config", dc, sizeof(dc)) < 0)
                continue;
            TcmuHBA::Event ev{};
            ev.kind = TcmuHBA::EventKind::ADDED;
            ev.synthesized = true;
            snprintf(ev.bs_name, sizeof(ev.bs_name), "%s", e->d_name);
            snprintf(ev.dev_config, sizeof(ev.dev_config), "%s", dc);
            ev.size = cfg_read_u64_at(bd, "attrib/dev_size", 0);
            uint64_t block;
            if (cfg_read_block_size_at(bd, "attrib/hw_block_size", &block) < 0)
                continue;
            ev.sector_size_shift = (uint8_t)__builtin_ctzll(block);
            if (TcmuUio::find(hbanum, e->d_name, node, sizeof(node)) == 0)
                snprintf(ev.uio_node, sizeof(ev.uio_node), "%s", node);
            queue(ev);
            LOG_INFO("tcmu scan found unserved backstore `, dev_config=", e->d_name, dc);
        }
    }

    // uio name = "tcm-user/<hbanum>/<bs>[/<dev_config>]"; dev_config may itself
    // contain '/', so split only the first three fields. dev_cfg points into
    // dev_name (a NUL-terminated nla string).
    static bool split_uio_name(const char* name, char* hbanum, size_t hcap,
                               char* bs, size_t bcap, const char*& dev_cfg) {
        static const char PFX[] = "tcm-user/";
        if (strncmp(name, PFX, sizeof(PFX) - 1) != 0)
            return false;
        const char* hb = name + sizeof(PFX) - 1;
        const char* p1 = strchr(hb, '/');
        if (!p1 || (size_t)(p1 - hb) >= hcap)
            return false;
        memcpy(hbanum, hb, p1 - hb);
        hbanum[p1 - hb] = '\0';
        const char* p2 = strchr(p1 + 1, '/');
        size_t bl = p2 ? (size_t)(p2 - p1 - 1) : strlen(p1 + 1);
        if (!bl || bl >= bcap)
            return false;
        memcpy(bs, p1 + 1, bl);
        bs[bl] = '\0';
        dev_cfg = p2 ? p2 + 1 : "";
        return true;
    }

    static void get_u32(const char* attrs, size_t alen, uint16_t type, uint32_t* out) {
        size_t pl = 0;
        auto p = nla_find(attrs, alen, type, &pl);
        if (p && pl >= sizeof(uint32_t))
            memcpy(out, p, sizeof(*out));
    }
};

TcmuHBA* new_tcmu_hba(const char* subtype, const char* dev_config_prefix,
                      const char* lock_dir, bool netlink_reply, bool defensive_reply) {
    if (!subtype || !*subtype)
        LOG_ERROR_RETURN(EINVAL, nullptr, "a tcmu HBA needs a configfs subtype; there is no default");
    if (!dev_config_prefix || !*dev_config_prefix)
        LOG_ERROR_RETURN(EINVAL, nullptr, "a tcmu HBA needs a dev_config ownership prefix; there is no default");
    if (strlen(dev_config_prefix) >= DEV_CONFIG_PREFIX_BUF)
        LOG_ERROR_RETURN(ENAMETOOLONG, nullptr, "tcmu dev_config prefix is too long (` bytes, max `): ",
                         strlen(dev_config_prefix), DEV_CONFIG_PREFIX_BUF - 1, dev_config_prefix);
    // Before anything else: a truncated copy would be a DIFFERENT directory, and
    // this one scopes both the orphan scan and every device's tombstone claim
    if (validate_scope_dir(lock_dir, "lock") < 0)
        return nullptr;   // already logged
    auto sys = new TcmuHBAImpl(subtype, dev_config_prefix, lock_dir, netlink_reply,
                               defensive_reply);
    if (sys->start() < 0) {   // errno set and logged inside, the vcpu already joined
        delete sys;
        return nullptr;
    }
    return sys;
}

}  // namespace blk
}  // namespace photon
