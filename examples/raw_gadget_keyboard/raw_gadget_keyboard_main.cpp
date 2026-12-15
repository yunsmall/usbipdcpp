// raw-gadget 虚拟键盘：把设备直接枚举到本机 UDC 上（Linux，需要 root）。
// 端点地址不能用固定值：先 query_endpoints() 查 UDC 支持哪些端点，再按返回的
// 地址创建设备。dummy_hcd 的中断 IN 端点就是 ep5in-int（0x85）。
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "../example_utils.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

int main(int argc, char **argv) {
    cxxopts::Options opts("raw_gadget_keyboard",
                          "Virtual keyboard exposed on the local UDC via raw-gadget (Linux, root)");
    opts.add_options()
        ("u,udc", "UDC name under /sys/class/udc", cxxopts::value<std::string>()->default_value("dummy_udc.0"))
        ("d,driver", "UDC driver name", cxxopts::value<std::string>()->default_value("dummy_udc"))
        ("no-demo", "Do not inject key presses, just enumerate")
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
    const auto in_ep = pool.allocate(EndpointAttributes::Interrupt, true, 16);
    if (!in_ep) {
        std::fprintf(stderr, "UDC %s has no free interrupt IN endpoint\n", udc_name.c_str());
        return 1;
    }
    std::printf("keyboard uses interrupt IN endpoint 0x%02x\n", *in_ep);

    auto device = UsbDevice::make("1-1", 0x1234, 0x5679,
                                  {KeyboardHandler::make_interface(static_cast<std::uint8_t>(*in_ep))},
                                  1, 1, 0, "/usbipdcpp/raw_gadget_keyboard", UsbSpeed::High);
    auto device_handler = device->with_device_handler<DeviceHandler>();
    auto keyboard_ptr = device_handler->bind_interface<KeyboardHandler>(0);
    if (!keyboard_ptr || device_handler->setup_interface_handlers()) {
        std::fprintf(stderr, "failed to create virtual keyboard\n");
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

    // 自动按键（e2e 用 --no-demo 关掉，避免向宿主机持续输入 A）
    std::thread key_thread;
    if (demo) {
        key_thread = std::thread([&] {
            while (running) {
                keyboard_ptr->press_key(0x04); // HID Usage 'a'
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                keyboard_ptr->release_key(0x04);
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        });
    }

    // 主机下发的 LED 状态（Caps Lock 等）变化时打日志
    std::thread led_thread([&] {
        auto last_led = keyboard_ptr->get_led_status();
        while (running) {
            auto led = keyboard_ptr->get_led_status();
            if (led != last_led) {
                std::printf("LED status changed: 0x%02x\n", led);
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
    gadget.stop();
    std::printf("device removed\n");
    return 0;
}
