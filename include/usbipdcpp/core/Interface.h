#pragma once

#include <cstdint>
#include <span>
#include <string>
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

    /**
     * @brief iInterface 字符串（接口名）
     *
     * 空表示没有接口名（iInterface=0）。DeviceHandler 在
     * setup_interface_handlers() 时登记进设备字符串池；同名接口复用同一个
     * 字符串索引（UVC VC/VS 靠相同 iInterface 归组）。必须在导出前设置。
     */
    std::wstring interface_string;

    [[nodiscard]] std::span<const UsbEndpoint> current_endpoints() const noexcept {
        // 无端点接口（如纯控制接口）返回空 span，防止 endpoints[0] 越界
        if (endpoints.empty()) {
            return {};
        }
        const auto index = current_altsetting < endpoints.size() ? current_altsetting : std::size_t{0};
        return endpoints[index];
    }

    /**
     * @brief 比较设备的描述符配置（不含运行期 alt 状态）
     *
     * current_altsetting 是运行期状态，不参与相等比较；接口号、端点布局和
     * iInterface 字符串都属于设备定义，必须比较。
     */
    bool operator==(const UsbInterface &other) const {
        return interface_class == other.interface_class && interface_subclass == other.interface_subclass &&
               interface_protocol == other.interface_protocol &&
               interface_number == other.interface_number && endpoints == other.endpoints &&
               interface_string == other.interface_string;
    }
};
} // namespace usbipdcpp
