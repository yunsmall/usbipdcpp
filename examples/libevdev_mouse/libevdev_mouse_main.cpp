#include <spdlog/spdlog.h>

#include "libevdev_mouse.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include "../example_utils.h"
#include <iostream>
#include <mutex>
#include <poll.h>
#include <thread>

#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/transport/usbip/Session.h"
#include "usbipdcpp/device/DeviceHandler.h"

#include <libevdev/libevdev.h>

#include "Mouse.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;
using namespace usbipdcpp::umouse;

static std::atomic_bool should_exit{false};

void signal_handler(int sig) {
    should_exit = true;
}

int main(int argc, char **argv) {
    auto opts = make_example_options("libevdev_mouse", "USB/IP libevdev mouse passthrough");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();

    // 设置信号处理
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    auto mouses = findAllMouses();

    if (mouses.size() > 0) {
        std::cout << std::format("当前系统有{}个可用的鼠标设备", mouses.size()) << std::endl;
        for (std::size_t i = 0; i < mouses.size(); i++) {
            std::cout << std::format("第{}个鼠标设备：{}", i, mouses[i].name) << std::endl;
            std::cout << std::format("路径：{}", mouses[i].path.string()) << std::endl;
            std::cout << std::endl;
        }
        std::cout << std::format("请输入想使用的鼠标设备编号：");

        std::size_t index;
        while (std::cin >> index) {
            if (index < mouses.size()) {
                break;
            }
            std::cin.clear();
            std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
            std::cout << std::format("编号不合法，请重新输入") << std::endl;
        }
        MouseDevice opened_mouse;

        try {
            opened_mouse = openMouse(mouses[index].path);
        } catch (const std::exception &e) {
            std::cerr << e.what() << std::endl;
            return 1;
        }

        spdlog::set_level(spdlog::level::trace);

        // 5 按钮 + 滚轮 HID 鼠标，报告描述符由 handler 自己提供
        auto libevdev_mouse = UsbDevice::make(busid, 0x1234, 0x5678,
                                              {LibevdevMouseInterfaceHandler::make_interface(0x81)},
                                              1, 1, 0, "/usbipdcpp/libevdev_mouse", UsbSpeed::Low);
        auto device_handler = libevdev_mouse->with_device_handler<DeviceHandler>();
        auto mouse_ref = device_handler->bind_interface<LibevdevMouseInterfaceHandler>(0);
        if (!mouse_ref || device_handler->setup_interface_handlers()) {
            std::cerr << "failed to create virtual mouse" << std::endl;
            return 1;
        }

        Server server;

        asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};

        server.add_device(libevdev_mouse);

        if (auto ec = server.start(endpoint); ec) {
            SPDLOG_ERROR("服务器启动失败：{}", ec.message());
            return 1;
        }

        SPDLOG_INFO("Libevdev mouse started on port {}, busid {}", port, busid);
        SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);

        struct input_event ev;
        int rc;

        std::cout << "Reading mouse events. Press Ctrl+C to exit..." << std::endl;
        std::cout << "-------- Start of Event Group --------" << std::endl;

        // 使用 poll 监控文件描述符
        struct pollfd fds[1];
        fds[0].fd = opened_mouse.fd;
        fds[0].events = POLLIN;

        while (!should_exit) {
            // 等待事件（1000毫秒超时）
            int ret = poll(fds, 1, 1000);

            if (ret < 0) {
                SPDLOG_ERROR("poll error: {}", std::generic_category().message(errno));
                break;
            }

            if (ret == 0) {
                // 超时 - 无事件
                continue;
            }


            // 读取所有可用事件
            while ((rc = libevdev_next_event(opened_mouse.dev, LIBEVDEV_READ_FLAG_NORMAL, &ev)) == 0) {
                // std::cout<<"尝试获取锁"<<std::endl;
                mouse_ref->update_state([&](LibevdevMouseInterfaceHandler::State &state) {
                // std::cout<<"获取锁"<<std::endl;
                switch (ev.type) {
                    case EV_REL:
                        // 鼠标移动事件
                        switch (ev.code) {
                            case REL_X: {
                                state.move_horizontal = std::clamp(
                                        state.move_horizontal + ev.value, -127, 127);

                                std::cout << std::format("Mouse moved: X={}", ev.value) << std::endl;
                                break;
                            }

                            case REL_Y: {
                                state.move_vertical = std::clamp(
                                        state.move_vertical + ev.value, -127, 127);

                                std::cout << std::format("Mouse moved: Y={}", ev.value) << std::endl;
                                break;
                            }

                            case REL_WHEEL:
                                // mouse_interface_handler.wheel_vertical = ev.value;
                                std::cout << std::format("Mouse wheel: Vertical Ident={}", ev.value) << std::endl;
                                break;
                            case REL_HWHEEL:
                                std::cout << std::format("Mouse wheel: Horizontal Ident={}", ev.value) << std::endl;
                                break;
                            case REL_WHEEL_HI_RES: {
                                auto resized = ev.value / 120;
                                state.wheel_vertical = std::clamp(
                                        state.wheel_vertical + resized, -127, 127);

                                std::cout << std::format("Mouse wheel high resolution: Vertical={}", ev.value)
                                          << std::endl;
                                break;
                            }
                            case REL_HWHEEL_HI_RES:
                                std::cout << std::format("Mouse wheel high resolution: Horizontal={}", ev.value)
                                          << std::endl;
                                break;
                            default:
                                std::cout << std::format("Unknown relative event: code={}, value={}", ev.code, ev.value)
                                          << std::endl;
                        }
                        break;

                    case EV_KEY:
                        // 鼠标按键事件
                        switch (ev.code) {
                            case BTN_LEFT:
                                state.left_pressed = ev.value;
                                std::cout << std::format("Left button: {}", ev.value ? "PRESSED" : "RELEASED")
                                          << std::endl;
                                break;
                            case BTN_RIGHT:
                                state.right_pressed = ev.value;
                                std::cout << std::format("Right button: {}", ev.value ? "PRESSED" : "RELEASED")
                                          << std::endl;
                                break;
                            case BTN_MIDDLE:
                                state.middle_pressed = ev.value;
                                std::cout << std::format("Middle button: {}", ev.value ? "PRESSED" : "RELEASED")
                                          << std::endl;
                                break;
                            case BTN_SIDE:
                                state.side_pressed = ev.value;
                                std::cout << std::format("Side button: {}", ev.value ? "PRESSED" : "RELEASED")
                                          << std::endl;
                                break;
                            case BTN_EXTRA:
                                state.extra_pressed = ev.value;
                                std::cout << std::format("Extra button: {}", ev.value ? "PRESSED" : "RELEASED")
                                          << std::endl;
                                break;
                            default:
                                std::cout << std::format("Unknown key event: code={}, value={}", ev.code, ev.value)
                                          << std::endl;
                        }
                        break;

                    case EV_SYN:
                        // 同步事件 - 表示一组事件结束
                        if (ev.code == SYN_REPORT) {
                            std::cout << "-------- End of Event Group --------" << std::endl;
                        }
                        break;

                    default:
                        std::cout << std::format("Unknown event type: {}, code={}, value={}", ev.type, ev.code,
                                                 ev.value)
                                  << std::endl;
                }
                });
            }

            if (rc != -EAGAIN) {
                SPDLOG_ERROR("error when reading event: {}", std::generic_category().message(errno));
                break;
            }
        }

        SPDLOG_INFO("正在退出...");

        closeMouse(opened_mouse);

        server.stop();

        SPDLOG_INFO("已退出");
    }
    else {
        std::cout << "！无可使用的鼠标设备" << std::endl;
    }


    return 0;
}
