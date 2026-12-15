#pragma once

// DCD 直连后端：端点事件直接进入 DeviceHandler，不经过 URB 桥。
//
// DcdBackend 负责控制器、控制传输状态机和端点缓冲；DcdOps 负责厂商硬件。
// 数据面直接使用端点语义，不合成 URB、不分配 transfer。

#include <array>
#include <cstdint>
#include <memory>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

namespace usbipdcpp::dcd {

/**
 * @brief DCD 后端
 *
 * 用法：start/poll/stop 在同一个 USB 任务里串行调用，
 * 中断里只调用 post_*。
 */
class USBIPDCPP_DCD_API DcdBackend {
public:
    /**
     * @param core 设备级处理器（生命周期必须覆盖 DcdBackend）
     * @param ops 厂商 DCD 适配层（生命周期必须覆盖 DcdBackend）
     * @param options 缓冲长度与唤醒钩子
     */
    DcdBackend(device::DeviceHandler &core, DcdOps &ops, DcdOptions options = {});
    /// 析构时如果仍处于 started 状态会自动 stop()（在调用线程里执行清理）
    ~DcdBackend();

    DcdBackend(const DcdBackend &) = delete;
    DcdBackend &operator=(const DcdBackend &) = delete;
    DcdBackend(DcdBackend &&) = delete;
    DcdBackend &operator=(DcdBackend &&) = delete;

    /**
     * @brief 初始化控制器并软连接
     * @return 失败原因；成功返回空
     */
    usbipdcpp::error_code start();

    /**
     * @brief 关闭端点、断开会话并反初始化控制器（可重复调用）
     */
    void stop();

    [[nodiscard]] bool is_started() const noexcept;

    /**
     * @brief 后端要求集成方停止 USB 任务
     *
     * 事件队列溢出、端点打开或传输提交失败、传输完成带非 STALL 错误、
     * 主机断开（Unplug）时置位。只置标志，由集成方轮询后调用 stop()。
     * @return 是否请求停止
     */
    [[nodiscard]] bool stop_requested() const noexcept;

    /**
     * @brief 处理已排队的硬件事件（USB 任务里循环调用）
     *
     * 每次调用最多处理固定数量的事件，避免一个端点持续有数据时霸占任务；
     * 剩余事件留给下一次 poll()。
     * @return true 表示本次至少处理了一条事件
     */
    bool poll();

    /**
     * @brief 是否还有待处理事件
     *
     * 在 USB 任务里、决定要不要睡眠前调用。返回 false 后仍可能有新事件
     * 从通知钩子塞进来，所以睡眠仍要依赖 notify_from_isr/notify_task 的
     * 信号（二值信号量或任务通知会锁存，不会丢唤醒）。
     * @return 有事件返回 true
     */
    [[nodiscard]] bool has_pending_work() const;

    /**
     * @brief 事件队列是否发生过溢出
     *
     * 溢出意味着有硬件事件被丢弃（setup 或传输完成丢失会让会话卡住），
     * 同时 stop_requested() 会被置位，集成方应停止并排查 poll 调用频率。
     * @return 溢出返回 true
     */
    [[nodiscard]] bool overflowed() const noexcept;

    /**
     * @brief 收到 SETUP（中断上下文）
     * @param setup_bytes 8 字节 setup 包，按 USB 小端序存放
     */
    void post_setup(const std::uint8_t *setup_bytes);

    /**
     * @brief 一次端点传输完成（中断上下文），EP0 与数据端点共用
     * @param address 端点地址（带方向位）；EP0 为 0x00/0x80
     * @param actual_length 实际传输字节数
     * @param status 0 成功，-EPIPE 表示 STALL，其他负数表示错误
     */
    void post_xfer_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status);

    /**
     * @brief 总线复位（中断上下文）
     * @param speed 复位后控制器协商出的速度
     */
    void post_bus_reset(UsbSpeed speed);

    /** @brief 主机挂起总线（中断上下文） */
    void post_suspend();

    /** @brief 主机恢复总线（中断上下文） */
    void post_resume();

    /** @brief 主机断开（中断上下文；设备可以等待下一次连接） */
    void post_unplug();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace usbipdcpp::dcd
