// 绝对坐标鼠标：屏幕坐标/原始坐标映射与中断 IN 报告。

#include <gtest/gtest.h>

#include <cstdint>

#include "test_utils.h"
#include "usbipdcpp/Interface.h"
#include "usbipdcpp/virtual_device/devices/AbsoluteMouseHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::test;

namespace {
constexpr std::uint8_t IN_EP = 0x81;
}

TEST(TestAbsoluteMouseHandler, InterfaceAndReportDescriptor) {
    auto intf = AbsoluteMouseHandler::make_interface(IN_EP);
    ASSERT_EQ(intf.endpoints.size(), 1u);
    ASSERT_EQ(intf.endpoints[0].size(), 1u);
    EXPECT_EQ(intf.endpoints[0][0].address, IN_EP);
    EXPECT_EQ(intf.endpoints[0][0].attributes & 0x03, 0x03); // Interrupt

    AbsoluteMouseHandler handler{intf};
    EXPECT_FALSE(handler.get_report_descriptor().empty());
    EXPECT_EQ(handler.get_report_descriptor().size(), handler.get_report_descriptor_size());
}

TEST(TestAbsoluteMouseHandler, ScreenBoundsAndPositionReport) {
    auto intf = AbsoluteMouseHandler::make_interface(IN_EP);
    AbsoluteMouseHandler handler{intf};

    handler.set_screen_size(1920, 1080);
    EXPECT_EQ(handler.get_screen_width(), 1920);
    EXPECT_EQ(handler.get_screen_height(), 1080);

    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    // 原始坐标不经过屏幕缩放，报告里的 X/Y 应逐字节对应
    handler.set_position_raw(0x1234, 0x2345);
    GenericTransferOperator op;
    handler.handle_interrupt_transfer(1, intf.endpoints[0][0], 0, 6,
                                      make_transfer(op, UsbIpDirection::In, 6), ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(wait_for_submits(stub));
    auto report = ret_submit_data(stub.submits[0]);
    ASSERT_EQ(report.size(), 6u);
    EXPECT_EQ(report[0], 0u); // 无按键
    EXPECT_EQ(report[1] | (report[2] << 8), 0x1234);
    EXPECT_EQ(report[3] | (report[4] << 8), 0x2345);

    handler.on_disconnection(ec);
}
