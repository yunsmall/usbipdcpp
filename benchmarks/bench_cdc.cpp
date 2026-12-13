// CDC ACM 虚拟串口吞吐基准：通信接口 + 数据接口（bulk 字节流）。
//
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，然后 cmake --build <dir> --target bench_cdc
// 用法：bench_cdc --in|--out|--both [--seconds N] [--chunk N]

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "bench_common.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/functions/CdcAcmFunction.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

/// 捕获 Function 创建的数据 handler，基准用它产生/消费字节流
class BenchCdcFunction final : public CdcAcmFunction {
public:
    explicit BenchCdcFunction(CdcAcmEndpointConfig config = {}) : CdcAcmFunction(config) {
    }

    std::shared_ptr<CdcAcmDataInterfaceHandler> data_handler;

protected:
    std::shared_ptr<CdcAcmDataInterfaceHandler> create_data_handler(UsbInterface &interface) override {
        data_handler = CdcAcmFunction::create_data_handler(interface);
        return data_handler;
    }
};

} // namespace

int main(int argc, char **argv) {
    auto options = make_options("bench_cdc", "CDC ACM 虚拟串口吞吐基准");
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }
    auto args = parse_args(options, result);
    if (!args) {
        return 2;
    }

    CdcAcmEndpointConfig endpoints{.interrupt_in = 0x82, .data_in = 0x81, .data_out = 0x02};
    auto function = std::make_unique<BenchCdcFunction>(endpoints);
    auto *function_ptr = function.get();
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5681);
    builder.set_speed(UsbSpeed::High).set_device_class(0x02).set_path("/bench/cdc");
    builder.add(std::move(function));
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
    auto data = function_ptr->data_handler;
    if (!data) {
        std::fprintf(stderr, "CDC data handler missing\n");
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
                    const auto written = data->send_data_blocking(
                            payload.data() + offset, payload.size() - offset, 20);
                    if (written == 0) {
                        break;
                    }
                    offset += written;
                    produced += written;
                }
            }
        });
    }
    if (args->do_out) {
        consumer = std::thread([&] {
            while (running.load(std::memory_order_relaxed)) {
                if (auto out = data->take_out(20)) {
                    consumed += out->size();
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
    report("cdc", mode.c_str(), args->chunk, mock, stats, produced, consumed);
    return finish(backend);
}
