#include "usbipdcpp/core/transfer/TransferOperator.h"

#include <algorithm>
#include <span>

#include "usbipdcpp/core/transfer/TransferSource.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/utils/SmallVector.h"

using namespace usbipdcpp;

namespace {

/// 池里每槽最多保留的 payload 容量。超过这个值的缓冲（UVC 大帧等）
/// 在归还时释放，避免一个偶尔的大传输永久占住槽位。
/// MCU 构建可通过 CMake 选项 USBIPDCPP_MAX_CACHED_TRANSFER_BYTES 调小
#ifndef USBIPDCPP_MAX_CACHED_TRANSFER_BYTES
#define USBIPDCPP_MAX_CACHED_TRANSFER_BYTES (64 * 1024)
#endif
constexpr std::size_t max_cached_transfer_bytes = USBIPDCPP_MAX_CACHED_TRANSFER_BYTES;

/**
 * @brief 把复用的 GenericTransfer 重置成本次请求需要的状态
 * @param trx 池里取出的对象
 * @param request 本次传输请求
 *
 * clear() 保留 payload 容量，resize() 在容量足够时不分配；超大缓冲直接
 * 释放，不让它常驻池中。
 */
void prepare_transfer(GenericTransfer &trx, const TransferRequest &request) {
    if (trx.data.capacity() > max_cached_transfer_bytes) {
        data_type().swap(trx.data);
    }
    else {
        trx.data.clear();
    }
    trx.data.resize(request.transfer_buffer_length);
    trx.iso_descriptors.clear();
    trx.iso_descriptors.resize(static_cast<std::size_t>(request.iso_packet_count()));
    trx.actual_length = 0;
    trx.data_offset = 0;
    trx.is_in = request.is_in();
}

} // namespace

// ========== GenericTransferOperator 实现 ==========

void *GenericTransferOperator::alloc_transfer_handle(const TransferRequest &request) {
    auto *trx = pool_.alloc();
    if (!trx) {
        // 池满（同时在途的传输超过槽位数）：回退到普通分配
        trx = new GenericTransfer{};
    }
    prepare_transfer(*trx, request);
    return trx;
}

void GenericTransferOperator::free_transfer_handle(void *handle) {
    auto *trx = GenericTransfer::from_handle(handle);
    if (!pool_.free(trx)) {
        // 不是池里的对象（池满时的回退分配）
        delete trx;
    }
}

bool GenericTransferOperator::transfer_is_in(void *handle) {
    return GenericTransfer::from_handle(handle)->is_in;
}

std::size_t GenericTransferOperator::get_actual_length(void *handle) {
    return GenericTransfer::from_handle(handle)->actual_length;
}

std::size_t GenericTransferOperator::set_transfer_data(void *handle, const data_type &data, std::size_t max_length) {
    return set_transfer_data(handle, std::span<const std::uint8_t>(data), max_length);
}

std::size_t GenericTransferOperator::set_transfer_data(void *handle, std::span<const std::uint8_t> data,
                                                       std::size_t max_length) {
    auto *trx = GenericTransfer::from_handle(handle);
    auto send_len = std::min(data.size(), max_length);
    // assign 在容量足够时复用池槽的缓冲，不分配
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
