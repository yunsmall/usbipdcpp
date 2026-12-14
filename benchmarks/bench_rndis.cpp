// RNDIS 虚拟网卡吞吐基准：通信接口 + 数据接口（bulk，MS-RNDIS 消息流）。
//
// 主机方向的 OUT 数据必须是由 MessageLength 定界、DataOffset/DataLength 定位
// 帧的合法 RNDIS_MSG_PACKET（[MS-RNDIS] §2.2.14），所以 MockDcd 的 OUT 填充
// 由本文件提供：每笔传输恰好一条报文，24 字节主机头 + 载荷。
//
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，然后 cmake --build <dir> --target bench_rndis
// 用法：bench_rndis --in|--out|--both [--seconds N] [--chunk N]

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "bench_common.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/RndisConstants.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/functions/RndisFunction.h"
#include "usbipdcpp/utils/BuildConfig.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

constexpr std::array<std::uint8_t, 6> mac_address{0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
constexpr std::uint16_t bulk_max_packet = 512;
/// 设备方向 RNDIS_MSG_PACKET 固定头 44 字节；载荷外还可能补 1 字节防 ZLP
constexpr std::size_t device_header_len = sizeof(RndisPacketHeader);

/// 捕获 Function 创建的数据 handler，基准用它收发 RNDIS 消息
class BenchRndisFunction final : public RndisFunction {
public:
    explicit BenchRndisFunction(std::array<std::uint8_t, 6> mac, RndisEndpointConfig config = {}) :
        RndisFunction(nullptr, mac, config) {
    }

    std::shared_ptr<RndisDataInterfaceHandler> data_handler;

protected:
    std::shared_ptr<RndisDataInterfaceHandler> create_data_handler(
            UsbInterface &interface, RndisCommunicationInterfaceHandler *communication) override {
        data_handler = RndisFunction::create_data_handler(interface, communication);
        return data_handler;
    }
};

} // namespace

int main(int argc, char **argv) {
    auto options = make_options("bench_rndis", "RNDIS 虚拟网卡吞吐基准");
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
    // 零堆构建的 IN 消息槽要容纳 44 字节设备头（且整包长度时补 1 字节防 ZLP）
    if (config::in_message_bytes != 0) {
        chunk = std::min<std::size_t>(chunk, config::in_message_bytes - device_header_len - 1);
    }
    // OUT 每笔传输就是一条主机报文，整条消息长度不能超过消息预算
    if (config::out_message_bytes != 0) {
        chunk = std::min<std::size_t>(chunk, config::out_message_bytes);
    }
    if (chunk <= RNDIS_HOST_HEADER_LEN + 14) {
        std::fprintf(stderr, "chunk 太小，RNDIS 报文至少需要 %zu 字节\n",
                     RNDIS_HOST_HEADER_LEN + 14 + 1);
        return 2;
    }

    RndisEndpointConfig endpoints{.interrupt_in = 0x82, .data_in = 0x81, .data_out = 0x02};
    auto function = std::make_unique<BenchRndisFunction>(mac_address, endpoints);
    auto *function_ptr = function.get();
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5683);
    builder.set_speed(UsbSpeed::High).set_device_class(0x02).set_path("/bench/rndis");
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
        std::fprintf(stderr, "RNDIS data handler missing\n");
        return 1;
    }

    MockDcd mock;
    mock.direct_memory = args->direct;
    // 主机方向每笔 OUT 恰好一条 RNDIS_MSG_PACKET：24 字节头 + 载荷，
    // DataOffset=16 表示数据从消息偏移 8+16=24 开始（紧跟主机头）
    mock.fill_out = [](const dcd::DcdXfer &xfer) {
        if (xfer.length < RNDIS_HOST_HEADER_LEN || xfer.buffer == nullptr) {
            return;
        }
        RndisPacketHeader header{};
        header.message_type = static_cast<std::uint32_t>(RndisMessageType::Packet);
        header.message_length = xfer.length;
        header.data_offset = 16;
        header.data_length = xfer.length - RNDIS_HOST_HEADER_LEN;
        std::memcpy(xfer.buffer, &header, RNDIS_HOST_HEADER_LEN);
        std::memset(xfer.buffer + RNDIS_HOST_HEADER_LEN, 0x5A,
                    xfer.length - RNDIS_HOST_HEADER_LEN);
    };

    dcd::DcdOptions dcd_options{};
    // 一条 RNDIS_MSG_PACKET = 44 字节设备头 + 帧，整条消息必须在一次 IN
    // 请求里发完；请求长度只设成帧长会让消息被截断
    dcd_options.in_request_length = static_cast<std::uint32_t>(chunk + device_header_len + 1);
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
    report("rndis", mode.c_str(), chunk, mock, stats, produced, consumed);
    return finish(backend);
}
