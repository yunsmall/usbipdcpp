#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"

namespace usbipdcpp::device_core {

/**
 * @brief 控制传输的数据阶段形态
 */
enum class ControlStage {
    InData,  ///< IN 数据阶段（方向为 IN 且 wLength 大于 0）
    OutData, ///< OUT 数据阶段，wLength 大于 0
    NoData   ///< 无数据阶段，只有状态阶段
};

/**
 * @brief 判断控制请求处于哪个数据阶段
 * @param setup 主机下发的 setup 包
 * @return 数据阶段形态
 */
inline ControlStage control_stage(const SetupPacket &setup) {
    // SetupPacket::is_out() 把 wLength==0 也判成 OUT，必须先排除“无数据阶段”，
    // 否则 SET_CONFIGURATION 这类请求会被当成带数据的 OUT 去读 UDC
    if (setup.is_out()) {
        return setup.length == 0 ? ControlStage::NoData : ControlStage::OutData;
    }
    return ControlStage::InData;
}

/**
 * @brief 标准请求完成后需要同步到设备控制器的端点变化
 */
struct EndpointChange {
    enum class Kind {
        None,             ///< 不需要动端点
        SetConfiguration, ///< SET_CONFIGURATION：重建全部数据端点
        SetInterface,     ///< SET_INTERFACE：只重建该接口的端点
        SetEndpointHalt   ///< SET_FEATURE/CLEAR_FEATURE(ENDPOINT_HALT)
    };

    Kind kind = Kind::None;
    std::uint8_t configuration = 0;    ///< SetConfiguration 时的新配置值
    std::uint8_t interface_number = 0; ///< SetInterface 时的目标接口号
    std::uint8_t endpoint_address = 0; ///< SetEndpointHalt 时的端点地址
    bool halt = false;                 ///< SetEndpointHalt 时 true=置位，false=清除
};

/**
 * @brief 从标准请求中解析出端点需要执行的变化
 * @param setup 已由设备模型成功处理的控制请求
 * @return 端点变化；非标准请求或不涉及端点时 kind 为 None
 */
inline EndpointChange classify_endpoint_change(const SetupPacket &setup) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Standard)) {
        return {};
    }
    const auto request = static_cast<StandardRequest>(setup.request);
    const auto recipient = static_cast<RequestRecipient>(setup.calc_recipient());

    if (request == StandardRequest::SetConfiguration && recipient == RequestRecipient::Device) {
        EndpointChange change;
        change.kind = EndpointChange::Kind::SetConfiguration;
        change.configuration = static_cast<std::uint8_t>(setup.value & 0xFF);
        return change;
    }
    if (request == StandardRequest::SetInterface && recipient == RequestRecipient::Interface) {
        EndpointChange change;
        change.kind = EndpointChange::Kind::SetInterface;
        change.interface_number = static_cast<std::uint8_t>(setup.index & 0xFF);
        return change;
    }
    // ENDPOINT_HALT 的 wValue 固定为 0。内核 ch9.h 也有同名宏，
    // 这里不用 SetupPacket::USB_ENDPOINT_HALT，避免包含顺序把宏展开
    constexpr std::uint8_t endpoint_halt_selector = 0;
    if ((request == StandardRequest::SetFeature || request == StandardRequest::ClearFeature) &&
        recipient == RequestRecipient::Endpoint && setup.value == endpoint_halt_selector) {
        EndpointChange change;
        change.kind = EndpointChange::Kind::SetEndpointHalt;
        change.endpoint_address = static_cast<std::uint8_t>(setup.index);
        change.halt = request == StandardRequest::SetFeature;
        return change;
    }
    return {};
}

/**
 * @brief 是否为 SET_ADDRESS
 * @param setup setup 包
 * @return 是标准设备请求 SET_ADDRESS 时返回 true
 *
 * SET_ADDRESS 必须在状态阶段完成之后再切换控制器地址。
 */
inline bool is_set_address(const SetupPacket &setup) {
    return setup.calc_request_type() == static_cast<std::uint8_t>(RequestType::Standard) &&
           static_cast<StandardRequest>(setup.request) == StandardRequest::SetAddress &&
           setup.calc_recipient() == static_cast<std::uint8_t>(RequestRecipient::Device);
}

/**
 * @brief 设备当前配置下应启用的数据端点及其所属接口
 */
struct EndpointBinding {
    UsbEndpoint endpoint;
    std::uint8_t interface_number = 0;
};

/**
 * @brief 收集所有接口当前 alt setting 下的数据端点（不含 EP0）
 * @param device 正在呈现的设备
 * @return 端点与接口号的列表
 */
inline std::vector<EndpointBinding> collect_active_endpoints(const UsbDevice &device) {
    std::vector<EndpointBinding> result;
    for (const auto &interface: device.interfaces) {
        for (const auto &endpoint: interface.current_endpoints()) {
            if (!endpoint.is_ep0()) {
                result.push_back({endpoint, interface.interface_number});
            }
        }
    }
    return result;
}

/**
 * @brief 收集指定接口当前 alt setting 下的数据端点（不含 EP0）
 * @param device 正在呈现的设备
 * @param interface_number 目标接口号
 * @return 端点与接口号的列表；接口不存在时为空
 */
inline std::vector<EndpointBinding> collect_interface_endpoints(const UsbDevice &device,
                                                                std::uint8_t interface_number) {
    std::vector<EndpointBinding> result;
    const auto it = std::find_if(device.interfaces.begin(), device.interfaces.end(),
                                 [interface_number](const UsbInterface &interface) {
                                     return interface.interface_number == interface_number;
                                 });
    if (it == device.interfaces.end()) {
        return result;
    }
    for (const auto &endpoint: it->current_endpoints()) {
        if (!endpoint.is_ep0()) {
            result.push_back({endpoint, interface_number});
        }
    }
    return result;
}

/**
 * @brief 设备声明的数据端点能力（跨 alt setting 按地址去重）
 */
struct RequiredEndpoint {
    std::uint8_t address = 0;
    std::uint8_t attributes = 0;
    std::uint16_t max_packet_size = 0;
};

/**
 * @brief 收集设备所有 alt setting 用到的数据端点，用于启动前和控制器能力比对
 * @param device 正在呈现的设备
 * @return 按地址去重后的端点列表
 */
inline std::vector<RequiredEndpoint> collect_required_endpoints(const UsbDevice &device) {
    std::vector<RequiredEndpoint> result;
    for (const auto &interface: device.interfaces) {
        for (const auto &alt_setting: interface.endpoints) {
            for (const auto &endpoint: alt_setting) {
                if (endpoint.is_ep0()) {
                    continue;
                }
                const bool exists = std::any_of(result.begin(), result.end(),
                                                [&endpoint](const RequiredEndpoint &need) {
                                                    return need.address == endpoint.address;
                                                });
                if (!exists) {
                    result.push_back({endpoint.address, endpoint.attributes, endpoint.max_packet_size});
                }
            }
        }
    }
    return result;
}

/**
 * @brief 判断一笔 IN 数据是否必须以零长度包结尾
 * @param size 本次传输的数据长度
 * @param max_packet_size 端点包长
 * @return true 表示需要补 ZLP
 *
 * 长度为包长整数倍时主机无法靠短包判断传输结束，需要额外的零长度包
 * （USB 2.0 §5.8.3）
 */
inline bool needs_zero_length_packet(std::size_t size, std::uint16_t max_packet_size) {
    return size != 0 && max_packet_size != 0 && size % max_packet_size == 0;
}

} // namespace usbipdcpp::device_core
