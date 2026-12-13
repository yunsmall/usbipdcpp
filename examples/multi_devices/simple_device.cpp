#include "simple_device.h"

#include <algorithm>

using namespace usbipdcpp::device;

// HID 报告描述符：标准 3 键相对鼠标。原先只声明一个 Pointer 按钮、没有
// X/Y 字段，Linux 能枚举但 Windows 的 hidclass 会以 CM_PROB_FAILED_START
// 拒绝启动（导出设备在 Windows 不可用）
const std::array<std::uint8_t, 50> SimpleHidInterfaceHandler::report_descriptor_ = {
        0x05, 0x01, // Usage Page (Generic Desktop)
        0x09, 0x02, // Usage (Mouse)
        0xA1, 0x01, // Collection (Application)
        0x09, 0x01, //   Usage (Pointer)
        0xA1, 0x00, //   Collection (Physical)
        0x05, 0x09, //     Usage Page (Button)
        0x19, 0x01, //     Usage Minimum (1)
        0x29, 0x03, //     Usage Maximum (3)
        0x15, 0x00, //     Logical Minimum (0)
        0x25, 0x01, //     Logical Maximum (1)
        0x95, 0x03, //     Report Count (3)
        0x75, 0x01, //     Report Size (1)
        0x81, 0x02, //     Input (Data,Var,Abs) — 三个按键位
        0x95, 0x01, //     Report Count (1)
        0x75, 0x05, //     Report Size (5)
        0x81, 0x01, //     Input (Const) — 补齐一个字节
        0x05, 0x01, //     Usage Page (Generic Desktop)
        0x09, 0x30, //     Usage (X)
        0x09, 0x31, //     Usage (Y)
        0x15, 0x81, //     Logical Minimum (-127)
        0x25, 0x7F, //     Logical Maximum (127)
        0x75, 0x08, //     Report Size (8)
        0x95, 0x02, //     Report Count (2)
        0x81, 0x06, //     Input (Data,Var,Rel) — 相对位移
        0xC0, //         End Collection (Physical)
        0xC0, //       End Collection (Application)
};

SimpleHidInterfaceHandler::SimpleHidInterfaceHandler(usbipdcpp::UsbInterface &interface) :
    HidVirtualInterfaceHandler(interface, report_descriptor_) {
}

usbipdcpp::UsbInterface SimpleHidInterfaceHandler::make_interface(std::uint8_t in_ep) {
    return usbipdcpp::UsbInterface{
            .interface_class = static_cast<std::uint8_t>(usbipdcpp::ClassCode::HID),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    usbipdcpp::UsbEndpoint{
                            .address = in_ep,
                            .attributes = static_cast<std::uint8_t>(usbipdcpp::EndpointAttributes::Interrupt),
                            .max_packet_size = 8,
                            .interval = 10,
                    },
            }},
    };
}

std::size_t SimpleHidInterfaceHandler::fill_report(std::span<std::uint8_t> buffer) {
    // 固定的 3 字节报告：buttons, dx, dy
    static constexpr std::array<std::uint8_t, 3> report{};
    const auto length = std::min(buffer.size(), report.size());
    std::copy_n(report.begin(), length, buffer.begin());
    return length;
}
