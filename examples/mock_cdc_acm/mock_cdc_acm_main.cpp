#include <array>
#include <iostream>
#include <memory>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include "../example_utils.h"
#include "mock_cdc_acm.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/functions/CdcAcmFunction.h"

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
#include "../example_raw_gadget.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

namespace {

/// 用示例里的回显 handler 替换 CDC ACM 功能的默认 handler
class MockCdcAcmFunction : public CdcAcmFunction {
public:
    explicit MockCdcAcmFunction(CdcAcmEndpointConfig config = {}) : CdcAcmFunction(config) {
    }

protected:
    std::shared_ptr<CdcAcmCommunicationInterfaceHandler>
    create_communication_handler(UsbInterface &interface) override {
        return std::make_shared<MockCdcAcmCommunicationInterfaceHandler>(interface);
    }

    std::shared_ptr<CdcAcmDataInterfaceHandler> create_data_handler(UsbInterface &interface) override {
        return std::make_shared<MockCdcAcmDataInterfaceHandler>(interface);
    }
};

} // namespace

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_cdc_acm", "Virtual serial port device (USB/IP or raw-gadget)");
    opts.add_options()("transport", "Transport backend: usbip | raw-gadget",
                       cxxopts::value<std::string>()->default_value("usbip"))
            ("u,udc", "UDC name under /sys/class/udc (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc.0"))
            ("d,driver", "UDC driver name (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc"));
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    const auto transport = result["transport"].as<std::string>();

    spdlog::set_level(spdlog::level::debug);

    CdcAcmEndpointConfig endpoints_config{};
    UsbSpeed speed = UsbSpeed::Full;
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
        const auto notification = allocator->allocate(EndpointAttributes::Interrupt, true, 16);
        const auto data_in = allocator->allocate(EndpointAttributes::Bulk, true, 512);
        const auto data_out = allocator->allocate(EndpointAttributes::Bulk, false, 512);
        if (!notification || !data_in || !data_out) {
            SPDLOG_ERROR("UDC {} 没有足够的 CDC ACM 端点", udc.udc_name);
            return 1;
        }
        endpoints_config.interrupt_in = static_cast<std::uint8_t>(*notification);
        endpoints_config.data_in = static_cast<std::uint8_t>(*data_in);
        endpoints_config.data_out = static_cast<std::uint8_t>(*data_out);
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

    // 功能负责建接口、绑 handler、互连和 IAD；builder 负责编号、setup 顺序
    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5680)
                         .set_speed(speed)
                         .set_path("/usbipdcpp/mock_cdc_acm")
                         .add(std::make_unique<MockCdcAcmFunction>(endpoints_config))
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }
    auto device = std::move(build.device);

    if (transport == "usbip") {
        server = std::make_unique<Server>();
        server->add_device(device);
        asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
        if (auto ec = server->start(endpoint); ec) {
            SPDLOG_ERROR("服务器启动失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("Mock CDC ACM (virtual serial port) started on port {}, busid {}", port, busid);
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

    SPDLOG_INFO("Then use: screen /dev/ttyACMx or minicom");
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    SPDLOG_INFO("Stopping...");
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
