// 绝对坐标鼠标：屏幕坐标/原始坐标映射与中断 IN 报告。

#include <gtest/gtest.h>

#include <cstdint>

#include "test_utils.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/device/devices/AbsoluteMouseHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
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

    // op 必须比 stub 先声明：submits 里的 RetSubmit 析构要用 op 释放，
    // 逆序析构时 stub 先死、op 后死才不会有 use-after-scope
    GenericTransferOperator op;
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    // 原始坐标不经过屏幕缩放，报告里的 X/Y 应逐字节对应。
    // 连接建立时 handler 会先推一帧当前状态（初始坐标 0），主机可能先拿到
    // 这一帧；循环提交 IN 请求，直到收到带目标坐标的报告。
    handler.set_position_raw(0x1234, 0x2345);

    data_type report;
    bool got_position = false;
    for (std::uint32_t attempt = 0; attempt < 3 && !got_position; ++attempt) {
        const auto before = stub.submitted_count.load(std::memory_order_acquire);
        handler.handle_interrupt_transfer(attempt + 1, intf.endpoints[0][0], 0, 6,
                                          make_transfer(op, UsbIpDirection::In, 6), ec);
        ASSERT_FALSE(ec);
        ASSERT_TRUE(wait_for_submits(stub, before + 1));
        report = submit_data_locked(stub, before);
        got_position = report.size() == 6 && (report[1] | (report[2] << 8)) == 0x1234 &&
                       (report[3] | (report[4] << 8)) == 0x2345;
    }
    ASSERT_TRUE(got_position) << "未收到包含设置坐标的报告";
    EXPECT_EQ(report[0], 0u); // 无按键

    handler.on_disconnection(ec);
}
