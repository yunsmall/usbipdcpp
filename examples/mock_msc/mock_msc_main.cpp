#include <cstdio>
#include <string>

#include "../example_utils.h"
#include "MscDevice.h"

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#endif

#include "usbipdcpp/usbipdcpp_usbip.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

namespace {

int run_usbip(const mock_msc::DeviceOptions &device_options, std::uint16_t port) {
    auto device = mock_msc::make_device(device_options);
    if (device.usb_device == nullptr) {
        return 1;
    }

    Server server;
    server.add_device(device.usb_device);

    const asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Mock MSC (USB Flash Drive) started on port {}, busid {}", port, device_options.busid);
    SPDLOG_INFO("Image: {}", device_options.image_path);
    SPDLOG_INFO("Connect: usbip attach -r <host> -b {}", device_options.busid);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    SPDLOG_INFO("Stopping...");
    server.stop();
    return 0;
}

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
int run_raw_gadget(mock_msc::DeviceOptions device_options, const std::string &udc_name,
                   const std::string &driver_name) {
    if (device_options.speed != UsbSpeed::High) {
        std::fprintf(stderr, "raw-gadget 模式当前只支持高速（--super 请用 USB/IP 模式）\n");
        return 1;
    }

    const raw_gadget::UdcOptions udc{.driver_name = driver_name, .udc_name = udc_name};
    error_code ec;
    const auto endpoints = raw_gadget::query_endpoints(udc, UsbSpeed::High, ec);
    if (ec) {
        std::fprintf(stderr, "query UDC %s endpoints failed: %s\n", udc_name.c_str(), ec.message().c_str());
        return 1;
    }
    raw_gadget::EndpointPool pool(endpoints);
    constexpr std::uint16_t bulk_packet_size = 512;
    const auto in_ep = pool.allocate(EndpointAttributes::Bulk, true, bulk_packet_size);
    const auto out_ep = pool.allocate(EndpointAttributes::Bulk, false, bulk_packet_size);
    if (!in_ep || !out_ep) {
        std::fprintf(stderr, "UDC %s has no free bulk IN/OUT endpoint pair\n", udc_name.c_str());
        return 1;
    }
    device_options.in_ep = static_cast<std::uint8_t>(*in_ep);
    device_options.out_ep = static_cast<std::uint8_t>(*out_ep);

    auto device = mock_msc::make_device(device_options);
    if (device.usb_device == nullptr) {
        return 1;
    }
    raw_gadget::Gadget gadget(device.usb_device, {.udc = udc});
    ec = gadget.start();
    if (ec) {
        std::fprintf(stderr, "start raw-gadget failed: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("device presented on %s; bulk IN 0x%02x, bulk OUT 0x%02x\n", udc_name.c_str(),
                device_options.in_ep, device_options.out_ep);
    std::printf("press Ctrl+C / SIGTERM to stop\n");

    wait_for_exit();

    gadget.stop();
    std::printf("device removed\n");
    return 0;
}
#endif

} // namespace

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_msc", "Virtual USB flash drive (USB/IP or raw-gadget)");
    opts.add_options()
            ("i,image", "Disk image path", cxxopts::value<std::string>()->default_value("disk.img"))
            ("memory-mb", "Use a pure in-memory backend of this size (MB); ignores --image",
             cxxopts::value<std::uint64_t>()->default_value("0"))
            ("super", "Export as SuperSpeed (USB 3.0; USB/IP only)")
            ("transport", "Transport backend: usbip | raw-gadget",
             cxxopts::value<std::string>()->default_value("usbip"))
            ("u,udc", "UDC name under /sys/class/udc (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc.0"))
            ("d,driver", "UDC driver name (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc"));
    auto result = parse_example_args(opts, argc, argv);

    mock_msc::DeviceOptions device_options{
            .busid = result["busid"].as<std::string>(),
            .image_path = result["image"].as<std::string>(),
            .memory_blocks = result["memory-mb"].as<std::uint64_t>() * 1024 * 1024 / 512,
            .speed = result.count("super") ? UsbSpeed::Super : UsbSpeed::High,
    };
    const auto transport = result["transport"].as<std::string>();

    spdlog::set_level(spdlog::level::trace);

    if (transport == "usbip") {
        return run_usbip(device_options, result["port"].as<std::uint16_t>());
    }
    if (transport == "raw-gadget") {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        return run_raw_gadget(device_options, result["udc"].as<std::string>(),
                              result["driver"].as<std::string>());
#else
        std::fprintf(stderr, "raw-gadget 传输不可用（需要 Linux 且编译了 usbipdcpp_raw_gadget）\n");
        return 1;
#endif
    }

    std::fprintf(stderr, "未知 transport: %s（支持 usbip | raw-gadget）\n", transport.c_str());
    return 1;
}
