#pragma once

// 示例共用的 raw-gadget 端点分配：只有链接了 usbipdcpp_raw_gadget 的示例
// 才包含这个头（CMake 定义 USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET）。
#ifdef USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET

#include <cstdint>
#include <optional>
#include <vector>

#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"

namespace usbipdcpp::example {

/**
 * @brief 查询 UDC 端点并从中分配示例需要的端点地址
 *
 * 固定编号的 UDC（如 dummy_hcd）只接受自己的端点号，所以设备描述里的端点
 * 地址必须先从这里取，不能写死 0x81/0x01。
 */
class RawEndpointAllocator {
public:
    static std::optional<RawEndpointAllocator> create(const raw_gadget::UdcOptions &udc,
                                                      UsbSpeed speed, error_code &ec) {
        auto endpoints = raw_gadget::query_endpoints(udc, speed, ec);
        if (ec) {
            return std::nullopt;
        }
        return RawEndpointAllocator(udc, std::move(endpoints));
    }

    [[nodiscard]] std::optional<std::uint8_t> allocate(EndpointAttributes type, bool in,
                                                       std::uint16_t max_packet) {
        return pool_.allocate(type, in, max_packet);
    }

    [[nodiscard]] const raw_gadget::UdcOptions &udc() const noexcept {
        return udc_;
    }

private:
    RawEndpointAllocator(const raw_gadget::UdcOptions &udc, std::vector<raw_gadget::EndpointInfo> endpoints) :
        udc_(udc), pool_(std::move(endpoints)) {
    }

    raw_gadget::UdcOptions udc_;
    raw_gadget::EndpointPool pool_;
};

} // namespace usbipdcpp::example

#endif
