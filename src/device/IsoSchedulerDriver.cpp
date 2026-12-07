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
    if (!running.exchange(false, std::memory_order_acq_rel)) {
        if (thread.joinable())
            thread.join();
        return;
    }
    // 唤醒可能阻塞在 wait/wait_until 的线程（持有 wake_mutex 是为了让
    // notify 与谓词检查不出现丢失唤醒的窗口）
    {
        std::lock_guard lock(wake_mutex);
    }
    wake_cv.notify_all();
    if (thread.joinable())
        thread.join();
    scheduler = nullptr;
}

void ThreadIsoSchedulerDriver::wake() {
    if (!running.load(std::memory_order_acquire))
        return;
    // 代数先递增再通知：驱动读取代数后若发现变化，会立即重算 deadline
    wake_seq.fetch_add(1, std::memory_order_acq_rel);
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
