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

#include <photon/io/fd-events.h>
#include <inttypes.h>
#include <unistd.h>
#include <vector>
#include <sys/event.h>
#include <photon/common/alog.h>
#include "events_map.h"
#include "reset_handle.h"

namespace photon {

constexpr static EventsMap<EVUnderlay<EVFILT_READ, EVFILT_WRITE, EVFILT_EXCEPT>>
    evmap;

class KQueue : public MasterEventEngine, public CascadingEventEngine, public ResetHandle {
public:
    struct InFlightEvent {
        uint32_t interests = 0;
        void* reader_data;
        void* writer_data;
        void* error_data;
    };
    // Darwin does not allow mixing kevent and kevent64 on the same kqueue.
    struct kevent64_s _events[32];
    int _kq = -1;
    uint32_t _n = 0;    // # of events to submit
    struct timespec _tm = {0, 0};  // used for poll

    int init() {
        if (_kq >= 0)
            LOG_ERROR_RETURN(EALREADY, -1, "already init-ed");

        _kq = kqueue();
        if (_kq < 0)
            LOG_ERRNO_RETURN(0, -1, "failed to create kqueue()");

        if (enqueue(_kq, EVFILT_USER, EV_ADD | EV_CLEAR, 0, nullptr, true) < 0) {
            DEFER({ close(_kq); _kq = -1; });
            LOG_ERRNO_RETURN(0, -1, "failed to setup self-wakeup EVFILT_USER event by kevent64()");
        }
        return 0;
    }

    int reset() override {
        LOG_INFO("Reset event engine: kqueue");
        _kq = -1;                   // kqueue fd is not inherited from the parent process
        _inflight_events.clear();   // reset members
        _n = 0;
        _tm = {0, 0};
        return init();              // re-init
    }

    ~KQueue() override {
        LOG_INFO("Finish event engine: kqueue");
        // if (_n > 0) LOG_INFO(VALUE(_events[0].ident), VALUE(_events[0].filter), VALUE(_events[0].flags));
        // assert(_n == 0);
        if (_kq >= 0)
            close(_kq);
    }

    int do_kevent(const struct kevent64_s* changelist, int nchanges,
                  struct kevent64_s* eventlist, int nevents,
                  uint64_t timeout, int ntry = 5) {
        // A zero timespec can still arm a timer and block in XNU's kqueue_scan.
        // Busy vCPUs must return immediately when the queue is empty.
        auto flags = timeout ? KEVENT_FLAG_NONE : KEVENT_FLAG_IMMEDIATE;
        struct timespec tm;
        tm.tv_sec = timeout / 1000000;
        tm.tv_nsec = (timeout % 1000000) * 1000;
        int ret;
        for (int i = 1; i <= ntry; ++i) {
            ret = kevent64(_kq, changelist, nchanges, eventlist, nevents, flags, timeout ? &tm : nullptr);
            if (likely(ret >= 0)) return ret;
            LOG_ERROR("failed to call kevent64(`, `)", VALUE(nchanges), VALUE(nevents), ERRNO());
            usleep(100 * 1000);
        }
        return ret;
    }

    int enqueue(int fd, short event, uint16_t action, uint32_t event_flags, void* udata, bool immediate = false) {
        // LOG_INFO("enqueue _kq: `, fd: `, event: `, action: `", _kq, fd, event, action);
        assert(_n < LEN(_events));
        auto entry = &_events[_n++];
        EV_SET64(entry, fd, event, action, event_flags, 0, (uintptr_t)udata, 0, 0);
        if (immediate || _n == LEN(_events)) {
<<<<<<< HEAD
            int ret = kevent(_kq, _events, _n, nullptr, 0, nullptr);
            if (ret < 0)
                LOG_ERRNO_RETURN(0, -1, "failed to submit events with kevent()");
            _n = 0;
=======
            DEFER(_n = 0);
            return do_kevent(_events, _n, nullptr, 0, 0);
>>>>>>> c71b418 ([Backport][0.9 to 0.8] | | fix(kqueue): avoid timed waits during zero-timeout I/O polls (#1828) (#1836) (#1840) (#1847))
        }
        return 0;
    }

    int wait_for_fd(int fd, uint32_t interests, uint64_t timeout) override {
        if (unlikely(interests == 0))
            return 0;
        short ev = (interests == EVENT_READ) ? EVFILT_READ : EVFILT_WRITE;
        enqueue(fd, ev, EV_ADD | EV_ONESHOT, 0, CURRENT);
        int ret = thread_usleep(timeout);
        ERRNO err;
        if (ret == -1 && err.no == EOK) {
            return 0;  // event arrived
        }

        // enqueue(fd, ev, EV_DELETE, 0, CURRENT, true); // immediately
        errno = (ret == 0) ? ETIMEDOUT : err.no;
        return -1;
    }

    ssize_t wait_and_fire_events(uint64_t timeout = -1) override {
        ssize_t nev = 0;

    again:
<<<<<<< HEAD
        int ret = kevent(_kq, _events, _n, _events, LEN(_events), &tm);
        if (ret < 0)
            LOG_ERRNO_RETURN(0, -1, "failed to call kevent()");
=======
        int ret = do_kevent(_events, _n, _events, LEN(_events), timeout);
        if (ret < 0) return ret;
>>>>>>> c71b418 ([Backport][0.9 to 0.8] | | fix(kqueue): avoid timed waits during zero-timeout I/O polls (#1828) (#1836) (#1840) (#1847))

        _n = 0;
        for (int i = 0; i < ret; ++i) {
            if (_events[i].filter == EVFILT_USER) continue;
            auto th = (thread*) _events[i].udata;
            if (th) {
                thread_interrupt(th, EOK);
                ++nev;
            }
        }
<<<<<<< HEAD
        if (ret == (int) LEN(_events)) {  // there may be more events
            tm.tv_sec = tm.tv_nsec = 0;
=======
        if (ret == (int)LEN(_events)) {  // there may be more events
            timeout = 0;
>>>>>>> c71b418 ([Backport][0.9 to 0.8] | | fix(kqueue): avoid timed waits during zero-timeout I/O polls (#1828) (#1836) (#1840) (#1847))
            goto again;
        }
        return nev;
    }

    int cancel_wait() override {
<<<<<<< HEAD
        enqueue(_kq, EVFILT_USER, EV_ONESHOT, NOTE_TRIGGER, nullptr, true);
        return 0;
=======
        // cannot call `enqueue` directly since it will be called from another vCPU.
        // directly use kqueue to submit event, which is safe.
        // as same as `enqueue(_kq, EVFILT_USER, EV_ONESHOT, NOTE_TRIGGER, nullptr, true)`
        struct kevent64_s entry;
        EV_SET64(&entry, _kq, EVFILT_USER, EV_ONESHOT, NOTE_TRIGGER, 0, 0, 0, 0);
        return do_kevent(&entry, 1, nullptr, 0, 0);
>>>>>>> c71b418 ([Backport][0.9 to 0.8] | | fix(kqueue): avoid timed waits during zero-timeout I/O polls (#1828) (#1836) (#1840) (#1847))
    }

    // This vector is used to filter invalid add/rm_interest requests which may affect kevent's
    // functionality.
    std::vector<InFlightEvent> _inflight_events;
    int add_interest(Event e) override {
        if (e.fd < 0)
            LOG_ERROR_RETURN(EINVAL, -1, "invalid file descriptor ", e.fd);
        if ((size_t)e.fd >= _inflight_events.size())
            _inflight_events.resize(e.fd * 2 + 2);
        auto& entry = _inflight_events[e.fd];
        if (e.interests & entry.interests) {
            if (((e.interests & entry.interests & EVENT_READ) &&
                 (entry.reader_data != e.data)) ||
                ((e.interests & entry.interests & EVENT_WRITE) &&
                 (entry.writer_data != e.data)) ||
                ((e.interests & entry.interests & EVENT_ERROR) &&
                 (entry.error_data != e.data))) {
                LOG_ERROR_RETURN(EALREADY, -1, "conflicted interest(s)");
            }
        }
        entry.interests |= e.interests;
        if (e.interests & EVENT_READ) entry.reader_data = e.data;
        if (e.interests & EVENT_WRITE) entry.writer_data = e.data;
        if (e.interests & EVENT_ERROR) entry.error_data = e.data;
        if (e.interests & EVENT_READ) {
            int ret = enqueue(e.fd, evmap.UNDERLAY_EVENT_READ, EV_ADD, 0, e.data, true);
            if (ret < 0) return ret;
        }
        if (e.interests & EVENT_WRITE) {
            int ret = enqueue(e.fd, evmap.UNDERLAY_EVENT_WRITE, EV_ADD, 0, e.data, true);
            if (ret < 0) return ret;
        }
        if (e.interests & EVENT_ERROR) {
            int ret = enqueue(e.fd, evmap.UNDERLAY_EVENT_ERROR, EV_ADD, 0, e.data, true);
            if (ret < 0) return ret;
        }
        return 0;
    }

    int rm_interest(Event e) override {
        if (e.fd < 0 || (size_t)e.fd >= _inflight_events.size())
            LOG_ERROR_RETURN(EINVAL, -1, "invalid file descriptor ", e.fd);
        auto& entry = _inflight_events[e.fd];
        auto intersection = e.interests & entry.interests &
                            (EVENT_READ | EVENT_WRITE | EVENT_ERROR);
        if (intersection == 0) return 0;
        entry.interests ^= intersection;
        if (e.interests & EVENT_READ) entry.reader_data = nullptr;
        if (e.interests & EVENT_WRITE) entry.writer_data = nullptr;
        if (e.interests & EVENT_ERROR) entry.error_data = nullptr;
        if (intersection & EVENT_READ) {
            int ret = enqueue(e.fd, evmap.UNDERLAY_EVENT_READ, EV_DELETE, 0, e.data, true);
            if (ret < 0) return ret;
        }
        if (intersection & EVENT_WRITE) {
            int ret = enqueue(e.fd, evmap.UNDERLAY_EVENT_WRITE, EV_DELETE, 0, e.data, true);
            if (ret < 0) return ret;
        }
        if (intersection & EVENT_ERROR) {
            int ret = enqueue(e.fd, evmap.UNDERLAY_EVENT_ERROR, EV_DELETE, 0, e.data, true);
            if (ret < 0) return ret;
        }
        return 0;
    }

    ssize_t wait_for_events(void** data,
            size_t count, uint64_t timeout = -1) override {
        int ret = get_vcpu()->master_event_engine->wait_for_fd_readable(_kq, timeout);
        if (ret < 0) return errno == ETIMEDOUT ? 0 : -1;
        if (count > LEN(_events))
            count = LEN(_events);
<<<<<<< HEAD
        ret = kevent(_kq, _events, _n, _events, count, &_tm);
=======
        ret = do_kevent(_events, _n, _events, count, 0);
>>>>>>> c71b418 ([Backport][0.9 to 0.8] | | fix(kqueue): avoid timed waits during zero-timeout I/O polls (#1828) (#1836) (#1840) (#1847))
        if (ret < 0)
            LOG_ERRNO_RETURN(0, -1, "failed to call kevent64()");

        _n = 0;
        assert(ret <= (int) count);
        for (int i = 0; i < ret; ++i) {
            data[i] = (void*)_events[i].udata;
        }
        return ret;
    }
};

__attribute__((noinline))
KQueue* new_kqueue_engine() {
    LOG_INFO("Init event engine: kqueue");
    return NewObj<KQueue>()->init();
}

MasterEventEngine* new_kqueue_master_engine() {
    return new_kqueue_engine();
}

CascadingEventEngine* new_kqueue_cascading_engine() {
    return new_kqueue_engine();
}


} // namespace photon
