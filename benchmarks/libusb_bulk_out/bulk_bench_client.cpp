// bulk OUT 吞吐基准：经真实 USB/IP + vhci + libusb 链路发送大流量，
// 用来对比服务器“整笔 URB 一次提交”与流水线分块的吞吐。
//
// 异步提交固定数量的在途传输，完成即补发，直到发满 --total 字节；
// 统计从第一条提交到最后一条完成的时间与有效带宽。

#include "client_common.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <cxxopts.hpp>
#include <libusb-1.0/libusb.h>

namespace {

using namespace usbipdcpp::e2e;

struct Slot {
    std::vector<std::uint8_t> buffer;
    libusb_transfer *trx = nullptr;
};

std::uint64_t target_bytes = 0;
std::uint64_t remaining_bytes = 0;
std::uint64_t completed_bytes = 0;
int active_transfers = 0;
int failed = 0;
std::size_t buffer_size = 0;
std::uint8_t fill_seed = 0;

void LIBUSB_CALL on_transfer(libusb_transfer *trx) {
    auto *slot = static_cast<Slot *>(trx->user_data);
    if (trx->status != LIBUSB_TRANSFER_COMPLETED) {
        std::fprintf(stderr, "传输失败: %s (actual_length=%d)\n",
                     libusb_error_string(trx->status).c_str(), trx->actual_length);
        failed = 1;
        --active_transfers;
        return;
    }
    completed_bytes += static_cast<std::uint64_t>(trx->actual_length);

    if (remaining_bytes == 0) {
        --active_transfers;
        return;
    }

    const auto length = static_cast<std::size_t>(
            std::min<std::uint64_t>(buffer_size, remaining_bytes));
    remaining_bytes -= length;
    // 每块用不同种子填充，避免设备侧连续性检查把同内容数据误判成正常
    for (std::size_t i = 0; i < length; ++i) {
        slot->buffer[i] = static_cast<std::uint8_t>(fill_seed + i);
    }
    ++fill_seed;
    trx->buffer = slot->buffer.data();
    trx->length = static_cast<int>(length);
    if (libusb_submit_transfer(trx) != 0) {
        std::fprintf(stderr, "补发传输失败\n");
        failed = 1;
        --active_transfers;
    }
}

} // namespace

int main(int argc, char **argv) {
    cxxopts::Options options("e2e_libusb_bulk_bench", "bulk OUT 吞吐基准");
    options.add_options()
            ("bus", "总线号", cxxopts::value<int>())
            ("addr", "设备地址", cxxopts::value<int>())
            ("vid", "厂商 ID", cxxopts::value<std::uint16_t>()->default_value("7605"))
            ("pid", "产品 ID", cxxopts::value<std::uint16_t>()->default_value("261"))
            ("label", "结果标签", cxxopts::value<std::string>()->default_value("bench"))
            ("buffer", "单条传输字节数", cxxopts::value<std::size_t>()->default_value("1048576"))
            ("total", "总字节数", cxxopts::value<std::size_t>()->default_value("268435456"))
            ("inflight", "并发在途传输数", cxxopts::value<int>()->default_value("8"))
            ("out-delay", "设备侧每次 OUT 读取前的延迟（毫秒），0 = 不延迟",
             cxxopts::value<unsigned>()->default_value("0"))
            ("timeout", "单条传输超时（毫秒）", cxxopts::value<unsigned>()->default_value("5000"))
            ("h,help", "打印帮助");

    Args args;
    std::string label;
    int inflight = 0;
    unsigned timeout = 0;
    unsigned out_delay_ms = 0;
    try {
        const auto result = options.parse(argc, argv);
        if (result.count("help")) {
            std::printf("%s\n", options.help().c_str());
            return 0;
        }
        args.bus = result.count("bus") ? result["bus"].as<int>() : -1;
        args.address = result.count("addr") ? result["addr"].as<int>() : -1;
        args.vid = result["vid"].as<std::uint16_t>();
        args.pid = result["pid"].as<std::uint16_t>();
        label = result["label"].as<std::string>();
        buffer_size = result["buffer"].as<std::size_t>();
        target_bytes = result["total"].as<std::size_t>();
        inflight = result["inflight"].as<int>();
        timeout = result["timeout"].as<unsigned>();
        out_delay_ms = result["out-delay"].as<unsigned>();
    }
    catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n%s\n", error.what(), options.help().c_str());
        return 2;
    }
    if (buffer_size == 0 || target_bytes == 0 || inflight <= 0) {
        std::fprintf(stderr, "buffer/total/inflight 必须大于 0\n");
        return 2;
    }

    libusb_context *context = nullptr;
    if (libusb_init(&context) != 0) {
        std::fprintf(stderr, "libusb_init 失败\n");
        return 1;
    }
    libusb_device_handle *handle = nullptr;
    if (open_by_address(context, args, &handle) != 0) {
        libusb_exit(context);
        return 1;
    }

    int rc = 0;
    // 先声明，避免后面的 goto cleanup 跳过初始化（C++ 禁止跨越初始化）
    std::vector<Slot> slots;
    std::vector<std::uint8_t> out_addresses;
    std::uint8_t out_ep = 0;
    if (!get_endpoint_addresses(handle, 0, 0, out_addresses) || out_addresses.size() != 2) {
        std::fprintf(stderr, "接口 0 alt 0 端点数量不是 2\n");
        rc = 1;
        goto cleanup;
    }
    for (auto address: out_addresses) {
        if ((address & LIBUSB_ENDPOINT_IN) == 0) {
            out_ep = address;
        }
    }
    if (out_ep == 0) {
        std::fprintf(stderr, "找不到 bulk OUT 端点\n");
        rc = 1;
        goto cleanup;
    }
    if (libusb_claim_interface(handle, 0) != 0) {
        std::fprintf(stderr, "claim 接口 0 失败\n");
        rc = 1;
        goto cleanup;
    }
    if (out_delay_ms != 0) {
        // 让设备侧每次 OUT 读取前睡指定毫秒，模拟消费速度有限的设备；
        // wIndex 用实际枚举出来的 OUT 端点地址（UDC 可能改写地址）
        const int result = libusb_control_transfer(
                handle, proto::request_type_out,
                static_cast<std::uint8_t>(proto::Request::set_out_delay),
                static_cast<std::uint16_t>(out_delay_ms), out_ep, nullptr, 0, 1000);
        if (result != 0) {
            std::fprintf(stderr, "设置设备 OUT 延迟失败: %s\n",
                         libusb_error_string(result).c_str());
            rc = 1;
            goto cleanup;
        }
    }

    remaining_bytes = target_bytes;
    completed_bytes = 0;

    slots.resize(static_cast<std::size_t>(inflight));
    for (int i = 0; i < inflight && remaining_bytes > 0; ++i) {
        auto &slot = slots[static_cast<std::size_t>(i)];
        slot.buffer.resize(buffer_size);
        const auto length = static_cast<std::size_t>(
                std::min<std::uint64_t>(buffer_size, remaining_bytes));
        remaining_bytes -= length;
        for (std::size_t j = 0; j < length; ++j) {
            slot.buffer[j] = static_cast<std::uint8_t>(fill_seed + j);
        }
        ++fill_seed;
        slot.trx = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(slot.trx, handle, out_ep, slot.buffer.data(),
                                  static_cast<int>(length), on_transfer, &slot, timeout);
        if (int err = libusb_submit_transfer(slot.trx); err != 0) {
            std::fprintf(stderr, "提交传输失败: %s\n", libusb_error_string(err).c_str());
            rc = 1;
            goto cleanup_slots;
        }
        ++active_transfers;
    }

    {
        const auto start = std::chrono::steady_clock::now();
        while (active_transfers > 0 && failed == 0) {
            if (libusb_handle_events(context) != 0) {
                std::fprintf(stderr, "事件循环出错\n");
                rc = 1;
                break;
            }
        }
        const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
        if (failed != 0) {
            rc = 1;
        }
        else if (completed_bytes != target_bytes) {
            std::fprintf(stderr, "字节数不符: 完成 %llu, 目标 %llu\n",
                         static_cast<unsigned long long>(completed_bytes),
                         static_cast<unsigned long long>(target_bytes));
            rc = 1;
        }
        else {
            const double mbps = static_cast<double>(completed_bytes) / (1024.0 * 1024.0) /
                                elapsed.count();
            std::printf("BENCH label=%s bytes=%llu seconds=%.3f MBps=%.2f\n", label.c_str(),
                        static_cast<unsigned long long>(completed_bytes), elapsed.count(), mbps);
            std::fflush(stdout);
        }
    }

cleanup_slots:
    for (auto &slot: slots) {
        if (slot.trx != nullptr) {
            libusb_free_transfer(slot.trx);
        }
    }
    libusb_release_interface(handle, 0);
cleanup:
    libusb_close(handle);
    libusb_exit(context);
    return rc;
}
