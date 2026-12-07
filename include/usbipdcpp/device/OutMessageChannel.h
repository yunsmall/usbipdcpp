#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/core/type.h"

namespace usbipdcpp::device {

/**
 * @brief OUT 完整消息通道：完整帧/消息的排队与“消费后应答最后一笔”
 *
 * 跨多笔主机 OUT 传输的重组由接口 handler 自己完成（ECM 按短包/ZLP 定界，
 * RNDIS 按 message_length 定界），本通道不读取 transfer、不感知任何协议。
 *
 * handler 把拼好的整帧/整消息连同“最后那一笔主机传输的 seqnum 和长度”
 * 一起 push()；业务线程 take() 取走时才应答那一笔。应答前主机的这笔 URB
 * 一直未完成（DCD 不再挂下一笔接收、USB/IP 收不到 RET_SUBMIT），形成背压。
 *
 * 与 OutTransferChannel 的分工：后者按“单笔 transfer”挂起，适用于串口/pipe
 * 这类没有消息边界的流；本通道按“完整消息”挂起，适用于 ECM/RNDIS。
 */
class OutMessageChannel {
public:
    /// take() 返回的一条完整消息
    struct Message {
        std::uint8_t ep = 0; ///< OUT 端点地址（含方向位）
        data_type data;      ///< 完整以太网帧 / 完整 RNDIS 消息
    };

    enum class PushResult {
        Queued,       ///< 已入队
        Full,         ///< 达到挂起上限，调用方应对当前传输回 EPIPE
        Disconnected, ///< 会话已断开，调用方无需再应答
    };

    /**
     * @brief 入队一条完整消息
     * @param ep OUT 端点地址（含方向位）
     * @param ack_seqnum 最后一笔主机 OUT 传输的序列号
     * @param ack_length 最后一笔主机 OUT 传输的实际长度（应答时回给主机）
     * @param message 完整帧/消息
     * @return 入队结果；Full 时消息被丢弃，调用方应回 EPIPE
     */
    PushResult push(std::uint8_t ep, std::uint32_t ack_seqnum, std::uint32_t ack_length, data_type message) {
        std::lock_guard lock(mutex_);
        if (disconnected_) {
            return PushResult::Disconnected;
        }
        if (max_pending_ != 0 && pending_.size() >= max_pending_) {
            return PushResult::Full;
        }
        pending_.push_back(Entry{ep, ack_seqnum, ack_length, std::move(message)});
        cv_.notify_one();
        return PushResult::Queued;
    }

    /**
     * @brief 阻塞取一条完整消息；取走时自动应答最后一笔
     * @param timeout_ms 超时（毫秒），0 = 无限等
     * @return 消息；超时或断连返回 nullopt
     */
    std::optional<Message> take(std::uint32_t timeout_ms = 0) {
        std::unique_lock lock(mutex_);
        if (timeout_ms == 0) {
            cv_.wait(lock, [this]() { return !pending_.empty() || disconnected_; });
        }
        else if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                               [this]() { return !pending_.empty() || disconnected_; })) {
            return std::nullopt;
        }
        if (pending_.empty()) {
            return std::nullopt;
        }
        return take_locked();
    }

    /// 非阻塞取一条完整消息；无数据返回 nullopt
    std::optional<Message> try_take() {
        std::lock_guard lock(mutex_);
        if (pending_.empty()) {
            return std::nullopt;
        }
        return take_locked();
    }

    /**
     * @brief 取消一条挂起的完整消息（主机 UNLINK）
     * @return true = 确实还在队列里、已取消（应答由设备级统一提交）
     */
    bool cancel_pending(std::uint32_t unlink_seqnum) {
        std::lock_guard lock(mutex_);
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->ack_seqnum == unlink_seqnum) {
                pending_.erase(it);
                return true;
            }
        }
        return false;
    }

    /// 当前挂起（已拼好未消费）的消息数
    std::size_t size() const {
        std::lock_guard lock(mutex_);
        return pending_.size();
    }

    /**
     * @brief 设置挂起消息上限（0 = 无限）
     *
     * 达到上限后 push() 返回 Full，由 handler 对当前传输回 EPIPE（设备忙）；
     * 消费方腾出空位后主机恢复发送。
     */
    void set_max_pending_messages(std::size_t max_pending) {
        std::lock_guard lock(mutex_);
        max_pending_ = max_pending;
    }

    /// 新连接：绑定会话并恢复接收
    void on_new_connection(TransferResponder *current_session) {
        std::lock_guard lock(mutex_);
        responder_ = current_session;
        disconnected_ = false;
    }

    /// 断连：清空挂起消息（会话已关闭，不回应答）并唤醒等待方
    void on_disconnection() {
        {
            std::lock_guard lock(mutex_);
            disconnected_ = true;
            pending_.clear();
        }
        cv_.notify_all();
    }

private:
    struct Entry {
        std::uint8_t ep;
        std::uint32_t ack_seqnum;
        std::uint32_t ack_length;
        data_type data;
    };

    /// 调用者必须已持有 mutex_
    std::optional<Message> take_locked() {
        Entry entry = std::move(pending_.front());
        pending_.pop_front();
        if (responder_) {
            // 只应答最后那一笔主机传输：长度用该笔的实际长度，数据长度属于
            // 完整消息，两者不能混用（USB/IP 客户端会拿 actual_length 填 URB）。
            // 不带 next_out_transfer_length：提示是接口 handler 的协议知识，
            // 通道不感知；取走后传输层回到默认长度，后续传输的应答会重新带上
            responder_->submit(TransferCompletion::ok(entry.ack_seqnum, entry.ack_length));
        }
        return Message{entry.ep, std::move(entry.data)};
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Entry> pending_;
    TransferResponder *responder_ = nullptr;
    std::size_t max_pending_ = 0; ///< 0 = 无限
    bool disconnected_ = true;    ///< 初始为断连，on_new_connection 后可用
};

} // namespace usbipdcpp::device
