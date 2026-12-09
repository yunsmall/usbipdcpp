// QEMU usb-redir 等时传输 e2e 用的虚拟设备。
//
// 一个厂商类接口，带 ISO IN(0x81)/ISO OUT(0x02) 两个端点。IN 每包写入带
// 序号魔数的固定模式，OUT 逐包校验同一模式并把统计累加起来；guest 里的
// 静态客户端通过厂商控制请求 0xF1 读回 OUT 统计，从而确认整条
// usbredir 等时流的双向数据都真正到达了设备。
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "usbipdcpp/transport/usbredir/Server.h"
#include "usbipdcpp/usbipdcpp_device.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

constexpr std::uint16_t vendor_id = 0x1209;
constexpr std::uint16_t product_id = 0x0001;
constexpr std::uint8_t ep_in = 0x81;
constexpr std::uint8_t ep_out = 0x02;
constexpr std::uint8_t bulk_in = 0x82;
constexpr std::uint8_t bulk_out = 0x03;
constexpr std::uint8_t int_in = 0x84;
constexpr std::uint32_t packet_magic = 0x5a5a5a5a;

/// 每个 iso 包槽位的前 8 字节是 {包序号, 包序号 ^ magic}，其余按序号派生
void fill_packet(std::uint8_t *data, std::uint32_t length, std::uint32_t index) {
    for (std::uint32_t i = 0; i < length; ++i) {
        data[i] = static_cast<std::uint8_t>(index * 31 + i);
    }
    if (length >= 8) {
        const std::uint32_t seq = index;
        const std::uint32_t check = index ^ packet_magic;
        std::memcpy(data, &seq, sizeof(seq));
        std::memcpy(data + 4, &check, sizeof(check));
    }
}

bool packet_is_valid(const std::uint8_t *data, std::uint32_t length) {
    if (length < 8) {
        return false;
    }
    std::uint32_t seq = 0;
    std::uint32_t check = 0;
    std::memcpy(&seq, data, sizeof(seq));
    std::memcpy(&check, data + 4, sizeof(check));
    if (check != (seq ^ packet_magic)) {
        return false;
    }
    for (std::uint32_t i = 8; i < length; ++i) {
        if (data[i] != static_cast<std::uint8_t>(seq * 31 + i)) {
            return false;
        }
    }
    return true;
}

/// vendor 控制请求：读 OUT 统计
constexpr std::uint8_t vendor_get_out_stats = 0xF1;

class IsoE2eHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    /// 等时统计
    void handle_isochronous_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t,
                                     std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                     int num_iso_packets, std::error_code &ec) override {
        (void) ec;
        auto *trx = GenericTransfer::from_handle(transfer.get());
        const auto packet_size = static_cast<std::uint32_t>(ep.max_packet_size);

        if (ep.is_out()) {
            std::uint64_t packets = 0;
            std::uint64_t errors = 0;
            for (int i = 0; i < num_iso_packets; ++i) {
                const auto &descriptor = trx->iso_descriptors[static_cast<std::size_t>(i)];
                ++packets;
                const auto *data = trx->data.data() + descriptor.offset;
                if (descriptor.length > packet_size ||
                    !packet_is_valid(data, descriptor.length)) {
                    ++errors;
                }
            }
            {
                std::lock_guard lock(mutex_);
                out_packets_ += packets;
                out_errors_ += errors;
            }
            if (errors != 0) {
                std::fprintf(stderr, "iso out: %llu/%llu packet(s) failed validation\n",
                             static_cast<unsigned long long>(errors),
                             static_cast<unsigned long long>(packets));
            }
            responder->submit(TransferCompletion::with_transfer(
                    seqnum, 0, transfer_buffer_length,
                    static_cast<std::uint32_t>(num_iso_packets), std::move(transfer)));
            return;
        }

        std::uint32_t seq = 0;
        {
            std::lock_guard lock(mutex_);
            seq = in_seq_;
            in_seq_ += static_cast<std::uint32_t>(num_iso_packets);
        }
        for (int i = 0; i < num_iso_packets; ++i) {
            auto &descriptor = trx->iso_descriptors[static_cast<std::size_t>(i)];
            const auto offset = static_cast<std::uint32_t>(i) * packet_size;
            if (offset + packet_size > trx->data.size()) {
                descriptor.status = static_cast<std::uint32_t>(UrbStatusType::StatusEEOVERFLOW);
                descriptor.actual_length = 0;
                continue;
            }
            fill_packet(trx->data.data() + offset, packet_size, seq + static_cast<std::uint32_t>(i));
            descriptor.offset = offset;
            descriptor.length = packet_size;
            descriptor.actual_length = packet_size;
            descriptor.status = 0;
        }
        responder->submit(TransferCompletion::with_transfer(
                seqnum, 0, static_cast<std::uint32_t>(transfer_buffer_length),
                static_cast<std::uint32_t>(num_iso_packets), std::move(transfer)));
    }

    /// Bulk 回显：OUT 缓存最后一包，IN 原样返回
    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t,
                              std::uint32_t transfer_buffer_length, TransferHandle transfer,
                              std::error_code &) override {
        auto *trx = GenericTransfer::from_handle(transfer.get());
        if (!trx->is_in) {
            const auto length = std::min<std::size_t>(transfer_buffer_length, trx->data.size());
            {
                std::lock_guard lock(mutex_);
                last_bulk_.assign(trx->data.begin(), trx->data.begin() + length);
            }
            responder->submit(TransferCompletion::ok(seqnum, static_cast<std::uint32_t>(length)));
            return;
        }
        data_type send;
        {
            std::lock_guard lock(mutex_);
            send = last_bulk_;
        }
        const auto length = std::min<std::size_t>(transfer_buffer_length, send.size());
        trx->data.assign(send.begin(), send.begin() + length);
        trx->actual_length = length;
        trx->data_offset = 0;
        responder->submit(TransferCompletion::ok_with_transfer(
                seqnum, static_cast<std::uint32_t>(length), std::move(transfer)));
    }

    /// Interrupt IN：每次请求返回一个递增的 8 字节计数报告
    void handle_interrupt_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t,
                                   std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                   std::error_code &) override {
        auto *trx = GenericTransfer::from_handle(transfer.get());
        if (!trx->is_in) {
            responder->submit(TransferCompletion::ok(seqnum, 0));
            return;
        }
        std::uint32_t counter = 0;
        {
            std::lock_guard lock(mutex_);
            counter = interrupt_counter_++;
        }
        const std::uint32_t payload[2] = {counter, ~counter};
        const auto length = std::min<std::size_t>(transfer_buffer_length, sizeof(payload));
        trx->data.assign(reinterpret_cast<const std::uint8_t *>(payload),
                         reinterpret_cast<const std::uint8_t *>(payload) + length);
        trx->actual_length = length;
        trx->data_offset = 0;
        (void) ep;
        responder->submit(TransferCompletion::ok_with_transfer(
                seqnum, static_cast<std::uint32_t>(length), std::move(transfer)));
    }

    void handle_non_standard_request_type_control_urb(
            std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t, std::uint32_t,
            const SetupPacket &setup_packet, TransferHandle transfer, std::error_code &) override {
        auto *trx = GenericTransfer::from_handle(transfer.get());
        if (setup_packet.request == vendor_get_out_stats && trx->is_in) {
            std::uint32_t out_packets = 0;
            std::uint32_t out_errors = 0;
            {
                std::lock_guard lock(mutex_);
                out_packets = static_cast<std::uint32_t>(
                        std::min<std::uint64_t>(out_packets_, 0xFFFFFFFFu));
                out_errors = static_cast<std::uint32_t>(
                        std::min<std::uint64_t>(out_errors_, 0xFFFFFFFFu));
            }
            trx->data = {static_cast<std::uint8_t>(out_packets & 0xFF),
                         static_cast<std::uint8_t>((out_packets >> 8) & 0xFF),
                         static_cast<std::uint8_t>((out_packets >> 16) & 0xFF),
                         static_cast<std::uint8_t>((out_packets >> 24) & 0xFF),
                         static_cast<std::uint8_t>(out_errors & 0xFF),
                         static_cast<std::uint8_t>((out_errors >> 8) & 0xFF),
                         static_cast<std::uint8_t>((out_errors >> 16) & 0xFF),
                         static_cast<std::uint8_t>((out_errors >> 24) & 0xFF)};
            trx->actual_length = trx->data.size();
            trx->data_offset = 0;
            responder->submit(TransferCompletion::ok_with_transfer(
                    seqnum, static_cast<std::uint32_t>(trx->actual_length), std::move(transfer)));
            return;
        }
        responder->submit(TransferCompletion::stalled(seqnum, 0));
    }

private:
    std::mutex mutex_;
    std::uint32_t in_seq_ = 0;
    std::uint64_t out_packets_ = 0;
    std::uint64_t out_errors_ = 0;
    data_type last_bulk_;
    std::uint32_t interrupt_counter_ = 0;
};

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <tcp-port>\n", argv[0]);
        return 2;
    }
    const auto port = static_cast<std::uint16_t>(std::strtoul(argv[1], nullptr, 10));

    std::vector<UsbInterface> interfaces = {
            // 接口 0：等时 IN/OUT
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = {{
                            UsbEndpoint{.address = ep_in,
                                        .attributes = static_cast<std::uint8_t>(
                                                EndpointAttributes::Isochronous),
                                        .max_packet_size = 64,
                                        .interval = 1},
                            UsbEndpoint{.address = ep_out,
                                        .attributes = static_cast<std::uint8_t>(
                                                EndpointAttributes::Isochronous),
                                        .max_packet_size = 64,
                                        .interval = 1},
                    }},
            },
            // 接口 1：批量回显
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = {{
                            UsbEndpoint{.address = bulk_in,
                                        .attributes = static_cast<std::uint8_t>(
                                                EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                            UsbEndpoint{.address = bulk_out,
                                        .attributes = static_cast<std::uint8_t>(
                                                EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                    }},
            },
            // 接口 2：中断 IN（计数报告）
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = {{
                            UsbEndpoint{.address = int_in,
                                        .attributes = static_cast<std::uint8_t>(
                                                EndpointAttributes::Interrupt),
                                        .max_packet_size = 64,
                                        .interval = 1},
                    }},
            },
    };

    auto device = UsbDevice::make("1-1", vendor_id, product_id, interfaces, 1, 1, 0,
                                  "/usbipdcpp/qemu_iso_e2e", UsbSpeed::Full);
    // 手动装配路径（不经 VirtualDeviceBuilder）需要显式编号，否则三个接口
    // 的 interface_number 都是 0，主机只能看到/claim 到接口 0
    device->assign_interface_numbers();
    auto handler = device->with_handler<SimpleVirtualDeviceHandler>();
    handler->bind_interface<IsoE2eHandler>(0);
    handler->bind_interface<IsoE2eHandler>(1);
    handler->bind_interface<IsoE2eHandler>(2);
    if (const auto ec = handler->setup_interface_handlers(); ec) {
        std::fprintf(stderr, "setup_interface_handlers failed: %s\n", ec.message().c_str());
        return 1;
    }

    usbredir::Server server;
    server.set_device(device);
    const auto ec = server.start(
            asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port));
    if (ec) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("LISTENING %u\n", static_cast<unsigned>(server.endpoint().port()));
    std::fflush(stdout);

    // e2e 由脚本控制生命周期：SIGTERM 直接结束进程即可，端口随之释放
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}
