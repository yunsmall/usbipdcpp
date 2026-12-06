#include <iostream>

#include "../example_utils.h"
#include "mock_cdc_throttle.h"
#include "usbipdcpp/usbipdcpp_usbip.h"
#include "usbipdcpp/device/CdcAcmFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

namespace {

/// CDC ACM 功能 + 限流数据接口
class ThrottleCdcAcmFunction : public CdcAcmFunction {
public:
    ThrottleCdcAcmFunction(std::uint32_t limit_bytes, std::uint32_t window_ms) :
        limit_bytes(limit_bytes), window_ms(window_ms) {
    }

protected:
    std::shared_ptr<CdcAcmDataInterfaceHandler> create_data_handler(UsbInterface &interface) override {
        return std::make_shared<ThrottleCdcAcmDataInterfaceHandler>(interface, limit_bytes, window_ms);
    }

private:
    std::uint32_t limit_bytes;
    std::uint32_t window_ms;
};

} // namespace

/**
 * 限流串口示例：固定窗口内只能接收固定字节数，超出后设备暂停接收（OUT NAK
 * 背压），一段时间后自动恢复。演示 CdcAcmDataInterfaceHandler 的 out_channel
 * 挂起机制（on_data_received 返回 false → 请求挂起 → 主机 NAK 停发）。
 *
 * 用法：
 *   ./mock_cdc_throttle --limit-bytes 128 --window-sec 3
 * 主机端每 3 秒窗口内最多能写 128 字节；写多了设备 NAK 3 秒，之后恢复。
 */
int main(int argc, char **argv) {
    auto opts = make_example_options("mock_cdc_throttle", "USB/IP virtual serial port with OUT NAK throttling");
    opts.add_options()("l,limit-bytes", "每窗口接收字节上限（达到后本窗口暂停接收）",
                       cxxopts::value<std::uint32_t>()->default_value("64"))
            ("w,window-sec", "窗口时长（秒）：收满限流后暂停接收这么久再恢复",
             cxxopts::value<std::uint32_t>()->default_value("5"));
    auto result = parse_example_args(opts, argc, argv);

    const auto port = result["port"].as<std::uint16_t>();
    const auto busid = result["busid"].as<std::string>();
    const auto limit_bytes = result["limit-bytes"].as<std::uint32_t>();
    const auto window_ms = result["window-sec"].as<std::uint32_t>() * 1000u;

    spdlog::set_level(spdlog::level::debug);

    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5681)
                         .set_path("/usbipdcpp/mock_cdc_throttle")
                         .add(std::make_unique<ThrottleCdcAcmFunction>(limit_bytes, window_ms))
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }
    auto device = std::move(build.device);

    Server server;
    server.add_device(std::move(device));

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    SPDLOG_INFO("限流串口已启动：端口 {}，busid {}，每 {} ms 窗口最多接收 {} 字节",
                port, busid, window_ms, limit_bytes);
    SPDLOG_INFO("连接：usbip attach -r <主机> -b {}", busid);
    SPDLOG_INFO("设备统计收到的 '1' 字符数，每 {} ms 以「数字\\n」发回主机", window_ms / 2);
    SPDLOG_INFO("主机持续写入超过 {} 字节后，设备暂停接收 {} ms（OUT NAK），之后自动恢复",
                limit_bytes, window_ms);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();
    server.stop();
    return 0;
}