#include "usbipdcpp/device/devices/GamepadHandler.h"


#include <algorithm>
#include <cstddef>

#include "usbipdcpp/device/descriptors/GamepadReportDescriptor.h"

namespace usbipdcpp::device {

GamepadHandler::GamepadHandler(UsbInterface &interface) :
    HidVirtualInterfaceHandler(interface, std::span<const std::uint8_t>(gamepad_report_descriptor,
                                                            gamepad_report_descriptor_size)),
    out_ep_(interface.endpoints.empty() || interface.endpoints.front().size() < 2
                    ? std::uint8_t{0}
                    : interface.endpoints.front()[1].address) {
}

UsbInterface GamepadHandler::make_interface(std::uint8_t in_ep, std::uint8_t out_ep) {
    // 输入中断端点：11 字节报告，16 字节包长足够；bInterval=8 对应当前
    // 主机轮询/上报节奏。out_ep=0 表示普通手柄（没有力反馈输出端点），
    // 主机只能退回控制 SET_REPORT 下发震动
    std::vector<UsbEndpoint> endpoints{
            UsbEndpoint{.address = in_ep,
                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                        .max_packet_size = 16,
                        .interval = 8},
    };
    if (out_ep != 0) {
        endpoints.push_back(UsbEndpoint{
                .address = out_ep,
                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                .max_packet_size = 8,
                .interval = 8,
        });
    }
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {std::move(endpoints)},
            .interface_string = L"Usbipdcpp Gamepad",
    };
}

void GamepadHandler::set_button(std::uint8_t index, bool pressed) {
    if (index >= NUM_BUTTONS) {
        return;
    }
    {
        std::lock_guard lock(state_mutex_);
        const auto mask = static_cast<std::uint16_t>(1u << index);
        if (pressed) {
            state_.buttons = static_cast<std::uint16_t>(state_.buttons | mask);
        }
        else {
            state_.buttons = static_cast<std::uint16_t>(state_.buttons & ~mask);
        }
    }
    mark_dirty();
}

bool GamepadHandler::get_button(std::uint8_t index) const {
    if (index >= NUM_BUTTONS) {
        return false;
    }
    std::lock_guard lock(state_mutex_);
    return (state_.buttons & (1u << index)) != 0;
}

void GamepadHandler::press_buttons(std::initializer_list<std::uint8_t> indices) {
    {
        std::lock_guard lock(state_mutex_);
        state_.buttons = 0;
        for (const auto index: indices) {
            if (index < NUM_BUTTONS) {
                state_.buttons = static_cast<std::uint16_t>(state_.buttons | (1u << index));
            }
        }
    }
    mark_dirty();
}

void GamepadHandler::release_all_buttons() {
    {
        std::lock_guard lock(state_mutex_);
        state_.buttons = 0;
    }
    mark_dirty();
}

void GamepadHandler::set_hat(HatDirection dir) {
    {
        std::lock_guard lock(state_mutex_);
        state_.hat = static_cast<std::uint8_t>(dir);
    }
    mark_dirty();
}

GamepadHandler::HatDirection GamepadHandler::get_hat() const {
    std::lock_guard lock(state_mutex_);
    return static_cast<HatDirection>(state_.hat);
}

void GamepadHandler::set_axis(std::uint8_t index, std::int16_t value) {
    if (index >= NUM_AXES) {
        return;
    }
    {
        std::lock_guard lock(state_mutex_);
        // 轴范围按描述符的 -32768..32767 钳位，避免调用方传入超范围值后
        // 主机把模拟量当成未定义/反向
        state_.axes[index] = std::clamp(value, AXIS_MIN, AXIS_MAX);
    }
    mark_dirty();
}

std::int16_t GamepadHandler::get_axis(std::uint8_t index) const {
    if (index >= NUM_AXES) {
        return 0;
    }
    std::lock_guard lock(state_mutex_);
    return state_.axes[index];
}

void GamepadHandler::on_output_report(std::span<const std::uint8_t> data) {
    if (data.empty()) {
        return;
    }
    rumble_left_.store(data[0], std::memory_order_relaxed);
    // 单字节输出报告按两个马达同值处理（部分手柄只控一个总强度）
    rumble_right_.store(data.size() > 1 ? data[1] : data[0], std::memory_order_relaxed);
}

void GamepadHandler::on_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    // 震动/力反馈手柄通过中断 OUT 端点下发输出报告，与控制 SET_REPORT 共用
    // 同一套解析
    if (out_ep_ != 0 && address == out_ep_) {
        on_output_report(data);
    }
}

std::size_t GamepadHandler::on_get_report(std::uint8_t report_type, std::uint8_t report_id,
                                          std::span<std::uint8_t> buffer) {
    constexpr std::uint8_t report_type_input = 1;
    constexpr std::uint8_t report_type_output = 2;
    // 手柄没有 Report ID；未知 ID/类型按不支持处理，让上层 STALL
    if (report_id != 0 || buffer.empty()) {
        return 0;
    }
    if (report_type == report_type_input) {
        // 控制 GET_REPORT(Input) 返回当前状态；不能走基类默认的全 0。
        // 调用方（HID 基类 on_control）已持有 state_mutex_
        return fill_report(buffer);
    }
    if (report_type == report_type_output) {
        // HID 1.11 §7.2.1：GET_REPORT(Output) 返回最近一次 SET_REPORT 的值
        buffer[0] = rumble_left_.load(std::memory_order_relaxed);
        if (buffer.size() > 1) {
            buffer[1] = rumble_right_.load(std::memory_order_relaxed);
        }
        return std::min<std::size_t>(buffer.size(), OUTPUT_REPORT_SIZE);
    }
    return 0;
}

bool GamepadHandler::can_receive(std::uint8_t address, std::size_t length) const {
    (void) length;
    // 主机的输出报告（rumble/LED）由 HID 控制路径或中断 OUT 直接处理，
    // 不排队，因此只要地址匹配就能整笔接收
    return out_ep_ != 0 && address == out_ep_;
}

void GamepadHandler::on_connection() {
    // 按钮/轴是设备状态；基类按“当前报告 vs 上次收到的报告”决定是否补发
    HidVirtualInterfaceHandler::on_connection();
}

std::size_t GamepadHandler::fill_report(std::span<std::uint8_t> buffer) {
    // 报告布局见 GamepadReportDescriptor.h：
    // [0-1] 16 按钮位图，[2] Hat Switch，[3..10] X/Y/Z/Rz 四个 16 位小端轴
    std::array<std::uint8_t, REPORT_SIZE> report{};
    report[0] = static_cast<std::uint8_t>(state_.buttons & 0xFF);
    report[1] = static_cast<std::uint8_t>(state_.buttons >> 8);
    report[2] = state_.hat;
    for (std::uint8_t i = 0; i < NUM_AXES; ++i) {
        const auto value = static_cast<std::uint16_t>(state_.axes[i]);
        report[3 + i * 2] = static_cast<std::uint8_t>(value & 0xFF);
        report[4 + i * 2] = static_cast<std::uint8_t>(value >> 8);
    }
    const auto length = std::min(buffer.size(), report.size());
    std::copy_n(report.begin(), length, buffer.begin());
    return length;
}

} // namespace usbipdcpp::device
