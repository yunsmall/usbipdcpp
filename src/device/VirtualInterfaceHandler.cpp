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

StringPool &VirtualInterfaceHandler::get_string_pool() const {
    return *string_pool;
}

} // namespace usbipdcpp::device
