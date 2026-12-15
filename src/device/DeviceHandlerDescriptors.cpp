#include "usbipdcpp/device/DeviceHandler.h"

#include <algorithm>
#include <array>
#include <cstring>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/utils/utils.h"
#include "DeviceHandlerInternal.h"

namespace usbipdcpp::device {

using namespace usbipdcpp;
using namespace detail;

namespace {

/// 设备配置的额定电流（mA）。USB 2.0 与 USB 3.0 的 bMaxPower 单位不同，
/// 但描述的是同一个额定功率，换速度只换单位
constexpr std::uint16_t DEVICE_MAX_POWER_MA = 500;
/// USB 2.0 §9.6.3 Table 9-10：bMaxPower 以 2mA 为单位
constexpr std::uint16_t USB2_MAX_POWER_UNIT_MA = 2;
/// USB 3.0 §9.6.3 Table 9-15：SuperSpeed 下 bMaxPower 以 8mA 为单位
constexpr std::uint16_t USB3_MAX_POWER_UNIT_MA = 8;

/**
 * @brief 描述符写入器：只向调用方缓冲写能放下的前缀，同时记录完整长度
 *
 * 枚举时主机经常先用很短的 wLength（例如 9 字节）读取配置描述符头，
 * 但设备必须返回完整的 wTotalLength（USB 2.0 §9.6.3 Table 9-10 的
 * wTotalLength 是 2 字节）。写入器把“已写”和“需要写”分开，避免为了
 * 知道总长而先分配一整份描述符。
 */
class DescriptorWriter {
public:
    explicit DescriptorWriter(std::span<std::uint8_t> out) : out_(out) {
    }

    /// 完整描述符长度（可能大于 out_.size()）
    [[nodiscard]] std::size_t size() const noexcept {
        return required_;
    }

    /// 还能直接写的区域；已溢出时返回空
    [[nodiscard]] std::span<std::uint8_t> remaining() const noexcept {
        const auto offset = std::min(required_, out_.size());
        return out_.subspan(offset);
    }

    /// 跳过 n 字节（用于 handler 已直接写入 remaining() 的类描述符）
    void advance(std::size_t n) noexcept {
        required_ += n;
    }

    /**
     * @brief 追加字节
     * @param data 源数据
     * @param length 字节数
     */
    void append_bytes(const void *data, std::size_t length) noexcept {
        if (length != 0 && required_ < out_.size()) {
            const auto writable = std::min(length, out_.size() - required_);
            std::memcpy(out_.data() + required_, data, writable);
        }
        required_ += length;
    }

private:
    std::span<std::uint8_t> out_;
    std::size_t required_ = 0;
};

/**
 * @brief 设备描述符应上报的 bcdUSB
 * @param speed 设备速度
 * @param version 构造时配置的 USB 版本
 * @return BCD 版本；USB 3.0 §9.6.1 规定 SuperSpeed 能力设备的 bcdUSB 必须为 0300H
 */
std::uint16_t effective_bcd_usb(UsbSpeed speed, const Version &version) {
    auto bcd = static_cast<std::uint16_t>(version);
    if (is_superspeed(speed) && bcd < 0x0300) {
        return 0x0300;
    }
    return bcd;
}

/**
 * @brief 把额定电流编码成 bMaxPower 字段
 * @param milliamps 额定电流（mA）
 * @param unit_ma bMaxPower 的单位（mA/LSB，按速度取 2 或 8）
 * @return bMaxPower；向上取整，避免低报电流
 */
constexpr std::uint8_t encode_max_power(std::uint16_t milliamps, std::uint16_t unit_ma) {
    return static_cast<std::uint8_t>((milliamps + unit_ma - 1) / unit_ma);
}

/**
 * @brief SuperSpeed 下端点描述符的 wMaxPacketSize
 * @param endpoint 端点
 * @return USB 3.0 §9.6.6 Table 9-18 规定的合法值：Bulk 固定 1024；
 *         Interrupt/Isochronous 在 bMaxBurst 大于 0 时固定 1024（规范原文
 *         "shall be set to 1024 if this endpoint defines a value in the
 *         bMaxBurst field greater than zero"，不是可选项），bMaxBurst 为 0
 *         时沿用声明值（上限 1024）；Control 固定 512
 */
std::uint16_t superspeed_max_packet_size(const UsbEndpoint &endpoint) {
    switch (static_cast<EndpointAttributes>(endpoint.attributes & 0x03)) {
        case EndpointAttributes::Bulk:
            return 1024;
        case EndpointAttributes::Interrupt:
        case EndpointAttributes::Isochronous:
            if (endpoint.max_burst > 0) {
                return 1024;
            }
            return std::min<std::uint16_t>(endpoint.max_packet_size, 1024);
        case EndpointAttributes::Control:
            return 512;
    }
    return endpoint.max_packet_size;
}

/**
 * @brief 构造端点的 SuperSpeed Endpoint Companion 描述符（USB 3.0 §9.6.7 Table 9-20）
 * @param endpoint 端点
 * @param max_packet_size 该端点最终上报的 wMaxPacketSize
 * @return 6 字节伴随描述符
 */
SsEndpointCompanionDesc make_ss_endpoint_companion(const UsbEndpoint &endpoint, std::uint16_t max_packet_size) {
    const auto type = static_cast<EndpointAttributes>(endpoint.attributes & 0x03);
    // Control 端点的 bMaxBurst 必须为 0；其他端点合法范围 0..15，超范围按上限处理
    std::uint8_t max_burst = 0;
    if (type != EndpointAttributes::Control) {
        max_burst = std::min<std::uint8_t>(endpoint.max_burst, 15);
    }
    // bmAttributes：Bulk 是 MaxStreams（本库不支持 stream，恒 0）、Isochronous
    // 是 Mult（每个服务间隔额外的包数，恒 0）、Control/Interrupt 全部保留为 0
    constexpr std::uint8_t companion_attributes = 0;
    // wBytesPerInterval 只对周期性端点有效：上限是 (bMaxBurst+1) 个包，
    // Mult 恒 0 时即 (bMaxBurst+1)*wMaxPacketSize；Bulk 必须为 0。
    // USB 3.0 §9.6.7 Table 9-20 只把它定义为每个服务间隔的总字节数，
    // 没有额外的 3072 上限（Linux usb_parse_endpoint 用的也是同一公式）
    std::uint16_t bytes_per_interval = 0;
    if (type == EndpointAttributes::Interrupt || type == EndpointAttributes::Isochronous) {
        bytes_per_interval = static_cast<std::uint16_t>((static_cast<std::uint32_t>(max_burst) + 1) *
                                                        max_packet_size);
    }
    return SsEndpointCompanionDesc{0x06, static_cast<std::uint8_t>(DescriptorType::SsEndpointCompanion), max_burst,
                                   companion_attributes, bytes_per_interval};
}

/// 配置描述符里某个端点应上报的 wMaxPacketSize
/// - SuperSpeed：Bulk 固定 1024，Interrupt/Iso 受 bMaxBurst 影响（USB 3.0 §9.6.6）
/// - Full/Low：按 USB 2.0 端点类型上限收敛，用于 other_speed 描述符
std::uint16_t configuration_max_packet_size(const UsbEndpoint &endpoint, UsbSpeed speed) {
    if (is_superspeed(speed)) {
        return superspeed_max_packet_size(endpoint);
    }
    if (speed == UsbSpeed::Full || speed == UsbSpeed::Low) {
        const auto limit = max_packet_size_limit(speed, static_cast<EndpointAttributes>(endpoint.attributes & 0x03));
        return std::min(endpoint.max_packet_size, limit);
    }
    return endpoint.max_packet_size;
}
} // namespace

std::size_t DeviceHandler::copy_other_speed_descriptor(std::span<std::uint8_t> out,
                                                       std::uint32_t *p_status) const {
    // USB 2.0 §9.6.4：other_speed_configuration 只由高速能力设备提供；
    // 内容按另一速度（全速）生成，bDescriptorType 改为 OTHER_SPEED_CONFIGURATION
    if (static_cast<UsbSpeed>(handle_device.speed) != UsbSpeed::High) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }
    const auto required = copy_configuration_descriptor_for_speed(out, UsbSpeed::Full);
    if (out.size() >= 2) {
        out[1] = static_cast<std::uint8_t>(DescriptorType::OtherSpeedConfiguration);
    }
    return required;
}

std::size_t DeviceHandler::copy_descriptor(std::uint8_t type, std::uint8_t index,
                                           std::span<std::uint8_t> out, std::uint32_t *p_status) const {
    *p_status = 0;
    switch (static_cast<DescriptorType>(type)) {
        case DescriptorType::Device:
            return copy_device_descriptor(out);
        case DescriptorType::Configuration:
            return copy_configuration_descriptor(out);
        case DescriptorType::DeviceQualifier:
            return copy_device_qualifier_descriptor(out, p_status);
        case DescriptorType::BOS:
            return copy_bos_descriptor(out, p_status);
        case DescriptorType::String:
            // 控制路径会单独处理字符串并使用 wIndex 作为 Language ID；
            // 这里保留默认语言，供内部调用
            return copy_string_descriptor(index, get_string_language_id(), out, p_status);
        case DescriptorType::OtherSpeedConfiguration:
            return copy_other_speed_descriptor(out, p_status);
        default:
            return copy_custom_descriptor(type, index, out, p_status);
    }
}
std::size_t DeviceHandler::copy_device_descriptor(std::span<std::uint8_t> out) const {
    auto speed = static_cast<UsbSpeed>(handle_device.speed);
    // USB 3.0 §9.6.1：SuperSpeed 下 bMaxPacketSize0 是指数编码，唯一合法值
    // 为 9（512 字节）；USB 2.0 下该字段是实际字节数
    auto max_packet_size0 = (speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus)
                                    ? std::uint8_t{9}
                                    : static_cast<std::uint8_t>(handle_device.ep0_in.max_packet_size);
    DescriptorWriter writer(out);
    DeviceDesc{0x12, static_cast<std::uint8_t>(DescriptorType::Device),
               effective_bcd_usb(speed, usb_version), // bcdUSB
               handle_device.device_class, handle_device.device_subclass, handle_device.device_protocol,
               max_packet_size0, // bMaxPacketSize0
               handle_device.vendor_id, handle_device.product_id,
               static_cast<std::uint16_t>(handle_device.device_bcd), // bcdDevice：整个 BCD 值按小端序列化
               string_manufacturer_value, string_product_value, string_serial_value, handle_device.num_configurations}
            .append_to(writer);
    return writer.size();
}

std::size_t DeviceHandler::copy_bos_descriptor(std::span<std::uint8_t> out,
                                                std::uint32_t *p_status) const {
    // USB 3.0 §9.2.6.6：bcdUSB >= 0x0210 的设备才要求支持 BOS。更低版本设备
    // 收到 GET_DESCRIPTOR(BOS) 属于对设备不存在的描述符请求，按规范回 STALL
    auto speed = static_cast<UsbSpeed>(handle_device.speed);
    if (effective_bcd_usb(speed, usb_version) < 0x0210) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }
    bool superspeed = is_superspeed(speed);
    // BOS 头 (5) + USB 2.0 Extension (7)，SuperSpeed 再加设备能力 (10)
    DescriptorWriter writer(out);
    BosHeaderDesc{0x05, static_cast<std::uint8_t>(DescriptorType::BOS),
                  static_cast<std::uint16_t>(superspeed ? 22 : 12),
                  static_cast<std::uint8_t>(superspeed ? 2 : 1)}
            .append_to(writer);
    BosUsb20ExtCapDesc{0x07,
                       0x10, // bDescriptorType: DEVICE CAPABILITY
                       0x02, // bDevCapabilityType: USB 2.0 EXTENSION
                       // USB 3.0 §9.6.2.1：SuperSpeed 设备的 USB 2.0 Extension
                       // 描述符必须把 bmAttributes bit1（LPM）置 1
                       static_cast<std::uint32_t>(superspeed ? 0x00000002 : 0x00000000)}
            .append_to(writer);
    if (superspeed) {
        // wSpeedsSupported: bit1 Full + bit2 High + bit3 Super（SuperSpeed
        // 设备必须同时支持至少一种 USB 2.0 速度）；bFunctionalitySupport = 3
        // 表示在 SuperSpeed 下功能完整。退出时延按 Table 9-13 取最小非零值
        // （01H / 0001H = 小于 1μs）：0 表示“零时延”，实际链路不可能为零，
        // Linux 在 bU1DevExitLat 与 wU2DevExitLat 同时为 0 时会关闭 LPM
        BosSsCapDesc{0x0A,
                     0x10,     // bDescriptorType: DEVICE CAPABILITY
                     0x03,     // bDevCapabilityType: SUPERSPEED
                     0x00,     // bmAttributes: LTM 关闭
                     0x000E,   // wSpeedsSupported
                     0x03,     // bFunctionalitySupport: SuperSpeed
                     0x01,     // bU1DevExitLat: 小于 1μs
                     0x0001}   // wU2DevExitLat: 小于 1μs
                .append_to(writer);
    }
    return writer.size();
}

std::size_t DeviceHandler::copy_configuration_descriptor(std::span<std::uint8_t> out) const {
    return copy_configuration_descriptor_for_speed(out, static_cast<UsbSpeed>(handle_device.speed));
}

std::size_t DeviceHandler::copy_configuration_descriptor_for_speed(std::span<std::uint8_t> out,
                                                                   UsbSpeed speed) const {
    const bool superspeed = is_superspeed(speed);
    // USB 3.0 §9.6.3 Table 9-15：SuperSpeed 下 bMaxPower 以 8mA 为单位，
    // USB 2.0 以 2mA 为单位（§9.6.3 Table 9-13），同一个额定电流编码不同
    const auto max_power_unit_ma = superspeed ? USB3_MAX_POWER_UNIT_MA : USB2_MAX_POWER_UNIT_MA;
    DescriptorWriter writer(out);
    ConfigHeaderDesc{0x09, static_cast<std::uint8_t>(DescriptorType::Configuration),
                     0x00, // wTotalLength：全部拼接后回填
                     static_cast<std::uint8_t>(handle_device.interfaces.size()), // bNumInterfaces
                     handle_device.configuration_value, // bConfigurationValue
                     string_configuration_value, // iConfiguration
                     // bit7 保留恒 1；bit5 = remote wakeup 能力，必须与
                     // DEVICE_REMOTE_WAKEUP 的 SET_FEATURE 行为一致
                     static_cast<std::uint8_t>(0x80 | (remote_wakeup_supported ? 0x20 : 0x00)),
                     encode_max_power(DEVICE_MAX_POWER_MA, max_power_unit_ma)} // bMaxPower
            .append_to(writer);
    // IAD（接口关联描述符）：多接口功能（RNDIS/UVC 等）在 Windows 上要识别
    // 为复合设备必须有 IAD（对齐内核 gadget 各功能的 *_iad_descriptor）。
    // 功能装配时通过 add_interface_association 登记到设备级；这里在功能首个
    // 接口描述符之前内插（USB 2.0 ECN 要求的位置），并按实际接口号回填
    // bFirstInterface。iFunction 未指定（0）时取首个接口的 iInterface——
    // UVC/UAC 规范要求两者一致，而接口字符串要到 setup_interface_handlers
    // 才分配索引，所以不能要求功能在登记时填好
    for (std::size_t i = 0; i < handle_device.interfaces.size(); i++) {
        auto &intf = handle_device.interfaces[i];
        auto *handler = interface_handlers[i].get();
        if (const auto registered = get_interface_association(intf.interface_number)) {
            registered->append_to(writer);
        }
        else if (handler != nullptr) {
            // 接口类自己声明 IAD（UAC/UVC/ECM/RNDIS），设备级未登记时使用
            if (auto iad = handler->interface_association()) {
                iad->bFirstInterface = intf.interface_number;
                if (iad->iFunction == 0) {
                    iad->iFunction = interface_string_index(intf.interface_number);
                }
                iad->append_to(writer);
            }
        }

        auto num_alts = intf.endpoints.size();
        if (num_alts == 0)
            num_alts = 1; // 至少保证 alt 0 如果没有初始化

        // 无端点接口（如纯控制接口）：alt_endpoints 用空列表，防止 endpoints[0] 越界
        static const std::vector<UsbEndpoint> no_endpoints;
        for (std::size_t alt = 0; alt < num_alts; alt++) {
            auto &alt_endpoints = intf.endpoints.empty()
                                          ? no_endpoints
                                          : (alt < intf.endpoints.size() ? intf.endpoints[alt] : intf.endpoints[0]);
            InterfaceDesc{0x09, static_cast<std::uint8_t>(DescriptorType::Interface),
                          intf.interface_number, // bInterfaceNumber：严格按 interface_number
                          // 语义（多接口设备由装配方手动填写，见 UsbInterface::interface_number）
                          static_cast<std::uint8_t>(alt), // bAlternateSetting
                          static_cast<std::uint8_t>(alt_endpoints.size()), // bNumEndpoints
                          intf.interface_class, // bInterfaceClass
                          intf.interface_subclass, // bInterfaceSubClass
                          intf.interface_protocol, // bInterfaceProtocol
                          interface_string_index(intf.interface_number)} // iInterface
                    .append_to(writer);
            // class-specific 描述符通常描述整个接口、与 alt 无关，默认
            // 只放 alt 0；需要随 alt 变化的类（UAC AS 的格式描述符）通过
            // class_specific_descriptor_in_all_alts() 放行。
            // USB 2.0 §9.6.3 Table 9-10：wTotalLength 是 16 位，配置描述符
            // 总长不受 255 限制；单个描述符的 bLength 才是 1 字节（§9.5）。
            bool all_alts = handler && handler->class_specific_descriptor_in_all_alts();
            if ((alt == 0 || all_alts) && handler != nullptr) {
                // handler 直接写剩余缓冲；返回值是完整长度，超出时 advance
                // 会让写入器进入溢出状态，后续描述符不会再越界写
                writer.advance(handler->copy_class_specific_descriptor(writer.remaining()));
            }
            for (auto &endpoint: alt_endpoints) {
                // USB 3.0 §9.6.6 Table 9-18：SuperSpeed 下 Bulk 的 wMaxPacketSize
                // 固定 1024，Interrupt/Isochronous 在 bMaxBurst 大于 0 时也固定 1024
                auto max_packet_size = configuration_max_packet_size(endpoint, speed);
                EndpointDesc{0x07, static_cast<std::uint8_t>(DescriptorType::Endpoint),
                             endpoint.address, endpoint.attributes, max_packet_size, endpoint.interval}
                        .append_to(writer);

                // USB 3.0 §9.6.5/§9.6.7：SuperSpeed 下每个非 EP0 端点的描述符
                // 后必须紧跟其 Endpoint Companion 描述符，且位于类特定端点
                // 描述符之前（伴随描述符紧跟所属端点描述符）
                if (superspeed && !endpoint.is_ep0()) {
                    make_ss_endpoint_companion(endpoint, max_packet_size).append_to(writer);
                }

                // 端点级类特定描述符由接口 handler 按自己的类规则生成，
                // 设备级基类只负责拼接（不再特判 UAC/UVC）
                if (handler != nullptr) {
                    writer.advance(handler->copy_class_specific_endpoint_descriptor(
                            endpoint, writer.remaining()));
                }
            }
        }
    }
    // USB 2.0 §9.6.3 Table 9-10：wTotalLength 是完整配置（含所有接口、
    // 端点、类和厂商描述符）的长度。主机可能只请求前 9 字节，但这里仍
    // 必须回填完整值，主机随后按它重新读取整份配置
    if (out.size() >= 4) {
        const auto total = static_cast<std::uint16_t>(writer.size());
        out[2] = static_cast<std::uint8_t>(total & 0xFF);
        out[3] = static_cast<std::uint8_t>(total >> 8);
    }
    return writer.size();
}

std::size_t DeviceHandler::copy_string_descriptor(std::uint8_t index, std::uint16_t language_id,
                                                  std::span<std::uint8_t> out,
                                                  std::uint32_t *p_status) const {
    // 操作系统专用字符串（如 MS OS 0xEE）由提供者优先接管
    if (auto special = copy_special_string_descriptor(index, out)) {
        return *special;
    }

    if (index == 0) {
        // USB 2.0 §9.6.7：字符串描述符索引 0 返回支持的 Language ID 列表
        const std::uint16_t langid = get_string_language_id();
        constexpr std::size_t required = 4;
        if (out.size() >= 1) {
            out[0] = 4;
        }
        if (out.size() >= 2) {
            out[1] = static_cast<std::uint8_t>(DescriptorType::String);
        }
        if (out.size() >= 3) {
            out[2] = static_cast<std::uint8_t>(langid & 0xFF);
        }
        if (out.size() >= 4) {
            out[3] = static_cast<std::uint8_t>(langid >> 8);
        }
        return required;
    }

    // USB 2.0 §9.4.3：wIndex 是 Language ID；只支持一种语言，其他 LANGID 回 STALL
    if (language_id != get_string_language_id()) {
        SPDLOG_DEBUG("不支持的字符串 Language ID：0x{:04x}", language_id);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }

    std::size_t required = 0;
    const bool found = string_pool.with_string(index, [&](const std::wstring &string) {
        // bLength 是单字节（USB 2.0 §9.5），最大 255：2 字节描述符头 + 每字符
        // 2 字节 UTF-16，最多 126 个字符。超长必须截断字符数据，否则 bLength
        // 溢出回绕，主机按 bLength 读取会得到与数据长度不一致的描述符
        constexpr std::size_t max_chars = (255 - 2) / 2;
        const auto chars = std::min(string.size(), max_chars);
        required = 2 + chars * 2;
        if (out.size() >= 1) {
            out[0] = static_cast<std::uint8_t>(required);
        }
        if (out.size() >= 2) {
            out[1] = static_cast<std::uint8_t>(DescriptorType::String);
        }
        for (std::size_t i = 0; i < chars; ++i) {
            const auto offset = 2 + i * 2;
            if (offset + 1 >= out.size()) {
                break;
            }
            out[offset] = static_cast<std::uint8_t>(string[i] & 0xFF);
            out[offset + 1] = static_cast<std::uint8_t>((string[i] >> 8) & 0xFF);
        }
    });
    if (!found) {
        SPDLOG_ERROR("非法字符串描述符索引：{}", index);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }
    return required;
}

std::size_t DeviceHandler::copy_device_qualifier_descriptor(std::span<std::uint8_t> out,
                                                            std::uint32_t *p_status) const {
    // USB 2.0 §9.6.2: 高速能力设备用 Device_Qualifier 报告另一速度（全速）
    // 的配置信息；全速/低速设备没有该描述符，收到请求回 STALL
    if (static_cast<UsbSpeed>(handle_device.speed) != UsbSpeed::High) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }
    // 返回全速模式下的设备描述信息（bMaxPacketSize0 等与高速相同）
    // bcdUSB 用 usb_version 的 operator uint16_t() 编码（BCD：major<<8 |
    // minor<<4 | patch），与 device descriptor 一致，不能只拆 minor/major
    // 漏掉 patch。拆成大小端两字节塞进字节数组描述符
    std::uint16_t bcd_usb = usb_version;
    const std::array<std::uint8_t, 10> desc = {
            0x0A,                                                           // bLength
            static_cast<std::uint8_t>(DescriptorType::DeviceQualifier),     // bDescriptorType
            static_cast<std::uint8_t>(bcd_usb & 0x00FF),                    // bcdUSB 低字节
            static_cast<std::uint8_t>(bcd_usb >> 8),                        // bcdUSB 高字节
            handle_device.device_class,                                     // bDeviceClass
            handle_device.device_subclass,                                  // bDeviceSubClass
            handle_device.device_protocol,                                  // bDeviceProtocol
            static_cast<std::uint8_t>(handle_device.ep0_in.max_packet_size), // bMaxPacketSize0 (FS)
            handle_device.num_configurations,                               // bNumConfigurations
            0x00,                                                           // bReserved
    };
    const auto length = std::min(out.size(), desc.size());
    std::copy_n(desc.begin(), length, out.begin());
    return desc.size();
}

std::optional<std::size_t> DeviceHandler::copy_special_string_descriptor(
        std::uint8_t string_index, std::span<std::uint8_t> out) const {
    for (const auto &provider: os_descriptor_providers) {
        if (provider->claims_special_string(string_index)) {
            return provider->special_string(string_index, out);
        }
    }
    return std::nullopt;
}

std::size_t DeviceHandler::copy_custom_descriptor(std::uint8_t type, std::uint8_t index,
                                                  std::span<std::uint8_t> out,
                                                  std::uint32_t *p_status) const {
    (void) type;
    (void) index;
    (void) out;
    // USB 2.0 §9.4.3：设备不支持请求的描述符类型时必须回 Request Error（STALL），
    // 不能留默认 StatusOK 回 0 长度成功应答
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    return 0;
}

} // namespace usbipdcpp::device
