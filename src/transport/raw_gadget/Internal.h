#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <system_error>

#include <linux/usb/ch9.h>
#include <linux/usb/raw_gadget.h>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"

namespace usbipdcpp::raw_gadget {

/**
 * @brief 把内核 EPS_INFO 的结果转成端点列表（Gadget 校验端点用）
 *
 * 只在组件内部使用：内核 uapi 类型不进入公开头文件（ch9.h 的 USB_* 宏会
 * 和 SetupPacket 的静态常量同名，包含顺序会互相破坏）。
 * @param info ioctl 填充的原始结构
 * @param count ioctl 返回的端点个数
 * @return 除 EP0 外的端点列表
 */
USBIPDCPP_RAW_GADGET_API std::vector<EndpointInfo> endpoint_infos_from_raw(const usb_raw_eps_info &info,
                                                                           int count);

namespace detail {

inline constexpr const char *raw_gadget_device_path = "/dev/raw-gadget";

/// ioctl 失败后立刻取 errno（后续日志/调用可能覆盖它）
inline std::error_code errno_code() {
    return std::error_code(errno, std::generic_category());
}

/// 把 UDC 名字写进内核的定长缓冲区（必须留结尾 0，超长报错）
inline bool fill_name(std::uint8_t *dst, const std::string &src) {
    if (src.size() >= UDC_NAME_LENGTH_MAX) {
        return false;
    }
    std::memcpy(dst, src.data(), src.size());
    dst[src.size()] = 0;
    return true;
}

/// UsbSpeed → 内核 usb_device_speed；raw-gadget 的 INIT 不接受 Wireless
inline std::optional<std::uint8_t> to_kernel_speed(UsbSpeed speed) {
    switch (speed) {
        case UsbSpeed::Unknown:
            return USB_SPEED_UNKNOWN;
        case UsbSpeed::Low:
            return USB_SPEED_LOW;
        case UsbSpeed::Full:
            return USB_SPEED_FULL;
        case UsbSpeed::High:
            return USB_SPEED_HIGH;
        case UsbSpeed::Super:
        case UsbSpeed::SuperPlus:
            return USB_SPEED_SUPER;
        case UsbSpeed::Wireless:
            return std::nullopt;
    }
    return std::nullopt;
}

} // namespace detail

} // namespace usbipdcpp::raw_gadget
