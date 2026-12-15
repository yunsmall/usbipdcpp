#include <array>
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
#include "usbipdcpp/device/devices/GamepadHandler.h"

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
#include "../example_raw_gadget.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_gamepad", "Virtual gamepad device (USB/IP or raw-gadget)");
    // e2e 测试只验证枚举时可以关掉演示线程
    opts.add_options()("no-demo", "Do not send demo input, just enumerate");
    opts.add_options()("transport", "Transport backend: usbip | raw-gadget",
                       cxxopts::value<std::string>()->default_value("usbip"))
            ("u,udc", "UDC name under /sys/class/udc (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc.0"))
            ("d,driver", "UDC driver name (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc"));
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    bool demo = result.count("no-demo") == 0;
    const auto transport = result["transport"].as<std::string>();

    spdlog::set_level(spdlog::level::info);

    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<GamepadHandler> gp_handler;
    std::unique_ptr<Server> server;
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    std::unique_ptr<raw_gadget::Gadget> gadget;
#endif

    if (transport == "usbip") {
        device = UsbDevice::make(busid, 0x1234, 0x5680, {GamepadHandler::make_interface(0x81, 0x01)});
        auto device_handler = device->with_device_handler<DeviceHandler>();
        gp_handler = device_handler->bind_interface<GamepadHandler>(0);
        if (!gp_handler || device_handler->setup_interface_handlers()) {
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
        SPDLOG_INFO("Mock gamepad started on port {}, busid {}", port, busid);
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
        const auto in_ep = allocator->allocate(EndpointAttributes::Interrupt, true, 16);
        if (!in_ep) {
            SPDLOG_ERROR("UDC {} 没有可用的中断 IN 端点", udc.udc_name);
            return 1;
        }
        const auto out_ep = allocator->allocate(EndpointAttributes::Interrupt, false, 16);
        const auto out_address = out_ep ? static_cast<std::uint8_t>(*out_ep) : std::uint8_t{0};
        device = UsbDevice::make("1-1", 0x1234, 0x5680,
                                 {GamepadHandler::make_interface(static_cast<std::uint8_t>(*in_ep), out_address)},
                                 1, 1, 0, "/usbipdcpp/mock_gamepad", UsbSpeed::High);
        auto device_handler = device->with_device_handler<DeviceHandler>();
        gp_handler = device_handler->bind_interface<GamepadHandler>(0);
        if (!gp_handler || device_handler->setup_interface_handlers()) {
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
    auto &gp = *gp_handler;
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    // 演示线程：D-pad 旋转 + 左摇杆画圆
    std::atomic<bool> running{true};
    std::thread demo_thread;
    if (demo) {
        demo_thread = std::thread([&]() {
            constexpr int steps = 16;
            int step = 0;
            while (running) {
                // D-pad 旋转
                auto hat = static_cast<GamepadHandler::HatDirection>(step % 8);
                gp.set_hat(hat);

                // 左摇杆画圆
                double angle = step * 2.0 * std::numbers::pi / steps;
                int16_t x = static_cast<int16_t>(std::sin(angle) * 16384);
                int16_t y = static_cast<int16_t>(std::cos(angle) * 16384);
                gp.set_axis(0, x);
                gp.set_axis(1, y);

                // 按下按钮 0（A 键）
                gp.set_button(0, step % 2 == 0);

                step = (step + 1) % steps;
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            gp.release_all_buttons();
            gp.set_hat(GamepadHandler::HatDirection::Center);
            gp.set_axis(0, 0);
            gp.set_axis(1, 0);
        });
    }

    // 主机经中断 OUT 下发震动强度时打印变化（验证输出报告链路；
    // 普通无震动报告的主机不会发，日志保持安静）
    std::thread rumble_thread([&]() {
        auto last_left = gp.get_rumble_left();
        auto last_right = gp.get_rumble_right();
        while (running) {
            auto left = gp.get_rumble_left();
            auto right = gp.get_rumble_right();
            if (left != last_left || right != last_right) {
                SPDLOG_INFO("Rumble changed: left={} right={}", left, right);
                last_left = left;
                last_right = right;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    wait_for_exit();
    running = false;
    if (demo_thread.joinable()) {
        demo_thread.join();
    }
    rumble_thread.join();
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
