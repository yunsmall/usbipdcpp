#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "usbipdcpp/Export.h"

namespace usbipdcpp::device {

class TransferScheduler;

/**
 * @brief 软件节拍的唤醒驱动：决定“什么时候调用 TransferScheduler::poll”
 *
 * TransferScheduler 只管排队与到期判断（纯逻辑、不依赖 asio/线程）。驱动负责
 * 在合适的时机调用 poll()，所以 PC 可以用线程 + 条件变量，MCU 可以用 RTOS
 * 的单次定时器或已有任务。一个调度器同一时刻只能有一个驱动。
 *
 * 线程契约：
 * - wake() 可从任意线程调用（submit/cancel/on_urb_done 内部调用），必须
 *   只做唤醒，不得阻塞，也不得回调调度器；
 * - 驱动线程调用 poll() 与 next_deadline()；同一驱动内 poll() 必须串行；
 * - stop() 返回后不得再调用 poll()；驱动对象须活到 stop() 返回。
 */
class USBIPDCPP_CORE_API IsoSchedulerDriver {
public:
    virtual ~IsoSchedulerDriver() = default;

    /**
     * @brief 开始驱动调度器（连接建立时调用）
     * @param scheduler 调度器，须活到 stop() 返回
     */
    virtual void start(TransferScheduler &scheduler) = 0;

    /**
     * @brief 停止驱动并等待驱动线程退出（连接断开时调用）
     *
     * 返回后保证不会再调用 scheduler 的任何接口。
     */
    virtual void stop() = 0;

    /**
     * @brief 唤醒驱动重新计算最早的到期时刻（任意线程可调）
     *
     * 调度器在提交/取消/完成上报后调用；驱动被唤醒后应重新读取
     * next_deadline() 并调用 poll(now)。
     */
    virtual void wake() = 0;
};

/**
 * @brief 默认驱动：std::thread + condition_variable
 *
 * 不依赖 asio；按 poll() 返回的下次 deadline 定时唤醒驱动线程。PC 上没有
 * 额外安装驱动时使用；RTOS 应用希望用自己的定时器时，给
 * VirtualDeviceUrbBridge::set_iso_scheduler_driver 传 RTOS 实现即可，本类
 * 不会被构造。
 */
class USBIPDCPP_CORE_API ThreadIsoSchedulerDriver final : public IsoSchedulerDriver {
public:
    ThreadIsoSchedulerDriver() = default;
    ~ThreadIsoSchedulerDriver() override;

    void start(TransferScheduler &scheduler) override;
    void stop() override;
    void wake() override;

private:
    void run();

    TransferScheduler *scheduler = nullptr;
    std::atomic<bool> running{false};
    /// 唤醒代数：驱动读取后若变化说明有新提交，需要重新计算 deadline
    std::atomic<std::uint64_t> wake_seq{0};
    std::mutex wake_mutex;
    std::condition_variable wake_cv;
    std::thread thread;
};

} // namespace usbipdcpp::device
