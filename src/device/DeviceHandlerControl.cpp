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


ControlResult DeviceHandler::control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                      std::span<std::uint8_t> in_buffer) {
    if (!interface_valid) {
        return ControlResult::stall();
    }

    const auto type = setup.calc_request_type();
    const auto recipient = setup.calc_recipient();
    if (type == static_cast<std::uint8_t>(RequestType::Standard)) {
        return control_standard(setup, out_data, in_buffer);
    }
    return control_class_or_vendor(setup, out_data, in_buffer, type, recipient);
}

ControlResult DeviceHandler::control_standard(const SetupPacket &setup,
                                               std::span<const std::uint8_t> out_data,
                                               std::span<std::uint8_t> in_buffer) {
    const auto recipient = setup.calc_recipient();
    auto write_status_word = [&](std::uint16_t value) {
        const auto length = std::min<std::size_t>(2, in_buffer.size());
        if (length > 0) {
            in_buffer[0] = static_cast<std::uint8_t>(value & 0xFF);
        }
        if (length > 1) {
            in_buffer[1] = static_cast<std::uint8_t>(value >> 8);
        }
        return ControlResult::data_in(length);
    };
    auto accept_hook_result = [&](std::optional<ControlResult> result) -> std::optional<ControlResult> {
        if (!result) {
            return std::nullopt;
        }
        if (result->action == ControlAction::DataIn && result->length > in_buffer.size()) {
            return ControlResult::stall();
        }
        return result;
    };

    switch (static_cast<StandardRequest>(setup.request)) {
        case StandardRequest::GetStatus: {
            // GET_STATUS 按 recipient 分三类：设备、接口、端点（USB 2.0
            // §9.4.5），返回 2 字节小端状态字
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
                std::uint32_t status = 0;
                const auto value = request_get_status(&status);
                if (status != 0) {
                    return ControlResult::stall();
                }
                return write_status_word(value);
            }
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                auto *handler = handler_for_interface(static_cast<std::uint8_t>(setup.index & 0xFF));
                if (handler == nullptr) {
                    return ControlResult::stall();
                }
                if (auto result = accept_hook_result(handler->request_get_status(setup, out_data, in_buffer))) {
                    return *result;
                }
                return write_status_word(0);
            }
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
                // USB 2.0 §9.4.5：默认控制管道（EP0）不要求实现 Halt，
                // GET_STATUS 必须成功回 2 字节 0。主机（尤其 Windows 在
                // 类请求被 STALL 后）会来查 EP0 状态，STALL 会让枚举失败
                if ((address & 0x7F) == 0) {
                    return write_status_word(0);
                }
                auto *endpoint = find_endpoint(address);
                if (endpoint == nullptr) {
                    return ControlResult::stall();
                }
                if (auto *handler = active_endpoint_handler(address)) {
                    if (auto result = accept_hook_result(
                                handler->request_endpoint_get_status(setup, out_data, in_buffer))) {
                        return *result;
                    }
                }
                // halt 状态由 DeviceHandler 维护（USB 2.0 §9.4.5：bit0 = HALT，
                // 其余保留 0），不再问接口 handler，避免两个来源不一致
                return write_status_word(is_endpoint_halted(address) ? 1 : 0);
            }
            return ControlResult::stall();
        }
        case StandardRequest::ClearFeature:
        case StandardRequest::SetFeature: {
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
                if (setup.index != 0) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                if (setup.request == static_cast<std::uint8_t>(StandardRequest::SetFeature)) {
                    request_set_feature(setup.value, &status);
                }
                else {
                    request_clear_feature(setup.value, &status);
                }
                return status == 0 ? ControlResult::handled() : ControlResult::stall();
            }
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                auto *handler = handler_for_interface(static_cast<std::uint8_t>(setup.index & 0xFF));
                if (handler == nullptr) {
                    return ControlResult::stall();
                }
                auto result = setup.request == static_cast<std::uint8_t>(StandardRequest::SetFeature)
                                      ? handler->request_set_feature(setup, out_data, in_buffer)
                                      : handler->request_clear_feature(setup, out_data, in_buffer);
                if (auto accepted = accept_hook_result(std::move(result))) {
                    return *accepted;
                }
                return ControlResult::stall();
            }
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
                // USB 2.0 §9.4.5：默认控制管道不要求实现 Halt feature，
                // SET/CLEAR_FEATURE 必须成功应答；Windows 在类请求 STALL
                // 后会来清 EP0 halt，STALL 会让枚举直接失败
                if ((address & 0x7F) == 0) {
                    return ControlResult::handled();
                }
                auto *endpoint = find_endpoint(address);
                if (endpoint == nullptr) {
                    return ControlResult::stall();
                }
                if (auto *handler = active_endpoint_handler(address)) {
                    auto result = setup.request == static_cast<std::uint8_t>(StandardRequest::SetFeature)
                                          ? handler->request_endpoint_set_feature(setup, out_data,
                                                                                    in_buffer)
                                          : handler->request_endpoint_clear_feature(setup, out_data,
                                                                                      in_buffer);
                    if (auto accepted = accept_hook_result(std::move(result))) {
                        return *accepted;
                    }
                }
                // USB 2.0 §9.4.5：标准端点 feature 只有 ENDPOINT_HALT，
                // 且只对 Bulk/Interrupt 端点实现；等时端点必须 Request Error
                const auto type = static_cast<EndpointAttributes>(endpoint->endpoint.attributes & 0x03);
                if (setup.value != SetupPacket::USB_ENDPOINT_HALT ||
                    (type != EndpointAttributes::Bulk && type != EndpointAttributes::Interrupt)) {
                    return ControlResult::stall();
                }
                set_endpoint_halted_state(
                        address, setup.request == static_cast<std::uint8_t>(StandardRequest::SetFeature));
                return ControlResult::handled();
            }
            return ControlResult::stall();
        }
        case StandardRequest::SetAddress: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device)) {
                return ControlResult::stall();
            }
            std::uint32_t status = 0;
            request_set_address(setup.value, &status);
            return status == 0 ? ControlResult::handled() : ControlResult::stall();
        }
        case StandardRequest::GetConfiguration: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device) || in_buffer.empty()) {
                return ControlResult::stall();
            }
            std::uint32_t status = 0;
            in_buffer[0] = request_get_configuration(&status);
            return status == 0 ? ControlResult::data_in(1) : ControlResult::stall();
        }
        case StandardRequest::SetConfiguration: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device)) {
                return ControlResult::stall();
            }
            std::uint32_t status = 0;
            request_set_configuration(setup.value, &status);
            return status == 0 ? ControlResult::handled() : ControlResult::stall();
        }
        case StandardRequest::GetInterface: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Interface) || in_buffer.empty()) {
                return ControlResult::stall();
            }
            auto *handler = handler_for_interface(static_cast<std::uint8_t>(setup.index & 0xFF));
            if (handler != nullptr) {
                if (auto result = accept_hook_result(handler->request_get_interface(setup, out_data, in_buffer))) {
                    return *result;
                }
            }
            // 由 DeviceHandler 读当前 alt：handler 只负责数据面状态，
            // 不参与标准请求的应答（否则 handler 可以返回与 DeviceHandler 不一致的 alt）
            std::uint32_t status = 0;
            const auto value = request_get_interface(setup.index, &status);
            in_buffer[0] = value;
            return status == 0 ? ControlResult::data_in(1) : ControlResult::stall();
        }
        case StandardRequest::SetInterface: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                return ControlResult::stall();
            }
            // USB 2.0 §9.4.10：wValue 低字节是 alternate setting，高字节
            // 保留必须为 0；非零时设备行为未定义，按 Request Error 处理
            if ((setup.value & 0xFF00) != 0) {
                return ControlResult::stall();
            }
            if (auto *handler = handler_for_interface(static_cast<std::uint8_t>(setup.index & 0xFF))) {
                if (auto result = accept_hook_result(handler->request_set_interface(setup, out_data, in_buffer))) {
                    return *result;
                }
            }
            // DeviceHandler 负责校验/切换端点，成功后通过 on_alt_setting 通知该接口
            // handler 一次
            std::uint32_t status = 0;
            request_set_interface(setup.value, setup.index, &status);
            return status == 0 ? ControlResult::handled() : ControlResult::stall();
        }
        case StandardRequest::GetDescriptor: {
            const auto desc_type = static_cast<std::uint8_t>(setup.value >> 8);
            const auto desc_index = static_cast<std::uint8_t>(setup.value & 0xFF);
            // 设备 recipient 的描述符（Device/Config/BOS/String/...）由 DeviceHandler
            // 统一产出；接口/端点 recipient 的类型（HID 0x21/0x22、UAC/UVC
            // 的 CS_INTERFACE/CS_ENDPOINT）只有设备类知道，直接交给 handler，
            // 不能再先问 DeviceHandler——否则同一个请求有两个来源，子类覆盖
            // copy_custom_descriptor 时会产生冲突
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
                std::uint32_t status = 0;
                std::size_t required = 0;
                if (static_cast<DescriptorType>(desc_type) == DescriptorType::String) {
                    required = copy_string_descriptor(desc_index, setup.index, in_buffer, &status);
                }
                else {
                    required = copy_descriptor(desc_type, setup.index, in_buffer, &status);
                }
                // USB 2.0 §9.4.3：不支持的描述符回 Request Error，且错误
                // 应答不能带数据阶段
                if (status != 0 || required == 0) {
                    return ControlResult::stall();
                }
                // 主机 wLength 可能只覆盖描述符前缀（典型是先读 9 字节
                // 配置头），只回它请求的长度
                const auto length = std::min(required, in_buffer.size());
                return ControlResult::data_in(length);
            }

            VirtualInterfaceHandler *handler = nullptr;
            if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                // 接口 recipient 的 wIndex 是 bInterfaceNumber（不是 wValue 低字节）
                handler = handler_for_interface(static_cast<std::uint8_t>(setup.index & 0xFF));
            }
            else if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
                handler = active_endpoint_handler(address);
            }
            if (handler == nullptr) {
                return ControlResult::stall();
            }

            // 接口 handler 的类请求钩子优先（HID 的 HID/Report 描述符）；
            // 没有处理时再走类描述符接口
            std::uint32_t handler_status = 0;
            const auto handler_required = handler->copy_descriptor(desc_type, desc_index, in_buffer,
                                                                   &handler_status);
            if (handler_status == 0 && handler_required > 0) {
                return ControlResult::data_in(std::min(handler_required, in_buffer.size()));
            }
            const auto length = handler->class_specific_descriptor_data(desc_type, desc_index, in_buffer);
            if (length > 0) {
                return ControlResult::data_in(std::min(length, in_buffer.size()));
            }
            return ControlResult::stall();
        }
        case StandardRequest::SetDescriptor: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device)) {
                return ControlResult::stall();
            }
            std::uint32_t status = 0;
            request_set_descriptor(static_cast<std::uint8_t>(setup.value >> 8),
                                   static_cast<std::uint8_t>(setup.value & 0xFF), setup.index, setup.length,
                                   out_data.first(std::min<std::size_t>(setup.length, out_data.size())),
                                   &status);
            return status == 0 ? ControlResult::handled() : ControlResult::stall();
        }
        case StandardRequest::SynchFrame: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                return ControlResult::stall();
            }
            const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
            auto *handler = active_endpoint_handler(address);
            if (handler == nullptr) {
                return ControlResult::stall();
            }
            if (auto result = accept_hook_result(handler->request_endpoint_sync_frame(setup, out_data, in_buffer))) {
                return *result;
            }
            return ControlResult::stall();
        }
        case StandardRequest::SetSel: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device) ||
                setup.value != 0 || setup.index != 0 || setup.length != 6 || out_data.size() < 6) {
                return ControlResult::stall();
            }
            std::uint32_t status = 0;
            request_set_sel(out_data.first(6), setup.value, setup.index, &status);
            return status == 0 ? ControlResult::handled() : ControlResult::stall();
        }
        case StandardRequest::SetIsochDelay: {
            if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device) ||
                setup.index != 0 || setup.length != 0) {
                return ControlResult::stall();
            }
            std::uint32_t status = 0;
            request_set_isoch_delay(setup.value, &status);
            return status == 0 ? ControlResult::handled() : ControlResult::stall();
        }
        default:
            return ControlResult::stall();
    }

}

ControlResult DeviceHandler::control_class_or_vendor(const SetupPacket &setup,
                                                      std::span<const std::uint8_t> out_data,
                                                      std::span<std::uint8_t> in_buffer, std::uint8_t type,
                                                      std::uint8_t recipient) {
    auto dispatch_to_interface = [&](VirtualInterfaceHandler *handler) {
        if (handler == nullptr) {
            return ControlResult::stall();
        }
        auto result = handler->on_control(setup, out_data, in_buffer);
        if (result.action == ControlAction::DataIn && result.length > in_buffer.size()) {
            return ControlResult::stall();
        }
        return result;
    };

    // 类/厂商请求按 recipient 分发：接口/端点请求给对应 handler，厂商请求
    // 先试 MS OS 描述符服务（0xEE 字符串与 Compatible ID），最后给设备的
    // on_device_request 钩子
    if (type == static_cast<std::uint8_t>(RequestType::Class) ||
        type == static_cast<std::uint8_t>(RequestType::Vendor)) {
        if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
            return dispatch_to_interface(handler_for_interface(static_cast<std::uint8_t>(setup.index & 0xFF)));
        }
        if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
            const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
            return dispatch_to_interface(active_endpoint_handler(address));
        }
        if (type == static_cast<std::uint8_t>(RequestType::Vendor) &&
            recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
            for (const auto &provider: os_descriptor_providers) {
                if (!provider->claims_control(setup)) {
                    continue;
                }
                ControlResult result;
                if (provider->control(setup, in_buffer, result)) {
                    return result;
                }
            }
        }
        if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
            ControlResult result;
            if (on_device_request(setup, out_data, in_buffer, result)) {
                return result;
            }
        }
        return ControlResult::stall();
    }

    return ControlResult::stall();

}

} // namespace usbipdcpp::device
