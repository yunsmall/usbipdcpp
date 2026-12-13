// UVC 摄像头 ISO IN 吞吐基准：VirtualDeviceBuilder + UvcCameraFunction，
// 进程内 DCD 驱动。先发 VS_COMMIT_CONTROL 选定格式，再持续取等时帧。
//
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，cmake --build <dir> --target bench_uvc
// 用法：bench_uvc [--seconds N]

#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "bench_common.h"

#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/functions/UvcCameraFunction.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

constexpr std::uint16_t frame_width = 320;
constexpr std::uint16_t frame_height = 240;
/// 基准测数据路径而不是摄像头帧率：把帧间隔压到 100ns（UVC 单位），
/// 否则 30fps × 153.6KB 会把吞吐锁在 4.6MB/s
constexpr std::uint32_t frame_interval = 1;

} // namespace

int main(int argc, char **argv) {
    cxxopts::Options options("bench_uvc", "UVC 摄像头 ISO IN 吞吐基准（进程内 DCD）");
    options.add_options()("seconds", "运行秒数", cxxopts::value<int>()->default_value("3"))(
            "h,help", "显示帮助");
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }
    const int seconds = std::max(1, result["seconds"].as<int>());

    UvcEndpointConfig endpoints{};
    endpoints.vs_in = 0x81;
    endpoints.vs_max_packet = 1024;
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5685);
    builder.set_speed(UsbSpeed::High).set_path("/bench/uvc");
    builder.add(std::make_unique<UvcCameraFunction>(
            std::make_unique<ColorBarSource>(frame_width, frame_height, 30), endpoints));
    auto built = builder.build();
    if (!built) {
        std::fprintf(stderr, "build failed: %s\n", built.error.message().c_str());
        return 1;
    }
    auto device = built.device;
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device->handler);
    if (!bridge) {
        std::fprintf(stderr, "no device handler bridge\n");
        return 1;
    }
    auto core = bridge->device_handler();

    const auto vs_index = 1;
    const auto iso_packet_size = device->interfaces[vs_index].endpoints[1][0].max_packet_size;

    MockDcd mock;
    dcd::DcdOptions dcd_options{};
    dcd_options.in_request_length = iso_packet_size;
    dcd_options.event_queue_capacity = 64;
    dcd_options.max_events_per_poll = 32;
    dcd::DcdBackend backend(*core, mock, dcd_options);
    mock.backend = &backend;
    error_code ec;
    backend.start(ec);
    if (ec) {
        std::fprintf(stderr, "start failed: %s\n", ec.message().c_str());
        return 1;
    }

    const SetupPacket set_config{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    auto setup_bytes = set_config.to_bytes();
    backend.post_setup(setup_bytes.data());
    backend.poll();

    // VS_COMMIT_CONTROL 选定格式后 handler 才会输出真实帧
    UvcStreamingControl commit{};
    commit.dwFrameInterval = frame_interval;
    commit.dwMaxVideoFrameSize = static_cast<std::uint32_t>(frame_width) * frame_height * 2;
    commit.dwMaxPayloadTransferSize = iso_packet_size;
    const auto commit_bytes = commit.serialize();
    const SetupPacket commit_setup{
            .request_type = 0x21,
            .request = SET_CUR,
            .value = static_cast<std::uint16_t>(VS_COMMIT_CONTROL << 8),
            .index = device->interfaces[vs_index].interface_number,
            .length = static_cast<std::uint16_t>(commit_bytes.size()),
    };
    if (core->control(commit_setup, commit_bytes, {}).action != ControlAction::Handled) {
        std::fprintf(stderr, "VS_COMMIT_CONTROL failed\n");
        backend.stop();
        return 1;
    }

    // VS 接口 alt1 才有 ISO IN 端点
    const SetupPacket set_interface{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = 1,
            .index = device->interfaces[vs_index].interface_number,
            .length = 0,
    };
    setup_bytes = set_interface.to_bytes();
    backend.post_setup(setup_bytes.data());
    backend.poll();

    const auto stats = run_poll_loop(backend, seconds);
    backend.stop();

    report("uvc", "iso-in", iso_packet_size, mock, stats);
    return finish(backend);
}
