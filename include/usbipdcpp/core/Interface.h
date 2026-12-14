#pragma once

#include <cstdint>
#include <vector>

#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/Export.h"

namespace usbipdcpp {

struct USBIPDCPP_CORE_API UsbInterface {
    std::uint8_t interface_class;
    std::uint8_t interface_subclass;
    std::uint8_t interface_protocol;

    /// USB 规范接口号（bInterfaceNumber），SET_INTERFACE 的 wIndex 用它匹配。
    /// 默认 0 与数组下标一致（虚拟设备接口从 0 连续编号）；
    /// libusb 主机侧绑定真实设备时按配置描述符填充（跳号设备下标≠接口号）
    std::uint8_t interface_number = 0;

    /// 当前 alternate setting。只由会话收包线程维护（SET_INTERFACE 处理）并在
    /// 同一线程查端点用；没有跨线程同步——外部线程经 Server 的设备列表读到
    /// 它时可能看到旧值，不要把它当实时状态用
    std::uint8_t current_altsetting = 0;

    /// 所有 alternate setting 的端点列表，[altsetting] = 该 alt 的端点
    std::vector<std::vector<UsbEndpoint>> endpoints;

    [[nodiscard]] const std::vector<UsbEndpoint> &current_endpoints() const {
        // 无端点接口（如纯控制接口）返回空列表，防止 endpoints[0] 越界
        static const std::vector<UsbEndpoint> no_endpoints;
        return endpoints.empty()
                       ? no_endpoints
                       : endpoints[current_altsetting < endpoints.size() ? current_altsetting : 0];
    }
    std::vector<UsbEndpoint> &current_endpoints() {
        static std::vector<UsbEndpoint> no_endpoints;
        return endpoints.empty()
                       ? no_endpoints
                       : endpoints[current_altsetting < endpoints.size() ? current_altsetting : 0];
    }

    bool operator==(const UsbInterface &other) const {
        return interface_class == other.interface_class && interface_subclass == other.interface_subclass &&
               interface_protocol == other.interface_protocol;
    };
};
} // namespace usbipdcpp
