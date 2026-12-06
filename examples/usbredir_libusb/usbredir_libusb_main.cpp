// 把本机物理 USB 设备通过 usbredir 导出（设备侧），供 QEMU usb-redir / SPICE 连接。
// 物理设备的 UsbDevice 模型由传输无关的 libusb 工厂构建，和虚拟设备走同一条路径。
#include <format>
#include <iostream>

#include <libusb-1.0/libusb.h>

#include "../example_utils.h"
#include "usbipdcpp/host/libusb/HostDevice.h"
#include "usbipdcpp/host/libusb/tools.h"
#include "usbipdcpp/transport/usbredir/Server.h"

using namespace usbipdcpp;
using namespace usbipdcpp::libusb;
using namespace usbipdcpp::usbredir;

namespace {

/// 打印本机设备列表。busid 是本机选择设备用的端口路径（如 "1-2.3"），
/// 不是 lsusb 的 "Bus 001 Device 004" 地址，所以必须由程序自己列出来
void list_devices() {
    libusb_device **devs = nullptr;
    int count = libusb_get_device_list(nullptr, &devs);
    if (count < 0) {
        std::cerr << "libusb_get_device_list failed: " << libusb_strerror(count) << std::endl;
        return;
    }

    std::cout << std::format("{:<12} {:<9} {}\n", "busid", "VID:PID", "device");
    for (int i = 0; i < count; ++i) {
        libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(devs[i], &desc)) {
            continue;
        }
        // 取名字要打开设备；没有权限的设备会退化成 Unknown，不影响 busid 列
        auto [manufacturer, product] = get_device_names(devs[i]);
        auto hub_mark = desc.bDeviceClass == LIBUSB_CLASS_HUB ? " [hub, skipped by default]" : "";
        std::cout << std::format("{:<12} {:04x}:{:04x}  {} {}{}\n", get_device_busid(devs[i]), desc.idVendor,
                                 desc.idProduct, manufacturer, product, hub_mark);
    }
    libusb_free_device_list(devs, 1);
}

const char *host_device_error_name(HostDeviceError err) {
    switch (err) {
        case HostDeviceError::None:
            return "none";
        case HostDeviceError::InvalidDevice:
            return "invalid device";
        case HostDeviceError::OpenFailed:
            return "open failed";
        case HostDeviceError::DescriptorFailed:
            return "failed to read device descriptor";
        case HostDeviceError::ConfigFailed:
            return "failed to read active configuration";
        case HostDeviceError::HubFiltered:
            return "device is a hub (skipped by default)";
        case HostDeviceError::Filtered:
            return "device filtered out";
    }
    return "unknown error";
}

} // namespace

int main(int argc, char **argv) {
    // 不用 make_example_options：这里 busid 是必填的（物理设备没有默认设备），
    // 共用模板的默认值 "1-1" 会误导用户
    cxxopts::Options opts("usbredir_libusb", "Export a local USB device over usbredir");
    opts.add_options()
            ("p,port", "TCP port", cxxopts::value<std::uint16_t>()->default_value("53240"))
            ("b,busid", "Local device busid (see --list)", cxxopts::value<std::string>())
            ("l,list", "List local USB devices and exit")
            ("h,help", "Print help");
    auto result = parse_example_args(opts, argc, argv);

    int err = libusb_init(nullptr);
    if (err) {
        std::cerr << "libusb_init failed: " << libusb_strerror(err) << std::endl;
        return 1;
    }

    if (result.count("list")) {
        list_devices();
        libusb_exit(nullptr);
        return 0;
    }

    // 没给 busid 就直接列出来，免得用户还得离开程序去猜格式
    if (!result.count("busid")) {
        std::cerr << "--busid is required. Local devices:\n\n";
        list_devices();
        libusb_exit(nullptr);
        return 1;
    }
    const auto busid = result["busid"].as<std::string>();
    const auto port = result["port"].as<std::uint16_t>();

    // find_by_busid 返回持有引用的设备；make_host_device 会接管这个引用
    auto *native = find_by_busid(busid);
    if (!native) {
        std::cerr << "device " << busid << " not found. Local devices:\n\n";
        list_devices();
        libusb_exit(nullptr);
        return 1;
    }

    HostDeviceError host_err = HostDeviceError::None;
    auto device = make_host_device(native, {}, host_err);
    if (!device) {
        std::cerr << "failed to export device " << busid << ": " << host_device_error_name(host_err) << std::endl;
        libusb_exit(nullptr);
        return 1;
    }

    Server server;
    server.set_device(device);
    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        std::cerr << "failed to start usbredir server: " << ec.message() << std::endl;
        libusb_exit(nullptr);
        return 1;
    }

    std::cout << "usbredir server on TCP " << port << ", exporting " << busid << std::endl;
    std::cout << "(busid only selects the local device; usbredir itself has no busid concept)" << std::endl;
    std::cout << "connect with QEMU: -device usb-redir,chardev=redir -chardev socket,id=redir,host=...,port="
              << port << std::endl;

    wait_for_exit();
    server.stop();
    libusb_exit(nullptr);
    return 0;
}
