#include "usbipdcpp/device/network_backends/NetworkBackend.h"

#include <utility>

namespace usbipdcpp::device {

NetworkBackend::~NetworkBackend() = default;

void NetworkBackend::reset() {
}

void NetworkBackend::set_send_to_host(std::function<void(const std::uint8_t *, std::size_t)> callback) {
    std::lock_guard lock(send_to_host_mutex_);
    send_to_host_ = std::move(callback);
}

} // namespace usbipdcpp::device
