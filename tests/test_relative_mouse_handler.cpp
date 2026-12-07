// 相对坐标鼠标：移动/按键/滚轮状态与中断 IN 报告。

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <thread>

#include "test_utils.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/device/devices/RelativeMouseHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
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
    // op 必须比 stub 先声明：submits 里的 RetSubmit 析构要用 op 释放，
    // 逆序析构时 stub 先死、op 后死才不会有 use-after-scope
    GenericTransferOperator op;
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    // 先预挂多个 IN 请求。发送线程在每次状态变化时各发一帧，"move/按键/
    // 滚轮是否合并成一帧"取决于线程调度，测试不能假设合并；预挂请求让每
    // 一帧都能被收下来
    for (std::uint32_t i = 1; i <= 4; ++i) {
        handler.handle_interrupt_transfer(i, intf.endpoints[0][0], 0, 6,
                                          make_transfer(op, UsbIpDirection::In, 6), ec);
        ASSERT_FALSE(ec);
    }

    handler.move(10, -5);
    handler.set_left_button(true);
    handler.set_wheel(1);

    // 最终状态（左键 + 滚轮 1）一定会在某一帧里出现；等它出现，说明发送
    // 线程已经处理完所有状态变化
    bool final_seen = false;
    std::size_t count = 0;
    for (int attempt = 0; attempt < 500; ++attempt) {
        count = stub.submitted_count.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < count; ++i) {
            auto report = submit_data_locked(stub, i);
            ASSERT_EQ(report.size(), 6u);
            if ((report[0] & 0x01) != 0 && static_cast<std::int8_t>(report[5]) == 1) {
                final_seen = true;
                break;
            }
        }
        if (final_seen) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_TRUE(final_seen);

    // 位移（10, -5）必须出现在某一帧里：move 累积到发送前，发送后归零
    bool motion_seen = false;
    for (std::size_t i = 0; i < count; ++i) {
        auto report = submit_data_locked(stub, i);
        ASSERT_EQ(report.size(), 6u);
        if (static_cast<std::int16_t>(report[1] | (report[2] << 8)) == 10 &&
            static_cast<std::int16_t>(report[3] | (report[4] << 8)) == -5) {
            motion_seen = true;
        }
    }
    EXPECT_TRUE(motion_seen);

    // 发送后相对位移归零（不能把同一段位移重复报给主机）
    EXPECT_TRUE(handler.get_relative_data_state().all_zeros());

    handler.on_disconnection(ec);
}

TEST(TestRelativeMouseHandler, NewConnectionKeepsButtonsButDropsPendingMotion) {
    auto intf = RelativeMouseHandler::make_interface(IN_EP);
    RelativeMouseHandler handler{intf};

    // 按钮是设备状态，连接不能清；断连期间累计的位移是事件增量，
    // 不能在重连后一次性补发
    handler.set_left_button(true);
    handler.move(10, -5);

    GenericTransferOperator op;
    CaptureResponder stub;
    error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);
    EXPECT_TRUE(handler.get_button_state().left);
    EXPECT_TRUE(handler.get_relative_data_state().all_zeros());

    // 按钮与上一次发送的快照不同，发送线程应上报一帧（位移为 0）
    handler.handle_interrupt_transfer(1, intf.endpoints[0][0], 0, 6,
                                      make_transfer(op, UsbIpDirection::In, 6), ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(wait_for_submits(stub));
    auto report = submit_data_locked(stub, 0);
    ASSERT_EQ(report.size(), 6u);
    EXPECT_EQ(report[0] & 0x01, 0x01);
    EXPECT_EQ(report[1] | (report[2] << 8), 0);
    EXPECT_EQ(report[3] | (report[4] << 8), 0);

    handler.on_disconnection(ec);
}
