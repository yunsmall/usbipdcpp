#include <spdlog/spdlog.h>

#include <array>
#include <iostream>
#include <system_error>

#include "../example_utils.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/functions/UvcCameraFunction.h"
#include "usbipdcpp/device/devices/UvcHandler.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_uvc", "USB/IP virtual UVC camera");
    opts.add_options()
        ("width", "Video width", cxxopts::value<int>()->default_value("320"))
        ("height", "Video height", cxxopts::value<int>()->default_value("240"))
        ("fps", "Frame rate", cxxopts::value<int>()->default_value("15"));
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    auto width = result["width"].as<int>();
    auto height = result["height"].as<int>();
    auto fps = result["fps"].as<int>();

    spdlog::set_level(spdlog::level::trace);

    auto source = std::make_unique<ColorBarSource>(width, height, fps);
    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5681)
                         .set_path("/usbipdcpp/mock_uvc")
                         .set_speed(UsbSpeed::High)
                         .set_device_bcd(Version{1, 0, 0})
                         .add(make_uvc_camera_function(std::move(source)))
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }
    auto device = std::move(build.device);

    Server server;
    server.add_device(device);

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};

    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("Mock UVC camera started on port {}, busid {}, {}x{}@{}fps", port, busid, width, height, fps);
    SPDLOG_INFO("Connect: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    server.stop();
    return 0;
}
