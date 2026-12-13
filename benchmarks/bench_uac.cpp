// UAC 麦克风 ISO IN 吞吐基准：VirtualDeviceBuilder + UacMicrophoneFunction，
// 进程内 DCD 驱动，不经过 USB/IP。
//
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，cmake --build <dir> --target bench_uac
// 用法：bench_uac [--seconds N]

#include <cstdint>
#include <cstdio>
#include <memory>

#include "bench_common.h"

#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/functions/UacFunction.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

int main(int argc, char **argv) {
    cxxopts::Options options("bench_uac", "UAC 麦克风 ISO IN 吞吐基准（进程内 DCD）");
    options.add_options()("seconds", "运行秒数", cxxopts::value<int>()->default_value("3"))(
            "h,help", "显示帮助");
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }
    const int seconds = std::max(1, result["seconds"].as<int>());

    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5684);
    builder.set_speed(UsbSpeed::High).set_path("/bench/uac");
    builder.add(std::make_unique<UacMicrophoneFunction>(std::make_unique<SineWaveSource>()));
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

    // AS 接口在功能里固定为第二个接口；ISO 包长取描述符里的端点值
    const auto as_index = 1;
    const auto iso_packet_size = device->interfaces[as_index].endpoints[1][0].max_packet_size;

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

    // AS 接口 alt1 才有 ISO IN 端点
    const SetupPacket set_interface{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = 1,
            .index = device->interfaces[as_index].interface_number,
            .length = 0,
    };
    setup_bytes = set_interface.to_bytes();
    backend.post_setup(setup_bytes.data());
    backend.poll();

    const auto stats = run_poll_loop(backend, seconds);
    backend.stop();

    report("uac", "iso-in", iso_packet_size, mock, stats);
    return finish(backend);
}
