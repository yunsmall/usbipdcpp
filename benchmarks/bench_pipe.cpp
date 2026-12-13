// 通用管道设备吞吐基准：PipeDevice 的 bulk IN/OUT 字节流。
//
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，然后 cmake --build <dir> --target bench_pipe
// 用法：bench_pipe --in|--out|--both [--seconds N] [--chunk N]

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "bench_common.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/PipeHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

constexpr std::uint8_t in_ep = 0x81;
constexpr std::uint8_t out_ep = 0x02;

} // namespace

int main(int argc, char **argv) {
    auto options = make_options("bench_pipe", "通用管道设备（PipeDevice）吞吐基准");
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }
    auto args = parse_args(options, result);
    if (!args) {
        return 2;
    }

    std::vector<UsbEndpoint> endpoints;
    if (args->do_in) {
        endpoints.push_back(UsbEndpoint{.address = in_ep, .attributes = 0x02,
                                        .max_packet_size = 512, .interval = 0});
    }
    if (args->do_out) {
        endpoints.push_back(UsbEndpoint{.address = out_ep, .attributes = 0x02,
                                        .max_packet_size = 512, .interval = 0});
    }
    std::vector<UsbInterface> interfaces{UsbInterface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {std::move(endpoints)},
    }};
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, interfaces, 1, 1, 0, "/bench/pipe",
                                  UsbSpeed::High);
    auto core = device->with_device_handler<DeviceHandler>();
    auto pipe = std::make_shared<PipeDevice>();
    core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
    if (core->setup_interface_handlers()) {
        std::fprintf(stderr, "setup_interface_handlers failed\n");
        return 1;
    }

    MockDcd mock;
    dcd::DcdOptions dcd_options{};
    dcd_options.in_request_length = static_cast<std::uint32_t>(args->chunk);
    dcd_options.max_out_request_length = static_cast<std::uint32_t>(args->chunk);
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
    // 线程本地累加，join 之后主线程再读：热路径上不做原子 RMW
    std::uint64_t produced = 0;
    std::uint64_t consumed = 0;
    std::thread producer;
    std::thread consumer;
    if (args->do_in) {
        producer = std::thread([&] {
            const std::vector<std::uint8_t> payload(args->chunk, 0x5A);
            while (running.load(std::memory_order_relaxed)) {
                std::size_t offset = 0;
                while (offset < payload.size() && running.load(std::memory_order_relaxed)) {
                    const auto written = pipe->write(
                            in_ep, std::span<const std::uint8_t>(payload.data() + offset,
                                                                 payload.size() - offset),
                            20);
                    offset += written;
                    produced += written;
                }
            }
        });
    }
    if (args->do_out) {
        consumer = std::thread([&] {
            PipeXfer xfer;
            while (running.load(std::memory_order_relaxed)) {
                if (pipe->read(xfer, 20)) {
                    consumed += xfer.data.size();
                }
            }
        });
    }

    const auto stats = run_poll_loop(backend, args->seconds);
    running.store(false, std::memory_order_relaxed);
    if (producer.joinable()) {
        producer.join();
    }
    if (consumer.joinable()) {
        consumer.join();
    }
    backend.stop();

    std::string mode = args->do_in && args->do_out ? "both" : (args->do_in ? "in" : "out");
    report("pipe", mode.c_str(), args->chunk, mock, stats, produced, consumed);
    return finish(backend);
}
