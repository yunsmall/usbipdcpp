#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <spdlog/spdlog.h>

#include "../example_utils.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/functions/RndisFunction.h"
#include "usbipdcpp/device/network_backends/EthernetEchoBackend.h"
// TunBackend 仅 Linux 内核提供 /dev/net/tun（含 Android/termux），Windows/macOS 不编译
#if defined(__linux__) || defined(__ANDROID__)
#include "usbipdcpp/device/network_backends/TunBackend.h"
#endif

#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
#include "../example_raw_gadget.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

namespace {

/// 解析 "02:10:83:00:00:01" 形式 MAC 地址
std::array<std::uint8_t, 6> parse_mac(const std::string &s) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::array<std::uint8_t, 6> mac{};
    if (s.size() != 17) {
        throw std::runtime_error("MAC 地址格式应为 02:10:83:00:00:01");
    }
    for (int i = 0; i < 6; i++) {
        int hi = hex_val(s[i * 3]);
        int lo = hex_val(s[i * 3 + 1]);
        if (hi < 0 || lo < 0 || (i < 5 && s[i * 3 + 2] != ':')) {
            throw std::runtime_error("MAC 地址格式应为 02:10:83:00:00:01");
        }
        mac[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return mac;
}

/// 解析 "192.168.53.1" 形式 IPv4 地址
std::array<std::uint8_t, 4> parse_ipv4(const std::string &s) {
    std::array<std::uint8_t, 4> ip{};
    std::size_t pos = 0;
    for (int i = 0; i < 4; i++) {
        int v = 0;
        auto [ptr, ec] = std::from_chars(s.data() + pos, s.data() + s.size(), v);
        if (ec != std::errc() || v < 0 || v > 255 || (i < 3 && (ptr == s.data() + s.size() || *ptr != '.'))) {
            throw std::runtime_error("IPv4 地址格式应为 192.168.53.1");
        }
        ip[i] = static_cast<std::uint8_t>(v);
        pos = static_cast<std::size_t>(ptr - s.data()) + (i < 3 ? 1 : 0);
    }
    if (pos != s.size()) {
        throw std::runtime_error("IPv4 地址格式应为 192.168.53.1");
    }
    return ip;
}

} // namespace

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_rndis",
                                     "Virtual ethernet adapter CDC RNDIS (USB/IP or raw-gadget)");
    opts.add_options()("mac", "Device MAC address", cxxopts::value<std::string>()->default_value("02:10:83:00:00:02"))
            ("ip", "Device-side IPv4 address", cxxopts::value<std::string>()->default_value("192.168.53.1"))
            ("tcp-port", "Device-side TCP echo port", cxxopts::value<std::uint16_t>()->default_value("5000"))
            ("transport", "Transport backend: usbip | raw-gadget",
             cxxopts::value<std::string>()->default_value("usbip"))
            ("u,udc", "UDC name under /sys/class/udc (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc.0"))
            ("d,driver", "UDC driver name (raw-gadget)",
             cxxopts::value<std::string>()->default_value("dummy_udc"))
#if defined(__linux__) || defined(__ANDROID__)
            // Linux/Android 才有 /dev/net/tun（TunBackend），其他平台不注册该选项
            ("tun", "Use Linux TUN backend instead of user-space echo: route the virtual NIC into this host's kernel "
                    "network stack (needs root); value = interface name (e.g. usbip%d)",
             cxxopts::value<std::string>())
#endif
            ;
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    auto mac = parse_mac(result["mac"].as<std::string>());
    auto ip = parse_ipv4(result["ip"].as<std::string>());
    auto tcp_port = result["tcp-port"].as<std::uint16_t>();
    const auto transport = result["transport"].as<std::string>();

    spdlog::set_level(spdlog::level::trace);

    RndisEndpointConfig endpoints_config{};
    std::unique_ptr<Server> server;
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    std::unique_ptr<raw_gadget::Gadget> gadget;
    std::optional<raw_gadget::UdcOptions> raw_udc;
#endif
    if (transport == "raw-gadget") {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        const raw_gadget::UdcOptions udc{.driver_name = result["driver"].as<std::string>(),
                                         .udc_name = result["udc"].as<std::string>()};
        error_code ec;
        auto allocator = example::RawEndpointAllocator::create(udc, UsbSpeed::Full, ec);
        if (!allocator) {
            SPDLOG_ERROR("查询 UDC {} 端点失败：{}", udc.udc_name, ec.message());
            return 1;
        }
        const auto notification = allocator->allocate(EndpointAttributes::Interrupt, true, 64);
        const auto data_in = allocator->allocate(EndpointAttributes::Bulk, true, 64);
        const auto data_out = allocator->allocate(EndpointAttributes::Bulk, false, 64);
        if (!notification || !data_in || !data_out) {
            SPDLOG_ERROR("UDC {} 没有足够的 CDC RNDIS 端点", udc.udc_name);
            return 1;
        }
        endpoints_config.interrupt_in = static_cast<std::uint8_t>(*notification);
        endpoints_config.data_in = static_cast<std::uint8_t>(*data_in);
        endpoints_config.data_out = static_cast<std::uint8_t>(*data_out);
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

    // 后端：默认 echo 模式纯用户态应答 ARP/ICMP/TCP（无需 root）；--tun 模式把
    // 虚拟网卡接入本机内核协议栈（需 root，仅 Linux）。handler 持有其指针，
    // 须活得比设备久
    std::unique_ptr<NetworkBackend> backend;
#if defined(__linux__) || defined(__ANDROID__)
    if (result.count("tun")) {
        auto tun_name = result["tun"].as<std::string>();
        auto tun = std::make_unique<TunBackend>(tun_name, ip, std::array<std::uint8_t, 4>{255, 255, 255, 0});
        SPDLOG_INFO("TUN backend: interface '{}', device IP {}.{}.{}.{} (ARP/ICMP/TCP answered by kernel stack)",
                    tun->interface_name(), ip[0], ip[1], ip[2], ip[3]);
        backend = std::move(tun);
    }
    else
#endif
    {
        backend = std::make_unique<EthernetEchoBackend>(mac, ip, tcp_port);
    }

    // RNDIS 双接口：通信接口（中断 IN 通知 + ep0 封装命令）+ 数据接口（双 bulk）。
    // Windows 通过设备类要求的 MS OS Compatible ID（RNDIS/5162001）免驱绑定，
    // 该描述符由 RndisFunction 在配置阶段写入。
    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x56E5)
                         .set_path("/usbipdcpp/mock_rndis")
                         .set_speed(UsbSpeed::Full)
                         .set_device_bcd(Version{1, 0, 0})
                         .add(make_rndis_function(backend.get(), mac, endpoints_config))
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }
    auto device = std::move(build.device);

    if (transport == "usbip") {
        server = std::make_unique<Server>();
        server->add_device(device);
        asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};
        if (auto ec = server->start(endpoint); ec) {
            SPDLOG_ERROR("服务器启动失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("Mock RNDIS (virtual ethernet adapter, driverless on Windows) started on port {}, busid {}",
                    port, busid);
        SPDLOG_INFO("Connect with: usbip attach -r <host> -b {}", busid);
    }
    else {
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
        error_code ec;
        gadget = std::make_unique<raw_gadget::Gadget>(device, raw_gadget::GadgetOptions{.udc = *raw_udc});
        ec = gadget->start();
        if (ec) {
            SPDLOG_ERROR("启动 raw-gadget 失败：{}", ec.message());
            return 1;
        }
        SPDLOG_INFO("device presented on {}; press Ctrl+C / SIGTERM to stop", raw_udc->udc_name);
#endif
    }

    SPDLOG_INFO("Device MAC: {:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}, device IP: {}.{}.{}.{}", mac[0], mac[1],
                mac[2], mac[3], mac[4], mac[5], ip[0], ip[1], ip[2], ip[3]);
    if (result.count("tun")) {
        SPDLOG_INFO("Device-side services: provided by this host's kernel network stack (via TUN)");
    }
    else {
        SPDLOG_INFO("Device-side services: ping (ICMP echo), TCP echo on port {}", tcp_port);
    }
    SPDLOG_INFO("Then on host: ip addr add {}.{}.{}.2/24 dev usbX, ping {}.{}.{}.{}, nc {}.{}.{}.{} {}",
                ip[0], ip[1], ip[2], ip[0], ip[1], ip[2], ip[3], ip[0], ip[1], ip[2], ip[3], tcp_port);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    // 帧统计线程：每 5 秒打印一次收发统计
    std::atomic<bool> running{true};
    std::thread stat_thread([&]() {
        auto last_tx = backend->tx_frames();
        auto last_rx = backend->rx_frames();
        while (running) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            auto tx = backend->tx_frames();
            auto rx = backend->rx_frames();
            SPDLOG_INFO("Frames - rx: {} (+{}), tx: {} (+{})", rx, rx - last_rx, tx, tx - last_tx);
            last_tx = tx;
            last_rx = rx;
        }
    });

    wait_for_exit();

    running = false;
    stat_thread.join();
    if (server) {
        server->stop();
    }
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET
    if (gadget) {
        gadget->stop();
    }
#endif

    SPDLOG_INFO("Mock RNDIS stopped. Received {} frames ({} bytes), sent {} frames ({} bytes)", backend->rx_frames(),
                backend->rx_bytes(), backend->tx_frames(), backend->tx_bytes());
    return 0;
}
