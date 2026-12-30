---
sidebar_position: 4
toc_max_heading_level: 4
---

# Lock and Synchronization

- Multiple coroutines in the same OS thread have no visibility issues with each other. 
For example, if multiple coroutines modify variables inside a thread at the same time, we don't need to use atomic 
variables, and there is no need to pay attention to memory order.

- But sync primitives are still needed, because locks are needed to protect variables from being modified by 
other coroutines, if the lock owner might have a chance to yield its CPU.

- All Photon's synchronization primitives are thead-safe, including the `thread_interrupt` API we introduced before.

### Namespace

`photon::`

### Headers

`<photon/thread/thread.h>`

### API

#### mutex

```cpp
class mutex {
public:
    int lock(Timeout timeout = {});
    int try_lock();
    void unlock();
}
```

:::note
The default value of Timeout is -1UL (microseconds), which means forever.
:::

```cpp
// For seq_mutex, threads are guaranteed to get the lock in FIFO order, when there's contention
class seq_mutex : public mutex {
};
```

#### spinlock

```cpp
class spinlock {
public:
    int lock();
    int try_lock();
    void unlock();
};
```

#### scoped_lock

```cpp
using scoped_lock = locker<mutex>;
```

#### condition_variable

```cpp
class condition_variable {
public:
    int wait(mutex* m, Timeout timeout = {});
    int wait(mutex& m, Timeout timeout = {});

    int wait(spinlock* m, Timeout timeout = {});
    int wait(spinlock& m, Timeout timeout = {});

    int wait(scoped_lock& lock, Timeout timeout = {});
    int wait_no_lock(Timeout timeout = {});
    
    thread* notify_one();
    int notify_all();
};
```

#### semaphore

```cpp
class semaphore {
public:
    explicit semaphore(uint64_t count = 0, bool in_order_resume = true);
    /**
     * @brief Retry interrupts except ESHUTDOWN and ETIMEDOUT, keeping the deadline.
     */
    int wait(uint64_t count, Timeout timeout = {});
    /**
     * @brief Subtract count.
     * @return 1) Count is successfully subtracted (might have been waited). Returns 0.
     *         2) Count is not enough until timeout. Returns -1, errno is set to ETIMEDOUT.
     *         3) Interrupted by another thread before timeout. Returns -1, errno is decided by the interrupter.
     */
    int wait_interruptible(uint64_t count, Timeout timeout = {});
    /**
     * @brief Add count. Does not require Photon environment, can be invoked in any std thread.
     */
    int signal(uint64_t count);
    uint64_t count() const;
};
```

#### rwlock

```cpp
class rwlock {
public:
    int lock(int mode, Timeout timeout = {});	// mode: RLOCK / WLOCK
    int unlock();
};
```

`rwlock` prevents starvation of queued readers and writers. The last holder
reserves the lock for the first writer or for a group of consecutive readers
at the head of the queue. A later reader cannot pass a queued writer, and a
later writer cannot take the lock from a reader that has yet to resume.
Readers in a group may run in any order.

Progress assumes holders release the lock and the scheduler runs the selected
waiters. A timeout or interrupt can remove a pending request. Queue order
does not impose a wall-clock bound on acquisition latency.

#### qrwlock

`qrwlock` favors throughput on read-heavy workloads. It accepts the same
`RLOCK` and `WLOCK` modes, and supports `try_lock(mode)`. New arrivals may
pass queued waiters. Unlock normally wakes one writer if any are queued,
otherwise it wakes the readers. A wakeup only offers another chance to
acquire the lock. Under sustained read traffic a writer can repeatedly
lose that race. Use `rwlock` when both sides need starvation prevention.

## All Synchronization Primitives

| Primitive | Notes |
|-----------|-------|
| `spinlock` | Exponential backoff |
| `ticket_spinlock` | FIFO ordering, no starvation |
| `mutex` | CAS, bounded yield retries, then a wait queue |
| `recursive_mutex` | Re-entrant mutex |
| `seq_mutex` | FIFO mutex |
| `condition_variable` | Extends `waitq`, supports predicate-based wait |
| `semaphore` | Counting, with out-of-order resume option |
| `rwlock` | Ordered handoff for readers and writers |
| `qrwlock` | Optimized for read-heavy workloads without starvation prevention |
| `locker<M>` / `SCOPED_LOCK` | RAII lock guard for any lock type |

## Implementation Notes

### mutex

`mutex::lock()` checks the owner before the first CAS and during the
first half of its yield retries. In the remaining retries it attempts
the CAS directly to catch short releases under contention. The default
budget is still 100 yields. The final attempt and queue insertion share
the same lock with successor selection. Once the waiter is on both the wait
queue and its vCPU's sleep queue, it can release the queue lock before
switching stacks. The sleep queue keeps it on the original vCPU.

By default, unlock assigns ownership to the first queued waiter before
making it runnable. With `contending=true`, unlock clears the owner and
the woken waiter must compete again.

### qrwlock

One atomic word tracks ownership, registered waiters and references to
the wait queues. A contender registers before retrying under its queue
lock. It checks the original deadline before each new sleep.

With both owners and waiters present, the lock reserves a reference for
the final unlock. At the limit of 65,536 readers it reserves one more
for the first reader slot to reopen. The last waiter to leave cancels
only reservations for releases that have yet to happen.

An unlock that needs to wake waiters keeps its reference while selecting
and pinning them. New owners can acquire the lock during selection.
Destruction waits for outstanding references. The releaser drops its
reference before notifying the detached waiters, so destruction never
has to wait for an event engine call.

The state encoding changed. Rebuild the library and all code sharing a
`qrwlock` together, including callers using the inline fast paths.

### Notifications and permits

A condition variable notification can return immediately if the atomic
queue head is null. A waiter joins the queue before publishing `SLEEPING`.
For a nonempty queue the notifier rereads the head under the queue lock
before accessing the waiter.

A condition variable broadcast and a semaphore signal select eligible
waiters under the queue lock. An interrupt or timeout can claim a waiter
first. If the selector cannot lock that thread, it drops the queue lock
before retrying. A condition variable waiter still reacquires its original
lock before returning.

A semaphore remembers early signals. A single waiter can call
`wait(n)` to collect `n` completions, including signals from native
threads. The queue lock protects both the balance and admission. An
immediate wait subtracts under that lock. For a queued request, the
sender deducts the permits and releases the lock before publishing the
wakeup. The recipient can return without competing for the permits again.

By default, queued requests receive grants in FIFO order. A new request
cannot spend the balance while the head waits for a larger amount.
`count()` reports unassigned permits, so a positive value does not
guarantee a successful `wait(1, 0)`. Grants in flight are already excluded.
A zero or expired timeout checks once without queuing or yielding.
The scheduler may run recipients in a different order. With few permits,
the selected vCPU's scheduling latency can limit throughput.

A request that can never be satisfied can hold up the entire queue. Use
`semaphore(initial, false)` if smaller requests must be able to pass it.
In that mode both queued and newly arriving requests can use the balance
and a large request can starve.

If an interrupt or timeout removes a waiter first, it consumes nothing.
An ordered waiter leaving the queue rechecks its followers. A completed
grant survives a later interrupt or a delay past the deadline. A plain
`thread_interrupt(th, -1)` gives no grant and makes the waiter retry.

The public signatures are unchanged. Rebuild the library and all callers
together because the inline signal path and internal locking have changed.

### Remote wakeups

Consecutive selected waiters on the same vCPU share one queue insertion
critical section. No delivery waits for a future notification. The idler
checks the standby queue and marks entry to its event engine under the
same queue lock. If a remote wakeup arrives first, the idler skips the
blocking wait. Otherwise the sender sees the armed engine and calls
`cancel_wait()` after releasing the queue lock. An explicit interrupt of
a remote sleeper and a migration use the same handshake. A zero-timeout
I/O probe never arms the engine. Skipping a blocking wait leaves the I/O
probe budget intact.

If a remote batch starts with a synchronization wake (reason `-1`) and
the vCPU goes idle before its next I/O probe, the idler checks for a quick
handoff back. It does so only with sleepers and no finite timer. Each
vCPU shares 128 checks across a burst, including successful checks. Once
the budget runs out, the idler goes directly to the normal blocking wait
protocol. A gap of at least 1 ms between eligible attempts restores the
budget. This limits busy waiting during sustained traffic. A short burst
can still delay the next I/O poll by up to 128 pause instructions and
their associated checks.

An interrupt of a READY thread preserves an existing nonzero wake reason.
The interrupt and the next sleep serialize on the thread lock. Each yield
clears the previous reason before publishing READY. Applications must
finish remote notifications before tearing down the target event engine.

### Asymmetric spinlock

The spinlock used inside the scheduler is optimized for the foreground vCPU accessing its own run queue (single atomic store) versus a background vCPU trying to migrate threads in (must check both flags).

### Work stealing

Optional cross-vCPU load balancing, enabled via the flags `VCPU_ENABLE_ACTIVE_WORK_STEALING` and `VCPU_ENABLE_PASSIVE_WORK_STEALING`. Stealers scan other vCPUs' standby queue and run queue.
