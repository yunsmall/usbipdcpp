#include "usbipdcpp/core/transfer/TransferOperator.h"

#include <algorithm>
#include <cstring>
#include <span>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/constant.h"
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
void prepare_transfer(GenericTransfer &trx, const TransferRequest &request, std::span<std::byte> storage) {
    // 传输层提供了 payload 存储且容量足够时直接绑定，运行期不再碰 data：
    // 零堆构建下连 resize 的容量检查都不需要
    trx.external_data = nullptr;
    trx.external_capacity = 0;
    trx.external_length = 0;
    const bool bound = !storage.empty() && storage.size() >= request.transfer_buffer_length;

    // 容量策略与是否绑定无关：超大缓冲不能常驻池槽
    if constexpr (config::transfer_payload_bytes == 0) {
        if (trx.data.capacity() > max_cached_transfer_bytes) {
            data_type().swap(trx.data);
        }
    }
    // 不在 resize 前 clear：vector 的 resize 只对新增元素做值初始化，
    // 请求长度不变时是 O(1)；先 clear 会让每笔传输都重新 memset 整段
    // payload。数据长度由 actual_length 约束，消费方不会读到未写部分
    if (bound) {
        // 绑定外部存储时内部 data 不参与传输，清空以免 handler 误读旧内容
        trx.data.clear();
        trx.external_data = reinterpret_cast<std::uint8_t *>(storage.data());
        trx.external_capacity = storage.size();
    }
    else {
        trx.data.resize(request.transfer_buffer_length);
    }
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

void *GenericTransferOperator::alloc_transfer_handle(const TransferRequest &request,
                                                     std::span<std::byte> storage) {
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
    prepare_transfer(*trx, request, storage);
    return trx;
}

void GenericTransferOperator::free_transfer_handle(void *handle) {
    auto *trx = GenericTransfer::from_handle(handle);
    if (!pool_.free(trx)) {
        // 不是池里的对象（池满时的回退分配）
        delete trx;
    }
}

std::span<std::byte> GenericTransferOperator::transfer_buffer(void *handle) {
    auto *trx = GenericTransfer::from_handle(handle);
    if (trx->external_data) {
        return {reinterpret_cast<std::byte *>(trx->external_data), trx->external_capacity};
    }
    return {reinterpret_cast<std::byte *>(trx->data.data()), trx->data.size()};
}

void GenericTransferOperator::set_actual_length(void *handle, std::size_t length) {
    auto *trx = GenericTransfer::from_handle(handle);
    if (trx->external_data) {
        trx->external_length = std::min(length, trx->external_capacity);
        trx->actual_length = trx->external_length;
    }
    else {
        // OUT 短包：把内部缓冲收缩到实际收到的字节数，handler 直接读
        // data.size() 时看到的才是真实长度（对齐原接收路径的语义）
        trx->data.resize(std::min(length, trx->data.size()));
        trx->actual_length = trx->data.size();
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
    if (trx->external_data) {
        const auto send_len = std::min({data.size(), max_length, trx->external_capacity});
        if (send_len > 0) {
            std::memcpy(trx->external_data, data.data(), send_len);
        }
        trx->external_length = send_len;
        trx->actual_length = send_len;
        return send_len;
    }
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
    if (trx->external_data && trx->external_length > 0) {
        out.insert(out.end(), trx->external_data, trx->external_data + trx->external_length);
        return trx->external_length;
    }
    out.insert(out.end(), trx->data.begin(), trx->data.end());
    return trx->data.size();
}

IsoPacketDescriptor GenericTransferOperator::get_iso_descriptor(void *handle, int index) {
    return GenericTransfer::from_handle(handle)->iso_descriptors[index];
}

bool GenericTransferOperator::set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) {
    GenericTransfer::from_handle(handle)->iso_descriptors[index] = desc;
    return true;
}
