#pragma once

// DCD/设备模型基准的公共部分：模拟控制器、驱动循环、参数与统计。
//
// 所有基准都在进程内跑：MockDcd 实现 DcdOps 假装成 USB 设备控制器，
// DcdBackend 在同一个线程里直接驱动 DeviceHandler + 设备类。ep_xfer 立即
// 通过 post_xfer_complete 回投完成事件，所以没有真实总线、USB/IP、libusb
// 或内核 vhci 参与，量的是 MCU 上设备端路径（DCD → DeviceHandler → 设备类）
// 的处理吞吐上限。

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <optional>
#include <string>

#include <cxxopts.hpp>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

namespace usbipdcpp::bench {

/**
 * @brief 模拟设备控制器
 *
 * 数据端点的 IN 完成直接计入吞吐；OUT 请求先填满假数据再完成，设备类收到
 * 的就是正常的主机数据。EP0 的控制传输单列统计，状态阶段（XferKind::Status）
 * 表示一笔控制传输结束，主循环据此决定何时投递下一笔 SETUP。
 */
class MockDcd final : public dcd::DcdOps {
public:
    bool init(UsbSpeed) override {
        return true;
    }
    void deinit() override {
    }
    void set_address(std::uint8_t) override {
    }
    bool ep_open(const UsbEndpoint &) override {
        return true;
    }
    void ep_close_all() override {
    }

    bool ep_xfer(const dcd::DcdXfer &xfer) override {
        if ((xfer.address & 0x7F) == 0) {
            // EP0：数据阶段才计入控制吞吐；状态阶段长度为零，只用来标记
            // 一笔控制传输已经走完，可以投递下一笔 SETUP
            if (xfer.kind == dcd::XferKind::Data && xfer.length != 0) {
                if ((xfer.address & 0x80) != 0) {
                    control_in += xfer.length;
                }
                else {
                    control_out += xfer.length;
                }
            }
            else if (xfer.kind == dcd::XferKind::Status) {
                ep0_idle = true;
            }
        }
        else if ((xfer.address & 0x80) != 0) {
            bytes_in += xfer.length;
        }
        else {
            // 模拟主机把数据写进端点缓冲：历史基线和真实主机路径都以
            // “每笔 OUT 都有完整数据”为前提，不能为了压低夹具开销改成
            // 只填充一次，否则 OUT 测量条件就变了
            if (xfer.length != 0 && xfer.buffer != nullptr) {
                if (fill_out) {
                    // 有协议头的设备类（RNDIS）需要构造合法报文
                    fill_out(xfer);
                }
                else {
                    std::memset(xfer.buffer, 0x5A, xfer.length);
                }
            }
            bytes_out += xfer.length;
        }
        if (backend != nullptr) {
            backend->post_xfer_complete(xfer.address, xfer.length, 0);
        }
        return true;
    }

    bool supports_direct_memory() const override {
        return direct_memory;
    }

    void ep_set_halt(std::uint8_t address, bool halt) override {
        // EP0 STALL 也会结束当前控制传输，否则主循环会一直等不到状态阶段
        if (halt && (address & 0x7F) == 0) {
            ep0_idle = true;
        }
    }

    dcd::DcdBackend *backend = nullptr;
    /// 是否让 DCD 尝试直连内存；打开后测的是 MCU 上零拷贝数据面
    bool direct_memory = false;
    /// OUT 数据填充钩子：有协议头的设备类（RNDIS）由基准构造合法报文
    std::function<void(const dcd::DcdXfer &)> fill_out;
    std::uint64_t bytes_in = 0;
    std::uint64_t bytes_out = 0;
    std::uint64_t control_in = 0;
    std::uint64_t control_out = 0;
    /// 上一笔控制传输已走完，可以投递下一笔 SETUP
    bool ep0_idle = true;
};

/**
 * @brief 一次驱动循环的统计
 */
struct LoopStats {
    double seconds = 0.0;
    std::uint64_t polls = 0;
};

/**
 * @brief 跑 poll 循环直到到点或后端要求停止
 * @param backend DCD 后端
 * @param seconds 运行秒数
 * @param on_tick 每轮 poll 前的钩子（控制传输基准用它投递 SETUP）
 * @return 实际运行时间和 poll 次数
 */
inline LoopStats run_poll_loop(dcd::DcdBackend &backend, int seconds,
                               const std::function<void()> &on_tick = {}) {
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::seconds(seconds);
    std::uint64_t polls = 0;
    while (!backend.stop_requested()) {
        if (on_tick) {
            on_tick();
        }
        backend.poll();
        ++polls;
        // 每 1024 轮看一次时间：steady_clock::now() 在热点循环里会占 30%+
        if ((polls & 1023) == 0 && std::chrono::steady_clock::now() >= deadline) {
            break;
        }
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return LoopStats{elapsed, polls};
}

/**
 * @brief 打印一行吞吐结果（MB/s，1 MB = 1e6 字节）
 */
inline void report(const char *device, const char *mode, std::size_t chunk,
                   const MockDcd &mock, const LoopStats &stats, std::uint64_t produced = 0,
                   std::uint64_t consumed = 0) {
    const auto in_bytes = mock.bytes_in + mock.control_in;
    const auto out_bytes = mock.bytes_out + mock.control_out;
    const auto total = in_bytes + out_bytes;
    const auto mbps = [&](std::uint64_t bytes) {
        return stats.seconds > 0 ? static_cast<double>(bytes) / stats.seconds / 1e6 : 0.0;
    };
    std::printf("BENCH device=%s mode=%s chunk=%zu in=%llu out=%llu total=%llu seconds=%.3f "
                "in_MBps=%.2f out_MBps=%.2f total_MBps=%.2f polls=%llu produced=%llu consumed=%llu\n",
                device, mode, chunk, static_cast<unsigned long long>(in_bytes),
                static_cast<unsigned long long>(out_bytes), static_cast<unsigned long long>(total),
                stats.seconds, mbps(in_bytes), mbps(out_bytes), mbps(total),
                static_cast<unsigned long long>(stats.polls),
                static_cast<unsigned long long>(produced), static_cast<unsigned long long>(consumed));
}

/**
 * @brief 公共命令行参数
 */
struct BenchArgs {
    bool do_in = false;
    bool do_out = false;
    bool direct = false;
    int seconds = 3;
    std::size_t chunk = 4096;
};

/**
 * @brief 生成带 in/out/both/seconds/chunk/help 的选项集
 */
inline cxxopts::Options make_options(const std::string &program, const std::string &description) {
    cxxopts::Options options(program, description);
    options.add_options()
            ("in", "只测 IN 方向")
            ("out", "只测 OUT 方向")
            ("both", "同时测 IN/OUT")
            ("direct", "启用直连内存（设备类内存直接交给 ep_xfer）")
            ("seconds", "运行秒数", cxxopts::value<int>()->default_value("3"))
            ("chunk", "单笔传输字节数", cxxopts::value<std::size_t>()->default_value("4096"))
            ("h,help", "显示帮助");
    return options;
}

/**
 * @brief 解析公共参数；--in/--out/--both 一个都没给时返回 nullopt
 */
inline std::optional<BenchArgs> parse_args(const cxxopts::Options &options,
                                           const cxxopts::ParseResult &result) {
    const bool both = result.count("both") != 0;
    BenchArgs args;
    args.do_in = both || result.count("in") != 0;
    args.do_out = both || result.count("out") != 0;
    args.direct = result.count("direct") != 0;
    args.seconds = std::max(1, result["seconds"].as<int>());
    args.chunk = result["chunk"].as<std::size_t>();
    if (!args.do_in && !args.do_out) {
        std::fprintf(stderr, "%s\n", options.help().c_str());
        return std::nullopt;
    }
    args.chunk = std::max<std::size_t>(64, args.chunk);
    return args;
}

/// 基准运行的最终结果（main 的返回值用）
inline int finish(const dcd::DcdBackend &backend) {
    return backend.stop_requested() ? 1 : 0;
}

} // namespace usbipdcpp::bench
