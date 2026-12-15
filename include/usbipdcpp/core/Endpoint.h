#pragma once

#include "usbipdcpp/core/constant.h"

#include <cstdint>

namespace usbipdcpp {

/// 根据 USB 速度和端点类型返回总线允许的最大包大小（字节）
constexpr std::uint16_t max_packet_size_limit(UsbSpeed speed, EndpointAttributes type) {
    switch (speed) {
        case UsbSpeed::Low:
            if (type == EndpointAttributes::Interrupt || type == EndpointAttributes::Control)
                return 8;
            return 0; // 低速不支持 Bulk/Isochronous
        case UsbSpeed::Full:
            switch (type) {
                case EndpointAttributes::Control:
                    return 64;
                case EndpointAttributes::Interrupt:
                    return 64;
                case EndpointAttributes::Bulk:
                    return 64;
                case EndpointAttributes::Isochronous:
                    return 1023;
            }
        case UsbSpeed::High:
            [[fallthrough]];
        // Wireless USB 1.0 与高速同为 480Mbps，EP0 包大小一致
        case UsbSpeed::Wireless:
            switch (type) {
                case EndpointAttributes::Control:
                    return 64;
                case EndpointAttributes::Interrupt:
                    return 1024;
                case EndpointAttributes::Bulk:
                    return 512;
                case EndpointAttributes::Isochronous:
                    return 1024;
            }
        case UsbSpeed::Super:
            [[fallthrough]];
        case UsbSpeed::SuperPlus:
            switch (type) {
                case EndpointAttributes::Control:
                    return 512;
                case EndpointAttributes::Isochronous:
                    [[fallthrough]];
                case EndpointAttributes::Interrupt:
                    [[fallthrough]];
                case EndpointAttributes::Bulk:
                    return 1024;
            }
        default:
            return 0;
    }
}

/// EP0 控制传输最大包大小
constexpr std::uint16_t ep0_max_packet_size(UsbSpeed speed) {
    return max_packet_size_limit(speed, EndpointAttributes::Control);
}

struct UsbEndpoint {
    enum Direction { In, Out };

    std::uint8_t address = 0;
    std::uint8_t attributes = 0;
    std::uint16_t max_packet_size = 0;
    std::uint8_t interval = 0;
    /// SuperSpeed Endpoint Companion 的 bMaxBurst（0 = 每个 burst 1 个包）；
    /// USB 2.0 设备忽略该字段（USB 3.0 §9.6.7 Table 9-20）
    std::uint8_t max_burst = 0;

    bool operator==(const UsbEndpoint &other) const = default;


    [[nodiscard]] Direction direction() const {
        // 高位为1则是输入
        if ((address & 0b10000000) != 0) {
            return Direction::In;
        }
        else {
            return Direction::Out;
        }
    }

    [[nodiscard]] bool is_in() const {
        return direction() == Direction::In;
    }

    [[nodiscard]] bool is_out() const {
        return direction() == Direction::Out;
    }

    [[nodiscard]] bool is_ep0() const {
        return (address & 0x7F) == 0;
    }

    static UsbEndpoint get_ep0_in(std::uint16_t max_packet_size) {
        return {.address = 0x80, // IN 端点，方向位为 1
                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Control),
                .max_packet_size = max_packet_size,
                .interval = 0};
    }

    static UsbEndpoint get_ep0_in(UsbSpeed speed) {
        return get_ep0_in(ep0_max_packet_size(speed));
    }

    static UsbEndpoint get_ep0_out(std::uint16_t max_packet_size) {
        return {.address = 0x00, // OUT 端点，方向位为 0
                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Control),
                .max_packet_size = max_packet_size,
                .interval = 0};
    }

    static UsbEndpoint get_ep0_out(UsbSpeed speed) {
        return get_ep0_out(ep0_max_packet_size(speed));
    }
};

} // namespace usbipdcpp
