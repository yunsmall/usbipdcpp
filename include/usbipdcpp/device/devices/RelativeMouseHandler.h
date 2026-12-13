#pragma once

//  相对坐标 HID 鼠标。

#include <cstdint>
#include <mutex>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief 相对坐标鼠标
 *
 * 提供基于相对偏移的鼠标操作 API。移动量累积到主机读取为止，多次
 * move() 调用会自动叠加，报告发送后归零。
 *
 * HID 报告格式（6 字节）：
 *   [0]    按钮（bit0 左、bit1 右、bit2 中、bit3 侧、bit4 额外）+ 3 位填充
 *   [1-2]  X 轴相对移动（-32767..32767，小端）
 *   [3-4]  Y 轴相对移动（-32767..32767，小端）
 *   [5]    滚轮（-127..127）
 */
class USBIPDCPP_DEVICE_API RelativeMouseHandler : public HidVirtualInterfaceHandler {
public:
    /**
     * @brief 构造函数
     * @param interface 包含中断 IN 端点的 USB 接口
     */
    explicit RelativeMouseHandler(UsbInterface &interface);

    /**
     * @brief 创建标准的 HID 相对鼠标接口（描述符模板，未绑定 handler）
     *
     * 接口定义：HID 类（03/00/00），一个中断 IN 端点。
     * @param in_ep 中断 IN 端点地址（设备→主机，鼠标报告）
     * @return 未绑定 handler 的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t in_ep = 0x81);

    void on_connection() override;

    /**
     * @brief 累积相对移动偏移量（clamp 到 [-32767, 32767]）
     *
     * 主机取走报告前持续累积，多次调用自动叠加。
     * @param dx X 相对位移
     * @param dy Y 相对位移
     */
    void move(std::int16_t dx, std::int16_t dy);

    /**
     * @brief 累积滚轮偏移量（clamp 到 [-127, 127]）
     * @param delta 滚动量
     */
    void set_wheel(std::int8_t delta);

    /**
     * @brief 设置左键状态
     * @param pressed true=按下，false=释放
     */
    void set_left_button(bool pressed);

    /**
     * @brief 设置右键状态
     * @param pressed true=按下，false=释放
     */
    void set_right_button(bool pressed);

    /**
     * @brief 设置中键状态
     * @param pressed true=按下，false=释放
     */
    void set_middle_button(bool pressed);

    /**
     * @brief 设置侧键状态
     * @param pressed true=按下，false=释放
     */
    void set_side_button(bool pressed);

    /**
     * @brief 设置额外键状态
     * @param pressed true=按下，false=释放
     */
    void set_extra_button(bool pressed);

    /**
     * @brief 按下左键后延迟再释放
     * @param delay_ms 按下和释放之间的延迟（毫秒）
     */
    void left_click(int delay_ms = 50);

    /**
     * @brief 按下右键后延迟再释放
     * @param delay_ms 按下和释放之间的延迟（毫秒）
     */
    void right_click(int delay_ms = 50);

    /**
     * @brief 按下中键后延迟再释放
     * @param delay_ms 按下和释放之间的延迟（毫秒）
     */
    void middle_click(int delay_ms = 50);

    /**
     * @brief 双击左键
     * @param delay_ms 两次点击之间的延迟（毫秒）
     */
    void double_click(int delay_ms = 100);

    struct ButtonState {
        bool left = false;
        bool right = false;
        bool middle = false;
        bool side = false;
        bool extra = false;

        bool operator==(const ButtonState &) const = default;
    };

    struct RelativeDataState {
        std::int16_t dx = 0;
        std::int16_t dy = 0;
        std::int8_t wheel = 0;

        bool operator==(const RelativeDataState &) const = default;

        [[nodiscard]] bool all_zeros() const {
            return dx == 0 && dy == 0 && wheel == 0;
        }

        void reset() {
            dx = 0;
            dy = 0;
            wheel = 0;
        }
    };

    ButtonState get_button_state() const;
    RelativeDataState get_relative_data_state() const;

protected:
    std::size_t fill_report(std::span<std::uint8_t> buffer) override;

private:
    void set_button(bool ButtonState::*field, bool pressed);

    ButtonState button_state_;
    RelativeDataState relative_data_;
};

} // namespace usbipdcpp::device
