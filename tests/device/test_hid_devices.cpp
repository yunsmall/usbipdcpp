// HID 指针/手柄/触摸设备测试。

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/AbsoluteMouseHandler.h"
#include "usbipdcpp/device/devices/DigitizerHandler.h"
#include "usbipdcpp/device/devices/GamepadHandler.h"
#include "usbipdcpp/device/devices/RelativeMouseHandler.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

struct CoreRuntime {
    UsbDevice device;
    DeviceHandler core;

    CoreRuntime(VirtualInterfaceHandler &handler, UsbInterface intf) :
        device(*UsbDevice::make("1-1", 0x1234, 0x5678, {std::move(intf)})), core(device) {
        core.bind_interface(0, test_support::non_owning(handler));
        EXPECT_FALSE(core.setup_interface_handlers());
        SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }
};

std::size_t read_report(DeviceHandler &core, std::uint8_t ep, std::span<std::uint8_t> buffer) {
    const auto result = core.read_in(ep, buffer);
    return result.status == InStatus::Data ? result.length : 0;
}

std::vector<std::uint8_t> get_hid_descriptor(CoreRuntime &runtime, std::uint8_t type) {
    std::array<std::uint8_t, 256> buffer{};
    const SetupPacket setup{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(type << 8),
            .index = 0,
            .length = buffer.size(),
    };
    const auto result = runtime.core.control(setup, {}, buffer);
    if (result.action != ControlAction::DataIn) {
        return {};
    }
    return {buffer.begin(), buffer.begin() + result.length};
}

/// 取走队列里的所有报告，返回最后一条的长度和内容（验证最终状态）
std::size_t read_last_report(DeviceHandler &core, std::uint8_t ep, std::span<std::uint8_t> buffer) {
    std::size_t last = 0;
    while (true) {
        const auto result = core.read_in(ep, buffer);
        if (result.status != InStatus::Data) {
            return last;
        }
        last = result.length;
    }
}

} // namespace

TEST(HidDevices, RelativeMouseReportAndReset) {
    auto intf = RelativeMouseHandler::make_interface();
    RelativeMouseHandler mouse(intf);
    CoreRuntime runtime(mouse, intf);

    // 每次状态变化生成一份报告快照；相对增量在生成快照时清零
    mouse.move(3, -2);
    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[1], 3);
    EXPECT_EQ(buffer[2], 0);
    EXPECT_EQ(buffer[3], 0xFE); // -2 low byte
    EXPECT_EQ(buffer[4], 0xFF);

    mouse.set_left_button(true);
    mouse.set_wheel(1);
    ASSERT_EQ(read_last_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[0] & 0x01, 0x01);
    EXPECT_EQ(buffer[1], 0);
    EXPECT_EQ(buffer[3], 0);
    EXPECT_EQ(buffer[5], 1);

    mouse.set_left_button(false);
    ASSERT_EQ(read_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[0] & 0x01, 0);
}

TEST(HidDevices, AbsoluteMouseScreenMapping) {
    auto intf = AbsoluteMouseHandler::make_interface();
    AbsoluteMouseHandler mouse(intf, 100, 100);
    CoreRuntime runtime(mouse, intf);

    mouse.set_screen_bounds(0, 0, 100, 100);
    mouse.set_position(50, 50);
    mouse.set_middle_button(true);

    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_last_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[0] & 0x04, 0x04);
    const auto x = static_cast<std::uint16_t>(buffer[1] | (buffer[2] << 8));
    const auto y = static_cast<std::uint16_t>(buffer[3] | (buffer[4] << 8));
    EXPECT_NEAR(x, AbsoluteMouseHandler::HID_MAX / 2, 2);
    EXPECT_NEAR(y, AbsoluteMouseHandler::HID_MAX / 2, 2);
}

TEST(HidDevices, GamepadButtonsHatAxesAndRumble) {
    auto intf = GamepadHandler::make_interface();
    GamepadHandler gamepad(intf);
    CoreRuntime runtime(gamepad, intf);

    gamepad.set_button(3, true);
    gamepad.set_hat(GamepadHandler::HatDirection::East);
    gamepad.set_axis(0, 1000);
    gamepad.set_axis(3, -1000);

    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_last_report(runtime.core, 0x81, buffer), GamepadHandler::REPORT_SIZE);
    EXPECT_EQ(buffer[0] & 0x08, 0x08);
    EXPECT_EQ(buffer[2], static_cast<std::uint8_t>(GamepadHandler::HatDirection::East));
    EXPECT_EQ(static_cast<std::int16_t>(buffer[3] | (buffer[4] << 8)), 1000);
    EXPECT_EQ(static_cast<std::int16_t>(buffer[9] | (buffer[10] << 8)), -1000);

    const std::array<std::uint8_t, 2> rumble{200, 100};
    SetupPacket set_report{
            .request_type = 0x21,
            .request = 0x09,
            .value = 0x0200,
            .index = 0,
            .length = 2,
    };
    EXPECT_EQ(runtime.core.control(set_report, rumble, {}).action, ControlAction::Handled);
    EXPECT_EQ(gamepad.get_rumble_left(), 200);
    EXPECT_EQ(gamepad.get_rumble_right(), 100);
}

TEST(HidDevices, GamepadInterruptOutRumble) {
    auto intf = GamepadHandler::make_interface(0x81, 0x01);
    GamepadHandler gamepad(intf);
    CoreRuntime runtime(gamepad, intf);

    ASSERT_TRUE(runtime.core.can_receive(0x01, 0));
    const std::array<std::uint8_t, 2> rumble{10, 20};
    runtime.core.write_out(0x01, rumble);
    EXPECT_EQ(gamepad.get_rumble_left(), 10);
    EXPECT_EQ(gamepad.get_rumble_right(), 20);
}

TEST(HidDevices, InterfacesExposeReportDescriptors) {
    auto relative_intf = RelativeMouseHandler::make_interface();
    RelativeMouseHandler relative(relative_intf);
    auto absolute_intf = AbsoluteMouseHandler::make_interface();
    AbsoluteMouseHandler absolute(absolute_intf, 100, 100);
    auto gamepad_intf = GamepadHandler::make_interface();
    GamepadHandler gamepad(gamepad_intf);
    auto digitizer_intf = DigitizerHandler::make_interface();
    DigitizerHandler digitizer(digitizer_intf, 1000, 2000);

    for (auto *handler: {static_cast<VirtualInterfaceHandler *>(&relative),
                         static_cast<VirtualInterfaceHandler *>(&absolute),
                         static_cast<VirtualInterfaceHandler *>(&gamepad),
                         static_cast<VirtualInterfaceHandler *>(&digitizer)}) {
        EXPECT_EQ(handler->get_interface().interface_class, 0x03); // HID
        EXPECT_FALSE(handler->get_interface().endpoints.empty());
    }

    // 每个设备的 Report 描述符都能通过 GET_DESCRIPTOR(0x22) 取到
    CoreRuntime relative_runtime(relative, relative_intf);
    CoreRuntime absolute_runtime(absolute, absolute_intf);
    CoreRuntime gamepad_runtime(gamepad, gamepad_intf);
    CoreRuntime digitizer_runtime(digitizer, digitizer_intf);
    EXPECT_FALSE(get_hid_descriptor(relative_runtime, 0x22).empty());
    EXPECT_FALSE(get_hid_descriptor(absolute_runtime, 0x22).empty());
    EXPECT_FALSE(get_hid_descriptor(gamepad_runtime, 0x22).empty());
    EXPECT_FALSE(get_hid_descriptor(digitizer_runtime, 0x22).empty());
}

TEST(HidDevices, GamepadOutEndpointIsOptional) {
    const auto without_out = GamepadHandler::make_interface(0x81);
    ASSERT_EQ(without_out.endpoints[0].size(), 1u);
    EXPECT_EQ(without_out.endpoints[0][0].address, 0x81);

    const auto with_out = GamepadHandler::make_interface(0x81, 0x01);
    ASSERT_EQ(with_out.endpoints[0].size(), 2u);
    EXPECT_EQ(with_out.endpoints[0][0].address, 0x81);
    EXPECT_EQ(with_out.endpoints[0][1].address, 0x01);
}

TEST(HidDevices, RelativeMouseConnectionKeepsButtonsButDropsPendingMotion) {
    auto intf = RelativeMouseHandler::make_interface();
    RelativeMouseHandler mouse(intf);
    CoreRuntime runtime(mouse, intf);

    mouse.set_left_button(true);
    mouse.move(10, -5);
    mouse.on_connection();

    // 位移是增量，断连期间累计的不能补发；按钮是设备状态，保留
    EXPECT_TRUE(mouse.get_button_state().left);
    EXPECT_TRUE(mouse.get_relative_data_state().all_zeros());

    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[0] & 0x01, 0x01);
    EXPECT_EQ(buffer[1], 0);
    EXPECT_EQ(buffer[3], 0);
}

TEST(HidDevices, GamepadConnectionKeepsInputState) {
    auto intf = GamepadHandler::make_interface();
    GamepadHandler gamepad(intf);
    CoreRuntime runtime(gamepad, intf);

    gamepad.set_button(2, true);
    gamepad.set_axis(0, 0x1234);
    gamepad.on_connection();

    EXPECT_TRUE(gamepad.get_button(2));
    EXPECT_EQ(gamepad.get_axis(0), 0x1234);

    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_report(runtime.core, 0x81, buffer), GamepadHandler::REPORT_SIZE);
    EXPECT_EQ(buffer[0] & 0x04, 0x04);
    EXPECT_EQ(buffer[3] | (buffer[4] << 8), 0x1234);
}

TEST(HidDevices, DigitizerConnectionKeepsTouchState) {
    auto intf = DigitizerHandler::make_interface();
    DigitizerHandler digitizer(intf, 1000, 2000);
    CoreRuntime runtime(digitizer, intf);

    digitizer.touch(123, 456, 200);
    digitizer.on_connection();

    EXPECT_TRUE(digitizer.is_touching());
    EXPECT_EQ(digitizer.get_position(), (std::pair<std::uint16_t, std::uint16_t>{123, 456}));

    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[0], 0x03);
    EXPECT_EQ(buffer[1] | (buffer[2] << 8), 123);
    EXPECT_EQ(buffer[3] | (buffer[4] << 8), 456);
    EXPECT_EQ(buffer[5], 200);
}

TEST(HidDevices, DigitizerTouchAndRelease) {
    auto intf = DigitizerHandler::make_interface();
    DigitizerHandler digitizer(intf, 1000, 2000);
    CoreRuntime runtime(digitizer, intf);

    digitizer.touch(100, 200, 128);
    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[0], 0x03);
    EXPECT_EQ(static_cast<std::uint16_t>(buffer[1] | (buffer[2] << 8)), 100);
    EXPECT_EQ(static_cast<std::uint16_t>(buffer[3] | (buffer[4] << 8)), 200);
    EXPECT_EQ(buffer[5], 128);

    digitizer.release();
    ASSERT_EQ(read_report(runtime.core, 0x81, buffer), 6u);
    EXPECT_EQ(buffer[0], 0);
    EXPECT_EQ(buffer[5], 0);
}

TEST(HidDevices, GamepadReportDescriptorDeclaresTwoByteOutput) {
    // HID 1.11 §6.2.2：Report 描述符必须声明两字节马达 Output 报告
    auto intf = GamepadHandler::make_interface(0x81, 0x01);
    GamepadHandler gamepad(intf);
    CoreRuntime runtime(gamepad, intf);
    const auto desc = get_hid_descriptor(runtime, 0x22);
    const std::vector<std::uint8_t> output_item{
            0x06, 0x00, 0xFF, // Usage Page (Vendor Defined)
            0x09, 0x01,       // Usage (左马达)
            0x09, 0x02,       // Usage (右马达)
            0x15, 0x00,       // Logical Min 0
            0x26, 0xFF, 0x00, // Logical Max 255
            0x75, 0x08,       // Report Size 8
            0x95, 0x02,       // Report Count 2
            0x91, 0x02,       // Output
    };
    EXPECT_NE(std::search(desc.begin(), desc.end(), output_item.begin(), output_item.end()), desc.end());
}

TEST(HidDevices, GamepadControlSetReportFallbackSharesState) {
    // 无中断 OUT 端点时，主机只能走控制 SET_REPORT 下发震动；两种路径共用状态
    auto intf = GamepadHandler::make_interface(0x81);
    GamepadHandler gamepad(intf);
    CoreRuntime runtime(gamepad, intf);

    const std::array<std::uint8_t, 2> rumble{0x11, 0x22};
    SetupPacket set_report{
            .request_type = 0x21,
            .request = 0x09,
            .value = 0x0200, // Output, Report ID 0
            .index = 0,
            .length = 2,
    };
    ASSERT_EQ(runtime.core.control(set_report, rumble, {}).action, ControlAction::Handled);
    EXPECT_EQ(gamepad.get_rumble_left(), 0x11);
    EXPECT_EQ(gamepad.get_rumble_right(), 0x22);

    SetupPacket get_report{
            .request_type = 0xA1,
            .request = 0x01,
            .value = 0x0200,
            .index = 0,
            .length = 2,
    };
    std::array<std::uint8_t, 2> state{};
    const auto result = runtime.core.control(get_report, {}, state);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 2u);
    EXPECT_EQ(state[0], 0x11);
    EXPECT_EQ(state[1], 0x22);

    // 单字节报告按两个马达同值处理
    const std::array<std::uint8_t, 1> single{0x33};
    ASSERT_EQ(runtime.core.control(set_report, single, {}).action, ControlAction::Handled);
    EXPECT_EQ(gamepad.get_rumble_left(), 0x33);
    EXPECT_EQ(gamepad.get_rumble_right(), 0x33);
}

TEST(HidDevices, GamepadGetReportInputReturnsCurrentState) {
    auto intf = GamepadHandler::make_interface(0x81);
    GamepadHandler gamepad(intf);
    CoreRuntime runtime(gamepad, intf);

    gamepad.set_button(2, true);
    gamepad.set_axis(0, 0x1234);

    SetupPacket get_report{
            .request_type = 0xA1,
            .request = 0x01,
            .value = 0x0100, // Input, Report ID 0
            .index = 0,
            .length = static_cast<std::uint16_t>(GamepadHandler::REPORT_SIZE),
    };
    std::array<std::uint8_t, GamepadHandler::REPORT_SIZE> report{};
    const auto result = runtime.core.control(get_report, {}, report);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, GamepadHandler::REPORT_SIZE);
    EXPECT_EQ(report[0] & 0x04, 0x04);
    EXPECT_EQ(static_cast<std::int16_t>(report[3] | (report[4] << 8)), 0x1234);
}
