#pragma once

#include <photon/thread/thread.h>
#include <photon/common/utility.h>

namespace photon {

class throttle {
protected:
    photon::semaphore sem;
    // Serialize overdue requests across refill timeouts.
    photon::mutex m_turn{0};
    uint64_t last_retrieve = 0;
    uint64_t m_limit = -1ULL;
    uint64_t m_limit_per_slice = -1ULL;
    uint64_t m_time_window;
    uint64_t m_time_window_per_slice;
    uint64_t m_slice_num;

    void try_signal() {
        auto duration = photon::now - last_retrieve;
        if (duration > m_time_window) duration = m_time_window;
        if (duration >= m_time_window_per_slice) {
            auto free = m_limit_per_slice * (duration / m_time_window_per_slice);
            auto current = photon::sat_sub(m_limit, sem.count());
            if (current < free) {
                free = current;
            }
            sem.signal(free);
            last_retrieve = photon::now;
        }
    }

public:
    /**
     * @param limit -1ULL means no limit, 0 means lowest speed (hang)
     */
    explicit throttle(uint64_t limit, uint64_t time_window = 1000ULL * 1000,
             uint64_t slice = 100) : m_slice_num(slice) {
        update(limit);
        // Equals to DIV_ROUND_UP
        m_time_window_per_slice = photon::sat_add(time_window, (m_slice_num - 1)) / m_slice_num;
        m_time_window = m_time_window_per_slice * m_slice_num;
        for (auto& each: m_starving_slice_num) each = 0;
        int i = 0;
        for (auto& each: m_starving_slice_percent) each = get_starving_percent(Priority(i++));
        sem.signal(m_limit);
    }

    enum class Priority {
        High,
        Medium,
        Low,
        NumPriorities,
    };

    void update(uint64_t limit) {
        // Equals to DIV_ROUND_UP
        m_limit_per_slice = photon::sat_add(limit, (m_slice_num - 1)) / m_slice_num;
        m_limit = m_limit_per_slice * m_slice_num;
    }

    int consume(uint64_t amount, Priority prio = Priority::High) {
        uint64_t fulfil_percent = get_fulfill_percent(prio);
        uint64_t starving_percent = m_starving_slice_percent[int(prio)];

        // TODO: Handle the situation when throttle limit is extremely low
        assert(amount < m_limit);

        if (!amount) return 0;
        // Allow competing requests a refill budget equal to our own.
        // Count only timeouts after admission, not priority delays.
        uint64_t budget = m_limit_per_slice
            ? 2 * (1 + (amount - 1) / m_limit_per_slice) : UINT64_MAX;
        while (true) {
            // update() can shrink the bucket while a request is asleep.
            // Leave both queues until the request fits again.
            if (unlikely(amount > m_limit)) {
                if (photon::thread_usleep(m_time_window_per_slice) != 0)
                    return -1;
                continue;
            }
            try_signal();
            auto& starving_slice_num = m_starving_slice_num[int(prio)];
            if (starving_slice_num * 100 > m_slice_num * starving_percent) {
                starving_slice_num = 0;
            } else if (sem.count() * 100 < m_limit * fulfil_percent) {
                if (photon::thread_usleep(m_time_window_per_slice) != 0)
                    return -1;
                ++starving_slice_num;
                continue;
            }

            // Normal requests still compete by slice. Once overdue, keep
            // the turn until enough tokens accumulate or we are interrupted.
            locker<mutex> turn(m_turn, 0);
            if (!budget || m_turn.locked()) {
                if (turn.lock(false) < 0) return -1;
                if (unlikely(amount > m_limit)) continue;
                try_signal();
            }
            while (true) {
                int ret = sem.wait_interruptible(amount, m_time_window_per_slice);
                if (ret == 0 || errno != ETIMEDOUT) return ret;
                if (budget) {
                    --budget;
                    break;
                }
                if (unlikely(amount > m_limit)) break;
                try_signal();
            }
        }
    }

    int try_consume(uint64_t amount) {
        if (!amount) return 0;
        if (m_turn.lock(0) < 0) return -1;
        DEFER(m_turn.unlock());
        try_signal();
        return sem.wait(amount, 0);
    }

    void restore(uint64_t amount) {
        auto free = amount;
        auto current = photon::sat_sub(m_limit, sem.count());
        if (current < free) free = current;
        sem.signal(free);
    }

protected:
    // High priority is actually realtime
    static uint64_t get_fulfill_percent(Priority prio) {
        assert(prio < Priority::NumPriorities);
        switch (prio) {
            case Priority::Low:
                return 60;
            case Priority::Medium:
                return 30;
            case Priority::High:
            default:
                return 0;
        }
    }

    static uint64_t get_starving_percent(Priority prio) {
        assert(prio < Priority::NumPriorities);
        switch (prio) {
            case Priority::Low:
                return 20;
            case Priority::Medium:
                return 10;
            case Priority::High:
            default:
                return 0;
        }
    }

    uint64_t m_starving_slice_num[int(Priority::NumPriorities)] = {};
    uint64_t m_starving_slice_percent[int(Priority::NumPriorities)] = {};
};
}  // namespace photon
