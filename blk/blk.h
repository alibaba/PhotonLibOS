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

#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <photon/common/callback.h>
#include <photon/common/object.h>
#include <photon/common/timeout.h>       // Timeout for TcmuHBA::wait_for_event
#include <photon/fs/filesystem.h>        // UNIMPLEMENTED for resize(), and fs::IFile
#include <photon/net/socket.h>           // NbdConfig::tcp_endpoint is a net::EndPoint BY VALUE
#include <photon/thread/thread.h>        // DEFAULT_STACK_SIZE for BlkConfig::stack_size

namespace photon {
class WorkPool;                          // BlkConfig::pool is only ever a pointer
namespace blk {

// Op support bits for BlkDevInfo::features
static constexpr uint64_t FEATURE_FLUSH         = 1ull << 0;
static constexpr uint64_t FEATURE_DISCARD       = 1ull << 1;
// A discarded range reads back as zeros. Only meaningful together with
// FEATURE_DISCARD, which validate_info() enforces. This is what lets a
// transport tell an initiator it may turn a zeroing into a deallocation:
// tcmu's LBPRZ and virtio-blk's write_zeroes_may_unmap are published only
// while it is in force, and a write zeroes carrying the UNMAP flag is
// answered by trim() only then, by clearing the range otherwise. While it is
// negotiated a completed discard leaves the range reading as zeros whatever
// the backend can do: trim() where it can punch a hole, a zeroing where it
// cannot (EOPNOTSUPP / ENOSYS). Without it a discard is a hint and a backend
// that cannot trim keeps the data. ublk does not offer this bit: its kernel
// parameters cannot carry it back for validate_params() to compare.
static constexpr uint64_t FEATURE_DISCARD_AS_ZEROES = 1ull << 2;
static constexpr uint64_t FEATURE_WRITE_ZEROES  = 1ull << 3;

// The four lifecycle axes below exist because the transports do not agree, and a
// caller used to have to know which factory built its device to predict what
// detach(), shutdown(), resize() and an adopting start() would do. Each names the
// spread rather than promising a common behaviour. Every one of them is a property
// of the transport, so all four are valid on a constructed device, before start().
// Two are refined by start() where the answer is the KERNEL's and not the
// transport's -- ublk's shutdown_refusal and resize_effect, from the flags the driver
// answered ADD_DEV/GET_DEV_INFO with -- and before start() they name the transport's
// best case rather than a witness.

// Where a request backlog survives detach() -- that is, what a later start(),
// possibly in another process, has to harvest. KernelSide: our own registration
// retains it and start() picks it up. What it retains is the backlog nobody fetched
// yet; an entry a daemon had already DISPATCHED when it died is a different thing,
// and the three KernelSide transports answer it three ways, so this axis promises
// only that the queue survives and not how a half-finished command is settled:
// ublk asks the kernel to reissue in-flight I/O to the next daemon
// (UBLK_F_USER_RECOVERY_REISSUE); vduse refuses an adoption whose ring it cannot
// prove quiescent rather than guess at a cursor it has no readback for; tcmu marks
// each entry it answers in the shared ring header, so a successor can tell an
// answered entry from an unanswered one and retire the former instead of
// re-dispatching a union that now holds a response. BlkAdoption is what grades the
// config comparison an adoption performs -- read it alongside this, not instead.
// PeerSide: the frontend retains it, so only a reconnecting peer can
// bring it back and there is nothing for us to harvest. None: the transport keeps no
// queue across a detach(), so "left pending for the next start()" describes nothing.
enum class BlkBacklog : uint8_t { None, KernelSide, PeerSide };

// What shutdown() does while a consumer is still attached. RefusesWhenAttached
// answers EBUSY and leaves the device alone. Disconnects ends the session itself,
// and the consumer's next request fails. Unconditional destroys the registration
// regardless, because this transport's destroy path has no liveness check to
// consult -- that is the absence of a refusal, not a force option. WaitsForAttached
// is the fourth answer and the only one that is not the transport's to choose: it
// carries out the teardown once every opener closes, so a caller that holds the node
// and waits for shutdown() to return waits for itself. It is what ublk reports on a
// kernel whose stop primitive has no "are you held?" answer (no TRY_STOP_DEV), and a
// caller that must not block has to check this axis, not assume the refusal.
enum class BlkShutdownRefusal : uint8_t { Disconnects, Unconditional, RefusesWhenAttached, WaitsForAttached };

// What a successful resize() delivered. NotifiedOrFailed: the new capacity went
// through the mechanism that tells the consumer, and a failure there is an error
// return. BestEffortNotify: our capacity and the bound every queue enforces were
// updated and the notification was attempted, but a failed notification -- or no
// notification channel at all -- only logs, so success means "updated here" and not
// "seen there". Unsupported: resize() is not implemented, or the running kernel has
// no mechanism to carry it (ublk without UBLK_CMD_UPDATE_SIZE), in which case
// resize() answers EOPNOTSUPP rather than failing inside the transport.
enum class BlkResizeEffect : uint8_t { Unsupported, BestEffortNotify, NotifiedOrFailed };

// How much of an existing registration start() validates before adopting it, graded by what
// the transport can ASK the registration: Full checks geometry and the registered feature set,
// IdentityAndSize checks only the identity and the size, and QueueCountOnly checks the queue
// count, asking nothing else of the registration's CONFIGURATION. A registered read-only
// attribute counts as configuration, and only a Full grade can see it: BlkDevInfo::read_only is
// therefore recoverable from an orphan record exactly where the transport grades Full, and a
// caller of a lower-graded one has to retain it out of band. A ring's cursors are not
// configuration and do not count toward the grade -- see below. A transport may also keep a record of
// its own and check against it, and that does not raise the grade, because its own record
// can be missing where the registration's answer cannot. vduse is the case in point: its uapi
// can write the device config but has no readback of it, so QueueCountOnly is the ceiling on
// what it can ask, and its identity is the name the registration is opened by rather than a
// field that could differ from the config. It does record the capacity in its own tombstone
// and refuses an adoption that disagrees with it -- but a tombstone carrying no record, which
// is what a start() that failed after claiming the name leaves behind, has nothing to compare,
// and then a new daemon adopts with different geometry while the consumer keeps the old one.
// Validating the RING is a separate question and does not enter the grade either,
// because the grade is about configuration drift -- whether the registration still
// describes the device this config says it is -- while a ring's cursors are volatile
// handover state. vduse reads them before adopting, and refuses the adoption with EINVAL
// when the previous daemon left entries it dispatched but never completed, whose
// identities a split ring cannot give back. It also refuses where it cannot read a cursor
// at all, rather than adopt on a guess: with no EVENT_IDX negotiated nothing ever
// maintained the slot, and only a ring whose two indices already agree is let through,
// while a cursor lying outside the window its own invariants allow has no sound reading
// whatever the indices say. Un-fetched backlog past the cursor is adopted and served as
// fresh work, which is the KernelSide promise above. Such a refusal leaves the
// registration standing with any consumer still attached to it, and that combination is
// the hazard detach() describes.
// NoRegistration means the transport keeps no kernel-side registration that could drift, so
// there is nothing to validate and adoption cannot happen.
enum class BlkAdoption : uint8_t { NoRegistration, QueueCountOnly, IdentityAndSize, Full };

// The single descriptor of an exported block device: what it is called, what it
// looks like, and what its transport can actually do. Used both as the element of
// list_xxx_orphans() and as BlkConfig::info -- so it is what a recovery loop carries
// from an orphan record back into a config.
//
// Two halves share this struct. identity, size, features, sector_size_shift and
// read_only are the REQUESTED config: the caller writes them and the factory
// validates them. The rest is the EFFECTIVE view: the transport writes it and a
// caller's value is ignored, so a config built by hand may leave all of it at its
// default. The defaults are the weakest value on every axis, which makes an unfilled
// descriptor promise nothing rather than promise the common case.
struct BlkDevInfo {
    // The RECOVERY KEY: the transport-relative string naming the kernel-side
    // registration, stable across daemon restarts and unique within its
    // transport. Deliberately NOT a device node -- vhost-user's is a unix socket
    // path, ublk's a decimal dev_id, vduse's the /dev/vduse/<name> char device.
    // The block node, where the transport has one at all, comes from
    // IBlkDevice::get_device_node() instead.
    std::string identity;           // tcmu: backstore name / ublk: dev_id / vduse: device name /
                                    // vhost-user: socket path / nbd: export name

    uint64_t size = 0;              // bytes; always declared here, never fstat-ed from the backend
                                    // (backends may be sparse/layered virtual files)

    uint64_t features = 0;          // FEATURE_*, REQUESTED -- see offered/negotiated below

    // `features` is what was asked for; these are what exists. `offered` is what this
    // implementation can serve at all, and the two differ: a virtio frontend accepts
    // a subset of the offer, so `offered` on vduse and vhost-user is what their command
    // set serves. `offered` never depends on what was asked for, but it can depend on
    // the platform: nbd, vduse and vhost-user offer FEATURE_WRITE_ZEROES everywhere
    // and FEATURE_DISCARD, with FEATURE_DISCARD_AS_ZEROES, only where IFile::trim's
    // fallocate punch-hole exists, because zeroing has a portable spelling and
    // discarding does not; a punched hole reads back as zeros by definition, so the
    // second bit is offered wherever the first is, except on ublk. So `features &
    // ~offered` shows the requests a transport
    // accepted and cannot honour only where it accepts them -- nbd turns `features`
    // straight into transmission flags, which a client takes as a whole session or not
    // at all, so its factory refuses an unoffered bit with EINVAL and the expression is
    // 0 on any device nbd built.
    //
    // `negotiated` is the set actually IN FORCE for this session. How it settles differs
    // by transport: a virtio frontend accepts a subset of the offer, so a frontend that
    // declines VIRTIO_BLK_F_FLUSH leaves the engine writing through and that is readable
    // here instead of inferable; nbd's client cannot decline a transmission flag, so the
    // advertised set is the set in force; ublk's and tcmu's kernels carry what the
    // registration was built with, and a refusal there fails start(). It is 0 until the
    // transport has something to report -- before start(), and where a transport did not
    // witness the settling at all, which is vduse adopting an already-driven device whose
    // guest never re-negotiates. Under-reporting is the deliberate direction: 0 means
    // "not witnessed", never "known to be absent".
    uint64_t offered = 0;           // FEATURE_*, effective
    uint64_t negotiated = 0;        // FEATURE_*, effective

    // 2^9 = 512 bytes ... 2^12 = 4096 bytes, REQUESTED. tcmu sets it through the
    // backstore's control options, which only newer kernels know: on a kernel that
    // keeps 512, start() fails with ENOTSUP once it has read the block size back,
    // so the caller can serve its backend through an aligned adapter and start
    // again with 512-byte blocks. Any other start() failure keeps its own errno
    // and is not that signal.
    uint8_t sector_size_shift = 9;

    // REQUESTED, and the one field here a recovery loop cannot do without: a
    // transport that grades its adoption Full validates the registration's
    // read-only attribute against it, so a descriptor that omits it makes a
    // read-only orphan unadoptable through list_orphans() -- unrepairably, because
    // a registration stops accepting parameters once it has been used. Filled by
    // list_orphans() wherever the registration records it, which is not everywhere:
    // tcmu holds read-only at handler level and never writes it to configfs, so its
    // descriptor cannot carry it and a read-only tcmu orphan is indistinguishable
    // from a writable one. See BlkAdoption.
    bool read_only = false;

    BlkBacklog backlog = BlkBacklog::None;
    BlkShutdownRefusal shutdown_refusal = BlkShutdownRefusal::Disconnects;
    BlkResizeEffect resize_effect = BlkResizeEffect::Unsupported;
    BlkAdoption adoption = BlkAdoption::NoRegistration;
    // detach(false) returns without waiting for I/O it already dispatched. False does
    // not mean detach(false) blocks forever -- it means the wait it does perform is on
    // the backend, which is not ours to bound. See IBlkDevice::detach().
    bool detach_no_wait = false;
};

// A serving session of one exported virtual block device. Device ownership is
// kernel-side: this object owns only the user-space serving (queues, threads,
// fds); detach()/shutdown() differ in whether the kernel registration survives.
//
// start() contract, common to all transports: bring the device to serving
// state, reconciling kernel-side state with the config it was built from. If a
// registration under info().identity exists, attach to it and harvest whatever
// backlog survived through the same dispatch path as fresh requests; otherwise
// create the registration first. Returns 0 once serving. On failure returns -1
// with errno set and rolls back kernel-side residue; the object returns to its
// virgin state and start() may be retried on it. ENOENT/EEXIST races on the
// REGISTRATION are retried once internally, and EBUSY means another live process is
// serving this identity. The two socket transports have no registration to race on:
// they answer EEXIST for an occupied path and do not probe it, because the answer
// would not change the refusal -- see NbdConfig::unix_path and
// VhostUserController::SockRole.
//
// How much "reconciling" verifies is NOT common, and info().adoption is this
// transport's answer. Full validates geometry and the registered feature set and
// rejects a mismatch with EINVAL. IdentityAndSize validates only the identity and
// the size, so a registration whose feature set or read-only attribute differs is
// adopted without a word.
// QueueCountOnly validates the queue count and asks the registration nothing else
// about its CONFIGURATION, so an adoption can succeed with different geometry while
// the consumer keeps the config it already has; a transport that also checks a
// record of its own against the config says so where it documents that record, and
// keeps this grade anyway, because a record can be missing where the registration's
// answer cannot.
// NoRegistration means the transport keeps no registration that could
// drift, so there is nothing to validate and every start() begins its own
// session. Whether a backlog exists to harvest at all is info().backlog, on the
// same principle: a transport that keeps no queue across detach() has nothing to
// harvest, and saying so is what stops a caller from relying on one.
//
// WHICH VCPU CALLS is common too, and it is the caller's half of the bargain: one
// device's lifecycle calls -- start(), and the detach(), shutdown() and resize()
// that follow it -- must all be issued from one and the same photon vcpu, this
// device's control vcpu, which is normally the caller's own. Nothing in a device
// detects a breach, and the failure is not a clean one: every transport keeps its
// control plane in fields that are plain precisely because only that one vcpu writes
// them -- whether it is serving, its registration id, its lock fd, its queue list.
// All four also keep a handle on the coroutine that runs their queue-side work on
// the serving vcpu, and that handle is written by a start and cleared by a teardown:
// issuing the two from different vcpus reads and clears it from a second OS thread
// with nothing ordering them. resize() belongs to the set for the same
// reason: vhost-user's writes the config bytes its own message loop answers a
// GET_CONFIG from, and ublk's submits on an io_uring whose submission side is not
// thread-safe.
//
// What this binds is where those calls are ISSUED, not where the work RUNS.
// BlkConfig::pool moves the serving coroutines onto other vcpus, and teardown runs
// on the serving vcpu to stop them there -- that is the point of a pool. Nor does
// it mean a device has only one vcpu in its life: tcmu's HBA answers kernel events
// on a listener vcpu of its own, and whatever that costs is paid inside tcmu rather
// than by this contract.
//
// Getting the teardown ONTO the serving vcpu is the transport's problem, not the
// caller's, and what this contract promises is the part a caller can act on: no
// transport refuses a teardown because of placement, and none leaves serving
// coroutines behind on one. All four create the coroutine that will run theirs at
// START time, on the vcpu the serving coroutines land on, so a teardown only wakes
// it and joins it -- with no allocation and no migration left to do there is nothing
// that can be refused, and the join is what makes it safe to free the queue, unmap
// the ring and delete the backend afterwards. ublk and tcmu pre-create one teardown
// coroutine each; vhost-user and vduse pre-create a per-queue worker that runs the
// teardown bodies and, while the queue is live, the reads that have to be on the
// serving vcpu too.
// detach() and shutdown() do answer -1, for the reasons their own documents name --
// a device an initiator still holds, a registration the kernel will not remove --
// and never for this one.
//
// Identity and geometry are FIXED AT CONSTRUCTION: every new_xxx_device() takes
// its transport's config and validates it, so a constructed object is always
// config-valid and a bad config yields no object at all (nullptr + errno). A
// factory does no I/O and touches no kernel state -- it cannot block. Serving a
// different identity means constructing a different device.
class IBlkDevice : public Object {
public:
    // Serve `backend`. ownership = this object deletes it, and the caller never has
    // to: at shutdown(), or -- when a shutdown() fails and what failed can still be
    // served through that backend -- at destruction instead. A FAILED start() hands
    // it back to the caller either way.
    // What start() rejects is only what needs the backend or the kernel: a null
    // backend (EINVAL), a second concurrent start (EALREADY), config drift to the
    // extent info().adoption detects it, a foreign live daemon, a missing kernel
    // feature.
    virtual int start(fs::IFile* backend, bool ownership = false) = 0;

    // The descriptor this device was built from, plus its effective view. identity,
    // size, features, sector_size_shift and read_only are the requested config, kept
    // current by resize(), and are what a recovery loop matches an orphan record
    // against. The rest -- offered, negotiated and the four lifecycle axes -- is what
    // this transport does on this platform; the axes are valid as soon as the object
    // exists, while negotiated stays 0 until start() has something to report.
    virtual const BlkDevInfo& get_info() const = 0;

    // The local block device node this object created and can name (ublk's
    // /dev/ublkbN, nbd's /dev/nbdN, tcmu's tcm_loop /dev/sdX), or nullptr when
    // there is none -- which covers three cases a caller rarely needs to tell
    // apart: not started; started with no local node by design (vhost-user
    // always, nbd and tcmu with their loopback option off); or the node belongs
    // to an external consumer that attaches asynchronously and is not ours to
    // name (vduse). CHECK IT: feeding nullptr to a std::string, strcmp or a
    // gtest string comparison is undefined behaviour, not a clean failure.
    // The name is stable for the serving session, but a freshly appeared node can
    // still reject open() with ENXIO for a moment -- retry the open, not this.
    //
    // NEVER open it with O_EXCL, and never treat such an open as a liveness probe.
    // An exclusive open claims the device in the block layer first (bd_claiming) and
    // only releases the claim after blkdev_get_whole's partition scan has returned;
    // a task that dies -- or is killed -- between the two leaves the claim set with no
    // owner, and every later O_EXCL open of that device then waits in
    // bd_prepare_to_claim uninterruptibly, forever. The block device keeps a reference
    // from that waiter, so DEL_DEV cannot finish either: the device is dead until the
    // machine reboots. Nothing in this library does this any more (a "is anyone holding
    // the node" probe used to, and cost a VM), and no transport's stop path needs it:
    // ublk asks the driver with TRY_STOP_DEV, and where the driver has no such command
    // the answer is info().shutdown_refusal == WaitsForAttached, not a probe.
    virtual const char* get_device_node() = 0;

    // Stop serving but keep the kernel-side registration, so that a later
    // start() (possibly in another process) can take over. Whether anything
    // survives to be taken over is info().backlog.
    // On a transport whose registration is a filesystem node (vhost-user's
    // socket), the node stays and the detached object gives up the right to
    // delete it: a later shutdown() or destruction must not unlink a path a
    // successor has since bound. Removing such a node is destroy_orphan()'s job,
    // because deciding whether it may go needs the probe and the identity lock
    // that only the recovery path takes.
    // wait_pending=true: drain in-flight IO before returning (orderly handover).
    //   This wait has NO deadline, deliberately. What it waits on is the peer's
    //   IO arrival rate, which is not ours to bound: a busy guest, initiator or
    //   client keeps refilling, so detach(true) returns when the peer goes
    //   quiet, not when a timer expires. Contrast ublk's mgmt_timeout, which
    //   bounds waits on the KERNEL and so can have a
    //   deadline.
    // wait_pending=false: stop consuming the backlog and leave it for the next
    //   start(). This is NOT a promise to return immediately, and reading it as an
    //   escape from an unbounded wait is the mistake this paragraph exists to
    //   prevent. Most transports still wait here for requests they have already
    //   dispatched, because abandoning those would strand them with nobody left to
    //   complete them -- on nbd, against a backend operation of roughly 200ms,
    //   detach(false) was measured at 201699 microseconds. Ask
    //   info().detach_no_wait: it is true only where false really does skip the I/O
    //   wait, and what is left to wait on there is bounded, because it is a wait on
    //   the kernel rather than on a backend.
    //
    // Where the consumer is external and outlives serving -- vduse is the measured
    // case, its /dev/vdX belonging to whoever ran `vdpa dev add` -- detach() leaves
    // that consumer attached to a registration nothing is serving. Its next I/O then
    // blocks uninterruptibly until some daemon adopts, and so does REMOVING it: the
    // kernel freezes the request queue on the way down and waits for in-flight to
    // reach zero, which nothing will now bring about. A task in that state ignores
    // SIGKILL, and because the removal waits while holding the generic-netlink lock,
    // every other netlink user on the machine stalls with it -- measured at 30 minutes
    // across three tasks, and cleared only by serving the registration again. So on
    // such a transport the consumer must be detached BEFORE serving stops, or
    // something must remain able to serve it, which is what start() on an orphan does
    // and what a recovery loop is for. This is the kernel's teardown path rather than
    // a photon defect, and no return value reports it: detach() itself succeeds.
    virtual int detach(bool wait_pending) = 0;

    // detach() + destroy the kernel-side registration. What happens while a
    // consumer is still attached is info().shutdown_refusal, and the four answers
    // are not interchangeable: RefusesWhenAttached fails with EBUSY and leaves the
    // device alone, Disconnects ends the session itself so that the consumer's next
    // request fails, Unconditional destroys the registration because this
    // transport's destroy path has no liveness check to consult, and
    // WaitsForAttached carries the teardown out once the last opener closes -- which
    // is the same thing as blocking while one holds it. No transport has a
    // force option. Tearing down an in-use device is data corruption, which is why
    // the refusing transports refuse -- so a caller that depends on the refusal has
    // to check for it rather than assume it, and a caller that must not drop a live
    // consumer has to check before calling at all.
    virtual int shutdown() = 0;

    // Change the exported capacity. Enlarge the backend first; to shrink, resize()
    // must succeed BEFORE shrinking the backend. Shrink is rejected by default.
    // What success delivered is info().resize_effect. NotifiedOrFailed puts the
    // change through the mechanism that tells the consumer, and a failure there is
    // an error return. BestEffortNotify updates our own capacity and the bound every
    // queue enforces, attempts the notification, and still returns success when the
    // consumer was never told -- either the notification failed and only logged, or
    // there is no channel to notify on -- so a caller that needs the consumer to see
    // the new size cannot rely on the return value alone. Unsupported means resize()
    // is not implemented at all, which is what nbd reports: its size is fixed at
    // handshake.
    UNIMPLEMENTED(int resize(uint64_t new_size));
};

// Seconds for the kernel attributes that still count in seconds -- tcmu's
// cmd_time_out/qfull_time_out, vduse's msg_timeout, nbd's NBD_SET_TIMEOUT and
// NBD_ATTR_TIMEOUT. Rounded UP, so a configured sub-second value cannot silently
// become the kernel's 0, which means "no timeout". Callers skip the attribute
// entirely when the configured value is -1 (unlimited); -1 never reaches here.
inline uint64_t timeout_seconds(uint64_t us) { return (us + 999999) / 1000000; }

struct BlkConfig {
    BlkDevInfo info;

    // The two contracts a non-null `pool` comes with.
    //
    // CONTRACT 1 -- lifetime. The pool outlives every device object created with it,
    // detached ones included: the shutdown() of a detached device re-attaches and
    // serves first (ublk completes the IO its quiesce reissued), and that serving
    // runs on the pool. Destroy the pool only after every such device object is
    // destroyed. A pool destroyed under a SERVED device does not crash: the serving
    // coroutines are asleep on their fds, so they are on the sleepq, and
    // photon::fini()'s wait_all() then never returns -- a hang with no log line. A
    // pool destroyed under a DETACHED one is a dangling pointer at that device's
    // next shutdown(). There is no reference accounting to catch either, because
    // WorkPool does not expose its vcpus, so nothing can be counted against them.
    //
    // CONTRACT 2 -- engines. Every vcpu in the pool must be able to host the
    // serving coroutines. The event-engine half is verified: start() asks each
    // pool vcpu's master engine to name itself and compares that with the
    // caller's, so construct the pool with the same event engine you initialized
    // your own vcpu with. `WorkPool pool(n);` is NOT that -- its default
    // ev_engine installs no engine at all, every fd wait on such a vcpu fails at
    // once, and start() rejects the pool with EINVAL. A backend file opened with
    // the iouring engine additionally requires the pool's vcpus to run iouring as
    // their master engine, not merely to have been asked for it: init() keeps the
    // first engine that initializes, so a request naming several installs one.
    //
    // The io-engine half is NOT verified, and is yours alone: give the pool vcpus
    // an io_engine that covers your backend. An io engine is a per-vcpu init
    // function rather than an object, and photon keeps the mask a vcpu was inited
    // with to itself, so there is nothing start() could ask. Getting it wrong is
    // a crash rather than an EINVAL -- libaio's context is thread-local, and a
    // vcpu inited without INIT_IO_LIBAIO has none.
    WorkPool* pool = nullptr;     // Where the serving coroutines run. nullptr: on the
                                  // caller's own vcpu. Non-null: every coroutine this
                                  // device CREATES in order to serve a request is moved
                                  // onto a pool vcpu as it is created -- one per queue
                                  // for ublk, vduse and vhost-user, the ring pump for
                                  // tcmu, one per client connection for nbd -- and the
                                  // pool's own round-robin cursor spreads them, so more
                                  // queues than pool vcpus means queues share one. The
                                  // caller's vcpu, and whatever already runs on it, is
                                  // not touched. A pool holding no vcpus reads as nullptr.

    uint32_t queues = 0;          // serving parallelism; 0 = transport-chosen default.
                                  // Honored by ublk, vhost-user and vduse, all clamping it
                                  // to their maximum -- for ublk, to the lesser of that
                                  // and the kernel's own nr_cpu_ids, which ADD_DEV
                                  // negotiates and returns, so a count inside our maximum
                                  // can still come back lower. All of this by a start()
                                  // that CREATES the registration. One that ADOPTS serves
                                  // the count the
                                  // registration already has, and this value does not
                                  // decide it, 0 included: ublk takes the registered count
                                  // outright, up or down, and vduse treats this one as a
                                  // LOWER BOUND -- raising its own to the registered count,
                                  // refusing the adoption with EINVAL when that count is
                                  // above its maximum (no slots to serve more with, and
                                  // serving fewer than the registration declares loses
                                  // requests), and failing start() at a later step when the
                                  // registration is narrower. vhost-user keeps no
                                  // registration, so for it this value is always exact.
                                  // tcmu and nbd ignore it by nature: tcmu's kernel gives
                                  // one command ring per device, and nbd's parallelism is
                                  // its client connection count -- neither has a queue
                                  // count to declare

    uint32_t queue_depth = 0;     // per-queue in-flight limit; 0 = auto, clamped by kernel limits.
                                  // tcmu: SCSI command dispatch depth (coroutine pool capacity,
                                  // default 64); the kernel ring itself holds many more entries
                                  // nbd: bounds the request COUNT only. Outstanding request-buffer
                                  // BYTES are capped separately at 512 MiB, so with maximum-size
                                  // (32 MiB) requests at most 16 are in flight however high this
                                  // is set -- raising it helps small-request concurrency, not
                                  // large-block throughput
                                  // vhost-user: the in-flight cap is the lesser of this and the
                                  // ring the frontend chose in SET_VRING_NUM. 0 leaves that ring
                                  // size as the whole bound, so a caller who wants a limit has to
                                  // ask for one -- the frontend will not set it for you
                                  // vduse: the in-flight cap, as everywhere else. The ring capacity
                                  // handed to the driver (VDUSE_VQ_SETUP's max_size) is DERIVED from
                                  // it rather than equal to it: rounded up to a power of two, floored
                                  // so one maximum-size request this device advertises still fits,
                                  // and clamped to 1024. The rounding is not cosmetic -- virtio_ring.c
                                  // rejects a non-power-of-two length in vring_create_virtqueue
                                  // before the halving loop that would have accommodated it, so
                                  // passing a depth of 3 straight through made the queue uncreatable
                                  // for a configuration the factory had just accepted

    uint32_t stack_size = DEFAULT_STACK_SIZE;
                                  // Stack of each serving coroutine named above, handed
                                  // straight to photon::thread_create -- so 0 asks for the
                                  // same thing this default already is. How MANY of them
                                  // there are follows the in-flight limits described above
                                  // rather than anything set here: one per request in
                                  // flight, plus one per nbd client connection. Each costs
                                  // a VMA and address space, which is what
                                  // vm.max_map_count runs out of first. Raise it for a
                                  // backend IFile that recurses deeply or keeps large
                                  // buffers on its own stack; lower it when the count above
                                  // is high and address space is what binds.

    uint32_t spin_us = 0;         // how long a serving loop keeps busy-polling after the
                                  // last completion before it blocks on the kernel's event
                                  // source. 0 = never poll, always block: no idle CPU cost.
                                  // UINT32_MAX = always poll, never block: lowest latency,
                                  // one vCPU burned. Anything in between = poll for that
                                  // many microseconds of idleness, then block.
                                  // Read by tcmu (its ring pump) and ublk (its per-queue
                                  // pump) only. vduse and vhost-user serve through the
                                  // shared virtqueue engine, whose wait is a blocking
                                  // kickfd wait with a fixed re-poll budget rather than a
                                  // caller-tuned poll, and nbd serves one coroutine per
                                  // connection; none of the three reads this field

    // Every timeout in blk/ is a uint64_t in MICROSECONDS, and the name carries no
    // unit suffix: the type and this paragraph are the one place the unit is stated.
    // -1ul is UINT64_MAX and means "no deadline", so a limit never has to special-case
    // zero -- 0 is a real zero-length deadline. The kernel boundaries that take
    // seconds -- tcmu's cmd_time_out/qfull_time_out, vduse's msg_timeout, nbd's
    // NBD_SET_TIMEOUT/NBD_ATTR_TIMEOUT -- round up at the conversion, so a sub-second
    // value cannot silently become the kernel's 0, i.e. "no timeout".
    uint64_t timeout = 30ull * 1000 * 1000; // kernel-side tolerance for daemon
                                  // unavailability; must cover the restart window. Maps to
                                  // tcmu cmd_time_out + qfull_time_out, vduse msg_timeout,
                                  // and the nbd kernel device timeout in loopback mode
                                  // (NBD_SET_TIMEOUT); ublk/vhost-user have no such timer and
                                  // ignore it. -1 = leave the kernel's own timeout alone

    // ONE budget for every MANAGEMENT operation -- no per-operation knobs. It bounds
    // each control-command round-trip (ublk's ADD_DEV / SET_PARAMS / START_DEV /
    // START|END_USER_RECOVERY / GET_* / UPDATE_SIZE), each poll
    // that waits for a kernel-side state change (the quiesce after detach(), the
    // LIVE-daemon probe and the START_USER_RECOVERY retry in start()), the TRY_STOP
    // retry window against transient openers, and the token that waits for a queue's
    // initial fetches. One deadline because these are the same question -- "how long
    // may a lifecycle call wait on the kernel" -- and splitting it let a caller set
    // three numbers that only made sense together. -1ul = no deadline; 0 = refuse to
    // wait at all.
    // ublk's STOP_DEV and DEL_DEV are the exception: they wait inside the kernel for
    // the node's last opener and cannot be cut short, so they are issued without a
    // deadline (UblkCtrl::transact) and shutdown() blocks for as long as the node is
    // held, whatever this value says.
    uint64_t mgmt_timeout = 5ull * 1000 * 1000;

    bool read_only = false;       // export a read-only device; the write path fails:
                                  // tcmu SCSI WP (handler-level) / ublk UBLK_ATTR_READ_ONLY /
                                  // vduse + vhost-user VIRTIO_BLK_F_RO / nbd NBD_FLAG_READ_ONLY
                                  // Seeded from info.read_only below, so a config built from a
                                  // descriptor -- which is what a recovery loop builds -- carries
                                  // it; assigning this one directly still works and is the caller's
                                  // override, but then the two halves of info() disagree about it.

    explicit BlkConfig(const BlkDevInfo& i) : info(i), read_only(i.read_only) {}
    BlkConfig() = default;
};

// ---------------------------------------------------------------------------
// One TcmuHBA per configfs HBA directory (target/core/user_N): it owns the
// TCM-USER genetlink subscription, the startup configfs scan and the reply
// channel. Devices are created THROUGH it (new_device), and that is load-bearing
// rather than stylistic: an event's dev_id exists only inside its netlink
// message, so the HBA is the only place a device can learn which reply it owes --
// it remembers every ADDED it hands out and gives the dev_id to the device built
// for that backstore name. There is no callback and no resolver: the caller maps
// dev_config to a backend and serves it itself.
//
// KERNEL FLOOR: upstream v4.13, RHEL/CentOS 7.6. Measured per release against
// tagged upstream sources (below) and per RHEL 7 minor against the shipped
// target_core_user.ko and its SRPM (after it), because the floors differ per
// feature -- and a vendor kernel's version number says nothing about its tcmu
// feature set:
//
//   v4.10   The TCM-USER genetlink family, its "config" multicast group and the
//           ADDED/REMOVED events (device name + uio minor) already exist, so an
//           HBA object constructs, subscribes and reports events. The
//           PER-BACKSTORE ATTRIBS do not: dev_config and dev_size arrive only in
//           v4.13, and start() writes them while validate_existing(), the startup
//           scan and list_orphans() read them. So on v4.10-v4.12 every event's
//           size reads 0 and no registration can be created OR adopted -- the
//           listener runs, but nothing can be served. (Those kernels take
//           dev_config/dev_size as an option string in the LIO-generic `control`
//           file instead; that path is not implemented here.)
//   v4.13   The dev_config / dev_size / emulate_write_cache attribs, the RECONFIG
//           event (carrying TCMU_ATTR_DEV_SIZE or DEV_CFG), TCMU_ATTR_DEVICE_ID,
//           and the whole command-reply protocol (SET_FEATURES +
//           SUPP_KERN_CMD_REPLY + the *_DONE commands). Below it there is no
//           dev_id, so every event means "no reply owed", deny() is a no-op,
//           resize() has nothing to write, and netlink_reply=true fails at
//           construction with a message saying so.
//   v4.15   The per-backstore nl_reply_supported opt-out -- what makes
//           netlink_reply=false safe beside a foreign reply-mode daemon. See
//           defensive_reply for the v4.13/v4.14 substitute.
//   v4.19   qfull_time_out, the restart-window half of BlkConfig::timeout; below
//           it only cmd_time_out applies and start() warns.
//
// VENDOR KERNELS: RHEL/CentOS 7 is 3.10-based yet backports tcmu wholesale, and
// the backport moved twice, so the minor version is what matters:
//
//   7.0-7.2 no target_core_user at all (verified in the 7.0/7.1 source trees):
//           new_tcmu_hba() fails while resolving the genetlink family.
//   7.3-7.5 a MIXED set, and the trap. The uapi is already the full v4.13+ one
//           (mailbox v2, CAP_OOOC, RECONFIG, the three *_DONE commands,
//           DEVICE_ID, SUPP_KERN_CMD_REPLY), so an HBA constructs, subscribes,
//           reports events with a usable dev_id and can engage the reply
//           protocol -- but the configfs side is still v4.12-shaped. 7.4 exposes
//           only cmd_time_out beside the passthrough geometry attribs, 7.5 adds
//           dev_size / qfull_time_out / max_data_area_mb, and NEITHER has
//           attrib/dev_config, emulate_write_cache or nl_reply_supported.
//           dev_config and dev_size are settable only as an option string in the
//           LIO-generic `control` file, which is not implemented here, so
//           start() fails ENOTSUP on the missing attrib. Having no
//           nl_reply_supported while HAVING the reply protocol puts these
//           releases squarely in the defensive_reply case -- and they also have
//           no reset_netlink escape hatch, which arrives with 7.6.
//   7.6+    the full set: dev_config, dev_size, emulate_write_cache,
//           cmd_time_out, qfull_time_out, nl_reply_supported, max_data_area_mb,
//           reset_ring, block_dev -- a v5.4-generation backport, verified line
//           by line against the 7.9 SRPM's target_core_user.c. Everything this
//           header describes works and nothing warns. The supported floor.
//
// Two RHEL hazards, both read out of the 7.9 source, both making the reply wait
// easier to wedge than upstream. Neither is detectable from userspace and
// neither changes what we do; they widen the blast radius of
// defensive_reply=false below.
//   - Its tcmu_netlink_event() converts a multicast -ESRCH (nobody listening)
//     into success and then waits regardless of which command it sent, so with a
//     foreign reply-mode flag up and no listener, the remove and resize writes
//     hang as well. Upstream waits only for ADDED and disarms the other two.
//   - It has no tcmu_destroy_genl_cmd_reply(), so a multicast failing with
//     anything other than -ESRCH leaves the command armed and every later event
//     on that device fails with -EBUSY ("netlink cmd N already executing").
//
// Every gap fails loudly, naming the feature and its version; none degrades
// silently.
// ---------------------------------------------------------------------------
class TcmuHBA : public Object {
public:
    struct Config : BlkConfig {
        bool loopback_lun = true;     // also create a tcm_loop LUN, so that a local
                                      // /dev/sdX appears for this backstore

        bool adopt_external = false;  // serve a backstore an EXTERNAL operator created
                                      // (targetcli/rtslib/overlaybd). Its dev_config is
                                      // theirs rather than this HBA's
                                      // "<dev_config_prefix><identity>", so that ownership
                                      // check is skipped for it. info.identity must still
                                      // name the backstore and info.size still match its
                                      // dev_size.

        std::string loopback_wwn;     // tcm_loop WWN of the loopback_lun target. REQUIRED
                                      // when loopback_lun is set, and never derived: the
                                      // tcm_loop WWN space is host-wide, so two
                                      // applications that derived one from the same
                                      // identity would hang their LUNs off a single target
                                      // (see the note at the top of this file). Must stay
                                      // stable across restarts.

        Config() = default;
        explicit Config(const BlkDevInfo& i) : BlkConfig(i) {}
    };

    enum class EventKind : uint8_t {
        ADDED,      // a backstore was enabled: serve it, or reply a failure
        REMOVED,    // it is being destroyed: stop serving, then the kernel proceeds
        RECONFIG    // the operator changed an attribute: which one is in attr, a
                    // requested dev_size in size
    };

    struct Event {
        uint64_t size = 0;          // ADDED: the backstore's dev_size, so a BlkDevInfo can
                                    // be built from the event alone. RECONFIG of dev_size:
                                    // the size the operator asked for -- the kernel commits
                                    // it only after the reply, so the attrib still reads the
                                    // old one

        uint32_t dev_id = 0;        // the kernel's dev_index -- the SAME in all three events
                                    // and the key a *_DONE reply is matched by; 0 = none owed

        EventKind kind;             // which of the three this is; see EventKind

        bool synthesized = false;   // from the startup configfs scan rather than a live
                                    // event: that configure already completed, so no reply
                                    // is owed (and dev_id is 0)

        char bs_name[256];          // backstore name under the HBA = the serving identity

        char dev_config[256];       // that backstore's dev_config attrib: this HBA's own
                                    // "<dev_config_prefix><identity>" for one it created,
                                    // the operator's string for an external one. Map it to
                                    // a backend.

        char uio_node[64];          // "/dev/uioN" of an ADDED device, "" otherwise

        char attr[16];              // RECONFIG only: the attribute changed, "dev_size" or
                                    // "dev_config" (the latter carries its new value in
                                    // dev_config and cannot be answered by resize())

        uint8_t sector_size_shift = 9;   // ADDED: the block the backstore presents
                                    // (2^shift bytes, read from its hw_block_size), for
                                    // the same BlkDevInfo; start() compares the config
                                    // against the registration, so a 4 KiB backstore served
                                    // with the default here would fail with drift. 9 for
                                    // the other two kinds
    };

    // The next event, blocking up to tmo (default: forever). 0 = *out filled,
    // -1 + errno (ETIMEDOUT on expiry). Runs on the caller's photon vcpu; events
    // arriving while the caller is busy serving are queued, not dropped.
    virtual int wait_for_event(Event* out, Timeout tmo = {}) = 0;

    // Backstores this HBA created -- ones whose dev_config is its own
    // "<dev_config_prefix><identity>" -- whose tombstone this call finds free:
    // crash recovery, with the identity as the recovery key. Both this scan
    // and synthesized ADDED events skip registrations without readable, valid
    // block geometry. A live ADDED fails its enable in that case. The flock
    // attempt fails, which a live server's hold explains in the routine case:
    // skipped silently, because it is routine. Or the tombstone is missing or
    // unopenable by this caller, which devlock_free()'s contract
    // describes: skipped with a warning, and that backstore then stays unreported
    // by every scan this uid runs, while one run by a uid that can open the file
    // does list it. The startup scan additionally SYNTHESIZES ADDED events for
    // every unserved backstore under the HBA, external ones included, so a single
    // event loop covers both the backlog and whatever arrives later.
    virtual std::vector<BlkDevInfo> list_orphans() = 0;

    // Remove one orphan -- the configfs backstore registration, and the tombstone
    // that stands for it. 0 once both are gone, after which list_orphans() no
    // longer reports the identity; -1 + errno otherwise.
    //
    // The identity is CALLER-SUPPLIED and names something to delete, so it goes
    // through the same name-mapping the device path uses -- every character
    // outside [alnum . _ -] becomes '_', and the result is capped at 64 bytes --
    // and is never spelled into a path directly. A '/' therefore cannot survive,
    // which is what keeps this from being an rmdir of any directory the caller
    // can name. That mapping does allow '.', so "." and ".." are rejected by name
    // as well: they are whole path components rather than backstore names, and
    // left alone they would aim the removal at this HBA's own directory and at its
    // parent. An identity longer than a backstore name can be is EINVAL -- it
    // would name the PREFIX's backstore, not the caller's -- and one this HBA has
    // no backstore for is ENOENT.
    //
    // EBUSY is the live-identity refusal, and it is what makes the call safe on a
    // BlkDevInfo taken from an earlier scan: a server may have adopted the
    // registration since, so the flock is CLAIMED and held here rather than merely
    // probed and rather than trusted from the listing -- in the branch that removes a
    // registration as well as in the one that removes only a tombstone, where the
    // recheck under that claim is what catches a backstore appearing in between. The
    // kernel's own refusal -- a LUN still references the backstore -- surfaces as
    // EBUSY too.
    //
    // The registration goes first, the order shutdown() tears down in. So a
    // tombstone that is not a file is reported as EISDIR *after* the registration
    // is already gone: the orphan is recovered, and the -1 says the lock directory
    // still needs a human. A directory there is operator state, and is never
    // removed on the operator's behalf.
    virtual int destroy_orphan(const BlkDevInfo& orphan) = 0;

    // A device of this HBA, built from cfg -- which is validated here, so a bad
    // config gives nullptr + errno instead of an object. The device answers the
    // kernel wherever an operator is waiting: ADDED_DEVICE_DONE from start() (0,
    // or the failure errno, which fails the operator's enable),
    // REMOVED_DEVICE_DONE from detach()/shutdown() -- after serving has stopped,
    // because the kernel unregisters the uio right after the wait -- and
    // RECONFIG_DEVICE_DONE from resize().
    //
    // The ADDED needs no argument. cfg.info.identity IS the backstore name, the
    // HBA remembers the dev_id of every ADDED it hands out, and construction
    // claims the one recorded under that name -- so the device that serves an
    // operator's backstore is necessarily the device that unblocks the operator's
    // `echo 1 > enable`; building one and forgetting the other is not expressible.
    // A REMOVED or a RECONFIG dev_id arrives later through the same registry,
    // which is why resize() takes no event either.
    //
    // tcmu adds nothing to IBlkDevice, but its resize() has transport-specific
    // semantics: it is declarative and doubles as the answer to an
    // operator-driven RECONFIG. If the HBA holds a pending dev_size event for
    // this device, resize(X) applies X and replies RECONFIG_DEVICE_DONE instead
    // of writing configfs -- a shrink or a misaligned X is vetoed with a
    // negative status, which fails the operator's write and leaves the old size
    // committed. With no pending event it writes dev_size itself (the kernel
    // commits it once the HBA has answered the resulting event). Both halves
    // need the dev_size attrib and the RECONFIG event -- upstream v4.13+,
    // RHEL/CentOS 7.5+ for the attrib alone, 7.6 for a device that can be
    // started at all (see KERNEL FLOOR); older kernels fail with ENOENT.
    virtual IBlkDevice* new_device(const Config& cfg) = 0;

    // Refuse an event -- the only answer no device method covers: an ADDED
    // nobody claims (without it the operator's `echo 1 > enable` blocks forever,
    // recoverable only via reset_netlink) and a dev_config RECONFIG (resize()
    // answers the dev_size ones). err is the reason, a positive errno: the
    // operator's configfs write fails with -err. Accepting is deliberately not
    // expressible here -- an ADDED is accepted by serving it (new_device + start,
    // which answers the kernel), so it is impossible to acknowledge a device
    // nobody serves. Refusing one also drops the HBA's memory of it, so a device
    // constructed later for the same name cannot answer that dev_id a second
    // time -- the kernel may have recycled it onto another backstore by then.
    // Below v4.13 events carry no dev_id at all, so nothing is
    // ever owed and this returns 0 having done nothing.
    virtual int deny(const Event& ev, int err) = 0;
};

// The first three arguments each name a host-wide namespace and none has a default
// -- see the note at the top of this file.
//
// subtype is the configfs HBA directory this instance claims, under target/core/.
// The kernel creates it on demand. It has to be a TCM-USER fabric directory, so its
// name has the form user_<N>, and the <N> has to be one no other application of
// yours on this host already uses: two HBAs on one directory see each other's
// backstores, and this one's startup scan then synthesizes ADDED events for them.
//
// dev_config_prefix is the ownership tag written into the dev_config attrib of every
// backstore this HBA creates, as "<dev_config_prefix><identity>". It is what
// list_orphans() and the startup scan match on to tell a backstore this HBA created
// from an operator's, and what a device's start() checks the registration it adopts
// against -- so it has to be the same string across restarts, and yours alone: an
// application sharing it sees this one's backstores as its own orphans. Bounded to
// 63 bytes so that the prefix plus the longest backstore name still fits the
// 256-byte attrib.
//
// lock_dir is the directory holding this HBA's tombstone files, one flock per
// backstore, which is how a live server marks a registration as served. It is this
// HBA's SCOPE: list_orphans() probes it AND the devices new_device() builds claim
// their tombstones in it. That is the same coupling UblkController states, and why
// TcmuHBA::Config carries no lock_dir of its own. Bounded as there, because a
// truncated path is a different directory.
//
// netlink_reply engages the kernel's command-reply protocol
// (TCMU_CMD_SET_FEATURES), which is module-GLOBAL: afterwards EVERY tcmu
// backstore on the host blocks the operator's configfs write until a userspace
// *_DONE. That buys veto power and "enable returns once the device is served",
// and the flag is restored when this object is deleted. Run at most ONE instance
// with it per host -- the kernel completes a waiting command on the first
// matching reply, so two would race -- and understand that such an instance
// answers for the WHOLE host: it refuses other HBAs' events so an operator's
// write cannot hang forever on a backstore nobody serves. Needs v4.13+; below
// that, construction fails (see KERNEL FLOOR above). A device whose enable was
// ALREADY blocked at that point cannot be answered (its dev_id is only in the
// missed event); recover it by writing 1 to both
// /sys/module/target_core_user/parameters/block_netlink and then reset_netlink --
// the reset refuses with "Netlink is not blocked" unless the block came first.
//
// defensive_reply is the caller's choice for kernels WITHOUT the per-backstore
// opt-out (upstream v4.13/v4.14, and RHEL/CentOS 7.3-7.5, which backported the
// whole reply protocol but not the nl_reply_supported attrib), where a foreign
// daemon's module-global flag cannot be declined per device. The kernel arms its
// wait whenever that flag is up -- whoever raised it -- and the flag has no
// getter, so we cannot detect it:
//   false (default)  stay silent unless we engaged the protocol ourselves. No
//                    noise, because an answer nobody waits for costs the kernel a
//                    pr_err ("could not find device with dev id N"). Risk: if
//                    ANOTHER daemon raised the flag, our own start() hangs inside
//                    `echo 1 > enable` forever and uninterruptibly (the kernel's
//                    wait_for_completion has no timeout) -- and on RHEL, where
//                    that wait is armed for every command rather than just ADDED,
//                    the remove and resize writes hang too. Recoverable only by
//                    the block_netlink + reset_netlink pair above.
//   true             answer every event of our OWN HBA whether or not we engaged
//                    the protocol, so a foreign flag can never hang us. Cost: one
//                    such pr_err per device-lifecycle event (enable, remove,
//                    reconfig) in the normal case where nobody is waiting.
// Other HBAs' events are ignored either way -- refusing those is the privilege of
// an instance that engaged the protocol, since it alone is the host's authority.
// On v4.15+ (RHEL/CentOS 7.6+) this is moot for backstores we CREATE (they are
// opted out per device with nl_reply_supported=-1, so no wait is ever armed for
// them); it still matters for adopted external ones, whose opt-out is the
// operator's to set.
//
// nullptr + errno on failure: a missing or empty required argument (EINVAL), an
// over-long one (ENAMETOOLONG), a subtype that is not a TCM-USER fabric name
// (EINVAL), the genetlink family missing, or SET_FEATURES failed.
TcmuHBA* new_tcmu_hba(const char* subtype,
                      const char* dev_config_prefix,
                      const char* lock_dir,
                      bool netlink_reply = false,
                      bool defensive_reply = false);

// ---------------------------------------------------------------------------
// One UblkController per lock directory -- the SCOPE, and the only place it is
// stated. Devices are created through it and orphans are listed through it, so a
// recovery loop cannot scan one directory and claim in another. That matters more
// here than anywhere else: for ublk the tombstone flock is the ONLY ownership test
// there is (the dev_id space is host-wide and flat, /dev/ublk-control is a
// singleton), so a scan and a claim that disagreed about the directory would both
// succeed and hand one device to two daemons.
//
// A registration whose tombstone lives in another directory is simply not ours --
// the scan skips it, because a MISSING lock file is not a free one -- which is how
// a host runs several independent ublk daemons side by side.
// ---------------------------------------------------------------------------
class UblkController : public Object {
public:
    struct Config : BlkConfig {
        uint32_t dev_id = UINT32_MAX; // ublk has no uuid; the dev_id IS the recovery identity;
                                      // UINT32_MAX = kernel auto-assign; otherwise requests
                                      // /dev/ublkb<N> (0 is a valid requestable id)

        uint64_t flags = 0;           // raw UBLK_F_* bits (see linux/ublk_cmd.h);
                                      // UBLK_F_USER_RECOVERY | UBLK_F_USER_RECOVERY_REISSUE
                                      // recommended for daemon-restart resilience;
                                      // UBLK_F_UPDATE_SIZE required for resize()

        explicit Config(const BlkDevInfo& i) : BlkConfig(i) {}
        Config() = default;
    };

    // ublk adds nothing to IBlkDevice. get_device_node() is the /dev/ublkbN, whose
    // numeric suffix is the dev_id -- ublk's recovery identity (it has no uuid).
    // nullptr + errno if cfg is invalid; the identity is fixed here (see
    // IBlkDevice). The device claims its tombstone in THIS controller's lock_dir.
    virtual IBlkDevice* new_device(const Config& cfg) = 0;

    // Registered devices (QUIESCED or FAIL_IO, i.e. left behind by a detached or
    // crashed daemon) whose flock in this lock_dir is free. identity is the decimal
    // dev_id -- the recovery key: build a cfg from the returned BlkDevInfo, hand it
    // to new_device(), and start(backend). That recipe is complete here and only
    // here: ublk grades its adoption Full, so it validates the registered
    // READ_ONLY attribute, and this listing reads it back into
    // BlkDevInfo::read_only -- without which a read-only orphan would be refused
    // with EINVAL and could not be repaired, a registration having stopped
    // accepting parameters once it was used.
    virtual std::vector<BlkDevInfo> list_orphans() = 0;

    // Remove one orphan: the kernel-side registration (DEL_DEV) and the tombstone
    // that stands for it. 0 once both are gone, after which list_orphans() no
    // longer reports the dev_id; -1 + errno otherwise.
    //
    // The identity is CALLER-SUPPLIED and names something to delete, so it must be
    // decimal digits throughout: leading white space and a leading '+' both parse
    // as the device they spell, and the permissive parse a scan can afford is not
    // one this call can, because the dev_id space is host-wide and flat -- parsing
    // "garbage" as 0 would aim DEL_DEV at somebody else's device. UINT32_MAX is
    // rejected too: it is Config::dev_id's "let the kernel choose" sentinel, not a
    // device. Both are EINVAL, with nothing deleted.
    //
    // EBUSY leaves the device intact. Another server may hold the tombstone
    // or have just registered an auto-assigned id. A device still LIVE after
    // detach() is also refused: DEL_DEV could wait for unserved I/O indefinitely.
    // Retry once the device quiesces.
    // The flock is CLAIMED and held across the DEL_DEV rather than merely probed,
    // because DEL_DEV is unconditional -- no EBUSY, no state check -- so a
    // probe-then-destroy pair leaves a window in which another daemon adopts the
    // device and this call destroys a live one. That is the same gate shutdown()
    // re-claims the lock for.
    //
    // An INITIATOR holding /dev/ublkbN is not a refusal and does not produce EBUSY.
    // DEL_DEV removes the node and then WAITS for the last opener to close before it
    // returns, and returns success. Measured on a quiesced orphan whose holder opened
    // the node and issued nothing to it: the node was already gone at 234s with the
    // command still outstanding, and the command returned 0 about 1ms after that
    // holder's process group was killed at 300s. An earlier run on an older kernel
    // recorded 227s and a clean 0. The two agree on the mechanism, and the second
    // says the duration was never the kernel's -- it was the holder's. So this call is
    // UNBOUNDED: it blocks the calling coroutine for as long as anything holds the
    // node, and the number a past measurement produced is not a bound a caller may
    // plan around.
    //
    // It does not block the vcpu, and that is now measured rather than reasoned: for
    // the length of such a wait the caller's vcpu thread sits in ep_poll, the io_uring
    // worker is what parks in the kernel's delete path, and a 10ms ticker coroutine on
    // the same vcpu went on logging deltas of 10.0-13.7ms. Nor does it wedge the
    // control plane -- the question worth asking of any wait this long, because a
    // command that blocks while holding something every other device needs is a
    // different failure from one slow caller, and only measurement tells the two
    // apart: with one DEL_DEV outstanding, a second process answered
    // GET_DEV_INFO on the same dev_id in 0.11ms and on a different one in 0.09ms,
    // ADD_DEV for a fresh device in 0.37ms, and a second photon process ran
    // list_orphans() in 0.11ms -- reporting nothing, because the blocked caller holds
    // the tombstone. The blast radius here is one caller and one tombstone.
    //
    // A caller that cannot afford to wait has to establish that the node is unheld
    // before calling: nothing in this signature bounds it, and a timeout knob would
    // not either, because there is nothing to retry -- the call is already inside the
    // kernel rather than waiting to be issued. The bounded loop shutdown() drives with
    // mgmt_timeout sits around TRY_STOP_DEV, which is the step that answers EBUSY,
    // and this call has no reason to stop a device it is about to delete.
    //
    // No such device and no tombstone either is ENOENT. A tombstone with no
    // registration is our own litter and is removed, returning 0 -- unless the flock
    // attempt on it fails, which a live server's hold explains in the routine case
    // and which then means it is between claiming the dev_id and ADD_DEV. That is
    // EBUSY: removing the file would leave the device it then creates with no
    // tombstone, and list_orphans() skips an entry whose tombstone is missing, so it
    // would stop being reported by every later scan while still being in the kernel.
    //
    // The same EBUSY answers the mirror-image case, where the flock attempt SUCCEEDS
    // and the registration appears anyway: an auto-assigned-id create claims its
    // tombstone only after ADD_DEV, so this call can hold the claim on a dev_id whose
    // device another process is in the middle of registering. The absence is therefore
    // rechecked under the claim rather than trusted from the leading probe, and a
    // registration found there is left alone -- nothing destroyed, 0 not returned, and
    // a retry reaches the branch that DEL_DEVs under the same claim.
    virtual int destroy_orphan(const BlkDevInfo& orphan) = 0;
};

// lock_dir is the directory holding this controller's tombstone files -- one flock
// per dev_id, which is how a live server marks a registration as served, and the
// SCOPE described above. There is no default, because it names a host-wide namespace
// (see the note at the top of this file). It is bounded to 255 bytes so that what the
// controller stores is what it uses: an over-long path would be truncated into a
// DIFFERENT directory, silently reintroducing the divergence this class exists to
// prevent. nullptr/"" + errno (EINVAL), or too long + errno (ENAMETOOLONG).
UblkController* new_ublk_controller(const char* lock_dir);

// ---------------------------------------------------------------------------
// One VhostUserController per SOCKET directory. vhost-user has no lock dir and no
// ownership tombstone -- a dead socket file is an ops artifact, not a recovery key,
// and start() will not listen over one -- so its scope means something narrower than
// ublk's and vduse's: the directory we LISTEN in and the directory we SCAN are the
// same one. Clearing a path a crash left behind is destroy_orphan() and then
// start(), in that order. new_device() therefore requires cfg.sock_path to sit
// inside it, for BOTH roles: a CLIENT-role socket belongs to the initiator
// (QEMU/libvirt), and the directory holding it is exactly the one worth scanning
// for listeners that have gone away. The containment test is textual, so a
// relative or symlinked spelling of the same directory does not match --
// resolving it would mean I/O in a factory, and a factory must not block.
// ---------------------------------------------------------------------------
class VhostUserController : public Object {
public:
    enum class SockRole : uint8_t {
        SERVER,     // this process listens on sock_path. start() removes nothing: an
                    // occupied path is EEXIST, whether a live backend holds it, a crashed
                    // one left it behind, or what is there is not a socket at all. Nothing
                    // connects to tell those apart, because the answer would not change the
                    // refusal -- and a refusal that had already removed the node would be
                    // worth nothing. shutdown() removes the node this device bound;
                    // destroy_orphan() is the only call that removes one it did not bind,
                    // and it probes first and refuses a live listener.
        CLIENT      // the initiator (e.g. QEMU with server=on) holds the listener; this process
                    // connects to it -- needed when the socket dir is owned/privileged (libvirt)
    };

    struct Config : BlkConfig {
        SockRole sock_role = SockRole::SERVER;   // which end of sock_path this process is;
                                                 // see SockRole

        uint32_t sock_mode = 0600;  // permission bits chmod'd onto the socket node in the
                                    // SERVER role, i.e. who may connect to it. 0600 admits
                                    // the owner's uid alone (root excepted), so a caller
                                    // whose guest process (qemu) runs as a different user
                                    // has to widen it. Not derived from umask.

        std::string sock_path;      // the unix socket this device listens on (SERVER) or
                                    // connects to (CLIENT). Must sit inside this
                                    // controller's sock_dir.

        Config() = default;
        explicit Config(const BlkDevInfo& i) : BlkConfig(i) {}
    };

    // vhost-user adds nothing to IBlkDevice, and get_device_node() is always
    // nullptr: nothing here touches the kernel, so the only block device that ever
    // exists is the guest's. nullptr + errno if cfg is invalid -- which includes a
    // sock_path outside this controller's directory (EINVAL). The identity is fixed
    // here (see IBlkDevice).
    virtual IBlkDevice* new_device(const Config& cfg) = 0;

    // Unix sockets in this directory whose listener is gone (a connect probe gets
    // ECONNREFUSED). identity is the socket path; the rest of the descriptor stays
    // zero, because vhost-user keeps no kernel-side registry and the device's
    // geometry is only known once a guest connects and negotiates.
    virtual std::vector<BlkDevInfo> list_orphans() = 0;

    // Remove one orphan -- here the socket itself, which is the whole of a
    // vhost-user registration. 0 once it is gone, after which list_orphans() no
    // longer reports it; -1 + errno otherwise, and nothing is removed.
    //
    // The identity is CALLER-SUPPLIED and names something to delete, so it gets
    // the containment check new_device() applies to a sock_path: a path outside
    // this controller's directory is EINVAL. So is a path that is not a socket,
    // and a probe error is propagated. A socket whose listener is still live is
    // EBUSY -- list_orphans() filters those out, but a caller's BlkDevInfo may
    // predate another daemon re-binding the path, which is the window this
    // exists to close. Nothing there at all is ENOENT.
    //
    // stat() follows symlinks, matching list_orphans(); that cannot let a link
    // delete something outside the directory, because unlink() removes the link
    // itself and never its target.
    virtual int destroy_orphan(const BlkDevInfo& orphan) = 0;
};

// sock_dir is the directory this controller BINDS its listening sockets in and SCANS
// for listeners that have gone away -- one directory playing both roles, which is why
// new_device() requires cfg.sock_path to sit inside it. There is no default: it names
// a host-wide namespace (see the note at the top of this file). Bounded to 255 bytes,
// so that what the controller stores is what it uses.
//
// A SERVER start also leaves one small non-socket file per socket in this
// directory: the identity lock that keeps two daemons from taking over the same
// path at once. It is created at start and is not removed at shutdown, and
// list_orphans() does not report it, because that scan reads this directory as a
// set of sockets.
// nullptr/"" + errno (EINVAL), or too long + errno (ENAMETOOLONG).
VhostUserController* new_vhost_user_controller(const char* sock_dir);

// ---------------------------------------------------------------------------
// One VduseController per lock directory, for the same reason as ublk's: the
// vduse name space is host-wide and flat (/dev/vduse/control is a singleton), so
// the tombstone flock is what makes a registration ours -- and the scan and the
// claim have to agree on where it lives.
// ---------------------------------------------------------------------------
class VduseController : public Object {
public:
    // vduse adds nothing to IBlkDevice, and get_device_node() is always nullptr:
    // the /dev/vdX is created by an EXTERNAL consumer (`vdpa dev add mgmtdev
    // vduse`, or QEMU's vhost-vdpa) asynchronously and outside our control, so it
    // is not ours to name -- a caller that needs it must discover it.
    // nullptr + errno if cfg is invalid; the identity is fixed here (see
    // IBlkDevice). The device claims its tombstone in THIS controller's lock_dir.
    //
    // Takes a plain BlkConfig: vduse has no transport-specific knob, so a Config
    // of its own would be an empty derivation contributing only a name.
    virtual IBlkDevice* new_device(const BlkConfig& cfg) = 0;

    // Devices that are OURS and unheld, which takes two tests. Ownership: a
    // tombstone in this lock_dir whose flock is free -- it scopes the scan the way
    // the HBA directory scopes tcmu's. Liveness: the char device admits a single
    // opener, so a successful probe open still catches a foreign daemon that takes
    // no tombstone. identity is the device name. size is the capacity the
    // registration serves, read out of that tombstone rather than out of the
    // kernel: the uapi can write the device config but has no readback of it, so
    // the tombstone is the only source there is. It is 0 when the tombstone
    // carries no record, and 0 then means "not recorded" rather than a capacity.
    // Building the recovery cfg from it is what start() expects -- an adoption
    // whose recorded capacity disagrees with the config is refused with EINVAL, so
    // a loop that invented a size would strand the orphans it could have
    // recovered. Features are best-effort, and only reflect a consumer that is
    // still attached.
    virtual std::vector<BlkDevInfo> list_orphans() = 0;

    // Remove one orphan: the vduse registration (DESTROY_DEV) and the tombstone
    // that stands for it. 0 once both are gone, after which list_orphans() no
    // longer reports the name; -1 + errno otherwise.
    //
    // The identity is the device NAME, and it is CALLER-SUPPLIED and names something
    // to delete. Unlike tcmu there is no character mapping here: both the
    // registration path and the tombstone name take it VERBATIM, so the two checks
    // new_device() runs on a name are run again on this one -- 1..255 chars, and no
    // '/'. A '/' would aim the registration probe at some other directory. "." and
    // ".." are rejected too: they are whole path components rather than device
    // names, and both resolve -- to /dev/vduse and to /dev -- so the probe would
    // succeed against a directory that is no device at all and the call would go on
    // to report success about nothing. All three are EINVAL with nothing deleted.
    // The geometry checks new_device() also runs are deliberately NOT repeated: a
    // record from list_orphans() can carry size 0, meaning its tombstone held no
    // capacity record, so requiring a geometry would make exactly those orphans
    // undestroyable. Nothing here needs one either -- the registration goes by
    // name.
    //
    // EBUSY is the live refusal and it has three sources, checked in this order:
    // a live server holds the tombstone; a FOREIGN daemon is connected to the
    // single-opener char device, which the tombstone cannot tell us about; or a vdpa
    // consumer is still attached, which is what /sys/bus/vdpa/devices/<name> is for.
    // That entry does not bracket the kernel-side vdev exactly -- see the next
    // paragraph. The claim is taken and held across the DESTROY_DEV rather than
    // merely probed, so that no other server of this implementation adopts the
    // device in between.
    //
    // The consumer is refused by that check BEFORE DESTROY_DEV is issued, which is
    // where shutdown() refuses it as well and what its own busy case witnesses. The
    // check is a fast path and not the authority: a `vdpa dev del` that wedges part
    // way through removal leaves the sysfs entry gone while the kernel side is still
    // bound, and measured in exactly that state the pre-check passed, nothing held
    // the char device, and DESTROY_DEV still answered EBUSY. So the ioctl's EBUSY is
    // handled too, for that and for a consumer that attaches in between. What is NOT
    // claimed here is anything about waiting: ublk's DEL_DEV was measured to WAIT for
    // the last opener rather than refuse it, and no equivalent measurement was made
    // of vduse's.
    //
    // No such device and no tombstone either is ENOENT. A tombstone with no
    // registration is our own litter and is removed, returning 0 -- unless the flock
    // attempt on it fails, which a live server's hold explains in the routine case
    // and which then means it is between claiming the name and CREATE_DEV. That is
    // EBUSY.
    //
    // So is the mirror image, where the flock attempt SUCCEEDS and the registration
    // appears anyway: a server of this implementation claims before it CREATE_DEVs, so
    // what the recheck under that claim catches is a creator the tombstone cannot see
    // -- a `vdpa dev add` issued by hand, or a VduseController configured with a
    // different lock_dir, whose tombstone for this name is a different file. Absence is
    // therefore rechecked rather than trusted from the leading probe, and a registration
    // found there is left alone: nothing destroyed, 0 not returned, and a retry reaches
    // the branch that DESTROY_DEVs under the same claim.
    virtual int destroy_orphan(const BlkDevInfo& orphan) = 0;
};

// lock_dir is the directory holding this controller's tombstone files -- one flock
// per device name -- and so its SCOPE, bounded and default-free exactly as for ublk
// (see the note at the top of this file).
// nullptr/"" + errno (EINVAL), or too long + errno (ENAMETOOLONG).
VduseController* new_vduse_controller(const char* lock_dir);

// nbd has no controller to nest this in -- there is no scope to hold, because an
// export leaves no persistent kernel-side state (see the note below) -- so its
// config stays at namespace scope.
struct NbdConfig : BlkConfig {
    // UDS, TCP and the loopback device can be enabled simultaneously, and at least
    // one of the three must be.
    bool enable_tcp = false;        // also serve on tcp_endpoint

    bool loopback_device = true;    // also attach the export to a free local /dev/nbdN
                                    // kernel device, with this library playing the role
                                    // of nbd-client; read the node back via
                                    // get_device_node(). LINUX-ONLY: on any other
                                    // platform start() fails with ENOSYS.

    net::EndPoint tcp_endpoint;     // the TCP endpoint to serve on when enable_tcp is
                                    // set. port 0 lets the kernel choose; the listener
                                    // get_server_sockets() returns then carries it.

    std::string unix_path;          // the unix socket path to serve on; empty = no UDS.
                                    // start() removes nothing: an occupied path is EEXIST,
                                    // whether a live server holds it, a crashed one left it
                                    // behind, or what is there was never a socket. Nothing
                                    // connects to tell those apart, because the answer would
                                    // not change the refusal -- and a refusal that had first
                                    // removed the node would be worth nothing. shutdown()
                                    // removes the node THIS device bound, so it can bind
                                    // again; one left behind by a crash is the caller's to
                                    // remove. Same rule as VhostUserController::SockRole.

    uint64_t stall_timeout = 30ull * 1000 * 1000; // how long an INCOMPLETE message may stall
                                    // before its connection is dropped. Two reads are
                                    // bounded by it: the handshake, which holds a
                                    // connection slot and that connection's coroutine
                                    // stack, and the payload of a WRITE whose header has
                                    // already arrived, which holds a queue-depth slot and
                                    // its share of the byte budget -- so a client that
                                    // sends a header and then nothing would otherwise
                                    // hold both until it felt like finishing, and
                                    // queue_depth would bound honest clients only.
                                    // `timeout` does not cover this: that one is the
                                    // kernel's request timeout for the loopback device
                                    // and releases nothing on this side of the socket.
                                    // Idle time BETWEEN requests is not a stall and is
                                    // not bounded. -1 = no deadline.

    NbdConfig() = default;
    explicit NbdConfig(const BlkDevInfo& i) : BlkConfig(i) {}
};

class NbdDevice : public IBlkDevice {
public:
    struct SocketServers {
        net::ISocketServer* uds = nullptr;   // the unix_path listener, or nullptr

        net::ISocketServer* tcp = nullptr;   // the enable_tcp listener, or nullptr
    };

    // The listening server sockets after start(). With tcp_endpoint.port == 0
    // the kernel picks the port: read it back via getsockname().
    virtual SocketServers get_server_sockets() = 0;

    // Connections of the currently connected nbd clients (the loopback
    // device's connection counts as one)
    virtual std::vector<net::ISocketStream*> get_client_connections() = 0;

    // get_device_node() is the /dev/nbdN attached for cfg.loopback_device
    // (e.g. "/dev/nbd3"); nullptr when loopback is off or before start()
};

// No list_nbd_orphans(): an export leaves no persistent kernel-side state, so
// nothing outlives the process that served it (a loopback /dev/nbdN is left
// disconnected, not orphaned).

// nullptr + errno if cfg is invalid; the identity is fixed here (see IBlkDevice)
NbdDevice* new_nbd_device(const NbdConfig& cfg);

} // namespace blk
} // namespace photon
