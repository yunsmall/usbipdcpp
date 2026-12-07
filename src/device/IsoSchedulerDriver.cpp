#include "usbipdcpp/device/IsoSchedulerDriver.h"

#include <chrono>

#include "usbipdcpp/device/TransferScheduler.h"

namespace usbipdcpp::device {

ThreadIsoSchedulerDriver::~ThreadIsoSchedulerDriver() {
    stop();
}

void ThreadIsoSchedulerDriver::start(TransferScheduler &active_scheduler) {
    // 支持同一驱动对象跨会话复用：先停掉上一次的线程
    stop();
    scheduler = &active_scheduler;
    wake_seq.store(0, std::memory_order_release);
    running.store(true, std::memory_order_release);
    thread = std::thread([this] { run(); });
}

void ThreadIsoSchedulerDriver::stop() {
    bool was_running = false;
    {
        // 与 wait 的谓词共用同一把锁：避免“检查 running 之后、进入 wait
        // 之前”丢失 stop 的唤醒（会 join 卡死）
        std::lock_guard lock(wake_mutex);
        was_running = running.exchange(false, std::memory_order_acq_rel);
    }
    if (!was_running) {
        if (thread.joinable())
            thread.join();
        return;
    }
    wake_cv.notify_all();
    if (thread.joinable())
        thread.join();
    scheduler = nullptr;
}

void ThreadIsoSchedulerDriver::wake() {
    if (!running.load(std::memory_order_acquire))
        return;
    // 代数自增必须与驱动线程的谓词检查共用 wake_mutex：只做 atomic + notify
    // 会丢失“检查谓词之后、真正阻塞之前”到达的唤醒，驱动可能永久睡下去
    {
        std::lock_guard lock(wake_mutex);
        wake_seq.fetch_add(1, std::memory_order_acq_rel);
    }
    wake_cv.notify_one();
}

void ThreadIsoSchedulerDriver::run() {
    while (true) {
        // 先取代数，再 poll：poll 在锁内处理到期项并返回下次 deadline。
        // 若 poll 期间（处理器回调里）有新提交，代数已变化，下面的等待谓词
        // 会立即成立，重新 poll 即可看到新 deadline
        const auto seen = wake_seq.load(std::memory_order_acquire);
        const auto deadline = scheduler->poll(std::chrono::steady_clock::now());

        std::unique_lock lock(wake_mutex);
        auto awakened = [this, seen] {
            return !running.load(std::memory_order_acquire) ||
                   wake_seq.load(std::memory_order_acquire) != seen;
        };
        if (deadline.has_value()) {
            wake_cv.wait_until(lock, *deadline, awakened);
        }
        else {
            wake_cv.wait(lock, awakened);
        }
        lock.unlock();

        if (!running.load(std::memory_order_acquire))
            break;
    }
}

} // namespace usbipdcpp::device
