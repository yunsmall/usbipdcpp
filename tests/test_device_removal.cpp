// 设备被物理移除（is_device_removed()）后的释放语义专项测试：导入前被移除、
// 传输中被移除、FIN/RST 断开、stop 并发、多客户端争用——设备都必须从 using
// 列表直接丢弃、绝不回可用列表（后端只在拔出那一刻扫一遍列表，放回去就是
// 没人再清得掉的僵尸，只会在下次导入时白跑一次打开失败）。
// 真实 libusb 主机侧的置位路径（hotplug / 传输回调 / try_remove_dead_device）
// 需要真实设备，由 e2e 覆盖；这里用虚拟设备复现同样的语义
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/transport/usbip/protocol.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {
// 虚拟设备没有真实热插拔事件；测试用桥的 notify_device_removed() 模拟物理拔出
void mark_device_removed(const std::shared_ptr<UsbDevice> &device) {
    auto bridge = std::dynamic_pointer_cast<device::VirtualDeviceUrbBridge>(device->handler);
    ASSERT_NE(bridge, nullptr);
    bridge->notify_device_removed();
}

// 构造虚拟键盘设备（接口定义与 mock_keyboard 相同）
std::shared_ptr<UsbDevice> make_removable_keyboard() {
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
                    .interface_subclass = 0x01, // Boot Interface Subclass
                    .interface_protocol = 0x01, // Keyboard
                    .endpoints = {{
                            UsbEndpoint{
                                    .address = 0x81, // IN
                                    .attributes = 0x03,
                                    .max_packet_size = 16,
                                    .interval = 10,
                            },
                    }},
            },
    };
    auto mock_keyboard = std::make_shared<UsbDevice>(UsbDevice{
            .path = "/test/mock_keyboard",
            .busid = "1-1",
            .bus_num = 1,
            .dev_num = 1,
            .speed = static_cast<std::uint32_t>(UsbSpeed::Full),
            .vendor_id = 0x1234,
            .product_id = 0x5678,
            .device_bcd = 0xABCD,
            .device_class = 0x00,
            .device_subclass = 0x00,
            .device_protocol = 0x00,
            .configuration_value = 1,
            .num_configurations = 1,
            .interfaces = interfaces,
            .ep0_in = UsbEndpoint::get_ep0_in(UsbSpeed::Full),
            .ep0_out = UsbEndpoint::get_ep0_out(UsbSpeed::Full),
    });
    auto device_handler = std::make_shared<device::DeviceHandler>(*mock_keyboard);
    device_handler->bind_interface(0, std::make_shared<device::KeyboardHandler>(mock_keyboard->interfaces[0]));
    (void) device_handler->setup_interface_handlers();
    mock_keyboard->handler = std::make_shared<device::VirtualDeviceUrbBridge>(*mock_keyboard, device_handler);
    return mock_keyboard;
}

// 断言设备已被丢弃：可用与使用中两个列表都为空
void expect_discarded(Server &server) {
    server.with_devices([](const auto &available, const auto &using_devices) {
        EXPECT_TRUE(available.empty());
        EXPECT_TRUE(using_devices.empty());
    });
}

// 跑一轮"导入 → 传输中设备被移除 → 客户端断开"，断言设备被丢弃。
// use_rst 选择断开方式（FIN / RST 走 receiver 的不同收尾分支）
void expect_removed_device_discarded(bool use_rst) {
    asio::io_context io;
    usbipdcpp::usbip::Server server;
    auto device = make_removable_keyboard();
    server.add_device(device);
    ASSERT_FALSE(server.start(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0)));

    asio::ip::tcp::socket client(io);
    ASSERT_TRUE(connect_with_retry(client, server.endpoint()));
    ASSERT_EQ(import_device(client, "1-1"), 0u);
    {
        server.with_devices([](const auto &available, const auto &using_devices) {
            EXPECT_TRUE(available.empty());
            EXPECT_EQ(using_devices.size(), 1u);
        });
    }

    mark_device_removed(device); // 传输期间设备被物理拔出

    if (use_rst) {
        rst_disconnect(client);
    }
    else {
        client.close();
    }
    ASSERT_TRUE(wait_sessions_gone(server));
    expect_discarded(server);
    server.stop();
}
} // namespace

TEST(TestDeviceRemoval, RemovedDeviceIsNotReturnedToAvailable) {
    expect_removed_device_discarded(false);
}

TEST(TestDeviceRemoval, RemovedDeviceIsNotReturnedToAvailableOnRst) {
    expect_removed_device_discarded(true);
}

TEST(TestDeviceRemoval, AliveDeviceIsReturnedToAvailable) {
    // 对照组：设备未被移除时断开，照常回可用列表（丢弃逻辑不能误伤正常设备）
    asio::io_context io;
    usbipdcpp::usbip::Server server;
    auto device = make_removable_keyboard();
    server.add_device(device);
    ASSERT_FALSE(server.start(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0)));

    asio::ip::tcp::socket client(io);
    ASSERT_TRUE(connect_with_retry(client, server.endpoint()));
    ASSERT_EQ(import_device(client, "1-1"), 0u);
    client.close();
    ASSERT_TRUE(wait_sessions_gone(server));

    {
        server.with_devices([](const auto &available, const auto &using_devices) {
            EXPECT_EQ(available.size(), 1u);
            EXPECT_TRUE(using_devices.empty());
        });
    }
    server.stop();
}

TEST(TestDeviceRemoval, ImportRemovedDeviceFailsAndIsDiscarded) {
    // 已移除但还残留在列表里的设备（释放与标记之间的竞态窗口）：导入必然
    // 失败（打开已拔出的设备不可能成功），失败后设备被直接丢弃，不会留在
    // 列表里反复被导入——换个连接再导入只会得到"设备不存在"
    asio::io_context io;
    usbipdcpp::usbip::Server server;
    auto device = make_removable_keyboard();
    mark_device_removed(device); // 拔出后残留在列表里
    server.add_device(device);
    ASSERT_FALSE(server.start(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0)));

    asio::ip::tcp::socket client(io);
    ASSERT_TRUE(connect_with_retry(client, server.endpoint()));
    ASSERT_EQ(import_device(client, "1-1"), static_cast<std::uint32_t>(OperationStatuType::NA));
    expect_discarded(server);

    client.close();
    ASSERT_TRUE(wait_sessions_gone(server));

    asio::ip::tcp::socket retry_client(io);
    ASSERT_TRUE(connect_with_retry(retry_client, server.endpoint()));
    EXPECT_EQ(import_device(retry_client, "1-1"), static_cast<std::uint32_t>(OperationStatuType::NoDev));
    retry_client.close();
    ASSERT_TRUE(wait_sessions_gone(server));
    server.stop();
}

TEST(TestDeviceRemoval, StopWithRemovedImportedDevice) {
    // stop() 打断正在传输且已被移除设备的 session：设备同样要从 using 丢弃，
    // 不能在 stop 的收尾路径上被塞回可用列表
    asio::io_context io;
    usbipdcpp::usbip::Server server;
    auto device = make_removable_keyboard();
    server.add_device(device);
    ASSERT_FALSE(server.start(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0)));

    asio::ip::tcp::socket client(io);
    ASSERT_TRUE(connect_with_retry(client, server.endpoint()));
    ASSERT_EQ(import_device(client, "1-1"), 0u);

    mark_device_removed(device); // 传输期间设备被物理拔出
    server.stop();             // 不关客户端直接 stop，走打断路径

    expect_discarded(server);
    client.close();
}

TEST(TestDeviceRemoval, SecondClientCannotImportDeviceInUseEvenIfRemoved) {
    // 设备已被移除但第一个客户端还占着（session 未收尾）：第二个客户端导入
    // 必须被拒（设备仍在 using），不能因"已移除"而放行；第一个断开后丢弃
    asio::io_context io;
    usbipdcpp::usbip::Server server;
    auto device = make_removable_keyboard();
    server.add_device(device);
    ASSERT_FALSE(server.start(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0)));

    asio::ip::tcp::socket client_a(io);
    ASSERT_TRUE(connect_with_retry(client_a, server.endpoint()));
    ASSERT_EQ(import_device(client_a, "1-1"), 0u);

    mark_device_removed(device); // 使用期间设备被物理拔出

    asio::ip::tcp::socket client_b(io);
    ASSERT_TRUE(connect_with_retry(client_b, server.endpoint()));
    EXPECT_NE(import_device(client_b, "1-1"), 0u); // 占用中，拒绝
    client_b.close();

    client_a.close();
    ASSERT_TRUE(wait_sessions_gone(server));
    expect_discarded(server); // 断开后从 using 丢弃，不回可用列表
    server.stop();
}