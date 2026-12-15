#include <array>
#include <atomic>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <spdlog/spdlog.h>

#include "../example_utils.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/device/devices/RelativeMouseHandler.h"

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
#include "../example_raw_gadget.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("multi_interface_hid",
                                     "Composite device: relative mouse + keyboard (USB/IP or raw-gadget)");
    // e2e 默认只验证枚举：示例启动后会持续移动鼠标/敲键盘，自动化测试里
    // 不能向宿主机注入输入
    opts.add_options()("no-demo", "Do not inject mouse/keyboard input, just enumerate");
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

    spdlog::set_level(spdlog::level::trace);

    std::uint8_t mouse_ep = 0x81;
    std::uint8_t keyboard_ep = 0x82;
    UsbSpeed speed = UsbSpeed::Low;
    std::unique_ptr<Server> server;
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    std::unique_ptr<raw_gadget::Gadget> gadget;
    std::optional<raw_gadget::UdcOptions> raw_udc;
#endif

    if (transport == "raw-gadget") {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        const raw_gadget::UdcOptions udc{.driver_name = result["driver"].as<std::string>(),
                                         .udc_name = result["udc"].as<std::string>()};
        error_code ec;
        auto allocator = example::RawEndpointAllocator::create(udc, UsbSpeed::High, ec);
        if (!allocator) {
            SPDLOG_ERROR("查询 UDC {} 端点失败：{}", udc.udc_name, ec.message());
            return 1;
        }
        const auto mouse = allocator->allocate(EndpointAttributes::Interrupt, true, 8);
        const auto keyboard = allocator->allocate(EndpointAttributes::Interrupt, true, 16);
        if (!mouse || !keyboard) {
            SPDLOG_ERROR("UDC {} 没有足够的 HID 中断端点", udc.udc_name);
            return 1;
        }
        mouse_ep = static_cast<std::uint8_t>(*mouse);
        keyboard_ep = static_cast<std::uint8_t>(*keyboard);
        speed = UsbSpeed::High;
        raw_udc = udc;
#else
        SPDLOG_ERROR("raw-gadget 传输不可用（需要 Linux 且编译了 usbipdcpp_raw_gadget）");
        return 1;
#endif
    }
    else if (transport != "usbip") {
        SPDLOG_ERROR("未知 transport: {}（支持 usbip | raw-gadget）", transport);
        return 1;
    }

    // 接口 0: 相对鼠标；接口 1: 键盘
    auto device = UsbDevice::make(transport == "raw-gadget" ? "1-1" : busid, 0x1234, 0x5679,
                                  {RelativeMouseHandler::make_interface(mouse_ep),
                                   KeyboardHandler::make_interface(keyboard_ep)},
                                  1, 1, 0, "/usbipdcpp/multi_interface_hid", speed);
    device->assign_interface_numbers();
    auto device_handler = device->with_device_handler<DeviceHandler>();
    auto mouse_handler = device_handler->bind_interface<RelativeMouseHandler>(0);
    auto keyboard_handler = device_handler->bind_interface<KeyboardHandler>(1);
    if (!mouse_handler || !keyboard_handler || device_handler->setup_interface_handlers()) {
        SPDLOG_ERROR("创建设备失败：接口处理器绑定失败");
        return 1;
    }
    auto &mouse = *mouse_handler;
    auto &keyboard = *keyboard_handler;

    if (transport == "usbip") {
        server = std::make_unique<Server>();
        server->add_device(device);
        asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
        if (auto ec = server->start(endpoint); ec) {
            SPDLOG_ERROR("服务器启动失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("Multi-interface HID started on port {}, busid {}", port, busid);
        SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);
    }
    else {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        error_code ec;
        gadget = std::make_unique<raw_gadget::Gadget>(device, raw_gadget::GadgetOptions{.udc = *raw_udc});
        ec = gadget->start();
        if (ec) {
            SPDLOG_ERROR("启动 raw-gadget 失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("device presented on {}; press Ctrl+C / SIGTERM to stop", raw_udc->udc_name);
#endif
    }

    SPDLOG_INFO("Interface 0: relative mouse (square pattern)");
    SPDLOG_INFO("Interface 1: keyboard (a-z typing)");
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
