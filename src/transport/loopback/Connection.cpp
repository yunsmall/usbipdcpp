#include "usbipdcpp/transport/loopback/Connection.h"

#include <spdlog/spdlog.h>
#include <utility>

#include "usbipdcpp/core/handler/UrbExecutor.h"

namespace usbipdcpp::loopback {

class Connection::Responder final : public TransferResponder {
public:
    explicit Responder(Connection &owner) : owner_(owner) {
    }

    void submit(TransferCompletion &&completion) override {
        owner_.on_completion(std::move(completion));
    }

    void stop_transfer() override {
        owner_.request_stop();
    }

private:
    Connection &owner_;
};

Connection::Connection(std::shared_ptr<UsbDevice> device) :
    device_(std::move(device)), responder_(std::make_unique<Responder>(*this)) {
}

Connection::~Connection() {
    stop();
}

void Connection::set_completion_handler(CompletionHandler handler) {
    completion_handler_ = std::move(handler);
}

usbipdcpp::error_code Connection::start() {
    if (started_.load(std::memory_order_acquire)) {
        return {};
    }
    if (!device_ || !device_->handler) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    stop_requested_.store(false, std::memory_order_release);
    // 回环没有总线帧时钟，等时传输需要软件模拟帧节奏
    if (auto connect_ec = device_->handler->start(*responder_, IsoPacing::Software); connect_ec) {
        return connect_ec;
    }
    started_.store(true, std::memory_order_release);
    return {};
}

void Connection::stop() {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (device_ && device_->handler) {
        // stop 返回后设备保证不再提交完成（TransferResponder 契约）
        if (auto stop_ec = device_->handler->stop(); stop_ec) {
            SPDLOG_WARN("loopback: 停止设备 handler 失败: {}", stop_ec.message());
        }
    }
}

usbipdcpp::error_code Connection::submit_urb(const TransferRequest &request,
                                             std::span<const std::byte> payload,
                                             std::span<const IsoPacketDescriptor> iso_descriptors) {
    if (!started_.load(std::memory_order_acquire) || !device_ || !device_->handler) {
        return make_error_code(ErrorType::INVALID_ARG);
    }

    auto found = device_->find_ep(request.endpoint);
    if (!found) {
        // 端点不存在：投递一条 ENOENT 完成，保证每个请求都有应答
        on_completion(TransferCompletion::with_status(
                request.id, static_cast<std::uint32_t>(UrbStatusType::StatusENOENT)));
        return {};
    }

    // 回环没有硬件端点缓冲，不提供 storage；submit_urb 会把 payload 拷进
    // operator 自己的 transfer
    return device_->handler->submit_urb(request, found->first, {}, payload, false, iso_descriptors);
}

CancelResult Connection::cancel(std::uint32_t transfer_id, std::uint32_t cancel_token) {
    if (!started_.load(std::memory_order_acquire) || !device_ || !device_->handler) {
        return CancelResult::NotFound;
    }
    return device_->handler->cancel_transfer(transfer_id, cancel_token);
}

void Connection::on_completion(TransferCompletion &&completion) {
    if (completion_handler_) {
        completion_handler_(std::move(completion));
    }
}

void Connection::request_stop() {
    stop_requested_.store(true, std::memory_order_release);
}

} // namespace usbipdcpp::loopback
