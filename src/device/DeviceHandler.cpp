// [CTRL] 等调试日志默认编译期裁掉（TRACE 级别）：排查客户端初始化流程时定义
// USBIPDCPP_STRACE 保留
#ifndef USBIPDCPP_STRACE
    #undef SPDLOG_ACTIVE_LEVEL
    #define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_INFO
#endif

#include "usbipdcpp/device/DeviceHandler.h"

#include <array>
#include <cstring>

#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/utils/utils.h"

namespace usbipdcpp::device {

using namespace usbipdcpp;

namespace {

/// 设备配置的额定电流（mA）。USB 2.0 与 USB 3.0 的 bMaxPower 单位不同，
/// 但描述的是同一个额定功率，换速度只换单位
constexpr std::uint16_t DEVICE_MAX_POWER_MA = 500;
/// USB 2.0 §9.6.3 Table 9-10：bMaxPower 以 2mA 为单位
constexpr std::uint16_t USB2_MAX_POWER_UNIT_MA = 2;
/// USB 3.0 §9.6.3 Table 9-15：SuperSpeed 下 bMaxPower 以 8mA 为单位
constexpr std::uint16_t USB3_MAX_POWER_UNIT_MA = 8;

/// GET_STATUS(Device) 状态位（USB 3.0 §9.4.5 Figure 9-5）
constexpr std::uint16_t DEVICE_STATUS_REMOTE_WAKEUP = 0x0002;
constexpr std::uint16_t DEVICE_STATUS_U1_ENABLE = 0x0004;
constexpr std::uint16_t DEVICE_STATUS_U2_ENABLE = 0x0008;
constexpr std::uint16_t DEVICE_STATUS_LTM_ENABLE = 0x0010;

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
 * @brief 设备是否工作在 SuperSpeed（含 SuperSpeedPlus）
 * @param speed 设备速度
 * @return SuperSpeed 返回 true
 */
constexpr bool is_superspeed(UsbSpeed speed) {
    return speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus;
}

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

std::error_code DeviceHandler::setup_interface_handlers() {
    // handler 数量必须与接口数量一致，否则配置描述符与端点路由会错位
    if (interface_handlers.size() != handle_device.interfaces.size()) {
        SPDLOG_ERROR("接口 handler 数量 {} 与接口数量 {} 不一致", interface_handlers.size(),
                     handle_device.interfaces.size());
        return make_error_code(ErrorType::INVALID_ARG);
    }

    // 接口号必须唯一：重复会让下面的 interface_number_handlers 静默覆盖，
    // 并生成重复 bInterfaceNumber 的非法配置描述符。低层创建路径
    // （UsbDevice::make + with_handler）需要先调用 assign_interface_numbers()
    std::array<bool, 256> seen{};
    for (std::size_t index = 0; index < handle_device.interfaces.size(); ++index) {
        const auto number = handle_device.interfaces[index].interface_number;
        if (seen[number]) {
            SPDLOG_ERROR("接口号 {} 重复（接口下标 {}）：多接口虚拟设备请先调用 assign_interface_numbers()",
                         number, index);
            return make_error_code(ErrorType::INTERFACE_NUMBER_CONFLICT);
        }
        seen[number] = true;
    }

    // 建立端点/接口号 → handler 的直接索引表。端点数据面由本 handler
    // 直接分发给 VirtualInterfaceHandler，不再经过接口级 TransferOperator。
    endpoint_handlers = EndpointArray<VirtualInterfaceHandler *>{};
    interface_number_handlers.fill(nullptr);
    for (std::size_t index = 0; index < interface_handlers.size(); ++index) {
        auto &intf = handle_device.interfaces[index];
        auto *virtual_handler = interface_handlers[index].get();
        if (!virtual_handler) {
            SPDLOG_ERROR("接口 {} 没有绑定 handler", index);
            return make_error_code(ErrorType::INVALID_ARG);
        }
        virtual_handler->set_device_handler(static_cast<DeviceHandler *>(this));
        virtual_handler->set_interface_number(intf.interface_number);
        // 接口所需的字符串（iInterface、MAC 等）在这里登记进设备字符串池；
        // 池满时返回错误（不再抛异常，MCU 构建可用 -fno-exceptions）
        if (auto ec = virtual_handler->register_strings(string_pool)) {
            return ec;
        }
        // URB 传输桥才需要端点操作器；DCD 直接走端点回调，不创建操作器，
        // 避免 MCU 为用不到的传输池付出内存
        TransferOperator *endpoint_operator = nullptr;
        if (hooks.endpoint_operator != nullptr) {
            endpoint_operator = virtual_handler->get_transfer_operator();
            if (endpoint_operator == nullptr) {
                if (default_interface_operators.size() != interface_handlers.size()) {
                    default_interface_operators.resize(interface_handlers.size());
                }
                if (!default_interface_operators[index]) {
                    default_interface_operators[index] = std::make_unique<GenericTransferOperator>();
                }
                endpoint_operator = default_interface_operators[index].get();
            }
        }
        for (auto &alt_eps: intf.endpoints) {
            for (auto &ep: alt_eps) {
                auto *&slot = endpoint_handlers[ep.address];
                // 同一地址只能有一个归属：不同接口声明同一端点时无法决定
                // 数据面路由给谁，必须在装配阶段拒绝（同接口不同 alt 复用
                // 同一地址是合法的，handler 相同）
                if (slot != nullptr && slot != virtual_handler) {
                    SPDLOG_ERROR("端点 0x{:02x} 被多个接口 handler 占用", ep.address);
                    return make_error_code(ErrorType::ENDPOINT_CONFLICT);
                }
                slot = virtual_handler;
                if (endpoint_operator != nullptr) {
                    hooks.endpoint_operator(hooks.context, ep.address, endpoint_operator);
                }
            }
        }
        interface_number_handlers[intf.interface_number] = virtual_handler;
        if (auto ec = virtual_handler->on_setup_interface_handlers()) {
            return ec;
        }
    }
    // 设备类要求的 MS OS 描述符（如 RNDIS 的 Compatible ID）在装配阶段自动
    // 启用；调用方之后仍可显式覆盖
    if (!ms_os_provider) {
        for (const auto &slot: interface_handlers) {
            if (auto descriptor = slot->required_ms_os_descriptor()) {
                set_ms_os_descriptor(std::move(*descriptor));
                break;
            }
        }
    }
    interface_valid = true;
    return {};
}

std::error_code DeviceHandler::add_interface_association(std::uint8_t first_interface_number,
                                                                 IadDesc descriptor) {
    // IAD 是固定 8 字节描述符，覆盖至少一个接口；数量为 0 或长度不对说明
    // 调用方传入了非 IadDesc::make 构造的脏数据
    if (descriptor.bLength != 8 || descriptor.bInterfaceCount == 0) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    const auto first = static_cast<std::uint16_t>(first_interface_number);
    const auto last = first + descriptor.bInterfaceCount - 1;
    if (last > 0xFF) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    // 覆盖范围内每个接口号都必须真实存在：IAD 指向不存在的接口，主机
    // 驱动会按错误的接口组绑定
    for (std::uint16_t number = first; number <= last; ++number) {
        if (!find_interface_by_number(number)) {
            return make_error_code(ErrorType::INVALID_ARG);
        }
    }
    for (const auto &assoc: interface_associations) {
        const auto assoc_first = static_cast<std::uint16_t>(assoc.first_interface_number);
        const auto assoc_last = assoc_first + assoc.descriptor.bInterfaceCount - 1;
        if (first <= assoc_last && assoc_first <= last) {
            return make_error_code(ErrorType::INTERFACE_ASSOCIATION_CONFLICT);
        }
    }
    interface_associations.push_back(InterfaceAssociation{first_interface_number, descriptor});
    return {};
}

std::optional<IadDesc> DeviceHandler::get_interface_association(
        std::uint8_t first_interface_number) const {
    for (const auto &assoc: interface_associations) {
        if (assoc.first_interface_number != first_interface_number) {
            continue;
        }
        auto iad = assoc.descriptor;
        iad.bFirstInterface = first_interface_number;
        for (const auto &intf: handle_device.interfaces) {
            if (intf.interface_number == first_interface_number) {
                // iFunction 未显式指定时取功能首个接口的 iInterface：UVC/UAC
                // 规范要求两者一致，而字符串索引要到 setup_interface_handlers
                // 才分配，所以在这里（生成描述符时）现取
                if (iad.iFunction == 0) {
                    if (auto *handler = handler_for_interface(intf.interface_number)) {
                        iad.iFunction = handler->get_string_interface_value();
                    }
                }
                break;
            }
        }
        return iad;
    }
    return std::nullopt;
}

void DeviceHandler::change_device_ep0_max_size_by_speed() {
    auto speed = static_cast<UsbSpeed>(handle_device.speed);
    switch (speed) {
        case UsbSpeed::Unknown: {
            SPDLOG_WARN("Unknown device speed");
            [[fallthrough]];
        }
        case UsbSpeed::Low: {
            handle_device.ep0_in.max_packet_size = 8;
            handle_device.ep0_out.max_packet_size = 8;
            break;
        }
        case UsbSpeed::Full:
        case UsbSpeed::High:
        case UsbSpeed::Wireless:
            handle_device.ep0_in.max_packet_size = 64;
            handle_device.ep0_out.max_packet_size = 64;
            break;
        case UsbSpeed::Super:
        case UsbSpeed::SuperPlus: {
            // USB 3.x 的 EP0 最大包固定 512 字节。设备描述符的
            // bMaxPacketSize0 字段对 SuperSpeed 用指数编码（9），见
            // get_device_descriptor；这里存实际字节数供内部使用
            handle_device.ep0_in.max_packet_size = 512;
            handle_device.ep0_out.max_packet_size = 512;
            break;
        }
        default: {
            SPDLOG_WARN("invalid speed value");
            break;
        }
    }
}

std::uint8_t DeviceHandler::request_get_configuration(std::uint32_t *p_status) {
    // USB 2.0 §9.4.2：未配置（Address 状态）返回 0，Configured 状态返回当前
    // bConfigurationValue。不能返回 handle_device.configuration_value——那是
    // 描述符里声明的配置值，SET_CONFIGURATION(0) 后设备实际处于未配置状态
    *p_status = 0;
    return current_configuration;
}

void DeviceHandler::request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
    // DEVICE_REMOTE_WAKEUP 只在配置描述符声明支持（bmAttributes bit5）时存在；
    // 清除运行时状态位。不声明支持时按规范回 STALL
    if (feature_selector == SetupPacket::USB_DEVICE_REMOTE_WAKEUP && remote_wakeup_supported) {
        device_status &= ~DEVICE_STATUS_REMOTE_WAKEUP;
        *p_status = 0;
        return;
    }
    // USB 3.0 §9.4.9 Note：U1_Enable/U2_Enable 只有 Configured 状态才处理；
    // 其他状态按 Request Error 处理。LTM 未在 BOS 里声明能力（bmAttributes
    // bit1 = 0），SET/CLEAR_FEATURE(LTM_ENABLE) 一律 STALL
    if (feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ||
        feature_selector == SetupPacket::USB_DEVICE_U2_ENABLE) {
        if (is_superspeed(get_speed()) && current_configuration != 0) {
            auto bit = feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ? DEVICE_STATUS_U1_ENABLE
                                                                             : DEVICE_STATUS_U2_ENABLE;
            device_status &= static_cast<std::uint16_t>(~bit);
            *p_status = 0;
            return;
        }
    }
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
}

std::uint16_t DeviceHandler::request_get_status(std::uint32_t *p_status) {
    // USB 3.0 §9.4.5 Figure 9-5：bit0 self-powered、bit1 remote wakeup、
    // bit2 U1 Enable、bit3 U2 Enable、bit4 LTM Enable，其余保留为 0
    *p_status = 0;
    return device_status;
}

void DeviceHandler::request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
    if (feature_selector == SetupPacket::USB_DEVICE_REMOTE_WAKEUP && remote_wakeup_supported) {
        device_status |= DEVICE_STATUS_REMOTE_WAKEUP;
        *p_status = 0;
        return;
    }
    // USB 3.0 §9.4.9：Configured 状态下主机可以打开 U1/U2；Address 状态下
    // 收到 SetFeature(U1/U2 Enable) 必须回 Request Error
    if (feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ||
        feature_selector == SetupPacket::USB_DEVICE_U2_ENABLE) {
        if (is_superspeed(get_speed()) && current_configuration != 0) {
            auto bit = feature_selector == SetupPacket::USB_DEVICE_U1_ENABLE ? DEVICE_STATUS_U1_ENABLE
                                                                             : DEVICE_STATUS_U2_ENABLE;
            device_status |= bit;
            *p_status = 0;
            return;
        }
    }
    // TEST_MODE 等设备级特性虚拟设备不实现（TEST_MODE 需要主机配合进入
    // 对应测试模式，虚拟设备无物理层可测），按规范回 STALL；LTM_ENABLE
    // 同理，BOS 的 SuperSpeed 能力描述符没有声明 LTM 能力
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
}

void DeviceHandler::request_set_sel(std::span<const std::uint8_t> exit_latencies, std::uint16_t w_value,
                                    std::uint16_t w_index, std::uint32_t *p_status) {
    // USB 3.0 §9.4.12：SET_SEL 是 SuperSpeed 才有的标准请求，USB 2.0 设备
    // 收到按 Request Error 处理（§9.2.7）；wValue/wIndex 必须为 0，wLength 必须为 6
    if (!is_superspeed(get_speed()) || w_value != 0 || w_index != 0 || exit_latencies.size() != 6) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    // 数据阶段按 USB 线格式小端：U1SEL/U1PEL 各 1 字节，U2SEL/U2PEL 各 2 字节
    u1_system_exit_latency = exit_latencies[0];
    u1_device_to_host_latency = exit_latencies[1];
    u2_system_exit_latency = static_cast<std::uint16_t>(exit_latencies[2] |
                                                       (static_cast<std::uint16_t>(exit_latencies[3]) << 8));
    u2_device_to_host_latency = static_cast<std::uint16_t>(exit_latencies[4] |
                                                          (static_cast<std::uint16_t>(exit_latencies[5]) << 8));
    *p_status = 0;
}

void DeviceHandler::request_set_isoch_delay(std::uint16_t delay_ns, std::uint32_t *p_status) {
    // USB 3.0 §9.4.11：SET_ISOCH_DELAY 是 SuperSpeed 才有的标准请求
    if (!is_superspeed(get_speed())) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    isoch_delay_ns.store(delay_ns, std::memory_order_relaxed);
    *p_status = 0;
}

void DeviceHandler::request_set_address(std::uint16_t address, std::uint32_t *status) {
    // 地址由传输后端/控制器处理，这里只记录状态
    address = static_cast<std::uint8_t>(address & 0x7F);
    *status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
}

void DeviceHandler::request_set_configuration(std::uint16_t configuration_value, std::uint32_t *p_status) {
    // USB 2.0 §9.4.7：wValue 只有低字节是配置值
    if ((configuration_value & 0xFF00) != 0) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    const auto value = static_cast<std::uint8_t>(configuration_value & 0xFF);
    if (!apply_configuration(value)) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    current_configuration = value;
    // USB 3.0 §9.4.9：U1/U2/LTM Enable 只在 Configured 状态有效
    device_status &= static_cast<std::uint16_t>(
            ~(DEVICE_STATUS_U1_ENABLE | DEVICE_STATUS_U2_ENABLE | DEVICE_STATUS_LTM_ENABLE));
    *p_status = 0;
}

void DeviceHandler::request_set_descriptor(std::uint8_t desc_type, std::uint8_t desc_index,
                                           std::uint16_t language_id, std::uint16_t descriptor_length,
                                           std::span<const std::uint8_t> descriptor, std::uint32_t *p_status) {
    (void) desc_type;
    (void) desc_index;
    (void) language_id;
    (void) descriptor_length;
    (void) descriptor;
    // 设备不支持 SET_DESCRIPTOR（USB 2.0 §9.4.8 该请求可选）
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
}

void DeviceHandler::set_descriptor(std::uint16_t configuration_value) {
    (void) configuration_value;
}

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

UsbInterface *DeviceHandler::find_interface_by_number(std::uint16_t interface_number) {
    for (auto &intf: handle_device.interfaces) {
        if (intf.interface_number == interface_number) {
            return &intf;
        }
    }
    return nullptr;
}

std::uint8_t DeviceHandler::request_get_interface(std::uint16_t intf, std::uint32_t *p_status) {
    if (handler_for_interface(static_cast<std::uint8_t>(intf & 0xFF)) == nullptr) {
        SPDLOG_ERROR("接口{}不存在或未注册handler，无法处理", intf);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }
    *p_status = 0;
    return alt_setting[intf & 0xFF];
}

void DeviceHandler::request_set_interface(std::uint16_t alternate_setting, std::uint16_t intf,
                                                 std::uint32_t *p_status) {
    if (!apply_alt_setting(static_cast<std::uint8_t>(intf & 0xFF),
                           static_cast<std::uint8_t>(alternate_setting & 0xFF))) {
        SPDLOG_ERROR("接口{}切换 alt {} 失败", intf, alternate_setting);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    // USB/IP 会话按 UsbDevice::find_ep() 查端点，它读的是接口的当前 alt；
    // 不同步的话 alt 1 的等时端点会被当成不存在而静默丢弃
    if (auto *interface = find_interface_by_number(static_cast<std::uint16_t>(intf & 0xFF))) {
        interface->current_altsetting = static_cast<std::uint8_t>(alternate_setting & 0xFF);
    }
    *p_status = 0;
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
                    iad->iFunction = handler->get_string_interface_value();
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
                          (handler ? handler->get_string_interface_value() : std::uint8_t{0})} // iInterface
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

// ====================  设备级接口 ====================

void DeviceHandler::set_hooks(const DeviceHooks &value) noexcept {
    hooks = value;
}

void DeviceHandler::notify_in_ready(std::uint8_t address) {
    if (hooks.in_ready != nullptr) {
        hooks.in_ready(hooks.context, address);
    }
}

void DeviceHandler::notify_out_ready(std::uint8_t address) {
    if (hooks.out_ready != nullptr) {
        hooks.out_ready(hooks.context, address);
    }
}

void DeviceHandler::notify_control_ready() {
    if (hooks.control_ready != nullptr) {
        hooks.control_ready(hooks.context);
    }
}

std::error_code DeviceHandler::add_os_descriptor_provider(
        std::shared_ptr<OsDescriptorProvider> provider) {
    if (!provider) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    for (const auto &existing: os_descriptor_providers) {
        if (existing.get() == provider.get()) {
            return {};
        }
        // 特殊字符串索引是 8 位空间，可以完整检查冲突；厂商请求只能按
        // 实际到达的 Setup 包匹配，登记时无法枚举，按登记顺序优先
        for (std::uint16_t index = 0; index <= 0xFF; ++index) {
            const auto value = static_cast<std::uint8_t>(index);
            if (existing->claims_special_string(value) && provider->claims_special_string(value)) {
                return make_error_code(ErrorType::OS_DESCRIPTOR_CONFLICT);
            }
        }
    }
    os_descriptor_providers.push_back(std::move(provider));
    return {};
}

void DeviceHandler::set_ms_os_descriptor(MsOsDescriptor descriptor) {
    auto provider = std::make_shared<MsOsDescriptorProvider>(std::move(descriptor));
    if (ms_os_provider) {
        const auto it = std::find(os_descriptor_providers.begin(), os_descriptor_providers.end(), ms_os_provider);
        if (it != os_descriptor_providers.end()) {
            *it = provider;
        }
        else {
            os_descriptor_providers.push_back(provider);
        }
    }
    else if (auto ec = add_os_descriptor_provider(provider)) {
        // setter 没有错误返回；冲突说明另一个 OS 提供者占用了 0xEE，
        // 此时保留原提供者，不能让 MS OS 覆盖别人的探测串
        SPDLOG_ERROR("MS OS 描述符登记失败：{}", ec.message());
        return;
    }
    ms_os_provider = std::move(provider);
}

bool DeviceHandler::supports_feature(DeviceFeature feature) const {
    // 基类持有 MS OS 描述符槽，任何派生 handler 都能通过 set_ms_os_descriptor
    // 启用它；其他能力默认不支持，由具体 handler 覆盖
    return feature == DeviceFeature::MsOsDescriptors;
}

void DeviceHandler::notify_connection(bool connected) {
    for (const auto &handler_slot: interface_handlers) {
        auto *handler = handler_slot.get();
        if (handler == nullptr) {
            continue;
        }
        if (connected) {
            handler->on_connection();
        }
        else {
            handler->on_disconnection();
        }
    }
}

void DeviceHandler::bus_reset() {
    disable_all_endpoints();
    current_configuration = 0;
    alt_setting.fill(0);
    address = 0;
    device_status &= static_cast<std::uint16_t>(
            ~(DEVICE_STATUS_U1_ENABLE | DEVICE_STATUS_U2_ENABLE | DEVICE_STATUS_LTM_ENABLE));
    for (const auto &handler_slot: interface_handlers) {
        auto *handler = handler_slot.get();
        if (handler != nullptr) {
            handler->on_configuration(0);
        }
    }
    if (hooks.bus_reset != nullptr) {
        hooks.bus_reset(hooks.context);
    }
}

VirtualInterfaceHandler *DeviceHandler::find_interface_handler(std::uint8_t interface_number) const noexcept {
    return interface_number_handlers[interface_number];
}

EndpointInfo *DeviceHandler::find_endpoint(std::uint8_t address) noexcept {
    if (!valid_endpoint_address(address)) {
        return nullptr;
    }
    // endpoint_index 存的是 1-based 下标，0 表示该地址当前没有端点（配置/alt
    // 切换后端点集合会变，索引表在 enable/disable 时同步维护）
    const auto slot = endpoint_slot(address);
    const auto index = endpoint_index[slot];
    if (index == 0 || index > active_endpoint_count) {
        return nullptr;
    }
    return &endpoint_infos[index - 1];
}

void DeviceHandler::rebuild_endpoint_index() noexcept {
    // disable_interface_endpoints 会把数组前移压实，地址索引必须整体重建
    endpoint_index.fill(0);
    for (std::size_t i = 0; i < active_endpoint_count; ++i) {
        const auto address = endpoint_infos[i].endpoint.address;
        if (valid_endpoint_address(address)) {
            endpoint_index[endpoint_slot(address)] = static_cast<std::uint8_t>(i + 1);
        }
    }
}

void DeviceHandler::disable_all_endpoints() {
    // 每个端点都要通知 handler 和传输后端（停止已排期的 URB/清理硬件状态），
    // 然后清空路由表和 halt 状态
    for (std::size_t i = 0; i < active_endpoint_count; ++i) {
        auto &info = endpoint_infos[i];
        if (info.handler != nullptr) {
            info.handler->on_endpoint_disable(info);
        }
        if (hooks.endpoint_disabled != nullptr) {
            hooks.endpoint_disabled(hooks.context, info);
        }
    }
    active_endpoint_count = 0;
    endpoint_index.fill(0);
    halted_state.fill(false);
}

bool DeviceHandler::enable_interface_endpoints(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    auto it = std::find_if(handle_device.interfaces.begin(), handle_device.interfaces.end(),
                           [interface_number](const UsbInterface &intf) {
                               return intf.interface_number == interface_number;
                           });
    if (it == handle_device.interfaces.end()) {
        return false;
    }
    // 无端点接口只有 alt 0 合法；有端点的接口按 endpoints 下标选 alt
    if (it->endpoints.empty()) {
        return alternate_setting == 0;
    }
    if (alternate_setting >= it->endpoints.size()) {
        return false;
    }

    auto *handler = find_interface_handler(interface_number);
    if (handler == nullptr) {
        return false;
    }

    // 逐个端点建立路由：地址非法、同一地址已被占用、路由表容量不足都视为
    // 失败。失败前已经启用的端点由调用方统一回滚（disable_all_endpoints）
    for (const auto &endpoint: it->endpoints[alternate_setting]) {
        if (!valid_endpoint_address(endpoint.address)) {
            return false;
        }
        const auto slot = endpoint_slot(endpoint.address);
        if (endpoint_index[slot] != 0) {
            return false;
        }
        if (active_endpoint_count >= endpoint_infos.size()) {
            return false;
        }
        EndpointInfo info{
                .endpoint = endpoint,
                .interface_number = interface_number,
                .alternate_setting = alternate_setting,
                .handler = handler,
        };
        endpoint_infos[active_endpoint_count] = info;
        endpoint_index[slot] = static_cast<std::uint8_t>(active_endpoint_count + 1);
        ++active_endpoint_count;
        halted_state[slot] = false;
        handler->on_endpoint_enable(endpoint_infos[active_endpoint_count - 1]);
        if (hooks.endpoint_enabled != nullptr) {
            hooks.endpoint_enabled(hooks.context, endpoint_infos[active_endpoint_count - 1]);
        }
    }
    return true;
}

void DeviceHandler::disable_interface_endpoints(std::uint8_t interface_number) {
    // 用读写双指针压实数组：保留其他接口的端点，顺序不变
    std::size_t write = 0;
    for (std::size_t read = 0; read < active_endpoint_count; ++read) {
        auto &info = endpoint_infos[read];
        if (info.interface_number == interface_number) {
            if (info.handler != nullptr) {
                info.handler->on_endpoint_disable(info);
            }
            if (hooks.endpoint_disabled != nullptr) {
                hooks.endpoint_disabled(hooks.context, info);
            }
            if (valid_endpoint_address(info.endpoint.address)) {
                halted_state[endpoint_slot(info.endpoint.address)] = false;
            }
            continue;
        }
        if (write != read) {
            endpoint_infos[write] = info;
        }
        ++write;
    }
    active_endpoint_count = write;
    rebuild_endpoint_index();
}

bool DeviceHandler::apply_configuration(std::uint8_t configuration) {
    // SET_CONFIGURATION 会先拆掉现有配置再建新配置：端点全停、接口回 alt 0
    disable_all_endpoints();
    current_configuration = 0;
    alt_setting.fill(0);

    // 配置 0 = 未配置状态（USB 2.0 §9.4.7），所有接口回 alt 0、端点都不存在
    if (configuration == 0) {
        for (auto &intf: handle_device.interfaces) {
            intf.current_altsetting = 0;
        }
        for (const auto &handler_slot: interface_handlers) {
            auto *handler = handler_slot.get();
            if (handler != nullptr) {
                handler->on_configuration(0);
            }
        }
        return true;
    }
    if (configuration != handle_device.configuration_value) {
        return false;
    }

    for (auto &intf: handle_device.interfaces) {
        // 配置/切换配置会把接口复位到 alt 0（USB 2.0 §9.1.1.5）
        intf.current_altsetting = 0;
        if (!enable_interface_endpoints(intf.interface_number, 0)) {
            // 任何接口装配失败就整体回滚，不能留下半配置的设备
            disable_all_endpoints();
            return false;
        }
    }

    current_configuration = configuration;
    for (const auto &handler_slot: interface_handlers) {
        auto *handler = handler_slot.get();
        if (handler != nullptr) {
            handler->on_configuration(configuration);
        }
    }
    return true;
}

bool DeviceHandler::apply_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    if (current_configuration == 0) {
        // SET_INTERFACE 只在 Configured 状态有效（USB 2.0 §9.4.10）
        return false;
    }
    auto *handler = find_interface_handler(interface_number);
    if (handler == nullptr) {
        return false;
    }

    const auto old_alt = alt_setting[interface_number];
    if (old_alt == alternate_setting) {
        // 重复设置同一 alt 是合法的：按规范仍要复位该接口的端点（toggle 等
        // 由后端处理），所以先全停再重建
        disable_interface_endpoints(interface_number);
        if (!enable_interface_endpoints(interface_number, alternate_setting)) {
            return false;
        }
    }
    else {
        // 新 alt 装配失败时回滚到旧 alt，保证设备仍处于主机认为的状态
        disable_interface_endpoints(interface_number);
        alt_setting[interface_number] = alternate_setting;
        if (!enable_interface_endpoints(interface_number, alternate_setting)) {
            disable_interface_endpoints(interface_number);
            alt_setting[interface_number] = old_alt;
            (void) enable_interface_endpoints(interface_number, old_alt);
            return false;
        }
    }

    handler->on_alt_setting(interface_number, alternate_setting);
    return true;
}

void DeviceHandler::set_endpoint_halted_state(std::uint8_t address, bool value) {
    // ENDPOINT_HALT 是每个端点独立的状态（USB 2.0 §9.4.5）：CLEAR_FEATURE
    // 清 halt 时 handler 还要重置数据 toggle 等内部状态
    if (!valid_endpoint_address(address)) {
        return;
    }
    const auto slot = endpoint_slot(address);
    halted_state[slot] = value;
    auto *endpoint = find_endpoint(address);
    if (endpoint != nullptr && endpoint->handler != nullptr) {
        endpoint->handler->on_endpoint_halt(*endpoint, value);
    }
}

bool DeviceHandler::is_endpoint_halted(std::uint8_t address) const noexcept {
    if (!valid_endpoint_address(address)) {
        return false;
    }
    return halted_state[endpoint_slot(address)];
}

bool DeviceHandler::report_endpoint_stall(std::uint8_t address, VirtualInterfaceHandler *owner) {
    if (owner == nullptr || !valid_endpoint_address(address)) {
        return false;
    }
    auto *endpoint = find_endpoint(address);
    // 设备类只能 STALL 自己接口声明的端点，防止误伤其他功能
    if (endpoint == nullptr || endpoint->handler != owner) {
        SPDLOG_WARN("接口处理器无权 STALL 端点 0x{:02x}", address);
        return false;
    }
    set_endpoint_halted_state(address, true);
    // 叫醒传输层：已挂起/在途的 URB 要按 STALL 结束，而不是继续等数据
    if ((address & 0x80) != 0) {
        notify_in_ready(address);
    }
    else {
        notify_out_ready(address);
    }
    return true;
}

InResult DeviceHandler::read_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    auto *endpoint = find_endpoint(address);
    // halt 的端点不服务数据：传输层看到 is_endpoint_halted 会回 STALL，这里
    // 只兜底返回 NAK，绝不能再向 handler 取数据（会破坏 halt 语义）
    if (endpoint == nullptr || endpoint->handler == nullptr || is_endpoint_halted(address)) {
        return InResult::no_data();
    }
    auto result = endpoint->handler->on_in(address, buffer);
    // handler 报告的长度不能超过调用方给的缓冲区，否则传输层会越界拷贝
    if (result.status == InStatus::Data && result.length > buffer.size()) {
        return InResult::no_data();
    }
    return result;
}

bool DeviceHandler::can_receive(std::uint8_t address, std::size_t length) const noexcept {
    if (!valid_endpoint_address(address) || is_endpoint_halted(address)) {
        return false;
    }
    const auto slot = endpoint_slot(address);
    const auto index = endpoint_index[slot];
    if (index == 0 || index > active_endpoint_count) {
        return false;
    }
    const auto *handler = endpoint_infos[index - 1].handler;
    return handler != nullptr && handler->can_receive(address, length);
}

std::uint32_t DeviceHandler::next_out_transfer_length(std::uint8_t address) const {
    if (!valid_endpoint_address(address) || is_endpoint_halted(address)) {
        return 0;
    }
    const auto slot = endpoint_slot(address);
    const auto index = endpoint_index[slot];
    if (index == 0 || index > active_endpoint_count) {
        return 0;
    }
    const auto *handler = endpoint_infos[index - 1].handler;
    return handler != nullptr ? handler->next_out_transfer_length(address) : 0;
}

void DeviceHandler::write_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    auto *endpoint = find_endpoint(address);
    if (endpoint == nullptr || endpoint->handler == nullptr) {
        return;
    }
    endpoint->handler->on_out(address, data);
}

bool DeviceHandler::start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source) {
    auto *endpoint = find_endpoint(address);
    if (endpoint == nullptr || endpoint->handler == nullptr || is_endpoint_halted(address)) {
        return false;
    }
    return endpoint->handler->start_direct_in(address, max_length, source);
}

bool DeviceHandler::start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) {
    auto *endpoint = find_endpoint(address);
    if (endpoint == nullptr || endpoint->handler == nullptr || is_endpoint_halted(address)) {
        return false;
    }
    return endpoint->handler->start_direct_out(address, length, sink);
}

IsoInResult DeviceHandler::read_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                                              const IsoFrameInfo &frame) {
    auto *endpoint = find_endpoint(address);
    if (endpoint == nullptr || endpoint->handler == nullptr) {
        return {};
    }
    auto result = endpoint->handler->on_iso_in(address, buffer, frame);
    // 等时包超长按 USB 语义回 overrun，而不是把长度截断后当成功（主机
    // 驱动会按实际长度收数据，静默截断会造成音频/视频花屏）
    if (result.length > buffer.size()) {
        result.length = buffer.size();
        result.status = static_cast<std::uint32_t>(UrbStatusType::StatusEEOVERFLOW);
    }
    return result;
}

std::chrono::microseconds DeviceHandler::iso_service_duration(std::uint8_t address,
                                                                    std::size_t bytes) const {
    // const 方法不能走 find_endpoint（返回非 const 指针），线性查一遍；端点
    // 数量很小，且只在 ISO 调度路径调用
    for (std::size_t i = 0; i < active_endpoint_count; ++i) {
        const auto &endpoint = endpoint_infos[i];
        if (endpoint.endpoint.address == address && endpoint.handler != nullptr) {
            return endpoint.handler->iso_service_duration(address, bytes);
        }
    }
    return {};
}

std::uint32_t DeviceHandler::write_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                                           const IsoFrameInfo &frame) {
    auto *endpoint = find_endpoint(address);
    if (endpoint == nullptr || endpoint->handler == nullptr) {
        return 0;
    }
    return endpoint->handler->on_iso_out(address, data, frame);
}

ControlResult DeviceHandler::control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                            std::span<std::uint8_t> in_buffer) {
    if (!interface_valid) {
        return ControlResult::stall();
    }

    const auto type = setup.calc_request_type();
    const auto recipient = setup.calc_recipient();
    // 接口 handler 先处理标准请求（接口级 GET_INTERFACE /
    // CLEAR_FEATURE 等可被设备类覆盖）；GET_DESCRIPTOR 必须留在设备级，
    // 由描述符服务统一产出配置/字符串/类描述符
    auto dispatch_to_interface = [&](VirtualInterfaceHandler *handler) {
        if (handler == nullptr) {
            return ControlResult::stall();
        }
        auto result = handler->on_control(setup, out_data, in_buffer);
        if (result.action == ControlAction::DataIn && result.length > in_buffer.size()) {
            return ControlResult::stall();
        }
        return result;
    };

    if (type == static_cast<std::uint8_t>(RequestType::Standard) &&
        recipient != static_cast<std::uint8_t>(RequestRecipient::Device)) {
        VirtualInterfaceHandler *handler = nullptr;
        if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
            handler = find_interface_handler(static_cast<std::uint8_t>(setup.index & 0xFF));
        }
        else if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
            auto *endpoint = find_endpoint(static_cast<std::uint8_t>(setup.index & 0xFF));
            handler = endpoint != nullptr ? endpoint->handler : nullptr;
        }
        if (handler != nullptr && setup.request != static_cast<std::uint8_t>(StandardRequest::GetDescriptor)) {
            if (auto result = handler->on_standard_request(setup, out_data, in_buffer)) {
                return *result;
            }
        }
    }

    if (type == static_cast<std::uint8_t>(RequestType::Standard)) {
        switch (static_cast<StandardRequest>(setup.request)) {
            case StandardRequest::GetStatus: {
                // GET_STATUS 按 recipient 分三类：设备、接口、端点（USB 2.0
                // §9.4.5），返回 2 字节小端状态字
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
                    std::uint32_t status = 0;
                    const auto value = request_get_status(&status);
                    if (status != 0) {
                        return ControlResult::stall();
                    }
                    const auto length = std::min<std::size_t>(2, in_buffer.size());
                    if (length > 0) {
                        in_buffer[0] = static_cast<std::uint8_t>(value & 0xFF);
                    }
                    if (length > 1) {
                        in_buffer[1] = static_cast<std::uint8_t>(value >> 8);
                    }
                    return ControlResult::data_in(length);
                }
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                    auto *handler = find_interface_handler(static_cast<std::uint8_t>(setup.index & 0xFF));
                    if (handler == nullptr) {
                        return ControlResult::stall();
                    }
                    std::uint32_t status = 0;
                    const auto value = handler->request_get_status(&status);
                    if (status != 0) {
                        return ControlResult::stall();
                    }
                    const auto length = std::min<std::size_t>(2, in_buffer.size());
                    if (length > 0) {
                        in_buffer[0] = static_cast<std::uint8_t>(value & 0xFF);
                    }
                    if (length > 1) {
                        in_buffer[1] = static_cast<std::uint8_t>(value >> 8);
                    }
                    return ControlResult::data_in(length);
                }
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                    const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
                    // USB 2.0 §9.4.5：默认控制管道（EP0）不要求实现 Halt，
                    // GET_STATUS 必须成功回 2 字节 0。主机（尤其 Windows 在
                    // 类请求被 STALL 后）会来查 EP0 状态，STALL 会让枚举失败
                    if ((address & 0x7F) == 0) {
                        const auto length = std::min<std::size_t>(2, in_buffer.size());
                        std::fill_n(in_buffer.begin(), length, std::uint8_t{0});
                        return ControlResult::data_in(length);
                    }
                    auto *endpoint = find_endpoint(address);
                    if (endpoint == nullptr) {
                        return ControlResult::stall();
                    }
                    // halt 状态由核心维护（USB 2.0 §9.4.5：bit0 = HALT，
                    // 其余保留 0），不再问接口 handler，避免两个来源不一致
                    const auto length = std::min<std::size_t>(2, in_buffer.size());
                    std::fill_n(in_buffer.begin(), length, std::uint8_t{0});
                    if (length > 0 && is_endpoint_halted(address)) {
                        in_buffer[0] = 1;
                    }
                    return ControlResult::data_in(length);
                }
                return ControlResult::stall();
            }
            case StandardRequest::ClearFeature:
            case StandardRequest::SetFeature: {
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
                    if (setup.index != 0) {
                        return ControlResult::stall();
                    }
                    std::uint32_t status = 0;
                    if (setup.request == static_cast<std::uint8_t>(StandardRequest::SetFeature)) {
                        request_set_feature(setup.value, &status);
                    }
                    else {
                        request_clear_feature(setup.value, &status);
                    }
                    return status == 0 ? ControlResult::handled() : ControlResult::stall();
                }
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                    auto *handler = find_interface_handler(static_cast<std::uint8_t>(setup.index & 0xFF));
                    if (handler == nullptr) {
                        return ControlResult::stall();
                    }
                    std::uint32_t status = 0;
                    if (setup.request == static_cast<std::uint8_t>(StandardRequest::SetFeature)) {
                        handler->request_set_feature(setup.value, &status);
                    }
                    else {
                        handler->request_clear_feature(setup.value, &status);
                    }
                    return status == 0 ? ControlResult::handled() : ControlResult::stall();
                }
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                    const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
                    // USB 2.0 §9.4.5：默认控制管道不要求实现 Halt feature，
                    // SET/CLEAR_FEATURE 必须成功应答；Windows 在类请求 STALL
                    // 后会来清 EP0 halt，STALL 会让枚举直接失败
                    if ((address & 0x7F) == 0) {
                        return ControlResult::handled();
                    }
                    auto *endpoint = find_endpoint(address);
                    if (endpoint == nullptr) {
                        return ControlResult::stall();
                    }
                    // USB 2.0 §9.4.5：标准端点 feature 只有 ENDPOINT_HALT，
                    // 且只对 Bulk/Interrupt 端点实现；等时端点必须 Request Error
                    const auto type = static_cast<EndpointAttributes>(endpoint->endpoint.attributes & 0x03);
                    if (setup.value != SetupPacket::USB_ENDPOINT_HALT ||
                        (type != EndpointAttributes::Bulk && type != EndpointAttributes::Interrupt)) {
                        return ControlResult::stall();
                    }
                    set_endpoint_halted_state(
                            address, setup.request == static_cast<std::uint8_t>(StandardRequest::SetFeature));
                    return ControlResult::handled();
                }
                return ControlResult::stall();
            }
            case StandardRequest::SetAddress: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device)) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                request_set_address(setup.value, &status);
                return status == 0 ? ControlResult::handled() : ControlResult::stall();
            }
            case StandardRequest::GetConfiguration: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device) || in_buffer.empty()) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                in_buffer[0] = request_get_configuration(&status);
                return status == 0 ? ControlResult::data_in(1) : ControlResult::stall();
            }
            case StandardRequest::SetConfiguration: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device)) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                request_set_configuration(setup.value, &status);
                return status == 0 ? ControlResult::handled() : ControlResult::stall();
            }
            case StandardRequest::GetInterface: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Interface) || in_buffer.empty()) {
                    return ControlResult::stall();
                }
                // 由核心读当前 alt：handler 只负责数据面状态，
                // 不参与标准请求的应答（否则 handler 可以返回与核心不一致的 alt）
                std::uint32_t status = 0;
                const auto value = request_get_interface(setup.index, &status);
                in_buffer[0] = value;
                return status == 0 ? ControlResult::data_in(1) : ControlResult::stall();
            }
            case StandardRequest::SetInterface: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                    return ControlResult::stall();
                }
                // USB 2.0 §9.4.10：wValue 低字节是 alternate setting，高字节
                // 保留必须为 0；非零时设备行为未定义，按 Request Error 处理
                if ((setup.value & 0xFF00) != 0) {
                    return ControlResult::stall();
                }
                // 核心负责校验/切换端点，成功后通过 on_alt_setting 通知该接口
                // handler 一次；不再预调 request_set_interface，避免同一个请求
                // 触发两个钩子、handler 状态被复位两遍
                std::uint32_t status = 0;
                request_set_interface(setup.value, setup.index, &status);
                return status == 0 ? ControlResult::handled() : ControlResult::stall();
            }
            case StandardRequest::GetDescriptor: {
                const auto desc_type = static_cast<std::uint8_t>(setup.value >> 8);
                const auto desc_index = static_cast<std::uint8_t>(setup.value & 0xFF);
                // 设备 recipient 的描述符（Device/Config/BOS/String/...）由核心
                // 统一产出；接口/端点 recipient 的类型（HID 0x21/0x22、UAC/UVC
                // 的 CS_INTERFACE/CS_ENDPOINT）只有设备类知道，直接交给 handler，
                // 不能再先问核心——否则同一个请求有两个来源，子类覆盖
                // copy_custom_descriptor 时会产生冲突
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
                    std::uint32_t status = 0;
                    std::size_t required = 0;
                    if (static_cast<DescriptorType>(desc_type) == DescriptorType::String) {
                        required = copy_string_descriptor(desc_index, setup.index, in_buffer, &status);
                    }
                    else {
                        required = copy_descriptor(desc_type, setup.index, in_buffer, &status);
                    }
                    // USB 2.0 §9.4.3：不支持的描述符回 Request Error，且错误
                    // 应答不能带数据阶段
                    if (status != 0 || required == 0) {
                        return ControlResult::stall();
                    }
                    // 主机 wLength 可能只覆盖描述符前缀（典型是先读 9 字节
                    // 配置头），只回它请求的长度
                    const auto length = std::min(required, in_buffer.size());
                    return ControlResult::data_in(length);
                }

                VirtualInterfaceHandler *handler = nullptr;
                if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
                    // 接口 recipient 的 wIndex 是 bInterfaceNumber（不是 wValue 低字节）
                    handler = find_interface_handler(static_cast<std::uint8_t>(setup.index & 0xFF));
                }
                else if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                    const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
                    auto *endpoint = find_endpoint(address);
                    handler = endpoint != nullptr ? endpoint->handler : nullptr;
                }
                if (handler == nullptr) {
                    return ControlResult::stall();
                }

                // 接口 handler 的类请求钩子优先（HID 的 HID/Report 描述符）；
                // 没有处理时再走类描述符接口
                std::uint32_t handler_status = 0;
                const auto handler_required = handler->copy_descriptor(desc_type, desc_index, in_buffer,
                                                                       &handler_status);
                if (handler_status == 0 && handler_required > 0) {
                    return ControlResult::data_in(std::min(handler_required, in_buffer.size()));
                }
                const auto length = handler->class_specific_descriptor_data(desc_type, desc_index, in_buffer);
                if (length > 0) {
                    return ControlResult::data_in(std::min(length, in_buffer.size()));
                }
                return ControlResult::stall();
            }
            case StandardRequest::SetDescriptor: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device)) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                request_set_descriptor(static_cast<std::uint8_t>(setup.value >> 8),
                                       static_cast<std::uint8_t>(setup.value & 0xFF), setup.index, setup.length,
                                       out_data.first(std::min<std::size_t>(setup.length, out_data.size())),
                                       &status);
                return status == 0 ? ControlResult::handled() : ControlResult::stall();
            }
            case StandardRequest::SynchFrame: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
                    return ControlResult::stall();
                }
                const auto address = static_cast<std::uint8_t>(setup.index & 0xFF);
                auto *endpoint = find_endpoint(address);
                if (endpoint == nullptr) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                const auto frame = endpoint->handler->request_endpoint_sync_frame(address, &status);
                if (status != 0 || in_buffer.size() < 2) {
                    return ControlResult::stall();
                }
                in_buffer[0] = static_cast<std::uint8_t>(frame & 0xFF);
                in_buffer[1] = static_cast<std::uint8_t>(frame >> 8);
                return ControlResult::data_in(2);
            }
            case StandardRequest::SetSel: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device) ||
                    setup.value != 0 || setup.index != 0 || setup.length != 6 || out_data.size() < 6) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                request_set_sel(out_data.first(6), setup.value, setup.index, &status);
                return status == 0 ? ControlResult::handled() : ControlResult::stall();
            }
            case StandardRequest::SetIsochDelay: {
                if (recipient != static_cast<std::uint8_t>(RequestRecipient::Device) ||
                    setup.index != 0 || setup.length != 0) {
                    return ControlResult::stall();
                }
                std::uint32_t status = 0;
                request_set_isoch_delay(setup.value, &status);
                return status == 0 ? ControlResult::handled() : ControlResult::stall();
            }
            default:
                return ControlResult::stall();
        }
    }

    // 类/厂商请求按 recipient 分发：接口/端点请求给对应 handler，厂商请求
    // 先试 MS OS 描述符服务（0xEE 字符串与 Compatible ID），最后给设备的
    // on_device_request 钩子
    if (type == static_cast<std::uint8_t>(RequestType::Class) ||
        type == static_cast<std::uint8_t>(RequestType::Vendor)) {
        if (recipient == static_cast<std::uint8_t>(RequestRecipient::Interface)) {
            return dispatch_to_interface(find_interface_handler(static_cast<std::uint8_t>(setup.index & 0xFF)));
        }
        if (recipient == static_cast<std::uint8_t>(RequestRecipient::Endpoint)) {
            auto *endpoint = find_endpoint(static_cast<std::uint8_t>(setup.index & 0xFF));
            return dispatch_to_interface(endpoint != nullptr ? endpoint->handler : nullptr);
        }
        if (type == static_cast<std::uint8_t>(RequestType::Vendor) &&
            recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
            for (const auto &provider: os_descriptor_providers) {
                if (!provider->claims_control(setup)) {
                    continue;
                }
                ControlResult result;
                if (provider->control(setup, in_buffer, result)) {
                    return result;
                }
            }
        }
        if (recipient == static_cast<std::uint8_t>(RequestRecipient::Device)) {
            ControlResult result;
            if (on_device_request(setup, out_data, in_buffer, result)) {
                return result;
            }
        }
        return ControlResult::stall();
    }

    return ControlResult::stall();
}

} // namespace usbipdcpp::device
