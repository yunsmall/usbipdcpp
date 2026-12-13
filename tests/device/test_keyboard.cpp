// HID 键盘测试：报告格式、Boot 协议、媒体键、LED 与描述符。

#include <gtest/gtest.h>

#include <array>
#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

struct KeyboardFixture {
    UsbDevice device = make_device();
    KeyboardHandler keyboard{device.interfaces.front()};
    DeviceHandler core{device};
    std::vector<std::uint8_t> in_ready;

    static UsbDevice make_device() {
        return *UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    }

    KeyboardFixture() {
        core.bind_interface(0, test_support::non_owning(keyboard));
        EXPECT_FALSE(core.setup_interface_handlers());
        core.set_hooks(DeviceHooks{
                .context = this,
                .in_ready = [](void *context, std::uint8_t address) noexcept {
                    static_cast<KeyboardFixture *>(context)->in_ready.push_back(address);
                },
        });
        core.notify_connection(true);
        SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }

    InResult read(std::span<std::uint8_t> buffer) {
        return core.read_in(0x81, buffer);
    }

    ControlResult class_control(std::uint8_t request, std::uint16_t value, std::uint16_t index,
                                std::span<const std::uint8_t> out = {},
                                std::span<std::uint8_t> in = {}) {
        SetupPacket setup{
                .request_type = 0x21,
                .request = request,
                .value = value,
                .index = index,
                .length = static_cast<std::uint16_t>(out.empty() ? in.size() : out.size()),
        };
        return core.control(setup, out, in);
    }
};

} // namespace

TEST(KeyboardHandler, PressKeyProducesReportIdOne) {
    KeyboardFixture f;
    f.keyboard.press_key(0x04); // A
    ASSERT_EQ(f.in_ready, (std::vector<std::uint8_t>{0x81}));

    std::array<std::uint8_t, 16> buffer{};
    auto result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 9u);
    EXPECT_EQ(buffer[0], KeyboardHandler::REPORT_ID_KEYBOARD);
    EXPECT_EQ(buffer[1], 0);
    EXPECT_EQ(buffer[3], 0x04);
    EXPECT_EQ(f.read(buffer).status, InStatus::NoData);
}

TEST(KeyboardHandler, ReleaseAndModifier) {
    KeyboardFixture f;
    // 每个状态变化都会生成一份报告快照，
    // 逐次取走验证中间状态没有被吞
    f.keyboard.press_key(0x04);
    std::array<std::uint8_t, 16> buffer{};
    auto result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(buffer[3], 0x04);

    f.keyboard.press_key(0x05);
    result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(buffer[3], 0x04);
    EXPECT_EQ(buffer[4], 0x05);

    f.keyboard.set_modifier(KeyboardModifier::LeftShift);
    result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(buffer[1], KeyboardModifier::LeftShift);
    EXPECT_EQ(buffer[3], 0x04);
    EXPECT_EQ(buffer[4], 0x05);

    f.keyboard.release_key(0x04);
    result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(buffer[3], 0);
    EXPECT_NE(std::find(buffer.begin() + 3, buffer.begin() + 9, 0x05), buffer.begin() + 9);

    f.keyboard.release_all();
    result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(buffer[1], 0);
    EXPECT_EQ(buffer[3], 0);
}

TEST(KeyboardHandler, MediaKeyUsesReportIdTwo) {
    KeyboardFixture f;
    f.keyboard.press_media_key(0x00B5); // Play/Pause
    std::array<std::uint8_t, 16> buffer{};
    auto result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 3u);
    EXPECT_EQ(buffer[0], KeyboardHandler::REPORT_ID_CONSUMER);
    EXPECT_EQ(buffer[1], 0xB5);
    EXPECT_EQ(buffer[2], 0x00);
}

TEST(KeyboardHandler, BootProtocolUsesEightByteReport) {
    KeyboardFixture f;
    std::array<std::uint8_t, 1> protocol{};
    ASSERT_EQ(f.class_control(0x0B, 0x0000, 0, {}, protocol).action, ControlAction::Handled);

    f.keyboard.press_key(0x04);
    std::array<std::uint8_t, 16> buffer{};
    auto result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 8u);
    EXPECT_EQ(buffer[0], 0); // 修饰键
    EXPECT_EQ(buffer[2], 0x04);
}

TEST(KeyboardHandler, LedReportFromSetReport) {
    KeyboardFixture f;
    const std::array<std::uint8_t, 2> led{KeyboardHandler::REPORT_ID_KEYBOARD,
                                          KeyboardLED::CapsLock | KeyboardLED::NumLock};
    ASSERT_EQ(f.class_control(0x09, 0x0201, 0, led).action, ControlAction::Handled);
    EXPECT_EQ(f.keyboard.get_led_status(), KeyboardLED::CapsLock | KeyboardLED::NumLock);
}

TEST(KeyboardHandler, GetReportOutputReturnsLed) {
    KeyboardFixture f;
    const std::array<std::uint8_t, 2> led{KeyboardHandler::REPORT_ID_KEYBOARD, KeyboardLED::CapsLock};
    ASSERT_EQ(f.class_control(0x09, 0x0201, 0, led).action, ControlAction::Handled);

    // HID 1.11 §7.2.1：GET_REPORT(Output, Report ID 1) 返回当前 LED 状态
    std::array<std::uint8_t, 8> buffer{};
    const auto result = f.class_control(0x01, 0x0201, 0, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 1u);
    EXPECT_EQ(buffer[0], KeyboardLED::CapsLock);
}

TEST(KeyboardHandler, GetReportInputDoesNotConsumePendingReport) {
    KeyboardFixture f;
    f.keyboard.press_key(0x04);
    ASSERT_EQ(f.in_ready, (std::vector<std::uint8_t>{0x81}));

    // 控制 GET_REPORT 读当前状态不能清 dirty；之后中断 IN 仍要能取到报告
    std::array<std::uint8_t, 16> control_buffer{};
    const auto control = f.class_control(0x01, 0x0101, 0, {}, control_buffer);
    ASSERT_EQ(control.action, ControlAction::DataIn);
    ASSERT_GE(control.length, 9u);
    EXPECT_EQ(control_buffer[0], KeyboardHandler::REPORT_ID_KEYBOARD);
    EXPECT_EQ(control_buffer[3], 0x04);

    std::array<std::uint8_t, 16> buffer{};
    const auto result = f.read(buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 9u);
    EXPECT_EQ(buffer[3], 0x04);
}

TEST(KeyboardHandler, ClassDescriptorIsHidDescriptorOnly) {
    KeyboardFixture f;
    std::array<std::uint8_t, 255> descriptor_buffer{};
    const auto descriptor_length = f.keyboard.copy_class_specific_descriptor(descriptor_buffer);
    std::span<const std::uint8_t> descriptor(descriptor_buffer.data(), descriptor_length);
    // 配置描述符里只能放 9 字节 HID 描述符，报告描述符通过
    // GET_DESCRIPTOR(0x22) 单独获取
    ASSERT_EQ(descriptor.size(), 9u);
    EXPECT_EQ(descriptor[0], 9);
    EXPECT_EQ(descriptor[1], 0x21);
    EXPECT_EQ(descriptor[6], 0x22); // report descriptor type
    const auto report_size = static_cast<std::size_t>(descriptor[7] | (descriptor[8] << 8));
    EXPECT_GT(report_size, 0u);
}

TEST(KeyboardHandler, DescriptorExposedInConfiguration) {
    KeyboardFixture f;
    std::array<std::uint8_t, 512> buffer{};
    SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::Configuration) << 8),
            .index = 0,
            .length = static_cast<std::uint16_t>(buffer.size()),
    };
    auto result = f.core.control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    const auto total = static_cast<std::size_t>(buffer[2] | (buffer[3] << 8));
    EXPECT_EQ(result.length, total);

    // 按 bLength 逐个遍历，确认配置描述符里只有 HID 描述符（0x21），
    // 没有把报告描述符（0x22）塞进来，且端点描述符能被正确解析
    std::vector<std::uint8_t> types;
    for (std::size_t offset = 0; offset < total && buffer[offset] >= 2; offset += buffer[offset]) {
        types.push_back(buffer[offset + 1]);
    }
    EXPECT_NE(std::find(types.begin(), types.end(), 0x21), types.end());
    EXPECT_EQ(std::find(types.begin(), types.end(), 0x22), types.end());
    EXPECT_NE(std::find(types.begin(), types.end(), static_cast<std::uint8_t>(DescriptorType::Endpoint)),
              types.end());
}

TEST(KeyboardHandler, ConnectionKeepsProtocolAndIdleState) {
    KeyboardFixture f;
    // Boot 协议 + idle=32（wValue 高字节）
    ASSERT_EQ(f.class_control(0x0B, 0, 0).action, ControlAction::Handled);
    ASSERT_EQ(f.class_control(0x0A, 0x2000, 0).action, ControlAction::Handled);

    f.core.notify_connection(false);
    f.core.notify_connection(true);

    std::array<std::uint8_t, 1> buffer{};
    SetupPacket get_protocol{
            .request_type = 0xA1,
            .request = 0x03,
            .value = 0,
            .index = 0,
            .length = 1,
    };
    ASSERT_EQ(f.core.control(get_protocol, {}, buffer).action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 0); // 仍是 Boot 协议

    SetupPacket get_idle{
            .request_type = 0xA1,
            .request = 0x02,
            .value = 0,
            .index = 0,
            .length = 1,
    };
    ASSERT_EQ(f.core.control(get_idle, {}, buffer).action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 32); // idle 值跨会话保留
}

TEST(KeyboardHandler, GetReportOutputUnknownIdStalls) {
    KeyboardFixture f;
    std::array<std::uint8_t, 8> buffer{};
    SetupPacket setup{
            .request_type = 0xA1,
            .request = 0x01,
            .value = 0x0202, // Output，Report ID 2（键盘只有 ID 1）
            .index = 0,
            .length = 8,
    };
    EXPECT_EQ(f.core.control(setup, {}, buffer).action, ControlAction::Stall);
}

TEST(KeyboardHandler, WaitForClientAndDisconnect) {
    KeyboardFixture f;
    EXPECT_TRUE(f.keyboard.is_connected());
    EXPECT_TRUE(f.keyboard.wait_for_client(0));

    f.core.notify_connection(false);
    EXPECT_FALSE(f.keyboard.is_connected());
    EXPECT_FALSE(f.keyboard.wait_for_client(0));
}

TEST(KeyboardHandler, SetReportNonOutputLeavesLedUntouched) {
    KeyboardFixture f;
    // Feature 报告（wValue 高字节=3）不是 LED 输出报告，不能改 LED 状态
    const std::array<std::uint8_t, 1> payload{0x7F};
    SetupPacket setup{
            .request_type = 0x21,
            .request = 0x09,
            .value = 0x0301, // Feature，Report ID 1
            .index = 0,
            .length = 1,
    };
    EXPECT_EQ(f.core.control(setup, payload, {}).action, ControlAction::Handled);
    EXPECT_EQ(f.keyboard.get_led_status(), 0u);

    // Output 报告正常更新
    setup.value = 0x0201;
    EXPECT_EQ(f.core.control(setup, payload, {}).action, ControlAction::Handled);
    EXPECT_EQ(f.keyboard.get_led_status(), 0x7F);
}

TEST(KeyboardHandler, ReportDescriptorDeclaresLedOutput) {
    // HID 1.11 §6.2.2：Report 描述符必须声明 LED Output 报告，主机才会
    // 发 SET_REPORT 控制键盘灯
    KeyboardFixture f;
    std::array<std::uint8_t, 256> descriptor{};
    SetupPacket setup{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = 0x2200,
            .index = 0,
            .length = static_cast<std::uint16_t>(descriptor.size()),
    };
    const auto result = f.core.control(setup, {}, descriptor);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    const std::vector<std::uint8_t> desc(descriptor.begin(),
                                         descriptor.begin() + static_cast<std::ptrdiff_t>(result.length));
    const std::vector<std::uint8_t> led_output{
            0x05, 0x08, // Usage Page (LEDs)
            0x19, 0x01, // Usage Minimum (Num Lock)
            0x29, 0x05, // Usage Maximum (Kana)
            0x15, 0x00, // Logical Minimum (0)
            0x25, 0x01, // Logical Maximum (1)
            0x95, 0x05, // Report Count (5)
            0x75, 0x01, // Report Size (1)
            0x91, 0x02, // Output (Data,Var,Abs)
    };
    EXPECT_NE(std::search(desc.begin(), desc.end(), led_output.begin(), led_output.end()), desc.end());
}
