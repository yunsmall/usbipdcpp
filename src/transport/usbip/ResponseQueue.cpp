#include "ResponseQueue.h"

namespace usbipdcpp::usbip::detail {

void ResponseQueue::enqueue_ret_submit(UsbIpResponse::UsbIpRetSubmit &&submit) {
    std::lock_guard lock(swap_mutex_);
    write_buffer_.emplace_back(std::move(submit));
}

void ResponseQueue::enqueue_ret_unlink(UsbIpResponse::UsbIpRetUnlink &&unlink) {
    std::lock_guard lock(swap_mutex_);
    write_buffer_.emplace_back(std::move(unlink));
}

void ResponseQueue::wakeup_sender() {
    has_data_.store(true, std::memory_order_release);
    data_available_cv_.notify_all();
}

void ResponseQueue::clear() {
    std::lock_guard lock(swap_mutex_);
    write_buffer_.clear();
    read_buffer_.clear();
}

std::optional<ResponseQueue::RetVariant> ResponseQueue::take_response() {
    // 如果 read_buffer 为空，尝试交换
    if (read_buffer_.empty()) [[likely]] {
        std::unique_lock lock(swap_mutex_);
        data_available_cv_.wait(lock, [this]() {
            return has_data_.load(std::memory_order_acquire) ||
                   should_immediately_stop_.load(std::memory_order_acquire);
        });
        if (!write_buffer_.empty()) {
            read_buffer_.swap(write_buffer_);
            has_data_.store(false, std::memory_order_release);
        }
    }
    if (!read_buffer_.empty()) [[likely]] {
        RetVariant ret_v = std::move(read_buffer_.front());
        read_buffer_.pop_front();
        return ret_v;
    }
    return std::nullopt;
}

bool ResponseQueue::begin_immediate_stop() {
    std::lock_guard lock(swap_mutex_);
    return !should_immediately_stop_.exchange(true);
}

void ResponseQueue::set_stopped() {
    std::lock_guard lock(swap_mutex_);
    should_immediately_stop_.store(true, std::memory_order_release);
}

bool ResponseQueue::is_stopped() const noexcept {
    return should_immediately_stop_.load(std::memory_order_acquire);
}

void ResponseQueue::notify_waiters() {
    data_available_cv_.notify_all();
}

bool ResponseQueue::wait_sender_done(const std::atomic_bool &sender_done,
                                     std::chrono::milliseconds timeout) {
    std::unique_lock lock(swap_mutex_);
    data_available_cv_.wait_for(lock, timeout, [&sender_done] { return sender_done.load(); });
    return sender_done.load();
}

} // namespace usbipdcpp::usbip::detail
