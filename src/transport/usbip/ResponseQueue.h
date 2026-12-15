#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>

#include "usbipdcpp/transport/usbip/protocol.h"

namespace usbipdcpp::usbip::detail {

/**
 * @brief USB/IP 会话的应答队列与 sender 唤醒状态
 *
 * 生产者写入 write_buffer，sender 线程交换到 read_buffer 后逐条发送；
 * 只在交换瞬间加锁，减少锁竞争。double buffer 的同时维护 sender 等待的
 * 停止标志，置位必须在同一把锁内，避免丢失唤醒。
 */
class ResponseQueue {
public:
    using RetVariant = UsbIpResponse::RetVariant;

    void enqueue_ret_submit(UsbIpResponse::UsbIpRetSubmit &&submit);
    void enqueue_ret_unlink(UsbIpResponse::UsbIpRetUnlink &&unlink);

    /// 通知 sender 有新数据或停止标志变化
    void wakeup_sender();

    /// 清空两份缓冲（析构/收尾路径调用）
    void clear();

    /**
     * @brief sender 取一条待发送应答
     * @return 应答；当前没有可发送数据返回空
     */
    [[nodiscard]] std::optional<RetVariant> take_response();

    /**
     * @brief immediately_stop 路径：首次置停止标志
     * @return true 表示本次首次置位；false 表示已经停止
     */
    [[nodiscard]] bool begin_immediate_stop();

    /// 协议线程置停止标志（幂等；调用方按原逻辑决定是否 notify）
    void set_stopped();

    [[nodiscard]] bool is_stopped() const noexcept;

    /// 唤醒等待中的 sender/receiver
    void notify_waiters();

    /**
     * @brief transfer_loop 限时等待 sender 退出
     * @param sender_done sender 线程退出标记
     * @param timeout 等待超时
     * @return true 表示 sender 已退出
     */
    [[nodiscard]] bool wait_sender_done(const std::atomic_bool &sender_done,
                                        std::chrono::milliseconds timeout);

private:
    std::deque<RetVariant> write_buffer_;
    std::deque<RetVariant> read_buffer_;
    mutable std::mutex swap_mutex_;
    std::condition_variable data_available_cv_;
    std::atomic_bool has_data_{false};
    std::atomic_bool should_immediately_stop_{false};
};

} // namespace usbipdcpp::usbip::detail
