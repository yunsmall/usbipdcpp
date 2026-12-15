#include "usbipdcpp/device/devices/MscTransferOperator.h"

#include <algorithm>
#include <cstring>

#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/EndpointTypes.h"
#include "usbipdcpp/device/storage_backends/StorageBackend.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"

namespace usbipdcpp::device {

namespace {

constexpr std::uint32_t io_error_status() noexcept {
    return static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
}

} // namespace

MscTransferOperator::MscTransferOperator(MscBulkOnlyHandler *handler) : handler_(handler) {
}

void *MscTransferOperator::alloc_transfer_handle(const TransferRequest &request,
                                                 std::span<std::byte> storage) {
    (void) storage;
    auto *trx = pool_.alloc();
    if (trx == nullptr) {
        trx = new Transfer{};
    }
    trx->reset();
    trx->is_in = request.is_in();
    trx->buffer_length = request.transfer_buffer_length;
    trx->endpoint = request.endpoint;
    return trx;
}

void MscTransferOperator::free_transfer_handle(void *handle) {
    auto *trx = Transfer::from_handle(handle);
    const auto complete = trx->direct_in_complete;
    auto *context = trx->direct_in_complete_context;
    const auto length = trx->direct_in_complete_length;
    trx->reset();
    // 先通知设备类再回收槽位：回调里可能触发同一操作器的新传输分配
    if (complete != nullptr) {
        complete(context, length, 0);
    }
    if (!pool_.free(trx)) {
        delete trx;
    }
}

std::size_t MscTransferOperator::get_actual_length(void *handle) {
    return Transfer::from_handle(handle)->actual_length;
}

bool MscTransferOperator::transfer_is_in(void *handle) {
    return Transfer::from_handle(handle)->is_in;
}

IsoPacketDescriptor MscTransferOperator::get_iso_descriptor(void *, int) {
    // MSC 没有等时传输
    return {};
}

bool MscTransferOperator::set_iso_descriptor(void *, int, const IsoPacketDescriptor &) {
    return true;
}

std::span<std::byte> MscTransferOperator::transfer_buffer(void *handle) {
    auto *trx = Transfer::from_handle(handle);
    if (trx->is_in && trx->external != nullptr) {
        // 设备类绑定的 mmap 内存就是这笔 IN 的负载
        return {static_cast<std::byte *>(trx->external), trx->actual_length};
    }
    if (trx->buffer.size() < trx->buffer_length) {
        if (!trx->buffer.try_resize(trx->buffer_length)) {
            // 零堆构建的传输池不会分配超过 TRANSFER_PAYLOAD_BYTES 的请求；
            // 走到这里说明请求违反池预算，返回空缓冲让上层按 0 长度处理
            return {};
        }
    }
    return {reinterpret_cast<std::byte *>(trx->buffer.data().data()), trx->buffer.size()};
}

void MscTransferOperator::set_actual_length(void *handle, std::size_t length) {
    auto *trx = Transfer::from_handle(handle);
    trx->actual_length = std::min(length, trx->buffer_length);
    if (trx->external != nullptr) {
        // 绑定直接源时实际长度由绑定值决定，传输层只会按它发送
        trx->actual_length = length;
    }
}

void MscTransferOperator::payload_received(void *, std::size_t) {
    // OUT 数据由设备传输层在 receive_urb 里交给 on_out；这里不重复消费
}

bool MscTransferOperator::receive_direct(void *handle, DirectTransferIo io, std::size_t length,
                                         std::error_code &ec) {
    auto *trx = Transfer::from_handle(handle);
    if (trx->is_in || handler_ == nullptr || io.handle < 0) {
        return false;
    }

    DirectIoSink sink;
    if (!handler_->start_direct_out(trx->endpoint, length, sink)) {
        return false;
    }
    // start_direct_out 成功即由本层负责 complete 恰好一次：不能用这块内存时
    // 必须回 NOT_CONSUMED，设备类才能保持状态并回退普通路径
    auto not_consumed = [&sink] {
        if (sink.complete != nullptr) {
            sink.complete(sink.context, 0, DIRECT_IO_NOT_CONSUMED);
        }
    };
    // 直接接收必须把本次 URB 声明的字节全部从 socket 读走。设备类只允许
    // 收它当前命令剩余的部分，容量不足时退回普通缓冲（由设备类报超长错误），
    // 否则剩下的字节会被当成下一份 CBW/数据，协议错位
    if (sink.capacity != length) {
        not_consumed();
        return false;
    }

    auto *backend = handler_->get_backend();
    if (backend == nullptr) {
        not_consumed();
        return false;
    }

    std::error_code local_error;
    if (backend->recv_direct(0, sink.offset, length, io.handle, local_error)) {
        if (sink.complete != nullptr) {
            sink.complete(sink.context, length, 0);
        }
        trx->actual_length = length;
        trx->direct_out = true;
        return true;
    }
    if (local_error) {
        // 可能已经读走部分字节，不能再回退普通读取（会重复/错位）
        if (sink.complete != nullptr) {
            sink.complete(sink.context, 0, io_error_status());
        }
        trx->actual_length = 0;
        trx->direct_out = true;
        ec = local_error;
        return true;
    }
    // 平台不支持 splice：设备类状态未推进，回退普通读取 + on_out
    not_consumed();
    return false;
}

bool MscTransferOperator::send_direct(void *handle, DirectTransferIo io, std::size_t length,
                                      std::error_code &ec) {
    auto *trx = Transfer::from_handle(handle);
    if (!trx->is_in || trx->external == nullptr || io.handle < 0 || handler_ == nullptr) {
        return false;
    }
    auto *backend = handler_->get_backend();
    if (backend == nullptr) {
        return false;
    }
    // source.offset 是绝对文件偏移（设备类按 LBA*块大小+块内偏移算好）
    return backend->send_direct(0, trx->file_offset, length, io.handle, ec);
}

bool MscTransferOperator::bind_direct_in(void *handle, std::span<const std::uint8_t> memory,
                                         std::uint64_t file_offset, std::size_t length) {
    auto *trx = Transfer::from_handle(handle);
    if (!trx->is_in || memory.empty() || length == 0 || length > memory.size()) {
        return false;
    }
    trx->external = const_cast<std::uint8_t *>(memory.data());
    trx->actual_length = length;
    trx->file_offset = file_offset;
    return true;
}

void MscTransferOperator::set_direct_in_complete(void *handle, std::size_t length,
                                                 void (*complete)(void *, std::size_t, std::uint32_t) noexcept,
                                                 void *context) {
    auto *trx = Transfer::from_handle(handle);
    trx->direct_in_complete = complete;
    trx->direct_in_complete_context = context;
    trx->direct_in_complete_length = length;
}

bool MscTransferOperator::direct_out_received(void *handle) const {
    return Transfer::from_handle(handle)->direct_out;
}

} // namespace usbipdcpp::device
