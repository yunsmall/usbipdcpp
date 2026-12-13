#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

/**
 * @brief 简单的虚拟 HID 设备接口处理器
 *
 * 标准 3 键相对鼠标报告描述符；报告内容固定为 0，只用于多设备枚举。
 */
class SimpleHidInterfaceHandler final : public usbipdcpp::device::HidVirtualInterfaceHandler {
public:
    explicit SimpleHidInterfaceHandler(usbipdcpp::UsbInterface &interface);

    static usbipdcpp::UsbInterface make_interface(std::uint8_t in_ep = 0x81);

protected:
    std::size_t fill_report(std::span<std::uint8_t> buffer) override;

private:
    static const std::array<std::uint8_t, 50> report_descriptor_;
};
