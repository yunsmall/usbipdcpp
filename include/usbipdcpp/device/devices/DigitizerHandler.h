#pragma once

// HID 单点触摸屏。

#include <cstdint>
#include <utility>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief 单点触摸屏
 *
 * 报告格式（6 字节）：
 *   [0]    bit0=Tip Switch、bit1=In Range，其余保留
 *   [1-2]  X 坐标（uint16 LE）
 *   [3-4]  Y 坐标（uint16 LE）
 *   [5]    按压力度（0-255）
 */
class USBIPDCPP_DEVICE_API DigitizerHandler : public HidVirtualInterfaceHandler {
public:
    static constexpr std::size_t REPORT_SIZE = 6;
    static constexpr std::uint16_t DEFAULT_MAX = 32767;

    /**
     * @brief 构造函数
     * @param interface USB 接口（包含中断 IN 端点）
     * @param x_max X 轴最大值（默认 32767）
     * @param y_max Y 轴最大值（默认 32767）
     */
    explicit DigitizerHandler(UsbInterface &interface, std::uint16_t x_max = DEFAULT_MAX,
                              std::uint16_t y_max = DEFAULT_MAX);

    /**
     * @brief 创建标准的 HID 触摸屏接口（描述符模板，未绑定 handler）
     *
     * 接口定义：HID 类（03/00/00），一个中断 IN 端点。
     * @param in_ep 中断 IN 端点地址（设备→主机，触摸报告）
     * @return 未绑定 handler 的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t in_ep = 0x81);

    /**
     * @brief 触摸按下（或移动）
     * @param x X 坐标（0..x_max，超范围会被钳位）
     * @param y Y 坐标（0..y_max，超范围会被钳位）
     * @param pressure 压力（0..255，默认 128）
     */
    void touch(std::uint16_t x, std::uint16_t y, std::uint8_t pressure = 128);

    /**
     * @brief 移动触摸点（同 touch）
     * @param x X 坐标
     * @param y Y 坐标
     * @param pressure 压力
     */
    void move(std::uint16_t x, std::uint16_t y, std::uint8_t pressure = 128) {
        touch(x, y, pressure);
    }

    /**
     * @brief 抬起（清 Tip Switch/In Range 与压力）
     */
    void release();

    /**
     * @brief 是否正在触摸
     * @return 是否按下
     */
    [[nodiscard]] bool is_touching() const;

    /**
     * @brief 获取当前坐标
     * @return {x, y}
     */
    [[nodiscard]] std::pair<std::uint16_t, std::uint16_t> get_position() const;

    /**
     * @brief 获取 X 坐标最大值
     * @return x_max
     */
    [[nodiscard]] std::uint16_t get_x_max() const {
        return x_max_;
    }

    /**
     * @brief 获取 Y 坐标最大值
     * @return y_max
     */
    [[nodiscard]] std::uint16_t get_y_max() const {
        return y_max_;
    }

    /**
     * @brief 新会话建立：触摸状态是设备状态，立即上报当前状态
     */
    void on_connection() override;

protected:
    std::size_t fill_report(std::span<std::uint8_t> buffer) override;

private:
    struct TouchState {
        bool touching = false;
        std::uint16_t x = 0;
        std::uint16_t y = 0;
        std::uint8_t pressure = 0;
    };

    TouchState state_;
    std::uint16_t x_max_;
    std::uint16_t y_max_;
};

} // namespace usbipdcpp::device
