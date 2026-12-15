// raw-gadget 通用管道设备：bulk IN/OUT 回显，直接枚举到本机 UDC 上
// （Linux，需要 root）。端点地址按 query_endpoints() 的结果分配。
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "../example_utils.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/PipeHandler.h"
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

int main(int argc, char **argv) {
    cxxopts::Options opts("raw_gadget_pipe",
                          "Generic bulk pipe exposed on the local UDC via raw-gadget (Linux, root)");
    opts.add_options()
        ("u,udc", "UDC name under /sys/class/udc", cxxopts::value<std::string>()->default_value("dummy_udc.0"))
        ("d,driver", "UDC driver name", cxxopts::value<std::string>()->default_value("dummy_udc"))
        ("no-demo", "Do not start the periodic sender, just enumerate")
        ("h,help", "Print help");
    auto result = parse_example_args(opts, argc, argv);
    const auto udc_name = result["udc"].as<std::string>();
    const auto driver_name = result["driver"].as<std::string>();
    const bool demo = result.count("no-demo") == 0;

    const raw_gadget::UdcOptions udc{.driver_name = driver_name, .udc_name = udc_name};

    error_code ec;
    const auto endpoints = raw_gadget::query_endpoints(udc, UsbSpeed::High, ec);
    if (ec) {
        std::fprintf(stderr, "query UDC %s endpoints failed: %s\n", udc_name.c_str(), ec.message().c_str());
        return 1;
    }
    raw_gadget::EndpointPool pool(endpoints);
    // 高速 bulk 端点必须声明 wMaxPacketSize = 512（USB 2.0 §5.8.3），
    // dummy_hcd 会拒绝其他值；全速设备才用 8/16/32/64
    constexpr std::uint16_t bulk_packet_size = 512;
    const auto in_ep = pool.allocate(EndpointAttributes::Bulk, true, bulk_packet_size);
    const auto out_ep = pool.allocate(EndpointAttributes::Bulk, false, bulk_packet_size);
    if (!in_ep || !out_ep) {
        std::fprintf(stderr, "UDC %s has no free bulk IN/OUT endpoint pair\n", udc_name.c_str());
        return 1;
    }
    std::printf("pipe uses bulk IN 0x%02x, bulk OUT 0x%02x\n", *in_ep, *out_ep);

    // vendor 类接口：bulk IN + bulk OUT（通用管道，无类特定协议）
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF, // vendor specific
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = {{
                            UsbEndpoint{.address = *in_ep,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = bulk_packet_size,
                                        .interval = 0},
                            UsbEndpoint{.address = *out_ep,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = bulk_packet_size,
                                        .interval = 0},
                    }},
            },
    };

    auto device = UsbDevice::make("1-1", 0x1234, 0x5690, interfaces, 1, 1, 0, "/usbipdcpp/raw_gadget_pipe",
                                  UsbSpeed::High);
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(device->interfaces[0]);
    // 回显在 OUT 回调里同步完成，不再走 read() 队列和额外的回显线程；
    // IN FIFO 给足空间，try_write 在满时丢弃，不阻塞 raw-gadget 端点线程
    const std::uint8_t in_address = *in_ep;
    pipe.set_in_fifo_capacity(1 << 20);
    pipe.set_out_handler([&pipe, in_address](std::uint8_t, std::span<const std::uint8_t> data) {
        pipe.try_write(in_address, data);
    });
    auto device_handler = device->with_device_handler<DeviceHandler>();
    device_handler->bind_interface(0, pipe_interface);
    if (device_handler->setup_interface_handlers()) {
        std::fprintf(stderr, "failed to create virtual pipe device\n");
        return 1;
    }

    raw_gadget::Gadget gadget(device, {.udc = udc});
    ec = gadget.start();
    if (ec) {
        std::fprintf(stderr, "start raw-gadget failed: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("device presented on %s; press Ctrl+C / SIGTERM to stop\n", udc_name.c_str());

    std::atomic<bool> running{true};
    std::thread sender_thread;
    if (demo) {
        // 周期发送：每 2 秒一条计数消息，证明 IN 通道活着
        sender_thread = std::thread([&] {
            std::uint32_t count = 0;
            while (running) {
                auto msg = "message " + std::to_string(count++) + "\r\n";
                std::printf("periodic send %zu bytes\n", msg.size());
                pipe.write(PipeXfer{.ep = *in_ep, .data = data_type(msg.begin(), msg.end())}, 200);
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        });
    }

    wait_for_exit();
    running = false;
    if (sender_thread.joinable()) {
        sender_thread.join();
    }
    gadget.stop();
    std::printf("device removed\n");
    return 0;
}
