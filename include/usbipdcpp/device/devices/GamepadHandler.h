#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "usbipdcpp/device/HidVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief USB HID 游戏手柄虚拟设备处理器
 *
 * 标准手柄布局：16 按钮 + D-pad + 4 模拟轴（X/Y/Z/Rz）。
 * 报告格式（11 字节）：
 *   [0-1]  按钮位掩码（16 位，little-endian）
 *   [2]    D-pad 方向（0-7 八方向，0x0F 回中）
 *   [3-4]  X 轴（int16 LE）
 *   [5-6]  Y 轴（int16 LE）
 *   [7-8]  Z 轴（int16 LE）
 *   [9-10] Rz 轴（int16 LE）
 */
class USBIPDCPP_API GamepadHandler : public HidVirtualInterfaceHandler {
public:
    static constexpr uint8_t NUM_BUTTONS = 16;
    static constexpr uint8_t NUM_AXES = 4;
    static constexpr std::size_t REPORT_SIZE = 2 + 1 + NUM_AXES * 2; // 11 字节
    static constexpr std::size_t OUTPUT_REPORT_SIZE = 2; // 左/右震动马达强度（0-255）
    static constexpr int16_t AXIS_MIN = -32768;
    static constexpr int16_t AXIS_MAX = 32767;
    static constexpr int16_t AXIS_CENTER = 0;

    /// D-pad 方向
    enum class HatDirection : uint8_t {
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

    explicit GamepadHandler(UsbInterface &handle_interface);
    ~GamepadHandler() override = default;

    /**
     * @brief 创建标准的 HID 游戏手柄接口（描述符模板，未绑定 handler）
     *
     * 接口定义：HID 类（03/00/00），一个中断 IN 端点；传了 out_ep 时再
     * 带一个中断 OUT 端点。市面上的震动/力反馈手柄通常用中断 OUT 下发
     * 马达强度（输出频繁，不适合走控制 SET_REPORT）；普通无输出报告
     * 的手柄不需要 OUT 端点。
     * @param in_ep 中断 IN 端点地址（设备→主机，手柄报告）
     * @param out_ep 中断 OUT 端点地址（主机→设备，震动输出报告）；0 = 不带
     * @return 未绑定 handler 的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep = 0) {
        std::vector<UsbEndpoint> endpoints{
                UsbEndpoint{.address = in_ep,
                            .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                            .max_packet_size = 16, // 11 字节报告 + 对齐余量
                            .interval = 8}};
        if (out_ep != 0) {
            endpoints.push_back(UsbEndpoint{
                    .address = out_ep,
                    .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                    .max_packet_size = 8, // 2 字节震动报告 + 对齐余量
                    .interval = 8});
        }
        UsbInterface i{
                .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
                .interface_subclass = 0x00,
                .interface_protocol = 0x00,
                .endpoints = {std::move(endpoints)},
        };
        return i;
    }

    // ========== HidVirtualInterfaceHandler 接口实现 ==========

    void on_new_connection(TransferResponder &current_session, error_code &ec) override;
    void on_disconnection(error_code &ec) override;

    std::uint16_t get_report_descriptor_size() override;
    data_type get_report_descriptor() override;
    data_type request_get_report(std::uint8_t type, std::uint8_t report_id, std::uint16_t length,
                                 std::uint32_t *p_status) override;
    void request_set_report(std::uint8_t type, std::uint8_t report_id, std::uint16_t length, const data_type &data,
                            std::uint32_t *p_status) override;

    /// 中断 OUT 输出报告：主机经 OUT 端点下发震动强度时调用（有 OUT 端点时）
    void on_output_report_received(std::span<const std::uint8_t> data) override;

    /// 当前左/右马达强度（0-255，主机最近一次 Output report 的值）
    [[nodiscard]] std::uint8_t get_rumble_left() const {
        return rumble_left_.load();
    }
    [[nodiscard]] std::uint8_t get_rumble_right() const {
        return rumble_right_.load();
    }

    // ========== 按钮 API ==========

    /// 设置按钮状态（0~15）
    void set_button(uint8_t index, bool pressed);
    bool get_button(uint8_t index) const;

    /// 按下一组按钮，其余全部释放
    void press_buttons(std::initializer_list<uint8_t> indices);

    /// 释放所有按钮
    void release_all_buttons();

    // ========== D-pad API ==========

    void set_hat(HatDirection dir);
    HatDirection get_hat() const;

    // ========== 模拟轴 API ==========

    /// 设置轴值（0=X, 1=Y, 2=Z, 3=Rz），范围 AXIS_MIN~AXIS_MAX，中心为 0
    void set_axis(uint8_t index, int16_t value);
    int16_t get_axis(uint8_t index) const;

    /// 等待客户端连接
    bool wait_for_client(int timeout_ms = -1);

private:
    struct GamepadState {
        uint16_t buttons = 0;
        uint8_t hat = static_cast<uint8_t>(HatDirection::Center);
        std::array<int16_t, NUM_AXES> axes{};

        bool operator==(const GamepadState &) const = default;
    };

    data_type report_descriptor_;

    // 主机下发的震动强度：控制 SET_REPORT 和中断 OUT 两条路径共用
    std::atomic<std::uint8_t> rumble_left_{0};
    std::atomic<std::uint8_t> rumble_right_{0};

    void apply_output_report(const std::uint8_t *data, std::size_t size);

    GamepadState current_state_;
    GamepadState last_state_;
    mutable std::mutex state_mutex_;
    std::condition_variable state_cv_;

    std::thread send_thread_;
    std::atomic_bool should_stop_{false};
    std::atomic_bool client_connected_{false};
    mutable std::mutex client_connect_mutex_;
    std::condition_variable client_connect_cv_;
};

} // namespace usbipdcpp::device
