#include "libevdev_mouse.h"

#include <algorithm>

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

const std::array<std::uint8_t, 62> LibevdevMouseInterfaceHandler::report_descriptor_ = {
        // HID 报告描述符 - 5 按钮鼠标带滚轮
        0x05, 0x01, // Usage Page (Generic Desktop)
        0x09, 0x02, // Usage (Mouse)
        0xA1, 0x01, // Collection (Application)
        0x09, 0x01, //   Usage (Pointer)
        0xA1, 0x00, //   Collection (Physical)
        0x05, 0x09, //   Usage Page (Button)
        0x19, 0x01, //   Usage Minimum (Button 1)
        0x29, 0x05, //   Usage Maximum (Button 5)
        0x15, 0x00, //   Logical Minimum (0)
        0x25, 0x01, //   Logical Maximum (1)
        0x95, 0x05, //   Report Count (5)
        0x75, 0x01, //   Report Size (1)
        0x81, 0x02, //   Input (Data,Var,Abs)
        0x95, 0x01, //   Report Count (1)
        0x75, 0x03, //   Report Size (3)
        0x81, 0x03, //   Input (Const,Var,Abs)
        0x05, 0x01, //   Usage Page (Generic Desktop)
        0x09, 0x30, //   Usage (X)
        0x09, 0x31, //   Usage (Y)
        0x15, 0x81, //   Logical Minimum (-127)
        0x25, 0x7F, //   Logical Maximum (127)
        0x75, 0x08, //   Report Size (8)
        0x95, 0x02, //   Report Count (2)
        0x81, 0x06, //   Input (Data,Var,Rel)
        0x09, 0x38, //   Usage (Wheel)
        0x15, 0x81, //   Logical Minimum (-127)
        0x25, 0x7F, //   Logical Maximum (127)
        0x75, 0x08, //   Report Size (8)
        0x95, 0x01, //   Report Count (1)
        0x81, 0x06, //   Input (Data,Var,Rel)
        0xC0, //         End Collection (Physical)
        0xC0, //       End Collection (Application)
};

LibevdevMouseInterfaceHandler::LibevdevMouseInterfaceHandler(UsbInterface &interface) :
    HidVirtualInterfaceHandler(interface, report_descriptor_) {
}

UsbInterface LibevdevMouseInterfaceHandler::make_interface(std::uint8_t in_ep) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                .max_packet_size = 8,
                                .interval = 10},
            }},
    };
}

std::size_t LibevdevMouseInterfaceHandler::fill_report(std::span<std::uint8_t> buffer) {
    std::array<std::uint8_t, 4> report{};
    report[0] = static_cast<std::uint8_t>(
            (current_state.left_pressed ? 0x01 : 0x00) |
            (current_state.right_pressed ? 0x02 : 0x00) |
            (current_state.middle_pressed ? 0x04 : 0x00) |
            (current_state.side_pressed ? 0x08 : 0x00) |
            (current_state.extra_pressed ? 0x10 : 0x00));
    report[1] = static_cast<std::uint8_t>(current_state.move_horizontal);
    report[2] = static_cast<std::uint8_t>(current_state.move_vertical);
    report[3] = static_cast<std::uint8_t>(current_state.wheel_vertical);

    const auto length = std::min(buffer.size(), report.size());
    std::copy_n(report.begin(), length, buffer.begin());

    // 相对位移/滚轮发出后归零，按钮状态保持
    current_state.move_horizontal = 0;
    current_state.move_vertical = 0;
    current_state.wheel_vertical = 0;
    return length;
}
