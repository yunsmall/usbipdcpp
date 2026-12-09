#include "usbipdcpp/core/transfer/TransferOperator.h"

#include <algorithm>
#include <span>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/transfer/TransferSource.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/utils/SmallVector.h"

using namespace usbipdcpp;

namespace {

/// 池里每槽最多保留的 payload 容量（默认模式）。超过这个值的缓冲（UVC 大帧等）
/// 在归还时释放，避免一个偶尔的大传输永久占住槽位
constexpr std::size_t max_cached_transfer_bytes = config::max_cached_transfer_bytes;

/**
 * @brief 把复用的 GenericTransfer 重置成本次请求需要的状态
 * @param trx 池里取出的对象
 * @param request 本次传输请求
 *
 * 默认模式 clear() 保留 payload 容量，resize() 在容量足够时不分配；超大缓冲
 * 直接释放，不让它常驻池中。配置了传输预算时容量由构造期预留决定，归还时
 * 不释放（否则下一笔传输又会分配），resize 被 alloc 的长度检查保证在容量内。
 */
void prepare_transfer(GenericTransfer &trx, const TransferRequest &request) {
    if constexpr (config::transfer_payload_bytes == 0) {
        if (trx.data.capacity() > max_cached_transfer_bytes) {
            data_type().swap(trx.data);
        }
        else {
            trx.data.clear();
        }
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

GenericTransferOperator::GenericTransferOperator() {
    // 预算模式：初始化阶段给每个槽一次性预留容量，运行期不再分配。
    // 必须全量预热，否则第一次用到某个槽时 reserve 仍会发生在运行期
    if (config::transfer_payload_bytes == 0 && config::transfer_iso_packets == 0) {
        return;
    }
    const auto slots = pool_.capacity();
    for (std::size_t i = 0; i < slots; ++i) {
        auto *trx = pool_.alloc();
        if (!trx) {
            break;
        }
        if (config::transfer_payload_bytes != 0) {
            trx->data.reserve(config::transfer_payload_bytes);
        }
        if (config::transfer_iso_packets != 0) {
            trx->iso_descriptors.reserve(config::transfer_iso_packets);
        }
        pool_.free(trx);
    }
}

void *GenericTransferOperator::alloc_transfer_handle(const TransferRequest &request) {
    // 预算模式的边界检查：超过配置长度的请求在这里拒绝，不能进 resize
    if (config::transfer_payload_bytes != 0 && request.transfer_buffer_length > config::transfer_payload_bytes) {
        SPDLOG_ERROR("传输长度 {} 超过预算 {}（USBIPDCPP_TRANSFER_PAYLOAD_BYTES）",
                     request.transfer_buffer_length, config::transfer_payload_bytes);
        return nullptr;
    }
    if (config::transfer_iso_packets != 0 && request.iso_packet_count() > config::transfer_iso_packets) {
        SPDLOG_ERROR("ISO 包数 {} 超过预算 {}（USBIPDCPP_TRANSFER_ISO_PACKETS）",
                     request.iso_packet_count(), config::transfer_iso_packets);
        return nullptr;
    }
    auto *trx = pool_.alloc();
    if (!trx) {
        if constexpr (!config::transfer_pool_allow_heap) {
            // 零堆配置：池满直接拒绝（调用方走 no_buffer_space 错误路径）
            SPDLOG_ERROR("传输池已满（{} 槽），拒绝本次传输", pool_.capacity());
            return nullptr;
        }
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
        // 预算模式下实际长度不能超过请求长度（分配时已检查），否则 resize 会
        // 突破预留容量，运行期重新分配
        if (config::transfer_payload_bytes != 0 && source.remaining() > config::transfer_payload_bytes) {
            ec = std::make_error_code(std::errc::no_buffer_space);
            return;
        }
        trx->data.resize(source.remaining());
        if (source.read(std::as_writable_bytes(std::span(trx->data)), ec) == 0 && ec) {
            return;
        }
    }
    if (!trx->iso_descriptors.empty()) {
        source.read_iso_descriptors(std::span(trx->iso_descriptors), ec);
    }
}
