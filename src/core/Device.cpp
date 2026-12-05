#include "usbipdcpp/core/Device.h"

#include <ranges>

#include "usbipdcpp/core/handler/DeviceHandler.h"

using namespace usbipdcpp;

std::optional<std::pair<usbipdcpp::UsbEndpoint, std::optional<usbipdcpp::UsbInterface>>>
usbipdcpp::UsbDevice::find_ep(std::uint8_t ep) {
    if (ep == ep0_in.address) {
        // SPDLOG_INFO("找到端口0{}", ep);
        return std::make_pair(ep0_in, std::nullopt);
    }
    else if (ep == ep0_out.address) {
        return std::make_pair(ep0_out, std::nullopt);
    }
    else {
        for (auto &intf: interfaces) {
            auto &cur_eps = intf.current_endpoints();
            for (auto &endpoint: cur_eps) {
                if (endpoint.address == ep) {
                    return std::make_pair(endpoint, std::make_optional(intf));
                }
            }
        }
    }
    return std::nullopt;
}
