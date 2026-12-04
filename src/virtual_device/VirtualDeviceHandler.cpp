// [CTRL] 等调试日志默认编译期裁掉（TRACE 级别）：排查客户端初始化流程时定义
// USBIPDCPP_STRACE 保留
#ifndef USBIPDCPP_STRACE
    #undef SPDLOG_ACTIVE_LEVEL
    #define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_INFO
#endif

#include "usbipdcpp/virtual_device/VirtualDeviceHandler.h"

#include "usbipdcpp/Session.h"
#include "usbipdcpp/constant.h"
#include "usbipdcpp/protocol.h"
#include "usbipdcpp/utils/utils.h"
#include "usbipdcpp/virtual_device/VirtualInterfaceHandler.h"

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

} // namespace

void VirtualDeviceHandler::receive_urb(UsbIpCommand::UsbIpCmdSubmit cmd, TransferSource &source, UsbEndpoint ep,
                                       std::optional<UsbInterface> interface, usbipdcpp::error_code &ec) {
    auto seqnum = cmd.header.seqnum;
    auto transfer_flags = cmd.transfer_flags;
    auto transfer_buffer_length = cmd.transfer_buffer_length;
    const auto &setup_packet = cmd.setup;

    // 按端点找接口级 operator，由它在自己的缓冲上读取 payload（虚拟设备默认
    // 整块读入；自定义 operator 可以分块拉取）
    const int num_iso = (cmd.number_of_packets != 0 && cmd.number_of_packets != 0xFFFFFFFF)
                                ? static_cast<int>(cmd.number_of_packets)
                                : 0;
    auto *leaf_op = get_transfer_operator()->get_operator_for_ep(ep.address);
    auto *raw_handle =
            leaf_op->alloc_transfer_handle(transfer_buffer_length, num_iso, cmd.header, setup_packet);
    if (!raw_handle) [[unlikely]] {
        ec = std::make_error_code(std::errc::no_buffer_space);
        return;
    }
    TransferHandle transfer(raw_handle, leaf_op);
    leaf_op->recv_transfer_data(raw_handle, source, ec);
    if (ec) {
        return;
    }

    dispatch_urb(cmd, seqnum, ep, interface, transfer_flags, transfer_buffer_length, setup_packet,
                 std::move(transfer), ec);
}

void VirtualDeviceHandler::dispatch_urb(const UsbIpCommand::UsbIpCmdSubmit &cmd, std::uint32_t seqnum,
                                        const UsbEndpoint &ep, std::optional<UsbInterface> &interface,
                                        std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                                        const SetupPacket &setup_packet, TransferHandle transfer,
                                        usbipdcpp::error_code &ec) {
    // 控制传输较少，Bulk/Interrupt 更常见
    // bmAttributes 只取 bit0-1 传输类型，bit2-3 是 ISO sync type，bit4-5 是 usage type
    const auto xfer_type = ep.attributes & 0x03;
    if (xfer_type == static_cast<std::uint8_t>(EndpointAttributes::Control)) [[unlikely]] {
        SPDLOG_TRACE("控制传输: type={:02x} req={:02x} val={:04x} idx={:04x} len={}", setup_packet.request_type,
                    setup_packet.request, setup_packet.value, setup_packet.index, setup_packet.length);
        handle_control_urb(seqnum, ep, transfer_flags, transfer_buffer_length, setup_packet, std::move(transfer),
                           ec);
    }
    else if (interface.has_value()) [[likely]] {
        auto &intf = interface.value();
        // 端点被 halt 后，该端点上的所有非控制 URB 直接以 -EPIPE 完成，
        // 不交给设备处理（USB 2.0 §9.4.5；驱动出错恢复时会先
        // CLEAR_FEATURE 再重新提交，依赖这个 STALL 行为）
        if (intf.handler && intf.handler->is_endpoint_halted(ep.address)) {
            SPDLOG_DEBUG("端点{:02x}处于 HALT，URB 直接回 EPIPE", ep.address);
            responder->submit_ret_submit(UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(
                    seqnum, 0));
            return;
        }
        // Bulk 和 Interrupt 最常见
        if (xfer_type == static_cast<std::uint8_t>(EndpointAttributes::Bulk)) [[likely]] {
            SPDLOG_TRACE("块传输 ep={:02x} len={}", ep.address, transfer_buffer_length);
            handle_bulk_transfer(seqnum, ep, intf, transfer_flags, transfer_buffer_length, std::move(transfer), ec);
        }
        else if (xfer_type == static_cast<std::uint8_t>(EndpointAttributes::Interrupt)) {
            SPDLOG_TRACE("中断传输 ep={:02x} len={}", ep.address, transfer_buffer_length);
            handle_interrupt_transfer(seqnum, ep, intf, transfer_flags, transfer_buffer_length, std::move(transfer),
                                      ec);
        }
        else if (xfer_type == static_cast<std::uint8_t>(EndpointAttributes::Isochronous)) {
            SPDLOG_TRACE("等时传输 ep={:02x} len={} iso_packets={}", ep.address, transfer_buffer_length,
                        cmd.number_of_packets);
            int num_iso = (cmd.number_of_packets != 0 && cmd.number_of_packets != 0xFFFFFFFF)
                                  ? static_cast<int>(cmd.number_of_packets)
                                  : 0;
            handle_isochronous_transfer(seqnum, ep, intf, transfer_flags, transfer_buffer_length,
                                        std::move(transfer), num_iso, ec);
        }
        else [[unlikely]] {
            // attributes & 0x03 已穷举 0..3，走到这里说明端点字段被破坏。
            // 内部错误用 ec 上报，由 Session 结束会话
            SPDLOG_DEBUG("端口{:02x}的未知传输类型：{}", ep.address, ep.attributes);
            ec = make_error_code(ErrorType::INVALID_ARG);
        }
    }
    else [[unlikely]] {
        // 走到这里说明调用方违反约定（Session 的 find_ep 必然带出目标接口）。
        // 这是内部错误而不是可恢复的单个 URB 失败：ec 非 0 会让 Session
        // 置 receiver_ec 并结束会话（连接关闭时主机 URB 随之完成），
        // 因此刻意不回 RET_SUBMIT，也不伪造可重试的 EPIPE
        SPDLOG_ERROR("非控制传输却不存在目标接口");
        ec = make_error_code(ErrorType::INTERNAL_ERROR);
    }
}

void VirtualDeviceHandler::setup_interface_handlers() {
    // 将各接口的 TransferOperator 注册到设备级路由表，按端点分发
    auto *device_op = static_cast<VirtualDeviceTransferOperator *>(get_transfer_operator());

    for (auto &intf: handle_device.interfaces) {
        if (intf.handler) {
            auto *virtual_handler = intf.handler.get();
            virtual_handler->set_device_handler(this);
            // 接口所需的字符串（iInterface、MAC 等）在这里登记进设备字符串池
            virtual_handler->register_strings(string_pool);
            // 把接口级 TransferOperator 注册到该接口所有 alt 的所有端点
            auto *if_op = virtual_handler->get_transfer_operator();
            for (auto &alt_eps: intf.endpoints) {
                for (auto &ep: alt_eps) {
                    device_op->register_endpoint_operator(ep.address, if_op);
                }
            }
            virtual_handler->on_setup_interface_handlers();
        }
    }
}

std::error_code VirtualDeviceHandler::add_interface_association(std::uint8_t first_interface_number,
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

std::optional<IadDesc> VirtualDeviceHandler::get_interface_association(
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
                if (iad.iFunction == 0 && intf.handler) {
                    iad.iFunction = intf.handler->get_string_interface_value();
                }
                break;
            }
        }
        return iad;
    }
    return std::nullopt;
}

void VirtualDeviceHandler::on_new_connection(TransferResponder &current_session, error_code &ec) {
    AbstDeviceHandler::on_new_connection(current_session, ec);
    // 新会话等价于总线复位：设备回到未配置状态（USB 2.0 §9.2.1 复位后
    // 设备未配置），接口回到默认的 alternate setting 0（§9.6.5）
    current_configuration = 0;
    // USB 2.0 §9.1.1.6：复位后远程唤醒必须禁用；U1/U2 Enable、SET_SEL 与
    // SET_ISOCH_DELAY 保存的值同样是上一次连接的主机设置的运行时状态，
    // 复位后不能残留给下一个客户端。self-powered（bit0）是设备能力，保留
    device_status &= static_cast<std::uint16_t>(
            ~(DEVICE_STATUS_REMOTE_WAKEUP | DEVICE_STATUS_U1_ENABLE | DEVICE_STATUS_U2_ENABLE |
              DEVICE_STATUS_LTM_ENABLE));
    isoch_delay_ns = 0;
    u1_system_exit_latency = 0;
    u1_device_to_host_latency = 0;
    u2_system_exit_latency = 0;
    u2_device_to_host_latency = 0;
    for (auto &intf: handle_device.interfaces) {
        intf.current_altsetting = 0;
    }
    // 先启动设备级传输调度器：ISO URB 入队后由它按帧节奏延迟响应
    // （对齐 vudc 的 v_start_timer）。仅启用调度器的设备启动线程
    if (use_transfer_scheduler) {
        transfer_scheduler.start();
    }
    for (auto &intf: handle_device.interfaces) {
        if (intf.handler) {
            intf.handler->on_new_connection(current_session, ec);
            if (ec) {
                // 先停调度线程再回滚接口：调度线程可能正在执行前面接口提交的
                // processor（如 UAC 的 process_iso_in/out），先让接口
                // on_disconnection 清状态会让它们读到半清理状态（正常断连路径
                // 也是这个顺序，见 on_disconnection）
                if (use_transfer_scheduler) {
                    transfer_scheduler.stop();
                }
                // 子接口连接建立失败：回滚前面已成功建连的接口（它们可能已启动
                // 发送线程，不通知断开会留下运行中的线程，析构时 join 卡死），
                // 再撤销基类已注册的 session 指针，防止残留指向即将析构的
                // Session（use-after-free，见 AbstDeviceHandler::register_session 注释）
                error_code rollback_ec;
                for (auto &done: handle_device.interfaces) {
                    if (done.handler)
                        done.handler->on_disconnection(rollback_ec);
                    // 失败接口自己也要回滚：它的 on_new_connection 已经设置了
                    // responder（并可能启动了线程/定时器），不清理会留下指向即将
                    // 析构 Session 的悬垂指针
                    if (&done == &intf)
                        break;
                }
                remove_responder();
                break;
            }
        }
    }
}

void VirtualDeviceHandler::on_disconnection(error_code &ec) {
    // 先停设备级传输调度器（丢弃未完成 URB、停线程）：调度线程可能正在调
    // responder->submit_ret_submit，join 必须在基类清 session 指针之前完成
    if (use_transfer_scheduler) {
        transfer_scheduler.stop();
    }
    for (auto &intf: handle_device.interfaces) {
        if (intf.handler) {
            // 每个 handler 用独立错误码：传入的既有错误（如 EOF 断开）不污染
            // 判断；出错也不中断——各接口清理相互独立（如 AC 失败时 AS 的
            // WAV 回填仍要执行），一个失败不影响其他接口的收尾
            usbipdcpp::error_code handler_ec;
            intf.handler->on_disconnection(handler_ec);
            if (handler_ec) {
                SPDLOG_WARN("接口 handler on_disconnection 出错：{}", handler_ec.message());
            }
        }
    }
    AbstDeviceHandler::on_disconnection(ec);
}

void VirtualDeviceHandler::change_device_ep0_max_size_by_speed() {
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

void VirtualDeviceHandler::handle_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                                              std::uint32_t transfer_buffer_length, const SetupPacket &setup_packet,
                                              TransferHandle transfer, std::error_code &ec) {
    // 获取 GenericTransfer 指针
    auto *trx = GenericTransfer::from_handle(transfer.get());

    // USB 2.0 §9.3.5：IN 请求返回的数据绝不能超过 wLength（可以少）
    auto clamp_to_wlength = [&setup_packet](data_type &data) {
        if (setup_packet.length < data.size()) {
            data.resize(setup_packet.length);
        }
    };

    // 调试用：打印所有控制请求（含标准请求），排查 Windows 客户端初始化流程停止位置
    SPDLOG_TRACE("[CTRL] seq={} bmReqType=0x{:02x} bRequest=0x{:02x} wValue=0x{:04x} wIndex=0x{:04x} len={} {}",
                seqnum, setup_packet.calc_request_type(), setup_packet.request, setup_packet.value,
                setup_packet.index, transfer_buffer_length, setup_packet.is_out() ? "OUT" : "IN");

    // USB 2.0 Table 9-2：bmRequestType D6..5 = 3 是 Reserved 类型，不属于
    // 标准/类/厂商请求；§9.4 规定不支持或无效的请求回 STALL，不能交给
    // 类/厂商 handler 处理（handler 可能误把它当合法请求接受）
    if (static_cast<RequestType>(setup_packet.calc_request_type()) == RequestType::Reserved) {
        responder->submit_ret_submit(UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
        return;
    }

    auto recipient = static_cast<RequestRecipient>(setup_packet.calc_recipient());
    // 标准的请求全在这里处理了
    //  大多数控制请求是标准请求
    if (setup_packet.calc_request_type() == static_cast<std::uint8_t>(RequestType::Standard)) [[likely]] {
        auto status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
        switch (recipient) {
            case RequestRecipient::Device: {
                SPDLOG_TRACE("发给设备");
                auto std_request = static_cast<StandardRequest>(setup_packet.calc_standard_request());

                if (setup_packet.is_out()) {
                    switch (std_request) {
                        case StandardRequest::ClearFeature: {
                            SPDLOG_TRACE("设备ClearFeature");
                            request_clear_feature(setup_packet.value, &status);
                            break;
                        }
                        case StandardRequest::SetAddress: {
                            SPDLOG_TRACE("设备SetAddress");
                            request_set_address(setup_packet.value, &status);
                            break;
                        }
                        case StandardRequest::SetConfiguration: {
                            SPDLOG_TRACE("设备SetConfiguration");
                            // USB 2.0 §9.4.7：wValue 只有低字节是配置值，高字节保留；
                            // 非零时行为未定义，这里按 Request Error 处理
                            if ((setup_packet.value & 0xFF00) != 0) {
                                status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                                break;
                            }
                            // 配置值为 0 表示让设备回到 Address 状态（未配置）
                            auto config_value = static_cast<std::uint8_t>(setup_packet.value & 0x00FF);
                            request_set_configuration(config_value, &status);
                            if (status == 0) {
                                current_configuration = config_value;
                                // USB 3.0 §9.4.9：U1/U2/LTM Enable 只在 Configured 状态
                                // 有效。配置变更（含 SET_CONFIGURATION(0) 回到 Address）
                                // 后清零；否则未配置状态下主机发 CLEAR_FEATURE 会被拒绝，
                                // 特性位将一直卡在置位状态。主机重新配置成功后会重新
                                // SetFeature 打开（Linux usb_set_configuration 末尾
                                // 调用 usb_enable_lpm/usb_enable_ltm）
                                device_status &= static_cast<std::uint16_t>(
                                        ~(DEVICE_STATUS_U1_ENABLE | DEVICE_STATUS_U2_ENABLE |
                                          DEVICE_STATUS_LTM_ENABLE));
                                for (auto &intf: handle_device.interfaces) {
                                    // USB 2.0 §9.6.5：接口的默认设置恒为 alt 0；
                                    // §9.1.1.5：配置/切换 alternate setting 会把受影响
                                    // 接口里端点的状态与配置值复位到默认值
                                    intf.current_altsetting = 0;
                                    if (intf.handler) {
                                        std::uint32_t alt_status = 0;
                                        intf.handler->request_set_interface(0, &alt_status);
                                        // USB 2.0 §9.4.5：SetConfiguration() 之后所有端点
                                        // 的 Halt 必须清零，即使配置与当前相同
                                        intf.handler->reset_endpoint_halt_state();
                                    }
                                }
                            }
                            break;
                        }
                        case StandardRequest::SetDescriptor: {
                            SPDLOG_TRACE("设备SetDescriptor");
                            // 从 transfer_handle 获取 OUT 数据。主机可能只发短包，
                            // 声明的 wLength 不能超过实际收到的字节数
                            const auto copy_len =
                                    std::min<std::size_t>(transfer_buffer_length, trx->data.size());
                            data_type out_data(trx->data.begin(), trx->data.begin() + copy_len);
                            request_set_descriptor(setup_packet.value >> 8, setup_packet.value & 0x00FF,
                                                   setup_packet.index, setup_packet.length, out_data, &status);
                            break;
                        }
                        case StandardRequest::SetFeature: {
                            SPDLOG_TRACE("设备SetFeature");
                            request_set_feature(setup_packet.value, &status);
                            break;
                        }
                        case StandardRequest::SetSel: {
                            SPDLOG_TRACE("设备SetSel");
                            // USB 3.0 §9.4.12：wValue/wIndex 必须为 0、wLength 必须为 6，
                            // 不满足按 Request Error 处理。与 SET_DESCRIPTOR 一样，主机
                            // 可能只发短包，按实际收到的字节数截取，不能按声明的
                            // wLength 越界构造
                            const auto copy_len =
                                    std::min<std::size_t>(transfer_buffer_length, trx->data.size());
                            data_type out_data(trx->data.begin(), trx->data.begin() + copy_len);
                            if (setup_packet.value != 0 || setup_packet.index != 0 || setup_packet.length != 6) {
                                status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                            }
                            else {
                                request_set_sel(out_data, setup_packet.value, setup_packet.index, &status);
                            }
                            break;
                        }
                        case StandardRequest::SetIsochDelay: {
                            SPDLOG_TRACE("设备SetIsochDelay");
                            // USB 3.0 §9.4.11：wIndex 与 wLength 必须为 0（非零时
                            // 设备行为未定义，这里按 Request Error 处理，避免把
                            // 非法请求当成功）
                            if (setup_packet.index != 0 || setup_packet.length != 0) {
                                status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                            }
                            else {
                                request_set_isoch_delay(setup_packet.value, &status);
                            }
                            break;
                        }
                        default: {
                            SPDLOG_WARN("Device Unhandled StandardRequest {}", static_cast<int>(std_request));
                            status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                        }
                    }
                    // transfer 析构时自动释放
                    responder->submit_ret_submit(UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_data(
                            seqnum, status, 0));
                }
                else {
                    data_type result{};
                    switch (std_request) {
                        case StandardRequest::GetConfiguration: {
                            SPDLOG_TRACE("设备GetConfiguration");
                            auto ret = request_get_configuration(&status);
                            // 控制传输数据阶段统一小端（GetConfiguration 返回 1 字节，
                            // 大小端无区别，与 GetStatus 等保持一致）
                            // 状态非 0（子类拒绝）时不能带数据阶段，否则 RET_SUBMIT 会
                            // 出现“错误状态 + 非零 actual_length”的矛盾应答
                            if (status == 0) {
                                vector_append_to_le(result, ret);
                            }
                            break;
                        }
                        case StandardRequest::GetDescriptor: {
                            SPDLOG_TRACE("设备GetDescriptor");
                            // USB 2.0 §9.4.3：wValue 高字节是描述符类型，低字节是
                            // 描述符索引；wIndex 对 String 描述符是 Language ID
                            auto desc_type = static_cast<std::uint8_t>(setup_packet.value >> 8);
                            if (static_cast<DescriptorType>(desc_type) == DescriptorType::String) {
                                result = get_string_descriptor(setup_packet.index, setup_packet.value & 0x00FF,
                                                               setup_packet.length, &status);
                            }
                            else {
                                result = request_get_descriptor(desc_type, setup_packet.value & 0x00FF,
                                                                setup_packet.length, &status);
                            }
                            // 状态非 0 时不带数据阶段（USB 2.0 §9.4.3：不支持的
                            // 描述符回 Request Error）。子类可能返回非空描述符
                            // 同时置 EPIPE，不能把数据带进 RET_SUBMIT
                            if (status != 0) {
                                result.clear();
                            }
                            break;
                        }
                        case StandardRequest::GetStatus: {
                            SPDLOG_TRACE("设备GetStatus");
                            auto gotten_status = request_get_status(&status);
                            // USB 控制传输数据阶段多字节字段小端（GetStatus 返回 2 字节
                            // 设备状态，低字节在前），不能用网络字节序。
                            // USB 2.0 §9.4.5 Figure 9-4：wValue 必须为 0，非零时设备
                            // 行为未定义；与内核 gadget 一致选择忽略该保留字段。
                            // 状态非 0 时不带数据阶段
                            if (status == 0) {
                                vector_append_to_le(result, gotten_status);
                            }
                            break;
                        }
                        default: {
                            SPDLOG_WARN("Device Unhandled StandardRequest {}", static_cast<int>(std_request));
                            // 未处理的请求回 EPIPE，不能留在默认 0（StatusOK）上报告成功
                            status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                        }
                    }
                    clamp_to_wlength(result);
                    // 将数据写入 transfer_handle
                    trx->data = std::move(result);
                    trx->actual_length = trx->data.size();
                    trx->data_offset = 0; // 虚拟设备没有 setup 包偏移

                    responder->submit_ret_submit(
                            UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_iso(
                                    seqnum, status, static_cast<std::uint32_t>(trx->actual_length),
                                    std::move(transfer)));
                }
                break;
            }
            case RequestRecipient::Interface: {
                SPDLOG_TRACE("发给接口");
                auto *interface = find_interface_by_number(setup_packet.index);
                if (!interface) {
                    SPDLOG_WARN("接口号{}不存在（总共{}个接口），返回EPIPE", setup_packet.index,
                                handle_device.interfaces.size());
                    responder->submit_ret_submit(
                            UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                    return;
                }
                auto handler = interface->handler;
                if (handler) {
                    StandardRequest std_request = static_cast<StandardRequest>(setup_packet.calc_standard_request());
                    if (setup_packet.is_out()) {
                        switch (std_request) {
                            case StandardRequest::ClearFeature: {
                                SPDLOG_TRACE("接口request_clear_feature");
                                handler->request_clear_feature(setup_packet.value, &status);
                                break;
                            }
                            case StandardRequest::SetFeature: {
                                SPDLOG_TRACE("接口request_set_feature");
                                handler->request_set_feature(setup_packet.value, &status);
                                break;
                            }
                            case StandardRequest::SetInterface: {
                                // USB 2.0 §9.4.10：wValue 低字节是 alternate setting，
                                // 高字节保留必须为 0（非零时行为未定义，按 Request Error 处理）
                                if ((setup_packet.value & 0xFF00) != 0) {
                                    status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                                    break;
                                }
                                auto alt = static_cast<std::uint16_t>(setup_packet.value & 0x00FF);
                                SPDLOG_DEBUG("SET_INTERFACE: intf={} alt={}", setup_packet.index, alt);
                                handler->request_set_interface(alt, &status);
                                if (status == 0) {
                                    // USB 2.0 §9.4.5：SetInterface() 之后该接口端点的
                                    // Halt 必须清零，即使 alt 与当前相同
                                    handler->reset_endpoint_halt_state();
                                    if (alt < interface->endpoints.size()) {
                                        interface->current_altsetting = static_cast<std::uint8_t>(alt);
                                    }
                                }
                                break;
                            }
                            default: {
                                SPDLOG_WARN("Interface Unhandled StandardRequest {}", static_cast<int>(std_request));
                                // 未处理的请求回 EPIPE，不能留在默认 0（StatusOK）上报告成功
                                status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                            }
                        }
                        // transfer 析构时自动释放
                        responder->submit_ret_submit(
                                UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_data(
                                        seqnum, status,
                                        0 // 控制传输 OUT 命令，无数据阶段
                                        ));
                    }
                    else {
                        data_type result{};
                        switch (std_request) {
                            case StandardRequest::GetInterface: {
                                SPDLOG_TRACE("接口request_get_interface");
                                auto ret = this->request_get_interface(setup_packet.index, &status);
                                // 控制传输数据阶段统一小端（GetInterface 返回 1 字节，
                                // 大小端无区别，与 GetStatus 等保持一致）；
                                // 状态非 0 时不带数据阶段
                                if (status == 0) {
                                    vector_append_to_le(result, ret);
                                }
                                break;
                            }
                            case StandardRequest::GetStatus: {
                                SPDLOG_TRACE("接口request_get_status");
                                auto ret = handler->request_get_status(&status);
                                // 控制传输数据阶段多字节字段小端，不能用网络字节序；
                                // USB 2.0 §9.4.5：接口 GET_STATUS 的 wValue 必须为 0，
                                // 非零时行为未定义，与内核 gadget 一致忽略。
                                // 状态非 0 时不带数据阶段
                                if (status == 0) {
                                    vector_append_to_le(result, ret);
                                }
                                break;
                            }
                            case StandardRequest::GetDescriptor: {
                                SPDLOG_TRACE("接口request_get_descriptor");
                                result = handler->request_get_descriptor(setup_packet.value >> 8,
                                                                         setup_packet.value & 0x00FF,
                                                                         setup_packet.length, &status);
                                // 状态非 0 时不带数据阶段（USB 2.0 §9.4.3），
                                // 与设备级描述符请求保持一致
                                if (status != 0) {
                                    result.clear();
                                }
                                if (setup_packet.length < result.size()) {
                                    result.resize(setup_packet.length);
                                }
                                break;
                            }
                            default: {
                                SPDLOG_WARN("Interface Unhandled StandardRequest {}", static_cast<int>(std_request));
                                // 未处理的请求回 EPIPE，不能留在默认 0（StatusOK）上报告成功
                                status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                            }
                        }
                        clamp_to_wlength(result);
                        // 将数据写入 transfer_handle
                        trx->data = std::move(result);
                        trx->actual_length = trx->data.size();
                        trx->data_offset = 0;

                        responder->submit_ret_submit(
                                UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_iso(
                                        seqnum, status, static_cast<std::uint32_t>(trx->actual_length),
                                        std::move(transfer)));
                    }
                }
                else {
                    SPDLOG_ERROR("接口未注册handler，无法处理发去接口的信息");
                    ec = make_error_code(ErrorType::INVALID_ARG);
                    // transfer 析构时自动释放
                    responder->submit_ret_submit(
                            UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                    return;
                }
                break;
            }
            case RequestRecipient::Endpoint: {
                SPDLOG_TRACE("发给端点");
                // USB 2.0 Table 9-2/§9.4.5：端点请求的 wIndex 低字节是端点地址，
                // 高字节保留，非零时设备行为未定义；与内核 gadget 一致忽略高字节
                // （内核用 (w_index & 0x80) >> 3 | (w_index & 0x0f) 取端点号）
                auto find_ret = handle_device.find_ep(setup_packet.index);
                if (find_ret) [[likely]] {
                    // auto &target_ep = find_ret->first;
                    auto &intf = find_ret->second;
                    if (intf) [[likely]] {
                        auto handler = intf->handler;
                        if (handler) [[likely]] {
                            StandardRequest std_request =
                                    static_cast<StandardRequest>(setup_packet.calc_standard_request());
                            if (setup_packet.is_out()) {
                                switch (std_request) {
                                    case StandardRequest::ClearFeature: {
                                        SPDLOG_TRACE("端点request_endpoint_clear_feature");
                                        handler->request_endpoint_clear_feature(setup_packet.value, setup_packet.index,
                                                                                &status);
                                        break;
                                    }
                                    case StandardRequest::SetFeature: {
                                        SPDLOG_TRACE("端点request_endpoint_set_feature");
                                        handler->request_endpoint_set_feature(setup_packet.value, setup_packet.index,
                                                                              &status);
                                        break;
                                    }
                                    default: {
                                        SPDLOG_WARN("Endpoint {:04x} Unhandled StandardRequest {}", setup_packet.index,
                                                    static_cast<int>(std_request));
                                        // 未处理的请求回 EPIPE，不能留在默认 0（StatusOK）上报告成功
                                        status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                                    }
                                }
                                // transfer 析构时自动释放
                                responder->submit_ret_submit(
                                        UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_data(
                                                seqnum, status,
                                                0 // 控制传输 OUT 命令，无数据阶段
                                                ));
                            }
                            else {
                                data_type result{};
                                switch (std_request) {
                                    case StandardRequest::GetStatus: {
                                        SPDLOG_TRACE("端点request_endpoint_get_status");
                                        auto gotten_status =
                                                handler->request_endpoint_get_status(setup_packet.index, &status);
                                        // 控制传输数据阶段多字节字段小端，不能用网络字节序；
                                        // USB 2.0 §9.4.5 Figure 9-6：端点 GET_STATUS 的
                                        // wValue 必须为 0，非零时行为未定义，与内核 gadget
                                        // 一致忽略。状态非 0 时不带数据阶段
                                        if (status == 0) {
                                            vector_append_to_le(result, gotten_status);
                                        }
                                        break;
                                    }
                                    case StandardRequest::SynchFrame: {
                                        SPDLOG_TRACE("端点request_endpoint_sync_frame");
                                        // USB 2.0 §9.4.11：数据阶段返回 2 字节帧号
                                        // （控制传输数据阶段小端）
                                        auto frame = handler->request_endpoint_sync_frame(
                                                static_cast<std::uint8_t>(setup_packet.index), &status);
                                        if (status == 0) {
                                            vector_append_to_le(result, frame);
                                        }
                                        break;
                                    }
                                    default: {
                                        SPDLOG_WARN("Endpoint {:04x} Unhandled StandardRequest {}", setup_packet.index,
                                                    static_cast<int>(std_request));
                                        // 未处理的请求回 EPIPE，不能留在默认 0（StatusOK）上报告成功
                                        status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                                    }
                                }
                                clamp_to_wlength(result);
                                // 将数据写入 transfer_handle
                                trx->data = std::move(result);
                                trx->actual_length = trx->data.size();
                                trx->data_offset = 0;

                                responder->submit_ret_submit(
                                        UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_iso(
                                                seqnum, status, static_cast<std::uint32_t>(trx->actual_length),
                                                std::move(transfer)));
                            }
                        }
                        else {
                            SPDLOG_ERROR("端点{:04x}所在的接口没注册对应handler", setup_packet.value);
                            ec = make_error_code(ErrorType::INVALID_ARG);
                            // transfer 析构时自动释放
                            responder->submit_ret_submit(
                                    UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                            return;
                        }
                    }
                    else {
                        SPDLOG_ERROR("端点{:04x}没有对应的接口", setup_packet.value);
                        ec = make_error_code(ErrorType::INVALID_ARG);
                        // transfer 析构时自动释放
                        responder->submit_ret_submit(
                                UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                        return;
                    }
                }
                else {
                    // USB 2.0 §9.4.1/§9.4.5：引用不存在的端点必须回 Request Error。
                    // 控制传输必须有应答，漏掉 RET_SUBMIT 会让主机的 URB 永久挂起
                    SPDLOG_ERROR("端点{:04x}不存在，返回EPIPE", setup_packet.index);
                    ec = make_error_code(ErrorType::INVALID_ARG);
                    responder->submit_ret_submit(
                            UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                    return;
                }
                break;
            }
            case RequestRecipient::Other: {
                SPDLOG_TRACE("发给其他");
                SPDLOG_WARN("未实现去其他地方的包");
                // transfer 析构时自动释放
                responder->submit_ret_submit(
                        UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                break;
            }
            default: {
                SPDLOG_WARN("未知去往目标");
                // transfer 析构时自动释放
                responder->submit_ret_submit(
                        UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
            }
        }
    }
    else {
        switch (recipient) {
            case RequestRecipient::Device: {
                SPDLOG_TRACE("发给设备的非标准控制传输包");
                handle_non_standard_request_type_control_urb(seqnum, ep, transfer_flags, transfer_buffer_length,
                                                             setup_packet, std::move(transfer), ec);
                break;
            }
            case RequestRecipient::Interface: {
                SPDLOG_TRACE("发给{}号接口的非标准控制传输包", setup_packet.index);
                auto *interface = find_interface_by_number(static_cast<std::uint8_t>(setup_packet.index & 0xFF));
                if (!interface) {
                    SPDLOG_WARN("接口号{}不存在（总共{}个接口），返回EPIPE", setup_packet.index,
                                handle_device.interfaces.size());
                    responder->submit_ret_submit(
                            UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                    return;
                }
                auto handler = interface->handler;
                if (handler) {
                    handler->handle_non_standard_request_type_control_urb(
                            seqnum, ep, transfer_flags, transfer_buffer_length, setup_packet, std::move(transfer), ec);
                }
                else {
                    SPDLOG_ERROR("接口未注册handler，无法处理发往接口的信息");
                    ec = make_error_code(ErrorType::INVALID_ARG);
                    // transfer 析构时自动释放
                    responder->submit_ret_submit(
                            UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                    return;
                }
                break;
            }
            case RequestRecipient::Endpoint: {
                SPDLOG_TRACE("发给{}号地址端口的非标准控制传输包", setup_packet.index);
                auto find_ret = handle_device.find_ep(setup_packet.index);
                if (find_ret) {
                    auto &intf = find_ret->second;
                    if (intf) [[likely]] {
                        auto handler = intf->handler;
                        if (handler) [[likely]] {
                            handler->handle_non_standard_request_type_control_urb_to_endpoint(
                                    seqnum, ep, transfer_flags, transfer_buffer_length, setup_packet,
                                    std::move(transfer), ec);
                        }
                        else {
                            SPDLOG_ERROR("端点{:04x}所在的接口没注册对应handler", setup_packet.index);
                            ec = make_error_code(ErrorType::INVALID_ARG);
                            responder->submit_ret_submit(
                                    UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                            return;
                        }
                    }
                    else {
                        SPDLOG_ERROR("端点{:04x}没有对应的接口", setup_packet.index);
                        ec = make_error_code(ErrorType::INVALID_ARG);
                        responder->submit_ret_submit(
                                UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                        return;
                    }
                }
                else {
                    SPDLOG_ERROR("找不到端点{:04x}", setup_packet.index);
                    ec = make_error_code(ErrorType::INVALID_ARG);
                    responder->submit_ret_submit(
                            UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                    return;
                }
                break;
            }
            case RequestRecipient::Other: {
                SPDLOG_WARN("未实现去其他地方的包");
                // transfer 析构时自动释放
                responder->submit_ret_submit(
                        UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
                break;
            }
            default: {
                SPDLOG_WARN("未知去往目标");
                // transfer 析构时自动释放
                responder->submit_ret_submit(
                        UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
            }
        }
    }
}

void VirtualDeviceHandler::handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, UsbInterface &interface,
                                                std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                                                TransferHandle transfer, std::error_code &ec) {
    if (interface.handler) [[likely]] {
        interface.handler->handle_bulk_transfer(seqnum, ep, transfer_flags, transfer_buffer_length, std::move(transfer),
                                                ec);
    }
    else {
        SPDLOG_ERROR("端点{:04x}所在的接口没注册handler", ep.address);
        // transfer 析构时自动释放
        responder->submit_ret_submit(UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
    }
}

void VirtualDeviceHandler::handle_interrupt_transfer(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                     UsbInterface &interface, std::uint32_t transfer_flags,
                                                     std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                                     std::error_code &ec) {

    if (interface.handler) [[likely]] {
        interface.handler->handle_interrupt_transfer(seqnum, ep, transfer_flags, transfer_buffer_length,
                                                     std::move(transfer), ec);
    }
    else {
        SPDLOG_ERROR("端点{:04x}所在的接口没注册handler", ep.address);
        // transfer 析构时自动释放
        responder->submit_ret_submit(UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
    }
}

void VirtualDeviceHandler::handle_isochronous_transfer(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                       UsbInterface &interface, std::uint32_t transfer_flags,
                                                       std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                                       int num_iso_packets, std::error_code &ec) {
    if (interface.handler) [[likely]] {
        interface.handler->handle_isochronous_transfer(seqnum, ep, transfer_flags, transfer_buffer_length,
                                                       std::move(transfer), num_iso_packets, ec);
    }
    else {
        SPDLOG_ERROR("端点{:04x}所在的接口没注册handler", ep.address);
        // transfer 析构时自动释放
        responder->submit_ret_submit(UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(seqnum, 0));
    }
}

void VirtualDeviceHandler::handle_unlink_seqnum(std::uint32_t unlink_seqnum, std::uint32_t cmd_seqnum) {
    // 一条 UNLINK 只应答一条 RET_UNLINK（对齐内核 vudc v_recv_cmd_unlink：
    // 命中挂起的 URB → status=-ECONNRESET 且不再发 RET_SUBMIT；未命中
    // （已完成/不存在）→ status=0）。多接口设备不能让每个接口 handler 各自
    // 应答，否则主机收到多条同 cmd_seqnum 的应答。
    // 等时 URB 先驻留在调度器队列里，优先在那里取消。
    bool cancelled = false;
    if (use_transfer_scheduler) {
        cancelled = transfer_scheduler.cancel(unlink_seqnum);
    }
    if (!cancelled) {
        for (auto &interface: handle_device.interfaces) {
            if (interface.handler && interface.handler->cancel_pending_urb(unlink_seqnum)) {
                cancelled = true;
                break;
            }
        }
    }
    responder->submit_ret_unlink(UsbIpResponse::UsbIpRetUnlink::create_ret_unlink(
            cmd_seqnum, cancelled ? static_cast<std::uint32_t>(UrbStatusType::StatusECONNRESET) : 0));
}

std::uint8_t VirtualDeviceHandler::request_get_configuration(std::uint32_t *p_status) {
    // USB 2.0 §9.4.2：未配置（Address 状态）返回 0，Configured 状态返回当前
    // bConfigurationValue。不能返回 handle_device.configuration_value——那是
    // 描述符里声明的配置值，SET_CONFIGURATION(0) 后设备实际处于未配置状态
    *p_status = 0;
    return current_configuration;
}

void VirtualDeviceHandler::request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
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

std::uint16_t VirtualDeviceHandler::request_get_status(std::uint32_t *p_status) {
    // USB 3.0 §9.4.5 Figure 9-5：bit0 self-powered、bit1 remote wakeup、
    // bit2 U1 Enable、bit3 U2 Enable、bit4 LTM Enable，其余保留为 0
    *p_status = 0;
    return device_status;
}

void VirtualDeviceHandler::request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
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

void VirtualDeviceHandler::request_set_sel(const data_type &exit_latencies, std::uint16_t w_value,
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

void VirtualDeviceHandler::request_set_isoch_delay(std::uint16_t delay_ns, std::uint32_t *p_status) {
    // USB 3.0 §9.4.11：SET_ISOCH_DELAY 是 SuperSpeed 才有的标准请求
    if (!is_superspeed(get_speed())) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    isoch_delay_ns = delay_ns;
    *p_status = 0;
}

data_type VirtualDeviceHandler::request_get_descriptor(std::uint8_t type, std::uint8_t language_id,
                                                       std::uint16_t descriptor_length, std::uint32_t *p_status) {
    auto desc_type = static_cast<DescriptorType>(type);
    switch (desc_type) {
        case DescriptorType::Device: {
            SPDLOG_TRACE("设备get_device_descriptor");
            return get_device_descriptor(language_id, descriptor_length, p_status);
            break;
        }
        case DescriptorType::Configuration: {
            SPDLOG_TRACE("设备get_configuration_descriptor");
            return get_configuration_descriptor(language_id, descriptor_length, p_status);
            break;
        }
        case DescriptorType::DeviceQualifier: {
            SPDLOG_TRACE("设备get_device_qualifier_descriptor");
            return get_device_qualifier_descriptor(language_id, descriptor_length, p_status);
            break;
        }
        case DescriptorType::BOS: {
            SPDLOG_TRACE("设备get_bos_descriptor");
            return get_bos_descriptor(language_id, descriptor_length, p_status);
            break;
        }
        case DescriptorType::String: {
            SPDLOG_TRACE("设备get_string_descriptor");
            // 走到这里时没有 wIndex 信息（接口级 GET_DESCRIPTOR 极少用于
            // String），语言按设备声明的默认值处理；设备级路径在
            // handle_control_urb 里用 wIndex 直接调用
            return get_string_descriptor(get_string_language_id(), language_id, descriptor_length, p_status);
        }
        case DescriptorType::OtherSpeedConfiguration: {
            SPDLOG_TRACE("设备get_other_speed_descriptor");
            return get_other_speed_descriptor(language_id, descriptor_length, p_status);
            break;
        }
        default: {
            SPDLOG_DEBUG("请求非标准描述符 {:08b}", type);
            return get_custom_descriptor(type, language_id, descriptor_length, p_status);
        }
    }
}

UsbInterface *VirtualDeviceHandler::find_interface_by_number(std::uint16_t interface_number) {
    for (auto &intf: handle_device.interfaces) {
        if (intf.interface_number == interface_number) {
            return &intf;
        }
    }
    return nullptr;
}

std::uint8_t VirtualDeviceHandler::request_get_interface(std::uint16_t intf, std::uint32_t *p_status) {
    auto *interface = find_interface_by_number(intf);
    if (!interface || !interface->handler) {
        SPDLOG_ERROR("接口{}不存在或未注册handler，无法处理", intf);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return -1;
    }
    return interface->handler->request_get_interface(p_status);
}

void VirtualDeviceHandler::request_set_interface(std::uint16_t alternate_setting, std::uint16_t intf,
                                                 std::uint32_t *p_status) {
    auto *interface = find_interface_by_number(intf);
    if (!interface || !interface->handler) {
        SPDLOG_ERROR("接口{}不存在或未注册handler，无法处理", intf);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return;
    }
    interface->handler->request_set_interface(alternate_setting, p_status);
    if (*p_status == 0 && alternate_setting < interface->endpoints.size()) {
        interface->current_altsetting = static_cast<std::uint8_t>(alternate_setting);
    }
}

data_type VirtualDeviceHandler::get_device_descriptor(std::uint16_t language_id, std::uint16_t descriptor_length,
                                                      std::uint32_t *p_status) {
    data_type desc;
    auto speed = static_cast<UsbSpeed>(handle_device.speed);
    // USB 3.0 §9.6.1：SuperSpeed 下 bMaxPacketSize0 是指数编码，唯一合法值
    // 为 9（512 字节）；USB 2.0 下该字段是实际字节数
    auto max_packet_size0 = (speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus)
                                    ? std::uint8_t{9}
                                    : static_cast<std::uint8_t>(handle_device.ep0_in.max_packet_size);
    DeviceDesc{0x12, static_cast<std::uint8_t>(DescriptorType::Device),
               effective_bcd_usb(speed, usb_version), // bcdUSB
               handle_device.device_class, handle_device.device_subclass, handle_device.device_protocol,
               max_packet_size0, // bMaxPacketSize0
               handle_device.vendor_id, handle_device.product_id,
               static_cast<std::uint16_t>(handle_device.device_bcd), // bcdDevice：整个 BCD 值按小端序列化
               string_manufacturer_value, string_product_value, string_serial_value, handle_device.num_configurations}
            .append_to(desc);

    if (descriptor_length < desc.size()) {
        desc.resize(descriptor_length);
    }
    return desc;
}

data_type VirtualDeviceHandler::get_bos_descriptor(std::uint16_t language_id, std::uint16_t descriptor_length,
                                                   std::uint32_t *p_status) {
    // USB 3.0 §9.2.6.6：bcdUSB >= 0x0210 的设备才要求支持 BOS。更低版本设备
    // 收到 GET_DESCRIPTOR(BOS) 属于对设备不存在的描述符请求，按规范回 STALL
    auto speed = static_cast<UsbSpeed>(handle_device.speed);
    if (effective_bcd_usb(speed, usb_version) < 0x0210) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return {};
    }
    bool superspeed = is_superspeed(speed);
    // BOS 头 (5) + USB 2.0 Extension (7)，SuperSpeed 再加设备能力 (10)
    data_type desc;
    BosHeaderDesc{0x05, static_cast<std::uint8_t>(DescriptorType::BOS),
                  static_cast<std::uint16_t>(superspeed ? 22 : 12),
                  static_cast<std::uint8_t>(superspeed ? 2 : 1)}
            .append_to(desc);
    BosUsb20ExtCapDesc{0x07,
                       0x10, // bDescriptorType: DEVICE CAPABILITY
                       0x02, // bDevCapabilityType: USB 2.0 EXTENSION
                       // USB 3.0 §9.6.2.1：SuperSpeed 设备的 USB 2.0 Extension
                       // 描述符必须把 bmAttributes bit1（LPM）置 1
                       static_cast<std::uint32_t>(superspeed ? 0x00000002 : 0x00000000)}
            .append_to(desc);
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
                .append_to(desc);
    }

    if (descriptor_length < desc.size()) {
        desc.resize(descriptor_length);
    }
    return desc;
}

data_type VirtualDeviceHandler::get_configuration_descriptor(std::uint16_t language_id, std::uint16_t descriptor_length,
                                                             std::uint32_t *p_status) {
    const auto speed = static_cast<UsbSpeed>(handle_device.speed);
    const bool superspeed = is_superspeed(speed);
    // USB 3.0 §9.6.3 Table 9-15：SuperSpeed 下 bMaxPower 以 8mA 为单位，
    // USB 2.0 以 2mA 为单位（§9.6.3 Table 9-13），同一个额定电流编码不同
    const auto max_power_unit_ma = superspeed ? USB3_MAX_POWER_UNIT_MA : USB2_MAX_POWER_UNIT_MA;
    data_type desc;
    ConfigHeaderDesc{0x09, static_cast<std::uint8_t>(DescriptorType::Configuration),
                     0x00, // wTotalLength: 循环拼接完成后回填
                     static_cast<std::uint8_t>(handle_device.interfaces.size()), // bNumInterfaces
                     handle_device.configuration_value, // bConfigurationValue
                     string_configuration_value, // iConfiguration
                     // bit7 保留恒 1；bit5 = remote wakeup 能力，必须与
                     // DEVICE_REMOTE_WAKEUP 的 SET_FEATURE 行为一致
                     static_cast<std::uint8_t>(0x80 | (remote_wakeup_supported ? 0x20 : 0x00)),
                     encode_max_power(DEVICE_MAX_POWER_MA, max_power_unit_ma)} // bMaxPower
            .append_to(desc);
    // IAD（接口关联描述符）：多接口功能（RNDIS/UVC 等）在 Windows 上要识别
    // 为复合设备必须有 IAD（对齐内核 gadget 各功能的 *_iad_descriptor）。
    // 功能装配时通过 add_interface_association 登记到设备级；这里在功能首个
    // 接口描述符之前内插（USB 2.0 ECN 要求的位置），并按实际接口号回填
    // bFirstInterface。iFunction 未指定（0）时取首个接口的 iInterface——
    // UVC/UAC 规范要求两者一致，而接口字符串要到 setup_interface_handlers
    // 才分配索引，所以不能要求功能在登记时填好
    for (std::size_t i = 0; i < handle_device.interfaces.size(); i++) {
        auto &intf = handle_device.interfaces[i];
        if (const auto registered = get_interface_association(intf.interface_number)) {
            registered->append_to(desc);
        }
        // 接口未注册 handler 时跳过 class-specific 描述符（与 handle_control_urb 的 EPIPE 处理一致）
        auto class_specific_descriptor =
                intf.handler ? intf.handler->get_class_specific_descriptor() : data_type{};

        auto num_alts = intf.endpoints.size();
        if (num_alts == 0)
            num_alts = 1; // 至少保证 alt 0 如果没有初始化

        // 无端点接口（如纯控制接口）：alt_endpoints 用空列表，防止 endpoints[0] 越界
        static const std::vector<UsbEndpoint> no_endpoints;
        for (std::size_t alt = 0; alt < num_alts; alt++) {
            auto &alt_endpoints = intf.endpoints.empty()
                                          ? no_endpoints
                                          : (alt < intf.endpoints.size() ? intf.endpoints[alt] : intf.endpoints[0]);
            data_type intf_desc;
            InterfaceDesc{0x09, static_cast<std::uint8_t>(DescriptorType::Interface),
                          intf.interface_number, // bInterfaceNumber：严格按 interface_number
                          // 语义（多接口设备由装配方手动填写，见 UsbInterface::interface_number）
                          static_cast<std::uint8_t>(alt), // bAlternateSetting
                          static_cast<std::uint8_t>(alt_endpoints.size()), // bNumEndpoints
                          intf.interface_class, // bInterfaceClass
                          intf.interface_subclass, // bInterfaceSubClass
                          intf.interface_protocol, // bInterfaceProtocol
                          (intf.handler ? intf.handler->get_string_interface_value() : std::uint8_t{0})} // iInterface
                    .append_to(intf_desc);
            // class-specific 描述符默认只放 alt 0（TinyUSB 做法），alt>0 只放端点。
            // 若放所有 alt，UVC 的 config descriptor 会被撑到超过 255 字节导致 Windows 截断解析失败。
            // UAC 的 AS 接口描述符很小且 alt 1 必须有格式描述符，通过 put_class_specific_descriptor_in_all_alts 放行
            bool all_alts = intf.handler && intf.handler->put_class_specific_descriptor_in_all_alts();
            if ((alt == 0 || all_alts) && !class_specific_descriptor.empty()) {
                intf_desc.insert(intf_desc.end(), class_specific_descriptor.begin(), class_specific_descriptor.end());
            }
            for (auto &endpoint: alt_endpoints) {
                // USB 3.0 §9.6.6 Table 9-18：SuperSpeed 下 Bulk 的 wMaxPacketSize
                // 固定 1024，Interrupt/Isochronous 在 bMaxBurst 大于 0 时也固定 1024
                auto max_packet_size = superspeed ? superspeed_max_packet_size(endpoint) : endpoint.max_packet_size;
                EndpointDesc{0x07, static_cast<std::uint8_t>(DescriptorType::Endpoint),
                             endpoint.address, endpoint.attributes, max_packet_size, endpoint.interval}
                        .append_to(intf_desc);

                // USB 3.0 §9.6.5/§9.6.7：SuperSpeed 下每个非 EP0 端点的描述符
                // 后必须紧跟其 Endpoint Companion 描述符，且位于类特定端点
                // 描述符之前（伴随描述符紧跟所属端点描述符）
                if (superspeed && !endpoint.is_ep0()) {
                    make_ss_endpoint_companion(endpoint, max_packet_size).append_to(intf_desc);
                }

                // 端点级类特定描述符由接口 handler 按自己的类规则生成，
                // 设备级基类只负责拼接（不再特判 UAC/UVC）
                if (intf.handler) {
                    auto ep_cs = intf.handler->get_class_specific_endpoint_descriptor(endpoint);
                    intf_desc.insert(intf_desc.end(), ep_cs.begin(), ep_cs.end());
                }
            }
            desc.insert(desc.end(), intf_desc.begin(), intf_desc.end());
        }
    }
    desc[2] = static_cast<std::uint8_t>(desc.size());
    desc[3] = static_cast<std::uint8_t>(desc.size() >> 8);
    if (descriptor_length < desc.size()) {
        desc.resize(descriptor_length);
    }
    return desc;
}

data_type VirtualDeviceHandler::get_string_descriptor(std::uint16_t language_id, std::uint8_t descriptor_index,
                                                      std::uint16_t descriptor_length, std::uint32_t *p_status) {
    // 先尝试虚函数：允许子类处理特殊字符串索引（如 Microsoft OS 0xEE）
    if (auto special = get_special_string_descriptor(descriptor_index)) {
        if (descriptor_length < special->size())
            special->resize(descriptor_length);
        return *special;
    }

    if (descriptor_index == 0) [[unlikely]] {
        // USB 2.0 §9.6.7：字符串描述符索引 0 返回支持的 Language ID 列表
        std::uint16_t langid = get_string_language_id();
        data_type desc = {4,
                          static_cast<std::uint8_t>(DescriptorType::String),
                          static_cast<std::uint8_t>(langid & 0xFF),
                          static_cast<std::uint8_t>(langid >> 8)};
        if (descriptor_length < desc.size()) {
            desc.resize(descriptor_length);
        }
        return desc;
    }

    // USB 2.0 §9.4.3：wIndex 是 Language ID；只支持一种语言，其他 LANGID 回 STALL
    if (language_id != get_string_language_id()) [[unlikely]] {
        SPDLOG_DEBUG("不支持的字符串 Language ID：0x{:04x}", language_id);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return {};
    }

    if (auto string_ret = string_pool.get_string(descriptor_index)) [[likely]] {
        auto &string = string_ret.value();
        // bLength 是单字节（USB 2.0 §9.5），最大 255：2 字节描述符头 + 每字符
        // 2 字节 UTF-16，最多 126 个字符。超长必须截断字符数据，否则 bLength
        // 溢出回绕，主机按 bLength 读取会得到与数据长度不一致的描述符
        constexpr std::size_t max_chars = (255 - 2) / 2;
        auto chars = std::min(string.size(), max_chars);
        data_type desc = {
                static_cast<std::uint8_t>((chars + 1) * 2),
                static_cast<std::uint8_t>(DescriptorType::String),
        };
        for (std::size_t i = 0; i < chars; ++i) {
            desc.push_back(static_cast<std::uint8_t>(string[i]));
            desc.push_back(static_cast<std::uint8_t>(string[i] >> 8));
        }
        if (descriptor_length < desc.size()) {
            desc.resize(descriptor_length);
        }
        return desc;
    }
    else {
        SPDLOG_ERROR("非法字符串描述符索引：{}", descriptor_index);
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return {};
    }
}

data_type VirtualDeviceHandler::get_device_qualifier_descriptor(std::uint8_t language_id,
                                                                std::uint16_t descriptor_length,
                                                                std::uint32_t *p_status) {
    // USB 2.0 §9.6.2: 高速能力设备用 Device_Qualifier 报告另一速度（全速）
    // 的配置信息；全速/低速设备没有该描述符，收到请求回 STALL
    if (static_cast<UsbSpeed>(handle_device.speed) != UsbSpeed::High) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return {};
    }
    // 返回全速模式下的设备描述信息（bMaxPacketSize0 等与高速相同）
    // bcdUSB 用 usb_version 的 operator uint16_t() 编码（BCD：major<<8 |
    // minor<<4 | patch），与 device descriptor 一致，不能只拆 minor/major
    // 漏掉 patch。拆成大小端两字节塞进字节数组描述符
    std::uint16_t bcd_usb = usb_version;
    data_type desc = {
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
    if (descriptor_length < desc.size()) {
        desc.resize(descriptor_length);
    }
    return desc;
}

std::optional<data_type> VirtualDeviceHandler::get_special_string_descriptor(std::uint8_t string_index) {
    (void)string_index;
    return std::nullopt;
}

data_type VirtualDeviceHandler::get_custom_descriptor(std::uint8_t type, std::uint8_t language_id,
                                                      std::uint16_t descriptor_length, std::uint32_t *p_status) {
    // USB 2.0 §9.4.3：设备不支持请求的描述符类型时必须回 Request Error（STALL），
    // 不能留默认 StatusOK 回 0 长度成功应答
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    return {};
}
