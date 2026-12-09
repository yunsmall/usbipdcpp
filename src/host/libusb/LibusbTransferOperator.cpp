#include "usbipdcpp/host/libusb/LibusbTransferOperator.h"

#include <cstdlib>
#include <span>

#include <libusb.h>
#include <spdlog/spdlog.h>

#include "usbipdcpp/host/libusb/LibusbDeviceHandler.h"
#include "usbipdcpp/core/constant.h"

using namespace usbipdcpp;
using namespace usbipdcpp::libusb;

namespace usbipdcpp::libusb::detail {

libusb_transfer *LibusbTransferLM::create() {
    return libusb_alloc_transfer(0);
}

void LibusbTransferLM::destroy(libusb_transfer *p) {
    libusb_free_transfer(p);
}

void LibusbTransferReset::reset(libusb_transfer &t) {
    t.actual_length = 0;
    t.status = LIBUSB_TRANSFER_COMPLETED;
    // num_iso_packets 只被 libusb_fill_iso_transfer 设置，池只回收非等时
    // 传输（free_transfer_handle 按 num_iso_packets==0 判回池），复用对象
    // 本应恒为 0；显式清零把该不变式局部化，防止未来池策略变化（如等时
    // 也入池）时残留值被非等时路径误读
    t.num_iso_packets = 0;
}

} // namespace usbipdcpp::libusb::detail

void *LibusbTransferOperator::alloc_transfer_handle(const TransferRequest &request,
                                                    std::span<std::byte> storage) {
    (void) storage; // libusb_transfer 的缓冲由 libusb 管理，不接受外部存储
    const int num_iso_packets = request.iso_packet_count();
    libusb_transfer *trx;
    if (num_iso_packets == 0) {
        trx = transfer_pool_.alloc();
        if (!trx) [[unlikely]] {
            trx = libusb_alloc_transfer(0);
            if (!trx) [[unlikely]] {
                return nullptr;
            }
        }
    }
    else {
        trx = libusb_alloc_transfer(num_iso_packets);
        if (!trx) [[unlikely]] {
            return nullptr;
        }
        // libusb_alloc_transfer 不会设置公开的 num_iso_packets 字段（文档 io.c L443 明确说明），
        // 必须用户自行赋值，否则 set_iso_descriptor 的描述符循环读到垃圾值导致协议错位。
        trx->num_iso_packets = num_iso_packets;
    }

    std::size_t write_offset = request.is_control() ? LIBUSB_CONTROL_SETUP_SIZE : 0;
    std::size_t actual_buffer_length = request.transfer_buffer_length + write_offset;

    // 零长度非控制传输是合法的（例如 bulk OUT length=0），malloc(0) 允许返回
    // nullptr；glibc 会返回可释放指针，但部分嵌入式 libc 返回 nullptr，会把
    // 合法请求当成内存不足断连。只放大分配大小，trx->length 仍记录实际长度
    trx->buffer = static_cast<unsigned char *>(
            malloc(actual_buffer_length > 0 ? actual_buffer_length : 1));
    if (!trx->buffer) [[unlikely]] {
        if (num_iso_packets == 0) {
            if (!transfer_pool_.free(trx))
                libusb_free_transfer(trx);
        }
        else {
            libusb_free_transfer(trx);
        }
        return nullptr;
    }
    trx->length = static_cast<int>(actual_buffer_length);
    return trx;
}

void LibusbTransferOperator::free_transfer_handle(void *handle) {
    auto *trx = static_cast<libusb_transfer *>(handle);
    free(trx->buffer);
    if (trx->num_iso_packets == 0) {
        if (!transfer_pool_.free(trx))
            libusb_free_transfer(trx);
    }
    else {
        libusb_free_transfer(trx);
    }
}

std::size_t LibusbTransferOperator::get_actual_length(void *handle) {
    auto *trx = static_cast<libusb_transfer *>(handle);
    return trx->actual_length;
}

bool LibusbTransferOperator::transfer_is_in(void *handle) {
    auto *trx = static_cast<libusb_transfer *>(handle);

    if (trx->type == LIBUSB_TRANSFER_TYPE_CONTROL) {
        // libusb 控制传输的端点地址为 0，方向由 setup 包的 bmRequestType 决定。
        const auto *setup = libusb_control_transfer_get_setup(trx);
        return (setup->bmRequestType & LIBUSB_ENDPOINT_IN) != 0;
    }

    return (trx->endpoint & LIBUSB_ENDPOINT_IN) != 0;
}

IsoPacketDescriptor LibusbTransferOperator::get_iso_descriptor(void *handle, int index) {
    auto *trx = static_cast<libusb_transfer *>(handle);
    auto &iso = trx->iso_packet_desc[index];
    // libusb 的 iso 包在 buffer 中连续存放，offset = 前面所有包的 length 累加
    unsigned offset = 0;
    for (int i = 0; i < index; i++) {
        offset += trx->iso_packet_desc[i].length;
    }
    return IsoPacketDescriptor{
            .offset = offset,
            .length = iso.length,
            .actual_length = iso.actual_length,
            .status = static_cast<std::uint32_t>(LibusbDeviceHandler::trxstat2error(iso.status)),
    };
}

bool LibusbTransferOperator::set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) {
    auto *trx = static_cast<libusb_transfer *>(handle);
    if (index < 0 || index >= trx->num_iso_packets || desc.actual_length > desc.length) {
        return false;
    }
    std::uint64_t total_length = desc.length;
    for (int i = 0; i < trx->num_iso_packets; i++) {
        if (i != index) {
            total_length += static_cast<std::uint64_t>(trx->iso_packet_desc[i].length);
        }
    }
    if (total_length > static_cast<std::uint64_t>(trx->length)) {
        return false;
    }
    auto &iso = trx->iso_packet_desc[index];
    iso.status = LibusbDeviceHandler::error2trxstat(static_cast<int>(desc.status));
    iso.actual_length = desc.actual_length;
    iso.length = desc.length;
    return true;
}

std::span<std::byte> LibusbTransferOperator::transfer_buffer(void *handle) {
    auto *trx = static_cast<libusb_transfer *>(handle);
    if (!trx->buffer || trx->length <= 0) {
        return {};
    }
    return {reinterpret_cast<std::byte *>(trx->buffer), static_cast<std::size_t>(trx->length)};
}

std::size_t LibusbTransferOperator::payload_offset(void *handle, std::size_t length) const {
    auto *trx = static_cast<libusb_transfer *>(handle);
    // 发送路径 endpoint 已由 handler 设置，可以直接按传输类型判断；OUT
    // 填充时 type 还没设置，沿用旧的判断：alloc 时为控制传输多分配了
    // LIBUSB_CONTROL_SETUP_SIZE，trx->length 大于本次 payload 长度
    if ((trx->endpoint & 0x80) != 0) {
        return trx->type == LIBUSB_TRANSFER_TYPE_CONTROL ? LIBUSB_CONTROL_SETUP_SIZE : 0;
    }
    return static_cast<std::size_t>(trx->length) > length ? LIBUSB_CONTROL_SETUP_SIZE : 0;
}
