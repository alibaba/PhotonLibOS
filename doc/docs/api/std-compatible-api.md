---
sidebar_position: 7
toc_max_heading_level: 4
---

# std-compatible API

Use `<photon/thread/std-compat.h>` to port code that uses C++ threads and
synchronization to Photon coroutines. Initialize Photon before running the
example. A single vCPU is enough. The optional work pool distributes newly
created coroutines across vCPUs.

### Porting existing code

Change the thread, mutex and condition variable types to their `photon_std`
counterparts. You can keep standard RAII lock templates. The underlying
mutex determines how contention is handled.

```cpp
#include <photon/thread/std-compat.h>

void example() {
    photon_std::mutex mu;
    photon_std::condition_variable cv;
    bool ready = false;
    photon_std::thread producer([&] {
        std::lock_guard<photon_std::mutex> guard(mu);
        ready = true;
        cv.notify_one();
    });

    {
        std::unique_lock<photon_std::mutex> lock(mu);
        cv.wait(lock, [&] { return ready; });
    }
    producer.join();
}
```

### Supported types

- `thread`, `mutex`, `timed_mutex`, `recursive_mutex`, `recursive_timed_mutex`
- `condition_variable`, `lock_guard`, `unique_lock`, `shared_lock`, `scoped_lock` (C++17)
- `shared_mutex` and `shared_timed_mutex` use Photon `qrwlock`. A new reader can
  pass a queued writer. Use Photon `rwlock` for starvation prevention.
- `promise<T>` and `future<T>` are move-only and support one consumer.
  A timeout leaves the future valid. `get()` consumes the result or stored
  exception. Abandoning an unsatisfied promise wakes its consumer with
  `broken_promise`. Concurrent waits on one future are unsupported.

### Interruption and ownership

Blocking lock acquisition, future waits and sleeps retry an ordinary
`EINTR` with the original deadline. A timed lock returns false on timeout.
A nonpositive lock duration requests one immediate try. A nonpositive
`sleep_for()` or an expired `sleep_until()` yields once to other coroutines.
The Photon-specific
`lock(Timeout)` overload retains the native interruptible behavior and
integer return convention.

A condition-variable wait requires an owning lock. It treats `EINTR` as a
spurious wakeup. Use a predicate to recheck the condition. During
`thread_shutdown`, blocking synchronization reports `EPERM` through
`std::system_error`. A condition variable reacquires the mutex before
reporting shutdown, so a holder must still release the mutex. If a
notification has already made the waiter runnable and shutdown does
not interrupt the relock, the wait can succeed. A ready result or an
immediately available lock may also succeed without parking.
Catch cancellation inside the coroutine before it leaves the thread entry
function. As with `std::thread`, join or detach all joinable threads.

Rebuild the library and callers together when updating these wrappers.
The layout of promise, future and the native standard-thread awaiter changed.

### Supported Functions

- `this_thread::yield()`
- `this_thread::get_id()`
- `this_thread::sleep_for()`
- `this_thread::sleep_until()`

### Extended Functions

- `work_pool_init` Create a global [WorkPool](vcpu-and-multicore#2-use-workpool)
- `work_pool_fini` Destroy the WorkPool
- `this_thread::migrate()` Migrate current thread to another vCPU in the WorkPool

### Example Code

```cpp
int main() {
	photon::init(event_engine, io_engine);
	DEFER(photon::fini());

	photon_std::work_pool_init(8, event_engine, io_engine);
	DEFER(photon_std::work_pool_fini());
}
```
