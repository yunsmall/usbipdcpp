#include <array>
#include <iostream>
#include <memory>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include "../example_utils.h"
#include "mock_cdc_throttle.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/functions/CdcAcmFunction.h"

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
#include "../example_raw_gadget.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

/**
 * 限流串口示例：固定窗口内只能接收固定字节数，超出后设备暂停接收（OUT NAK
 * 背压），一段时间后自动恢复。
 *
 * 装配走 CdcAcmFunction：接口模板、handler 关联和 IAD 由功能类完成，示例只
 * 提供限流数据 handler 的创建逻辑。
 *
 * 用法：
 *   ./mock_cdc_throttle --limit-bytes 128 --window-sec 3
 */
namespace {

class ThrottleCdcAcmFunction final : public CdcAcmFunction {
public:
    ThrottleCdcAcmFunction(std::uint32_t limit_bytes, std::uint32_t window_ms,
                           CdcAcmEndpointConfig config = {}) :
        CdcAcmFunction(config), limit_bytes(limit_bytes), window_ms(window_ms) {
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

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_cdc_throttle",
                                     "Virtual serial port with OUT NAK throttling (USB/IP or raw-gadget)");
    opts.add_options()("l,limit-bytes", "每窗口接收字节上限（达到后本窗口暂停接收）",
                       cxxopts::value<std::uint32_t>()->default_value("64"))
            ("w,window-sec", "窗口时长（秒）：收满限流后暂停接收这么久再恢复",
             cxxopts::value<std::uint32_t>()->default_value("5"))
            ("transport", "Transport backend: usbip | raw-gadget",
             cxxopts::value<std::string>()->default_value("usbip"))
            ("u,udc", "UDC name under /sys/class/udc (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc.0"))
            ("d,driver", "UDC driver name (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc"));
    auto result = parse_example_args(opts, argc, argv);

    const auto port = result["port"].as<std::uint16_t>();
    const auto busid = result["busid"].as<std::string>();
    const auto limit_bytes = result["limit-bytes"].as<std::uint32_t>();
    const auto window_ms = result["window-sec"].as<std::uint32_t>() * 1000u;
    const auto transport = result["transport"].as<std::string>();

    spdlog::set_level(spdlog::level::debug);

    UsbSpeed speed = UsbSpeed::Full;
    std::unique_ptr<Server> server;
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    std::unique_ptr<raw_gadget::Gadget> gadget;
    std::optional<raw_gadget::UdcOptions> raw_udc;
#endif

    // 端点地址保持 example 原来的 0x82/0x81/0x01
    CdcAcmEndpointConfig endpoints{
            .interrupt_in = 0x82,
            .data_in = 0x81,
            .data_out = 0x01,
    };

    if (transport == "raw-gadget") {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        const raw_gadget::UdcOptions udc{.driver_name = result["driver"].as<std::string>(),
                                         .udc_name = result["udc"].as<std::string>()};
        error_code ec;
        auto allocator = example::RawEndpointAllocator::create(udc, UsbSpeed::High, ec);
        if (!allocator) {
            SPDLOG_ERROR("查询 UDC {} 端点失败：{}", udc.udc_name, ec.message());
            return 1;
        }
        const auto notification = allocator->allocate(EndpointAttributes::Interrupt, true, 16);
        const auto data_in = allocator->allocate(EndpointAttributes::Bulk, true, 512);
        const auto data_out = allocator->allocate(EndpointAttributes::Bulk, false, 512);
        if (!notification || !data_in || !data_out) {
            SPDLOG_ERROR("UDC {} 没有足够的 CDC ACM 端点", udc.udc_name);
            return 1;
        }
        endpoints.interrupt_in = static_cast<std::uint8_t>(*notification);
        endpoints.data_in = static_cast<std::uint8_t>(*data_in);
        endpoints.data_out = static_cast<std::uint8_t>(*data_out);
        speed = UsbSpeed::High;
        raw_udc = udc;
#else
        SPDLOG_ERROR("raw-gadget 传输不可用（需要 Linux 且编译了 usbipdcpp_raw_gadget）");
        return 1;
#endif
    }
    else if (transport != "usbip") {
        SPDLOG_ERROR("未知 transport: {}（支持 usbip | raw-gadget）", transport);
        return 1;
    }

    VirtualDeviceBuilder builder(busid, 0x1234, 0x5681);
    builder.set_speed(speed).set_device_class(0x02).set_path("/usbipdcpp/mock_cdc_throttle");
    builder.add(std::make_unique<ThrottleCdcAcmFunction>(limit_bytes, window_ms, endpoints));
    auto built = builder.build();
    if (!built) {
        SPDLOG_ERROR("创建设备失败：{}", built.error.message());
        return 1;
    }

    if (transport == "usbip") {
        server = std::make_unique<Server>();
        server->add_device(built.device);
        asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
        if (auto ec = server->start(endpoint); ec) {
            SPDLOG_ERROR("服务器启动失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("限流串口已启动：端口 {}，busid {}，每 {} ms 窗口最多接收 {} 字节",
                    port, busid, window_ms, limit_bytes);
    }
    else {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        error_code ec;
        gadget = std::make_unique<raw_gadget::Gadget>(built.device, raw_gadget::GadgetOptions{.udc = *raw_udc});
        ec = gadget->start();
        if (ec) {
            SPDLOG_ERROR("启动 raw-gadget 失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("device presented on {}; press Ctrl+C / SIGTERM to stop", raw_udc->udc_name);
#endif
    }

    SPDLOG_INFO("设备统计收到的 '1' 字符数，每 {} ms 以「数字\\n」发回主机", window_ms / 2);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();
    if (server) {
        server->stop();
    }
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    if (gadget) {
        gadget->stop();
    }
#endif
    return 0;
}
