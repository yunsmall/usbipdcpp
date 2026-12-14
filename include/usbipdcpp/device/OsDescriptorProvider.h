#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/EndpointTypes.h"

namespace usbipdcpp::device {

/**
 * @brief 操作系统专用描述符提供者
 *
 * Windows 的 MS OS 描述符、其他系统的探测串/厂商请求都按这个接口接入。
 * DeviceHandler 只按顺序询问提供者，不关心具体是哪个操作系统；新增一种系统
 * 只需实现并提供给 DeviceHandler::add_os_descriptor_provider()。
 *
 * 描述符拷贝遵循同一约定：把能放下的字节写进 out，返回完整描述符
 * 需要写入的总字节数；out 不够时调用方按返回值判断是否溢出，不能把
 * 截断后的内容当成完整描述符。
 */
class USBIPDCPP_DEVICE_API OsDescriptorProvider {
public:
    virtual ~OsDescriptorProvider() = default;

    /**
     * @brief 是否接管某个特殊字符串索引（如 MS OS 的 0xEE）
     * @param index 字符串索引
     * @return 接管返回 true
     */
    [[nodiscard]] virtual bool claims_special_string(std::uint8_t index) const = 0;

    /**
     * @brief 写特殊字符串描述符
     * @param index 字符串索引
     * @param out 输出缓冲
     * @return 完整描述符长度
     */
    [[nodiscard]] virtual std::size_t special_string(std::uint8_t index,
                                                     std::span<std::uint8_t> out) const = 0;

    /**
     * @brief 是否接管某条设备级厂商/类请求
     * @param setup Setup 包
     * @return 接管返回 true
     */
    [[nodiscard]] virtual bool claims_control(const SetupPacket &setup) const = 0;

    /**
     * @brief 处理设备级厂商/类请求
     * @param setup Setup 包
     * @param in_buffer IN 数据缓冲
     * @param result 输出控制结果
     * @return true 表示已处理，result 有效
     */
    [[nodiscard]] virtual bool control(const SetupPacket &setup, std::span<std::uint8_t> in_buffer,
                                       ControlResult &result) const = 0;
};

} // namespace usbipdcpp::device
