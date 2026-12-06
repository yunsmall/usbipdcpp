// 在 termux 里由 termux-usb 拉起：argv[1] 是 termux-usb 传进来的设备 fd，
// 把该物理设备通过 usbredir 导出，供 PC 上的 QEMU usb-redir / SPICE 连接。
// 用法示例：termux-usb -e ./termux_usbredir /dev/bus/usb/001/002
#include <asio.hpp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>

#include <libusb-1.0/libusb.h>
#include <spdlog/spdlog.h>

#include "usbipdcpp/transport/usbredir/LibusbServer.h"

using namespace usbipdcpp::libusb;
using namespace usbipdcpp::usbredir;

namespace {

constexpr auto listen_port_env = "USBIPDCPP_LISTEN_PORT";

std::uint16_t parse_listen_port_from_env() {
    const char *value = std::getenv(listen_port_env);
    constexpr std::uint16_t default_port = 4000;
    if (value == nullptr) {
        spdlog::info("{} is not defined, use default port {}", listen_port_env, default_port);
        return default_port;
    }
    unsigned int parsed = 0;
    if (sscanf(value, "%u", &parsed) != 1 || parsed == 0 || parsed > 65535) {
        SPDLOG_WARN("Parse {} as port failed, use default port {}", listen_port_env, default_port);
        return default_port;
    }
    spdlog::info("get listen port {} from {}", parsed, listen_port_env);
    return static_cast<std::uint16_t>(parsed);
}

} // namespace

int main(int argc, char **argv) {
    spdlog::set_level(spdlog::level::trace);

    if (argc <= 1) {
        SPDLOG_ERROR("You must pass an fd argument (start this program with termux-usb -e)");
        return -1;
    }
    intptr_t fd;
    if (sscanf(argv[1], "%td", &fd) != 1) {
        SPDLOG_ERROR("Parse fd failed");
        return -1;
    }
    auto listen_port = parse_listen_port_from_env();

    // termux-usb 已经通过了 Android 的 USB 权限检查，libusb 不再重复请求
    libusb_set_option(nullptr, LIBUSB_OPTION_WEAK_AUTHORITY);
    int err = libusb_init(nullptr);
    if (err) {
        SPDLOG_ERROR("libusb_init failed: {}", libusb_strerror(err));
        return 1;
    }

    LibusbServer server;
    server.set_device_removed_callback(
            [] { SPDLOG_WARN("physical device removed; current session closed"); });

    HostDeviceError host_err = HostDeviceError::None;
    if (!server.set_device_by_fd(fd, host_err)) {
        SPDLOG_ERROR("set_device_by_fd failed: {}", static_cast<int>(host_err));
        libusb_exit(nullptr);
        return -1;
    }

    asio::ip::tcp::endpoint endpoint(asio::ip::tcp::v4(), listen_port);
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("usbredir server start failed: {}", ec.message());
        libusb_exit(nullptr);
        return 1;
    }

    SPDLOG_INFO("usbredir server listening on TCP {}", listen_port);
    std::cout << "connect with QEMU: -device usb-redir,chardev=redir -chardev socket,id=redir,host=<phone-ip>,port="
              << listen_port << std::endl;
    spdlog::info("enter anything to stop the server");

    std::string line;
    std::getline(std::cin, line);

    server.stop();
    libusb_exit(nullptr);
    return 0;
}
