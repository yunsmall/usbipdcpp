#include "usbipdcpp/device/VirtualDeviceBuilder.h"

#include <algorithm>
#include <array>
#include <limits>
#include <system_error>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"

namespace usbipdcpp::device {

namespace {

/**
 * @brief 校验端点地址在配置内唯一
 *
 * USB 2.0 §9.6.6：一个配置里同一个端点地址只能被一个接口使用；同一接口的
 * 不同 alternate setting 可以复用同一地址（同一时刻只有一个 alt 生效）。
 * 不同接口复用会让设备的端点路由表覆盖，主机的 URB 被投递到错误接口。
 */
std::error_code check_endpoint_conflicts(const UsbDevice &device) {
    std::array<std::size_t, 256> owner;
    owner.fill(std::numeric_limits<std::size_t>::max());
    for (std::size_t index = 0; index < device.interfaces.size(); ++index) {
        const auto &intf = device.interfaces[index];
        for (const auto &alt_endpoints: intf.endpoints) {
            for (const auto &ep: alt_endpoints) {
                // EP0 由设备级统一处理，不出现在接口端点列表里；防御性跳过
                if (ep.address == 0x00 || ep.address == 0x80) {
                    continue;
                }
                auto &current = owner[ep.address];
                if (current != std::numeric_limits<std::size_t>::max() && current != index) {
                    return make_error_code(ErrorType::ENDPOINT_CONFLICT);
                }
                current = index;
            }
        }
    }
    return {};
}

/// 汇总各功能声明的设备级类信息；显式设置优先，功能之间矛盾时由调用方决定
std::error_code resolve_device_class(const std::vector<std::unique_ptr<VirtualFunction>> &functions,
                                     bool explicit_set, const DeviceClassInfo &explicit_value,
                                     DeviceClassInfo &out) {
    if (explicit_set) {
        out = explicit_value;
        return {};
    }
    std::optional<DeviceClassInfo> declared;
    for (const auto &function: functions) {
        auto value = function->device_class();
        if (!value) {
            continue;
        }
        if (!declared) {
            declared = *value;
            continue;
        }
        if (!(*declared == *value)) {
            return make_error_code(ErrorType::DEVICE_CLASS_CONFLICT);
        }
    }
    out = declared.value_or(DeviceClassInfo{});
    return {};
}

/**
 * @brief 校验功能要求的设备级能力
 *
 * 功能只声明自己需要什么，不绑定具体 handler 子类；builder 在绑定接口前
 * 统一询问 handler。这样自定义 handler 只要覆盖 supports_feature() 就能
 * 和内置功能共存。
 */
std::error_code check_required_features(const std::vector<std::unique_ptr<VirtualFunction>> &functions,
                                        const DeviceHandler &handler) {
    for (const auto &function: functions) {
        for (auto feature: all_device_features) {
            if (function->requires_feature(feature) && !handler.supports_feature(feature)) {
                return make_error_code(ErrorType::DEVICE_FEATURE_UNSUPPORTED);
            }
        }
    }
    return {};
}

} // namespace

VirtualDeviceBuilder::VirtualDeviceBuilder(std::string busid, std::uint16_t vendor_id,
                                           std::uint16_t product_id) :
    busid(std::move(busid)), vendor_id(vendor_id), product_id(product_id) {
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_bus_num(std::uint32_t value) {
    bus_num = value;
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_dev_num(std::uint32_t value) {
    dev_num = value;
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_path(std::filesystem::path value) {
    path = std::move(value);
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_speed(UsbSpeed value) {
    speed = value;
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_device_bcd(Version value) {
    device_bcd = value;
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_configuration_value(std::uint8_t value) {
    configuration_value = value;
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_num_configurations(std::uint8_t value) {
    num_configurations = value;
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_device_class(std::uint8_t class_code,
                                                             std::uint8_t subclass,
                                                             std::uint8_t protocol) {
    device_class_explicit = true;
    device_class = DeviceClassInfo{class_code, subclass, protocol};
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::set_interface_string(std::uint8_t interface_number,
                                                                 std::wstring name) {
    interface_strings.emplace_back(interface_number, std::move(name));
    return *this;
}

VirtualDeviceBuilder &VirtualDeviceBuilder::add(std::unique_ptr<VirtualFunction> function) {
    if (function) {
        functions.push_back(std::move(function));
    }
    return *this;
}

VirtualDeviceBuildResult VirtualDeviceBuilder::build() {
    if (functions.empty()) {
        return {nullptr, make_error_code(ErrorType::INVALID_ARG)};
    }

    // 接口总数是 uint8_t 编号空间的硬上限；功能声明的接口数与模板数
    // 不一致说明功能实现有 bug，尽早报错而不是让后续按编号定位失败
    std::vector<UsbInterface> interfaces;
    for (const auto &function: functions) {
        auto templates = function->make_interfaces(speed);
        if (templates.empty() || templates.size() != function->interface_count()) {
            return {nullptr, make_error_code(ErrorType::INVALID_ARG)};
        }
        interfaces.insert(interfaces.end(), templates.begin(), templates.end());
    }
    if (interfaces.size() > 0xFF) {
        return {nullptr, make_error_code(ErrorType::INVALID_ARG)};
    }

    DeviceClassInfo resolved_class;
    if (auto ec = resolve_device_class(functions, device_class_explicit, device_class, resolved_class)) {
        return {nullptr, ec};
    }

    auto device = UsbDevice::make(busid, vendor_id, product_id, std::move(interfaces), bus_num, dev_num,
                                  resolved_class.class_code, path, speed, device_bcd,
                                  resolved_class.subclass, resolved_class.protocol,
                                  configuration_value, num_configurations);
    device->assign_interface_numbers();

    for (const auto &[interface_number, name]: interface_strings) {
        auto it = std::find_if(device->interfaces.begin(), device->interfaces.end(),
                               [interface_number](const UsbInterface &intf) {
                                   return intf.interface_number == interface_number;
                               });
        if (it == device->interfaces.end()) {
            return {nullptr, make_error_code(ErrorType::INVALID_ARG)};
        }
        it->interface_string = name;
    }

    if (auto ec = check_endpoint_conflicts(*device)) {
        return {nullptr, ec};
    }

    std::shared_ptr<DeviceHandler> core;
    if (device_handler_factory) {
        core = device_handler_factory(*device);
        if (!core) {
            return {nullptr, make_error_code(ErrorType::INVALID_ARG)};
        }
        device->handler = detail::attach_device_handler(*device, core);
    }
    else {
        core = device->with_device_handler<DeviceHandler>();
    }
    auto handler = core;
    if (auto ec = check_required_features(functions, *handler)) {
        return {nullptr, ec};
    }

    std::size_t first_interface_number = 0;
    for (const auto &function: functions) {
        auto ec = attach_function(*device, *function, static_cast<std::uint8_t>(first_interface_number));
        if (ec) {
            return {nullptr, ec};
        }
        first_interface_number += function->interface_count();
    }

    if (auto ec = handler->setup_interface_handlers()) {
        return {nullptr, ec};
    }
    return {device, {}};
}

} // namespace usbipdcpp::device
