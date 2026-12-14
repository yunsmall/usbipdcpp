// 设备传输模型基准：专门的 BenchmarkHandler 同时提供 control / bulk /
// interrupt / iso 四种传输，进程内由 MockDcd + DcdBackend 驱动。
//
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，然后 cmake --build <dir> --target bench_transfer
// 用法：bench_transfer --transfer bulk|interrupt|iso|control|all --in|--out|--both

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "bench_common.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/utils/BuildConfig.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

constexpr std::uint8_t bulk_in_ep = 0x81;
constexpr std::uint8_t bulk_out_ep = 0x02;
constexpr std::uint8_t interrupt_in_ep = 0x83;
constexpr std::uint8_t interrupt_out_ep = 0x04;
constexpr std::uint8_t iso_in_ep = 0x85;
constexpr std::uint8_t iso_out_ep = 0x06;

/**
 * @brief 基准专用的设备传输处理器
 *
 * IN 从固定 pattern 拷贝，OUT 只消费（吞吐由 MockDcd 统计），控制请求对
 * 厂商 IN 返回 pattern、对厂商 OUT 直接接受。四种传输共用同一份最小实现，
 * 避免把某个具体设备类的协议开销混进传输路径测量。
 */
class BenchmarkHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    InResult on_in(std::uint8_t, std::span<std::uint8_t> buffer) override {
        const auto length = std::min(buffer.size(), pattern_.size());
        std::memcpy(buffer.data(), pattern_.data(), length);
        return InResult::data(length);
    }

    void on_out(std::uint8_t, std::span<const std::uint8_t>) override {
    }

    IsoInResult on_iso_in(std::uint8_t, std::span<std::uint8_t> buffer,
                          const IsoFrameInfo &) override {
        const auto length = std::min(buffer.size(), pattern_.size());
        std::memcpy(buffer.data(), pattern_.data(), length);
        return IsoInResult{.length = length, .status = 0};
    }

    std::uint32_t on_iso_out(std::uint8_t, std::span<const std::uint8_t>,
                             const IsoFrameInfo &) override {
        return 0;
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t> in_buffer) override {
        if (!setup.is_in()) {
            return ControlResult::handled();
        }
        const auto length = std::min(in_buffer.size(), pattern_.size());
        std::memcpy(in_buffer.data(), pattern_.data(), length);
        return ControlResult::data_in(length);
    }

private:
    std::array<std::uint8_t, 16384> pattern_{};
};

/// 控制请求的 chunk 不能超过 DCD 的控制缓冲预算
std::size_t control_chunk(std::size_t chunk) {
    if (config::dcd_control_bytes != 0) {
        return std::min(chunk, config::dcd_control_bytes);
    }
    return chunk;
}

} // namespace

int main(int argc, char **argv) {
    auto options = make_options("bench_transfer", "设备传输模型吞吐基准（control/bulk/interrupt/iso）");
    options.add_options()("transfer", "传输类型：bulk|interrupt|iso|control|all",
                          cxxopts::value<std::string>()->default_value("bulk"));
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }
    auto args = parse_args(options, result);
    if (!args) {
        return 2;
    }

    const std::string transfer = result["transfer"].as<std::string>();
    const bool do_bulk = transfer == "bulk" || transfer == "all";
    const bool do_interrupt = transfer == "interrupt" || transfer == "all";
    const bool do_iso = transfer == "iso" || transfer == "all";
    const bool do_control = transfer == "control" || transfer == "all";
    if (!do_bulk && !do_interrupt && !do_iso && !do_control) {
        std::fprintf(stderr, "unknown --transfer '%s'\n%s\n", transfer.c_str(), options.help().c_str());
        return 2;
    }

    std::vector<UsbEndpoint> endpoints;
    // 只把选中方向的端点交给 DeviceHandler；端点地址的 bit7 就是方向
    auto append_endpoint = [&](std::uint8_t address, std::uint8_t attributes,
                               std::uint16_t max_packet_size, std::uint8_t interval) {
        const bool is_in = (address & 0x80) != 0;
        if ((is_in && args->do_in) || (!is_in && args->do_out)) {
            endpoints.push_back(UsbEndpoint{.address = address, .attributes = attributes,
                                            .max_packet_size = max_packet_size,
                                            .interval = interval});
        }
    };
    if (do_bulk) {
        append_endpoint(bulk_in_ep, static_cast<std::uint8_t>(EndpointAttributes::Bulk), 512, 0);
        append_endpoint(bulk_out_ep, static_cast<std::uint8_t>(EndpointAttributes::Bulk), 512, 0);
    }
    if (do_interrupt) {
        append_endpoint(interrupt_in_ep, static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                        1024, 4);
        append_endpoint(interrupt_out_ep, static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                        1024, 4);
    }
    // 等时端点没有高带宽（每微帧一包），单包最大 1024；--chunk 控制包长
    const auto iso_packet = static_cast<std::uint16_t>(std::min<std::size_t>(args->chunk, 1024));
    if (do_iso) {
        append_endpoint(iso_in_ep, static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                        iso_packet, 1);
        append_endpoint(iso_out_ep, static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                        iso_packet, 1);
    }

    std::vector<UsbInterface> interfaces{UsbInterface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {std::move(endpoints)},
    }};
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, interfaces, 1, 1, 0, "/bench/transfer",
                                  UsbSpeed::High);
    auto core = device->with_device_handler<DeviceHandler>();
    core->bind_interface(0, std::make_shared<BenchmarkHandler>(device->interfaces[0]));
    if (core->setup_interface_handlers()) {
        std::fprintf(stderr, "setup_interface_handlers failed\n");
        return 1;
    }

    const auto chunk = do_control ? control_chunk(args->chunk) : args->chunk;
    MockDcd mock;
    dcd::DcdOptions dcd_options{};
    dcd_options.in_request_length = static_cast<std::uint32_t>(chunk);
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
    const auto set_config_bytes = set_config.to_bytes();
    backend.post_setup(set_config_bytes.data());
    backend.poll();

    // 厂商控制请求发给接口 recipient（0xC1/0x41），DeviceHandler 会转发到
    // 接口 handler 的 on_control；设备 recipient 的厂商请求走的是另一条钩子
    const std::uint8_t control_in_request_type = 0xC1;
    const std::uint8_t control_out_request_type = 0x41;
    SetupPacket control_in_setup{
            .request_type = control_in_request_type,
            .request = 0x01,
            .value = 0,
            .index = 0,
            .length = static_cast<std::uint16_t>(std::min<std::size_t>(chunk, 0xFFFF)),
    };
    SetupPacket control_out_setup = control_in_setup;
    control_out_setup.request_type = control_out_request_type;
    const auto control_in_bytes = control_in_setup.to_bytes();
    const auto control_out_bytes = control_out_setup.to_bytes();
    bool next_control_in = true;

    auto post_control = [&] {
        if (!do_control || !mock.ep0_idle) {
            return;
        }
        mock.ep0_idle = false;
        const bool want_in = args->do_in && (!args->do_out || next_control_in);
        if (args->do_in && args->do_out) {
            next_control_in = !next_control_in;
        }
        backend.post_setup((want_in ? control_in_bytes : control_out_bytes).data());
    };

    const auto stats = run_poll_loop(backend, args->seconds, post_control);
    backend.stop();

    std::string mode = transfer;
    mode += args->do_in && args->do_out ? "-both" : (args->do_in ? "-in" : "-out");
    report("transfer", mode.c_str(), chunk, mock, stats);

    // 四种传输一起跑时，控制传输的字节数单列，避免把控制开销混进数据面
    if (do_control) {
        std::printf("BENCH control_bytes in=%llu out=%llu\n",
                    static_cast<unsigned long long>(mock.control_in),
                    static_cast<unsigned long long>(mock.control_out));
    }
    return finish(backend);
}
