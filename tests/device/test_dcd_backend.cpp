// DCD 直连后端测试：硬件端点事件直接进入 DeviceHandler，不经过 URB。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

struct DcdFixture {
    UsbDevice device = *UsbDevice::make("1-1", 0x1234, 0x5678,
                                        {KeyboardHandler::make_interface(0x81)});
    KeyboardHandler keyboard{device.interfaces[0]};
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers{test_support::non_owning(keyboard)};
    DeviceHandler core{device};
    MockDcd ops;
    DcdBackend backend{core, ops};

    DcdFixture() {
        core.bind_interface(0, handlers[0]);
        EXPECT_FALSE(core.setup_interface_handlers());
        error_code ec;
        backend.start(ec);
        EXPECT_FALSE(ec);
    }

    ~DcdFixture() {
        backend.stop();
    }

    void post_setup(const SetupPacket &setup) {
        const auto bytes = setup.to_bytes();
        backend.post_setup(bytes.data());
        backend.poll();
    }

    void set_configuration() {
        post_setup(SetupPacket{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        });
        // SET_CONFIGURATION 的状态阶段也会产生一笔 EP0 xfer；数据面测试只关心
        // 后续端点传输
        ops.xfers.clear();
    }
};

} // namespace

namespace {

class DeferredControlHandler final : public VirtualInterfaceHandler {
public:
    explicit DeferredControlHandler(UsbInterface &interface) : VirtualInterfaceHandler(interface) {
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t> in_buffer) override {
        if (setup.request != 0x44) {
            return ControlResult::stall();
        }
        if (!ready_) {
            return ControlResult::deferred();
        }
        ready_ = false;
        if (in_buffer.empty()) {
            return ControlResult::stall();
        }
        in_buffer[0] = 0x7E;
        return ControlResult::data_in(1);
    }

    void provide() {
        ready_ = true;
        notify_control_ready();
    }

private:
    bool ready_ = false;
};

struct DeferredDcdFixture {
    UsbDevice device = *UsbDevice::make(
            "1-1", 0x1234, 0x5678,
            {UsbInterface{.interface_class = 0xFF,
                          .interface_subclass = 0,
                          .interface_protocol = 0,
                          .interface_number = 0,
                          .endpoints = {{
                                  UsbEndpoint{.address = 0x81,
                                              .attributes = static_cast<std::uint8_t>(
                                                      EndpointAttributes::Bulk),
                                              .max_packet_size = 64,
                                              .interval = 0},
                          }}}});
    DeferredControlHandler handler{device.interfaces[0]};
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers{test_support::non_owning(handler)};
    DeviceHandler core{device};
    MockDcd ops;
    DcdBackend backend{core, ops};

    DeferredDcdFixture() {
        core.bind_interface(0, handlers[0]);
        EXPECT_FALSE(core.setup_interface_handlers());
        error_code ec;
        backend.start(ec);
        EXPECT_FALSE(ec);
    }

    ~DeferredDcdFixture() {
        backend.stop();
    }
};

} // namespace

TEST(DcdBackend, DeferredControlNaksThenSendsDataAfterReady) {
    DeferredDcdFixture f;
    const SetupPacket setup{
            .request_type = 0xC1,
            .request = 0x44,
            .value = 0,
            .index = 0,
            .length = 8,
    };
    const auto bytes = setup.to_bytes();
    f.backend.post_setup(bytes.data());
    f.backend.poll();
    // Deferred：EP0 不排任何缓冲，主机看到 NAK
    EXPECT_TRUE(f.ops.xfers.empty());

    f.handler.provide();
    f.backend.poll();
    ASSERT_EQ(f.ops.xfers.size(), 1u);
    EXPECT_EQ(f.ops.xfers[0].address, 0x80);
    EXPECT_EQ(f.ops.xfers[0].length, 1u);
    EXPECT_EQ(f.ops.xfers[0].data[0], 0x7E);

    f.backend.post_xfer_complete(0x80, 1, 0);
    f.backend.poll();
    ASSERT_EQ(f.ops.xfers.size(), 2u);
    EXPECT_EQ(f.ops.xfers[1].address, 0x00);
    EXPECT_EQ(f.ops.xfers[1].kind, XferKind::Status);
}

TEST(DcdBackend, SetConfigurationOpensInEndpointAndNaksUntilData) {
    DcdFixture f;
    f.set_configuration();
    EXPECT_EQ(f.ops.opened, (std::vector<std::uint8_t>{0x81}));
    // 键盘没有数据：端点不挂缓冲，硬件 NAK
    EXPECT_TRUE(f.ops.xfers.empty());

    f.keyboard.press_key(0x04);
    f.backend.poll();
    ASSERT_EQ(f.ops.xfers.size(), 1u);
    EXPECT_EQ(f.ops.xfers[0].address, 0x81);
    EXPECT_EQ(f.ops.xfers[0].length, 9u);
    EXPECT_EQ(f.ops.xfers[0].data[3], 0x04);

    // 完成一帧后没有新数据，再次 NAK
    f.backend.post_xfer_complete(0x81, 9, 0);
    f.backend.poll();
    EXPECT_EQ(f.ops.xfers.size(), 1u);
}

TEST(DcdBackend, ControlGetDescriptorDataAndStatus) {
    DcdFixture f;
    f.set_configuration();

    f.post_setup(SetupPacket{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::Device) << 8),
            .index = 0,
            .length = 64,
    });
    ASSERT_EQ(f.ops.xfers.size(), 1u);
    EXPECT_EQ(f.ops.xfers[0].address, 0x80);
    EXPECT_EQ(f.ops.xfers[0].length, 18u);
    EXPECT_EQ(f.ops.xfers[0].data[1], static_cast<std::uint8_t>(DescriptorType::Device));

    f.backend.post_xfer_complete(0x80, 18, 0);
    f.backend.poll();
    ASSERT_EQ(f.ops.xfers.size(), 2u);
    EXPECT_EQ(f.ops.xfers[1].address, 0x00);
    EXPECT_EQ(f.ops.xfers[1].kind, XferKind::Status);
}

TEST(DcdBackend, ControlOutLedReportReachesKeyboard) {
    DcdFixture f;
    f.set_configuration();

    f.post_setup(SetupPacket{
            .request_type = 0x21, // Class | Interface | OUT
            .request = 0x09,      // SET_REPORT
            .value = 0x0201,      // Output report, report id 1
            .index = 0,
            .length = 2,
    });
    ASSERT_EQ(f.ops.xfers.size(), 1u);
    EXPECT_EQ(f.ops.xfers[0].address, 0x00);
    auto pending = f.ops.pending_outs.find(0x00);
    ASSERT_NE(pending, f.ops.pending_outs.end());
    const std::array<std::uint8_t, 2> led{1, KeyboardLED::CapsLock};
    std::memcpy(pending->second.buffer, led.data(), led.size());
    f.ops.pending_outs.erase(pending);
    f.backend.post_xfer_complete(0x00, static_cast<std::uint16_t>(led.size()), 0);
    f.backend.poll();

    EXPECT_EQ(f.keyboard.get_led_status(), KeyboardLED::CapsLock);
    ASSERT_EQ(f.ops.xfers.size(), 2u);
    EXPECT_EQ(f.ops.xfers[1].address, 0x80);
    EXPECT_EQ(f.ops.xfers[1].kind, XferKind::Status);
}

TEST(DcdBackend, HaltStopsArmingUntilCleared) {
    DcdFixture f;
    f.set_configuration();

    f.post_setup(SetupPacket{
            .request_type = 0x02, // Standard | Endpoint
            .request = static_cast<std::uint8_t>(StandardRequest::SetFeature),
            .value = SetupPacket::USB_ENDPOINT_HALT,
            .index = 0x81,
            .length = 0,
    });
    EXPECT_TRUE(f.core.is_endpoint_halted(0x81));
    f.ops.xfers.clear();

    f.keyboard.press_key(0x04);
    f.backend.poll();
    EXPECT_TRUE(f.ops.xfers.empty());

    f.post_setup(SetupPacket{
            .request_type = 0x02,
            .request = static_cast<std::uint8_t>(StandardRequest::ClearFeature),
            .value = SetupPacket::USB_ENDPOINT_HALT,
            .index = 0x81,
            .length = 0,
    });
    EXPECT_FALSE(f.core.is_endpoint_halted(0x81));
    // CLEAR_FEATURE 之后被 halt 挡住的那笔报告会立即重新挂上
    const auto in_xfer = std::find_if(f.ops.xfers.begin(), f.ops.xfers.end(), [](const MockDcd::Xfer &xfer) {
        return xfer.address == 0x81;
    });
    ASSERT_NE(in_xfer, f.ops.xfers.end());
    f.backend.post_xfer_complete(0x81, in_xfer->length, 0);
    f.backend.poll();
    f.ops.xfers.clear();

    f.keyboard.press_key(0x05);
    f.backend.poll();
    EXPECT_EQ(f.ops.xfers.size(), 1u);
}

TEST(DcdBackend, BusResetClosesEndpoints) {
    DcdFixture f;
    f.set_configuration();
    f.backend.post_bus_reset(UsbSpeed::Full);
    f.backend.poll();
    EXPECT_EQ(f.core.configuration(), 0);
    EXPECT_TRUE(f.core.active_endpoints().empty());
    EXPECT_EQ(f.ops.close_all_calls, 1);
}

// ==================== 生命周期与停止条件 ====================

TEST(DcdBackend, StartAndStopLifecycle) {
    DcdFixture f;
    EXPECT_TRUE(f.backend.is_started());
    EXPECT_TRUE(f.ops.init_called);
    EXPECT_TRUE(f.ops.connected);
    EXPECT_FALSE(f.backend.stop_requested());

    f.backend.stop();
    EXPECT_FALSE(f.backend.is_started());
    EXPECT_GE(f.ops.deinit_calls, 1);
    EXPECT_FALSE(f.ops.connected);

    // stop 可重复调用
    f.backend.stop();
    EXPECT_FALSE(f.backend.is_started());
}

TEST(DcdBackend, StartTwiceIsIdempotent) {
    DcdFixture f;
    error_code ec;
    f.backend.start(ec);
    EXPECT_FALSE(ec);
    EXPECT_TRUE(f.backend.is_started());
    EXPECT_EQ(f.ops.connect_calls, 1);
}

TEST(DcdBackend, StartWithoutHandlerFails) {
    UsbDevice device = *UsbDevice::make("1-1", 0x1234, 0x5678,
                                        {KeyboardHandler::make_interface(0x81)});
    DeviceHandler core(device); // 接口未绑定 handler
    EXPECT_FALSE(core.valid());
    MockDcd ops;
    DcdBackend backend(core, ops);
    error_code ec;
    backend.start(ec);
    EXPECT_TRUE(ec);
    EXPECT_FALSE(backend.is_started());
    EXPECT_FALSE(ops.init_called);
}

TEST(DcdBackend, InitFailureFailsStart) {
    UsbDevice device = *UsbDevice::make("1-1", 0x1234, 0x5678,
                                        {KeyboardHandler::make_interface(0x81)});
    KeyboardHandler keyboard(device.interfaces[0]);
    DeviceHandler core(device);
    core.bind_interface(0, test_support::non_owning(keyboard));
    ASSERT_FALSE(core.setup_interface_handlers());

    MockDcd ops;
    ops.init_ok = false;
    DcdBackend backend(core, ops);
    error_code ec;
    backend.start(ec);
    EXPECT_TRUE(ec);
    EXPECT_FALSE(backend.is_started());
    EXPECT_TRUE(ops.init_called); // 已经尝试过初始化
}

TEST(DcdBackend, UnplugClosesEndpointsAndRequestsStop) {
    DcdFixture f;
    f.set_configuration();
    f.backend.post_unplug();
    f.backend.poll();

    EXPECT_EQ(f.core.configuration(), 0);
    EXPECT_TRUE(f.core.active_endpoints().empty());
    EXPECT_TRUE(f.backend.stop_requested());
}

namespace {

/// 每次 IN 都返回整包并要求 ZLP 的处理器
class ZeroPacketHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    InResult on_in(std::uint8_t, std::span<std::uint8_t> buffer) override {
        const auto length = std::min<std::size_t>(buffer.size(), 16);
        std::fill_n(buffer.begin(), length, std::uint8_t{0xA5});
        return InResult::data(length, true);
    }

    void kick() {
        notify_in_ready(0x81);
    }
};

} // namespace

TEST(DcdBackend, InMultipleOfPacketSizeSendsZlp) {
    UsbDevice device = *UsbDevice::make(
            "1-1", 0x1234, 0x5678,
            {UsbInterface{.interface_class = 0xFF,
                          .interface_number = 0,
                          .endpoints = {{
                                  UsbEndpoint{.address = 0x81,
                                              .attributes = static_cast<std::uint8_t>(
                                                      EndpointAttributes::Bulk),
                                              .max_packet_size = 16,
                                              .interval = 0},
                          }}}});
    ZeroPacketHandler handler(device.interfaces[0]);
    DeviceHandler core(device);
    core.bind_interface(0, test_support::non_owning(handler));
    ASSERT_FALSE(core.setup_interface_handlers());
    MockDcd ops;
    DcdBackend backend(core, ops);
    error_code ec;
    backend.start(ec);
    ASSERT_FALSE(ec);

    const SetupPacket set_config{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    backend.post_setup(set_config.to_bytes().data());
    backend.poll();

    // 端点启用时已经按当前报告挂了一笔整包 IN
    const auto in_xfer = std::find_if(ops.xfers.begin(), ops.xfers.end(), [](const MockDcd::Xfer &xfer) {
        return xfer.address == 0x81;
    });
    ASSERT_NE(in_xfer, ops.xfers.end());
    EXPECT_EQ(in_xfer->length, 16u);
    EXPECT_EQ(in_xfer->kind, XferKind::Data);

    // 整包数据完成后必须再发一笔 ZLP
    backend.post_xfer_complete(0x81, 16, 0);
    backend.poll();
    ASSERT_FALSE(ops.xfers.empty());
    EXPECT_EQ(ops.xfers.back().kind, XferKind::Zlp);
    EXPECT_EQ(ops.xfers.back().length, 0u);

    backend.stop();
}
