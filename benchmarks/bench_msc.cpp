// MSC（U 盘）吞吐基准：进程内 MemoryBackend + DCD，测 BOT/SCSI 数据路径。
//
// 主机侧由 MockDcd 每笔 OUT 填一条 READ10 CBW；设备自动走 DataIn → CSW。
// 构建：-DUSBIPDCPP_BUILD_BENCHMARKS=ON，cmake --build <dir> --target bench_msc
// 用法：bench_msc [--seconds N] [--chunk N]（chunk 为每次 READ10 的数据字节数）

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

#include "bench_common.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/MemoryBackend.h"

using namespace usbipdcpp;
using namespace usbipdcpp::bench;
using namespace usbipdcpp::device;

namespace {

constexpr std::uint8_t in_ep = 0x81;
constexpr std::uint8_t out_ep = 0x02;
constexpr std::uint32_t sector_size = 512;
constexpr std::uint64_t backend_blocks = 4096;

} // namespace

int main(int argc, char **argv) {
    cxxopts::Options options("bench_msc", "MSC 批量传输吞吐基准（内存后端，进程内 DCD）");
    options.add_options()("seconds", "运行秒数", cxxopts::value<int>()->default_value("3"))(
            "chunk", "每笔 READ10/WRITE10 的数据字节数（按 512 对齐）",
            cxxopts::value<std::size_t>()->default_value("8192"))(
            "direct", "启用直连内存（设备类内存直接交给 ep_xfer）")(
            "op", "read|write（设备→主机 / 主机→设备数据阶段）",
            cxxopts::value<std::string>()->default_value("read"))("h,help", "显示帮助");
    const auto result = options.parse(argc, argv);
    if (result.count("help")) {
        std::printf("%s\n", options.help().c_str());
        return 0;
    }

    auto chunk = result["chunk"].as<std::size_t>();
    chunk = std::max<std::size_t>(sector_size, chunk - chunk % sector_size);
    const auto blocks = static_cast<std::uint16_t>(chunk / sector_size);
    const int seconds = std::max(1, result["seconds"].as<int>());
    const auto op = result["op"].as<std::string>();
    if (op != "read" && op != "write") {
        std::fprintf(stderr, "unknown --op '%s'\n%s\n", op.c_str(), options.help().c_str());
        return 2;
    }
    const bool write_op = op == "write";

    auto device = UsbDevice::make("1-1", 0x1234, 0x5681,
                                  {MscBulkOnlyHandler::make_interface(in_ep, out_ep, 512)}, 1, 1, 0,
                                  "/bench/msc", UsbSpeed::High);
    auto core = device->with_device_handler<DeviceHandler>();
    auto msc = core->bind_interface<MscBulkOnlyHandler>(
            0, std::make_unique<MemoryBackend>(backend_blocks, sector_size));
    if (!msc || core->setup_interface_handlers()) {
        std::fprintf(stderr, "setup_interface_handlers failed\n");
        return 1;
    }

    MockDcd mock;
    mock.direct_memory = result.count("direct") != 0;
    std::uint32_t tag = 1;
    // WRITE10 的 OUT 必须严格按 31 字节请求：MSC 在 Idle 里收满 CBW 后，
    // 同一笔 OUT 里多出来的字节会被丢弃（BOT 1.0 §5.1 分开的 CBW/数据阶段）
    std::size_t write_remaining = 0;
    mock.fill_out = [&](const dcd::DcdXfer &xfer) {
        if (xfer.address != out_ep || xfer.buffer == nullptr) {
            return;
        }
        if (write_op && write_remaining != 0) {
            const auto length = std::min<std::size_t>(xfer.length, write_remaining);
            std::memset(xfer.buffer, 0x5A, length);
            write_remaining -= length;
            return;
        }
        if (xfer.length < sizeof(CBW)) {
            return;
        }
        CBW cbw{};
        cbw.dCBWSignature = 0x43425355;
        cbw.dCBWTag = tag++;
        cbw.dCBWDataTransferLength = static_cast<std::uint32_t>(chunk);
        cbw.bmCBWFlags = write_op ? 0x00 : 0x80; // 0=Data-Out, 1=Data-In
        cbw.bCBWLUN = 0;
        cbw.bCBWCBLength = 10;
        cbw.CBWCB[0] = write_op ? 0x2A : 0x28; // WRITE(10) / READ(10)
        // LBA=0，传输长度按大端放在 CBWCB[7..8]（SBC READ/WRITE(10)）
        cbw.CBWCB[7] = static_cast<std::uint8_t>(blocks >> 8);
        cbw.CBWCB[8] = static_cast<std::uint8_t>(blocks & 0xFF);
        std::memcpy(xfer.buffer, &cbw, sizeof(CBW));
        if (write_op) {
            write_remaining = chunk;
        }
    };

    dcd::DcdOptions dcd_options{};
    // WRITE 的 CSW 只有 13 字节；READ 的 Data-In 按 chunk 发
    dcd_options.in_request_length = write_op ? 512 : static_cast<std::uint32_t>(chunk);
    dcd_options.max_out_request_length = sizeof(CBW);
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

    const auto stats = run_poll_loop(backend, seconds);
    backend.stop();

    report("msc", "read10", chunk, mock, stats);
    return finish(backend);
}
