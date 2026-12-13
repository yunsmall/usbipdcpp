/**
 * @file iso_device.cpp
 * @brief libusb e2e 的等时传输虚拟设备（设备栈实现）
 *
 * 链路：本进程（USB/IP 服务器）→ vhci 导入 → libusb_server 再导出 →
 * 第二个 vhci 导入 → e2e_libusb_iso_client。设备不经 UDC/gadget，
 * 直接在 USB/IP 协议层响应等时 URB。
 *
 * 每个 ISO 包单独回调 on_iso_in/on_iso_out；延迟与 UNLINK 由
 * VirtualDeviceUrbBridge 的软件节拍器处理，设备类只声明服务时长。
 */

#include "iso_pattern.hpp"
#include "protocol.hpp"

#include "usbipdcpp/core/IsoPacing.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/utils/utils.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <spdlog/spdlog.h>

namespace {

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

constexpr std::uint8_t iso_attributes =
        static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
        static_cast<std::uint8_t>(IsoSyncType::NoSync);

volatile std::sig_atomic_t stop_requested = 0;

void on_signal(int) {
    stop_requested = 1;
}

void print_usage(const char *program) {
    std::fprintf(stderr, "用法: %s [-p 端口] [-b busid]\n", program);
}

/**
 * @brief 等时接口处理器
 *
 * alt 0 为零带宽（无端点），alt 1 是 1024 字节的 IN/OUT 对，alt 2 换成
 * 512 字节、bInterval=2 的另一个 IN 端点。数据面按包序填充/校验
 * iso_pattern.hpp 定义的格式，OUT 统计通过 vendor 控制请求读取。
 */
class IsoInterfaceHandler : public VirtualInterfaceHandler {
public:
    explicit IsoInterfaceHandler(UsbInterface &handle_interface) :
        VirtualInterfaceHandler(handle_interface) {
    }

    IsoInResult on_iso_in(std::uint8_t, std::span<std::uint8_t> buffer,
                          const IsoFrameInfo &frame) override {
        const auto packet = static_cast<std::uint32_t>(frame.packet_index);
        if (packet < 32 && ((fail_mask.load(std::memory_order_relaxed) >> packet) & 1u) != 0) {
            // 让指定槽位失败：必须如实返回该包状态和 0 长度
            return {0, static_cast<std::uint32_t>(-EPIPE)};
        }
        if (buffer.empty()) {
            return {0, 0};
        }
        const auto sequence = next_in_packet.fetch_add(1, std::memory_order_relaxed);
        e2e::iso::fill_packet(buffer.data(), buffer.size(), sequence);
        in_packets.fetch_add(1, std::memory_order_relaxed);
        SPDLOG_INFO("iso IN 包={} 长度={}", sequence, buffer.size());
        return {buffer.size(), 0};
    }

    std::uint32_t on_iso_out(std::uint8_t, std::span<const std::uint8_t> data,
                             const IsoFrameInfo &frame) override {
        const auto packet = static_cast<std::uint32_t>(frame.packet_index);
        out_packets.fetch_add(1, std::memory_order_relaxed);
        // 与 IN 共用 fail_mask：OUT 包的错误只能通过逐包状态上报（等时没有
        // STALL）；失败包不计入字节数，只计入错误数
        if (packet < 32 && ((fail_mask.load(std::memory_order_relaxed) >> packet) & 1u) != 0) {
            out_errors.fetch_add(1, std::memory_order_relaxed);
            return static_cast<std::uint32_t>(-EPIPE);
        }
        std::uint32_t bad = 0;
        if (!data.empty() && !e2e::iso::verify_packet(data.data(), data.size())) {
            ++bad;
        }
        out_bytes.fetch_add(static_cast<std::uint32_t>(data.size()), std::memory_order_relaxed);
        out_errors.fetch_add(bad, std::memory_order_relaxed);
        return 0;
    }

    std::chrono::microseconds iso_service_duration(std::uint8_t address, std::size_t) const override {
        // 只对 IN 方向注入延迟，用于验证主机取消挂起中的 ISO URB
        if ((address & 0x80) == 0) {
            return {};
        }
        return std::chrono::microseconds(in_delay_us.load(std::memory_order_relaxed));
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t> in_buffer) override {
        const auto request = static_cast<e2e::proto::IsoRequest>(setup.request);

        if (setup.request_type == e2e::proto::iso_request_type_in && !setup.is_out()) {
            std::vector<std::uint8_t> result;
            switch (request) {
                case e2e::proto::IsoRequest::get_info:
                    vector_append_to_le(result, e2e::proto::version);
                    break;
                case e2e::proto::IsoRequest::get_iso_stats:
                    vector_append_to_le(result, out_packets.load(std::memory_order_relaxed),
                                        out_bytes.load(std::memory_order_relaxed),
                                        out_errors.load(std::memory_order_relaxed),
                                        in_packets.load(std::memory_order_relaxed));
                    break;
                default:
                    return ControlResult::stall();
            }
            const auto length = std::min(in_buffer.size(), result.size());
            std::copy_n(result.begin(), length, in_buffer.begin());
            return ControlResult::data_in(length);
        }

        if (setup.request_type == e2e::proto::iso_request_type_out && setup.is_out()) {
            switch (request) {
                case e2e::proto::IsoRequest::reset_iso_stats:
                    out_packets.store(0, std::memory_order_relaxed);
                    out_bytes.store(0, std::memory_order_relaxed);
                    out_errors.store(0, std::memory_order_relaxed);
                    in_packets.store(0, std::memory_order_relaxed);
                    next_in_packet.store(0, std::memory_order_relaxed);
                    return ControlResult::handled();
                case e2e::proto::IsoRequest::set_in_delay:
                    in_delay_us.store(static_cast<std::uint32_t>(setup.value) * 1000u,
                                      std::memory_order_relaxed);
                    return ControlResult::handled();
                case e2e::proto::IsoRequest::set_fail_mask:
                    fail_mask.store(setup.value, std::memory_order_relaxed);
                    return ControlResult::handled();
                default:
                    return ControlResult::stall();
            }
        }

        // 非本设备定义的厂商请求：STALL，客户端用它验证错误路径
        return ControlResult::stall();
    }

private:
    std::atomic<std::uint32_t> in_delay_us{0};
    std::atomic<std::uint32_t> out_packets{0};
    std::atomic<std::uint32_t> out_bytes{0};
    std::atomic<std::uint32_t> out_errors{0};
    std::atomic<std::uint32_t> in_packets{0};
    std::atomic<std::uint32_t> next_in_packet{0};
    std::atomic<std::uint32_t> fail_mask{0};
};

}  // namespace

int main(int argc, char **argv) {
    std::uint16_t port = 53264;
    std::string busid = "1-1";
    for (int i = 1; i < argc; ++i) {
        if ((std::strcmp(argv[i], "-p") == 0 || std::strcmp(argv[i], "--port") == 0) && i + 1 < argc) {
            port = static_cast<std::uint16_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if ((std::strcmp(argv[i], "-b") == 0 || std::strcmp(argv[i], "--busid") == 0) && i + 1 < argc) {
            busid = argv[++i];
        }
        else {
            print_usage(argv[0]);
            return 2;
        }
    }

    spdlog::set_level(spdlog::level::info);

    // 接口 0 三个 alt：零带宽 / 1024 字节 IN+OUT / 512 字节 IN（bInterval=2）
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints =
                            {
                                    {},
                                    {
                                            UsbEndpoint{.address = 0x81,
                                                        .attributes = iso_attributes,
                                                        .max_packet_size = 1024,
                                                        .interval = 1},
                                            UsbEndpoint{.address = 0x02,
                                                        .attributes = iso_attributes,
                                                        .max_packet_size = 1024,
                                                        .interval = 1},
                                    },
                                    {
                                            UsbEndpoint{.address = 0x83,
                                                        .attributes = iso_attributes,
                                                        .max_packet_size = 512,
                                                        .interval = 2},
                                    },
                            },
            },
    };

    auto device = UsbDevice::make(busid, e2e::proto::vid, e2e::proto::pid_iso, std::move(interfaces), 1, 1, 0,
                                  "/usbipdcpp/e2e_vdev_iso", UsbSpeed::High);
    device->assign_interface_numbers();
    auto core = device->with_device_handler<DeviceHandler>();
    core->bind_interface(0, std::make_shared<IsoInterfaceHandler>(device->interfaces[0]));
    if (auto ec = core->setup_interface_handlers(); ec) {
        SPDLOG_ERROR("setup_interface_handlers failed: {}", ec.message());
        return 1;
    }
    // USB/IP 会话建立时通过 UrbExecutor::start 声明软件节拍，与 vudc 的帧服务语义一致

    Server server;
    if (server.add_device(std::move(device)) != AddDeviceStatus::Added) {
        SPDLOG_ERROR("添加设备失败：busid {} 已被占用", busid);
        return 1;
    }

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    SPDLOG_INFO("等时虚拟设备已启动：端口 {}，busid {}", port, busid);
    while (stop_requested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    server.stop();
    return 0;
}
