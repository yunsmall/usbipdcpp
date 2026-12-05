#include "usbipdcpp/transport/loopback/Connection.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "usbipdcpp/core/handler/DeviceHandler.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp::loopback {

namespace {

/// 把完成里的 payload/等时描述符收进内存，供 read_completion_data 使用
class VectorDataSink final : public TransferDataSink {
public:
    VectorDataSink(data_type &payload, std::vector<IsoPacketDescriptor> *iso_descriptors) :
        payload_(payload), iso_descriptors_(iso_descriptors) {
    }

    void append(std::span<const std::byte> data, std::error_code &ec) override {
        if (ec) {
            return;
        }
        auto old_size = payload_.size();
        payload_.resize(old_size + data.size());
        std::memcpy(payload_.data() + old_size, data.data(), data.size());
        bytes_ += data.size();
    }

    void append_iso_descriptor(const IsoPacketDescriptor &descriptor, std::error_code &ec) override {
        if (ec) {
            return;
        }
        if (iso_descriptors_) {
            iso_descriptors_->push_back(descriptor);
        }
    }

    void flush(std::error_code &ec) override {
        (void) ec;
    }

    [[nodiscard]] std::size_t bytes() const noexcept {
        return bytes_;
    }

private:
    data_type &payload_;
    std::vector<IsoPacketDescriptor> *iso_descriptors_;
    std::size_t bytes_ = 0;
};

} // namespace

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

std::size_t read_completion_data(TransferCompletion &completion, data_type &out,
                                 std::vector<IsoPacketDescriptor> *iso_descriptors,
                                 std::error_code &ec) {
    if (!completion.transfer) {
        return 0;
    }
    auto *op = completion.transfer.get_operator();
    if (!op) {
        return 0;
    }
    VectorDataSink sink(out, iso_descriptors);
    op->write_transfer_data(completion.transfer.get(), sink, completion.actual_length, ec);
    return sink.bytes();
}

} // namespace usbipdcpp::loopback
