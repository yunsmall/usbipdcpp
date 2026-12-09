#include <iostream>
#include <thread>

#include "../example_utils.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_keyboard", "USB/IP virtual keyboard device");
    // e2e 测试只验证枚举时必须关掉自动按键，否则会持续向宿主机输入 A 键
    opts.add_options()("no-demo", "Do not inject key presses, just enumerate");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    bool demo = result.count("no-demo") == 0;

    spdlog::set_level(spdlog::level::trace);

    auto mock_keyboard = UsbDevice::make(busid, 0x1234, 0x5679,
                                         {KeyboardHandler::make_interface(0x81)},
                                         1, 1, 0, "/usbipdcpp/mock_keyboard", UsbSpeed::Full, 0xABCD);
    auto device_handler = mock_keyboard->with_handler<SimpleVirtualDeviceHandler>();
    auto kb_handler = device_handler->bind_interface<KeyboardHandler>(0);
    if (!check_setup_result(device_handler->setup_interface_handlers())) return 1;

    auto &kb = *kb_handler;

    Server server;
    server.add_device(std::move(mock_keyboard));

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Mock keyboard started on port {}, busid {}", port, busid);
    SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    // 每隔一秒按下/释放 A 键（--no-demo 时不启动）
    std::atomic<bool> running{true};
    std::thread key_thread;
    if (demo) {
        key_thread = std::thread([&]() {
            while (running) {
                kb.press_key(HIDKey::A);
                SPDLOG_INFO("Key A pressed");
                std::this_thread::sleep_for(std::chrono::milliseconds(500));

                kb.release_key(HIDKey::A);
                SPDLOG_INFO("Key A released");
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        });
    }

    // 主机下发的 LED 状态（Caps Lock 等）变化时打日志：e2e 写
    // /sys/class/leds/*capslock/brightness 后靠这条日志验证 SET_REPORT 链路
    std::thread led_thread([&]() {
        auto last_led = kb.get_led_status();
        while (running) {
            auto led = kb.get_led_status();
            if (led != last_led) {
                SPDLOG_INFO("LED status changed: 0x{:02x}", led);
                last_led = led;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    wait_for_exit();
    running = false;
    if (key_thread.joinable()) {
        key_thread.join();
    }
    led_thread.join();
    server.stop();

    return 0;
}
