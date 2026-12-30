---
sidebar_position: 7
toc_max_heading_level: 4
---

# std 兼容 API

引入 `<photon/thread/std-compat.h>`，即可逐步把使用 C++ 线程和同步原语的代码改成 Photon 协程。运行示例前先初始化 Photon。单个 vCPU 就能运行，也可以通过 WorkPool 将新协程分配到多个 vCPU。

### 迁移已有代码

把线程、互斥锁和条件变量换成 `photon_std` 下的对应类型。标准库的 RAII 锁模板可以保留，发生竞争时由底层互斥锁决定如何等待。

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

### 支持的类型

- `thread`、`mutex`、`timed_mutex`、`recursive_mutex`、`recursive_timed_mutex`
- `condition_variable`、`lock_guard`、`unique_lock`、`shared_lock` 以及 C++17 的 `scoped_lock`
- `shared_mutex` 和 `shared_timed_mutex` 使用 Photon `qrwlock`。新来的读者可以越过排队的写者。若要求读写双方都能取得进展，请使用 Photon `rwlock`。
- `promise<T>` 和 `future<T>` 只能移动，支持单个消费者。等待超时后可继续等待。`get()` 消费结果或已保存的异常。生产者销毁尚未赋值的 promise 时，等待者会被唤醒，调用 `get()` 会收到 `broken_promise`。不支持并发等待同一个 future。

### 中断和锁所有权

等锁、等待 future 和睡眠遇到普通 `EINTR` 时会按原截止时间重试。定时加锁遇到超时返回 false，等待时长非正时只立即尝试一次。若 `sleep_for()` 的时长非正或 `sleep_until()` 的截止时间已过，当前协程会主动让出一次执行权。显式传入 Photon `Timeout` 的 `lock(Timeout)` 扩展保留原生可中断语义和整数返回约定。

等待条件变量需要已持有的锁。普通 `EINTR` 按虚假唤醒处理，建议用谓词重新判断条件。阻塞中的同步操作收到 `thread_shutdown` 关闭请求时会抛出携带 `EPERM` 的 `std::system_error`。条件变量会先重新获取互斥锁再报告关闭，因此仍需等待持有者释放锁。如果通知已使等待者就绪，且关闭请求没有打断重新加锁，本次等待可以成功返回。无需阻塞就能获取的锁或已就绪的结果也可成功返回。应在协程入口函数返回前捕获关闭异常，并对所有可连接的线程执行 join 或 detach。

更新时需要一起重编库和调用方。promise、future 和原生普通线程 awaiter 的内存布局有变化。

### 支持的函数

- `this_thread::yield()`
- `this_thread::get_id()`
- `this_thread::sleep_for()`
- `this_thread::sleep_until()`

### 扩展函数

- `work_pool_init` 创建全局 [WorkPool](vcpu-and-multicore#2-use-workpool)
- `work_pool_fini` 销毁 WorkPool
- `this_thread::migrate()` 将当前协程迁移到 WorkPool 中另一个 vCPU

### 示例

```cpp
int main() {
	photon::init(event_engine, io_engine);
	DEFER(photon::fini());

	photon_std::work_pool_init(8, event_engine, io_engine);
	DEFER(photon_std::work_pool_fini());
}
```
