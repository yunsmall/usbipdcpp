#include "usbipdcpp/device/DeviceHandler.h"

#include <algorithm>
#include <array>
#include <cstring>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/utils/utils.h"
#include "DeviceHandlerInternal.h"

namespace usbipdcpp::device {

using namespace usbipdcpp;
using namespace detail;

std::uint8_t DeviceHandler::request_get_configuration(std::uint32_t *p_status) {
    // USB 2.0 §9.4.2：未配置（Address 状态）返回 0，Configured 状态返回当前
    // bConfigurationValue。不能返回 handle_device.configuration_value——那是
    // 描述符里声明的配置值，SET_CONFIGURATION(0) 后设备实际处于未配置状态
    *p_status = 0;
    return current_configuration;
}

void DeviceHandler::request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
    // DEVICE_REMOTE_WAKEUP 只在配置描述符声明支持（bmAttributes bit5）时存在；
    // 清除运行时状态位。不声明支持时按规范回 STALL
    if (feature_selector == SetupPacket::USB_DEVICE_REMOTE_WAKEUP && remote_wakeup_supported) {
        device_status &= ~DEVICE_STATUS_REMOTE_WAKEUP;
        *p_status = 0;
        return;
    }
    // USB 3.0 §9.4.9 Note：U1_Enable/U2_Enable 只有 Configured 状态才处理；
    // 其他状态按 Request Error 处理。LTM 未在 BOS 里声明能力（bmAttributes
    // bit1 = 0），SET/CLEAR_FEATURE(LTM_ENABLE) 一律 STALL
    if (feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ||
        feature_selector == SetupPacket::USB_DEVICE_U2_ENABLE) {
        if (is_superspeed(get_speed()) && current_configuration != 0) {
            auto bit = feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ? DEVICE_STATUS_U1_ENABLE
                                                                             : DEVICE_STATUS_U2_ENABLE;
            device_status &= static_cast<std::uint16_t>(~bit);
            *p_status = 0;
            return;
        }
    }
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
}

std::uint16_t DeviceHandler::request_get_status(std::uint32_t *p_status) {
    // USB 3.0 §9.4.5 Figure 9-5：bit0 self-powered、bit1 remote wakeup、
    // bit2 U1 Enable、bit3 U2 Enable、bit4 LTM Enable，其余保留为 0
    *p_status = 0;
    return device_status;
}

void DeviceHandler::request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
    if (feature_selector == SetupPacket::USB_DEVICE_REMOTE_WAKEUP && remote_wakeup_supported) {
        device_status |= DEVICE_STATUS_REMOTE_WAKEUP;
        *p_status = 0;
        return;
    }
    // USB 3.0 §9.4.9：Configured 状态下主机可以打开 U1/U2；Address 状态下
    // 收到 SetFeature(U1/U2 Enable) 必须回 Request Error
    if (feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ||
        feature_selector == SetupPacket::USB_DEVICE_U2_ENABLE) {
        if (is_superspeed(get_speed()) && current_configuration != 0) {
            auto bit = feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ? DEVICE_STATUS_U1_ENABLE
                                                                             : DEVICE_STATUS_U2_ENABLE;
            device_status |= bit;
            *p_status = 0;
            return;
        }
    }
    // TEST_MODE 等设备级特性虚拟设备不实现（TEST_MODE 需要主机配合进入
    // 对应测试模式，虚拟设备无物理层可测），按规范回 STALL；LTM_ENABLE
    // 同理，BOS 的 SuperSpeed 能力描述符没有声明 LTM 能力
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
}

void DeviceHandler::request_set_sel(std::span<const std::uint8_t> exit_latencies, std::uint16_t w_value,
                                    std::uint16_t w_index, std::uint32_t *p_status) {
    // USB 3.0 §9.4.12：SET_SEL 是 SuperSpeed 才有的标准请求，USB 2.0 设备
    // 收到按 Request Error 处理（§9.2.7）；wValue/wIndex 必须为 0，wLength 必须为 6
    if (!is_superspeed(get_speed()) || w_value != 0 || w_index != 0 || exit_latencies.size() != 6) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    // 数据阶段按 USB 线格式小端：U1SEL/U1PEL 各 1 字节，U2SEL/U2PEL 各 2 字节
    u1_system_exit_latency = exit_latencies[0];
    u1_device_to_host_latency = exit_latencies[1];
    u2_system_exit_latency = static_cast<std::uint16_t>(exit_latencies[2] |
                                                       (static_cast<std::uint16_t>(exit_latencies[3]) << 8));
    u2_device_to_host_latency = static_cast<std::uint16_t>(exit_latencies[4] |
                                                          (static_cast<std::uint16_t>(exit_latencies[5]) << 8));
    *p_status = 0;
}

void DeviceHandler::request_set_isoch_delay(std::uint16_t delay_ns, std::uint32_t *p_status) {
    // USB 3.0 §9.4.11：SET_ISOCH_DELAY 是 SuperSpeed 才有的标准请求
    if (!is_superspeed(get_speed())) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    isoch_delay_ns.store(delay_ns, std::memory_order_relaxed);
    *p_status = 0;
}

void DeviceHandler::request_set_address(std::uint16_t new_address, std::uint32_t *status) {
    // 地址由传输层/控制器处理，这里只记录状态
    address = static_cast<std::uint8_t>(new_address & 0x7F);
    *status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
}

void DeviceHandler::request_set_configuration(std::uint16_t configuration_value, std::uint32_t *p_status) {
    // USB 2.0 §9.4.7：wValue 只有低字节是配置值
    if ((configuration_value & 0xFF00) != 0) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    const auto value = static_cast<std::uint8_t>(configuration_value & 0xFF);
    if (!apply_configuration(value)) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    // USB 3.0 §9.4.9：U1/U2/LTM Enable 只在 Configured 状态有效
    device_status &= static_cast<std::uint16_t>(
            ~(DEVICE_STATUS_U1_ENABLE | DEVICE_STATUS_U2_ENABLE | DEVICE_STATUS_LTM_ENABLE));
    *p_status = 0;
}

void DeviceHandler::request_set_descriptor(std::uint8_t desc_type, std::uint8_t desc_index,
                                           std::uint16_t language_id, std::uint16_t descriptor_length,
                                           std::span<const std::uint8_t> descriptor, std::uint32_t *p_status) {
    (void) desc_type;
    (void) desc_index;
    (void) language_id;
    (void) descriptor_length;
    (void) descriptor;
    // 设备不支持 SET_DESCRIPTOR（USB 2.0 §9.4.8 该请求可选）
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
}
UsbInterface *DeviceHandler::find_interface_by_number(std::uint16_t interface_number) {
    for (auto &intf: handle_device.interfaces) {
        if (intf.interface_number == interface_number) {
            return &intf;
        }
    }
    return nullptr;
}

std::uint8_t DeviceHandler::request_get_interface(std::uint16_t intf, std::uint32_t *p_status) {
    const auto number = static_cast<std::uint8_t>(intf & 0xFF);
    if (handler_for_interface(number) == nullptr) {
        SPDLOG_ERROR("接口{}不存在或未注册handler，无法处理", intf);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }
    auto *interface = find_interface_by_number(number);
    if (interface == nullptr) {
        SPDLOG_ERROR("接口{}在设备模型中不存在", intf);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }
    *p_status = 0;
    return interface->current_altsetting;
}

void DeviceHandler::request_set_interface(std::uint16_t alternate_setting, std::uint16_t intf,
                                                 std::uint32_t *p_status) {
    if (!apply_alt_setting(static_cast<std::uint8_t>(intf & 0xFF),
                           static_cast<std::uint8_t>(alternate_setting & 0xFF))) {
        SPDLOG_ERROR("接口{}切换 alt {} 失败", intf, alternate_setting);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    *p_status = 0;
}

} // namespace usbipdcpp::device
