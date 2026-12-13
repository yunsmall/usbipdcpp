#pragma once

#include "usbipdcpp/device/DeviceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief 简单设备处理器（兼容旧版 API）
 *
 * 旧版的 SimpleDeviceHandler 只是 DeviceHandler 的薄子类：
 * 不支持的标准请求、SET_DESCRIPTOR 等由基类按默认行为处理。
 * DeviceHandler 已经内置这些默认行为，因此这里保持同样的公开类型
 * 和构造函数，不复制任何设备逻辑。
 */
class USBIPDCPP_DEVICE_API SimpleDeviceHandler : public DeviceHandler {
public:
    using DeviceHandler::DeviceHandler;
};

} // namespace usbipdcpp::device
