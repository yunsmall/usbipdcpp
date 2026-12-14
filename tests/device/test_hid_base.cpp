// HID 基类测试：描述符、类请求、报告快照队列和标准请求路由。
//
// 用例直接走 DeviceHandler 的控制/中断端点入口。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

constexpr std::array<std::uint8_t, 5> REPORT_DESCRIPTOR{0x05, 0x01, 0x09, 0x06, 0xC0};

/// 固定的 HID 处理器：每次 fill_report 生成一条递增序号的报告
class TestHidHandler final : public HidVirtualInterfaceHandler {
public:
    explicit TestHidHandler(UsbInterface &interface) :
        HidVirtualInterfaceHandler(interface, std::span<const std::uint8_t>(REPORT_DESCRIPTOR)) {
    }

    std::size_t fill_report(std::span<std::uint8_t> buffer) override {
        ++fill_calls;
        const std::array<std::uint8_t, 2> report{
                static_cast<std::uint8_t>(fill_calls & 0xFF),
                static_cast<std::uint8_t>((fill_calls >> 8) & 0xFF),
        };
        const auto length = std::min(buffer.size(), report.size());
        std::copy_n(report.begin(), length, buffer.begin());
        return length;
    }

    void on_output_report(std::span<const std::uint8_t> data) override {
        last_output.assign(data.begin(), data.end());
    }

    void queue_report() {
        mark_dirty();
    }

    std::vector<std::uint8_t> last_output;
    int fill_calls = 0;
};

UsbInterface make_interface(std::uint8_t subclass) {
    return UsbInterface{
            .interface_class = 0x03, // HID
            .interface_subclass = subclass,
            .interface_protocol = 0x00,
            .endpoints = {{
                    UsbEndpoint{.address = 0x81,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                .max_packet_size = 16,
                                .interval = 10},
            }},
    };
}

struct Fixture {
    UsbDevice device;
    TestHidHandler handler;
    DeviceHandler core;

    explicit Fixture(std::uint8_t subclass = 0) :
        device(*UsbDevice::make("1-1", 0x1234, 0x5678, {make_interface(subclass)})),
        handler(device.interfaces.front()), core(device) {
        core.bind_interface(0, test_support::non_owning(handler));
        EXPECT_FALSE(core.setup_interface_handlers());
    }

    void configure() {
        const SetupPacket setup{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        ASSERT_EQ(core.control(setup, {}, {}).action, ControlAction::Handled);
    }

    ControlResult control(std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                          std::uint16_t index, std::span<const std::uint8_t> out = {},
                          std::span<std::uint8_t> in = {}) {
        const SetupPacket setup{
                .request_type = request_type,
                .request = request,
                .value = value,
                .index = index,
                .length = static_cast<std::uint16_t>(out.empty() ? in.size() : out.size()),
        };
        return core.control(setup, out, in);
    }

    ControlResult get_descriptor(std::uint8_t type, std::span<std::uint8_t> buffer) {
        return control(0x81, static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
                       static_cast<std::uint16_t>(type << 8), 0, {}, buffer);
    }
};

std::size_t read_report(DeviceHandler &core, std::span<std::uint8_t> buffer) {
    const auto result = core.read_in(0x81, buffer);
    return result.status == InStatus::Data ? result.length : 0;
}

} // namespace

// ==================== HID 描述符 ====================

TEST(HidHandler, GetReportDescriptor) {
    Fixture f;
    std::array<std::uint8_t, 64> buffer{};
    const auto result = f.get_descriptor(0x22, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, REPORT_DESCRIPTOR.size());
    EXPECT_EQ(buffer[0], 0x05);
    EXPECT_EQ(buffer[4], 0xC0);
}

TEST(HidHandler, GetUnsupportedDescriptorType) {
    Fixture f;
    std::array<std::uint8_t, 64> buffer{};
    EXPECT_EQ(f.get_descriptor(0x23, buffer).action, ControlAction::Stall);
}

TEST(HidHandler, ClassSpecificDescriptor) {
    Fixture f;
    std::array<std::uint8_t, 64> buffer{};
    const auto result = f.get_descriptor(0x21, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    // 9 字节 HID 描述符：bcdHID=1.11，且声明 Report 描述符长度 5
    const std::array<std::uint8_t, 9> expect{0x09, 0x21, 0x11, 0x01, 0x00,
                                             0x01, 0x22, 0x05, 0x00};
    ASSERT_EQ(result.length, expect.size());
    EXPECT_TRUE(std::equal(expect.begin(), expect.end(), buffer.begin()));
}

// ==================== HID 类请求（形式响应对齐内核 f_hid.c） ====================

TEST(HidHandler, IdleFormalResponse) {
    Fixture f;
    std::array<std::uint8_t, 1> idle{0xFF};
    auto result = f.control(0xA1, 0x02, 0, 0, {}, idle);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(idle[0], 0);

    // SET_IDLE 无条件接受，wValue 高字节是 idle 间隔（4ms 单位）
    EXPECT_EQ(f.control(0x21, 0x0A, 0x0400, 0).action, ControlAction::Handled);
    idle[0] = 0;
    ASSERT_EQ(f.control(0xA1, 0x02, 0, 0, {}, idle).action, ControlAction::DataIn);
    EXPECT_EQ(idle[0], 4);
}

TEST(HidHandler, ReportFormalResponse) {
    Fixture f;
    std::array<std::uint8_t, 8> buffer{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const auto result = f.control(0xA1, 0x01, 0x0100, 0, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 8u);
    EXPECT_TRUE(std::all_of(buffer.begin(), buffer.end(), [](std::uint8_t b) { return b == 0; }));

    // SET_REPORT 交给 on_output_report
    const std::array<std::uint8_t, 3> payload{'L', 'E', 'D'};
    EXPECT_EQ(f.control(0x21, 0x09, 0x0200, 0, payload).action, ControlAction::Handled);
    EXPECT_EQ(f.handler.last_output, (std::vector<std::uint8_t>{'L', 'E', 'D'}));
}

TEST(HidHandler, ProtocolFormalResponse) {
    // HID 1.11 §7.2.6：上电默认 Report Protocol，GET_PROTOCOL 返回 1
    Fixture f;
    std::array<std::uint8_t, 1> protocol{0xFF};
    ASSERT_EQ(f.control(0xA1, 0x03, 0, 0, {}, protocol).action, ControlAction::DataIn);
    EXPECT_EQ(protocol[0], 1);

    // 非 Boot 子类接口不实现 SET_PROTOCOL
    EXPECT_EQ(f.control(0x21, 0x0B, 0, 0).action, ControlAction::Stall);
}

TEST(HidHandler, SetProtocolOnBootInterface) {
    Fixture f(0x01); // Boot Interface Subclass
    EXPECT_EQ(f.control(0x21, 0x0B, 0, 0).action, ControlAction::Handled);
    std::array<std::uint8_t, 1> protocol{0xFF};
    ASSERT_EQ(f.control(0xA1, 0x03, 0, 0, {}, protocol).action, ControlAction::DataIn);
    EXPECT_EQ(protocol[0], 0);

    EXPECT_EQ(f.control(0x21, 0x0B, 1, 0).action, ControlAction::Handled);
    ASSERT_EQ(f.control(0xA1, 0x03, 0, 0, {}, protocol).action, ControlAction::DataIn);
    EXPECT_EQ(protocol[0], 1);

    // wValue 只允许 0/1
    EXPECT_EQ(f.control(0x21, 0x0B, 2, 0).action, ControlAction::Stall);
}

// ==================== 标准请求 ====================

TEST(HidHandler, InterfaceFeatureRequestsStall) {
    Fixture f;
    EXPECT_EQ(f.control(0x01, 0x03, 0, 0).action, ControlAction::Stall); // SET_FEATURE
    EXPECT_EQ(f.control(0x01, 0x01, 0, 0).action, ControlAction::Stall); // CLEAR_FEATURE
}

TEST(HidHandler, GetInterfaceReturnsCoreAltSetting) {
    Fixture f;
    f.configure();
    std::array<std::uint8_t, 1> alt{0xFF};
    const auto result = f.control(0x81, 0x0A, 0, 0, {}, alt);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(alt[0], 0);
}

TEST(HidHandler, SetInterfaceRejectsNonZeroAlt) {
    // HID 接口只有 alt 0；不存在的 alt 必须 Request Error
    Fixture f;
    f.configure();
    EXPECT_EQ(f.control(0x01, 0x0B, 1, 0).action, ControlAction::Stall);
    EXPECT_EQ(f.control(0x01, 0x0B, 0, 0).action, ControlAction::Handled);
}

TEST(HidHandler, UnknownClassRequestStalls) {
    Fixture f;
    std::array<std::uint8_t, 8> buffer{};
    EXPECT_EQ(f.control(0xA1, 0x7F, 0, 0, {}, buffer).action, ControlAction::Stall);
}

// ==================== 输入报告队列 ====================

TEST(HidHandler, ReportsAreQueuedAndDeliveredInOrder) {
    Fixture f;
    f.configure(); // 端点启用后才能通过 DeviceHandler 读中断 IN
    std::array<std::uint8_t, 16> buffer{};

    EXPECT_EQ(read_report(f.core, buffer), 0u); // 没有 mark 就不产生报告

    f.handler.queue_report();
    f.handler.queue_report();
    ASSERT_EQ(read_report(f.core, buffer), 2u);
    EXPECT_EQ(buffer[0], 1);
    ASSERT_EQ(read_report(f.core, buffer), 2u);
    EXPECT_EQ(buffer[0], 2);
    EXPECT_EQ(read_report(f.core, buffer), 0u);
}

TEST(HidHandler, QueueDropsOldestOverLimit) {
    Fixture f;
    f.configure();
    f.handler.set_max_pending_input_reports(3);
    for (int i = 0; i < 4; ++i) {
        f.handler.queue_report();
    }

    std::array<std::uint8_t, 16> buffer{};
    ASSERT_EQ(read_report(f.core, buffer), 2u);
    EXPECT_EQ(buffer[0], 2); // 序号 1 被挤掉
    ASSERT_EQ(read_report(f.core, buffer), 2u);
    EXPECT_EQ(buffer[0], 3);
    ASSERT_EQ(read_report(f.core, buffer), 2u);
    EXPECT_EQ(buffer[0], 4);
    EXPECT_EQ(read_report(f.core, buffer), 0u);
}

TEST(HidHandler, DisconnectionClearsPendingReports) {
    Fixture f;
    f.handler.queue_report();
    ASSERT_TRUE(f.handler.has_pending_input_reports());

    f.handler.on_disconnection();
    EXPECT_FALSE(f.handler.has_pending_input_reports());
    std::array<std::uint8_t, 16> buffer{};
    EXPECT_EQ(read_report(f.core, buffer), 0u);
}
