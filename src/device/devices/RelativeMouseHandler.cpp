#include "usbipdcpp/device/devices/RelativeMouseHandler.h"


#include <algorithm>
#include <chrono>
#include <thread>

#include "usbipdcpp/device/descriptors/RelativeMouseReportDescriptor.h"

namespace usbipdcpp::device {

RelativeMouseHandler::RelativeMouseHandler(UsbInterface &interface) :
    HidVirtualInterfaceHandler(interface, std::span<const std::uint8_t>(relative_mouse_report_descriptor,
                                                           relative_mouse_report_descriptor_size)) {
}

UsbInterface RelativeMouseHandler::make_interface(std::uint8_t in_ep) {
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
            .interface_string = L"Usbipdcpp Relative Mouse",
    };
}

void RelativeMouseHandler::on_connection() {
    {
        std::lock_guard lock(state_mutex_);
        // 相对位移是增量，断连期间累计的不能在新连接后一次性补发
        relative_data_.reset();
    }
    // 基类会按“当前报告 vs 主机上次收到的报告”决定是否补发按钮状态
    HidVirtualInterfaceHandler::on_connection();
}

void RelativeMouseHandler::move(std::int16_t dx, std::int16_t dy) {
    {
        std::lock_guard lock(state_mutex_);
        // 累加钳位到 ±32767：int16 溢出会导致方向反向；钳位范围与 HID
        // 描述符的 16 位 Logical Min/Max 一致，保证饱和而非回绕
        relative_data_.dx = static_cast<std::int16_t>(
                std::clamp(static_cast<int>(relative_data_.dx) + dx, -32767, 32767));
        relative_data_.dy = static_cast<std::int16_t>(
                std::clamp(static_cast<int>(relative_data_.dy) + dy, -32767, 32767));
    }
    mark_dirty();
}

void RelativeMouseHandler::set_wheel(std::int8_t delta) {
    {
        std::lock_guard lock(state_mutex_);
        // 同 move，累加钳位防止 int8 溢出回绕
        relative_data_.wheel = static_cast<std::int8_t>(
                std::clamp(static_cast<int>(relative_data_.wheel) + delta, -127, 127));
    }
    mark_dirty();
}

void RelativeMouseHandler::set_button(bool ButtonState::*field, bool pressed) {
    {
        std::lock_guard lock(state_mutex_);
        button_state_.*field = pressed;
    }
    mark_dirty();
}

void RelativeMouseHandler::set_left_button(bool pressed) {
    set_button(&ButtonState::left, pressed);
}

void RelativeMouseHandler::set_right_button(bool pressed) {
    set_button(&ButtonState::right, pressed);
}

void RelativeMouseHandler::set_middle_button(bool pressed) {
    set_button(&ButtonState::middle, pressed);
}

void RelativeMouseHandler::set_side_button(bool pressed) {
    set_button(&ButtonState::side, pressed);
}

void RelativeMouseHandler::set_extra_button(bool pressed) {
    set_button(&ButtonState::extra, pressed);
}

void RelativeMouseHandler::left_click(int delay_ms) {
    set_left_button(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    set_left_button(false);
}

void RelativeMouseHandler::right_click(int delay_ms) {
    set_right_button(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    set_right_button(false);
}

void RelativeMouseHandler::middle_click(int delay_ms) {
    set_middle_button(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    set_middle_button(false);
}

void RelativeMouseHandler::double_click(int delay_ms) {
    // 两次点击各占 delay_ms/2，中间间隔 delay_ms：总时长约 2*delay_ms
    left_click(delay_ms / 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    left_click(delay_ms / 2);
}

std::size_t RelativeMouseHandler::fill_report(std::span<std::uint8_t> buffer) {
    // 6 字节报告，布局见 RelativeMouseReportDescriptor.h：
    // [0] 按钮位图，[1-2] X 16 位小端，[3-4] Y 16 位小端，[5] 滚轮
    std::array<std::uint8_t, 6> report{};
    if (button_state_.left) {
        report[0] |= 0x01;
    }
    if (button_state_.right) {
        report[0] |= 0x02;
    }
    if (button_state_.middle) {
        report[0] |= 0x04;
    }
    if (button_state_.side) {
        report[0] |= 0x08;
    }
    if (button_state_.extra) {
        report[0] |= 0x10;
    }
    const auto x = static_cast<std::uint16_t>(relative_data_.dx);
    const auto y = static_cast<std::uint16_t>(relative_data_.dy);
    report[1] = static_cast<std::uint8_t>(x & 0xFF);
    report[2] = static_cast<std::uint8_t>(x >> 8);
    report[3] = static_cast<std::uint8_t>(y & 0xFF);
    report[4] = static_cast<std::uint8_t>(y >> 8);
    report[5] = static_cast<std::uint8_t>(relative_data_.wheel);

    const auto length = std::min(buffer.size(), report.size());
    std::copy_n(report.begin(), length, buffer.begin());
    relative_data_.reset();
    return length;
}

RelativeMouseHandler::ButtonState RelativeMouseHandler::get_button_state() const {
    std::lock_guard lock(state_mutex_);
    return button_state_;
}

RelativeMouseHandler::RelativeDataState RelativeMouseHandler::get_relative_data_state() const {
    std::lock_guard lock(state_mutex_);
    return relative_data_;
}

} // namespace usbipdcpp::device
