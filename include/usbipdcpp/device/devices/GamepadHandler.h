#pragma once

// HID 游戏手柄：16 按钮 + D-pad + 4 模拟轴，支持中断 OUT/SET_REPORT 震动。

#include <array>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief HID 游戏手柄
 *
 * 标准手柄布局：16 按钮 + D-pad + 4 模拟轴（X/Y/Z/Rz）。
 * 报告格式（11 字节）：
 *   [0-1]  按钮位掩码（16 位，little-endian）
 *   [2]    D-pad 方向（0-7 八方向，0x0F 回中）
 *   [3-4]  X 轴（int16 LE）
 *   [5-6]  Y 轴（int16 LE）
 *   [7-8]  Z 轴（int16 LE）
 *   [9-10] Rz 轴（int16 LE）
 *
 * 震动/力反馈手柄通过中断 OUT 端点或控制 SET_REPORT 下发左右马达强度
 * （0-255），两条路径共用同一套解析。
 */
class USBIPDCPP_DEVICE_API GamepadHandler : public HidVirtualInterfaceHandler {
public:
    static constexpr std::uint8_t NUM_BUTTONS = 16;
    static constexpr std::uint8_t NUM_AXES = 4;
    static constexpr std::size_t REPORT_SIZE = 2 + 1 + NUM_AXES * 2; // 11 字节
    static constexpr std::size_t OUTPUT_REPORT_SIZE = 2;             // 左/右马达强度 0-255
    static constexpr std::int16_t AXIS_MIN = -32768;
    static constexpr std::int16_t AXIS_MAX = 32767;
    static constexpr std::int16_t AXIS_CENTER = 0;

    /**
     * @brief D-pad 方向
     */
    enum class HatDirection : std::uint8_t {
        North = 0,
        NorthEast = 1,
        East = 2,
        SouthEast = 3,
        South = 4,
        SouthWest = 5,
        West = 6,
        NorthWest = 7,
        Center = 0x0F,
    };

    /**
     * @brief 构造函数
     * @param interface 包含中断 IN 端点（可选中断 OUT 端点）的 USB 接口
     */
    explicit GamepadHandler(UsbInterface &interface);

    /**
     * @brief 创建标准的 HID 游戏手柄接口（描述符模板，未绑定 handler）
     *
     * 接口定义：HID 类（03/00/00），一个中断 IN 端点；传了 out_ep 时再
     * 带一个中断 OUT 端点。震动/力反馈手柄通常用中断 OUT 下发马达强度
     * （输出频繁，不适合走控制 SET_REPORT）；普通无输出报告的手柄不需要
     * OUT 端点。
     * @param in_ep 中断 IN 端点地址（设备→主机，手柄报告）
     * @param out_ep 中断 OUT 端点地址（主机→设备，震动输出报告）；0 = 不带
     * @return 未绑定 handler 的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t in_ep = 0x81, std::uint8_t out_ep = 0);

    /**
     * @brief 设置按钮状态
     * @param index 按钮索引（0..15）
     * @param pressed true=按下，false=释放
     */
    void set_button(std::uint8_t index, bool pressed);

    /**
     * @brief 查询按钮是否按下
     * @param index 按钮索引（0..15）
     * @return 是否按下；索引越界返回 false
     */
    bool get_button(std::uint8_t index) const;

    /**
     * @brief 按下一组按钮，其余全部释放
     * @param indices 按钮索引列表
     */
    void press_buttons(std::initializer_list<std::uint8_t> indices);

    /**
     * @brief 释放所有按钮
     */
    void release_all_buttons();

    /**
     * @brief 设置 D-pad 方向
     * @param dir 方向
     */
    void set_hat(HatDirection dir);

    /**
     * @brief 当前 D-pad 方向
     * @return 方向
     */
    HatDirection get_hat() const;

    /**
     * @brief 设置模拟轴值
     * @param index 轴索引（0=X、1=Y、2=Z、3=Rz）
     * @param value 轴值（AXIS_MIN..AXIS_MAX，中心 0）
     */
    void set_axis(std::uint8_t index, std::int16_t value);

    /**
     * @brief 读取模拟轴值
     * @param index 轴索引
     * @return 轴值；索引越界返回 0
     */
    std::int16_t get_axis(std::uint8_t index) const;

    /**
     * @brief 当前左马达强度（0-255）
     * @return 主机最近一次 Output report 的值
     */
    [[nodiscard]] std::uint8_t get_rumble_left() const {
        return rumble_left_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 当前右马达强度（0-255）
     * @return 主机最近一次 Output report 的值
     */
    [[nodiscard]] std::uint8_t get_rumble_right() const {
        return rumble_right_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 中断 OUT 输出报告
     * @param address 端点地址
     * @param data 输出报告（左/右马达强度）
     */
    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override;

    /**
     * @brief 处理控制 GET_REPORT
     * @param report_type 报告类型（1=Input，2=Output）
     * @param report_id 报告 ID（手柄没有 Report ID，只接受 0）
     * @param buffer 输出缓冲
     * @return 报告字节数；不支持的类型/ID 返回 0（上层 STALL）
     */
    std::size_t on_get_report(std::uint8_t report_type, std::uint8_t report_id,
                              std::span<std::uint8_t> buffer) override;

    /**
     * @brief 是否可接收主机 OUT 数据
     * @param address 端点地址
     * @return 有 OUT 端点且地址匹配时返回 true
     */
    [[nodiscard]] bool can_receive(std::uint8_t address, std::size_t length) const override;

    /**
     * @brief 新会话建立：按钮/轴是设备状态，立即上报当前状态
     */
    void on_connection() override;

protected:
    std::size_t fill_report(std::span<std::uint8_t> buffer) override;
    void on_output_report(std::span<const std::uint8_t> data) override;

private:
    struct GamepadState {
        std::uint16_t buttons = 0;
        std::uint8_t hat = static_cast<std::uint8_t>(HatDirection::Center);
        std::array<std::int16_t, NUM_AXES> axes{};

        bool operator==(const GamepadState &) const = default;
    };

    GamepadState state_;
    std::uint8_t out_ep_ = 0;
    std::atomic<std::uint8_t> rumble_left_{0};
    std::atomic<std::uint8_t> rumble_right_{0};
};

} // namespace usbipdcpp::device
