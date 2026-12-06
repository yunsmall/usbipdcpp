#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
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
    pipe->setup_interface_handlers();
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
    handler->setup_interface_handlers();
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
