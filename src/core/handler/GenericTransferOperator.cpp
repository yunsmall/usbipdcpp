#include "usbipdcpp/core/transfer/TransferOperator.h"

#include <algorithm>
#include <span>

#include "usbipdcpp/core/transfer/TransferSource.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/utils/SmallVector.h"

using namespace usbipdcpp;

// ========== GenericTransferOperator 实现 ==========

void *GenericTransferOperator::alloc_transfer_handle(const TransferRequest &request) {
    auto *trx = new GenericTransfer{};
    trx->data.resize(request.transfer_buffer_length);
    trx->iso_descriptors.resize(static_cast<std::size_t>(request.iso_packet_count()));
    // 方向由请求确定，供 transfer_is_in 查询
    // （OUT 应答无数据回发，传输适配器按此计算发送 length）
    trx->is_in = request.is_in();
    return trx;
}

void GenericTransferOperator::free_transfer_handle(void *handle) {
    delete GenericTransfer::from_handle(handle);
}

bool GenericTransferOperator::transfer_is_in(void *handle) {
    return GenericTransfer::from_handle(handle)->is_in;
}

std::size_t GenericTransferOperator::get_actual_length(void *handle) {
    return GenericTransfer::from_handle(handle)->actual_length;
}

std::size_t GenericTransferOperator::set_transfer_data(void *handle, const data_type &data, std::size_t max_length) {
    auto *trx = GenericTransfer::from_handle(handle);
    auto send_len = std::min(data.size(), max_length);
    trx->data.assign(data.begin(), data.begin() + send_len);
    trx->actual_length = send_len;
    return send_len;
}

std::size_t GenericTransferOperator::get_transfer_data(void *handle, data_type &out, bool &supported) {
    // OUT 已接收数据追加到 out 末尾（调用方决定怎么消费）
    auto *trx = GenericTransfer::from_handle(handle);
    supported = true;
    out.insert(out.end(), trx->data.begin(), trx->data.end());
    return trx->data.size();
}

IsoPacketDescriptor GenericTransferOperator::get_iso_descriptor(void *handle, int index) {
    return GenericTransfer::from_handle(handle)->iso_descriptors[index];
}

void GenericTransferOperator::set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) {
    GenericTransfer::from_handle(handle)->iso_descriptors[index] = desc;
}

void GenericTransferOperator::write_transfer_data(void *handle, TransferDataSink &sink, std::size_t length,
                                                  std::error_code &ec) {
    auto *trx = GenericTransfer::from_handle(handle);
    if (trx->iso_descriptors.empty()) {
        if (length > 0) {
            sink.append({reinterpret_cast<const std::byte *>(trx->data.data() + trx->data_offset), length}, ec);
        }
    }
    else {
        // 数据段在前、描述符在后由 sink 保证（它会把描述符推迟到 flush 时编码）
        if (length > 0) {
            for (const auto &iso: trx->iso_descriptors) {
                sink.append({reinterpret_cast<const std::byte *>(trx->data.data() + iso.offset), iso.actual_length}, ec);
            }
        }
        for (const auto &iso: trx->iso_descriptors) {
            sink.append_iso_descriptor(iso, ec);
        }
    }
    sink.flush(ec);
}

void GenericTransferOperator::recv_transfer_data(void *handle, TransferSource &source, std::error_code &ec) {
    auto *trx = GenericTransfer::from_handle(handle);
    // OUT 方向 payload 整块读入 data（IN 方向为 0 字节）；随后读等时描述符，
    // 协议固定 payload 在前、描述符在后
    if (source.remaining() > 0) {
        trx->data.resize(source.remaining());
        if (source.read(std::as_writable_bytes(std::span(trx->data)), ec) == 0 && ec) {
            return;
        }
    }
    if (!trx->iso_descriptors.empty()) {
        source.read_iso_descriptors(std::span(trx->iso_descriptors), ec);
    }
}
