#include "usbipdcpp/device/VirtualInterfaceHandler.h"

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/device/DeviceHandler.h"

namespace usbipdcpp::device {

void VirtualInterfaceHandler::notify_in_ready(std::uint8_t address) {
    if (device_handler != nullptr) {
        device_handler->notify_in_ready(address);
    }
}

void VirtualInterfaceHandler::notify_out_ready(std::uint8_t address) {
    if (device_handler != nullptr) {
        device_handler->notify_out_ready(address);
    }
}

void VirtualInterfaceHandler::notify_control_ready() {
    if (device_handler != nullptr) {
        device_handler->notify_control_ready();
    }
}

void VirtualInterfaceHandler::report_endpoint_stall(std::uint8_t address) {
    if (device_handler != nullptr) {
        device_handler->report_endpoint_stall(address, this);
    }
}

bool VirtualInterfaceHandler::is_endpoint_halted(std::uint8_t address) const {
    return device_handler != nullptr && device_handler->is_endpoint_halted(address);
}

std::error_code VirtualInterfaceHandler::register_strings(StringPool &pool) {
    string_pool = &pool;
    // 索引 0 保留给 Language ID；0 也表示还没登记，重复 setup 不重复占索引
    if (string_interface == 0) {
        auto index = pool.try_new_string(interface_string_to_register());
        if (!index) {
            return make_error_code(ErrorType::STRING_POOL_FULL);
        }
        string_interface = *index;
    }
    return {};
}

StringPool &VirtualInterfaceHandler::get_string_pool() const {
    return *string_pool;
}

std::wstring VirtualInterfaceHandler::get_string_interface() const {
    if (!string_pool || string_interface == 0) {
        return interface_string_to_register();
    }
    if (auto value = get_string_pool().get_string(string_interface)) {
        return *value;
    }
    return interface_string_to_register();
}

} // namespace usbipdcpp::device
