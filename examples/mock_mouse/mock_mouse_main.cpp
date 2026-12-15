#include <array>
#include <atomic>
#include <cmath>
#include <iostream>
#include <memory>
#include <numbers>
#include <optional>
#include <thread>

#include <spdlog/spdlog.h>

#include "../example_utils.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/RelativeMouseHandler.h"

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
#include "../example_raw_gadget.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_mouse", "Virtual mouse device (USB/IP or raw-gadget)");
    opts.add_options()("circle", "Move cursor in a circle pattern");
    // e2e 测试只验证枚举时必须关掉自动移动，否则会干扰宿主机光标
    opts.add_options()("no-demo", "Do not move the cursor or click, just enumerate");
    opts.add_options()("transport", "Transport backend: usbip | raw-gadget",
                       cxxopts::value<std::string>()->default_value("usbip"))
            ("u,udc", "UDC name under /sys/class/udc (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc.0"))
            ("d,driver", "UDC driver name (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc"));
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    bool circle_mode = result.count("circle") > 0;
    bool demo = result.count("no-demo") == 0;
    const auto transport = result["transport"].as<std::string>();

    spdlog::set_level(spdlog::level::trace);

    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<RelativeMouseHandler> mouse_ptr;
    std::unique_ptr<Server> server;
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    std::unique_ptr<raw_gadget::Gadget> gadget;
#endif

    if (transport == "usbip") {
        device = UsbDevice::make(busid, 0x1234, 0x5678, {RelativeMouseHandler::make_interface(0x81)}, 1, 1,
                                 0, "/usbipdcpp/mock_mouse", UsbSpeed::Low);
        auto device_handler = device->with_device_handler<DeviceHandler>();
        mouse_ptr = device_handler->bind_interface<RelativeMouseHandler>(0);
        if (!mouse_ptr || device_handler->setup_interface_handlers()) {
            SPDLOG_ERROR("创建设备失败：接口处理器绑定失败");
            return 1;
        }
        server = std::make_unique<Server>();
        server->add_device(device);
        asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
        if (auto ec = server->start(endpoint); ec) {
            SPDLOG_ERROR("服务器启动失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("Mock mouse started on port {}, busid {}", port, busid);
    }
    else if (transport == "raw-gadget") {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        const raw_gadget::UdcOptions udc{.driver_name = result["driver"].as<std::string>(),
                                         .udc_name = result["udc"].as<std::string>()};
        error_code ec;
        auto allocator = example::RawEndpointAllocator::create(udc, UsbSpeed::High, ec);
        if (!allocator) {
            SPDLOG_ERROR("查询 UDC {} 端点失败：{}", udc.udc_name, ec.message());
            return 1;
        }
        const auto in_ep = allocator->allocate(EndpointAttributes::Interrupt, true, 8);
        if (!in_ep) {
            SPDLOG_ERROR("UDC {} 没有可用的中断 IN 端点", udc.udc_name);
            return 1;
        }
        device = UsbDevice::make("1-1", 0x1234, 0x5678,
                                 {RelativeMouseHandler::make_interface(static_cast<std::uint8_t>(*in_ep))},
                                 1, 1, 0, "/usbipdcpp/mock_mouse", UsbSpeed::High);
        auto device_handler = device->with_device_handler<DeviceHandler>();
        mouse_ptr = device_handler->bind_interface<RelativeMouseHandler>(0);
        if (!mouse_ptr || device_handler->setup_interface_handlers()) {
            SPDLOG_ERROR("创建设备失败：接口处理器绑定失败");
            return 1;
        }
        gadget = std::make_unique<raw_gadget::Gadget>(device, raw_gadget::GadgetOptions{.udc = udc});
        ec = gadget->start();
        if (ec) {
            SPDLOG_ERROR("启动 raw-gadget 失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("device presented on {}; press Ctrl+C / SIGTERM to stop", udc.udc_name);
#else
        SPDLOG_ERROR("raw-gadget 传输不可用（需要 Linux 且编译了 usbipdcpp_raw_gadget）");
        return 1;
#endif
    }
    else {
        SPDLOG_ERROR("未知 transport: {}（支持 usbip | raw-gadget）", transport);
        return 1;
    }
    if (circle_mode)
        SPDLOG_INFO("Mode: circle — cursor will trace a circle");
    else
        SPDLOG_INFO("Mode: toggle left button");
    if (server) {
        SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);
    }
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    std::atomic_bool running{true};
    std::thread mouse_thread;
    if (demo) {
        mouse_thread = std::thread([&]() {
            if (circle_mode) {
                const double step = 5.0;
                const int steps_per_circle = 60;
                int i = 0;
                while (running) {
                    double angle = 2.0 * std::numbers::pi * i / steps_per_circle;
                    auto dx = static_cast<std::int8_t>(-step * std::sin(angle));
                    auto dy = static_cast<std::int8_t>(step * std::cos(angle));
                    if (dx != 0 || dy != 0)
                        mouse_ptr->move(dx, dy);
                    i = (i + 1) % steps_per_circle;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            else {
                bool pressed = false;
                while (running) {
                    pressed = !pressed;
                    mouse_ptr->set_left_button(pressed);
                    SPDLOG_INFO("Left button: {}", pressed ? "PRESSED" : "RELEASED");
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
            }
        });
    }

    wait_for_exit();

    running = false;
    if (mouse_thread.joinable()) {
        mouse_thread.join();
    }
    if (server) {
        server->stop();
    }
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    if (gadget) {
        gadget->stop();
    }
#endif

    return 0;
}
