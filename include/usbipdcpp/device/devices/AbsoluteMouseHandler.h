#pragma once

//  绝对坐标 HID 鼠标，提供屏幕坐标/平滑移动/人性化移动 API。

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief 绝对坐标鼠标
 *
 * 报告 6 字节：按钮、X/Y（HID 原始坐标 0..32767）、滚轮。
 * 屏幕坐标通过 set_screen_bounds 映射到 HID 坐标。
 *
 * HID 原始坐标范围 [0, 32767]，屏幕坐标范围由 set_screen_bounds 设置。
 */
class USBIPDCPP_DEVICE_API AbsoluteMouseHandler : public HidVirtualInterfaceHandler {
public:
    /// HID 坐标最大值
    static constexpr std::int16_t HID_MAX = 32767;

    /**
     * @brief 构造函数
     * @param interface USB 接口（包含中断 IN 端点）
     * @param screen_width 屏幕宽度（像素，默认 1920）
     * @param screen_height 屏幕高度（像素，默认 1080）
     */
    explicit AbsoluteMouseHandler(UsbInterface &interface, int screen_width = 1920,
                                  int screen_height = 1080);
    ~AbsoluteMouseHandler() override;

    /**
     * @brief 创建标准的 HID 绝对坐标鼠标接口（描述符模板，未绑定 handler）
     *
     * 接口定义：HID 类、无子类/协议（03/00/00），一个中断 IN 端点。
     * HID 1.11 Appendix B.2 的 Boot 鼠标只定义相对位移报告，绝对坐标设备
     * 无法提供 Boot 报告格式，因此不能声明 Boot 子类（bInterfaceSubClass=1）。
     * @param in_ep 中断 IN 端点地址（设备→主机，绝对坐标报告）
     * @return 未绑定 handler 的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t in_ep = 0x81);

    void on_connection() override;
    void on_disconnection() override;

    /**
     * @brief 设置屏幕尺寸
     * @param width 屏幕宽度（像素）
     * @param height 屏幕高度（像素）
     */
    void set_screen_size(int width, int height);

    /**
     * @brief 设置屏幕坐标范围
     * @param x1 左上角 X 坐标
     * @param y1 左上角 Y 坐标
     * @param x2 右下角 X 坐标
     * @param y2 右下角 Y 坐标
     */
    void set_screen_bounds(int x1, int y1, int x2, int y2);
    int get_screen_width() const;
    int get_screen_height() const;
    int get_screen_x1() const;
    int get_screen_y1() const;
    int get_screen_x2() const;
    int get_screen_y2() const;

    /**
     * @brief 设置鼠标位置（屏幕坐标）
     * @param x X 坐标（像素）
     * @param y Y 坐标（像素）
     */
    void set_position(int x, int y);

    /**
     * @brief 平滑移动（屏幕坐标）
     * @param from_x 起点 X 坐标（像素）
     * @param from_y 起点 Y 坐标（像素）
     * @param to_x 终点 X 坐标（像素）
     * @param to_y 终点 Y 坐标（像素）
     * @param duration_ms 移动总时间（毫秒）
     * @param callback 可选的每帧回调（当前屏幕坐标）
     */
    void move(int from_x, int from_y, int to_x, int to_y, int duration_ms,
              std::function<void(int, int)> callback = nullptr);

    /**
     * @brief 人性化移动（模拟真人鼠标移动）
     * @param from_x 起点 X 坐标（像素）
     * @param from_y 起点 Y 坐标（像素）
     * @param to_x 终点 X 坐标（像素）
     * @param to_y 终点 Y 坐标（像素）
     * @param duration_ms 移动总时间（毫秒）
     * @param callback 可选的每帧回调（当前屏幕坐标）
     *
     * 特点：贝塞尔曲线、随机速度、路径抖动、随机停顿。
     */
    void humanized_move(int from_x, int from_y, int to_x, int to_y, int duration_ms,
                        std::function<void(int, int)> callback = nullptr);

    /**
     * @brief 设置鼠标位置（HID 原始坐标）
     * @param x HID X 坐标（0-32767）
     * @param y HID Y 坐标（0-32767）
     */
    void set_position_raw(std::int16_t x, std::int16_t y);

    /**
     * @brief 平滑移动（HID 原始坐标）
     * @param from_x 起点 HID X 坐标（0-32767）
     * @param from_y 起点 HID Y 坐标（0-32767）
     * @param to_x 终点 HID X 坐标（0-32767）
     * @param to_y 终点 HID Y 坐标（0-32767）
     * @param duration_ms 移动总时间（毫秒）
     * @param callback 可选的每帧回调（当前 HID 坐标）
     */
    void move_raw(std::int16_t from_x, std::int16_t from_y, std::int16_t to_x, std::int16_t to_y,
                  int duration_ms, std::function<void(std::int16_t, std::int16_t)> callback = nullptr);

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
     * @brief 设置滚轮
     * @param delta 滚动量（-127..127）
     */
    void set_wheel(std::int8_t delta);

    /**
     * @brief 点击左键
     * @param x 点击位置 X 坐标（像素）
     * @param y 点击位置 Y 坐标（像素）
     * @param delay_ms 按下和释放之间的延迟（毫秒）
     */
    void left_click(int x, int y, int delay_ms = 50);

    /**
     * @brief 点击右键
     * @param x 点击位置 X 坐标（像素）
     * @param y 点击位置 Y 坐标（像素）
     * @param delay_ms 按下和释放之间的延迟（毫秒）
     */
    void right_click(int x, int y, int delay_ms = 50);

    /**
     * @brief 点击中键
     * @param x 点击位置 X 坐标（像素）
     * @param y 点击位置 Y 坐标（像素）
     * @param delay_ms 按下和释放之间的延迟（毫秒）
     */
    void middle_click(int x, int y, int delay_ms = 50);

    /**
     * @brief 双击左键
     * @param x 点击位置 X 坐标（像素）
     * @param y 点击位置 Y 坐标（像素）
     * @param delay_ms 两次点击之间的延迟（毫秒）
     */
    void double_click(int x, int y, int delay_ms = 100);

    /**
     * @brief 拖动（按下左键移动）
     * @param from_x 起点 X 坐标（像素）
     * @param from_y 起点 Y 坐标（像素）
     * @param to_x 终点 X 坐标（像素）
     * @param to_y 终点 Y 坐标（像素）
     * @param duration_ms 移动总时间（毫秒）
     * @param callback 可选的每帧回调（当前屏幕坐标）
     */
    void drag(int from_x, int from_y, int to_x, int to_y, int duration_ms,
              std::function<void(int, int)> callback = nullptr);

    /**
     * @brief 人性化拖动（模拟真人拖动）
     * @param from_x 起点 X 坐标（像素）
     * @param from_y 起点 Y 坐标（像素）
     * @param to_x 终点 X 坐标（像素）
     * @param to_y 终点 Y 坐标（像素）
     * @param duration_ms 移动总时间（毫秒）
     * @param callback 可选的每帧回调（当前屏幕坐标）
     */
    void humanized_drag(int from_x, int from_y, int to_x, int to_y, int duration_ms,
                        std::function<void(int, int)> callback = nullptr);

    /**
     * @brief 将屏幕坐标转换为 HID 坐标
     * @param screen_x 屏幕 X 坐标
     * @param screen_y 屏幕 Y 坐标
     * @return HID 坐标（0..32767 小端）
     */
    std::pair<std::int16_t, std::int16_t> screen_to_hid(int screen_x, int screen_y) const;

    /**
     * @brief 将 HID 坐标转换为屏幕坐标
     * @param hid_x HID X 坐标
     * @param hid_y HID Y 坐标
     * @return 屏幕坐标（像素）
     */
    std::pair<int, int> hid_to_screen(std::int16_t hid_x, std::int16_t hid_y) const;

    /**
     * @brief 当前按钮状态（不存储位置，位置由调用者跟踪）
     */
    struct ButtonState {
        bool left_button = false;
        bool right_button = false;
        bool middle_button = false;
        std::int8_t wheel = 0;
    };

    ButtonState get_button_state() const;

protected:
    std::size_t fill_report(std::span<std::uint8_t> buffer) override;

private:
    void set_button(bool &field, bool pressed);

    int screen_x1_ = 0;
    int screen_y1_ = 0;
    int screen_x2_ = 1920;
    int screen_y2_ = 1080;
    int screen_width_ = 1920;
    int screen_height_ = 1080;

    std::int16_t hid_x_ = 0;
    std::int16_t hid_y_ = 0;
    bool left_button_ = false;
    bool right_button_ = false;
    bool middle_button_ = false;
    std::int8_t wheel_ = 0;
    std::atomic_bool stop_motion_{false};
};

} // namespace usbipdcpp::device
