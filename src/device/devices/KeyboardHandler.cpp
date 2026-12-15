#include "usbipdcpp/device/devices/KeyboardHandler.h"

#include <algorithm>
#include <array>

#include "usbipdcpp/device/descriptors/KeyboardReportDescriptor.h"

namespace usbipdcpp::device {

KeyboardHandler::KeyboardHandler(UsbInterface &interface) :
    HidVirtualInterfaceHandler(interface, std::span<const std::uint8_t>(keyboard_report_descriptor,
                                                            keyboard_report_descriptor_size)) {
}

UsbInterface KeyboardHandler::make_interface(std::uint8_t in_ep) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
            .interface_subclass = 0x01, // Boot Interface Subclass
            .interface_protocol = 0x01, // Keyboard
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{
                            .address = in_ep,
                            .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                            .max_packet_size = 16,
                            .interval = 10,
                    },
            }},
            .interface_string = L"Usbipdcpp Keyboard",
    };
}

void KeyboardHandler::on_connection() {
    // 新会话不复位 boot_protocol_/idle_speed_：物理设备一直挂在服务器上，
    // 这两个状态由主机请求改变，跨会话保留
    {
        std::lock_guard lock(state_mutex_);
        state_ = KeyboardState{};
        keyboard_dirty_ = true; // 新会话先发一帧空报告，避免主机保留旧按键状态
        consumer_usage_ = 0;
        consumer_dirty_ = false;
    }
    HidVirtualInterfaceHandler::on_connection();
}

std::size_t KeyboardHandler::fill_report(std::span<std::uint8_t> buffer) {
    if (keyboard_dirty_) {
        keyboard_dirty_ = false;
        // 键盘和 Consumer 在同一次状态变化里都可能待发：一次 IN 只能送一份。
        // 基类 mark_dirty 会通过 has_pending_report() 继续排干 Consumer 报告
        if (boot_protocol_.load(std::memory_order_relaxed)) {
            // Boot 协议固定 8 字节、无 Report ID（HID 1.11 Appendix B.1）：
            // [修饰键][保留][6 个按键码]
            std::array<std::uint8_t, 8> report{};
            report[0] = state_.modifier;
            for (std::size_t i = 0; i < MAX_KEYS; ++i) {
                report[2 + i] = state_.keys[i];
            }
            const auto length = std::min(buffer.size(), report.size());
            std::copy_n(report.begin(), length, buffer.begin());
            return length;
        }
        // Report 协议：Report ID 1（标准键盘，9 字节含 Report ID）：
        // [ID][修饰键][保留][6 个按键码]
        std::array<std::uint8_t, 9> report{};
        report[0] = REPORT_ID_KEYBOARD;
        report[1] = state_.modifier;
        report[2] = 0;
        for (std::size_t i = 0; i < MAX_KEYS; ++i) {
            report[3 + i] = state_.keys[i];
        }
        const auto length = std::min(buffer.size(), report.size());
        std::copy_n(report.begin(), length, buffer.begin());
        return length;
    }

    if (consumer_dirty_) {
        consumer_dirty_ = false;
        const auto usage = consumer_usage_;
        consumer_usage_ = 0;
        if (boot_protocol_.load(std::memory_order_relaxed)) {
            // Boot 协议没有 Consumer 报告，丢弃这次按键
            return 0;
        }
        // Report ID 2（Consumer Control，3 字节含 Report ID）：单次触发后
        // 自动清零，不表示按住状态
        const std::array<std::uint8_t, 3> report{
                REPORT_ID_CONSUMER,
                static_cast<std::uint8_t>(usage & 0xFF),
                static_cast<std::uint8_t>(usage >> 8),
        };
        const auto length = std::min(buffer.size(), report.size());
        std::copy_n(report.begin(), length, buffer.begin());
        return length;
    }

    return 0;
}

bool KeyboardHandler::has_pending_report() const {
    // 调用时 state_mutex_ 已由基类持有
    return keyboard_dirty_ || consumer_dirty_;
}

std::size_t KeyboardHandler::on_get_report(std::uint8_t report_type, std::uint8_t report_id,
                                           std::span<std::uint8_t> buffer) {
    constexpr std::uint8_t report_type_output = 2;
    constexpr std::uint8_t report_type_input = 1;
    // HID 1.11 §7.2.1：键盘的 Output 报告只有 Report ID 1（LED 位图）
    if (report_type == report_type_output) {
        if (report_id != REPORT_ID_KEYBOARD || buffer.empty()) {
            return 0;
        }
        buffer[0] = led_status_.load(std::memory_order_relaxed);
        return 1;
    }
    // Input 报告直接按当前按键状态构造，不能走 fill_report：它会清 dirty
    // 标志，把待发的中断报告吞掉。调用方（HID 基类）已持有 state_mutex_
    if (report_type == report_type_input) {
        if (boot_protocol_.load(std::memory_order_relaxed)) {
            const std::array<std::uint8_t, 8> report{state_.modifier, 0, state_.keys[0], state_.keys[1],
                                                     state_.keys[2],   state_.keys[3], state_.keys[4],
                                                     state_.keys[5]};
            const auto length = std::min(buffer.size(), report.size());
            std::copy_n(report.begin(), length, buffer.begin());
            return length;
        }
        const std::array<std::uint8_t, 9> report{
                REPORT_ID_KEYBOARD, state_.modifier, 0,           state_.keys[0], state_.keys[1],
                state_.keys[2],     state_.keys[3], state_.keys[4], state_.keys[5],
        };
        const auto length = std::min(buffer.size(), report.size());
        std::copy_n(report.begin(), length, buffer.begin());
        return length;
    }
    // Feature 报告未定义；交给基类按输入报告形式应答（GET_REPORT 是强制请求，
    // 不能因为未知类型直接让主机挂住）
    return HidVirtualInterfaceHandler::on_get_report(report_type, report_id, buffer);
}

void KeyboardHandler::on_output_report(std::span<const std::uint8_t> data) {
    // 键盘 LED 报告：可能是 [LED] 或 [ReportID, LED]。Report ID 1 是键盘
    // 输出报告（LED 位定义见 KeyboardLED），非 1 的 ID 没有定义输出报告
    std::uint8_t leds = 0;
    if (data.size() >= 2 && data[0] == REPORT_ID_KEYBOARD) {
        leds = data[1];
    }
    else if (!data.empty()) {
        leds = data[0];
    }
    led_status_.store(leds, std::memory_order_relaxed);
}

void KeyboardHandler::press_key(std::uint8_t keycode) {
    bool changed = false;
    {
        std::lock_guard lock(state_mutex_);
        if (std::find(state_.keys.begin(), state_.keys.end(), keycode) != state_.keys.end()) {
            return;
        }
        auto slot = std::find(state_.keys.begin(), state_.keys.end(), std::uint8_t{0});
        if (slot == state_.keys.end()) {
            return;
        }
        *slot = keycode;
        keyboard_dirty_ = true;
        mark_dirty_locked();
        changed = true;
    }
    if (changed) {
        notify_in_ready(in_ep_);
    }
}

void KeyboardHandler::release_key(std::uint8_t keycode) {
    bool changed = false;
    {
        std::lock_guard lock(state_mutex_);
        auto slot = std::find(state_.keys.begin(), state_.keys.end(), keycode);
        if (slot != state_.keys.end()) {
            *slot = 0;
            keyboard_dirty_ = true;
            mark_dirty_locked();
            changed = true;
        }
    }
    if (changed) {
        notify_in_ready(in_ep_);
    }
}

void KeyboardHandler::release_all() {
    {
        std::lock_guard lock(state_mutex_);
        state_ = KeyboardState{};
        keyboard_dirty_ = true;
        mark_dirty_locked();
    }
    notify_in_ready(in_ep_);
}

void KeyboardHandler::press_keys(std::initializer_list<std::uint8_t> keycodes) {
    bool changed = false;
    {
        std::lock_guard lock(state_mutex_);
        for (const auto keycode: keycodes) {
            if (std::find(state_.keys.begin(), state_.keys.end(), keycode) != state_.keys.end()) {
                continue;
            }
            auto slot = std::find(state_.keys.begin(), state_.keys.end(), std::uint8_t{0});
            if (slot == state_.keys.end()) {
                break;
            }
            *slot = keycode;
            changed = true;
        }
        if (changed) {
            keyboard_dirty_ = true;
            mark_dirty_locked();
        }
    }
    if (changed) {
        notify_in_ready(in_ep_);
    }
}

bool KeyboardHandler::is_key_pressed(std::uint8_t keycode) const {
    std::lock_guard lock(state_mutex_);
    return std::find(state_.keys.begin(), state_.keys.end(), keycode) != state_.keys.end();
}

void KeyboardHandler::set_modifier(std::uint8_t mask) {
    bool changed = false;
    {
        std::lock_guard lock(state_mutex_);
        const auto next = static_cast<std::uint8_t>(state_.modifier | mask);
        if (next != state_.modifier) {
            state_.modifier = next;
            keyboard_dirty_ = true;
            mark_dirty_locked();
            changed = true;
        }
    }
    if (changed) {
        notify_in_ready(in_ep_);
    }
}

void KeyboardHandler::clear_modifier(std::uint8_t mask) {
    bool changed = false;
    {
        std::lock_guard lock(state_mutex_);
        const auto next = static_cast<std::uint8_t>(state_.modifier & ~mask);
        if (next != state_.modifier) {
            state_.modifier = next;
            keyboard_dirty_ = true;
            mark_dirty_locked();
            changed = true;
        }
    }
    if (changed) {
        notify_in_ready(in_ep_);
    }
}

std::uint8_t KeyboardHandler::get_modifier() const {
    std::lock_guard lock(state_mutex_);
    return state_.modifier;
}

void KeyboardHandler::press_media_key(std::uint16_t usage) {
    {
        std::lock_guard lock(state_mutex_);
        consumer_usage_ = usage;
        consumer_dirty_ = true;
        mark_dirty_locked();
    }
    notify_in_ready(in_ep_);
}

std::uint8_t KeyboardHandler::get_led_status() const {
    return led_status_.load(std::memory_order_relaxed);
}

} // namespace usbipdcpp::device
