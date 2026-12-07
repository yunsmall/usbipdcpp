// OUT 请求长度提示的换算规则：DCD 与 raw-gadget 共用同一份实现，
// 规则只在这里测（各传输的后端测试只覆盖自己的默认长度/上限策略）。

#include <gtest/gtest.h>

#include "usbipdcpp/core/transfer/OutRequestSizing.h"

using namespace usbipdcpp;

namespace {
constexpr std::uint32_t full_limit = 0xFFFF;
constexpr std::uint32_t raw_gadget_limit = 64 * 1024;
} // namespace

TEST(OutRequestSizing, NoHintReturnsZero) {
    EXPECT_EQ(align_out_request_length(0, 64, full_limit), 0u);
    EXPECT_EQ(align_out_request_length(0, 512, full_limit), 0u);
    EXPECT_EQ(align_out_request_length(0, 1024, raw_gadget_limit), 0u);
}

TEST(OutRequestSizing, ZeroPacketSizeReturnsZero) {
    // 端点未启用时没有有效包长：不能对齐，也不能除零
    EXPECT_EQ(align_out_request_length(128, 0, full_limit), 0u);
    EXPECT_EQ(align_out_request_length(0, 0, full_limit), 0u);
}

TEST(OutRequestSizing, ZeroLimitDisablesHint) {
    EXPECT_EQ(align_out_request_length(128, 64, 0), 0u);
    EXPECT_EQ(align_out_request_length(0x20000, 512, 0), 0u);
}

TEST(OutRequestSizing, ExactMultipleIsUsedAsIs) {
    EXPECT_EQ(align_out_request_length(128, 64, full_limit), 128u);
    EXPECT_EQ(align_out_request_length(1024, 512, full_limit), 1024u);
    EXPECT_EQ(align_out_request_length(4096, 512, raw_gadget_limit), 4096u);
    EXPECT_EQ(align_out_request_length(192, 64, full_limit), 192u);
}

TEST(OutRequestSizing, RoundsDownToPacketSize) {
    // 非整包提示只预取整包部分，尾巴由主机的短包结束
    EXPECT_EQ(align_out_request_length(100, 64, full_limit), 64u);
    EXPECT_EQ(align_out_request_length(4097, 512, full_limit), 4096u);
    EXPECT_EQ(align_out_request_length(1023, 512, full_limit), 512u);
}

TEST(OutRequestSizing, HintBelowOnePacketReturnsZero) {
    EXPECT_EQ(align_out_request_length(1, 64, full_limit), 0u);
    EXPECT_EQ(align_out_request_length(63, 64, full_limit), 0u);
    EXPECT_EQ(align_out_request_length(100, 512, full_limit), 0u);
}

TEST(OutRequestSizing, CapsAtLimitThenAligns) {
    // 先截断到上限再对齐：截断本身不会产生半个包
    EXPECT_EQ(align_out_request_length(10000, 64, 4096), 4096u);
    EXPECT_EQ(align_out_request_length(2000, 64, 1000), 960u);
    EXPECT_EQ(align_out_request_length(0x20000, 512, full_limit), std::uint32_t{0xFFFF - 0x1FF});
    EXPECT_EQ(align_out_request_length(0x20000, 64, full_limit), std::uint32_t{0xFFFF - 0x3F});
    EXPECT_EQ(align_out_request_length(0x20000, 512, raw_gadget_limit), raw_gadget_limit);
}

TEST(OutRequestSizing, LimitBelowPacketReturnsZero) {
    EXPECT_EQ(align_out_request_length(128, 64, 32), 0u);
    EXPECT_EQ(align_out_request_length(64, 64, 63), 0u);
}

TEST(OutRequestSizing, OrPacketFallsBackToOnePacket) {
    EXPECT_EQ(out_request_length_or_packet(0, 64, raw_gadget_limit), 64u);
    EXPECT_EQ(out_request_length_or_packet(0, 512, raw_gadget_limit), 512u);
    // 提示不足一包 / 上限关闭时也回退一包
    EXPECT_EQ(out_request_length_or_packet(63, 64, raw_gadget_limit), 64u);
    EXPECT_EQ(out_request_length_or_packet(128, 64, 0), 64u);
}

TEST(OutRequestSizing, OrPacketUsesAlignedHint) {
    EXPECT_EQ(out_request_length_or_packet(128, 64, raw_gadget_limit), 128u);
    EXPECT_EQ(out_request_length_or_packet(1023, 512, raw_gadget_limit), 512u);
    EXPECT_EQ(out_request_length_or_packet(100, 64, raw_gadget_limit), 64u);
}

TEST(OutRequestSizing, OrPacketZeroPacketSizeReturnsHintVerbatim) {
    // 端点未启用时不会走到这里；只验证不会除零
    EXPECT_EQ(out_request_length_or_packet(0, 0, raw_gadget_limit), 0u);
    EXPECT_EQ(out_request_length_or_packet(777, 0, raw_gadget_limit), 777u);
}
