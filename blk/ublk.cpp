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

// UBLK transport (ublk_drv): exports a photon IFile as a kernel block device
// /dev/ublkbN. start() ADD_DEVs on /dev/ublk-control (or re-attaches a
// QUIESCED device left by a dead daemon when USER_RECOVERY is on), SET_PARAMS
// the geometry, mmaps the per-queue descriptor rings of /dev/ublkcN, starts
// one photon coroutine per tag (each parks its own FETCH_REQ), then
// START_DEVs. detach() closes the serving fds, which quiesces the device
// (UBLK_F_USER_RECOVERY_REISSUE requeues in-flight IO for the next start);
// shutdown() additionally TRY_STOP_DEV (EBUSY while the disk is held open) +
// DEL_DEV. resize() = UBLK_U_CMD_UPDATE_SIZE (UBLK_F_UPDATE_SIZE is always
// requested at ADD).
//
// Rings: no libublksrv. ublk has no read/write/ioctl interface -- everything
// is io_uring URING_CMD, issued through photon's iouring engine: a dedicated
// cascading-engine instance per ring (an SQE128 one for the control plane on
// /dev/ublk-control, a 2x-queue_depth one per data-plane queue), each driven
// by a pump coroutine (wait_for_events reaps cqes and resumes the parked
// submitters; eager_submit makes every submit inline, so a park can never
// miss its own completion). The ublk UAPI constants and structs are copied
// verbatim from <linux/ublk_cmd.h> (7.0): the header is C++-clean but too new
// for many build hosts -- tcmu.cpp set the self-contained precedent.
//
// Commit result semantics: the value handed to COMMIT_AND_FETCH_REQ is >= 0 for
// the number of bytes completed, < 0 for an -errno failing the whole request. We
// always commit one or the other and never a short count, so the short-count
// handling (a zero-length READ forced to -EIO, a partial count requeueing the
// remainder) is not a path this transport reaches.
//
// Operating facts the transport is built on. None of them come from a
// specification -- ublk has none; <linux/ublk_cmd.h> fixes the ABI and the rest
// was established by running against the kernel module (7.0). Where a fact is read
// out of the kernel source rather than measured, the citation names the function and
// not a line number, which moves without the fact moving; every such reading in this
// file is against Linux v7.2.3.
// - the control ring must be SQE128: ublksrv_ctrl_cmd is 32B (static_asserted
//   below) while a 64B sqe's cmd area is 16B, so the command does not fit; the
//   per-queue rings stay 64B because ublksrv_io_cmd is exactly 16B.
// - a tag's FETCH_REQ parks until a request arrives; the request descriptor
//   (ublksrv_io_desc) is read from the per-queue mmap (PROT_READ). BOTH the length
//   of that mapping and its per-queue offset are the driver's own PAGE-SIZED
//   arithmetic rather than a multiple of sizeof(desc) -- round_up(depth *
//   sizeof(desc), PAGE_SIZE) for the length and qid * round_up(UBLK_MAX_QUEUE_DEPTH
//   * sizeof(desc), PAGE_SIZE) for the offset -- which is what
//   ublk_cmd_buf_geometry() reproduces from sysconf(_SC_PAGESIZE). A hardcoded 4096
//   is wrong at every page size above it, and the driver answers EINVAL rather than
//   rounding for us.
//   A COMMIT_AND_FETCH_REQ's commit half takes effect when it is
//   issued, before its fetch half parks -- so cancelling the parked cmd never
//   un-commits the request.
// - initial FETCH_REQs are accepted only before the device is ready (EBUSY
//   afterwards), and neither START_DEV nor END_USER_RECOVERY completes until
//   every queue's fetches have arrived -- so all fetches must be submitted
//   before issuing either.
// - a tag belongs to the task that issued its FETCH_REQ and every later command
//   for that tag must come from the same task -- each queue is therefore pinned
//   to exactly one serving vcpu.
// - START_USER_RECOVERY requires the old daemon's /dev/ublkcN released AND the
//   device QUIESCED; the quiesce runs asynchronously after the close, so the
//   EBUSY must be polled rather than assumed gone. END_USER_RECOVERY(pid) brings
//   the device back to LIVE and requeues what was in flight. A thread of the old
//   daemon that is stuck in an uninterruptible sleep defeats the first
//   precondition for good: the fd table belongs to the process, not the thread,
//   so the control device stays referenced until the LAST thread exits -- and
//   the thread that cannot exit is exactly the one waiting on the IO that only
//   a re-attach would complete.
// - request data crosses via the per-tag userspace buffer whose address was
//   handed over in FETCH_REQ: the request's bytes are copied into that buffer at
//   fetch time (a WRITE) and out of it at commit time (a READ).

#include "blk.h"
#include "utils.h"

#include <photon/photon.h>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/io/fd-events.h>
#include <photon/io/iouring-wrapper.h>
#include <photon/thread/thread.h>
#include <photon/thread/thread11.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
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
#include <string>
#include <utility>
#include <vector>

namespace photon {
namespace blk {

// ----------------------------------------------------------------------------
// ublk UAPI subset (verbatim from <linux/ublk_cmd.h> @ 7.0)
// ----------------------------------------------------------------------------

// legacy IO command numbers (pre-ioctl-encoding); used only if the driver
// negotiated UBLK_F_CMD_IOCTL_ENCODE off (ancient kernels)
#define UBLK_IO_FETCH_REQ               0x20
#define UBLK_IO_COMMIT_AND_FETCH_REQ    0x21

#define UBLK_U_CMD_GET_QUEUE_AFFINITY   _IOR('u', 0x01, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_GET_DEV_INFO         _IOR('u', 0x02, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_ADD_DEV              _IOWR('u', 0x04, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_DEL_DEV              _IOWR('u', 0x05, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_START_DEV            _IOWR('u', 0x06, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_STOP_DEV             _IOWR('u', 0x07, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_SET_PARAMS           _IOWR('u', 0x08, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_GET_PARAMS           _IOR('u', 0x09, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_START_USER_RECOVERY  _IOWR('u', 0x10, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_END_USER_RECOVERY    _IOWR('u', 0x11, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_GET_DEV_INFO2        _IOR('u', 0x12, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_UPDATE_SIZE          _IOWR('u', 0x15, ublksrv_ctrl_cmd)
#define UBLK_U_CMD_TRY_STOP_DEV         _IOWR('u', 0x17, ublksrv_ctrl_cmd)

#define UBLK_U_IO_FETCH_REQ             _IOWR('u', 0x20, ublksrv_io_cmd)
#define UBLK_U_IO_COMMIT_AND_FETCH_REQ  _IOWR('u', 0x21, ublksrv_io_cmd)

// only ABORT means that no re-fetch
#define UBLK_IO_RES_OK          0
#define UBLK_IO_RES_ABORT       (-ENODEV)

#define UBLK_MAX_QUEUE_DEPTH    4096
#define UBLK_MAX_NR_QUEUES      (1U << 12)

// The bits this transport asks for, reads back, or refuses. Several are vendored
// only so UBLK_F_UNSUPPORTED_MODES below can name what it rejects -- this daemon
// never requests them. Bit values re-verified against a 7.2.3 <linux/ublk_cmd.h>.
#define UBLK_F_NEED_GET_DATA            (1ULL << 2)
#define UBLK_F_USER_RECOVERY            (1ULL << 3)
#define UBLK_F_USER_RECOVERY_REISSUE    (1ULL << 4)
#define UBLK_F_CMD_IOCTL_ENCODE         (1ULL << 6)
#define UBLK_F_USER_COPY                (1ULL << 7)
#define UBLK_F_ZONED                    (1ULL << 8)
#define UBLK_F_UPDATE_SIZE              (1ULL << 10)
#define UBLK_F_AUTO_BUF_REG             (1ULL << 11)
#define UBLK_F_BUF_REG_OFF_DAEMON       (1ULL << 14)
#define UBLK_F_BATCH_IO                 (1ULL << 15)
#define UBLK_F_SAFE_STOP_DEV            (1ULL << 17)
#define UBLK_F_NO_AUTO_PART_SCAN        (1ULL << 18)
#define UBLK_F_SHMEM_ZC                 (1ULL << 19)

#define UBLK_S_DEV_DEAD         0
#define UBLK_S_DEV_LIVE         1
#define UBLK_S_DEV_QUIESCED     2
#define UBLK_S_DEV_FAIL_IO      3

// Kernel-internal errno from <linux/errno.h>, which is not exported: glibc's
// <errno.h> does not define it and neither does the uapi <asm-generic/errno.h>.
// ublk_ctrl_uring_cmd's default case answered an unknown control command with
// -ENOTSUPP up to Linux 6.12 and had switched to -EOPNOTSUPP by 6.15 (read out
// of v6.6, v6.12, v6.15 and v6.18), so a shutdown() that recognises only the
// latter misreads the older answer -- see the TRY_STOP_DEV fallback below.
#ifndef ENOTSUPP
#define ENOTSUPP 524
#endif

// shipped via sqe->cmd of the control ring
struct ublksrv_ctrl_cmd {
    uint32_t dev_id;
    uint16_t queue_id;      // must be -1 if the cmd isn't for a queue
    uint16_t len;           // cmd specific buffer, can be IN or OUT
    uint64_t addr;
    uint64_t data[1];       // inline data
    uint16_t dev_path_len;
    uint16_t pad;
    uint32_t reserved;
};
static_assert(sizeof(ublksrv_ctrl_cmd) == 32, "ublksrv_ctrl_cmd size");

struct ublksrv_ctrl_dev_info {
    uint16_t nr_hw_queues;
    uint16_t queue_depth;
    uint16_t state;
    uint16_t pad0;
    uint32_t max_io_buf_bytes;
    uint32_t dev_id;
    int32_t  ublksrv_pid;
    uint32_t pad1;
    uint64_t flags;
    uint64_t ublksrv_flags;
    uint32_t owner_uid;     // stored by the kernel
    uint32_t owner_gid;
    uint64_t reserved1;
    uint64_t reserved2;
};
static_assert(sizeof(ublksrv_ctrl_dev_info) == 64, "ublksrv_ctrl_dev_info size");

#define UBLK_IO_OP_READ         0
#define UBLK_IO_OP_WRITE        1
#define UBLK_IO_OP_FLUSH        2
#define UBLK_IO_OP_DISCARD      3
#define UBLK_IO_OP_WRITE_SAME   4
#define UBLK_IO_OP_WRITE_ZEROES 5

#define UBLK_IO_F_FUA           (1U << 13)

// request descriptor, read from the per-queue mmap, indexed by tag
struct ublksrv_io_desc {
    uint32_t op_flags;      // op: bit 0-7, flags: bit 8-31
    uint32_t nr_sectors;
    uint64_t start_sector;
    uint64_t addr;          // buffer address in our vm space (kernel-recorded)
};
static_assert(sizeof(ublksrv_io_desc) == 24, "ublksrv_io_desc size");

// shipped via sqe->cmd of a queue ring (fits the 16B cmd area of a 64B sqe)
struct ublksrv_io_cmd {
    uint16_t q_id;
    uint16_t tag;
    int32_t  result;        // valid for COMMIT only
    uint64_t addr;          // tag's data buffer (evaluated at FETCH)
};
static_assert(sizeof(ublksrv_io_cmd) == 16, "ublksrv_io_cmd size");

#define UBLK_ATTR_READ_ONLY     (1U << 0)
#define UBLK_ATTR_ROTATIONAL    (1U << 1)
#define UBLK_ATTR_VOLATILE_CACHE (1U << 2)
#define UBLK_ATTR_FUA           (1U << 3)

struct ublk_param_basic {
    uint32_t attrs;
    uint8_t  logical_bs_shift;
    uint8_t  physical_bs_shift;
    uint8_t  io_opt_shift;
    uint8_t  io_min_shift;
    uint32_t max_sectors;
    uint32_t chunk_sectors;
    uint64_t dev_sectors;
    uint64_t virt_boundary_mask;
};
struct ublk_param_discard {
    uint32_t discard_alignment;
    uint32_t discard_granularity;
    uint32_t max_discard_sectors;
    uint32_t max_write_zeroes_sectors;
    uint16_t max_discard_segments;
    uint16_t reserved0;
};
struct ublk_param_devt     { uint32_t char_major, char_minor, disk_major, disk_minor; };
struct ublk_param_zoned    { uint32_t max_open_zones, max_active_zones, max_zone_append_sectors; uint8_t reserved[20]; };
struct ublk_param_dma_align{ uint32_t alignment; uint8_t pad[4]; };
struct ublk_param_segment  { uint64_t seg_boundary_mask; uint32_t max_segment_size; uint16_t max_segments; uint8_t pad[2]; };
struct ublk_param_integrity{ uint32_t flags; uint16_t max_integrity_segments; uint8_t interval_exp, metadata_size, pi_offset, csum_type, tag_size, pad[5]; };
struct ublk_params {
    uint32_t len;
#define UBLK_PARAM_TYPE_BASIC    (1U << 0)
#define UBLK_PARAM_TYPE_DISCARD  (1U << 1)
    uint32_t types;
    struct ublk_param_basic      basic;
    struct ublk_param_discard    discard;
    struct ublk_param_devt       devt;
    struct ublk_param_zoned      zoned;
    struct ublk_param_dma_align  dma;
    struct ublk_param_segment    seg;
    struct ublk_param_integrity  integrity;
};
static_assert(sizeof(ublk_params) == 152, "ublk_params size");

// The BlkDevInfo::features a registered ublk_params describes. ublk has no feature
// word for any of them: FLUSH is two attrs bits, and DISCARD and WRITE_ZEROES are an
// optional param type plus the two caps inside it, where a zero cap is how the queue
// says it does not have that op at all. ONE derivation, shared by the adoption drift
// check and by the orphan scan, so a listing of a registration and an adoption of the
// same registration cannot disagree about what it offers.
//
// UBLK_ATTR_READ_ONLY is deliberately NOT part of that derivation: it is not a FEATURE_*
// but a fact about the config, and the two callers that need it read it where it belongs
// -- validate_params() inside the attrs comparison, list_orphans() into
// BlkDevInfo::read_only.
static uint64_t params_features(const ublk_params& p) {
    uint64_t f = 0;
    if (p.types & UBLK_PARAM_TYPE_DISCARD) {
        if (p.discard.max_discard_sectors) f |= FEATURE_DISCARD;
        if (p.discard.max_write_zeroes_sectors) f |= FEATURE_WRITE_ZEROES;
    }
    if (p.basic.attrs & (UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA)) f |= FEATURE_FLUSH;
    return f;
}

// The descriptor-ring mapping geometry, in the HOST's page size. Both halves are the
// driver's own arithmetic and neither may be written with a 4096 in it:
//   length  round_up(queue_depth * sizeof(ublksrv_io_desc), PAGE_SIZE) --
//           __ublk_queue_cmd_buf_size() in drivers/block/ublk_drv.c, and the value
//           ublk_ch_mmap() requires the mapping's length to EQUAL. Not a
//           multiple of it: at a 16 KiB page a depth of 128 needs 16384, where a 4 KiB
//           round-up hands over 4096 and the mmap is refused.
//   offset  qid * round_up(UBLK_MAX_QUEUE_DEPTH * sizeof(ublksrv_io_desc), PAGE_SIZE)
//           -- ublk_max_cmd_buf_size(), which is the STRIDE ublk_ch_mmap() divides
//           the mapping offset by to recover q_id (UBLKSRV_CMD_BUF_OFFSET being
//           0). A stride rounded to the wrong page is not merely refused either:
//           4096 * 24 = 98304 = 2^15 * 3, so at a 64 KiB page it is not page-aligned at
//           all and mmap(2) itself answers EINVAL before the driver is reached -- and
//           had it been aligned, q_id would have computed as 0 and queue 1 would have
//           mapped queue 0's descriptors, silently.
// `page` is injected rather than read here, so the geometry of a page size this host
// does not have can still be stated and checked; queue_setup passes
// sysconf(_SC_PAGESIZE). External linkage, and it is the one internal of this TU that
// has it: test-ublk.cpp's ungated UblkConfigTest table-tests this function, and a
// static one is invisible to that translation unit. The alternative -- including this
// .cpp textually, as test-vduse.cpp does -- would make the whole ublk suite exercise a
// copy instead of the shipped library.
void ublk_cmd_buf_geometry(uint16_t depth, uint16_t qid, size_t page,
                           size_t* sz, off_t* off) {
    // `page` is a power of two, which sysconf(_SC_PAGESIZE) always is: both round-ups
    // are masks rather than divisions on that assumption
    *sz = ((size_t)depth * sizeof(ublksrv_io_desc) + page - 1) & ~(page - 1);
    size_t stride = ((size_t)UBLK_MAX_QUEUE_DEPTH * sizeof(ublksrv_io_desc) + page - 1) &
                    ~(page - 1);
    *off = (off_t)(stride * qid);
}

// ----------------------------------------------------------------------------
// UblkCtrl: the control channel -- one SQE128 ring on /dev/ublk-control
// issuing synchronous commands (the cqe's res is the command's return value:
// 0 or -errno)
// ----------------------------------------------------------------------------

struct UblkCtrl {
    photon::CascadingEventEngine* ce = nullptr;
    photon::thread* pump_th = nullptr;
    int fd = -1;
    bool stopping = false;
    // per-command deadline, from BlkConfig::mgmt_timeout; -1ul = no deadline
    uint64_t cmd_timeout = 5ull * 1000 * 1000;

    ~UblkCtrl() { fini(); }

    // idempotent: start() calls this every round, and a detach->re-attach
    // cycle must not leak the previous ring (init() would overwrite the fds
    // and mappings of a live instance)
    int init() {
        if (fd >= 0)
            return 0;
        fd = ::open("/dev/ublk-control", O_RDWR | O_CLOEXEC);
        if (fd < 0)
            LOG_ERRNO_RETURN(0, -1, "failed to open /dev/ublk-control (ublk_drv loaded?)");
        bool ok = false;
        DEFER(if (!ok) fini());
        iouring_args args;
        args.setup_sqe128 = true;    // ublksrv_ctrl_cmd is 32B, beyond a 64B sqe's cmd area
        args.queue_depth = 8;        // ctrl commands are issued one at a time
        args.register_files = false;
        args.eager_submit = true;    // the pump may already be parked in wait_for_events
                                     // when a sqe is filled; only an inline submit
                                     // guarantees that its cqe can arrive
        ce = new_iouring_cascading_engine(args);
        if (!ce)
            LOG_ERROR_RETURN(ENOMEM, -1, "failed to create the ublk ctrl io_uring engine");
        pump_th = photon::thread_create11(&UblkCtrl::pump, this);
        photon::thread_enable_join(pump_th);
        ok = true;
        return 0;
    }

    // reaps cqes and resumes the parked transacts. Runs on init()'s vcpu;
    // transact() callers (and fini()) must share it -- the SQ is not
    // thread-safe, and the pump joins back to that vcpu
    void pump() {
        while (!stopping)
            ce->wait_for_events(nullptr, 0);
    }

    void fini() {
        if (pump_th) {
            stopping = true;
            photon::thread_interrupt(pump_th);
            photon::thread_join((photon::join_handle*)pump_th);
            pump_th = nullptr;
        }
        if (ce) { delete ce; ce = nullptr; }
        if (fd >= 0) { ::close(fd); fd = -1; }
    }

    // one control command round-trip; 0 on success, -1 with errno set.
    // Every command but two carries a deadline: a control ioctl waiting inside the kernel
    // (END_USER_RECOVERY waits for
    // the queue's fetches) must not become an infinite wait in this process. Where the
    // kernel honours the linked timeout the call answers ETIMEDOUT; where it does not,
    // the engine keeps waiting for the CQE rather than abandoning a command the kernel
    // still owns -- a deadline that cannot be met is still a bound we can name, and the
    // capability gates in blk.h are what keep us out of the commands that cannot be
    // cut short at all, but for STOP_DEV and DEL_DEV, which wait for the node's openers.
    // Those two cannot be cut short: the linked timeout makes the CQE answer -EINTR
    // while the command handler keeps running in its io-wq worker, which this process
    // cannot exit until. They are issued without a deadline and block for as long as
    // the node is held.
    int transact(uint32_t dev_id, uint32_t cmd_op, void* buf, uint16_t len, uint64_t data0,
                bool waits_for_openers = false) {
        ublksrv_ctrl_cmd c;
        memset(&c, 0, sizeof(c));
        c.dev_id = dev_id;
        c.queue_id = (uint16_t)-1;
        c.len = len;
        c.addr = (uint64_t)(uintptr_t)buf;
        c.data[0] = data0;
        // Timeout(-1ul) saturates to the same never-expiring value as Timeout()
        Timeout tmo = waits_for_openers ? Timeout() : Timeout(cmd_timeout);
        if (iouring_uring_cmd(fd, cmd_op, &c, sizeof(c), tmo, ce) < 0)
            return -1;   // errno = -res, set by iouring_uring_cmd
        return 0;
    }

    // dev_info is IN/OUT: dev_id (U32_MAX = auto-assign) comes back assigned, flags
    // comes back masked to what the driver supports, and nr_hw_queues / queue_depth /
    // max_io_buf_bytes come back as the driver NEGOTIATED them -- it clamps the queue
    // count to nr_cpu_ids and rounds the buffer size down to a page. The reply is the
    // authority on the serving geometry, not the request that produced it.
    int add_dev(ublksrv_ctrl_dev_info* info) {
        return transact(info->dev_id, UBLK_U_CMD_ADD_DEV, info, sizeof(*info), 0);
    }
    int get_info(uint32_t id, ublksrv_ctrl_dev_info* info) {
        memset(info, 0, sizeof(*info));
        return transact(id, UBLK_U_CMD_GET_DEV_INFO, info, sizeof(*info), 0);
    }
    int set_params(uint32_t id, ublk_params* p) {
        p->len = sizeof(*p);
        return transact(id, UBLK_U_CMD_SET_PARAMS, p, sizeof(*p), 0);
    }
    int get_params(uint32_t id, ublk_params* p) {
        memset(p, 0, sizeof(*p));
        p->len = sizeof(*p);
        return transact(id, UBLK_U_CMD_GET_PARAMS, p, sizeof(*p), 0);
    }
    int start_dev(uint32_t id, int32_t pid)  { return transact(id, UBLK_U_CMD_START_DEV, nullptr, 0, (uint64_t)pid); }
    int stop_dev(uint32_t id)                { return transact(id, UBLK_U_CMD_STOP_DEV, nullptr, 0, 0, true); }
    int try_stop_dev(uint32_t id)            { return transact(id, UBLK_U_CMD_TRY_STOP_DEV, nullptr, 0, 0); }
    int del_dev(uint32_t id)                 { return transact(id, UBLK_U_CMD_DEL_DEV, nullptr, 0, 0, true); }
    int start_recovery(uint32_t id)          { return transact(id, UBLK_U_CMD_START_USER_RECOVERY, nullptr, 0, 0); }
    int end_recovery(uint32_t id, int32_t pid) { return transact(id, UBLK_U_CMD_END_USER_RECOVERY, nullptr, 0, (uint64_t)pid); }
    int update_size(uint32_t id, uint64_t sectors) { return transact(id, UBLK_U_CMD_UPDATE_SIZE, nullptr, 0, sectors); }
};

// ----------------------------------------------------------------------------
// UblkDeviceImpl: the IBlkDevice. Control channel + /dev/ublkcN + the queues.
// ----------------------------------------------------------------------------

static constexpr uint32_t DEFAULT_QUEUE_DEPTH = 128;
static constexpr uint32_t IO_BUF_BYTES = 512 << 10;   // per-tag data buffer

// The ublk wire ABI counts sectors in fixed 512-byte units, whatever logical block
// size the device advertises: the kernel fills ublksrv_io_desc's nr_sectors and
// start_sector from blk_rq_sectors()/blk_rq_pos(), hands basic.dev_sectors to
// set_capacity(), bounds basic.max_sectors by max_io_buf_bytes >> 9, and takes
// UPDATE_SIZE's argument as a 512-byte count. The member sector_shift is the LOGICAL
// block shift (sector_size_shift) and configures geometry alone -- the *_bs_shift
// params, discard_granularity and resize alignment. Every byte<->sector conversion on
// the data and control paths therefore uses this 9, never sector_shift: at a 4 KiB
// logical block the two differ 8x, and converting with the logical shift transfers 8x
// the bytes at 8x the offset and reports 1/8 of the capacity.
static constexpr uint32_t UBLK_SECTOR_SHIFT = 9;

// Registrations this transport cannot serve: every mode that changes what the serving loop
// has to DO -- the command sequence, the meaning of a FETCH's addr, or the op set -- and
// none of which tag_loop implements. Refused at validate(), so no object is built for one,
// and refused again on an adopted registration in attach_existing() -- an adoption may meet
// a device a daemon that DID implement the mode created, and accepting it leaves a
// registered device that serves nothing while looking registered: the driver answers every
// tag_loop's uring_cmd with an -EOPNOTSUPP that is not -ENODEV, so the tag logs and
// breaks, for every tag of every queue.
//
//   NEED_GET_DATA  a WRITE's FETCH completes with UBLK_IO_RES_NEED_GET_DATA, a positive
//                  result tag_loop reads as fatal: it exits, stranding the request.
//   USER_COPY      data moves by pread/pwrite on the cdev and FETCH wants a zero
//                  address; tag_loop always supplies a buffer.
//   BATCH_IO       the driver installs a different char-device fops
//                  (ublk_ch_batch_io_fops) whose uring_cmd routes everything but
//                  REGISTER/UNREGISTER_IO_BUF to -EOPNOTSUPP, and the UAPI says
//                  UBLK_U_IO_FETCH_REQ and UBLK_U_IO_COMMIT_AND_FETCH_REQ -- the whole
//                  of tag_loop -- are not supported under it.
//   AUTO_BUF_REG   the uring_cmd's sqe->addr is read as a ublk_auto_buf_reg rather than
//                  as a buffer address, and unless the ring carries a matching sparse
//                  buffer table the driver FAILS both FETCH and COMMIT.
//   ZONED          adds REPORT_ZONES and ZONE_APPEND, for which serve_req's switch has
//                  no case: they fall through to its -EOPNOTSUPP.
//   SHMEM_ZC       a request whose pages match a buffer registered through
//                  UBLK_U_CMD_REG_BUF arrives with UBLK_IO_F_SHMEM_ZC set and an addr
//                  encoding a buffer index instead of an address, which nothing here
//                  decodes.
//
// NOT in the mask, each for its own reason. BUF_REG_OFF_DAEMON only widens WHO may
// issue REGISTER_IO_BUF / UNREGISTER_IO_BUF -- commands this daemon never issues -- and
// ublk_ctrl_add_dev() in drivers/block/ublk_drv.c force-sets it in the negotiated flags
// of EVERY device it creates, so refusing it would refuse every adoption on such a
// kernel rather than every unservable one. INTEGRITY requires USER_COPY -- the same
// function answers EINVAL for one without the other -- so the only registration that
// could carry it is one already refused for USER_COPY. QUIESCE, PER_IO_DAEMON,
// USER_RECOVERY_FAIL_IO, UNPRIVILEGED_DEV and SAFE_STOP_DEV are control plane: they change
// what a control command does or who may issue it, never what the serving loop has to do per
// request, so they stay accepted.
//
// A BLACKLIST, deliberately, and this is the tradeoff it buys: a whitelist of the bits
// this transport implements is structurally stronger, since an unknown future bit that
// changed the data plane would be refused instead of silently accepted, but it would
// also refuse every harmless future CONTROL-plane bit -- which is most of them -- and
// make accepting one a library change rather than a kernel upgrade.
static constexpr uint64_t UBLK_F_UNSUPPORTED_MODES =
    UBLK_F_NEED_GET_DATA | UBLK_F_USER_COPY | UBLK_F_BATCH_IO |
    UBLK_F_AUTO_BUF_REG | UBLK_F_ZONED | UBLK_F_SHMEM_ZC;

struct UblkDeviceImpl : IBlkDevice {
    UblkController::Config cfg;
    fs::IFile* backend = nullptr;

    int64_t dev_id = -1;          // the kernel device id; -1 = not registered

    // The ONLY writer of dev_id: node_path is derived from it and blk.h promises
    // get_device_node() is stable for the session, so a caller may be holding the
    // pointer while another thread calls again. Updating both here keeps them
    // from drifting and makes get_device_node() a pure read (as nbd's and tcmu's
    // already are) instead of a rewrite of a member buffer on every call.
    void set_dev_id(int64_t id) {
        dev_id = id;
        if (id < 0)
            node_path[0] = '\0';
        else
            snprintf(node_path, sizeof(node_path), "/dev/ublkb%llu", (unsigned long long)id);
    }
    std::atomic<uint64_t> dev_sectors{0};
    uint64_t features = 0;
    uint64_t spin_us = 0;
    uint64_t negotiated_flags = 0;   // dev_info.flags as accepted by the driver

    UblkCtrl ctrl;

    int lock_fd = -1;
    int cdev_fd = -1;
    uint32_t op_fetch = UBLK_U_IO_FETCH_REQ;    // encoded vs legacy, from the
    uint32_t op_commit = UBLK_U_IO_COMMIT_AND_FETCH_REQ;   // negotiated flags
    uint32_t max_io_buf_bytes = IO_BUF_BYTES;
    uint16_t queue_depth = DEFAULT_QUEUE_DEPTH;
    uint16_t nr_queues = 1;

    struct Queue {
        UblkDeviceImpl* d = nullptr;
        photon::CascadingEventEngine* ce = nullptr;   // the queue's io_uring ring
        const ublksrv_io_desc* cmd_buf = nullptr;   // mmap'd off /dev/ublkcN, PROT_READ
        size_t cmd_buf_sz = 0;
        char* bufs = nullptr;    // queue_depth * max_io_buf_bytes, page-aligned
        photon::thread* pump_th = nullptr;
        // The coroutine that will run queue_teardown for this queue, created by
        // queue_setup as its FIRST act and therefore born on the vcpu that owns this
        // queue -- which is the whole point: a coroutine created there needs no
        // migration to run there, and a teardown that needs no migration and no
        // allocation has nothing that can be refused. It parks on teardown_go for the
        // life of the queue. Null means queue_setup never got past creating it, which
        // in turn means this queue owns no ring, no pump and no tags -- the invariant
        // run_queue_teardown's in-place fallback rests on.
        photon::thread* teardown_th = nullptr;
        std::vector<photon::thread*> tag_ths;   // one coroutine per tag
        photon::semaphore fetches_issued;   // queue_setup waits for the initial fetches
        // Released by run_queue_teardown to let teardown_th run. Signalling a semaphore
        // is safe across vcpus, which is why the caller may be anywhere; what must not
        // cross is the teardown work itself, and that stays on the owning vcpu with
        // teardown_th.
        photon::semaphore teardown_go{0};   // NSDMI, not {}: semaphore's ctor is explicit
        // photon::now at the last completion this queue's ring delivered -- the anchor
        // of the pump's finite spin_us window. The TAGS stamp it, not the pump, because
        // the pump cannot see a completion: CascadingEventEngine::wait_for_events
        // returns the number of fd-interest events it delivered, and a queue ring
        // registers none -- every cqe it reaps belongs to a parked tag, which it resumes
        // without counting anything. So the count the pump would key a window on is
        // always 0, and without this stamp the window would open once at setup and then
        // stay closed for the life of the queue however much I/O it served. Written by
        // the tags and read by the pump, both of which queue_setup puts on the owning
        // vcpu, so it needs no synchronisation.
        uint64_t last_work = 0;
        std::atomic<uint32_t> in_flight{0};   // serving (fetched-not-yet-committed)
        uint16_t qid = 0;
        bool stopping = false;       // tags: exit at the next checkpoint
        bool pump_stop = false;      // pump: exit -- set FIRST; see queue_teardown

        char* buf(uint16_t tag) { return bufs + (size_t)tag * d->max_io_buf_bytes; }
    };
    std::vector<Queue*> queues;

    bool own_backend = false;
    bool started = false;
    bool created = false;         // we ADD_DEV'd it (vs re-attached a quiesced one)
    bool read_only = false;
    // An ordinary WRITE -- and a WRITE_ZEROES, which lands zeroes the same way -- has to
    // be on stable storage before its completion is published. The exact complement of
    // want_attrs()'s volatile-cache/FUA advertisement, derived from the same word in the
    // constructor so the two cannot drift. Same name, same decision and same default as
    // the shared virtio engine's write_through (utils.h) and nbd's, which is where the
    // reasoning is written out; serve_req()'s WRITE and WRITE_ZEROES have the ublk half
    // of it, and its DISCARD explains why a discard owes no persist at all. The default
    // is never observed -- the constructor always derives it -- and is true for the same
    // reason theirs is: a path that failed to derive it would be slow rather than lossy.
    bool write_through = true;
    uint8_t sector_shift = 9;

    // The scope directory this device claims its tombstone in, handed over by the
    // UblkController that built it. COPIED, not borrowed: a device may outlive its
    // controller.
    char lock_dir[SCOPE_DIR_BUF] = {};

    UblkDeviceImpl(const UblkController::Config& c, const char* ldir) : cfg(c) {
        snprintf(lock_dir, sizeof(lock_dir), "%s", ldir);   // the controller's bounded copy
        sector_shift = cfg.info.sector_size_shift;
        features = cfg.info.features;
        read_only = cfg.read_only;
        // Derived once, off the same word want_attrs() advertises from: no
        // FEATURE_FLUSH means no UBLK_ATTR_VOLATILE_CACHE and no UBLK_ATTR_FUA, and a
        // device registered without either has no command the kernel can send to ask
        // it to persist anything. The config is immutable, so this needs no per-start()
        // reset -- and deriving it anywhere else would risk the two halves of one
        // decision disagreeing about which mode the device is in.
        write_through = !(features & FEATURE_FLUSH);
        spin_us = cfg.spin_us;
        dev_sectors = cfg.info.size >> UBLK_SECTOR_SHIFT;
        // a cfg field left 0 means "default", and the config is immutable, so
        // these are derived exactly once -- no per-start() reset needed
        if (cfg.queue_depth)
            queue_depth = (uint16_t)std::min<uint32_t>(cfg.queue_depth, UBLK_MAX_QUEUE_DEPTH);
        if (cfg.queues)
            nr_queues = (uint16_t)std::min<uint32_t>(cfg.queues, MAX_QUEUES);
        // The effective half of the descriptor; blk.h documents each axis. ublk is the
        // transport whose detach(false) really does skip the I/O wait: stop_serving
        // drains in_flight only when asked to flush, and queue teardown abandons rather
        // than waits, so what is left is the QUIESCED poll -- a bounded wait on the
        // kernel. shutdown() REFUSES rather than forcing: it gates on TRY_STOP_DEV,
        // which answers EBUSY for as long as an initiator holds the node, and after
        // mgmt_timeout of that it returns EBUSY with nothing torn down and the node
        // still there. Measured on 7.0.0-34-generic -- 201 EBUSY answers over 2.19 s at
        // the default 2000 ms, on a LIVE and on a QUIESCED device alike. The path with no
        // liveness check to consult is destroy_orphan(), whose DEL_DEV is a different
        // operation carrying a different contract; it used to be cited here, which put
        // the descriptor one level below the axis blk.h asks about.
        // FEATURE_DISCARD_AS_ZEROES is not offered: the kernel's ublk_params carry
        // discard and write zeroes limits back, not a read-zero promise, so
        // params_features() could not reconstruct the bit and validate_params()
        // would refuse every reattachment of a config that asked for it.
        cfg.info.offered = FEATURE_FLUSH | FEATURE_DISCARD | FEATURE_WRITE_ZEROES;
        cfg.info.backlog = BlkBacklog::KernelSide;
        cfg.info.shutdown_refusal = BlkShutdownRefusal::RefusesWhenAttached;
        cfg.info.resize_effect = BlkResizeEffect::NotifiedOrFailed;
        cfg.info.adoption = BlkAdoption::Full;
        cfg.info.detach_no_wait = true;
    }

    // pure config validation -- no I/O, no kernel access. The factory runs it
    // before constructing, so a constructed device is always config-valid.
    static int validate(const UblkController::Config& c) {
        if (validate_info(c.info, /*virtio=*/false) < 0)
            return -1;
        // The serving loop speaks only the plain data plane: FETCH hands over a buffer
        // address and COMMIT carries the result. The modes UBLK_F_UNSUPPORTED_MODES
        // names negotiate a different sequence it does not implement, so a request would
        // strand rather than complete -- refuse them here, before ADD_DEV, rather than at
        // run time.
        if (c.flags & UBLK_F_UNSUPPORTED_MODES)
            LOG_ERROR_RETURN(EINVAL, -1, "ublk: cfg.flags ` negotiates a mode this transport does not serve", c.flags);
        return 0;
    }

    const BlkDevInfo& get_info() const override { return cfg.info; }

    // What this KERNEL can do, read off the flags it answered ADD_DEV/GET_DEV_INFO with.
    // Both bits are maskable by the driver's UBLK_F_ALL, so one the running kernel does
    // not implement comes back clear: the reply is the capability answer, not an echo of
    // the request. Two axes in blk.h are decided here and nowhere else --
    //   UBLK_F_SAFE_STOP_DEV  the kernel has UBLK_CMD_TRY_STOP_DEV, i.e. a stop that
    //                         answers EBUSY while the node has openers instead of waiting
    //                         for them. The driver force-sets this bit on every device it
    //                         creates, so it needs no request from us.
    //   UBLK_F_UPDATE_SIZE    the kernel has UBLK_CMD_UPDATE_SIZE. We request it; a kernel
    //                         that does not know it masks the bit off.
    // Before start() there is no reply to read, so the constructor's values stand: the
    // transport's best case, which is what blk.h promises for a constructed device.
    void publish_capabilities() {
        cfg.info.shutdown_refusal = (negotiated_flags & UBLK_F_SAFE_STOP_DEV)
                                        ? BlkShutdownRefusal::RefusesWhenAttached
                                        : BlkShutdownRefusal::WaitsForAttached;
        cfg.info.resize_effect = (negotiated_flags & UBLK_F_UPDATE_SIZE)
                                     ? BlkResizeEffect::NotifiedOrFailed
                                     : BlkResizeEffect::Unsupported;
    }

    ~UblkDeviceImpl() {
        if (started || dev_id >= 0) {
            if (shutdown() < 0 && started) {
                // e.g. EBUSY: the initiator holds the disk. Never leave a live
                // device served with a backend we're about to delete: stop
                // serving and leave a quiesced, recoverable orphan instead
                stop_serving(false);
                release_lock();
                started = false;
            }
        }
        // A shutdown() that propagated a DEL_DEV failure has already stopped
        // serving, so the branch above skips it -- but it kept the flock (the
        // registration survives), and lock_fd is a plain member that would
        // outlive this object. devlock_release() is a no-op on -1, so the paths
        // that did release it are unaffected.
        release_lock();
        // Unconditional, and safe because of what stop_serving above actually does: it
        // joins the teardown coroutine of every queue, and queue_teardown joins the pump
        // and every tag before it returns. So no coroutine is left that could call into
        // this backend by the time it is deleted. That join is the whole reason the
        // teardown has to run on the queue's own vcpu -- see run_queue_teardown.
        release_backend();
        ctrl.fini();
    }

    // Delete a backend this object owns and forget it either way, so that neither
    // caller can delete it a second time. The destructor and a successful shutdown()
    // are the only two: start() releases a previous session's backend itself, guarded
    // on `backend != bk`, because it is about to store a new one and may be storing
    // back the very pointer it owns.
    void release_backend() {
        if (own_backend)
            delete backend;
        backend = nullptr;
        own_backend = false;
    }

    // ----- the IO path -----

    // serve the request currently occupying `tag`; returns the value to
    // commit (bytes completed, or -errno). Does NOT commit -- tag_loop owns
    // that decision: a teardown interrupt must leave the request uncommitted
    // so the quiesce REISSUEs it instead of feeding the initiator an EINTR-
    // induced error
    int32_t serve_req(Queue* q, uint16_t tag) {
        const auto iod = &q->cmd_buf[tag];
        uint8_t op = iod->op_flags & 0xff;
        uint64_t len = (uint64_t)iod->nr_sectors << UBLK_SECTOR_SHIFT;
        uint64_t off = iod->start_sector << UBLK_SECTOR_SHIFT;
        int32_t res;
        switch (op) {
        case UBLK_IO_OP_READ: {
            if (len > max_io_buf_bytes) {   // the kernel caps via max_sectors; defensive
                res = -EINVAL;
                break;
            }
            iovec v{q->buf(tag), (size_t)len};
            ssize_t r = backend->preadv(&v, 1, off);
            res = (r == (ssize_t)len) ? (int32_t)len : -EIO;
            break;
        }
        case UBLK_IO_OP_WRITE: {
            if (read_only) { res = -EROFS; break; }
            if (len > max_io_buf_bytes) {   // same defensive bound as READ
                res = -EINVAL;
                break;
            }
            iovec v{q->buf(tag), (size_t)len};
            // UBLK_IO_F_* constants are numbered in the raw op_flags space
            // (bit >= 8); the kernel sets them directly, so no >> 8 here
            bool fua = iod->op_flags & UBLK_IO_F_FUA;   // set only if we advertised FUA
            ssize_t w = backend->pwritev(&v, 1, off);
            if (w != (ssize_t)len) {
                res = -EIO;
                break;   // nothing landed, so there is nothing to make durable
            }
            // The persist is pwritev + fdatasync, not pwritev2(RWF_DSYNC): pwritev2 is
            // not pure virtual and its base body discards `flags` and forwards to
            // pwritev, so a backend that does not override it would complete this
            // request before the bytes were durable -- and the completion is the
            // device's word that they are. fdatasync is pure virtual, so every backend
            // answers it. Same choice and same reasoning as the shared virtio engine's
            // write-through path and nbd's FUA write, which is what keeps a backend that
            // does override pwritev2 from behaving differently per transport.
            //
            // Two callers of that persist, and they are disjoint rather than redundant.
            // `fua` is a request the kernel made, and it could only make it because
            // want_attrs() advertised UBLK_ATTR_FUA. write_through is the case where
            // want_attrs() advertised neither that nor UBLK_ATTR_VOLATILE_CACHE, and
            // then the kernel sets no write cache on the gendisk: the block layer reads
            // every completion as already durable, so it sends no UBLK_IO_OP_FLUSH and
            // can set no UBLK_IO_F_FUA either, and this ordinary WRITE's completion is
            // the only place durability was ever promised. A buffered backend has not
            // reached stable storage when pwritev returns, so the promise would be
            // false. That is what a client with no FEATURE_FLUSH is entitled not to have
            // to ask about -- the same entitlement utils.h states for a driver that
            // declined VIRTIO_BLK_F_FLUSH. Syncing while FEATURE_FLUSH IS present would
            // be the needless syscall per write that advertising the cache exists to
            // avoid: there the kernel has a FLUSH command and uses it.
            //
            // WRITE_ZEROES below carries the same obligation on the same predicate;
            // DISCARD carries none, and each of the two says why at its own case.
            res = (!(fua || write_through) || backend->fdatasync() == 0) ? (int32_t)len : -EIO;
            break;
        }
        case UBLK_IO_OP_FLUSH:
            res = backend->fdatasync() == 0 ? 0 : -EIO;
            break;
        case UBLK_IO_OP_DISCARD:
            // The one write-ish op that persists NOTHING, and that is not an omission.
            // Linux never attaches a durability ask to a discard in the first place:
            // blk_alloc_discard_bio() in block/blk-lib.c allocates REQ_OP_DISCARD with
            // neither REQ_PREFLUSH nor REQ_FUA, and blk_insert_flush() converts neither
            // into a postflush for a payload-less hint. So a discard's completion has
            // never been a durability promise, with a volatile cache advertised or not,
            // and there is nothing here for write_through to make true.
            if (read_only) { res = -EROFS; break; }
            if (backend->trim(off, len) < 0 && errno != EOPNOTSUPP && errno != ENOSYS) {
                res = -EIO;
                break;
            }
            res = (int32_t)len;
            break;
        case UBLK_IO_OP_WRITE_ZEROES: {
            if (read_only) { res = -EROFS; break; }
            // Zeroing LANDS DATA -- zero_range's hole punch, or the fallback's pwritev of
            // a zero buffer -- so it owes exactly what the ordinary WRITE above owes, for
            // the same reason and under the same two callers: a UBLK_IO_F_FUA the kernel
            // could only set because want_attrs() advertised FUA, or write_through, which
            // is the case where want_attrs() advertised neither cache bit. Then the kernel
            // sets no write cache on the gendisk, so blk_insert_flush builds no flush
            // policy at all and strips REQ_PREFLUSH -- and, FUA being unsupported, REQ_FUA
            // -- before the request reaches us (blk_insert_flush() in block/blk-flush.c;
            // the contract is Documentation/block/writeback_cache_control.rst). No
            // compensating flush
            // exists to send, so this completion is the only place durability was ever
            // promised, and a zero_range or pwritev that returned has left the zeroes in
            // the backend's page cache and nowhere else.
            bool fua = iod->op_flags & UBLK_IO_F_FUA;   // set only if we advertised FUA
            if (zero_fill(backend, off, len) != 0) {
                res = -EIO;
                break;   // nothing was zeroed, so there is nothing to make durable
            }
            res = (!(fua || write_through) || backend->fdatasync() == 0) ? (int32_t)len : -EIO;
            break;
        }
        default:
            res = -EOPNOTSUPP;
            break;
        }
        return res;
    }

    // one coroutine per tag: FETCH parks until a request occupies the tag;
    // serve it; COMMIT_AND_FETCH lands the commit kernel-side at issue time
    // and parks again on its fetch half. Teardown interrupts the park (the
    // engine cancels the uring_cmd; the already-landed commit is unaffected).
    void tag_loop(Queue* q, uint16_t tag) {
        ublksrv_io_cmd c;
        memset(&c, 0, sizeof(c));
        c.q_id = q->qid;
        c.tag = tag;
        c.addr = (uint64_t)(uintptr_t)q->buf(tag);
        uint32_t op = op_fetch;
        // no yield between this signal and the eager submit inside the first
        // iouring_uring_cmd below, so once queue_setup's wait() returns, every
        // initial fetch is in flight (START_DEV / END_USER_RECOVERY require it)
        q->fetches_issued.signal(1);
        for (;;) {
            int32_t r = iouring_uring_cmd(cdev_fd, op, &c, sizeof(c), Timeout(), q->ce);
            // This return IS a reaped uring_cmd completion -- the ring's only kind --
            // and the pump is told nothing about it (see Queue::last_work), so the tag
            // rearms the queue's finite spin window itself. Stamped before the stopping
            // check because a completion is a completion whichever way the loop leaves.
            q->last_work = photon::now;
            if (q->stopping)
                break;   // teardown: leave any arrived request to the REISSUE
            if (r != UBLK_IO_RES_OK) {
                if (r > 0 || errno != ENODEV)   // ENODEV = ABORT: the device is going away
                    LOG_ERROR("ublk fetch failed, dev ` qid ` tag ` r `, ", dev_id, q->qid, tag, r, ERRNO());
                break;
            }
            q->in_flight++;
            int32_t result = serve_req(q, tag);
            q->in_flight--;
            if (q->stopping)
                break;   // interrupted mid-serve: uncommitted, REISSUE requeues it
            c.result = result;
            op = op_commit;
        }
    }

    // one pump coroutine per queue: submits nothing (eager_submit) and reaps
    // cqes, resuming the parked tag coroutines. Must share the tags' vcpu, and
    // must outlive them: an interrupted tag's ASYNC_CANCEL choreography needs
    // the pump to reap cqes (possibly in separate batches) until the tag exits
    void pump(Queue* q) {
        while (!q->pump_stop) {
            // The window is anchored on the tags' stamp rather than on anything this
            // loop can observe: the wait below counts fd-interest deliveries, which a
            // queue ring never has, so it returns 0 on a pass that reaped completions
            // and resumed tags just the same.
            bool spin = spin_us == UINT32_MAX ||
                        (spin_us && photon::now - q->last_work < spin_us);
            ssize_t n = q->ce->wait_for_events(nullptr, 0, spin ? Timeout(0) : Timeout());
            if (n < 0) {
                if (q->pump_stop) break;
                if (errno != EINTR) {
                    LOG_WARN("ublk pump wait failed, ", ERRNO());
                    photon::thread_usleep(1000);
                }
                continue;
            }
            if (spin)
                photon::thread_yield();
        }
    }

    // queue setup/teardown run on the queue's OWNING vcpu (the initial fetches
    // bind the per-tag daemon task)
    int queue_setup(Queue* q) {
        // Create the teardown coroutine FIRST, before anything this queue could own
        // exists. Two reasons, and the order is what makes the second one hold:
        //
        // * queue_setup runs inside queue_owner, which migrate_to_pool has already
        //   landed on the owning vcpu, so a coroutine created here is born where the
        //   teardown has to run and never needs moving. That matters because photon
        //   moves only a thread that is READY and already on the caller's vcpu.
        //   Allocating it here rather than at teardown also moves the only failure this
        //   mechanism has -- thread_create returning null -- to a point where failing is
        //   cheap and already handled: queue_setup returns -1, start_serving propagates
        //   it, and start() rolls back. Teardown had no such fallback, which is what
        //   made a hop that could not be made have to be refused.
        // * Creating it before the mmap, the buffers, the ring, the pump and the tags
        //   means a null teardown_th can only ever describe a queue that owns none of
        //   them. run_queue_teardown tears such a queue down in place, and that is safe
        //   precisely because there is nothing of this queue's on the owning vcpu to
        //   race.
        q->teardown_th = photon::thread_create(&UblkDeviceImpl::queue_teardown_thunk, q);
        if (!q->teardown_th)
            LOG_ERROR_RETURN(ENOMEM, -1, "ublk: cannot create the teardown coroutine of queue `, dev `",
                             q->qid, dev_id);
        photon::thread_enable_join(q->teardown_th);
        // The mapping's length and offset are the driver's own PAGE-SIZED arithmetic, so
        // the page has to be the host's rather than an assumed one -- see
        // ublk_cmd_buf_geometry. A sysconf that answers nothing usable is fatal here
        // instead of defaulted: guessing 4096 is the bug this derives around, and what it
        // buys is an EINVAL from the mmap below or, at a stride that happens to align, a
        // silent mapping of another queue's descriptors.
        long pg = ::sysconf(_SC_PAGESIZE);
        if (pg <= 0)
            LOG_ERRNO_RETURN(0, -1, "ublk: the host page size is unknown, dev ` qid `", dev_id, q->qid);
        off_t off = 0;
        ublk_cmd_buf_geometry(queue_depth, q->qid, (size_t)pg, &q->cmd_buf_sz, &off);
        void* m = ::mmap(nullptr, q->cmd_buf_sz, PROT_READ, MAP_SHARED | MAP_POPULATE,
                         cdev_fd, off);
        if (m == MAP_FAILED)
            LOG_ERRNO_RETURN(0, -1, "ublk cmd buf mmap failed, dev ` qid `", dev_id, q->qid);
        q->cmd_buf = (const ublksrv_io_desc*)m;
        // 4096 here is an ALIGNMENT FLOOR for the data buffers, not a page-derived
        // quantity, and deliberately not sysconf(_SC_PAGESIZE): nothing in the ublk ABI
        // asks for a page-aligned IO buffer, and a larger page would only over-align.
        if (::posix_memalign((void**)&q->bufs, 4096, (size_t)queue_depth * max_io_buf_bytes))
            LOG_ERROR_RETURN(ENOMEM, -1, "ublk io buffers alloc failed, dev ` qid `", dev_id, q->qid);
        iouring_args args;
        args.queue_depth = (uint32_t)queue_depth * 2;   // every tag parks one cmd,
                                                        // plus slack for teardown cancels
        args.register_files = false;
        args.eager_submit = true;   // tags submit before parking; the pump only reaps
        q->ce = new_iouring_cascading_engine(args);
        if (!q->ce)
            LOG_ERROR_RETURN(ENOMEM, -1, "failed to create the io_uring engine of ublk queue `, dev `",
                             q->qid, dev_id);
        q->stopping = false;
        q->pump_stop = false;
        q->in_flight = 0;
        // the finite spin window opens here: a queue that has completed nothing yet is
        // exactly one whose last completion is now. Set before the pump is created, so
        // its first pass cannot read the field's zero initialiser as an expired window.
        q->last_work = photon::now;
        q->pump_th = photon::thread_create11(&UblkDeviceImpl::pump, this, q);
        photon::thread_enable_join(q->pump_th);
        // queue_depth long-lived coroutines per queue, each calling into the
        // caller's backend IFile via serve_req. BlkConfig::stack_size says how big
        // they are, and it is the caller's to choose: how many there are per queue
        // is fixed here, but a device may have many queues.
        //
        // The create is checked because fetches_issued.wait() below is a token
        // committed BEFORE these creates: a nullptr return would hang it forever
        // and hand thread_enable_join a null. Only successful ones are pushed,
        // and queue_teardown is null-safe on a partially set-up queue, which is
        // what start()'s rollback runs for every queue on this -1.
        uint32_t stack = cfg.stack_size;
        for (uint32_t tag = 0; tag < queue_depth; tag++) {
            auto th = photon::thread_create11(stack, &UblkDeviceImpl::tag_loop, this, q, (uint16_t)tag);
            if (!th)
                LOG_ERROR_RETURN(ENOMEM, -1, "ublk: cannot create the tag ` coroutine of queue `, dev `",
                                 tag, q->qid, dev_id);
            photon::thread_enable_join(th);
            q->tag_ths.push_back(th);
        }
        Timeout fetch_tmo = cfg.mgmt_timeout == -1ul ? Timeout() : Timeout(cfg.mgmt_timeout);
        if (q->fetches_issued.wait(queue_depth, fetch_tmo) < 0)
            LOG_ERROR_RETURN(ETIMEDOUT, -1, "ublk: queue ` issued ` of ` initial fetches before the control deadline",
                             q->qid, (int64_t)q->fetches_issued.count(), (int64_t)queue_depth);
        return 0;
    }

    void queue_teardown(Queue* q) {
        q->stopping = true;
        // ublk's parked FETCH uring_cmds cannot be cancelled on request (the
        // driver has no cancel hook), so the engine's interrupt->ASYNC_CANCEL
        // dance would strand a tag forever: abandon the ring, turning each
        // interrupt into an immediate -1 return. Tags caught mid-serve exit at
        // their next yield (backend IO interrupted); their uncommitted requests
        // are REISSUEd by the quiesce that follows the cdev close.
        //
        // The pump goes FIRST. An abandoned caller returns without waiting for
        // its completion, so its stack-held ioCtx dies while the kernel still
        // points at it -- and reaping routes every completion unconditionally.
        // The tag joins below yield this vcpu, so a pump still running would
        // write res/done into freed (and pool-recycled) coroutine stack and
        // interrupt a stale photon::thread* whenever a request lands mid-teardown
        // (the device is still LIVE and every tag parks one un-cancellable cmd).
        // After abandon the tags need no cqe to wake them, so stopping the pump
        // early costs nothing -- and it is this ring's ONLY reaper: a cascading
        // engine is registered with no master, so nothing else calls into it.
        if (q->pump_th) {
            q->pump_stop = true;
            photon::thread_interrupt(q->pump_th);
            photon::thread_join((photon::join_handle*)q->pump_th);
            q->pump_th = nullptr;
        }
        if (q->ce)
            iouring_abandon(q->ce);
        for (auto th : q->tag_ths)
            photon::thread_interrupt(th);
        for (auto th : q->tag_ths)
            photon::thread_join((photon::join_handle*)th);
        q->tag_ths.clear();
        if (q->ce) {   // ring exit force-completes the abandoned cmds; their
            delete q->ce;   // cqes die unreaped (no reaper is left)
            q->ce = nullptr;
        }
        if (q->cmd_buf) {
            ::munmap((void*)q->cmd_buf, q->cmd_buf_sz);
            q->cmd_buf = nullptr;
        }
        ::free(q->bufs);
        q->bufs = nullptr;
    }

    uint32_t in_flight_all() {
        uint32_t n = 0;
        for (auto q : queues)
            n += q->in_flight.load();
        return n;
    }

    // ----- serving orchestration -----

    // One owner coroutine per queue, migrated once. The migration has to happen
    // BEFORE the queue's ring exists rather than after: queue_setup creates the
    // io_uring ring, the pump and every tag coroutine, and all of them must share
    // one vcpu because the submission queue is not thread-safe. Migrating the pump
    // afterwards would leave the tags submitting on the caller's vcpu while the
    // pump reaps on another; migrating the tags too is impossible, because by the
    // time queue_setup returns they are all parked in wait_for_events and
    // thread_migrate only accepts a READY thread. So the coroutine that RUNS
    // queue_setup is the thing that gets migrated, and everything it creates
    // inherits its vcpu -- no pinning needed, and the pool's cursor is drawn
    // exactly once per queue.
    struct OwnerArg {
        UblkDeviceImpl* d;
        Queue* q;
        photon::semaphore done{0};   // NSDMI, not {}: semaphore's ctor is explicit
        int err = 0;
    };

    static void* queue_owner(void* a) {
        auto* oa = (OwnerArg*)a;
        if (oa->d->queue_setup(oa->q) < 0)
            oa->err = errno ? errno : EIO;
        oa->done.signal(1);
        return nullptr;   // the owner leaves; the pump it created stays
    }

    int start_serving() {
        if (check_pool_engines(cfg.pool) < 0)
            return -1;
        for (auto q : queues) {
            OwnerArg oa{this, q};
            auto th = photon::thread_create(&UblkDeviceImpl::queue_owner, &oa);
            if (!th)
                LOG_ERROR_RETURN(ENOMEM, -1, "ublk: cannot create the owner coroutine of queue `, dev `",
                                 q->qid, dev_id);
            photon::thread_enable_join(th);
            migrate_to_pool(cfg.pool, th);
            oa.done.wait(1);
            photon::thread_join((photon::join_handle*)th);
            if (oa.err)
                LOG_ERROR_RETURN(oa.err, -1, "ublk queue ` setup failed, dev `", q->qid, dev_id);
        }
        return 0;
    }

    // queue_teardown interrupts and joins the tag coroutines and stops the pump, all of
    // which live on the vcpu that owns this queue, so it has to run there too -- the same
    // submission-queue rule that put them on one vcpu to begin with. The io_uring
    // submission side is not thread-safe, and q->pump_stop is a plain bool that is the only
    // condition either of the pump's two exit tests reads, so a write to it from a second
    // OS thread that the pump never sees leaves it re-parked in wait_for_events and
    // queue_teardown's join waits on it forever. photon's thread_interrupt and thread_join
    // ARE safe across vcpus -- the interrupt reaches another vcpu's run queue through
    // vcpu_t::move_to_standbyq_atomic -- and iouring_abandon is a single m_generation++, so
    // that hang, and not a use-after-free, is what keeping the teardown on the owning vcpu
    // prevents.
    //
    // The coroutine that runs it is created by queue_setup at START time, already on that
    // vcpu, and this only wakes it. That removes the failure mode instead of handling it: a
    // teardown-time hop needed an allocation (thread_create can answer ENOMEM) and a
    // migration (thread_migrate refuses a thread that is not READY, or that is not already
    // on the caller's vcpu), and neither is left to do here. Signalling a semaphore and
    // joining a thread are both cross-vcpu safe, so the caller may be anywhere -- including
    // a destructor on the vcpu's main coroutine, which is the case that used to have no good
    // answer.
    //
    // Migrating the CALLER was never that answer, and this is measured rather than
    // reasoned: thread_migrate does accept CURRENT, but from a vcpu's main coroutine it
    // answers 0 and DOES NOT MOVE, because defer_migrate_current returns success
    // unconditionally and the do_defer_migrate callback that performs the move is void, so
    // the move's own verdict is discarded. A probe that self-migrated the main coroutine
    // into a pool vcpu read back its own vcpu unchanged after a 0 return, and the process
    // then died in std::thread::join with "Resource deadlock avoided". The same call from a
    // spawned coroutine works, which is why every self-migration in this repo is inside one.
    static void* queue_teardown_thunk(void* a) {
        auto* q = (Queue*)a;
        // Parked for the whole life of the queue, and deliberately the UNINTERRUPTIBLE
        // wait: nothing interrupts this coroutine -- queue_teardown's interrupts are aimed
        // at the pump and the tags -- so the interruptible form would only add a spurious
        // wakeup path that no caller can use, and one that could start a teardown nobody
        // asked for.
        q->teardown_go.wait(1);
        q->d->queue_teardown(q);
        return nullptr;
    }

    // Tear one queue down, on the vcpu that owns it. Cannot fail, and the two branches are
    // not a fast path plus a less trustworthy fallback: a null teardown_th means
    // queue_setup's very first act never happened, so this queue owns no ring, no pump and
    // no tags, there is nothing of its on the owning vcpu, and queue_teardown on it is the
    // null-safe walk over a half-built Queue that start()'s rollback has always performed.
    void run_queue_teardown(Queue* q) {
        if (!q->teardown_th) {
            queue_teardown(q);
            return;
        }
        q->teardown_go.signal(1);
        // Joined unconditionally: queue_setup made it joinable, and skipping this would
        // leak the coroutine and its stack. The join is what makes it safe to free the
        // Queue and, above this, the device -- every coroutine that dereferences either is
        // finished by the time it returns.
        photon::thread_join((photon::join_handle*)q->teardown_th);
        q->teardown_th = nullptr;
    }

    // Stop every queue, then release what only a serving device holds. Cannot fail, and
    // the ordering is what makes that true rather than optimistic: run_queue_teardown
    // joins the coroutine that ran queue_teardown, so when a Queue is deleted here no
    // pump, tag or ring of its is left to dereference it, and no parked FETCH uring_cmd
    // is outstanding on cdev_fd when that is closed either.
    void stop_serving(bool flush) {
        if (flush)
            while (in_flight_all())
                photon::thread_usleep(1000);
        for (auto q : queues) {
            run_queue_teardown(q);
            delete q;
        }
        queues.clear();
        if (cdev_fd >= 0) {
            ::close(cdev_fd);   // releases UB_STATE_OPEN; the device quiesces
            cdev_fd = -1;
        }
    }

    // ----- flock (the orphan-detection liveness key, shared namespace) -----

    int acquire_lock(uint32_t id) {
        char name[32];
        snprintf(name, sizeof(name), "ublk-%u.lock", id);
        if (devlock_acquire(lock_dir, name, &lock_fd) < 0) {
            if (errno == EBUSY)
                LOG_ERROR_RETURN(EBUSY, -1, "ublk device ` is held by another live server", id);
            return -1;   // devlock_acquire logged it
        }
        return 0;
    }
    void release_lock() {
        devlock_release(lock_fd);
        lock_fd = -1;
    }

    // ----- device nodes -----

    int wait_node(const char* path) {
        for (int i = 0; i < 3000; i++) {
            if (::access(path, F_OK) == 0)
                return 0;
            photon::thread_usleep(1000);
        }
        LOG_ERROR_RETURN(ETIMEDOUT, -1, "device node ` did not appear within 3s", path);
    }

    int open_cdev() {
        char path[64];
        snprintf(path, sizeof(path), "/dev/ublkc%llu", (unsigned long long)dev_id);
        if (wait_node(path) < 0)
            return -1;
        cdev_fd = ::open(path, O_RDWR | O_CLOEXEC);
        if (cdev_fd < 0)
            LOG_ERRNO_RETURN(0, -1, "failed to open ", path);
        return 0;
    }

    // ----- params -----

    // the attrs to register for the CURRENT config; fill_params publishes
    // them, validate_params compares the registered ones against them.
    //
    // Dropping BOTH cache bits when the config has no FEATURE_FLUSH is a claim about
    // the device, not a missing feature: the kernel turns them into
    // blk_queue_write_cache(q, false, false), so the block layer believes every
    // completion is already durable and will ask for persistence with neither a
    // UBLK_IO_OP_FLUSH nor a UBLK_IO_F_FUA. serve_req()'s WRITE and WRITE_ZEROES --
    // every op that lands data -- have to make that claim true, and do it through
    // write_through, derived from this same test in the constructor. Keeping the two
    // halves on one predicate is what stops an attrs change here from silently turning a
    // durable device into a lying one.
    //
    // Not advertised unconditionally, either: params_features() reads FEATURE_FLUSH back
    // out of these two bits, so a VOLATILE_CACHE the config never asked for would make
    // list_orphans() report a feature the registration does not have and fail the
    // feature-drift half of validate_params() for every device built from a config
    // without FEATURE_FLUSH -- and SET_PARAMS is refused once a device has been used, so
    // nothing could repair the registration.
    uint32_t want_attrs() const {
        return (read_only ? UBLK_ATTR_READ_ONLY : 0) |
               ((features & FEATURE_FLUSH) ? (UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA) : 0);
    }

    void fill_params(ublk_params* p) {
        memset(p, 0, sizeof(*p));
        p->types = UBLK_PARAM_TYPE_BASIC;
        p->basic.attrs = want_attrs();
        p->basic.logical_bs_shift = sector_shift;
        p->basic.physical_bs_shift = sector_shift;
        p->basic.io_opt_shift = sector_shift;
        p->basic.io_min_shift = sector_shift;
        p->basic.max_sectors = max_io_buf_bytes >> UBLK_SECTOR_SHIFT;
        p->basic.dev_sectors = dev_sectors.load();
        if (features & (FEATURE_DISCARD | FEATURE_WRITE_ZEROES)) {
            p->types |= UBLK_PARAM_TYPE_DISCARD;
            p->discard.discard_granularity = 1u << sector_shift;
            // the commit result is a signed 32-bit BYTE count and a negative
            // result reads as -errno: cap the advertised range so a full-size
            // request still encodes. Any non-negative result completes these ops,
            // so the cap only has to keep the byte count inside int32.
            uint32_t cap = std::min<uint32_t>(1u << 22, (uint32_t)(INT32_MAX >> UBLK_SECTOR_SHIFT));
            p->discard.max_discard_sectors =
                (features & FEATURE_DISCARD) ? cap : 0;
            p->discard.max_write_zeroes_sectors =
                (features & FEATURE_WRITE_ZEROES) ? cap : 0;
            p->discard.max_discard_segments = 1;   // one contiguous range per request
        }
    }

    // re-attach validates cfg against the existing registration (drift = EINVAL)
    int validate_params() {
        ublk_params p;
        if (ctrl.get_params((uint32_t)dev_id, &p) < 0)
            LOG_ERROR_RETURN(0, -1, "ublk GET_PARAMS failed, dev `", dev_id);
        if (!(p.types & UBLK_PARAM_TYPE_BASIC) ||
            p.basic.dev_sectors != dev_sectors.load() ||
            p.basic.logical_bs_shift != sector_shift ||
            p.basic.attrs != want_attrs()) {
            // Name the likely cause when READ_ONLY is the WHOLE difference, because that is
            // the drift a config built by hand produces and the one a caller cannot repair:
            // list_orphans() reads the registered bit back into BlkDevInfo::read_only, so
            // the documented Config(record) recipe reproduces the registration and cannot
            // land here -- a descriptor somebody invented instead can. SET_PARAMS is
            // refused once a device has been used (see want_attrs()), so the answer is to
            // rebuild the config with the registration's read_only, not to fix the
            // registration. Gated on the size and shift agreeing so a missing BASIC param
            // type -- whose attrs then read as a zeroed word -- is not blamed on read_only.
            bool read_only_is_the_difference =
                (p.types & UBLK_PARAM_TYPE_BASIC) != 0 &&
                p.basic.dev_sectors == dev_sectors.load() &&
                p.basic.logical_bs_shift == sector_shift &&
                (p.basic.attrs ^ want_attrs()) == UBLK_ATTR_READ_ONLY;
            const char* likely = read_only_is_the_difference ?
                "the attrs differ by exactly READ_ONLY, so this config's read_only is not the registration's and no SET_PARAMS can repair a used device" :
                "the registered geometry or cache attributes are not this config's";
            LOG_ERROR_RETURN(EINVAL, -1,
                "ublk device ` config drift: registered size ` shift ` attrs `, requested size ` shift ` attrs ` -- ",
                dev_id, p.basic.dev_sectors, (int)p.basic.logical_bs_shift,
                (int)p.basic.attrs, dev_sectors.load(), (int)sector_shift, (int)want_attrs(), likely);
        }
        // BlkAdoption::Full is documented as checking the geometry AND the registered
        // feature set, and the attrs comparison above carries only FEATURE_FLUSH plus
        // the read-only flag: FEATURE_DISCARD and FEATURE_WRITE_ZEROES live in an
        // optional param type and in the two caps inside it, so a registration created
        // without them matched a config asking for them, and the other way round too.
        // SET_PARAMS is refused once a device has been used, so an adoption cannot bring
        // the kernel's queue limits up to (or down to) the request -- it can only
        // refuse, which is what keeps start() from publishing a cfg.info.negotiated the
        // registration does not have. Compared against exactly the value start()
        // publishes, so the two cannot disagree by construction.
        uint64_t want_feats = cfg.info.features & cfg.info.offered;
        uint64_t got_feats = params_features(p);
        if (got_feats != want_feats)
            LOG_ERROR_RETURN(EINVAL, -1, "ublk device ` feature drift: registered `, requested `", dev_id, got_feats, want_feats);
        return 0;
    }

    // ----- lifecycle -----

    void select_ops() {
        if (!(negotiated_flags & UBLK_F_CMD_IOCTL_ENCODE)) {
            op_fetch = UBLK_IO_FETCH_REQ;   // ancient kernel: legacy opcodes
            op_commit = UBLK_IO_COMMIT_AND_FETCH_REQ;
        }
    }

    void make_queues() {
        for (uint32_t i = 0; i < nr_queues; i++) {
            auto q = new Queue;
            q->d = this;
            q->qid = i;
            queues.push_back(q);
        }
    }

    int create_new(uint32_t want) {
        ublksrv_ctrl_dev_info info;
        memset(&info, 0, sizeof(info));
        info.dev_id = want;   // kernel treats UINT32_MAX as auto-assign
        info.nr_hw_queues = nr_queues;
        info.queue_depth = queue_depth;
        info.max_io_buf_bytes = max_io_buf_bytes;
        info.ublksrv_pid = ::getpid();
        info.flags = UBLK_F_USER_RECOVERY | UBLK_F_USER_RECOVERY_REISSUE |
                     UBLK_F_UPDATE_SIZE | UBLK_F_CMD_IOCTL_ENCODE |
                     UBLK_F_NO_AUTO_PART_SCAN | cfg.flags;
        if (ctrl.add_dev(&info) < 0)
            LOG_ERROR_RETURN(0, -1, "ublk ADD_DEV failed, want `", want);
        set_dev_id(info.dev_id);
        negotiated_flags = info.flags;
        publish_capabilities();
        // ADD_DEV's reply is the NEGOTIATED geometry, not an echo of the request: the
        // driver clamps nr_hw_queues to nr_cpu_ids (the count of POSSIBLE cpus, which a
        // host with offline cpus makes larger than the online count) and rounds
        // max_io_buf_bytes down to a page before it builds the tag set and copies the
        // dev_info back. make_queues() below has to serve the count the device actually
        // got -- serving the requested one mmaps descriptor rings for queue ids it does
        // not have, and ublk_ch_mmap bounds the mapping at nr_hw_queues and answers
        // EINVAL, so start() fails on the first queue past the clamp. Same adoption
        // attach_existing() does from GET_DEV_INFO.
        nr_queues = info.nr_hw_queues;
        queue_depth = info.queue_depth;
        max_io_buf_bytes = info.max_io_buf_bytes;
        created = true;
        select_ops();
        if (want == UINT32_MAX && acquire_lock((uint32_t)dev_id) < 0)
            return -1;
        if (open_cdev() < 0)
            return -1;
        make_queues();
        if (start_serving() < 0)   // fetches must be in before SET_PARAMS/START
            return -1;
        ublk_params p;
        fill_params(&p);
        if (ctrl.set_params((uint32_t)dev_id, &p) < 0)
            LOG_ERROR_RETURN(0, -1, "ublk SET_PARAMS failed, dev `", dev_id);
        if (ctrl.start_dev((uint32_t)dev_id, ::getpid()) < 0)
            LOG_ERROR_RETURN(0, -1, "ublk START_DEV failed, dev `", dev_id);
        char bpath[64];
        snprintf(bpath, sizeof(bpath), "/dev/ublkb%llu", (unsigned long long)dev_id);
        if (wait_node(bpath) < 0)
            return -1;
        LOG_INFO("ublk device started, ", VALUE(dev_id), VALUE(cfg.info.size),
                 VALUE((int)nr_queues), VALUE((int)queue_depth), bpath);
        return 0;
    }

    int attach_existing() {
        bool ok = false;
        // failing past make_queues() leaves pumps, tag coroutines, rings, the
        // queue buffers and cdev_fd behind, and neither caller can undo it:
        // start() rolls back the whole device (DEL_DEV + release_lock) and
        // shutdown() must go on to TRY_STOP/DEL_DEV a device it never served.
        // So tear the serving side down here. stop_serving() is a no-op on the
        // empty state the earlier failure points leave.
        DEFER(if (!ok) { int e = errno; stop_serving(false); errno = e; });
        ublksrv_ctrl_dev_info info;
        if (ctrl.get_info((uint32_t)dev_id, &info) < 0)
            LOG_ERROR_RETURN(0, -1, "ublk GET_DEV_INFO failed, dev `", dev_id);
        // adopt the existing queue geometry (it was fixed at ADD_DEV)
        nr_queues = info.nr_hw_queues;
        queue_depth = info.queue_depth;
        max_io_buf_bytes = info.max_io_buf_bytes;
        negotiated_flags = info.flags;
        publish_capabilities();
        select_ops();
        // An adopted registration may have been created by a daemon that spoke a data
        // plane this loop does not serve; attaching would strand its requests, so
        // refuse the adoption rather than take it over unservable.
        if (negotiated_flags & UBLK_F_UNSUPPORTED_MODES)
            LOG_ERROR_RETURN(EINVAL, -1, "ublk device ` is registered with mode flags ` this transport does not serve", dev_id, negotiated_flags);
        // Validate BEFORE asking the kernel to let us in. START_USER_RECOVERY is not a
        // read: it resets the registration's queue state (queue reinit, ready count, the
        // fetch completion), and an adoption we then refuse would have no way to undo
        // that -- END_USER_RECOVERY needs a daemon's fetches, which is exactly what we
        // declined to become. Measured on CI's 6.6 kernel: after a refused adoption, the
        // next adoption of the same registration failed START_USER_RECOVERY with EINVAL;
        // this reordering removes the only state-changing call between the two.
        if (validate_params() < 0)
            return -1;
        // the old daemon's quiesce work runs async after its fds close
        // uint64_t throughout: -1ul is UINT64_MAX, i.e. "no deadline", not a deadline
        // that wraps around
        uint64_t deadline = cfg.mgmt_timeout;
        while (ctrl.start_recovery((uint32_t)dev_id) < 0) {
            if (errno != EBUSY)
                LOG_ERRNO_RETURN(0, -1, "ublk START_USER_RECOVERY failed, dev ` state ` flags `",
                                 dev_id, (int)info.state, info.flags);
            if (deadline != -1ul && deadline <= 1000)
                LOG_ERROR_RETURN(ETIMEDOUT, -1, "ublk device ` never quiesced", dev_id);
            if (deadline != -1ul)
                deadline -= 1000;
            photon::thread_usleep(1000);
        }
        if (open_cdev() < 0)
            return -1;
        make_queues();
        if (start_serving() < 0)
            return -1;
        // END_USER_RECOVERY waits for all fetches and flips the device LIVE
        if (ctrl.end_recovery((uint32_t)dev_id, ::getpid()) < 0)
            LOG_ERROR_RETURN(0, -1, "ublk END_USER_RECOVERY failed, dev `", dev_id);
        LOG_INFO("ublk device recovered, ", VALUE(dev_id), VALUE(cfg.info.size));
        ok = true;
        return 0;
    }

    static bool parse_u32(const std::string& s, uint32_t* out) {
        if (s.empty()) return false;
        char* end = nullptr;
        unsigned long v = strtoul(s.c_str(), &end, 10);
        if (!end || *end || v > UINT32_MAX) return false;
        *out = (uint32_t)v;
        return true;
    }

    int start(fs::IFile* bk, bool ownership) override {
        if (started)
            LOG_ERROR_RETURN(EALREADY, -1, "ublk device already started");
        if (!bk)
            LOG_ERROR_RETURN(EINVAL, -1, "backend IFile is null");

        // A backend a previous session owned and detach() kept. detach() cannot
        // release it itself: it is also the rollback path of a failed start, where
        // the caller keeps the backend, and shutdown() is the one that releases. So
        // this is the only place that can, and without it the two assignments below
        // drop the sole reference to a file this object promised to delete.
        //
        // `!= bk` is what makes re-serving the SAME backend legal rather than fatal, and
        // detach(true) invites exactly that: blk.h's ownership contract releases an owned
        // backend at shutdown() or, when a shutdown() fails, at destruction, and hands it
        // back to the caller on a FAILED start() -- detach() is not one of its release
        // points. So start(A, true) -> detach(true) -> start(A, true) is a valid sequence
        // in which the caller re-asserts ONE ownership rather than transferring a second.
        // An unconditional release_backend() here deleted A and then stored the freed
        // pointer back into `backend` with own_backend still true: every later probe and
        // every request used a freed object, and shutdown() deleted it a second time. nbd,
        // vduse and vhost-user already guard this way. rollback() below still hands the
        // backend back WITHOUT deleting it, which stays correct for the same reason: a
        // failed start() is the caller's backend again, so there is nothing to leak.
        if (own_backend && backend && backend != bk) {
            delete backend;
            backend = nullptr;
            own_backend = false;
        }

        backend = bk;
        own_backend = ownership;

        // ublk has no uuid: the dev_id IS the identity. cfg.dev_id wins; a
        // decimal identity is the fallback (so a cfg built from a BlkDevInfo
        // returned by the controller's list_orphans() works). The recovery path
        // below adopts the registered geometry, which is authoritative over the
        // derived one.
        uint32_t want = cfg.dev_id;
        if (want == UINT32_MAX)
            parse_u32(cfg.info.identity, &want);

        bool ok = false;
        DEFER(if (!ok) { int e = errno; rollback(); errno = e; });

        if (ctrl.init() < 0)
            return -1;
        ctrl.cmd_timeout = cfg.mgmt_timeout;

        bool recover = false;
        if (want != UINT32_MAX) {
            if (acquire_lock(want) < 0)
                return -1;
            ublksrv_ctrl_dev_info info;
            if (ctrl.get_info(want, &info) == 0) {
                // the quiesce after a detach is async (ublk_ch_release
                // schedules the quiesce work): LIVE right after our OWN
                // detach is transient. We hold the flock, so no live photon
                // daemon exists; a device that stays LIVE past the deadline
                // belongs to a foreign daemon.
                uint64_t deadline = cfg.mgmt_timeout;
                while (info.state == UBLK_S_DEV_LIVE) {
                    if (deadline != -1ul && deadline <= 1000)
                        LOG_ERROR_RETURN(EBUSY, -1, "ublk device ` has a live daemon", want);
                    if (deadline != -1ul)
                        deadline -= 1000;
                    photon::thread_usleep(1000);
                    if (ctrl.get_info(want, &info) < 0)
                        LOG_ERROR_RETURN(0, -1, "ublk GET_DEV_INFO failed, dev `", want);
                }
                if (info.state == UBLK_S_DEV_QUIESCED || info.state == UBLK_S_DEV_FAIL_IO) {
                    recover = true;
                } else {
                    // DEAD: a half-created residue (never started); remove and
                    // create fresh
                    if (ctrl.del_dev(want) < 0)
                        LOG_ERROR_RETURN(0, -1, "ublk DEL_DEV of a half-created residue failed, dev `", want);
                }
            } else if (errno != ENODEV) {
                LOG_ERROR_RETURN(0, -1, "ublk GET_DEV_INFO failed, dev `", want);
            }
        }

        if (recover)
            set_dev_id(want);
        int ret = recover ? attach_existing() : create_new(want);
        if (ret < 0)
            return -1;

        // On the common tail, not in create_new(): the recovery path re-attaches a
        // registration whose attrs the drift check above already compared against this
        // config, so both routes end with the kernel holding what was asked for. A
        // refusal anywhere above is a failed start(), which is what makes the derived
        // value sound rather than optimistic.
        cfg.info.negotiated = cfg.info.features & cfg.info.offered;
        started = true;
        ok = true;
        return 0;
    }

    // stop serving, keep the registration: the device quiesces and a later
    // start() (possibly another process) re-attaches via START_USER_RECOVERY
    int detach(bool wait_pending) override {
        if (!started)
            return 0;
        stop_serving(wait_pending);
        release_lock();
        started = false;
        // the flock was the ownership claim: once released, a later start()
        // (this object or another process) must treat the registration as
        // foreign -- a failed re-attach may not DEL_DEV it (rollback keys
        // off `created`), and shutdown() must re-claim the lock first
        created = false;
        // the kernel quiesces asynchronously (quiesce work off the cdev
        // release); wait it out so a follow-on start() / list_orphans()
        // sees the final QUIESCED state instead of racing the transition
        ublksrv_ctrl_dev_info info;
        bool quiesced = false;
        for (uint64_t waited = 0; ; waited += 1000) {
            if (ctrl.get_info((uint32_t)dev_id, &info) == 0 &&
                (info.state == UBLK_S_DEV_QUIESCED || info.state == UBLK_S_DEV_FAIL_IO)) {
                quiesced = true;
                break;
            }
            if (cfg.mgmt_timeout != -1ul && waited >= cfg.mgmt_timeout)
                break;
            photon::thread_usleep(1000);
        }
        if (!quiesced)
            LOG_WARN("ublk device ` did not quiesce within ` us", dev_id,
                     cfg.mgmt_timeout);
        LOG_INFO("ublk device detached, ", VALUE(dev_id), "flush=", (int)wait_pending);
        return 0;
    }

    int shutdown() override {
        int r = do_shutdown();
        // blk.h's start() contract: an owned backend is deleted on shutdown, not
        // only by the destructor. The object outlives a shutdown() and the next
        // start() overwrites the pointer, so releasing it only at destruction
        // leaks the first backend. Gated on success because every failure path in
        // do_shutdown() leaves a live device or a surviving kernel registration
        // behind, and either can still be served through this backend -- the
        // destructor deletes it once the object itself goes.
        if (r == 0)
            release_backend();
        return r;
    }

    int do_shutdown() {
        if (!started && dev_id < 0)
            return 0;
        if (!started) {
            // detached: since release_lock(), another server may have adopted
            // the registration. DEL_DEV is unconditional (no EBUSY, no state
            // check) and TRY_STOP only guards against open initiators, so
            // without re-claiming the flock we could destroy a LIVE device
            // that is not ours anymore. EBUSY = it belongs to that server now.
            if (acquire_lock((uint32_t)dev_id) < 0) {
                if (errno != EBUSY)
                    return -1;   // already logged; leave the device alone
                LOG_INFO("ublk device ` is owned by another server now; leaving it alone", dev_id);
                set_dev_id(-1);
                return 0;
            }
            // re-serve before tearing down (tcmu's settled shutdown-after-
            // detach design): the quiesce REISSUEs in-flight IO and traps
            // whoever had it outstanding -- a udev probe caught mid-read
            // sits in D state holding the disk open, so the kernel's count of
            // the node's openers never drops and TRY_STOP keeps answering
            // EBUSY until the retry budget below runs out; only a live daemon
            // completes that IO. A genuine holder (mounted fs) survives the
            // re-serve and still gets the contractual EBUSY below. If the
            // re-attach fails, fall through and stop the quiesced device
            // directly (best effort). The re-attach serves on cfg.pool like any
            // other session: the backend's io engine is the pool's, not the
            // caller's vcpu's.
            if (attach_existing() == 0)
                started = true;
        }
        if (dev_id >= 0 && !started) {
            // The re-attach above failed, so nothing serves the device. When
            // it is LIVE because I/O is queued that nobody fetches, the kernel
            // (6.6.102 measured) keeps waiting for that I/O inside STOP_DEV --
            // ublk_wait_tagset_rqs_idle -- and the wait ends
            // only when some daemon serves the I/O, which no later start()
            // can do while the device never quiesces. Stopping it here would
            // park this process in the kernel for good; leave the registration
            // and give the lock back instead.
            ublksrv_ctrl_dev_info info;
            // Without the state the stop below cannot be judged safe, so an
            // unreadable one is an error rather than a device assumed quiesced --
            // except ENODEV: the device is gone, removed by whoever adopted it,
            // so there is nothing left to stop and this is a normal shutdown.
            if (ctrl.get_info((uint32_t)dev_id, &info) != 0) {
                int err = errno;
                release_lock();   // only claimed for this teardown; see above
                if (err == ENODEV) {
                    LOG_INFO("ublk device ` is gone already", dev_id);
                    set_dev_id(-1);
                    return 0;
                }
                errno = err;
                LOG_ERRNO_RETURN(0, -1, "ublk GET_DEV_INFO failed, dev `", dev_id);
            }
            if (info.state == UBLK_S_DEV_LIVE) {
                release_lock();   // only claimed for this teardown; see above
                LOG_ERROR_RETURN(EBUSY, -1, "ublk device ` is LIVE with I/O pending and nothing serving it, leaving it registered", dev_id);
            }
        }
        if (dev_id >= 0) {
            // EBUSY if the initiator holds the disk: propagate with nothing
            // torn down. But transient openers (the kernel's async partition
            // scan, udev's probe) hold the disk briefly right after start --
            // ride them out with a bounded retry; a real holder (mounted fs,
            // open fd) never releases, so EBUSY after the deadline is genuine.
            // Whether a stop refuses at all is the kernel's, not this
            // transport's: 6.6.102 has no TRY_STOP_DEV, so the stop below is a
            // plain STOP_DEV there, which does not refuse a mounted disk, and
            // the DEL_DEV after it then waits for the mount to go away.
            uint64_t max_retry = cfg.mgmt_timeout == -1ul
                                     ? UINT64_MAX
                                     : cfg.mgmt_timeout / 10000;   // 10ms retries
            for (uint64_t i = 0; ; i++) {
                if (ctrl.try_stop_dev((uint32_t)dev_id) == 0)
                    break;
                int e = errno;   // captured once: every branch below calls something
                if (e == EOPNOTSUPP || e == ENOTSUPP) {   // no TRY_STOP_DEV: plain stop
                    // This kernel has no non-blocking stop at all, and there is no other
                    // way to ask the question from userspace: no flag, no sysfs file and no
                    // ioctl reports a block device's openers, and an exclusive open is not
                    // an answer either -- it succeeds on a ublk node whose daemon is the
                    // caller, because the first open also runs the partition scan this
                    // transport defers (UBLK_F_NO_AUTO_PART_SCAN), issuing reads only the
                    // very vcpu now blocked in open() could serve. So STOP_DEV is the only
                    // stop there is, and on a live device it waits for the last opener to
                    // close -- the same unbounded wait DEL_DEV does (measured). A caller
                    // that holds the node therefore deadlocks against itself, which is what
                    // info().shutdown_refusal reports as WaitsForAttached: the contract is
                    // "this waits", not "this refuses", on such a kernel.
                    //
                    // Do not swallow the failure either: a device that failed to stop is
                    // still live, and DEL_DEV below does not refuse a live one -- measured,
                    // it blocks until the last opener closes and then returns success.
                    // Swallowing would hand the caller a 0 for a teardown that stopped
                    // nothing.
                    if (ctrl.stop_dev((uint32_t)dev_id) < 0 && errno != ENODEV)
                        LOG_ERRNO_RETURN(0, -1, "ublk STOP_DEV failed, dev `", dev_id);
                    break;
                }
                if (e == ENODEV)
                    break;   // the registration is already gone, which is the goal
                if (e != EBUSY) {
                    // Not one of the three answers this loop understands, so nothing
                    // here knows whether the device is still live. Propagate it with
                    // the service and the registration untouched: proceeding to
                    // stop_serving() + DEL_DEV would tear down on an unread answer,
                    // and DEL_DEV on a live device blocks for an unbounded time and
                    // then reports success.
                    if (!started)
                        release_lock();   // only claimed for this teardown; see below
                    LOG_ERROR_RETURN(e, -1, "ublk TRY_STOP_DEV failed unexpectedly, dev `", dev_id);
                }
                if (i >= max_retry) {
                    // a started device keeps serving (and keeps the lock);
                    // a detached one was only claimed for this teardown --
                    // give the lock back so orphan recovery is not blocked
                    // while we do nothing
                    if (!started)
                        release_lock();
                    LOG_ERROR_RETURN(EBUSY, -1, "ublk device ` is still in use (held open / mounted)",
                                     dev_id);
                }
                photon::thread_usleep(10 * 1000);
            }
        }
        if (started) {
            stop_serving(true);
            started = false;   // before any early return below can skip it
        }
        if (dev_id >= 0 && ctrl.del_dev((uint32_t)dev_id) < 0 && errno != ENODEV)
            // ENODEV means the registration is already gone, which is the goal.
            // Anything else means it SURVIVES, so blk.h's shutdown() contract
            // ("detach() + destroy the kernel-side registration") is not met:
            // propagate rather than report success, and keep both dev_id and the
            // flock. The lock is the only ownership test there is -- handing it
            // back while /dev/ublkbN still exists would let orphan recovery
            // claim a device the kernel still has. vduse's DESTROY_DEV path does
            // the same.
            LOG_ERRNO_RETURN(0, -1, "ublk DEL_DEV failed, dev `", dev_id);
        release_lock();
        created = false;
        set_dev_id(-1);
        return 0;
    }

    // Grow the device (UBLK_U_CMD_UPDATE_SIZE); shrink is rejected. The kernel
    // revalidates the initiator's cached capacity itself
    // (set_capacity_and_notify). Works from the detached (quiesced) state too.
    int resize(uint64_t new_size) override {
        if (dev_id < 0)
            LOG_ERROR_RETURN(ENODEV, -1, "ublk resize: no registration (virgin or shut down)");
        uint64_t bs = 1ull << sector_shift;
        if (new_size % bs)
            LOG_ERROR_RETURN(EINVAL, -1, "resize size ` is not a multiple of the `-byte sector",
                             new_size, bs);
        uint64_t cur = dev_sectors.load() << UBLK_SECTOR_SHIFT;
        if (new_size == cur)
            return 0;
        // UPDATE_SIZE is a control command the kernel either has or does not
        // (UBLK_CMD_UPDATE_SIZE, added after Linux 6.6); a driver without it masks
        // UBLK_F_UPDATE_SIZE off ADD_DEV's reply, which is what start() read into
        // info().resize_effect. Answering here rather than letting the ioctl come back
        // ENOTSUPP names the cause instead of the symptom.
        if (!(negotiated_flags & UBLK_F_UPDATE_SIZE))
            LOG_ERROR_RETURN(EOPNOTSUPP, -1, "ublk resize: this kernel has no UPDATE_SIZE command, dev `", dev_id);
        if (new_size < cur)
            LOG_ERROR_RETURN(EINVAL, -1, "ublk resize: shrink (` -> `) is rejected", cur, new_size);
        if (ctrl.update_size((uint32_t)dev_id, new_size >> UBLK_SECTOR_SHIFT) < 0)
            LOG_ERROR_RETURN(0, -1, "ublk UPDATE_SIZE failed, dev `", dev_id);
        dev_sectors = new_size >> UBLK_SECTOR_SHIFT;
        cfg.info.size = new_size;
        LOG_INFO("ublk device resized, ", VALUE(dev_id), VALUE(cur), VALUE(new_size));
        return 0;
    }

    // set_dev_id() keeps this in step with dev_id, so it is a pure read: safe to
    // hold the pointer across another call, as blk.h promises
    const char* get_device_node() override {
        return node_path[0] ? node_path : nullptr;
    }

    void rollback() {
        stop_serving(false);   // no-op-safe on empty queues
        if (created && dev_id >= 0)
            ctrl.del_dev((uint32_t)dev_id);   // best effort
        created = false;
        release_lock();
        set_dev_id(-1);
        started = false;
        // virgin state includes backend ownership: a failed start leaves the
        // backend with the caller (else the destructor and the caller's own
        // cleanup would both delete it)
        backend = nullptr;
        own_backend = false;
    }

    char node_path[64] = {};
};

struct UblkControllerImpl : UblkController {
    char lock_dir[SCOPE_DIR_BUF] = {};   // the controller's, copied at construction

    explicit UblkControllerImpl(const char* ld) {
        // the factory required it and bounded it, so this cannot truncate
        snprintf(lock_dir, sizeof(lock_dir), "%s", ld);
    }

    IBlkDevice* new_device(const UblkController::Config& cfg) override {
        if (UblkDeviceImpl::validate(cfg) < 0)
            return nullptr;
        return new UblkDeviceImpl(cfg, lock_dir);
    }

    // Enumerate orphaned ublk devices: a /dev/ublkcN exists, the device is
    // QUIESCED (its daemon died), and no live server holds its flock. The lock
    // file existing at all means a photon-blk daemon created it (ublksrv devices
    // are not listed). The returned identity is the decimal dev_id -- the recovery
    // key (ublk has no uuid).
    std::vector<BlkDevInfo> list_orphans() override {
        std::vector<BlkDevInfo> ret;
        DIR* dd = ::opendir("/dev");
        if (!dd)
            return ret;
        DEFER(::closedir(dd));
        UblkCtrl ctrl;
        // init() logs its own cause. What it cannot log is the consequence,
        // and the consequence is the whole problem: the empty vector this
        // returns then reads exactly like "this host has no orphans" -- the
        // answer a recovery run decides whether to adopt on. There is no error
        // channel to distinguish them with: the signature returns a vector.
        if (ctrl.init() < 0) {
            LOG_ERROR("ublk: the orphan scan did not run -- an empty result does not mean this host has no orphans");
            return ret;
        }
        DEFER(ctrl.fini());
        struct dirent* e;
        while ((e = readdir(dd))) {
            if (strncmp(e->d_name, "ublkc", 5) != 0 || !isdigit(e->d_name[5]))
                continue;
            uint32_t id = (uint32_t)atoi(e->d_name + 5);
            // probe the flock first (cheap): free => no live server. Read-only
            // open, no O_CREAT: a query must not create files. This walks a
            // kernel-enumerated namespace, so no tombstone of ours is the norm
            // rather than an inconsistency, and usually means somebody else's
            // ublk device. Not a proof of it: our own residue from the
            // auto-assigned-id create has no tombstone between ADD_DEV and the
            // claim, and neither does one whose tombstone something removed
            // behind our back. Skipping is still the whole answer here, since
            // this scan cannot tell the cases apart and does not try.
            char name[32];
            snprintf(name, sizeof(name), "ublk-%u.lock", id);
            if (devlock_free(lock_dir, name) != 1)
                continue;
            ublksrv_ctrl_dev_info info;
            if (ctrl.get_info(id, &info) < 0)
                continue;
            if (info.state != UBLK_S_DEV_QUIESCED && info.state != UBLK_S_DEV_FAIL_IO)
                continue;
            ublk_params p;
            if (ctrl.get_params(id, &p) < 0 || !(p.types & UBLK_PARAM_TYPE_BASIC))
                continue;
            BlkDevInfo bi;
            bi.identity = std::to_string(id);
            bi.size = p.basic.dev_sectors << UBLK_SECTOR_SHIFT;
            bi.sector_size_shift = (uint8_t)p.basic.logical_bs_shift;
            // the same derivation the adoption drift check uses, so a listing of a
            // registration and an adoption of it cannot disagree about its features
            bi.features = params_features(p);
            // The registered READ_ONLY attribute, out of the same GET_PARAMS reply as the
            // features rather than a second fetch. ublk grades its adoption Full, so
            // validate_params() compares want_attrs() -- which ORs UBLK_ATTR_READ_ONLY in
            // from cfg.read_only -- against the registration, and a descriptor omitting the
            // bit makes a read-only orphan unadoptable through this listing. Nothing could
            // repair the registration either: SET_PARAMS is refused once a device has been
            // used. This readback is what makes blk.h's claim about this listing true --
            // that identity -> Config(record) -> new_device() -> start(backend) is the
            // COMPLETE recovery recipe here, and that ublk is the one transport where it is.
            bi.read_only = (p.basic.attrs & UBLK_ATTR_READ_ONLY) != 0;
            ret.push_back(bi);
        }
        return ret;
    }

    // Remove one orphan: the kernel-side registration, then the tombstone.
    //
    // The identity is caller-supplied and names something to DELETE, and the dev_id
    // space is host-wide and flat, so it gets a stricter parse than list_orphans()
    // needs. That one reads a kernel-enumerated /dev dirent it has already checked
    // with isdigit(); this one reads whatever the caller wrote, and atoi() turns
    // "garbage" into 0 -- a valid dev_id belonging to somebody else.
    //
    // Registration first, tombstone second, so a failure leaves something a later
    // scan still reports. The other way round would delete the tombstone of a device
    // DEL_DEV then failed on, and list_orphans() skips an entry whose tombstone is
    // missing -- the orphan would vanish from every scan while still being in the
    // kernel.
    int destroy_orphan(const BlkDevInfo& orphan) override {
        const std::string& id = orphan.identity;
        if (id.empty())
            LOG_ERROR_RETURN(EINVAL, -1, "ublk destroy_orphan needs a non-empty dev_id");
        // Digits throughout, which is what rejects the two spellings the numeric
        // parse below would otherwise accept: strtoul skips leading white space and
        // takes an optional sign, both measured, so " 12" and "+12" would name
        // device 12. Leading zeros are allowed -- "0012" is another spelling of the
        // same device, and the lock name and DEL_DEV both go through %u.
        for (char c : id)
            if (!isdigit((unsigned char)c))
                LOG_ERROR_RETURN(EINVAL, -1, "ublk identity ` is not a decimal dev_id", id);
        uint32_t want = 0;
        if (!UblkDeviceImpl::parse_u32(id, &want))
            LOG_ERROR_RETURN(EINVAL, -1, "ublk dev_id ` does not fit in 32 bits", id);
        // UINT32_MAX is Config::dev_id's "let the kernel choose" sentinel, so it is
        // not a device this call may be pointed at.
        if (want == UINT32_MAX)
            LOG_ERROR_RETURN(EINVAL, -1, "ublk dev_id ` is the auto-assign sentinel, not a device", want);
        char name[32];
        snprintf(name, sizeof(name), "ublk-%u.lock", want);

        UblkCtrl ctrl;
        if (ctrl.init() < 0)
            return -1;   // init() logged it
        // fini() deletes the io_uring engine and closes the control fd on the way
        // out, and that teardown overwrites errno -- measured: an EBUSY return
        // reached the caller as errno -1, a value no syscall sets. The io_uring
        // wrapper is the one place in the tree that can produce a negative errno,
        // assigning it from a completion result. start() guards the same hazard
        // around rollback(); this guards it around fini(), so that the errno named
        // in this API's contract is the one the caller actually receives.
        DEFER({ int e = errno; ctrl.fini(); errno = e; });
        ublksrv_ctrl_dev_info info;
        if (ctrl.get_info(want, &info) < 0) {
            // No registration, so there is no orphan to recover. devlock_free()'s
            // three answers still have to be told apart, and only one of them is
            // litter this call may take away:
            //   -1  no tombstone this call could use -- absent, or there and not
            //       openable by this caller, which devlock_free does not tell apart.
            //       Either way this reports the dev_id as naming no device, and
            //       removes nothing.
            //    0  the flock attempt failed, normally because a LIVE SERVER holds
            //       the tombstone -- which with no registration means it is between
            //       claiming the name and ADD_DEV. Unlinking it would leave the
            //       device that server then creates with no tombstone, and
            //       list_orphans() skips a registration whose tombstone is missing,
            //       so it would become unrecoverable by every later scan. Same
            //       hazard the ordering above avoids.
            //    1  free: a tombstone outliving its device is our own litter, and it
            //       goes with it.
            //
            // The probe stays, and it stays FIRST, because it is the only thing here that
            // can give all three answers: devlock_acquire is two-valued and its own
            // open(O_CREAT) collapses "absent" into success, so classifying with the claim
            // would plant a tombstone for a dev_id that was never a device, remove it again
            // and report success about nothing -- where blk.h pins ENOENT for exactly that
            // ("no such device and no tombstone either is ENOENT"). What the probe cannot
            // do is AUTHORISE a removal, which is what the claim below is for.
            int lf = devlock_free(lock_dir, name);
            if (lf < 0)
                LOG_ERROR_RETURN(ENOENT, -1, "no ublk device ` and no tombstone for it that this call could use", want);
            if (lf == 0)
                LOG_ERROR_RETURN(EBUSY, -1, "no ublk device ` yet, but its tombstone is locked, normally by a live server", want);
            // CLAIM, and hold it across the absence recheck and the unlink. The probe above
            // takes the flock and gives it back before returning, so between it and an
            // unlink a concurrent starter can acquire the same name -- and the INODE is not
            // stable, because devlock_acquire's open(O_CREAT) is on every starter path
            // (acquire_lock) -- so what devlock_unlink then removes BY PATH is that live
            // starter's lock file rather than the litter this call classified. A later
            // claimant locks a new inode while the starter keeps an fd on the unlinked one,
            // and the device the starter goes on to create has an ownership record no orphan
            // scan can reach: list_orphans() skips a registration whose tombstone is missing.
            //
            // No EISDIR fall-through, unlike tcmu's registration-present branch, and the
            // asymmetry is the reason rather than a preference. There, a registration has
            // already been destroyed when the directory is met, so the recovery itself
            // succeeded and blk.h pins that order for tcmu -- the EISDIR only says the lock
            // directory needs a human. Here there is nothing to recover: the only work this
            // branch does is remove our own litter, a directory at the tombstone path is not
            // our litter, and devlock_unlink refuses one on exactly that reasoning (utils.h).
            // So the acquire's EISDIR propagates as the failure it is, one step earlier than
            // the unlink's and with no file created -- and it is the same errno this branch
            // answered before the claim existed, where devlock_unlink's own EISDIR was what
            // came back. ublk's claim IS its liveness gate (DEL_DEV is unconditional), so a
            // path that cannot be opened is a path that cannot be established as ours.
            int absent_fd = -1;
            if (devlock_acquire(lock_dir, name, &absent_fd) < 0) {
                if (errno == EBUSY)
                    LOG_ERROR_RETURN(EBUSY, -1, "no ublk device ` yet, but its tombstone was claimed while this call was reaching it", want);
                return -1;   // devlock_acquire logged it, EISDIR included
            }
            // Dropped on every exit below, errno preserved for the same reason the
            // registration-present branch gives: devlock_release() calls flock() and
            // close(), and either can set errno.
            DEFER({ int e = errno; devlock_release(absent_fd); errno = e; });
            // The load-bearing half, and it has to be AFTER the claim: a starter's ADD_DEV
            // can land in the same window the claim closes -- the auto-assigned-id create
            // claims its tombstone only AFTER ADD_DEV, so a registration can appear while
            // nothing holds a lock at all -- and without this recheck the call would unlink
            // the tombstone of a device that now exists and report success about a device it
            // never touched, leaving that registration unreportable by every later scan.
            // Refused rather than destroyed: this branch has torn nothing down, and a caller
            // that retries reaches the branch below, which DEL_DEVs under the same claim.
            // EBUSY, the errno blk.h pins this hazard to. It reads "another LIVE SERVER holds
            // the tombstone" and here the server holds the dev_id rather than the tombstone --
            // it has ADD_DEV'd and not yet claimed -- but it is the same fact a caller acts
            // on, and the same action: back off, nothing was destroyed, retry reaches the
            // other branch. A second errno for one hazard class would be a distinction with
            // no caller-visible difference, and EEXIST is taken in this tree by the occupied
            // SOCKET PATH that start() refuses, which the comment below spends its length
            // explaining is a different ruling.
            if (ctrl.get_info(want, &info) == 0)
                LOG_ERROR_RETURN(EBUSY, -1, "ublk device ` was registered while this call was claiming its tombstone; leaving both alone", want);
            // Any answer other than ENODEV leaves the absence UNPROVEN -- which also covers
            // a control channel that failed the first GET_DEV_INFO above for a reason that
            // was not "no such device", and sent this branch off to clean up a litter that
            // may not be one. The licence to unlink rests on that absence, so refuse.
            if (errno != ENODEV)
                LOG_ERRNO_RETURN(0, -1, "ublk GET_DEV_INFO could not recheck dev `, so its tombstone stays", want);
            // And this unlink stays, where nbd and vhost-user refuse an occupied socket path
            // with EEXIST instead of probing and deleting. That ruling does not transfer: a
            // socket node is the PEER's artifact, so refusing it costs nothing, while a
            // tombstone is our own orphan-discovery record and destroy_orphan() is a public
            // API whose documented job is to remove it. Refusing here would strand our
            // litter forever, and every later scan would keep reporting a dev_id the kernel
            // has already forgotten.
            //
            // Unlinked while the claim is still held -- the release is deferred to scope
            // exit, after this statement -- so what goes is provably the tombstone this call
            // opened, not one a starter created in between. Both halves of that are load
            // bearing: the held lock keeps a peer out, and devlock_acquire's identity check
            // is what makes the lock a claim on the NAME rather than on an inode the name
            // may already have moved off.
            if (devlock_unlink(lock_dir, name) < 0)
                return -1;   // devlock_unlink logged it
            return 0;
        }
        // CLAIM the flock rather than probe it, and hold it across the DEL_DEV:
        // DEL_DEV is unconditional, so a probe would leave a window in which
        // another daemon adopts the device and this destroys a live one. This is
        // the gate UblkDeviceImpl::shutdown() re-claims the lock for.
        int lock_fd = -1;
        if (devlock_acquire(lock_dir, name, &lock_fd) < 0) {
            if (errno == EBUSY)
                LOG_ERROR_RETURN(EBUSY, -1, "ublk device ` is held by another live server; leaving it alone", want);
            return -1;   // devlock_acquire logged it
        }
        // Declared after the fini() DEFER above, so it unwinds first and the claim is
        // dropped on EVERY exit path rather than only the one at the bottom.
        // shutdown() does the opposite on a failed DEL_DEV and says why: it is a live
        // owner that goes on existing, and dropping the claim while /dev/ublkbN
        // survives would let recovery take a device the kernel still has. This call
        // is the other shape -- a one-shot from a controller that stores no fd -- so
        // "keep it" is a leak, and a leaked claim costs more than the ownership
        // window shutdown() guards: devlock_free() then reports 0 and list_orphans()
        // skips the entry, so the device stops being reported by every later scan
        // while still being in the kernel. Giving the claim back leaves it listed and
        // retryable. Same errno guard as above, because devlock_release() calls
        // flock() and close() and either can set errno.
        DEFER({ int e = errno; devlock_release(lock_fd); errno = e; });
        // A stale orphan record can now name a LIVE device even with a
        // free flock: detach() gives up its claim before the kernel quiesces.
        // DEL_DEV can enter the same unbounded stop as shutdown() and wait
        // for requests nobody is serving. Recheck under the claim.
        bool present = ctrl.get_info(want, &info) == 0;
        if (!present && errno != ENODEV)
            LOG_ERROR_RETURN(0, -1, "ublk GET_DEV_INFO could not recheck dev `, ", want, ERRNO());
        if (present && info.state == UBLK_S_DEV_LIVE)
            LOG_ERROR_RETURN(EBUSY, -1, "ublk device ` is still LIVE, leaving it registered", want);

        // UNBOUNDED, and that is the kernel's doing rather than a missing knob: with
        // an initiator still holding /dev/ublkbN, DEL_DEV takes the node away and then
        // waits for the last opener to close before returning success. Measured on a
        // quiesced orphan whose holder issued nothing to it: the node already gone at
        // 234s with the command still outstanding, and the 0 arriving about 1ms after
        // that holder was killed at 300s. It blocks this coroutine, not the vcpu -- the
        // io_uring worker is what parks in the kernel's delete path while the vcpu stays
        // in its event loop. blk.h carries the measurements and the blast radius, and
        // tells the caller, who is the one that has to decide whether it can afford to
        // wait.
        if (present && ctrl.del_dev(want) < 0 && errno != ENODEV)
            // ENODEV means the registration is already gone, which is the goal.
            // Anything else means it SURVIVES, so this did not do what it claims.
            LOG_ERRNO_RETURN(0, -1, "ublk DEL_DEV failed, dev `", want);
        // Unlinked while the lock is still held -- the release is deferred to scope
        // exit, after this statement -- so nobody else can have created this file in
        // the meantime, and what goes is provably the tombstone this call opened.
        // Releasing first would let another daemon create it in between and this
        // would then delete theirs. "Provably" needs both halves: the held lock keeps
        // a peer out, and devlock_acquire's identity check is what makes the lock a
        // claim on the NAME rather than on an inode the name may already have moved off.
        if (devlock_unlink(lock_dir, name) < 0)
            return -1;   // devlock_unlink logged it
        return 0;
    }
};

UblkController* new_ublk_controller(const char* lock_dir) {
    if (validate_scope_dir(lock_dir, "lock") < 0)
        return nullptr;   // already logged
    return new UblkControllerImpl(lock_dir);
}

}  // namespace blk
}  // namespace photon
