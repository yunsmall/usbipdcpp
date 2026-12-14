// CDC ECM 虚拟网卡吞吐基准：通信接口 + 数据接口（alt1 的 bulk 收发）。
//
// ECM 的 bulk OUT 用短包定帧（ECM 1.2 §3.3.1），所以每笔 OUT 请求长度
// 不能是 wMaxPacketSize 的整数倍；--chunk 命中整数倍时自动减 1 并提示。
//
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，然后 cmake --build <dir> --target bench_ecm
// 用法：bench_ecm --in|--out|--both [--seconds N] [--chunk N]

#include <array>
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
#include "usbipdcpp/device/functions/EcmFunction.h"
#include "usbipdcpp/utils/BuildConfig.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

constexpr std::array<std::uint8_t, 6> mac_address{0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
constexpr std::uint16_t bulk_max_packet = 512;

/// 捕获 Function 创建的数据 handler，基准用它收发以太网帧
class BenchEcmFunction final : public EcmFunction {
public:
    explicit BenchEcmFunction(std::array<std::uint8_t, 6> mac, EcmEndpointConfig config = {}) :
        EcmFunction(nullptr, mac, config) {
    }

    std::shared_ptr<EcmDataInterfaceHandler> data_handler;

protected:
    std::shared_ptr<EcmDataInterfaceHandler> create_data_handler(UsbInterface &interface) override {
        data_handler = EcmFunction::create_data_handler(interface);
        return data_handler;
    }
};

} // namespace

int main(int argc, char **argv) {
    auto options = make_options("bench_ecm", "CDC ECM 虚拟网卡吞吐基准");
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }
    auto args = parse_args(options, result);
    if (!args) {
        return 2;
    }

    std::size_t chunk = args->chunk;
    // 零堆构建的 IN 帧单条上限由消息预算决定，超过时 send_frame 会拒绝
    if (config::in_message_bytes != 0) {
        chunk = std::min<std::size_t>(chunk, config::in_message_bytes);
    }
    if (chunk % bulk_max_packet == 0) {
        // 短包定帧：整数倍长度会被当作段未结束，OUT 永远拼不出完整帧
        --chunk;
        std::fprintf(stderr, "chunk 是 %u 的整数倍，已调整为 %zu（ECM 短包定帧）\n",
                     bulk_max_packet, chunk);
    }

    EcmEndpointConfig endpoints{.interrupt_in = 0x82, .data_in = 0x81, .data_out = 0x02};
    auto function = std::make_unique<BenchEcmFunction>(mac_address, endpoints);
    auto *function_ptr = function.get();
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5682);
    builder.set_speed(UsbSpeed::High).set_device_class(0x02).set_path("/bench/ecm");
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
        std::fprintf(stderr, "ECM data handler missing\n");
        return 1;
    }

    MockDcd mock;
    mock.direct_memory = args->direct;
    dcd::DcdOptions dcd_options{};
    dcd_options.in_request_length = static_cast<std::uint32_t>(chunk);
    // OUT 请求长度就是每段长度，必须非 wMaxPacketSize 整数倍才能定帧
    dcd_options.max_out_request_length = static_cast<std::uint32_t>(chunk);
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

    // ECM 数据面在 alt1，主机必须先切 alt 才会启用 bulk 端点
    const SetupPacket set_interface{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = 1,
            .index = device->interfaces[1].interface_number,
            .length = 0,
    };
    setup_bytes = set_interface.to_bytes();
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
            const std::vector<std::uint8_t> payload(chunk, 0x5A);
            while (running.load(std::memory_order_relaxed)) {
                produced += data->send_frame(payload.data(), payload.size());
            }
        });
    }
    if (args->do_out) {
        consumer = std::thread([&] {
            while (running.load(std::memory_order_relaxed)) {
                if (auto frame = data->take_frame(20)) {
                    consumed += frame->size();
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
    report("ecm", mode.c_str(), chunk, mock, stats, produced, consumed);
    return finish(backend);
}
