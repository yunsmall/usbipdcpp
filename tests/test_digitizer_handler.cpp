// 单点触摸屏：触摸/抬起状态与中断 IN 报告。

#include <gtest/gtest.h>

#include <cstdint>

#include "test_utils.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/device/devices/DigitizerHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {
constexpr std::uint8_t IN_EP = 0x81;
}

TEST(TestDigitizerHandler, InterfaceAndReportDescriptor) {
    auto intf = DigitizerHandler::make_interface(IN_EP);
    ASSERT_EQ(intf.endpoints.size(), 1u);
    ASSERT_EQ(intf.endpoints[0].size(), 1u);
    EXPECT_EQ(intf.endpoints[0][0].address, IN_EP);
    EXPECT_EQ(intf.endpoints[0][0].max_packet_size, DigitizerHandler::REPORT_SIZE);

    DigitizerHandler handler{intf, 1000, 2000};
    EXPECT_EQ(handler.get_x_max(), 1000);
    EXPECT_EQ(handler.get_y_max(), 2000);
    EXPECT_FALSE(handler.get_report_descriptor().empty());
    EXPECT_EQ(handler.get_report_descriptor().size(), handler.get_report_descriptor_size());
}

TEST(TestDigitizerHandler, TouchAndReleaseReports) {
    auto intf = DigitizerHandler::make_interface(IN_EP);
    DigitizerHandler handler{intf, 1000, 2000};
    // op 必须比 stub 先声明：submits 里的 RetSubmit 析构要用 op 释放，
    // 逆序析构时 stub 先死、op 后死才不会有 use-after-scope
    GenericTransferOperator op;
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    handler.touch(123, 456, 200);
    EXPECT_TRUE(handler.is_touching());
    EXPECT_EQ(handler.get_position(), (std::pair<std::uint16_t, std::uint16_t>{123, 456}));

    handler.handle_interrupt_transfer(1, intf.endpoints[0][0], 0, 6,
                                      make_transfer(op, UsbIpDirection::In, 6), ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(wait_for_submits(stub, 1));
    auto touch_report = submit_data_locked(stub, 0);
    ASSERT_EQ(touch_report.size(), 6u);
    EXPECT_EQ(touch_report[0], 0x03); // Tip Switch + In Range
    EXPECT_EQ(touch_report[1] | (touch_report[2] << 8), 123);
    EXPECT_EQ(touch_report[3] | (touch_report[4] << 8), 456);
    EXPECT_EQ(touch_report[5], 200);

    handler.release();
    EXPECT_FALSE(handler.is_touching());
    handler.handle_interrupt_transfer(2, intf.endpoints[0][0], 0, 6,
                                      make_transfer(op, UsbIpDirection::In, 6), ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(wait_for_submits(stub, 2));
    auto release_report = submit_data_locked(stub, 1);
    ASSERT_EQ(release_report.size(), 6u);
    for (auto byte: release_report) {
        EXPECT_EQ(byte, 0u);
    }

    handler.on_disconnection(ec);
}

TEST(TestDigitizerHandler, NewConnectionKeepsTouchState) {
    auto intf = DigitizerHandler::make_interface(IN_EP);
    DigitizerHandler handler{intf, 1000, 2000};

    // 触摸位置/按下状态是设备状态，新客户端连接不能清掉
    handler.touch(123, 456, 200);

    GenericTransferOperator op;
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);
    EXPECT_TRUE(handler.is_touching());
    EXPECT_EQ(handler.get_position(), (std::pair<std::uint16_t, std::uint16_t>{123, 456}));

    handler.handle_interrupt_transfer(1, intf.endpoints[0][0], 0, 6,
                                      make_transfer(op, UsbIpDirection::In, 6), ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(wait_for_submits(stub));
    auto report = submit_data_locked(stub, 0);
    ASSERT_EQ(report.size(), 6u);
    EXPECT_EQ(report[0], 0x03);
    EXPECT_EQ(report[1] | (report[2] << 8), 123);
    EXPECT_EQ(report[3] | (report[4] << 8), 456);
    EXPECT_EQ(report[5], 200);

    handler.on_disconnection(ec);
}
