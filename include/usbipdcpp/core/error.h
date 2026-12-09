#pragma once

#include <string>
#include <system_error>

#include "usbipdcpp/Export.h"

namespace usbipdcpp {

/**
 * @brief 项目内部错误码（与传输层 URB 状态码无关）
 *
 * 主要作为 handler 回给会话的 ec：任何非 OK 值都表示"本会话不能再继续"。
 * 它描述的是"会话层面发生了什么"，不是设备状态。
 */
enum class ErrorType {
    OK = 0,
    UNKNOWN_VERSION,
    UNKNOWN_CMD,
    PROTOCOL_ERROR,
    // 本会话必须中止，但不代表设备被物理移除：默认的 DisconnectOnAnyError
    // 策略下任何 libusb 提交失败都会用它断连（例如客户端构造的非法请求），
    // 此时设备本身完好，会话结束后仍要放回可用列表。设备是否真的消失由
    // AbstDeviceHandler::is_device_removed() 单独表达，libusb 后端只在
    // LIBUSB_ERROR_NO_DEVICE / LIBUSB_TRANSFER_NO_DEVICE 时才置位
    NO_DEVICE,
    SOCKET_EOF,
    SOCKET_ERR,
    INTERNAL_ERROR,
    INVALID_ARG,
    UNIMPLEMENTED,
    TRANSFER_ERROR,
    // IAD 覆盖的接口缺失、编号溢出或与已有 IAD 重叠
    INTERFACE_ASSOCIATION_CONFLICT,
    // 虚拟设备各功能声明的设备级类信息互相矛盾
    DEVICE_CLASS_CONFLICT,
    // 功能要求的设备级能力（如 MS OS 描述符）当前 handler 不支持
    DEVICE_FEATURE_UNSUPPORTED,
    // 同一个端点地址被多个接口占用（同一接口的不同 alt 复用合法）
    ENDPOINT_CONFLICT,
    // 多个接口声明了相同的 bInterfaceNumber（多接口虚拟设备未调用
    // assign_interface_numbers() 时最容易出现）
    INTERFACE_NUMBER_CONFLICT,
    // 接口字符串登记时设备字符串池已满
    STRING_POOL_FULL,
    // 固定容量表已满（接口关联描述符/帧列表等超过构建期配置上限）
    CAPACITY_EXCEEDED,
};

class USBIPDCPP_CORE_API TransferErrorCategory : public std::error_category {
public:
    [[nodiscard]] const char *name() const noexcept override;
    [[nodiscard]] std::string message(int _Errval) const override;
};

USBIPDCPP_CORE_API std::error_code make_error_code(ErrorType e);

} // namespace usbipdcpp
