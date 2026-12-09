#include <atomic>
#include <iostream>
#include <thread>

#include "../example_utils.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/device/devices/RelativeMouseHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("multi_interface_hid", "USB/IP composite device: relative mouse + keyboard");
    // e2e 默认只验证枚举：示例启动后会持续移动鼠标/敲键盘，自动化测试里
    // 不能向宿主机注入输入
    opts.add_options()("no-demo", "Do not inject mouse/keyboard input, just enumerate");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    bool demo = result.count("no-demo") == 0;

    spdlog::set_level(spdlog::level::trace);

    // 接口 0: 相对鼠标（make_interface 提供非 boot 的 HID 鼠标定义 03/00/00）
    // 接口 1: 键盘
    std::vector<UsbInterface> interfaces = {
            RelativeMouseHandler::make_interface(0x81),
            KeyboardHandler::make_interface(0x82),
    };

    auto device = UsbDevice::make(busid, 0x1234, 0x5679, interfaces, 1, 1, 0, "/usbipdcpp/multi_interface_hid",
                                  UsbSpeed::Low, 0xabcd);
    // 接口从 0 连续编号：按下标依次填 interface_number（多接口设备的 bInterfaceNumber 依赖它）
    device->assign_interface_numbers();
    auto device_handler = device->with_handler<SimpleVirtualDeviceHandler>();
    auto mouse_handler = device_handler->bind_interface<RelativeMouseHandler>(0);
    auto keyboard_handler = device_handler->bind_interface<KeyboardHandler>(1);
    if (!check_setup_result(device_handler->setup_interface_handlers())) return 1;

    auto &mouse = *mouse_handler;
    auto &keyboard = *keyboard_handler;

    Server server;
    server.add_device(std::move(device));

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Multi-interface HID started on port {}, busid {}", port, busid);
    SPDLOG_INFO("Interface 0: relative mouse (square pattern)");
    SPDLOG_INFO("Interface 1: keyboard (a-z typing)");
    SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    std::atomic<bool> running{true};

    // 鼠标线程：画正方形（右 → 下 → 左 → 上）；--no-demo 时不启动
    std::thread mouse_thread;
    if (demo) {
        mouse_thread = std::thread([&]() {
            constexpr std::int8_t speed = 5;
            constexpr int side_steps = 40; // 每边 40 步
            int dir = 0; // 0=右, 1=下, 2=左, 3=上
            int step = 0;
            while (running) {
                switch (dir) {
                case 0: mouse.move(speed, 0); break;
                case 1: mouse.move(0, speed); break;
                case 2: mouse.move(-speed, 0); break;
                case 3: mouse.move(0, -speed); break;
                }
                if (++step >= side_steps) {
                    step = 0;
                    dir = (dir + 1) % 4;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
    }

    // 键盘线程：a → z 每秒一个；--no-demo 时不启动
    std::thread keyboard_thread;
    if (demo) {
        keyboard_thread = std::thread([&]() {
            constexpr std::uint8_t HID_A = 0x04;
            while (running) {
                for (int i = 0; i < 26 && running; ++i) {
                    auto keycode = static_cast<std::uint8_t>(HID_A + i);
                    keyboard.press_key(keycode);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    keyboard.release_key(keycode);
                    std::this_thread::sleep_for(std::chrono::milliseconds(950));
                }
            }
        });
    }

    wait_for_exit();

    running = false;
    if (mouse_thread.joinable()) {
        mouse_thread.join();
    }
    if (keyboard_thread.joinable()) {
        keyboard_thread.join();
    }
    server.stop();

    return 0;
}
