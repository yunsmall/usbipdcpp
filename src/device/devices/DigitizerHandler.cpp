#include "usbipdcpp/device/devices/DigitizerHandler.h"


#include <algorithm>

#include "usbipdcpp/device/descriptors/DigitizerReportDescriptor.h"

namespace usbipdcpp::device {

DigitizerHandler::DigitizerHandler(UsbInterface &interface, std::uint16_t x_max, std::uint16_t y_max) :
    HidVirtualInterfaceHandler(interface, std::span<const std::uint8_t>(digitizer_report_descriptor,
                                                            digitizer_report_descriptor_size)),
    x_max_(x_max), y_max_(y_max) {
}

UsbInterface DigitizerHandler::make_interface(std::uint8_t in_ep) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                .max_packet_size = 6,
                                .interval = 10},
            }},
            .interface_string = L"Usbipdcpp Digitizer",
    };
}

void DigitizerHandler::touch(std::uint16_t x, std::uint16_t y, std::uint8_t pressure) {
    {
        std::lock_guard lock(state_mutex_);
        state_.touching = true;
        // 坐标必须落在描述符声明的 0..x_max/y_max 内；超范围值会被主机
        // 当成非法触摸点或被驱动裁剪
        state_.x = std::min(x, x_max_);
        state_.y = std::min(y, y_max_);
        state_.pressure = pressure;
    }
    mark_dirty();
}

void DigitizerHandler::release() {
    {
        std::lock_guard lock(state_mutex_);
        // 释放时保留最后坐标但清 Tip/In Range 与压力；主机据此结束触摸序列
        state_.touching = false;
        state_.pressure = 0;
    }
    mark_dirty();
}

bool DigitizerHandler::is_touching() const {
    std::lock_guard lock(state_mutex_);
    return state_.touching;
}

std::pair<std::uint16_t, std::uint16_t> DigitizerHandler::get_position() const {
    std::lock_guard lock(state_mutex_);
    return {state_.x, state_.y};
}

void DigitizerHandler::on_connection() {
    // 触摸状态是设备状态；基类按“当前报告 vs 上次收到的报告”决定是否补发
    HidVirtualInterfaceHandler::on_connection();
}

std::size_t DigitizerHandler::fill_report(std::span<std::uint8_t> buffer) {
    // 报告布局见 DigitizerReportDescriptor.h：byte0 = Tip Switch|In Range，
    // byte1-2 = X、byte3-4 = Y（16 位小端），byte5 = Tip Pressure
    std::array<std::uint8_t, REPORT_SIZE> report{};
    if (state_.touching) {
        report[0] = 0x03; // Tip Switch | In Range
    }
    const auto x = static_cast<std::uint16_t>(std::min(state_.x, x_max_));
    const auto y = static_cast<std::uint16_t>(std::min(state_.y, y_max_));
    report[1] = static_cast<std::uint8_t>(x & 0xFF);
    report[2] = static_cast<std::uint8_t>(x >> 8);
    report[3] = static_cast<std::uint8_t>(y & 0xFF);
    report[4] = static_cast<std::uint8_t>(y >> 8);
    report[5] = state_.pressure;
    const auto length = std::min(buffer.size(), report.size());
    std::copy_n(report.begin(), length, buffer.begin());
    return length;
}

} // namespace usbipdcpp::device
