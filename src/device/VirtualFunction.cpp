#include "usbipdcpp/device/VirtualFunction.h"

#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"

namespace usbipdcpp::device {

namespace {

/// 按 interface_number 连续定位 count 个接口，按下标对应编号偏移填入 out。
/// 重复的 interface_number 无法确定路由目标，按参数错误处理。
std::error_code locate_function_interfaces(UsbDevice &device, std::uint8_t first_interface_number,
                                           std::size_t count, std::vector<UsbInterface *> &out) {
    if (count == 0 || count > 0xFF) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    const auto first = static_cast<std::uint16_t>(first_interface_number);
    const auto last = first + count - 1;
    if (last > 0xFF) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    out.assign(count, nullptr);
    for (auto &intf: device.interfaces) {
        const auto number = static_cast<std::uint16_t>(intf.interface_number);
        if (number < first || number > last) {
            continue;
        }
        auto &slot = out[number - first];
        if (slot != nullptr) {
            return make_error_code(ErrorType::INVALID_ARG);
        }
        slot = &intf;
    }
    for (const auto *intf: out) {
        if (intf == nullptr) {
            return make_error_code(ErrorType::INVALID_ARG);
        }
    }
    return {};
}

} // namespace

std::shared_ptr<DeviceHandler> ensure_virtual_device_handler(UsbDevice &device) {
    if (!device.handler) {
        return device.with_device_handler<DeviceHandler>();
    }
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device.handler);
    if (!bridge) {
        return {};
    }
    return std::dynamic_pointer_cast<DeviceHandler>(bridge->device_handler());
}

std::error_code attach_function(UsbDevice &device, VirtualFunction &function,
                                std::uint8_t first_interface_number) {
    auto virtual_handler_ptr = ensure_virtual_device_handler(device);
    if (!virtual_handler_ptr) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto &virtual_handler = *virtual_handler_ptr;

    std::vector<UsbInterface *> interfaces;
    if (auto ec = locate_function_interfaces(device, first_interface_number, function.interface_count(),
                                             interfaces)) {
        return ec;
    }
    if (auto ec = function.configure_device_handler(virtual_handler)) {
        return ec;
    }
    if (auto ec = function.bind_interfaces(virtual_handler, interfaces, virtual_handler.get_speed())) {
        return ec;
    }
    if (auto iad = function.interface_association()) {
        // IAD 覆盖的接口数必须等于功能接口数：数量对不上说明功能声明的
        // 描述符和实际接口拓扑不一致，主机驱动会绑错接口组
        if (iad->bInterfaceCount != function.interface_count()) {
            return make_error_code(ErrorType::INVALID_ARG);
        }
        return virtual_handler.add_interface_association(first_interface_number, *iad);
    }
    return {};
}

} // namespace usbipdcpp::device
