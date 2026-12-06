#include "usbipdcpp/transport/loopback/Connection.h"

#include <utility>

#include "usbipdcpp/core/handler/DeviceHandler.h"

namespace usbipdcpp::loopback {

Connection::Connection(std::shared_ptr<UsbDevice> device) : device_(std::move(device)) {
}

Connection::~Connection() {
    stop();
}

void Connection::set_completion_handler(CompletionHandler handler) {
    completion_handler_ = std::move(handler);
}

void Connection::start(usbipdcpp::error_code &ec) {
    if (started_.load(std::memory_order_acquire)) {
        return;
    }
    if (!device_ || !device_->handler) {
        ec = make_error_code(ErrorType::INVALID_ARG);
        return;
    }
    stop_requested_.store(false, std::memory_order_release);
    usbipdcpp::error_code connect_ec;
    device_->handler->on_new_connection(*this, connect_ec);
    if (connect_ec) {
        ec = connect_ec;
        return;
    }
    started_.store(true, std::memory_order_release);
}

void Connection::stop() {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (device_ && device_->handler) {
        usbipdcpp::error_code ec;
        // on_disconnection 返回后设备保证不再提交完成（TransferResponder 契约）
        device_->handler->on_disconnection(ec);
    }
}

usbipdcpp::error_code Connection::submit_urb(const TransferRequest &request, TransferSource &source) {
    if (!started_.load(std::memory_order_acquire) || !device_ || !device_->handler) {
        return make_error_code(ErrorType::INVALID_ARG);
    }

    auto found = device_->find_ep(request.endpoint);
    if (!found) {
        // 端点不存在：投递一条 ENOENT 完成，保证每个请求都有应答
        submit(TransferCompletion::with_status(
                request.id, static_cast<std::uint32_t>(UrbStatusType::StatusENOENT)));
        std::error_code drain_ec;
        source.drain(drain_ec);
        if (drain_ec) {
            return drain_ec;
        }
        return {};
    }

    usbipdcpp::error_code ec;
    device_->handler->receive_urb(request, source, found->first, ec);
    if (ec) {
        // 与 USB/IP 的收包线程一致：处理出错时不再读剩余 payload，连接即将结束
        return ec;
    }

    // handler 没读完的 payload 必须丢弃，否则下一次提交的字节边界会错位
    std::error_code drain_ec;
    source.drain(drain_ec);
    return drain_ec;
}

usbipdcpp::error_code Connection::submit_urb(const TransferRequest &request,
                                             std::span<const std::byte> payload,
                                             std::span<const IsoPacketDescriptor> iso_descriptors) {
    MemoryTransferSource source(payload, iso_descriptors);
    return submit_urb(request, source);
}

CancelResult Connection::cancel(std::uint32_t transfer_id, std::uint32_t cancel_token) {
    if (!started_.load(std::memory_order_acquire) || !device_ || !device_->handler) {
        return CancelResult::NotFound;
    }
    return device_->handler->cancel_transfer(transfer_id, cancel_token);
}

void Connection::submit(TransferCompletion &&completion) {
    if (completion_handler_) {
        completion_handler_(std::move(completion));
    }
}

void Connection::submit_unlink(std::uint32_t unlink_cmd_id, std::uint32_t status) {
    // 回环没有线上的 UNLINK 应答：取消结果由 cancel() 的返回值和带
    // cancel_token 的完成消息表达
    (void) unlink_cmd_id;
    (void) status;
}

void Connection::stop_transfer() {
    stop_requested_.store(true, std::memory_order_release);
}

} // namespace usbipdcpp::loopback
