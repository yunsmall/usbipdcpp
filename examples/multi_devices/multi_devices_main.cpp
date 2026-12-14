#include <iostream>

#include <spdlog/spdlog.h>

#include "../example_utils.h"
#include "device_factory.h"
#include "usbipdcpp/transport/usbip/Server.h"

using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("multi_devices", "USB/IP multi-device server");
    opts.add_options()("n,count", "Number of virtual devices", cxxopts::value<int>()->default_value("10"));
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto count = result["count"].as<int>();

    // 设置日志级别
    spdlog::set_level(spdlog::level::debug);

    SPDLOG_INFO("Starting multi-device USB/IP server");

    // 创建虚拟设备
    auto devices = DeviceFactory::create_devices(count);

    // 创建服务器
    usbipdcpp::usbip::Server server;

    // 将所有设备添加到服务器（devices 持有 UsbDevice，DeviceHandler 随桥存活）
    for (auto &device: devices) {
        server.add_device(device);
    }

    // 设置监听端点
    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};

    // 启动服务器
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Server started on port {} with {} devices", port, devices.size());
    SPDLOG_INFO("Use 'usbip list -r localhost --tcp-port {}' to list devices", port);
    SPDLOG_INFO("Use 'usbip attach -r localhost --tcp-port {} -b 1-X' to attach a device", port);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    // 打印所有绑定的设备
    server.print_bound_devices();

    wait_for_exit();

    SPDLOG_INFO("Stopping server...");
    server.stop();

    SPDLOG_INFO("Server stopped");
    return 0;
}
