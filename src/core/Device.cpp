#include "usbipdcpp/core/Device.h"

#include <ranges>

#include "usbipdcpp/core/handler/UrbExecutor.h"

using namespace usbipdcpp;

std::optional<std::pair<usbipdcpp::UsbEndpoint, usbipdcpp::UsbInterface *>>
usbipdcpp::UsbDevice::find_ep(std::uint8_t ep) {
    if (ep == ep0_in.address) {
        // SPDLOG_INFO("找到端口0{}", ep);
        return std::make_pair(ep0_in, static_cast<UsbInterface *>(nullptr));
    }
    else if (ep == ep0_out.address) {
        return std::make_pair(ep0_out, static_cast<UsbInterface *>(nullptr));
    }
    else {
        for (auto &intf: interfaces) {
            const auto cur_eps = intf.current_endpoints();
            for (const auto &endpoint: cur_eps) {
                if (endpoint.address == ep) {
                    return std::make_pair(endpoint, &intf);
                }
            }
        }
    }
    return std::nullopt;
}
