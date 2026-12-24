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

#include "iouring-wrapper.h"

#include <unistd.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <limits>
#include <atomic>
#include <unordered_map>

#include <liburing.h>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>   // logging the engine name, a string_view
#include <photon/thread/thread11.h>
#include <photon/io/fd-events.h>
#include "events_map.h"
#include "reset_handle.h"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#define container_of(ptr, type, member) \
    ((type*)((char*)static_cast<const decltype(((type*)0)->member)*>(ptr) - offsetof(type,member)))

namespace photon {
namespace {

constexpr static EventsMap<EVUnderlay<POLLIN | POLLRDHUP, POLLOUT, POLLERR>> evmap;

class iouringEngine : public MasterEventEngine, public CascadingEventEngine, public ResetHandle {
public:
    ~iouringEngine() {
        LOG_INFO("Finish event engine: iouring ",
            make_named_value("is_master", m_args.is_master));
        fini();
    }

    int reset() override {
        fini();
        m_event_contexts.clear();
        // The old ring died along with all its in-flight requests, so their
        // CQEs can never arrive. Bump the generation to release the waiters
        // in _async_io.
        m_generation++;
        return init();
    }

    // Release callers parked in async_io WITHOUT their operations completing:
    // a subsequent thread_interrupt() makes each parked caller return -1
    // immediately (the generation check in _async_io's interrupt branch),
    // skipping the ASYNC_CANCEL dance -- the escape hatch for commands the
    // kernel cannot cancel on request (e.g. a parked ublk FETCH_REQ, whose
    // driver has no cancel hook).
    //
    // Such a caller returns WITHOUT waiting for its ioCtx.done, so its
    // stack-allocated context dies while the kernel still points at it.
    // reap_events routes every completion unconditionally -- it has no way to
    // tell a live context from a dead one -- so the caller MUST stop reaping
    // this ring before interrupting the abandoned callers, and destroy the ring
    // after joining them. A completion reaped in between would be written into
    // freed (and pool-recycled) coroutine stack and would interrupt a stale
    // photon::thread*. Once the reaper is gone, late completions simply die
    // unreaped with the ring.
    void abandon() {
        m_generation++;
    }

    // How many bytes fit in this ring's sqe->cmd. cmd is a zero-length array at
    // offset 48 of a 64-byte SQE, so 16 bytes; IORING_SETUP_SQE128 doubles the
    // SQE and the kernel documents the field as 80 bytes there (see
    // <linux/io_uring.h>). init()'s retry path only ever drops DEFER_TASKRUN,
    // COOP_TASKRUN and CQSIZE, so m_args still describes the live ring.
    size_t sqe_cmd_capacity() const {
        size_t sqe_size = m_args.setup_sqe128 ? 2 * sizeof(io_uring_sqe) : sizeof(io_uring_sqe);
        return sqe_size - offsetof(io_uring_sqe, cmd);
    }

    int fini() {
        if (m_eventfd >= 0) {
            if (!m_args.is_master) {
                if (io_uring_unregister_eventfd(m_ring) != 0)
                    LOG_ERROR("iouring: failed to unregister cascading event fd ", ERRNO());
            }
            close(m_eventfd);
            m_eventfd = -1;
        }
        if (m_ring != nullptr) {
            io_uring_queue_exit(m_ring);
        }
        delete m_ring;
        m_ring = nullptr;
        return 0;
    }

    int init() { return init(m_args); }
    int init(iouring_args args) {
        m_args = args;
        m_args.setup_sq_aff = false;
        int compare_result;
        if (kernel_version_compare("5.11", compare_result) == 0 && compare_result <= 0) {
            rlimit resource_limit{.rlim_cur = RLIM_INFINITY, .rlim_max = RLIM_INFINITY};
            if (setrlimit(RLIMIT_MEMLOCK, &resource_limit) != 0)
                LOG_WARN(0, -1, "iouring: failed to set resource limit. ` Use command 'ulimit -l unlimited', or change to root", ERRNO());
        }

        check_register_file_support();
        check_cooperative_task_support();
        set_submit_wait_function();

        m_ring = new io_uring{};
        io_uring_params params{};
        if (m_cooperative_task_flag == 1) {
            params.flags = IORING_SETUP_COOP_TASKRUN;
        }
        if (args.setup_iopoll)
            params.flags |= IORING_SETUP_IOPOLL;
        if (args.setup_sqpoll) {
            params.flags |= IORING_SETUP_SQPOLL;
            params.sq_thread_idle = args.sq_thread_idle_ms;
            if (args.setup_sq_aff) {
                params.flags |= IORING_SETUP_SQ_AFF;
                params.sq_thread_cpu = args.sq_thread_cpu;
            }
        }
        if (args.setup_sqe128)
            params.flags |= IORING_SETUP_SQE128;

    retry:
        int ret = io_uring_queue_init_params(args.queue_depth ? args.queue_depth : QUEUE_DEPTH,
                                             m_ring, &params);
        if (ret != 0) {
            if (-ret == EINVAL) {
                auto& p = params;
                if (p.flags & IORING_SETUP_DEFER_TASKRUN) {
                    p.flags &= ~IORING_SETUP_DEFER_TASKRUN;
                    p.flags &= ~IORING_SETUP_SINGLE_ISSUER;
                    LOG_INFO("io_uring_queue_init failed, removing IORING_SETUP_DEFER_TASKRUN, IORING_SETUP_SINGLE_ISSUER");
                    goto retry;
                }
                if (p.flags & IORING_SETUP_COOP_TASKRUN) {
                    // this seems to be conflicting with IORING_SETUP_SQPOLL,
                    // at least in 6.4.12-1.el8.elrepo.x86_64
                    p.flags &= ~IORING_SETUP_COOP_TASKRUN;
                    LOG_INFO("io_uring_queue_init failed, removing IORING_SETUP_COOP_TASKRUN");
                    goto retry;
                }
                if (p.flags & IORING_SETUP_CQSIZE) {
                    p.flags &= ~IORING_SETUP_CQSIZE;
                    LOG_INFO("io_uring_queue_init failed, removing IORING_SETUP_CQSIZE");
                    goto retry;
            }   }
            // reset m_ring so that the destructor won't do duplicate munmap cleanup (io_uring_queue_exit)
            delete m_ring;
            m_ring = nullptr;
            LOG_ERROR_RETURN(0, -1, "iouring: failed to init queue: ", ERRNO(-ret));
        }

        // Check feature supported
        if (!check_required_features(params, IORING_FEAT_CUR_PERSONALITY,
                        IORING_FEAT_NODROP,  IORING_FEAT_FAST_POLL,
                        IORING_FEAT_EXT_ARG, IORING_FEAT_RW_CUR_POS)) {
            LOG_ERROR_RETURN(0, -1, "iouring: required feature not supported");
        }

        // Check opcode supported
        auto probe = io_uring_get_probe_ring(m_ring);
        if (probe == nullptr) {
            LOG_ERROR_RETURN(0, -1, "iouring: failed to get probe");
        }
        DEFER(io_uring_free_probe(probe));
        if (!io_uring_opcode_supported(probe, IORING_OP_PROVIDE_BUFFERS) ||
            !io_uring_opcode_supported(probe, IORING_OP_ASYNC_CANCEL)) {
            LOG_ERROR_RETURN(0, -1, "iouring: some opcodes are not supported");
        }

        // Register ring fd, only available since 5.18. Doesn't have to succeed
        ret = io_uring_register_ring_fd(m_ring);
        if (ret < 0 && ret != -EINVAL) {
            LOG_ERROR_RETURN(EINVAL, -1, "iouring: unable to register ring fd", ret);
        }

        // Register files. Init with sparse entries
        if (args.register_files && register_files_enabled()) {
            auto entries = new int[REGISTER_FILES_MAX_NUM];
            DEFER(delete[] entries);
            for (int i = 0; i < REGISTER_FILES_MAX_NUM; ++i) {
                entries[i] = REGISTER_FILES_SPARSE_FD;
            }
            ret = io_uring_register_files(m_ring, entries, REGISTER_FILES_MAX_NUM);
            if (ret != 0) {
                LOG_ERROR_RETURN(-ret, -1, "iouring: unable to register files, ", ERRNO(-ret));
            }
        }

        m_eventfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (m_eventfd < 0) {
            LOG_ERRNO_RETURN(0, -1, "iouring: failed to create eventfd");
        }

        if (args.is_master) {
            // Setup a multishot poll on master engine to watch the cancel_wait
            uint32_t poll_mask = evmap.translate_bitwisely(EVENT_READ);
            auto sqe = _get_sqe();
            if (!sqe) return -1;
            io_uring_prep_poll_multishot(sqe, m_eventfd, poll_mask);
            io_uring_sqe_set_data(sqe, this);
            ret = io_uring_submit(m_ring);
            if (ret <= 0) {
                LOG_ERROR_RETURN(-ret, -1, "iouring: fail to submit multishot poll, ", ERRNO(-ret));
            }
        } else {
            // Register cascading engine to eventfd
            if (io_uring_register_eventfd(m_ring, m_eventfd) != 0) {
                LOG_ERRNO_RETURN(0, -1, "iouring: failed to register cascading event fd");
            }
        }
        return 0;
    }


    template<typename T, typename...Ts>
    bool check_required_features(const io_uring_params& params, T f, Ts...fs) {
        return (params.features & f) && check_required_features(params, fs...);
    }
    bool check_required_features(const io_uring_params& params) {
        return true;
    }

    /**
     * @brief Get a SQE from ring, prepare IO, and wait for completion. Note all the SQEs are batch submitted
     *     later in the `wait_and_fire_events`.
     * @param timeout Timeout in usec. It could be 0 (immediate cancel), and -1 (most efficient way, no linked SQE).
     *     Note that the cancelling has no guarantee to succeed, it's just an attempt.
     * @param ring_flags The lowest 8 bits is for sqe.flags. The rest is reserved.
     * @retval Non negative integers for success, -1 for failure. If failed with timeout, errno will
     *     be set to ETIMEDOUT. If failed because of external interruption, errno will also be set accordingly.
     */
    template<typename Prep, typename... Args>
    int32_t async_io(Prep prep, Timeout timeout, uint32_t ring_flags, Args... args) {
        auto* sqe = _get_sqe(2); // Leave room for a linked timeout.
        if (sqe == nullptr)
            LOG_ERROR_RETURN(EBUSY, -1, "iouring: no SQE for an io_uring operation");
        prep(sqe, args...);
        return _async_io(sqe, timeout, ring_flags);
    }

    int32_t _async_io(io_uring_sqe* sqe, Timeout timeout, uint32_t ring_flags) {
        auto gen = m_generation;
        // Every wait below belongs to this ring's vCPU, including the waits
        // for trailing completions after success or interruption.
        SCOPED_PAUSE_WORK_STEALING;
        sqe->flags |= (uint8_t) (ring_flags & 0xff);
        ioCtx io_ctx(false, false);
        io_uring_sqe_set_data(sqe, &io_ctx);

        ioCtx timer_ctx(true, false);
        __kernel_timespec ts;
        auto usec = timeout.timeout_us();
        bool has_timer = usec < (uint64_t) std::numeric_limits<int64_t>::max();
        if (has_timer) {
            sqe->flags |= IOSQE_IO_LINK;
            ts = usec_to_timespec(usec);
            auto timer_sqe = io_uring_get_sqe(m_ring);
            if (unlikely(!timer_sqe)) {
                // The first SQE is still queued. Drop its link and stack pointer.
                *sqe = {};
                io_uring_prep_nop(sqe);
                LOG_ERROR_RETURN(EBUSY, -1, "iouring: no SQE for linked timeout");
            }
            io_uring_prep_link_timeout(timer_sqe, &ts, 0);
            io_uring_sqe_set_data(timer_sqe, &timer_ctx);
        }

        // Normal completion also drains both stack contexts: the timeout can
        // arrive before the I/O it cancels, or after a successful I/O. Wake
        // for every final CQE so either order can finish the wait below.
        io_ctx.draining = timer_ctx.draining = true;
        if (try_submit() < 0) return -1;
        if (m_args.eager_submit) {
            reap_events();
            if (io_ctx.done && (!has_timer || timer_ctx.done)) {
                thread_yield(); // to avoid starvation
                goto eager_done;
            }
        }

        do {
            photon::thread_sleep(-1);
        } while (errno == EOK &&
                 (!io_ctx.done || (has_timer && !timer_ctx.done)));

        if (likely(errno == EOK)) {
        eager_done:
            // Interrupted by `wait_and_fire_events`
            if (io_ctx.res < 0) {
                errno = -io_ctx.res;
                return -1;
            } else {
                // errno = 0;
                return io_ctx.res;
            }
        } else {
            // Interrupted by external user thread. Try to cancel the previous I/O
            ERRNO err_backup;
            if (gen != m_generation) {
                // reset() has re-created the ring (e.g. after fork). Our I/O
                // died with the old ring, so nothing refers to the stack
                // contexts anymore, and there is nothing to cancel.
                errno = err_backup.no;
                return -1;
            }
            sqe = _get_sqe();
            if (sqe == nullptr) {
                // Unable to cancel. Wait for the in-flight I/O (and its linked
                // timer) to complete, before the stack-allocated contexts go
                // out of scope.
                while (gen == m_generation &&
                       (!io_ctx.done || (has_timer && !timer_ctx.done)))
                    photon::thread_sleep(-1);
                errno = err_backup.no;
                return -1;
            }
            ioCtx cancel_ctx(true, false);
            cancel_ctx.draining = true;
            io_uring_prep_cancel(sqe, &io_ctx, 0);
            io_uring_sqe_set_data(sqe, &cancel_ctx);
            // The event loop may already be waiting for the I/O we need to cancel.
            submit_and_reap();
            // Wait until all in-flight CQEs referring to our stack contexts are
            // reaped, regardless of premature wake-ups (shutdown truncation,
            // external interrupts, or io/cancel CQEs arriving in different
            // reap batches). A generation change means reset() has dropped the
            // ring holding those CQEs, so they can never arrive.
            while (gen == m_generation &&
                   (!io_ctx.done || !cancel_ctx.done || (has_timer && !timer_ctx.done)))
                photon::thread_sleep(-1);
            errno = err_backup.no;
            return -1;
        }
    }

    int submit_and_reap() {
        for (;;) {
            auto cq_head = *m_ring->cq.khead;
            int ret = m_submit_wait_func(m_ring, nullptr);
            if (reap_events() < 0) return -1;
            // CQ overflow can reject submission before the kernel consumes any SQEs;
            // retry when the reaping has just freed CQ space.
            if (ret == -EBUSY && *m_ring->cq.khead != cq_head)
                continue;
            if (ret < 0)
                LOG_ERROR_RETURN(-ret, -1, "iouring: failed to submit I/O, ", ERRNO(-ret));

            // Retry short submissions. With SQPOLL the kernel consumes SQEs asynchronously.
            if (ret > 0 && !(m_ring->flags & IORING_SETUP_SQPOLL) && io_uring_sq_ready(m_ring))
                continue;
            return 0;
        }
    }

    int try_submit() {
        if (m_args.eager_submit) {
            int ret = io_uring_submit(m_ring);
            if (ret < 0)
                LOG_ERROR_RETURN(-ret, -1, "iouring: failed to io_uring_submit(), ", ERRNO(-ret));
        }
        return 0;
    }

    int wait_for_fd(int fd, uint32_t interests, Timeout timeout) override {
        if (unlikely(interests == 0))
            return 0;
        unsigned poll_mask = evmap.translate_bitwisely(interests);
        // The io_uring_prep_poll_add's return value is the same as poll(2)'s revents.
        int ret = async_io(&io_uring_prep_poll_add, timeout, 0, fd, poll_mask);
        if (ret < 0) {
            return -1;
        }
        if (ret & POLLNVAL) {
            LOG_ERRNO_RETURN(EINVAL, -1, "iouring: poll invalid argument");
        }
        return 0;
    }
    int add_interest(Event e) override {
        auto* sqe = _get_sqe();
        if (sqe == nullptr)
            return -1;

        bool one_shot = e.interests & ONE_SHOT;
        fdInterest fd_interest{e.fd, (uint32_t)evmap.translate_bitwisely(e.interests)};
        eventCtx event_ctx{e, one_shot, {false, true}};
        auto pair = m_event_contexts.emplace(fd_interest, event_ctx);
        if (!pair.second) {
            LOG_ERROR_RETURN(0, -1, "iouring: event has already been added");
        }

        if (one_shot) {
            io_uring_prep_poll_add(sqe, fd_interest.fd, fd_interest.interest);
        } else {
            io_uring_prep_poll_multishot(sqe, fd_interest.fd, fd_interest.interest);
        }
        io_uring_sqe_set_data(sqe, &pair.first->second.io_ctx);
        return try_submit();
    }

    int rm_interest(Event e) override {
        auto* sqe = _get_sqe();
        if (sqe == nullptr)
            return -1;

        fdInterest fd_interest{e.fd, (uint32_t)evmap.translate_bitwisely(e.interests)};
        auto iter = m_event_contexts.find(fd_interest);
        if (iter == m_event_contexts.end()) {
            LOG_ERROR_RETURN(0, -1, "iouring: event is either non-existent or one-shot finished");
        }

        io_uring_prep_poll_remove(sqe, (__u64) &iter->second.io_ctx);
        io_uring_sqe_set_data(sqe, nullptr);
        return try_submit();
    }

    ssize_t wait_for_events(void** data, size_t count, Timeout timeout) override {
        if (!(m_ring->flags & IORING_SETUP_SQPOLL) &&
            m_ring->sq.sqe_tail != *m_ring->sq.khead)
                io_uring_submit(m_ring);

        if (!io_uring_cq_has_overflow(m_ring)) {
            int ret = ::photon::wait_for_fd_readable(m_eventfd, timeout);
            if (ret < 0)
                return errno == ETIMEDOUT ? 0 : -1;
            uint64_t value;
            eventfd_read(m_eventfd, &value);
        }
        return reap_events(data, count);
    }

    // Return the number of events: the master counts wakeups. A cascading
    // engine counts only entries written to data[].
    ssize_t reap_events(void** data = nullptr, size_t count = 0) {
        size_t events = 0;
        for (;;) {
            if (!io_uring_cq_ready(m_ring)) {
                if (!io_uring_cq_has_overflow(m_ring)) break;
                int ret = io_uring_get_events(m_ring);
                if (ret < 0)
                    LOG_ERROR_RETURN(-ret, -1, "iouring: failed to flush CQ overflow, ", ERRNO(-ret));
                if (!io_uring_cq_ready(m_ring)) break;
            }
            auto cq_head = *m_ring->cq.khead;
            auto fired = reap_batch(data, count);
            if (fired < 0) return -1;
            events += fired;
            // A batch that consumed nothing is held back by a pending fd event.
            if (*m_ring->cq.khead == cq_head || (count && events) ||
                !io_uring_cq_has_overflow(m_ring)) break;
        }
        return events;
    }

    // Reaps one CQ batch and returns its event count as defined by reap_events.
    ssize_t reap_batch(void** data, size_t count) {
        io_uring_cqe* cqe;
        uint32_t head = 0, consumed = 0, events = 0;
        DEFER( io_uring_cq_advance(m_ring, consumed) );
        io_uring_for_each_cqe(m_ring, head, cqe) {
            consumed++;
            auto ctx = (ioCtx*) io_uring_cqe_get_data(cqe);
            if (!ctx) {
                // Own timeout doesn't have user data
                continue;
            }

            if (ctx == (ioCtx*) this) {
                // Triggered by cancel_wait
                eventfd_t val;
                eventfd_read(m_eventfd, &val);
                continue;
            }

            if (cqe->flags & IORING_CQE_F_NOTIF) {
                // The cqe for notify, corresponding to IORING_CQE_F_MORE
                if (unlikely(cqe->res != 0))
                    LOG_WARN("iouring: send_zc fall back to copying");
                assert(!ctx->is_event);
                ctx->done = true;
                photon::thread_interrupt(ctx->th_id, EOK);
                if (m_args.is_master) ++events;
                continue;
            }

            ctx->res = cqe->res;
            if (cqe->flags & IORING_CQE_F_MORE) {
                if (cqe->res & POLLERR) {
                    assert(ctx->is_event);
                    LOG_ERROR_RETURN(0, -1, "iouring: multi-shot poll got POLLERR");
                } else { continue; }
            }
            // No F_MORE from here on, i.e., the final CQE of this request
            ctx->done = true;
            if (!ctx->is_event) {
                if (!ctx->is_canceller && ctx->res == -ECANCELED) {
                    // An I/O was canceled because of:
                    // 1. IORING_OP_LINK_TIMEOUT. Leave the interrupt job to the linked timer later.
                    // 2. IORING_OP_POLL_REMOVE. The I/O is actually a polling.
                    // 3. IORING_OP_ASYNC_CANCEL. This OP is the superset of case 2.
                    ctx->res = -ETIMEDOUT;
                    if (!ctx->draining) continue;
                } else if (ctx->is_canceller && ctx->res == -ECANCELED) {
                    // The linked timer itself is also a canceller. The reasons it got cancelled could be:
                    // 1. I/O finished in time
                    // 2. I/O was cancelled by IORING_OP_ASYNC_CANCEL
                    if (!ctx->draining) continue;
                }
                photon::thread_interrupt(ctx->th_id, EOK);
                if (m_args.is_master) ++events;

            } else /* if (ctx->is_event) */ {

                if (events >= count) {
                    --consumed; // Leave this fd event for a caller with space.
                    break;
                }
                eventCtx* event_ctx = container_of(ctx, eventCtx, io_ctx);
                fdInterest fd_interest{event_ctx->event.fd, (uint32_t)evmap.translate_bitwisely(event_ctx->event.interests)};
                if (ctx->res != -ECANCELED)
                    data[events++] = event_ctx->event.data;
                if (ctx->res == -ECANCELED || event_ctx->one_shot)
                    m_event_contexts.erase(fd_interest);
            }
        }
        return events;
    }

    ssize_t wait_and_fire_events(uint64_t timeout) override {
        // Prepare own timeout
        if (timeout > (uint64_t) std::numeric_limits<int64_t>::max()) {
            timeout = std::numeric_limits<int64_t>::max();
        }

        auto ts = usec_to_timespec(timeout);
        if (m_submit_wait_func(m_ring, &ts) != 0) {
            return -1;
        }
        return reap_events();
    }

    int cancel_wait() override {
        if (eventfd_write(m_eventfd, 1) != 0) {
            LOG_ERRNO_RETURN(0, -1, "iouring: write eventfd failed");
        }
        return 0;
    }

    std::string_view get_engine_name() const override { return "iouring"; }

    static bool register_files_enabled() {
        return m_register_files_flag == 1;
    }

    int register_unregister_files(int fd, bool direction) {
        if (unlikely(!register_files_enabled())) {
            LOG_ERROR_RETURN(EINVAL, -1, "iouring: register_files not enabled");
        }
        if (unlikely(fd < 0)) {
            LOG_ERROR_RETURN(EINVAL, -1, "iouring: invalid fd to register/unregister");
        }
        if (unlikely(fd >= REGISTER_FILES_MAX_NUM)) {
            LOG_WARN("iouring: register fd exceeds max num, ignore ...");
            return 0;
        }
        if (direction) LOG_DEBUG("register", VALUE(fd)); else LOG_DEBUG("unregister", VALUE(fd));
        int value = direction ? fd : REGISTER_FILES_SPARSE_FD;
        int ret = io_uring_register_files_update(m_ring, fd, &value, 1);
        if (ret < 0) {
            LOG_ERROR_RETURN(-ret, -1, "iouring: register_files_update failed, ", VALUE(fd), ERRNO(-ret));
        }
        return 0;
    }

public:
    struct ioCtx {
        ioCtx(bool canceller, bool event) : is_canceller(canceller), is_event(event) {}
        photon::thread* th_id = photon::CURRENT;
        int32_t res = -1;
        bool is_canceller;
        bool is_event;
        // Set by reap_events when the final CQE of this request arrives.
        // Stack-allocated contexts in _async_io must not go out of scope
        // before this flag turns true -- the one exception is abandon(), which
        // releases callers without their completions and therefore requires
        // the reaper to be stopped first (see its contract).
        // No atomic needed, since a vCPU is
        // single OS thread and work stealing is paused during the wait.
        bool done = false;
        // A waiter draining stack contexts needs every final CQE to wake it.
        bool draining = false;
    };

    struct eventCtx {
        Event event;
        bool one_shot;
        ioCtx io_ctx;
    };

    struct fdInterest {
        int fd;
        uint32_t interest;

        bool operator==(const fdInterest& fi) const {
            return fi.fd == fd && fi.interest == interest;
        }
    };

    struct fdInterestHasher {
        size_t operator()(const fdInterest& key) const {
            auto ptr = (uint64_t*) &key;
            return std::hash<uint64_t>()(*ptr);
        }
    };

    io_uring_sqe* _get_sqe(unsigned required = 1) {
        if (likely(io_uring_sq_space_left(m_ring) >= required))
            return io_uring_get_sqe(m_ring);
        assert(required <= m_ring->sq.ring_entries);
        if (unlikely(required > m_ring->sq.ring_entries))
            LOG_ERROR_RETURN(EBUSY, nullptr, "iouring: submission queue too small");
        // Rounds to endure a CQ overflow by yielding before backing off.
        constexpr unsigned MAX_YIELDS = 10;
        unsigned blocked = 0;
        for (;;) {
            auto space = io_uring_sq_space_left(m_ring);
            auto cq_head = *m_ring->cq.khead;
            if (unlikely(submit_and_reap() < 0))
                return nullptr;
            if (likely(io_uring_sq_space_left(m_ring) >= required))
                return io_uring_get_sqe(m_ring);
            // Progress is either SQ space or consumed CQEs, which may let the kernel
            // consume SQEs it rejected for lack of CQ space.
            if (likely(io_uring_sq_space_left(m_ring) > space) ||
                likely(*m_ring->cq.khead != cq_head)) {
                blocked = 0;
                continue;
            }
            if (io_uring_cq_has_overflow(m_ring)) {
                // A pending fd event blocks inline reaping; only the pump coroutine's
                // wait_for_events may take it. Yield to it a few times, then back off
                // in case there is no pump.
                if (++blocked <= MAX_YIELDS) {
                    photon::thread_yield();
                } else {
                    if (blocked == MAX_YIELDS + 1)
                        LOG_ERROR("iouring: submission queue stalled on a CQ overflow; no pump is reaping this ring?");
                    photon::thread_usleep(1000);
                }
            } else if (m_ring->flags & IORING_SETUP_SQPOLL) {
                // SQPOLL consumes asynchronously. SQ_WAIT only waits for one free slot.
                ::sched_yield();
            } else {
                // Nothing else consumes SQEs, and submission was just tried.
                LOG_ERROR_RETURN(EBUSY, nullptr, "iouring: insufficient submission queue space");
            }
        }
    }

    // A null timeout requests submission without waiting or reserving a timer SQE.
    static int submit_wait_by_timer(io_uring* ring, __kernel_timespec* ts) {
        if (!ts) return io_uring_submit(ring);
        io_uring_sqe* sqe = io_uring_get_sqe(ring);
        if (!sqe) {
            LOG_ERROR_RETURN(EBUSY, -1, "iouring: submission queue is full");
        }
        io_uring_prep_timeout(sqe, ts, 1, 0);
        io_uring_sqe_set_data(sqe, nullptr);

        // Batch submit all SQEs
        int ret = io_uring_submit_and_wait(ring, 1);
        if (ret <= 0) {
            LOG_ERRNO_RETURN(0, -1, "iouring: failed to submit io")
        }
        return 0;
    }

    static int submit_wait_by_api(io_uring* ring, __kernel_timespec* ts) {
        if (!ts) return io_uring_submit(ring);
        // Batch submit all SQEs
        io_uring_cqe* cqe;
        int ret = io_uring_submit_and_wait_timeout(ring, &cqe, 1, ts, nullptr);
        if (ret < 0 && ret != -ETIME) {
            LOG_ERRNO_RETURN(0, -1, "iouring: failed to submit io");
        }
        return 0;
    }

    using SubmitWaitFunc = int (*)(io_uring* ring, __kernel_timespec* ts);
    static SubmitWaitFunc m_submit_wait_func;

    static void set_submit_wait_function() {
        // The submit_and_wait_timeout API is more efficient than setting up a timer and waiting for it.
        // But there is a kernel bug before 5.15, so choose appropriate function here.
        // See https://git.kernel.dk/cgit/linux-block/commit/?h=io_uring-5.17&id=228339662b398a59b3560cd571deb8b25b253c7e
        // and https://www.spinics.net/lists/stable/msg620268.html
        if (m_submit_wait_func)
            return;
        int result;
        if (kernel_version_compare("5.15", result) == 0 && result >= 0) {
            m_submit_wait_func = submit_wait_by_api;
        } else {
            m_submit_wait_func = submit_wait_by_timer;
        }
    }

    static void check_register_file_support() {
        if (m_register_files_flag >= 0)
            return;
        int result;
        if (kernel_version_compare("5.5", result) == 0 && result >= 0) {
            m_register_files_flag = 1;
            LOG_INFO("iouring: register_files is enabled");
        } else {
            m_register_files_flag = 0;
        }
    }

    static void check_cooperative_task_support() {
        if (m_cooperative_task_flag >= 0)
            return;
        int result;
        if (kernel_version_compare("5.19", result) == 0 && result >= 0) {
            m_cooperative_task_flag = 1;
        } else {
            m_cooperative_task_flag = 0;
        }
    }

    __kernel_timespec usec_to_timespec(int64_t usec) {
        int64_t sec = usec / 1000000LL;
        long long nsec = (usec % 1000000LL) * 1000LL;
        return {sec, nsec};
    }

    static const int QUEUE_DEPTH = 16384;
    static const int REGISTER_FILES_SPARSE_FD = -1;
    static const int REGISTER_FILES_MAX_NUM = 10000;
    iouring_args m_args;
    io_uring* m_ring = nullptr;
    int m_eventfd = -1;
    // Incremented by reset() each time the ring is re-created (e.g. after
    // fork), invalidating all in-flight requests of the old ring.
    uint64_t m_generation = 0;
    std::unordered_map<fdInterest, eventCtx, fdInterestHasher> m_event_contexts;
    static int m_register_files_flag;
    static int m_cooperative_task_flag;
};

int iouringEngine::m_register_files_flag = -1;

int iouringEngine::m_cooperative_task_flag = -1;

iouringEngine::SubmitWaitFunc iouringEngine::m_submit_wait_func = nullptr;

} // namespace

#ifndef PHOTON_IOURING_TEST_ENGINE_ONLY
// The ring behind an iouring_* entry point. Every one of them casts the engine it
// is handed to iouringEngine and dereferences it, so a wrong engine is not a wrong
// answer but a read through the wrong object layout -- it faults rather than fails.
// Both sources of that pointer are therefore identified here before either is cast:
//
// * `cee` non-null -- a cascading engine the caller built. CascadingEventEngine has
//   no get_engine_name() (that belongs to MasterEventEngine), so identity is RTTI,
//   which the build enables and which answers exactly: an epoll cascading engine
//   derives from the same two bases as iouringEngine does, so nothing about the
//   pointer distinguishes them -- only the object's own type does. Every in-tree
//   caller passes new_iouring_cascading_engine()'s.
// * `cee` null -- this vcpu's master engine, which is io_uring only if photon::init()
//   was asked for INIT_EVENT_IOURING *and* got it. Asking is not getting: init()
//   walks a recommended order and keeps the first engine that initializes, so the
//   mask a caller passed says nothing about what ended up running. Only the engine
//   knows, hence the name. master_event_engine itself is never null -- a vcpu starts
//   on NullEventEngine and returns to it (thread/thread.cpp), which answers with the
//   empty name.
//
// ENOSYS rather than EINVAL, so that "there is no io_uring here" stays tellable from
// the EINVAL these entry points report for a bad argument of their own -- e.g.
// iouring_register_files() answers EINVAL when the kernel has no fixed-file table,
// which is a different failure reached by a different route.
inline iouringEngine* get_ring(CascadingEventEngine* cee) {
    if (cee) {
        auto* ring = dynamic_cast<iouringEngine*>(cee);
        if (!ring)
            LOG_ERROR_RETURN(ENOSYS, nullptr, "iouring: the cascading engine given is not an io_uring one");
        return ring;
    }
    auto* mee = get_vcpu()->master_event_engine;
    auto name = mee->get_engine_name();
    // No engine at all is as unusable as the wrong one, but the remedy differs
    // (init() with any event engine, versus init() with INIT_EVENT_IOURING), so it
    // gets its own message. Both are errors here.
    if (name.empty())
        LOG_ERROR_RETURN(ENOSYS, nullptr, "iouring: no master event engine is installed on this vcpu, so there is no io_uring ring to use");
    if (name != "iouring")
        LOG_ERROR_RETURN(ENOSYS, nullptr, "iouring: this vcpu's master event engine is `, not io_uring", name);
    return static_cast<iouringEngine*>(mee);
}

ssize_t iouring_splice(int fd_in, int64_t off_in, int fd_out, int64_t off_out, unsigned int nbytes, uint64_t flags, Timeout timeout, CascadingEventEngine *cee) {
    uint32_t splice_flags = flags & 0xffffffff;
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_splice, timeout, ring_flags, fd_in, off_in, fd_out, off_out, nbytes, splice_flags);
}

ssize_t iouring_pread(int fd, void* buf, size_t count, off_t offset, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_read, timeout, ring_flags, fd, buf, count, offset);
}

ssize_t iouring_pwrite(int fd, const void* buf, size_t count, off_t offset, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_write, timeout, ring_flags, fd, buf, count, offset);
}

ssize_t iouring_preadv(int fd, const iovec* iov, int iovcnt, off_t offset, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_readv, timeout, ring_flags, fd, iov, iovcnt, offset);
}

ssize_t iouring_pwritev(int fd, const iovec* iov, int iovcnt, off_t offset, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_writev, timeout, ring_flags, fd, iov, iovcnt, offset);
}

ssize_t iouring_send(int fd, const void* buf, size_t len, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t io_flags = flags & 0xffffffff;
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_send, timeout, ring_flags, fd, buf, len, io_flags);
}

ssize_t iouring_send_zc(int fd, const void* buf, size_t len, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t io_flags = flags & 0xffffffff;
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_send_zc, timeout, ring_flags, fd, buf, len, io_flags, 0);
}

ssize_t iouring_sendmsg(int fd, const msghdr* msg, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t io_flags = flags & 0xffffffff;
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_sendmsg, timeout, ring_flags, fd, msg, io_flags);
}

ssize_t iouring_sendmsg_zc(int fd, const msghdr* msg, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t io_flags = flags & 0xffffffff;
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_sendmsg_zc, timeout, ring_flags, fd, msg, io_flags);
}

ssize_t iouring_recv(int fd, void* buf, size_t len, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t io_flags = flags & 0xffffffff;
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_recv, timeout, ring_flags, fd, buf, len, io_flags);
}

ssize_t iouring_recvmsg(int fd, msghdr* msg, uint64_t flags, Timeout timeout, CascadingEventEngine* cee) {
    uint32_t io_flags = flags & 0xffffffff;
    uint32_t ring_flags = flags >> 32;
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_recvmsg, timeout, ring_flags, fd, msg, io_flags);
}

int iouring_connect(int fd, const sockaddr* addr, socklen_t addrlen, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_connect, timeout, 0, fd, addr, addrlen);
}

int iouring_accept(int fd, sockaddr* addr, socklen_t* addrlen, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_accept, timeout, 0, fd, addr, addrlen, 0);
}

int iouring_fsync(int fd, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_fsync, timeout, 0, fd, 0);
}

int iouring_fdatasync(int fd, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_fsync, timeout, 0, fd, IORING_FSYNC_DATASYNC);
}

int iouring_open(const char* path, int flags, mode_t mode, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_openat, timeout, 0, AT_FDCWD, path, flags, mode);
}

int iouring_mkdir(const char* path, mode_t mode, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_mkdirat, timeout, 0, AT_FDCWD, path, mode);
}

int iouring_close(int fd, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->async_io(&io_uring_prep_close, timeout, 0, fd);
}

int32_t iouring_uring_cmd(int fd, uint32_t cmd_op, const void* cmd, size_t cmd_len, Timeout timeout, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    // The bound the header documents. Copying past sqe->cmd runs into the NEXT
    // sqe slot, which io_uring_submit then hands to the kernel as an unrelated
    // operation -- so refuse before entering async_io.
    size_t cap = ring->sqe_cmd_capacity();
    if (cmd_len > cap)
        LOG_ERROR_RETURN(EINVAL, -1, "iouring_uring_cmd: cmd_len ` exceeds this ring's `-byte sqe cmd area (needs setup_sqe128?)",
                         cmd_len, cap);
    return ring->async_io([fd, cmd_op, cmd, cmd_len](io_uring_sqe* sqe) {
        io_uring_prep_uring_cmd(sqe, cmd_op, fd);
        sqe->flags = 0;   // prep doesn't clear it and _async_io ORs onto it: a
                          // reused sqe slot could carry a stale IOSQE_IO_LINK
        memcpy(sqe->cmd, cmd, cmd_len);
    }, timeout, 0);
}

void iouring_abandon(CascadingEventEngine* cee) {
    if (!cee)
        LOG_ERROR_RETURN(EINVAL, , "iouring_abandon: null cascading engine");
    // cee is non-null, so get_ring identifies it and never falls back to this
    // vcpu's master engine -- which abandon() must not touch, since its callers
    // park on a dedicated ring.
    auto* ring = get_ring(cee);
    if (!ring) return;
    ring->abandon();
}

bool iouring_register_files_enabled() {
    return iouringEngine::register_files_enabled();
}

int iouring_register_files(int fd, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->register_unregister_files(fd, true);
}

int iouring_unregister_files(int fd, CascadingEventEngine* cee) {
    auto* ring = get_ring(cee);
    if (!ring) return -1;
    return ring->register_unregister_files(fd, false);
}

void* new_iouring_event_engine(iouring_args args) {
    LOG_INFO("Init event engine: iouring ",
        make_named_value("is_master",     args.is_master),
        make_named_value("setup_sqpoll",  args.setup_sqpoll),
        make_named_value("setup_sq_aff",  args.setup_sq_aff),
        make_named_value("setup_sqe128",  args.setup_sqe128),
        make_named_value("register_files", args.register_files),
        make_named_value("queue_depth",   args.queue_depth),
        make_named_value("sq_thread_cpu", args.sq_thread_cpu));
    auto uring = NewObj<iouringEngine>() -> init(args);
    if (args.is_master) return uring;
    CascadingEventEngine* c = uring;
    return c;
}
#endif

}
