// 相对坐标鼠标：移动/按键/滚轮状态与中断 IN 报告。

#include <gtest/gtest.h>

#include <cstdint>

#include "test_utils.h"
#include "usbipdcpp/Interface.h"
#include "usbipdcpp/virtual_device/devices/RelativeMouseHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::test;

namespace {
constexpr std::uint8_t IN_EP = 0x81;
}

TEST(TestRelativeMouseHandler, InterfaceAndReportDescriptor) {
    auto intf = RelativeMouseHandler::make_interface(IN_EP);
    ASSERT_EQ(intf.endpoints.size(), 1u);
    ASSERT_EQ(intf.endpoints[0].size(), 1u);
    EXPECT_EQ(intf.endpoints[0][0].address, IN_EP);

    RelativeMouseHandler handler{intf};
    EXPECT_FALSE(handler.get_report_descriptor().empty());
    EXPECT_EQ(handler.get_report_descriptor().size(), handler.get_report_descriptor_size());
}

TEST(TestRelativeMouseHandler, MoveButtonsAndWheelReport) {
    auto intf = RelativeMouseHandler::make_interface(IN_EP);
    RelativeMouseHandler handler{intf};
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    handler.move(10, -5);
    handler.set_left_button(true);
    handler.set_wheel(1);

    GenericTransferOperator op;
    handler.handle_interrupt_transfer(1, intf.endpoints[0][0], 0, 6,
                                      make_transfer(op, UsbIpDirection::In, 6), ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(wait_for_submits(stub));
    auto report = ret_submit_data(stub.submits[0]);
    ASSERT_EQ(report.size(), 6u);
    EXPECT_EQ(report[0] & 0x01, 0x01); // 左键
    EXPECT_EQ(static_cast<std::int16_t>(report[1] | (report[2] << 8)), 10);
    EXPECT_EQ(static_cast<std::int16_t>(report[3] | (report[4] << 8)), -5);
    EXPECT_EQ(static_cast<std::int8_t>(report[5]), 1);

    // 发送后相对位移归零（不能把同一段位移重复报给主机）
    EXPECT_TRUE(handler.get_relative_data_state().all_zeros());

    handler.on_disconnection(ec);
}
