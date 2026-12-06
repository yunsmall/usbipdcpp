#include <iostream>

#include "../example_utils.h"
#include "mock_cdc_acm.h"
#include "usbipdcpp/usbipdcpp_usbip.h"
#include "usbipdcpp/device/CdcAcmFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

namespace {

/// 用示例里的回显 handler 替换 CDC ACM 功能的默认 handler
class MockCdcAcmFunction : public CdcAcmFunction {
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
    auto opts = make_example_options("mock_cdc_acm", "USB/IP virtual serial port device");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();

    spdlog::set_level(spdlog::level::debug);

    // 功能负责建接口、绑 handler、互连和 IAD；builder 负责编号、setup 顺序
    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5680)
                         .set_path("/usbipdcpp/mock_cdc_acm")
                         .add(std::make_unique<MockCdcAcmFunction>())
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }
    auto mock_cdc_acm = std::move(build.device);

    Server server;
    server.add_device(std::move(mock_cdc_acm));

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};

    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Mock CDC ACM (virtual serial port) started on port {}, busid {}", port, busid);
    SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("Then use: screen /dev/ttyACMx or minicom");
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    SPDLOG_INFO("Stopping server...");
    server.stop();

    return 0;
}
