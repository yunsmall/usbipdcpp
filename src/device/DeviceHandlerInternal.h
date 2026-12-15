#pragma once

#include <cstdint>

#include "usbipdcpp/core/constant.h"

namespace usbipdcpp::device::detail {

/// GET_STATUS(Device) 状态位（USB 3.0 §9.4.5 Figure 9-5）
inline constexpr std::uint16_t DEVICE_STATUS_REMOTE_WAKEUP = 0x0002;
inline constexpr std::uint16_t DEVICE_STATUS_U1_ENABLE = 0x0004;
inline constexpr std::uint16_t DEVICE_STATUS_U2_ENABLE = 0x0008;
inline constexpr std::uint16_t DEVICE_STATUS_LTM_ENABLE = 0x0010;

/**
 * @brief 设备是否工作在 SuperSpeed（含 SuperSpeedPlus）
 * @param speed 设备速度
 * @return SuperSpeed 返回 true
 */
constexpr bool is_superspeed(UsbSpeed speed) {
    return speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus;
}

} // namespace usbipdcpp::device::detail
