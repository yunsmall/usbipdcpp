#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

namespace usbipdcpp::dcd {

/// DcdGadget 的构造参数
struct DcdGadgetOptions {
    /// 合成 IN 请求的长度：一次让设备模型尽量多产出数据，减少调度次数。
    /// 等时端点固定一帧一包，不受这个值影响
    std::uint32_t in_request_length = 4096;
    /// OUT 接收缓冲长度；0 = 每个请求只收一个包（默认，最稳妥）。
    /// 非零值会向上取整到端点包长的整数倍，只有确认主机一定用短包/ZLP
    /// 结束传输时才可调大（usb-storage 不设 URB_ZERO_PACKET）。
    /// 等时端点固定一帧一包，不受这个值影响
    std::uint32_t out_buffer_length = 0;
    /// 设备模型 OUT 长度提示（next_out_transfer_length）的单笔上限，最大
    /// 0xFFFF（DcdXfer 长度是 16 位）；超过上限的提示按上限向下对齐。
    /// 0 = 完全忽略提示。只约束提示路径，不影响上面显式配置的
    /// out_buffer_length；MCU 端可据此限制单笔缓冲的内存占用
    std::uint32_t max_out_request_length = 0xFFFF;
    /// 硬件事件队列容量（限制在 2..64）。必须大于一次 poll 处理的事件数，
    /// 给中断批量投递留余量；溢出会丢弃事件并停止会话
    std::size_t event_queue_capacity = 32;
    /// 每次 poll 最多处理的事件数，避免单个端点持续产生事件时霸占任务
    std::size_t max_events_per_poll = 16;
    /// 每次 poll 最多处理的设备模型完成消息数
    std::size_t max_completions_per_poll = 16;
};

/**
 * @brief 把虚拟设备通过 MCU 的 USB 设备控制器（DCD）呈现给主机
 *
 * 与 raw_gadget::Gadget 属于同一类后端：设备模型、接口 handler、描述符
 * 应答全部复用，区别只在硬件访问方式。DcdGadget 不含线程，由集成方在
 * 自己的 USB 任务里循环调用 poll()；控制器中断里只调用 post_*。
 *
 * 典型用法：
 * @code
 * usbipdcpp::dcd::DcdGadget gadget(device, my_dcd_ops);
 * usbipdcpp::error_code ec;
 * gadget.start(ec);
 * while (!gadget.stop_requested()) {
 *     gadget.poll();
 *     // 在这里睡眠/等待自己的事件，醒来后继续 poll
 * }
 * gadget.stop();
 * @endcode
 *
 * @attention start()/stop()/poll() 必须在同一个 USB 任务里串行调用。
 *            post_* 是唯一可以在中断里调用的入口，并且只允许一个生产者
 *            （一般就是 USB 中断）。
 */
class USBIPDCPP_DCD_API DcdGadget {
public:
    /**
     * @param device 要呈现的设备（handler 必须已设置）
     * @param ops 厂商 DCD 适配层，生命周期必须覆盖 DcdGadget
     * @param options 缓冲长度等参数
     */
    DcdGadget(std::shared_ptr<UsbDevice> device, DcdOps &ops, DcdGadgetOptions options = {});
    ~DcdGadget();

    DcdGadget(const DcdGadget &) = delete;
    DcdGadget &operator=(const DcdGadget &) = delete;
    DcdGadget(DcdGadget &&) = delete;
    DcdGadget &operator=(DcdGadget &&) = delete;

    /**
     * @brief 初始化控制器、绑定设备会话并软连接
     * @param ec 失败原因；设备无 handler 或 DcdOps::init 失败时置位
     */
    void start(usbipdcpp::error_code &ec);

    /**
     * @brief 禁用端点、断开会话并关闭控制器（可重复调用）
     */
    void stop();

    [[nodiscard]] bool is_started() const noexcept;

    /**
     * @brief 设备侧请求停止传输时置位（如设备被移除）
     *
     * 与 raw-gadget 一致：只置标志，由集成方轮询后调用 stop()。
     */
    [[nodiscard]] bool stop_requested() const noexcept;

    [[nodiscard]] const UsbDevice &device() const noexcept;

    /**
     * @brief 处理已排队的事件和传输完成（USB 任务里循环调用）
     *
     * 每次调用最多处理固定数量的事件，避免一个端点持续有数据时霸占任务；
     * 剩余事件留给下一次 poll()。
     */
    void poll();

    /**
     * @brief 事件队列是否发生过溢出
     *
     * 溢出意味着有硬件事件被丢弃（setup 或传输完成丢失会让会话卡住），
     * 同时 stop_requested() 会被置位，集成方应停止并排查 poll 调用频率。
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
