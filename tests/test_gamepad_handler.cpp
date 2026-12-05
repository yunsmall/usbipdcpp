// HID 游戏手柄的中断 OUT 输出报告：震动/力反馈手柄用中断 OUT 下发马达强度，
// 控制 SET_REPORT 仍作为没有 OUT 端点时的回退路径。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>

#include "test_utils.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/device/HidConstants.h"
#include "usbipdcpp/device/devices/GamepadHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

constexpr std::uint8_t IN_EP = 0x81;
constexpr std::uint8_t OUT_EP = 0x01;

} // namespace

TEST(TestGamepadHandler, OutEndpointIsOptional) {
    // 常见无输出报告的手柄保持单中断 IN 端点；需要震动输出时才加 OUT。
    auto with_out = GamepadHandler::make_interface(IN_EP, OUT_EP);
    ASSERT_EQ(with_out.endpoints.size(), 1u);
    ASSERT_EQ(with_out.endpoints[0].size(), 2u);
    EXPECT_EQ(with_out.endpoints[0][0].address, IN_EP);
    EXPECT_EQ(with_out.endpoints[0][1].address, OUT_EP);
    EXPECT_EQ(with_out.endpoints[0][1].attributes & 0x03, 0x03); // Interrupt

    auto without_out = GamepadHandler::make_interface(IN_EP);
    ASSERT_EQ(without_out.endpoints[0].size(), 1u);
}

TEST(TestGamepadHandler, ReportDescriptorDeclaresTwoByteOutputReport) {
    UsbInterface intf = GamepadHandler::make_interface(IN_EP, OUT_EP);
    GamepadHandler handler{intf};
    auto desc = handler.get_report_descriptor();

    // Vendor page 0xFF00，两个 8 位字段，Output (Data,Var,Abs)
    constexpr std::array<std::uint8_t, 18> output_item{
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

TEST(TestGamepadHandler, InterruptOutUpdatesRumbleState) {
    UsbInterface intf = GamepadHandler::make_interface(IN_EP, OUT_EP);
    GamepadHandler handler{intf};
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    GenericTransferOperator op;
    handler.handle_interrupt_transfer(
            1, intf.endpoints[0][1], 0, 2,
            make_transfer(op, UsbIpDirection::Out, 2, {}, {0x40, 0x80}), ec);
    ASSERT_FALSE(ec);
    ASSERT_EQ(stub.submits.size(), 1u);
    EXPECT_EQ(stub.submits[0].status, 0u);
    EXPECT_EQ(stub.submits[0].actual_length, 2u);
    EXPECT_EQ(handler.get_rumble_left(), 0x40);
    EXPECT_EQ(handler.get_rumble_right(), 0x80);

    handler.on_disconnection(ec);
}

TEST(TestGamepadHandler, ControlSetReportIsFallbackAndSharesState) {
    UsbInterface intf = GamepadHandler::make_interface(IN_EP); // 无 OUT 端点
    GamepadHandler handler{intf};
    std::uint32_t status = 0xFFFFFFFF;
    handler.request_set_report(static_cast<std::uint8_t>(HIDReportType::Output), 0, 2, {0x11, 0x22}, &status);
    EXPECT_EQ(status, 0u);
    EXPECT_EQ(handler.get_rumble_left(), 0x11);
    EXPECT_EQ(handler.get_rumble_right(), 0x22);

    status = 0;
    EXPECT_EQ(handler.request_get_report(static_cast<std::uint8_t>(HIDReportType::Output), 0, 2, &status),
              (data_type{0x11, 0x22}));
    EXPECT_EQ(status, 0u);

    // 单字节报告按两个马达同值处理
    handler.request_set_report(static_cast<std::uint8_t>(HIDReportType::Output), 0, 1, {0x33}, &status);
    EXPECT_EQ(handler.get_rumble_left(), 0x33);
    EXPECT_EQ(handler.get_rumble_right(), 0x33);
}

TEST(TestGamepadHandler, NewConnectionKeepsInputState) {
    UsbInterface intf = GamepadHandler::make_interface(IN_EP);
    GamepadHandler handler{intf};

    // 连接前设置的状态属于设备状态，新客户端连接不能把它清掉
    handler.set_button(2, true);
    handler.set_axis(0, 0x1234);

    // op 必须比 stub 先声明：submits 里的 RetSubmit 析构要用 op 释放
    GenericTransferOperator op;
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    EXPECT_TRUE(handler.get_button(2));
    EXPECT_EQ(handler.get_axis(0), 0x1234);

    // 连接前改过的状态与上一次发送的快照不同，发送线程应立刻上报
    handler.handle_interrupt_transfer(1, intf.endpoints[0][0], 0, GamepadHandler::REPORT_SIZE,
                                      make_transfer(op, UsbIpDirection::In, GamepadHandler::REPORT_SIZE), ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(wait_for_submits(stub));
    auto report = submit_data_locked(stub, 0);
    ASSERT_EQ(report.size(), GamepadHandler::REPORT_SIZE);
    EXPECT_EQ(report[0] & 0x04, 0x04); // 按钮 2
    EXPECT_EQ(report[3] | (report[4] << 8), 0x1234);

    handler.on_disconnection(ec);
}
