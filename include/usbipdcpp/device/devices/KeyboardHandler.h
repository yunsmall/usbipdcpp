#pragma once

// HID 键盘：标准 Boot 键盘 + Consumer Control 媒体键。
//
// 提供便捷 API（press_key/release_all/press_media_key/LED 状态），
// 数据面是端点回调：有状态变化时 notify_in_ready()，on_in 只负责把当前
// 报告写进适配器缓冲。

#include <array>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <span>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief HID 键盘修饰键掩码
 */
namespace KeyboardModifier {
    constexpr std::uint8_t LeftCtrl = 0x01;
    constexpr std::uint8_t LeftShift = 0x02;
    constexpr std::uint8_t LeftAlt = 0x04;
    constexpr std::uint8_t LeftGUI = 0x08;
    constexpr std::uint8_t RightCtrl = 0x10;
    constexpr std::uint8_t RightShift = 0x20;
    constexpr std::uint8_t RightAlt = 0x40;
    constexpr std::uint8_t RightGUI = 0x80;
} // namespace KeyboardModifier

/**
 * @brief HID 键盘 LED 状态掩码
 */
namespace KeyboardLED {
    constexpr std::uint8_t NumLock = 0x01;
    constexpr std::uint8_t CapsLock = 0x02;
    constexpr std::uint8_t ScrollLock = 0x04;
    constexpr std::uint8_t Compose = 0x08;
    constexpr std::uint8_t Kana = 0x10;
} // namespace KeyboardLED

/**
 * @brief HID 键盘接口处理器
 *
 * 接口定义：HID/Boot 键盘、一个中断 IN 端点、16 字节包长。
 * 支持 6 键无冲、8 个修饰键、Report ID 1 键盘报告、Report ID 2 Consumer
 * Control 报告、LED 输出报告、Boot/Report 协议切换。
 */
class USBIPDCPP_DEVICE_API KeyboardHandler final : public HidVirtualInterfaceHandler {
public:
    /// 同时按下的最大按键数（不含修饰键）
    static constexpr std::size_t MAX_KEYS = 6;
    static constexpr std::uint8_t REPORT_ID_KEYBOARD = 1;
    static constexpr std::uint8_t REPORT_ID_CONSUMER = 2;

    /**
     * @brief 从接口对象构造
     * @param interface 已包含中断 IN 端点的接口
     */
    explicit KeyboardHandler(UsbInterface &interface);

    /**
     * @brief 创建 HID 键盘接口模板
     * @param in_ep 中断 IN 端点地址
     * @return 未绑定处理器的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t in_ep = 0x81);

    void on_connection() override;

    /**
     * @brief 按下一个键
     * @param keycode USB HID 按键码（0x04 = A，0x28 = Enter）
     */
    void press_key(std::uint8_t keycode);

    /**
     * @brief 释放一个键
     * @param keycode USB HID 按键码
     */
    void release_key(std::uint8_t keycode);

    /**
     * @brief 释放所有按键和修饰键
     */
    void release_all();

    /**
     * @brief 同时按下多个键
     * @param keycodes 按键码列表，超过 6 个只取前 6 个
     */
    void press_keys(std::initializer_list<std::uint8_t> keycodes);

    /**
     * @brief 查询某键是否按下
     * @param keycode USB HID 按键码
     * @return 是否按下
     */
    [[nodiscard]] bool is_key_pressed(std::uint8_t keycode) const;

    /**
     * @brief 设置修饰键位
     * @param mask KeyboardModifier 位或
     */
    void set_modifier(std::uint8_t mask);

    /**
     * @brief 清除修饰键位
     * @param mask KeyboardModifier 位或
     */
    void clear_modifier(std::uint8_t mask);

    /**
     * @brief 当前修饰键状态
     * @return KeyboardModifier 位图
     */
    [[nodiscard]] std::uint8_t get_modifier() const;

    /**
     * @brief 发送一个 Consumer Control 媒体键
     * @param usage HID Consumer Page Usage ID
     */
    void press_media_key(std::uint16_t usage);

    /**
     * @brief 最近一次主机下发的 LED 状态
     * @return KeyboardLED 位图
     */
    [[nodiscard]] std::uint8_t get_led_status() const;

protected:
    /**
     * @brief 把当前报告写进适配器缓冲
     * @param buffer 输出缓冲
     * @return 写入的字节数
     */
    std::size_t fill_report(std::span<std::uint8_t> buffer) override;

    /**
     * @brief 标准键和 Consumer 键可能同时待发，一次状态变化要排干两份报告
     * @return 还有待发报告返回 true
     */
    [[nodiscard]] bool has_pending_report() const override;

    /**
     * @brief GET_REPORT：Input 返回当前键盘报告，Output 返回 LED 状态
     *
     * HID 1.11 §7.2.1：键盘定义了 Report ID 1 的 Output 报告（LED），
     * GET_REPORT(Output, 1) 必须返回当前值，否则主机无法读回 LED 状态。
     * @param report_type 报告类型（wValue 高字节）
     * @param report_id 报告 ID（wValue 低字节）
     * @param buffer 输出缓冲
     * @return 写入的字节数
     */
    std::size_t on_get_report(std::uint8_t report_type, std::uint8_t report_id,
                              std::span<std::uint8_t> buffer) override;

    /**
     * @brief 解析主机下发的 LED 输出报告
     * @param data 输出报告（可能带 Report ID 前缀）
     */
    void on_output_report(std::span<const std::uint8_t> data) override;

private:
    struct KeyboardState {
        std::uint8_t modifier = 0;
        std::array<std::uint8_t, MAX_KEYS> keys{};

        bool operator==(const KeyboardState &) const = default;
    };

    KeyboardState state_;
    bool keyboard_dirty_ = false;
    std::uint16_t consumer_usage_ = 0;
    bool consumer_dirty_ = false;
};

} // namespace usbipdcpp::device
