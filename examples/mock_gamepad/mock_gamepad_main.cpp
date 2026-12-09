#include <cmath>
#include <iostream>
#include <numbers>
#include <thread>

#include "../example_utils.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/GamepadHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_gamepad", "USB/IP virtual gamepad device");
    // e2e 测试只验证枚举时可以关掉演示线程
    opts.add_options()("no-demo", "Do not send demo input, just enumerate");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    bool demo = result.count("no-demo") == 0;

    spdlog::set_level(spdlog::level::info);

    auto mock_gamepad = UsbDevice::make(busid, 0x1234, 0x5680,
                                        {GamepadHandler::make_interface(0x81, 0x01)},
                                        1, 1, 0, "/usbipdcpp/mock_gamepad");
    auto device_handler = mock_gamepad->with_handler<SimpleVirtualDeviceHandler>();
    auto gp_handler = device_handler->bind_interface<GamepadHandler>(0);
    if (!check_setup_result(device_handler->setup_interface_handlers())) return 1;

    auto &gp = *gp_handler;

    Server server;
    server.add_device(std::move(mock_gamepad));

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Mock gamepad started on port {}, busid {}", port, busid);
    SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);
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
    server.stop();

    return 0;
}
