#pragma once

#include <cstdint>

#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp {
class TransferOperator;
}

namespace usbipdcpp::device {

/**
 * @brief DeviceHandler 与传输层/DCD 后端之间的钩子
 *
 * 用函数指针 + context，避免 std::function 和堆分配，便于 MCU 和 ISR。
 * in_ready/out_ready/control_ready 可能从任意线程调用；DCD 后端的
 * in_ready/out_ready/control_ready 也可能在中断上下文触发。实现必须短小且
 * 线程/中断安全。
 */
struct DeviceHooks {
    void *context = nullptr;

    /// 端点有新的 IN 数据；USB/IP 传输层据此重试挂起的 URB
    void (*in_ready)(void *context, std::uint8_t address) noexcept = nullptr;
    /// 端点从不可接收变为可接收；USB/IP 传输层据此投递挂起的 OUT URB
    void (*out_ready)(void *context, std::uint8_t address) noexcept = nullptr;
    /// 之前 Deferred 的控制请求现在可以重新询问；传输层据此重试挂起的控制传输
    void (*control_ready)(void *context) noexcept = nullptr;
    /// 端点启用；DCD 后端据此打开硬件端点
    void (*endpoint_enabled)(void *context, const EndpointInfo &info) noexcept = nullptr;
    /// 端点关闭；DCD 后端据此关闭硬件端点
    void (*endpoint_disabled)(void *context, const EndpointInfo &info) noexcept = nullptr;
    /// 总线复位/断开；传输层据此清理硬件状态
    void (*bus_reset)(void *context) noexcept = nullptr;
    /// 装配阶段为端点分配了传输操作器时的标记；只有 URB 传输桥会设置
    bool needs_transfer_operators = false;
};

} // namespace usbipdcpp::device
