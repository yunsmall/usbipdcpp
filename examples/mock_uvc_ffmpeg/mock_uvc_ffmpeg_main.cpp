#include <spdlog/spdlog.h>

#include <array>
#include <iostream>

#include "../example_utils.h"
#include "FfmpegSource.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/functions/UvcCameraFunction.h"
#include "usbipdcpp/device/devices/UvcHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_uvc_ffmpeg", "USB/IP virtual UVC camera — FFmpeg video source");
    opts.add_options()
        ("v,video", "Video file path", cxxopts::value<std::string>()->default_value("video.mp4"))
        ("passthrough", "Passthrough MJPEG/H264 without transcoding");
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    auto video_path = result["video"].as<std::string>();
    auto passthrough = result.count("passthrough") > 0;

    spdlog::set_level(spdlog::level::trace);

    auto source = std::make_unique<FfmpegSource>(video_path, passthrough);
    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5681)
                         .set_path("/usbipdcpp/mock_uvc_ffmpeg")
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

    SPDLOG_INFO("Mock UVC camera (FFmpeg) started on port {}, busid {}", port, busid);
    SPDLOG_INFO("Video: {}", video_path);
    SPDLOG_INFO("Connect: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    server.stop();
    return 0;
}
