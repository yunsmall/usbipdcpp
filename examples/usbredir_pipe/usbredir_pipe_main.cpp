// usbredir 通用管道设备：把 bulk IN/OUT 回显设备通过 usbredir 协议导出到
// TCP，供 SPICE / QEMU usb-redir 使用。不需要 root。
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "../example_utils.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/PipeHandler.h"
#include "usbipdcpp/transport/usbredir/Server.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

int main(int argc, char **argv) {
    cxxopts::Options opts("usbredir_pipe",
                          "Generic bulk pipe exported over usbredir (SPICE / QEMU usb-redir)");
    opts.add_options()
        ("p,port", "TCP port", cxxopts::value<std::uint16_t>()->default_value("4000"))
        ("l,listen", "Listen address", cxxopts::value<std::string>()->default_value("127.0.0.1"))
        ("no-demo", "Do not start the periodic sender / echo threads, just enumerate")
        ("h,help", "Print help");
    auto result = parse_example_args(opts, argc, argv);
    const auto port = result["port"].as<std::uint16_t>();
    const auto listen = result["listen"].as<std::string>();
    const bool demo = result.count("no-demo") == 0;

    // vendor 类接口：bulk IN + bulk OUT（通用管道，无类特定协议）
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF, // vendor specific
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = {{
                            UsbEndpoint{.address = 0x81,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                            UsbEndpoint{.address = 0x02,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                    }},
            },
    };

    auto device = UsbDevice::make("1-1", 0x1234, 0x5690, interfaces, 1, 1, 0, "/usbipdcpp/usbredir_pipe",
                                  UsbSpeed::Full);
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(device->interfaces[0]);
    auto device_handler = device->with_device_handler<DeviceHandler>();
    device_handler->bind_interface(0, pipe_interface);
    if (device_handler->setup_interface_handlers()) {
        std::fprintf(stderr, "failed to create virtual pipe device\n");
        return 1;
    }

    usbredir::Server server;
    server.set_device(device);

    error_code ec;
    try {
        const auto address = asio::ip::make_address(listen);
        const asio::ip::tcp::endpoint endpoint{address, port};
        ec = server.start(endpoint);
    }
    catch (const std::exception &e) {
        std::fprintf(stderr, "invalid listen address %s: %s\n", listen.c_str(), e.what());
        return 1;
    }
    if (ec) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }

    std::printf("usbredir pipe listening on %s:%u\n", listen.c_str(),
                static_cast<unsigned>(server.endpoint().port()));
    std::printf("connect with a usbredir guest (QEMU: -device usb-redir,chardev=...)\n");
    std::printf("press Ctrl+C / SIGTERM to stop\n");

    std::atomic<bool> running{true};
    std::jthread echo_thread;
    std::jthread sender_thread;
    if (demo) {
        // 回显：收到的 OUT 数据原样发回
        echo_thread = std::jthread([&](std::stop_token stop_token) {
            PipeXfer xfer;
            while (!stop_token.stop_requested() && running.load(std::memory_order_acquire)) {
                if (pipe.read(xfer, 200)) {
                    std::printf("received %zu bytes on ep %02x, echoing\n", xfer.data.size(), xfer.ep);
                    pipe.write(PipeXfer{.ep = 0x81, .data = std::move(xfer.data)}, 200);
                }
            }
        });
        // 周期发送：每 2 秒一条计数消息，证明 IN 通道活着
        sender_thread = std::jthread([&](std::stop_token stop_token) {
            std::uint32_t count = 0;
            while (!stop_token.stop_requested() && running.load(std::memory_order_acquire)) {
                auto msg = "message " + std::to_string(count++) + "\r\n";
                std::printf("periodic send %zu bytes\n", msg.size());
                pipe.write(PipeXfer{.ep = 0x81, .data = data_type(msg.begin(), msg.end())},
                            200);
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        });
    }

    wait_for_exit();
    running.store(false, std::memory_order_release);
    if (echo_thread.joinable()) {
        echo_thread.join();
    }
    if (sender_thread.joinable()) {
        sender_thread.join();
    }
    server.stop();
    std::printf("server stopped\n");
    return 0;
}
