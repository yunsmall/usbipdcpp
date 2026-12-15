// 自定义功能示例：一个厂商私有双接口设备
//
// - 接口 0（控制）：响应厂商请求 GET_VERSION（返回 0x12 0x34）
// - 接口 1（数据）：Bulk OUT 缓存最后一包，Bulk IN 原样回显；没有待回显
//   数据时返回控制接口的版本号
//
// 两个接口组成一个 VirtualFunction，由 VirtualDeviceBuilder 统一编号、
// 登记 IAD 并绑定 handler，演示自定义功能的标准装配方式。

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "../example_utils.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/DeviceHandler.h"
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

/// 厂商控制接口：处理类/厂商请求 GET_VERSION
class VendorControlHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    static UsbInterface make_interface() {
        return UsbInterface{
                .interface_class = 0xFF,
                .interface_subclass = 0x00,
                .interface_protocol = 0x00,
                .interface_number = 0,
                .endpoints = {},
        };
    }

    void set_data_handler(VendorEchoHandler *handler) {
        data_handler_ = handler;
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t> in_buffer) override {
        if (setup.request == VENDOR_GET_VERSION && setup.is_in()) {
            if (in_buffer.size() < 2) {
                return ControlResult::stall();
            }
            in_buffer[0] = static_cast<std::uint8_t>(FIRMWARE_VERSION & 0xFF);
            in_buffer[1] = static_cast<std::uint8_t>(FIRMWARE_VERSION >> 8);
            return ControlResult::data_in(2);
        }
        return ControlResult::stall();
    }

private:
    VendorEchoHandler *data_handler_ = nullptr;
};

/// 厂商数据接口：Bulk OUT 缓存最后一包，Bulk IN 回显
class VendorEchoHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    static UsbInterface make_interface() {
        return UsbInterface{
                .interface_class = 0xFF,
                .interface_subclass = 0x00,
                .interface_protocol = 0x00,
                .interface_number = 0,
                .endpoints = {{
                        UsbEndpoint{.address = 0x81,
                                    .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                    .max_packet_size = 64},
                        UsbEndpoint{.address = 0x02,
                                    .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                    .max_packet_size = 64},
                }},
        };
    }

    void set_control_handler(VendorControlHandler *handler) {
        control_handler_ = handler;
    }

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override {
        if (address != 0x81) {
            return InResult::no_data();
        }
        std::vector<std::uint8_t> send = last_payload_;
        if (send.empty() && control_handler_ != nullptr) {
            send = {static_cast<std::uint8_t>(FIRMWARE_VERSION & 0xFF),
                    static_cast<std::uint8_t>(FIRMWARE_VERSION >> 8)};
        }
        const auto length = std::min(buffer.size(), send.size());
        std::copy_n(send.begin(), length, buffer.begin());
        return InResult::data(length);
    }

    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override {
        if (address == 0x02) {
            last_payload_.assign(data.begin(), data.end());
        }
    }

private:
    VendorControlHandler *control_handler_ = nullptr;
    std::vector<std::uint8_t> last_payload_;
};

/// 厂商私有双接口功能：声明接口模板、IAD、设备级类信息并绑定互连的 handler
class VendorFunction final : public VirtualFunction {
public:
    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed) const override {
        return {VendorControlHandler::make_interface(), VendorEchoHandler::make_interface()};
    }

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override {
        return DeviceClassInfo{0xEF, 0x02, 0x01};
    }

    [[nodiscard]] std::optional<IadDesc> interface_association() const override {
        // 两个接口组成一个厂商功能（bFunctionClass=0xFF）
        return IadDesc::make(2, 0xFF, 0x00);
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed) override {
        auto control = std::make_shared<VendorControlHandler>(*interfaces[0]);
        auto data = std::make_shared<VendorEchoHandler>(*interfaces[1]);
        if (!device_handler.bind_interface(*interfaces[0], control) ||
            !device_handler.bind_interface(*interfaces[1], data)) {
            return make_error_code(ErrorType::INVALID_ARG);
        }
        control->set_data_handler(data.get());
        data->set_control_handler(control.get());
        return {};
    }

    [[nodiscard]] const char *name() const override {
        return "Vendor function";
    }
};

} // namespace

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_custom_function", "USB/IP custom vendor function example");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();

    spdlog::set_level(spdlog::level::debug);

    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5690)
                         .set_path("/usbipdcpp/mock_custom_function")
                         .add<VendorFunction>()
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }
    auto device = std::move(build.device);

    Server server;
    server.add_device(device);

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
