#include "ImportedDeviceState.h"

namespace usbipdcpp::usbip::detail {

void ImportedDeviceState::assign(const std::string &id, std::shared_ptr<UsbDevice> device,
                                 std::shared_ptr<UrbExecutor> handler) {
    std::unique_lock lock(mutex_);
    id_ = id;
    device_ = std::move(device);
    handler_ = std::move(handler);
}

void ImportedDeviceState::reset_all() {
    std::unique_lock lock(mutex_);
    id_.reset();
    device_.reset();
    handler_.reset();
}

void ImportedDeviceState::reset_connection() {
    std::unique_lock lock(mutex_);
    id_.reset();
    device_.reset();
}

} // namespace usbipdcpp::usbip::detail
