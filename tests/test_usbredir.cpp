#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "support/usbredir_client.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/PipeDeviceHandler.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/transport/usbredir/Server.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

std::shared_ptr<UsbDevice> make_pipe_device(std::shared_ptr<PipeDeviceHandler> *pipe_out) {
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0,
                    .interface_protocol = 0,
                    .endpoints = {{
                            UsbEndpoint{.address = 0x81,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                            UsbEndpoint{.address = 0x02,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                    }},
            },
    };
    auto device = UsbDevice::make("usbredir-pipe", 0x1234, 0x5690, interfaces, 1, 1, 0,
                                  "/usbipdcpp/usbredir_pipe", UsbSpeed::Full);
    auto pipe = device->with_handler<PipeDeviceHandler>();
    (void) pipe->setup_interface_handlers();
    if (pipe_out) {
        *pipe_out = pipe;
    }
    return device;
}

std::shared_ptr<UsbDevice> make_keyboard_device(std::shared_ptr<KeyboardHandler> *kb_out) {
    auto device = UsbDevice::make("usbredir-kb", 0x1234, 0x5679,
                                  {KeyboardHandler::make_interface(0x81)}, 1, 1, 0,
                                  "/usbipdcpp/usbredir_keyboard", UsbSpeed::Full, 0xABCD);
    auto handler = device->with_handler<SimpleVirtualDeviceHandler>();
    auto kb = handler->bind_interface<KeyboardHandler>(0);
    (void) handler->setup_interface_handlers();
    if (kb_out) {
        *kb_out = kb;
    }
    return device;
}

std::uint16_t start_server(usbredir::Server &server, std::shared_ptr<UsbDevice> device) {
    server.set_device(std::move(device));
    const auto ec = server.start(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    if (ec) {
        ADD_FAILURE() << "server start failed: " << ec.message();
        return 0;
    }
    return server.endpoint().port();
}

/// 等时流测试设备：IN 每包填满端点 mps 并带包序号模式，OUT 按 URB 记录
struct OutUrb {
    std::vector<std::vector<std::uint8_t>> packets;
};

struct HeldOutUrb {
    std::uint32_t seqnum = 0;
    int num_packets = 0;
    std::uint32_t actual_length = 0;
    TransferHandle transfer;
};

class IsoStreamHandler final : public VirtualInterfaceHandler {
public:
    explicit IsoStreamHandler(UsbInterface &intf) : VirtualInterfaceHandler(intf) {
    }

    /// 让下一个（以及之后所有）URB 的第一包带溢出错误，用于验证逐包状态上报
    void set_fail_first_packet(bool fail) {
        fail_first_packet_.store(fail, std::memory_order_release);
    }

    void handle_isochronous_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t,
                                     std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                     int num_iso_packets, std::error_code &ec) override {
        (void) ec;
        auto *trx = GenericTransfer::from_handle(transfer.get());
        if (ep.is_out()) {
            OutUrb urb;
            for (int i = 0; i < num_iso_packets; ++i) {
                const auto &descriptor = trx->iso_descriptors[static_cast<std::size_t>(i)];
                const auto begin = trx->data.begin() + descriptor.offset;
                urb.packets.emplace_back(begin, begin + descriptor.length);
            }
            {
                std::lock_guard lock(mutex_);
                ++out_urb_count_;
                if (hold_out_.load(std::memory_order_acquire)) {
                    // 模拟后端处理不过来：URB 挂着不完成，测试背压/取消
                    held_.push_back(HeldOutUrb{seqnum, num_iso_packets,
                                               static_cast<std::uint32_t>(trx->data.size()),
                                               std::move(transfer)});
                    cv_.notify_all();
                    return;
                }
                out_urbs_.push_back(std::move(urb));
            }
            cv_.notify_all();
            responder->submit(TransferCompletion::with_transfer(
                    seqnum, 0, static_cast<std::uint32_t>(trx->data.size()),
                    static_cast<std::uint32_t>(num_iso_packets), std::move(transfer)));
            return;
        }

        // IN：每包填满 wMaxPacketSize，包内容用包序号区分，便于检查 URB 内顺序
        const auto packet_size = static_cast<std::size_t>(ep.max_packet_size);
        const bool fail = fail_first_packet_.load(std::memory_order_acquire);
        for (int i = 0; i < num_iso_packets; ++i) {
            auto &descriptor = trx->iso_descriptors[static_cast<std::size_t>(i)];
            const auto offset = static_cast<std::size_t>(i) * packet_size;
            if (offset + packet_size > trx->data.size()) {
                break;
            }
            std::fill_n(trx->data.begin() + static_cast<std::ptrdiff_t>(offset), packet_size,
                        static_cast<std::uint8_t>(0x40 + (i & 0x3F)));
            descriptor.offset = static_cast<std::uint32_t>(offset);
            descriptor.length = static_cast<std::uint32_t>(packet_size);
            descriptor.status = (fail && i == 0)
                                        ? static_cast<std::uint32_t>(UrbStatusType::StatusEEOVERFLOW)
                                        : 0;
            descriptor.actual_length =
                    (fail && i == 0) ? 0 : static_cast<std::uint32_t>(packet_size);
        }
        responder->submit(TransferCompletion::with_transfer(
                seqnum, 0, static_cast<std::uint32_t>(transfer_buffer_length),
                static_cast<std::uint32_t>(num_iso_packets), std::move(transfer)));
    }

    /// 等 OUT URB 数量达到 count（超时返回 false）
    bool wait_out_urbs(std::size_t count, int timeout_ms = 3000) {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [&] { return out_urbs_.size() >= count; });
    }

    std::vector<OutUrb> out_urbs() const {
        std::lock_guard lock(mutex_);
        return out_urbs_;
    }

    /// 提交后不完成 OUT URB，制造在途积压
    void set_hold_out(bool hold) {
        hold_out_.store(hold, std::memory_order_release);
    }

    bool wait_held_out_urbs(std::size_t count, int timeout_ms = 3000) {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [&] { return held_.size() >= count; });
    }

    std::size_t out_urb_count() const {
        std::lock_guard lock(mutex_);
        return out_urb_count_;
    }

    std::size_t held_out_count() const {
        std::lock_guard lock(mutex_);
        return held_.size();
    }

    /// 完成所有挂起的 OUT URB（模拟后端恢复）
    void release_out_urbs() {
        std::vector<HeldOutUrb> held;
        {
            std::lock_guard lock(mutex_);
            held.swap(held_);
        }
        for (auto &urb: held) {
            responder->submit(TransferCompletion::with_transfer(
                    urb.seqnum, 0, urb.actual_length,
                    static_cast<std::uint32_t>(urb.num_packets), std::move(urb.transfer)));
        }
    }

    bool cancel_pending_urb(std::uint32_t transfer_id) override {
        std::lock_guard lock(mutex_);
        const auto it = std::find_if(held_.begin(), held_.end(), [transfer_id](const HeldOutUrb &held) {
            return held.seqnum == transfer_id;
        });
        if (it == held_.end()) {
            return false;
        }
        // 同步取消：不会再产生完成消息，transfer 随句柄析构释放
        held_.erase(it);
        return true;
    }

private:
    std::atomic<bool> fail_first_packet_{false};
    std::atomic<bool> hold_out_{false};
    mutable std::mutex mutex_;
    std::vector<OutUrb> out_urbs_;
    std::vector<HeldOutUrb> held_;
    std::size_t out_urb_count_ = 0;
    std::condition_variable cv_;
};

std::shared_ptr<UsbDevice> make_iso_device(std::shared_ptr<IsoStreamHandler> *out) {
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0,
                    .interface_protocol = 0,
                    .endpoints = {{
                            UsbEndpoint{.address = 0x81,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                                        .max_packet_size = 64,
                                        .interval = 1},
                            UsbEndpoint{.address = 0x02,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                                        .max_packet_size = 64,
                                        .interval = 1},
                    }},
            },
    };
    auto device = UsbDevice::make("usbredir-iso", 0x1234, 0x5692, interfaces, 1, 1, 0,
                                  "/usbipdcpp/usbredir_iso", UsbSpeed::Full);
    auto handler = device->with_handler<SimpleVirtualDeviceHandler>();
    auto iso = handler->bind_interface<IsoStreamHandler>(0);
    (void) handler->setup_interface_handlers();
    if (out) {
        *out = iso;
    }
    return device;
}

} // namespace

TEST(Usbredir, ControlAndBulkRoundTrip) {
    std::shared_ptr<PipeDeviceHandler> pipe;
    auto device = make_pipe_device(&pipe);

    std::atomic<bool> echo_running{true};
    // jthread：断言失败提前返回时自动请求停止并 join，避免 std::thread
    // 析构时 joinable 直接 terminate
    std::jthread echo_thread([&](std::stop_token stop_token) {
        PipeXfer xfer;
        while (!stop_token.stop_requested() && echo_running.load(std::memory_order_acquire)) {
            if (pipe->read(xfer, 100)) {
                pipe->write(PipeXfer{.ep = 0x81, .data = std::move(xfer.data)}, 100);
            }
        }
    });

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info()) << "server did not announce the device";

    EXPECT_EQ(client.device_info().vendor_id, 0x1234);
    EXPECT_EQ(client.device_info().product_id, 0x5690);
    constexpr std::size_t ep_in_index = ((0x81 & 0x80) >> 3) | (0x81 & 0x0F);
    EXPECT_EQ(client.endpoints()[ep_in_index].type, usb_redir_type_bulk);
    EXPECT_EQ(client.endpoints()[ep_in_index].max_packet_size, 64);
    EXPECT_EQ(client.endpoints()[ep_in_index].interface, 0);

    // GET_DESCRIPTOR(Device)：18 字节，VID/PID 正确
    auto descriptor = client.control(0x80, 0x06, 0x80, 0x0100, 0, 18);
    ASSERT_TRUE(descriptor.has_value());
    EXPECT_EQ(descriptor->status, usb_redir_success);
    ASSERT_EQ(descriptor->data.size(), 18u);
    EXPECT_EQ(descriptor->data[8] | (descriptor->data[9] << 8), 0x1234);
    EXPECT_EQ(descriptor->data[10] | (descriptor->data[11] << 8), 0x5690);

    // 未配置时 GET_CONFIGURATION 必须返回 0
    auto configuration = client.get_configuration();
    ASSERT_TRUE(configuration.has_value());
    EXPECT_EQ(configuration->status, usb_redir_success);
    ASSERT_FALSE(configuration->data.empty());
    EXPECT_EQ(configuration->data[0], 0);

    auto set_configuration = client.set_configuration(1);
    ASSERT_TRUE(set_configuration.has_value());
    EXPECT_EQ(set_configuration->status, usb_redir_success);

    configuration = client.get_configuration();
    ASSERT_TRUE(configuration.has_value());
    ASSERT_FALSE(configuration->data.empty());
    EXPECT_EQ(configuration->data[0], 1);

    // alt setting 往返
    auto set_alt = client.set_alt_setting(0, 0);
    ASSERT_TRUE(set_alt.has_value());
    EXPECT_EQ(set_alt->status, usb_redir_success);
    auto get_alt = client.get_alt_setting(0);
    ASSERT_TRUE(get_alt.has_value());
    ASSERT_GE(get_alt->data.size(), 2u);
    EXPECT_EQ(get_alt->data[1], 0);

    // bulk OUT -> 设备回显 -> bulk IN
    const std::vector<std::uint8_t> payload{'h', 'e', 'l', 'l', 'o'};
    auto out = client.bulk_out(0x02, payload);
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(out->status, usb_redir_success);
    EXPECT_EQ(out->length, payload.size());

    auto in = client.bulk_in(0x81, 64);
    ASSERT_TRUE(in.has_value());
    EXPECT_EQ(in->status, usb_redir_success);
    EXPECT_EQ(in->data, payload);

    client.close();
    server.stop();
    echo_running.store(false, std::memory_order_release);
    echo_thread.join();
}

TEST(Usbredir, InterruptInputStream) {
    std::shared_ptr<KeyboardHandler> keyboard;
    auto device = make_keyboard_device(&keyboard);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    constexpr std::uint8_t endpoint = 0x81;
    constexpr std::uint8_t key_a = 0x04;
    ASSERT_TRUE(client.start_interrupt_receiving(endpoint));

    keyboard->press_key(key_a);
    // 键盘报告带 Report ID：byte0=报告 id，byte1=修饰键，byte2=保留，
    // 之后的键码数组里应出现 A
    const auto report_has_key = [](const std::vector<std::uint8_t> &report,
                                   std::uint8_t key) {
        return report.size() >= 4 &&
               std::find(report.begin() + 3, report.end(), key) != report.end();
    };
    bool saw_press = false;
    for (int i = 0; i < 5 && !saw_press; ++i) {
        auto report = client.pop_interrupt(endpoint, 1000);
        if (report && report_has_key(*report, key_a)) {
            saw_press = true;
        }
    }
    EXPECT_TRUE(saw_press);

    keyboard->release_key(key_a);
    bool saw_release = false;
    for (int i = 0; i < 5 && !saw_release; ++i) {
        auto report = client.pop_interrupt(endpoint, 1000);
        if (report && !report_has_key(*report, key_a)) {
            saw_release = true;
        }
    }
    EXPECT_TRUE(saw_release);

    EXPECT_TRUE(client.stop_interrupt_receiving(endpoint));
    client.close();
    server.stop();
}

TEST(Usbredir, DeviceRemovalSendsDeviceDisconnect) {
    // 标准设备侧行为：物理设备消失时先给主机发 device_disconnect，
    // 主机（QEMU usb-redir）收到后 detach 虚拟设备
    auto device = make_pipe_device(nullptr);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());

    server.notify_device_removed();
    EXPECT_TRUE(client.wait_disconnected(3000)) << "host did not receive device_disconnect";

    client.close();
    server.stop();
}

TEST(Usbredir, RejectsUnknownEndpoint) {
    std::shared_ptr<PipeDeviceHandler> pipe;
    auto device = make_pipe_device(&pipe);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());

    // 端点不存在（0x83）→ 协议层回 inval，而不是挂死
    auto response = client.bulk_in(0x83, 64, 2000);
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, usb_redir_inval);

    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamIn) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    constexpr std::uint8_t ep_in = 0x81;
    constexpr std::size_t mps = 64;

    auto started = client.start_iso_stream(ep_in, 2, 2);
    ASSERT_TRUE(started.has_value());
    EXPECT_EQ(started->status, usb_redir_success);

    // 同一条流不能重复启动
    auto duplicate = client.start_iso_stream(ep_in, 2, 2);
    ASSERT_TRUE(duplicate.has_value());
    EXPECT_EQ(duplicate->status, usb_redir_inval);

    // 每个 URB 两包，包内容按包序号区分；设备连续推流，主机按到达顺序消费
    for (int i = 0; i < 4; ++i) {
        auto packet = client.pop_iso_packet(ep_in, 3000);
        ASSERT_TRUE(packet.has_value()) << "packet " << i;
        EXPECT_EQ(packet->status, usb_redir_success);
        EXPECT_EQ(packet->length, mps);
        ASSERT_EQ(packet->data.size(), mps);
        EXPECT_EQ(packet->data.front(), static_cast<std::uint8_t>(0x40 + (i % 2)));
    }

    auto stopped = client.stop_iso_stream(ep_in);
    ASSERT_TRUE(stopped.has_value());
    EXPECT_EQ(stopped->status, usb_redir_success);

    // 停止后允许还有在途包；再启动一次应重新工作
    auto restarted = client.start_iso_stream(ep_in, 1, 1);
    ASSERT_TRUE(restarted.has_value());
    EXPECT_EQ(restarted->status, usb_redir_success);
    EXPECT_TRUE(client.stop_iso_stream(ep_in).has_value());

    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamReportsPerPacketError) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    constexpr std::uint8_t ep_in = 0x81;
    iso->set_fail_first_packet(true);
    auto started = client.start_iso_stream(ep_in, 2, 2);
    ASSERT_TRUE(started.has_value());
    EXPECT_EQ(started->status, usb_redir_success);

    // 同一 URB 里第一包溢出，第二包正常：主机应收到一个 babble 状态的空包，
    // 随后同一 URB 的正常包仍带数据到达
    bool saw_error = false;
    bool saw_data_after_error = false;
    for (int i = 0; i < 30 && !saw_data_after_error; ++i) {
        auto packet = client.pop_iso_packet(ep_in, 3000);
        ASSERT_TRUE(packet.has_value()) << "packet " << i;
        if (packet->status != usb_redir_success) {
            EXPECT_EQ(packet->status, usb_redir_babble);
            EXPECT_TRUE(packet->data.empty());
            saw_error = true;
        }
        else if (saw_error) {
            EXPECT_EQ(packet->data.size(), 64u);
            saw_data_after_error = true;
        }
    }
    EXPECT_TRUE(saw_error);
    EXPECT_TRUE(saw_data_after_error);

    EXPECT_TRUE(client.stop_iso_stream(ep_in).has_value());
    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamOut) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    constexpr std::uint8_t ep_out = 0x02;
    auto started = client.start_iso_stream(ep_out, 2, 2);
    ASSERT_TRUE(started.has_value());
    EXPECT_EQ(started->status, usb_redir_success);

    // 超过 wMaxPacketSize 的 OUT 包：设备回端点级 inval，且流继续可用
    client.send_iso_out(ep_out, std::vector<std::uint8_t>(65, 0xAA));
    bool saw_oversize = false;
    for (int i = 0; i < 3 && !saw_oversize; ++i) {
        auto event = client.pop_iso_status(2000);
        ASSERT_TRUE(event.has_value()) << "status event " << i;
        if (event->first == ep_out && event->second == usb_redir_inval) {
            saw_oversize = true;
        }
    }
    EXPECT_TRUE(saw_oversize);

    // 每个 URB 两包：前两包组成一笔，后两包组成下一笔；零长度等时包合法
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{1, 2, 3});
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{4, 5, 6});
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{7, 8});
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{});

    ASSERT_TRUE(iso->wait_out_urbs(2, 3000)) << "device did not submit two isochronous URBs";
    const auto urbs = iso->out_urbs();
    ASSERT_GE(urbs.size(), 2u);
    ASSERT_EQ(urbs[0].packets.size(), 2u);
    EXPECT_EQ(urbs[0].packets[0], (std::vector<std::uint8_t>{1, 2, 3}));
    EXPECT_EQ(urbs[0].packets[1], (std::vector<std::uint8_t>{4, 5, 6}));
    ASSERT_EQ(urbs[1].packets.size(), 2u);
    EXPECT_EQ(urbs[1].packets[0], (std::vector<std::uint8_t>{7, 8}));
    EXPECT_TRUE(urbs[1].packets[1].empty());

    auto stopped = client.stop_iso_stream(ep_out);
    ASSERT_TRUE(stopped.has_value());
    EXPECT_EQ(stopped->status, usb_redir_success);

    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamOutBackpressureAndCancel) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    constexpr std::uint8_t ep_out = 0x02;
    // URB 数 1、每 URB 1 包：后端挂起后在途立即占满，后续包应被丢弃
    iso->set_hold_out(true);
    auto started = client.start_iso_stream(ep_out, 1, 1);
    ASSERT_TRUE(started.has_value());
    EXPECT_EQ(started->status, usb_redir_success);

    client.send_iso_out(ep_out, std::vector<std::uint8_t>{1});
    ASSERT_TRUE(iso->wait_held_out_urbs(1, 2000)) << "first URB was not submitted";

    client.send_iso_out(ep_out, std::vector<std::uint8_t>{2});
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{3});
    // GET_CONFIGURATION 排在两个 OUT 包之后，返回说明它们已被服务端处理
    ASSERT_TRUE(client.get_configuration().has_value());
    EXPECT_EQ(iso->out_urb_count(), 1u) << "packets should be dropped while all URB slots are in flight";

    // 后端恢复：在途 URB 完成，流应该重新接受数据
    iso->release_out_urbs();
    EXPECT_EQ(iso->held_out_count(), 0u);
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{4});
    ASSERT_TRUE(iso->wait_held_out_urbs(1, 2000)) << "stream did not recover after backpressure";
    EXPECT_EQ(iso->out_urb_count(), 2u);

    // 停止时挂起的 OUT URB 必须被同步取消，不能卡住会话
    auto stopped = client.stop_iso_stream(ep_out);
    ASSERT_TRUE(stopped.has_value());
    EXPECT_EQ(stopped->status, usb_redir_success);
    EXPECT_EQ(iso->held_out_count(), 0u);

    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamResetStopsStreams) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    constexpr std::uint8_t ep_in = 0x81;
    auto started = client.start_iso_stream(ep_in, 2, 2);
    ASSERT_TRUE(started.has_value());
    EXPECT_EQ(started->status, usb_redir_success);

    // 总线复位应停掉旧流；随后同一端点能重新启动，说明旧流已被清理
    client.reset();
    auto restarted = client.start_iso_stream(ep_in, 1, 1);
    ASSERT_TRUE(restarted.has_value());
    EXPECT_EQ(restarted->status, usb_redir_success);

    EXPECT_TRUE(client.stop_iso_stream(ep_in).has_value());
    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamConcurrentDirections) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    constexpr std::uint8_t ep_in = 0x81;
    constexpr std::uint8_t ep_out = 0x02;
    auto in_started = client.start_iso_stream(ep_in, 2, 2);
    ASSERT_TRUE(in_started.has_value());
    EXPECT_EQ(in_started->status, usb_redir_success);
    auto out_started = client.start_iso_stream(ep_out, 2, 2);
    ASSERT_TRUE(out_started.has_value());
    EXPECT_EQ(out_started->status, usb_redir_success);

    // 两个方向同时工作，互不阻塞
    for (int i = 0; i < 3; ++i) {
        auto packet = client.pop_iso_packet(ep_in, 3000);
        ASSERT_TRUE(packet.has_value()) << "IN packet " << i;
        EXPECT_EQ(packet->status, usb_redir_success);
    }
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{0x10, 0x11});
    client.send_iso_out(ep_out, std::vector<std::uint8_t>{0x12});
    ASSERT_TRUE(iso->wait_out_urbs(1, 3000));
    EXPECT_EQ(iso->out_urbs().front().packets.size(), 2u);

    EXPECT_TRUE(client.stop_iso_stream(ep_in).has_value());
    EXPECT_TRUE(client.stop_iso_stream(ep_out).has_value());
    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamClientDisconnectCleansUp) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    // 不停止流直接断开：会话收尾必须自己停流、取消在途 URB，不能挂死
    ASSERT_TRUE(client.start_iso_stream(0x81, 2, 2).has_value());
    ASSERT_TRUE(client.start_iso_stream(0x02, 2, 2).has_value());
    client.send_iso_out(0x02, std::vector<std::uint8_t>{1});
    client.send_iso_out(0x02, std::vector<std::uint8_t>{2});

    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamDeviceRemovalDisconnects) {
    std::shared_ptr<IsoStreamHandler> iso;
    auto device = make_iso_device(&iso);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());
    ASSERT_TRUE(client.set_configuration(1).has_value());

    ASSERT_TRUE(client.start_iso_stream(0x81, 2, 2).has_value());
    server.notify_device_removed();
    EXPECT_TRUE(client.wait_disconnected(3000)) << "host did not receive device_disconnect";

    client.close();
    server.stop();
}

TEST(Usbredir, IsoStreamRejectsInvalidRequests) {
    std::shared_ptr<PipeDeviceHandler> pipe;
    auto device = make_pipe_device(&pipe);

    usbredir::Server server;
    const auto port = start_server(server, device);
    ASSERT_NE(port, 0);

    usbredir_test::Client client;
    std::string connect_error;
    ASSERT_TRUE(client.connect("127.0.0.1", port, &connect_error)) << connect_error;
    ASSERT_TRUE(client.wait_device_info());

    // 非等时端点不能启动等时流
    auto rejected = client.start_iso_stream(0x81, 2, 2);
    ASSERT_TRUE(rejected.has_value());
    EXPECT_EQ(rejected->status, usb_redir_inval);

    // 参数越界同样拒绝
    rejected = client.start_iso_stream(0x81, 0, 2);
    ASSERT_TRUE(rejected.has_value());
    EXPECT_EQ(rejected->status, usb_redir_inval);
    rejected = client.start_iso_stream(0x81, 2, 0);
    ASSERT_TRUE(rejected.has_value());
    EXPECT_EQ(rejected->status, usb_redir_inval);
    rejected = client.start_iso_stream(0x81, 33, 2);
    ASSERT_TRUE(rejected.has_value());
    EXPECT_EQ(rejected->status, usb_redir_inval);
    rejected = client.start_iso_stream(0x81, 2, 17);
    ASSERT_TRUE(rejected.has_value());
    EXPECT_EQ(rejected->status, usb_redir_inval);

    // 不存在的端点
    rejected = client.start_iso_stream(0x83, 2, 2);
    ASSERT_TRUE(rejected.has_value());
    EXPECT_EQ(rejected->status, usb_redir_inval);

    // 未启动的流上收到 OUT 包：回一条端点级错误状态（前面每次被拒绝的
    // start 也会产生一条状态事件，这里循环足够多次把它们排空）
    client.send_iso_out(0x02, std::vector<std::uint8_t>{1, 2});
    bool saw_inval = false;
    for (int i = 0; i < 10 && !saw_inval; ++i) {
        auto event = client.pop_iso_status(1000);
        ASSERT_TRUE(event.has_value()) << "status event " << i;
        if (event->first == 0x02 && event->second == usb_redir_inval) {
            saw_inval = true;
        }
    }
    EXPECT_TRUE(saw_inval);

    // 停止不存在的流
    auto stopped = client.stop_iso_stream(0x02);
    ASSERT_TRUE(stopped.has_value());
    EXPECT_EQ(stopped->status, usb_redir_inval);

    client.close();
    server.stop();
}
