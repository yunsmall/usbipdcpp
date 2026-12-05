#pragma once

#include <cstdint>
#include <array>
#include <sstream>

#include "usbipdcpp/transport/usbip/network.h"
#include "usbipdcpp/core/constant.h"

namespace usbipdcpp {
struct SetupPacket {

    std::uint8_t request_type;
    std::uint8_t request;
    std::uint16_t value;
    std::uint16_t index;
    std::uint16_t length;

    using array_storage = array_data_type<8>;

    //转成小端
    [[nodiscard]] array_storage to_bytes() const {
        array_storage result;

        result[0] = request_type;
        result[1] = request;

        //小端，低位在低地址
        result[2] = value & 0xFF;
        result[3] = value >> 8;

        result[4] = index & 0xFF;
        result[5] = index >> 8;

        result[6] = length & 0xFF;
        result[7] = length >> 8;

        return result;
    }

    void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
        array_storage setup{};
        data_read_from_socket(sock, ec, setup);
        if (ec) {
            return;
        }
        *this = parse(setup);
    }

    bool operator==(const SetupPacket &other) const = default;

    /**
     * @brief 从字节数组中解析setup包，请万分注意，setup包使用小端序传输
     * @param setup 字节数组
     * @return 解析后的setup包
     */
    static SetupPacket parse(const array_storage &setup) {
        return {
                .request_type = setup[0],
                .request = setup[1],
                .value = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(setup[3]) << 8 | static_cast<std::uint16_t>(setup[2])),
                .index = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(setup[5]) << 8 | static_cast<std::uint16_t>(setup[4])),
                .length = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(setup[7]) << 8 | static_cast<std::uint16_t>(setup[6])),
        };
    }

    [[nodiscard]] std::string to_string() const;

    static constexpr std::uint8_t USB_ENDPOINT_HALT = 0u;
    static constexpr std::uint8_t USB_DEVICE_REMOTE_WAKEUP = 1u;
    static constexpr std::uint8_t USB_DEVICE_TEST_MODE = 2u;
    // USB 3.0 Table 9-6：SuperSpeed 新增的设备级特性选择子
    static constexpr std::uint8_t USB_DEVICE_U1_ENABLE = 48u;
    static constexpr std::uint8_t USB_DEVICE_U2_ENABLE = 49u;
    static constexpr std::uint8_t USB_DEVICE_LTM_ENABLE = 50u;
    // USB 3.0 Table 9-6：接口级特性选择子（Suspend Options 在 wIndex 高字节）
    static constexpr std::uint8_t USB_INTERFACE_FUNCTION_SUSPEND = 0u;

    static constexpr std::uint8_t USB_TYPE_MASK = 0b01100000u;
    static constexpr std::uint8_t USB_RECIP_MASK = 0b00011111u;
    static constexpr std::uint8_t USB_DIR_MASK = 0b10000000u;

    [[nodiscard]] static uint8_t calc_request_type(uint8_t request_type) {
        return (request_type & USB_TYPE_MASK);
    }

    [[nodiscard]] uint8_t calc_request_type() const {
        return calc_request_type(request_type);
    }

    [[nodiscard]] static uint8_t calc_standard_request(uint8_t request) {
        return request;
    }

    [[nodiscard]] uint8_t calc_standard_request() const {
        return calc_standard_request(request);
    }

    [[nodiscard]] uint8_t calc_recipient() const {
        return (request_type & USB_RECIP_MASK);
    }

    [[nodiscard]] bool is_clear_halt_cmd() const {
        // Linux kernel: bRequestType == USB_RECIP_ENDPOINT (0x02)
        // 即 Standard(0x00) + Endpoint(0x02) + OUT(0x00) = 0x02
        // 必须完整检查，不能只看Recip
        return request == static_cast<std::uint8_t>(StandardRequest::ClearFeature) &&
               request_type == static_cast<std::uint8_t>(RequestRecipient::Endpoint) &&
               value == USB_ENDPOINT_HALT;
    }

    [[nodiscard]] bool is_set_interface_cmd() const {
        // Linux kernel: bRequestType == USB_RECIP_INTERFACE (0x01)
        // 即 Standard(0x00) + Interface(0x01) + OUT(0x00) = 0x01
        return request == static_cast<std::uint8_t>(StandardRequest::SetInterface) &&
               request_type == static_cast<std::uint8_t>(RequestRecipient::Interface);
    }

    [[nodiscard]] bool is_set_configuration_cmd() const {
        // Linux kernel: bRequestType == USB_RECIP_DEVICE (0x00)
        // 即 Standard(0x00) + Device(0x00) + OUT(0x00) = 0x00
        return request == static_cast<std::uint8_t>(StandardRequest::SetConfiguration) &&
               request_type == static_cast<std::uint8_t>(RequestRecipient::Device);
    }

    /// 判断控制传输是否为 OUT 方向。`|| !length`：wLength==0 时无数据阶段，
    /// 按 OUT（不发送数据回客户端）处理。与参考项目 usbipd-libusb 的
    /// masking_bogus_flags 判定一致（driver-libusb/stub_rx.c：
    /// `is_out = !(bmRequestType & USB_DIR_IN) || !wLength`）
    [[nodiscard]] bool is_out() const {
        return !(request_type & 0x80) || !length;
    }

    [[nodiscard]] bool is_in() const {
        return !is_out();
    }

    /// 计算带方向位的 ep0 端点地址：OUT 控制传输（主机到设备，含
    /// wLength==0 的无数据阶段）为 0x00，IN（设备到主机）为 0x80。
    /// 当前库内无调用点（保留为公共 API）
    [[nodiscard]] std::uint8_t calc_ep0_address() const {
        if (is_out()) {
            return 0x00;
        }
        else {
            return 0x80;
        }
    }


    [[nodiscard]] bool is_reset_device_cmd() const {
        // Linux kernel: bRequestType == USB_RT_PORT (0x23)
        // 即 Class(0x20) + Other(0x03) + OUT(0x00) = 0x23
        // 必须完整检查bRequestType，不能分开检查Type和Recip而忽略Dir
        if ((request == static_cast<std::uint8_t>(StandardRequest::SetFeature)) &&
            (request_type == (static_cast<std::uint8_t>(RequestType::Class) |
                              static_cast<std::uint8_t>(RequestRecipient::Other))) &&
            (value == static_cast<std::uint8_t>(PortFeat::Reset))) {
            return true;
        }
        return false;
    }
};


static std::ostream &operator<<(std::ostream &os, const SetupPacket &setup) {
    os << "request_type:" << std::hex << static_cast<std::uint32_t>(setup.request_type) << std::endl;
    os << "request:" << std::hex << static_cast<std::uint32_t>(setup.request) << std::endl;
    os << "value:" << std::hex << setup.value << std::endl;
    os << "index:" << std::hex << setup.index << std::endl;
    os << "length:" << std::hex << setup.length;
    return os;
}

inline std::string SetupPacket::to_string() const {
    std::stringstream ss;
    ss << *this;
    return ss.str();
}

static_assert(Serializable<SetupPacket>);

}
