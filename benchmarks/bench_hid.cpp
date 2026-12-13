// HID 键盘中断 IN 吞吐基准：进程内 DCD，测报告入队与中断端点路径。
//
// 业务线程不断 press/release 同一个键，每次状态变化生成一份 8 字节报告；
// DCD 侧按中断端点请求把报告取走（主机轮询语义）。
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，cmake --build <dir> --target bench_hid

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "bench_common.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

constexpr std::uint8_t in_ep = 0x81;
constexpr std::size_t report_size = 8;

} // namespace

int main(int argc, char **argv) {
    cxxopts::Options options("bench_hid", "HID 键盘中断 IN 吞吐基准（进程内 DCD）");
    options.add_options()("seconds", "运行秒数", cxxopts::value<int>()->default_value("3"))(
            "h,help", "显示帮助");
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }
    const int seconds = std::max(1, result["seconds"].as<int>());

    auto device = UsbDevice::make("1-1", 0x1234, 0x5679, {KeyboardHandler::make_interface(in_ep)},
                                  1, 1, 0, "/bench/hid", UsbSpeed::High);
    auto core = device->with_device_handler<DeviceHandler>();
    auto keyboard = core->bind_interface<KeyboardHandler>(0);
    if (!keyboard || core->setup_interface_handlers()) {
        std::fprintf(stderr, "setup_interface_handlers failed\n");
        return 1;
    }

    MockDcd mock;
    dcd::DcdOptions dcd_options{};
    dcd_options.in_request_length = report_size;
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
    const auto setup_bytes = set_config.to_bytes();
    backend.post_setup(setup_bytes.data());
    backend.poll();

    std::atomic<bool> running{true};
    std::thread producer([&] {
        constexpr std::uint8_t key = 0x04; // HID Usage 'a'
        bool pressed = false;
        while (running.load(std::memory_order_relaxed)) {
            if (pressed) {
                keyboard->release_key(key);
            }
            else {
                keyboard->press_key(key);
            }
            pressed = !pressed;
        }
    });

    const auto stats = run_poll_loop(backend, seconds);
    running.store(false, std::memory_order_relaxed);
    producer.join();
    backend.stop();

    report("hid", "kbd-in", report_size, mock, stats);
    return finish(backend);
}
