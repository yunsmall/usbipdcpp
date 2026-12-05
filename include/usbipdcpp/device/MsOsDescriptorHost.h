#pragma once

#include <string>

#include "usbipdcpp/Export.h"

namespace usbipdcpp::device {

/**
 * @brief 设备级 handler 的 MS OS 1.0 描述符能力接口
 *
 * 功能（如 RNDIS）不要求某个具体 handler 子类，只要求 handler 实现本接口；
 * 这样多个功能可以共享同一个设备级 handler，由各自往接口里写自己的配置。
 * `MSOSSimpleVirtualDeviceHandler`（及其派生类）已实现本接口。
 */
class USBIPDCPP_API MsOsDescriptorHost {
public:
    virtual ~MsOsDescriptorHost() = default;

    /// 设置 MS OS 1.0 Compatible ID（如 RNDIS 的 "RNDIS"）
    virtual void set_ms_os_compatible_id(std::string compatible_id) = 0;

    /// 设置 MS OS 1.0 SubCompatibleID（如 RNDIS 的 "5162001"）
    virtual void set_ms_os_sub_compatible_id(std::string sub_compatible_id) = 0;
};

} // namespace usbipdcpp::device
