// 自定义功能（VirtualFunction）示例：一个厂商私有双接口设备
//
// 演示怎样把“一组需要协同工作的接口”封装成功能：
// - 接口 0（控制）：响应厂商请求 GET_VERSION（返回 0x12 0x34）
// - 接口 1（数据）：Bulk OUT 收到的数据缓存，Bulk IN 原样回显；没有待回显
//   数据时返回控制接口的版本号
// - 功能自己创建两个 handler、建立互持引用、声明 IAD 和设备类
//
// 用 VirtualDeviceBuilder 装配后，用户不再需要手动编号接口、绑 handler、
// 调 setup_interface_handlers。

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <span>

#include "../example_utils.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/transport/usbip/protocol.h"
#include "usbipdcpp/usbipdcpp_usbip.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

namespace {

constexpr std::uint8_t VENDOR_GET_VERSION = 0x01;
constexpr std::uint16_t FIRMWARE_VERSION = 0x3412;

class VendorEchoHandler;

/// 厂商控制接口：处理类请求 GET_VERSION
class VendorControlHandler : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    void set_data_handler(VendorEchoHandler *handler) {
        data_handler_ = handler;
    }

    void handle_non_standard_request_type_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                      std::uint32_t transfer_flags,
                                                      std::uint32_t transfer_buffer_length,
                                                      const SetupPacket &setup_packet, TransferHandle transfer,
                                                      std::error_code &ec) override;

private:
    VendorEchoHandler *data_handler_ = nullptr;
};

/// 厂商数据接口：Bulk OUT 缓存最后一包，Bulk IN 回显
class VendorEchoHandler : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    void set_control_handler(VendorControlHandler *handler) {
        control_handler_ = handler;
    }

    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                              std::uint32_t transfer_buffer_length, TransferHandle transfer,
                              std::error_code &ec) override;

private:
    VendorControlHandler *control_handler_ = nullptr;
    data_type last_payload_;
};

void VendorControlHandler::handle_non_standard_request_type_control_urb(
        std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t, std::uint32_t,
        const SetupPacket &setup_packet, TransferHandle transfer, std::error_code &) {
    auto *trx = GenericTransfer::from_handle(transfer.get());
    if (setup_packet.request == VENDOR_GET_VERSION && trx->is_in) {
        trx->data = {static_cast<std::uint8_t>(FIRMWARE_VERSION & 0xFF),
                     static_cast<std::uint8_t>(FIRMWARE_VERSION >> 8)};
        trx->actual_length = trx->data.size();
        trx->data_offset = 0;
        responder->submit(TransferCompletion::with_transfer(
                seqnum, 0, static_cast<std::uint32_t>(trx->actual_length), std::move(transfer)));
        return;
    }
    // 未知厂商请求按 STALL 处理
    responder->submit(
            TransferCompletion::stalled(seqnum, 0));
}

void VendorEchoHandler::handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t,
                                             std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                             std::error_code &) {
    auto *trx = GenericTransfer::from_handle(transfer.get());

    if (!trx->is_in) {
        // Bulk OUT：保存收到的数据，OUT 应答不回发数据
        const auto copy_len = std::min<std::size_t>(transfer_buffer_length, trx->data.size());
        last_payload_.assign(trx->data.begin(), trx->data.begin() + copy_len);
        responder->submit(
                TransferCompletion::ok(seqnum, copy_len));
        return;
    }

    // Bulk IN：回显最后一包；没有待回显数据时退回版本号（演示两个 handler
    // 之间的互持引用实际被使用）
    data_type send = last_payload_;
    if (send.empty() && control_handler_ != nullptr) {
        const auto version = FIRMWARE_VERSION;
        send = {static_cast<std::uint8_t>(version & 0xFF), static_cast<std::uint8_t>(version >> 8)};
    }
    const auto send_len = std::min<std::size_t>(transfer_buffer_length, send.size());
    trx->data.assign(send.begin(), send.begin() + send_len);
    trx->actual_length = send_len;
    trx->data_offset = 0;
    responder->submit(TransferCompletion::ok_with_transfer(
            seqnum, static_cast<std::uint32_t>(send_len), std::move(transfer)));
}

/// 厂商私有功能：控制接口 + 数据接口，handler 由功能自己创建和互连
class VendorEchoFunction : public VirtualFunction {
public:
    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed) const override {
        return {
                // 接口 0：纯控制接口（无端点），厂商类定义
                UsbInterface{
                        .interface_class = 0xFF,
                        .interface_subclass = 0x00,
                        .interface_protocol = 0x00,
                        .endpoints = {},
                },
                // 接口 1：厂商数据接口，Bulk IN/OUT 各一个
                UsbInterface{
                        .interface_class = 0xFF,
                        .interface_subclass = 0x00,
                        .interface_protocol = 0x00,
                        .endpoints = {{
                                UsbEndpoint{.address = 0x81,
                                            .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                            .max_packet_size = 64},
                                UsbEndpoint{.address = 0x02,
                                            .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                            .max_packet_size = 64},
                        }},
                },
        };
    }

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override {
        // 两个接口组成一个功能，用 IAD 复合设备类（Windows 按 IAD 分组）
        return DeviceClassInfo{0xEF, 0x02, 0x01};
    }

    [[nodiscard]] std::optional<IadDesc> interface_association() const override {
        // 厂商自定义功能：bFunctionClass=0xFF；bFirstInterface/iFunction 由
        // 配置描述符生成时回填
        return IadDesc::make(2, 0xFF, 0x00);
    }

    std::error_code bind_interfaces(VirtualDeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed) override {
        auto control = std::make_shared<VendorControlHandler>(*interfaces[0]);
        auto data = std::make_shared<VendorEchoHandler>(*interfaces[1]);
        device_handler.bind_interface(*interfaces[0], control);
        device_handler.bind_interface(*interfaces[1], data);
        // 功能内部互相引用：控制接口拿数据 handler（这里示例性保留），
        // 数据接口在无回显数据时读控制接口的版本号
        control->set_data_handler(data.get());
        data->set_control_handler(control.get());
        return {};
    }

    [[nodiscard]] const char *name() const override {
        return "Vendor Echo";
    }
};

} // namespace

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_custom_function", "USB/IP custom VirtualFunction example");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();

    spdlog::set_level(spdlog::level::debug);

    // 用户侧只需要添加功能，接口编号/handler 绑定/IAD/setup 由 builder 完成
    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5690)
                         .set_path("/usbipdcpp/mock_custom_function")
                         .add<VendorEchoFunction>()
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }

    Server server;
    server.add_device(std::move(build.device));

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Mock custom function started on port {}, busid {}", port, busid);
    SPDLOG_INFO("Connect: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("接口 0：厂商请求 0x01（IN）返回 0x12 0x34");
    SPDLOG_INFO("接口 1：Bulk OUT 0x02 缓存数据，Bulk IN 0x81 回显（无数据时返回版本号）");
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    SPDLOG_INFO("Stopping server...");
    server.stop();
    return 0;
}
