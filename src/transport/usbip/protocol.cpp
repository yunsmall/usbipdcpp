#include "usbipdcpp/transport/usbip/protocol.h"

#include <algorithm>
#include <filesystem>

#include <asio.hpp>
#include <spdlog/spdlog.h>
#include <variant>
#include "usbipdcpp/core/handler/UrbExecutor.h"
#include "usbipdcpp/transport/usbip/DeviceWire.h"


using namespace usbipdcpp;
using namespace usbipdcpp::usbip;

namespace {

/// 把 socket 读取错误归一化成项目的 ErrorType；协议校验错误（generic_category）保持原样
void normalize_read_error(usbipdcpp::error_code &ec) {
    if (!ec) {
        return;
    }
    if (ec == asio::error::eof) {
        ec = make_error_code(ErrorType::SOCKET_EOF);
    }
    else if (ec.category() != std::generic_category()) {
        // asio 的错误可能落在 system/misc/netdb 等类别，统一按连接错误处理；
        // 只有 from_socket 自己设置的 std::errc（generic）保留给上层区分
        ec = make_error_code(ErrorType::SOCKET_ERR);
    }
}

} // namespace

// ========== 协议实现 ==========

array_data_type<usbipdcpp::calculate_total_size_with_array<
        decltype(UsbIpHeaderBasic::command), decltype(UsbIpHeaderBasic::seqnum), decltype(UsbIpHeaderBasic::devid),
        decltype(UsbIpHeaderBasic::direction), decltype(UsbIpHeaderBasic::ep)>()>
UsbIpHeaderBasic::to_bytes() const {
    return to_network_array(command, seqnum, devid, direction, ep);
}

void UsbIpHeaderBasic::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    unsigned_integral_read_from_socket(sock, ec, seqnum, devid, direction, ep);
}

array_data_type<calculate_total_size_with_array<
        decltype(UsbIpIsoPacketDescriptor::offset), decltype(UsbIpIsoPacketDescriptor::length),
        decltype(UsbIpIsoPacketDescriptor::actual_length), decltype(UsbIpIsoPacketDescriptor::status)>()>
usbipdcpp::usbip::UsbIpIsoPacketDescriptor::to_bytes() const {
    return to_network_array(offset, length, actual_length, status);
}

void usbipdcpp::usbip::UsbIpIsoPacketDescriptor::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    unsigned_integral_read_from_socket(sock, ec, offset, length, actual_length, status);
}

std::vector<std::uint8_t> usbipdcpp::usbip::UsbIpResponse::OpRepDevlist::to_bytes() const {
    std::vector<std::uint8_t> result = to_network_data(USBIP_VERSION, OP_REP_DEVLIST, status, device_count);
    for (auto &device: devices) {
        auto bytes = device_to_wire_with_interfaces(device);
        result.insert(result.end(), bytes.begin(), bytes.end());
    }
    return result;
}

void UsbIpResponse::OpRepDevlist::to_socket(asio::ip::tcp::socket &sock, error_code &ec) const {
    asio::write(sock, asio::buffer(to_network_data(USBIP_VERSION, OP_REP_DEVLIST, status, device_count)), ec);
    for (auto &device: devices) {
        // 连接已断时不再逐设备重试写（与 OpRepImport::to_socket 的失败即返回一致）
        if (ec)
            return;
        asio::write(sock, asio::buffer(device_to_wire_with_interfaces(device)), ec);
    }
}

void UsbIpResponse::OpRepDevlist::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 与 to_socket 对称：status + device_count + 每设备（312 字节固定头部 +
    // 接口计数个 4 字节接口体，接口体数量在设备头部末尾）。version/command
    // 两个字段由调用方在读命令码时消费，不在此读取
    data_read_from_socket(sock, ec, status, device_count);
    if (ec) {
        return;
    }
    devices.clear();
    // device_count 来自网络不可信：恶意服务端可发巨大值，reserve 直接抛
    // bad_alloc 崩溃（防御风格同 CmdSubmit::from_socket 的大小校验）
    devices.reserve(std::min<std::uint32_t>(device_count, 256));
    for (std::uint32_t i = 0; i < device_count; i++) {
        UsbDevice device;
        device_from_socket(device, sock, ec);
        if (ec) {
            return;
        }
        // 接口体紧跟在设备头部之后（device_to_wire_with_interfaces 的格式），
        // 数量由头部末尾的接口计数给出
        for (auto &intf: device.interfaces) {
            interface_from_socket(intf, sock, ec);
            if (ec) {
                return;
            }
        }
        devices.push_back(std::move(device));
    }
}


usbipdcpp::usbip::UsbIpResponse::OpRepDevlist
usbipdcpp::usbip::UsbIpResponse::OpRepDevlist::create_from_devices(const std::vector<std::shared_ptr<UsbDevice>> &devices) {
    std::vector<UsbDevice> ret_devices;
    ret_devices.reserve(devices.size());
    for (auto &device: devices) {
        ret_devices.emplace_back(*device);
    }
    return {.status = 0, .device_count = static_cast<uint32_t>(ret_devices.size()), .devices = std::move(ret_devices)};
}

std::vector<std::uint8_t> usbipdcpp::usbip::UsbIpResponse::OpRepImport::to_bytes() const {
    std::vector<std::uint8_t> result = to_network_data(USBIP_VERSION, OP_REP_IMPORT, status);
    if (status == 0) {
        if (device) {
            vector_append_to_net(result, device_header_to_wire(*device));
        }
    }
    return result;
}

void UsbIpResponse::OpRepImport::to_socket(asio::ip::tcp::socket &sock, error_code &ec) const {
    std::array<asio::const_buffer, 2> buffers;
    auto data1 = to_network_array(USBIP_VERSION, OP_REP_IMPORT, status);
    buffers[0] = asio::buffer(data1);
    if (status == 0) {
        if (device) {
            auto data2 = device_header_to_wire(*device);
            buffers[1] = asio::buffer(data2);
            asio::write(sock, buffers, ec);
        }
        else {
            asio::write(sock, buffers[0], ec);
        }
    }
    else {
        asio::write(sock, buffers[0], ec);
    }
}

void UsbIpResponse::OpRepImport::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 与 to_socket 对称：status 后（成功时）跟设备描述符（312 字节固定头部，
    // 不含接口体，服务端 import 响应只发头部）。version/command 由调用方在读
    // 命令码时消费
    data_read_from_socket(sock, ec, status);
    if (ec) {
        return;
    }
    if (status == 0) {
        device = std::make_shared<UsbDevice>();
        device_from_socket(*device, sock, ec);
    }
}

usbipdcpp::usbip::UsbIpResponse::OpRepImport
usbipdcpp::usbip::UsbIpResponse::OpRepImport::create_on_failure_with_status(std::uint32_t status) {
    return {.status = status, .device = {}};
}

usbipdcpp::usbip::UsbIpResponse::OpRepImport usbipdcpp::usbip::UsbIpResponse::OpRepImport::create_on_failure() {
    return create_on_failure_with_status(static_cast<std::uint32_t>(OperationStatuType::NA));
}

usbipdcpp::usbip::UsbIpResponse::OpRepImport
usbipdcpp::usbip::UsbIpResponse::OpRepImport::create_on_success(std::shared_ptr<UsbDevice> device) {
    return {.status = static_cast<std::uint32_t>(OperationStatuType::OK), .device = std::move(device)};
}


void UsbIpResponse::UsbIpRetSubmit::to_socket(asio::ip::tcp::socket &sock, error_code &ec) const {
    assert(header.command == USBIP_RET_SUBMIT);

    auto data1 = array_add_padding<8>(
            to_network_array(header.to_bytes(), status, actual_length, start_frame, number_of_packets, error_count));

    // 从 transfer 获取数据。入口条件不能只看 actual_length：ISO 传输即使
    // actual_length 为 0（如全包失败/0 字节）也必须由 operator 发送 iso
    // 描述符（vhci 按 number_of_packets 读取，不发会错位）；数据发送
    // length 按 transfer_is_in 计算：IN 传 actual_length（数据回发），OUT
    // 恒为 0（OUT 应答无数据回发，见 stub_tx.c 的 usb_pipein 条件；vhci
    // 对 OUT 也不读数据，传非 0 会把数据误读成 iso 描述符导致校验失败）。
    // 非 ISO 传输 actual_length 为 0 时走 else 分支只发 header——不能把
    // 0 字节的非 ISO 传输放进 op 路径（如存储后端的零拷贝 send_direct 在
    // Windows 上 TransmitFile(0) 会发送整个文件）
    if (transfer && (actual_length > 0 || number_of_packets > 0)) {
        auto *op = transfer.get_operator();
        void *raw_handle = transfer.get();

        asio::write(sock, asio::buffer(data1), ec);
        if (ec) {
            return;
        }

        const std::size_t payload_length =
                op->transfer_is_in(raw_handle) ? static_cast<std::size_t>(actual_length) : 0;
        bool payload_written = false;
        if (payload_length > 0) {
            // 传输层先问 operator 能不能在 socket 上直接发（sendfile 等），
            // 否则从 transfer 的 payload 缓冲普通写出
            DirectTransferIo io{.handle = static_cast<std::intptr_t>(sock.native_handle())};
            payload_written = op->send_direct(raw_handle, io, payload_length, ec);
            if (ec) {
                return;
            }
            if (!payload_written) {
                const auto buffer = op->transfer_buffer(raw_handle);
                const auto offset = op->payload_offset(raw_handle, payload_length);
                if (buffer.size() < offset + payload_length) [[unlikely]] {
                    ec = std::make_error_code(std::errc::no_buffer_space);
                    return;
                }
                if (number_of_packets == 0) {
                    asio::write(sock, asio::buffer(buffer.data() + offset, payload_length), ec);
                }
                else {
                    std::vector<asio::const_buffer> parts;
                    parts.reserve(number_of_packets);
                    for (std::uint32_t i = 0; i < number_of_packets; ++i) {
                        const auto iso = op->get_iso_descriptor(raw_handle, static_cast<int>(i));
                        if (iso.offset > buffer.size() - offset ||
                            iso.actual_length > buffer.size() - offset - iso.offset) [[unlikely]] {
                            ec = std::make_error_code(std::errc::invalid_argument);
                            return;
                        }
                        parts.emplace_back(buffer.data() + offset + iso.offset, iso.actual_length);
                    }
                    asio::write(sock, parts, ec);
                }
            }
        }
        // 等时描述符跟在数据段后面（数据长度 0 时也要发，vhci 按包数读取）
        if (!ec && number_of_packets > 0 && !payload_written) {
            for (std::uint32_t i = 0; i < number_of_packets; ++i) {
                const auto iso = op->get_iso_descriptor(raw_handle, static_cast<int>(i));
                UsbIpIsoPacketDescriptor wire{
                        .offset = iso.offset,
                        .length = iso.length,
                        .actual_length = iso.actual_length,
                        .status = iso.status,
                };
                const auto bytes = wire.to_bytes();
                asio::write(sock, asio::buffer(bytes), ec);
                if (ec) {
                    return;
                }
            }
        }
    }
    else {
        asio::write(sock, asio::buffer(data1), ec);
    }
}

void UsbIpResponse::UsbIpRetSubmit::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 与 to_socket 对称：header 与传输参数共 40 字节，尾随 8 字节 padding，
    // 凑齐内核 usbip_header 的 48 字节（vhci_rx_pdu 一次读 sizeof(usbip_header)，
    // ret_submit 在 union 中占 20 字节，剩余 8 字节本项目以零填充）。
    // command 由本函数设置，不读
    unsigned_integral_and_array_read_from_socket<8>(sock, ec, header.seqnum, header.devid, header.direction, header.ep,
                                                    status, actual_length, start_frame, number_of_packets,
                                                    error_count);
    if (ec) {
        return;
    }
    header.command = USBIP_RET_SUBMIT;

    // 数据阶段不在此读取：RET_SUBMIT 的头部不含方向信息（服务端回包时清零），
    // 无法判断数据阶段是否存在——actual_length 对 OUT 传输只是已接收字节数，
    // 内核 stub 对 OUT 响应不回发数据（stub_tx.c 只在 usb_pipein 时发 buffer）。
    // 内核 vhci 用 seqnum 匹配自己发出的 CMD_SUBMIT，按 URB 方向决定是否读数据
    // （usbip_recv_xbuff 对 OUT 直接跳过）。需要数据阶段的调用方应基于自己的
    // 传输方向，通过 operator 的 transfer_buffer 显式读取
}


usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit
usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit::create_ret_submit(std::uint32_t seqnum, std::uint32_t status,
                                                            std::uint32_t actual_length, std::uint32_t start_frame,
                                                            std::uint32_t number_of_packets, TransferHandle transfer) {
    auto ret = UsbIpRetSubmit{.header = UsbIpHeaderBasic::get_server_header(USBIP_RET_SUBMIT, seqnum),
                              .status = status,
                              .actual_length = actual_length,
                              .start_frame = start_frame,
                              .number_of_packets = number_of_packets,
                              .error_count = 0,
                              .transfer = std::move(transfer)};
    return ret;
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit
usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit::create_ret_submit_ok_without_data(std::uint32_t seqnum,
                                                                            std::uint32_t actual_length) {
    auto ret = UsbIpRetSubmit{.header = UsbIpHeaderBasic::get_server_header(USBIP_RET_SUBMIT, seqnum),
                              .status = static_cast<std::uint32_t>(UrbStatusType::StatusOK),
                              .actual_length = actual_length,
                              .start_frame = 0,
                              .number_of_packets = 0,
                              .error_count = 0};
    return ret;
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit
usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_data(std::uint32_t seqnum,
                                                                                    std::uint32_t status,
                                                                                    std::uint32_t actual_length) {
    auto ret = UsbIpRetSubmit{.header = UsbIpHeaderBasic::get_server_header(USBIP_RET_SUBMIT, seqnum),
                              .status = status,
                              .actual_length = actual_length,
                              .start_frame = 0,
                              .number_of_packets = 0,
                              .error_count = 0};
    return ret;
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit
usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit::create_ret_submit_with_status_and_no_iso(std::uint32_t seqnum,
                                                                                   std::uint32_t status,
                                                                                   std::uint32_t actual_length,
                                                                                   TransferHandle transfer) {
    auto ret = UsbIpRetSubmit{.header = UsbIpHeaderBasic::get_server_header(USBIP_RET_SUBMIT, seqnum),
                              .status = status,
                              .actual_length = actual_length,
                              .start_frame = 0,
                              .number_of_packets = 0,
                              .error_count = 0,
                              .transfer = std::move(transfer)};
    return ret;
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_no_iso(
        std::uint32_t seqnum, std::uint32_t actual_length, TransferHandle transfer) {
    return create_ret_submit_with_status_and_no_iso(seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE),
                                                    actual_length, std::move(transfer));
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit
usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit::create_ret_submit_epipe_without_data(std::uint32_t seqnum,
                                                                               std::uint32_t actual_length) {
    auto ret = UsbIpRetSubmit{.header = UsbIpHeaderBasic::get_server_header(USBIP_RET_SUBMIT, seqnum),
                              .status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE),
                              .actual_length = actual_length,
                              .start_frame = 0,
                              .number_of_packets = 0,
                              .error_count = 0};
    return ret;
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit usbipdcpp::usbip::UsbIpResponse::UsbIpRetSubmit::create_ret_submit_ok_with_no_iso(
        std::uint32_t seqnum, std::uint32_t actual_length, TransferHandle transfer) {
    return create_ret_submit_with_status_and_no_iso(seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusOK),
                                                    actual_length, std::move(transfer));
}

array_data_type<calculate_total_size_with_array<decltype(UsbIpHeaderBasic{}.to_bytes()),
                                                decltype(UsbIpResponse::UsbIpRetUnlink::status)>() +
                24>
UsbIpResponse::UsbIpRetUnlink::to_bytes() const {
    assert(header.command == USBIP_RET_UNLINK);
    auto result = to_network_array(header.to_bytes(), status);
    return array_add_padding<24>(result);
}

void UsbIpResponse::UsbIpRetUnlink::to_socket(asio::ip::tcp::socket &sock, error_code &ec) const {
    SPDLOG_DEBUG("RET_UNLINK to_socket: seqnum={} status={}", header.seqnum, status);
    asio::write(sock, asio::buffer(to_bytes()), ec);
}

void usbipdcpp::usbip::UsbIpResponse::UsbIpRetUnlink::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 与 to_bytes 对称：header 20 字节 + status 4 字节 + 24 字节 padding，
    // 凑齐内核 usbip_header 的 48 字节（ret_unlink 在 union 中只占 4 字节）。
    // command 由本函数设置，不读
    unsigned_integral_and_array_read_from_socket<24>(sock, ec, header.seqnum, header.devid, header.direction,
                                                     header.ep, status);
    if (ec) {
        return;
    }
    header.command = USBIP_RET_UNLINK;
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetUnlink
usbipdcpp::usbip::UsbIpResponse::UsbIpRetUnlink::create_ret_unlink(std::uint32_t seqnum, std::uint32_t status) {
    return {.header = UsbIpHeaderBasic::get_server_header(USBIP_RET_UNLINK, seqnum), .status = status};
}

usbipdcpp::usbip::UsbIpResponse::UsbIpRetUnlink
usbipdcpp::usbip::UsbIpResponse::UsbIpRetUnlink::create_ret_unlink_success(std::uint32_t seqnum) {
    return {.header = UsbIpHeaderBasic::get_server_header(USBIP_RET_UNLINK, seqnum),
            .status = static_cast<std::uint32_t>(UrbStatusType::StatusOK)};
}

array_data_type<calculate_total_size_with_array<decltype(USBIP_VERSION), decltype(OP_REQ_DEVLIST),
                                                decltype(UsbIpCommand::OpReqDevlist::status)>()>
usbipdcpp::usbip::UsbIpCommand::OpReqDevlist::to_bytes() const {
    return to_network_array(USBIP_VERSION, OP_REQ_DEVLIST, status);
}

void UsbIpCommand::OpReqDevlist::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // status 是客户端请求里的保留字段（协议规定为 0），服务端读后忽略：
    // 不 assert status == 0——恶意客户端可发任意值，debug 构建下 assert 失败
    // 会让服务端崩溃（可被远程触发的崩溃点）
    status = read_u32(sock, ec);
}

array_data_type<calculate_total_size_with_array<decltype(USBIP_VERSION), decltype(OP_REQ_IMPORT),
                                                decltype(UsbIpCommand::OpReqImport::status),
                                                decltype(UsbIpCommand::OpReqImport::busid)>()>
usbipdcpp::usbip::UsbIpCommand::OpReqImport::to_bytes() const {
    return to_network_array(USBIP_VERSION, OP_REQ_IMPORT, status, busid);
}

void UsbIpCommand::OpReqImport::to_socket(asio::ip::tcp::socket &sock, error_code &ec) const {
    asio::write(sock, asio::buffer(to_bytes()), ec);
}

void usbipdcpp::usbip::UsbIpCommand::OpReqImport::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    data_read_from_socket(sock, ec, status, busid);
    // 同 OpReqDevlist：不 assert status == 0——status 是请求里的保留字段，
    // 恶意客户端可发任意值，debug 构建下 assert 失败会让服务端崩溃
}

void UsbIpCommand::UsbIpCmdSubmit::to_socket(asio::ip::tcp::socket &sock, error_code &ec) const {
    asio::write(sock,
                asio::buffer(to_network_array(header.to_bytes(), transfer_flags, transfer_buffer_length, start_frame,
                                              number_of_packets, interval, setup.to_bytes())),
                ec);
    if (ec)
        return;
    // 数据阶段只存在于 OUT 方向；IN 方向不发送 payload
    if (header.direction != UsbIpDirection::In && !data.empty()) {
        asio::write(sock, asio::buffer(data), ec);
        if (ec)
            return;
    }
    for (const auto &iso: iso_descriptors) {
        asio::write(sock, asio::buffer(iso.to_bytes()), ec);
        if (ec)
            return;
    }
}

void UsbIpCommand::UsbIpCmdSubmit::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 使用 scatter-gather 一次性读取固定部分
    // header 字段(16字节) + transfer参数(20字节) + setup(8字节) = 44字节
    decltype(SetupPacket{}.to_bytes()) setup_buffer;
    unsigned_integral_and_array_read_from_socket(sock, ec, header.seqnum, header.devid, header.direction, header.ep,
                                                 transfer_flags, transfer_buffer_length, start_frame, number_of_packets,
                                                 interval, setup_buffer);
    if (ec) {
        return;
    }
    // 设置命令类型
    header.command = USBIP_CMD_SUBMIT;

    // 校验端点号：header.ep 是 32 位，转 uint8_t 会截断，恶意客户端可发
    // 溢出值（如 0x100）截断后映射到错误端点。协议中 ep 是端点号且不带
    // 方向位（方向由 direction 字段给出，见 protocol.h 中 UsbIpHeaderBasic::ep
    // 的注释），合法范围 0-0x7F，超范围按协议错误拒绝
    if (header.ep > 0x7F) [[unlikely]] {
        SPDLOG_ERROR("CMD_SUBMIT 端点号非法: {}", header.ep);
        ec = std::make_error_code(std::errc::protocol_error);
        return;
    }

    // 解析 setup packet（小端序）
    setup = SetupPacket::parse(setup_buffer);

    // 检查缓冲区大小，防止恶意大内存分配
    if (transfer_buffer_length > USBIPDCPP_MAX_TRANSFER_BUFFER_SIZE) [[unlikely]] {
        SPDLOG_ERROR("transfer_buffer_length 过大: {}", transfer_buffer_length);
        ec = std::make_error_code(std::errc::no_buffer_space);
        return;
    }

    // 检查等时包数量，防止恶意巨大分配（如 0x7FFFFFFF 导致 libusb_alloc_transfer
    // 分配失败返回 null）。0xFFFFFFFF 是协议中非等时传输的占位值，必须放行
    if (number_of_packets != 0xFFFFFFFF && number_of_packets > USBIPDCPP_MAX_ISO_PACKETS) [[unlikely]] {
        SPDLOG_ERROR("number_of_packets 过大: {}", number_of_packets);
        ec = std::make_error_code(std::errc::no_buffer_space);
        return;
    }
    // payload 与等时描述符不在这里读：只解析固定头。需要完整 URB 的调用方
    // 走 get_cmd_from_socket，由传输层分配并填充 transfer
}

array_data_type<calculate_total_size_with_array<decltype(UsbIpHeaderBasic{}.to_bytes()),
                                                decltype(UsbIpCommand::UsbIpCmdUnlink::unlink_seqnum)>() +
                24>
usbipdcpp::usbip::UsbIpCommand::UsbIpCmdUnlink::to_bytes() const {
    return array_add_padding<24>(to_network_array(header.to_bytes(), unlink_seqnum));
}

void UsbIpCommand::UsbIpCmdUnlink::to_socket(asio::ip::tcp::socket &sock, error_code &ec) const {
    asio::write(sock, asio::buffer(to_bytes()), ec);
}

void UsbIpCommand::UsbIpCmdUnlink::from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 使用 scatter-gather 一次性读取 header 字段 + unlink_seqnum + padding
    unsigned_integral_and_array_read_from_socket<24>(sock, ec, header.seqnum, header.devid, header.direction,
                                                     header.ep, unlink_seqnum);
    if (ec) {
        return;
    }
    // 设置命令类型
    header.command = USBIP_CMD_UNLINK;
}

usbipdcpp::usbip::UsbIpCommand::OpCmdVariant usbipdcpp::usbip::UsbIpCommand::get_op_from_socket(asio::ip::tcp::socket &sock,
                                                                                  usbipdcpp::error_code &ec) {
    auto version = read_u16(sock, ec);
    if (ec) {
        normalize_read_error(ec);
        return OpCmdVariant{};
    }
    if (version != 0 && version != USBIP_VERSION) {
        ec = make_error_code(ErrorType::UNKNOWN_VERSION);
        return OpCmdVariant{};
    }
    auto op = read_u16(sock, ec);
    if (ec) {
        normalize_read_error(ec);
        return OpCmdVariant{};
    }
    SPDLOG_DEBUG("收到op: 0x{:04x}", op);

    switch (op) {
        case OP_REQ_DEVLIST: {
            auto req = OpReqDevlist{};
            req.from_socket(sock, ec);
            if (ec) {
                normalize_read_error(ec);
                return OpCmdVariant{};
            }
            return req;
        }
        case OP_REQ_IMPORT: {
            auto req = OpReqImport{};
            req.from_socket(sock, ec);
            if (ec) {
                normalize_read_error(ec);
                return OpCmdVariant{};
            }
            return req;
        }
        default: {
            ec = make_error_code(ErrorType::UNKNOWN_CMD);
            return UsbIpCommand::OpCmdVariant{};
        }
    }
}

usbipdcpp::usbip::UsbIpCommand::CmdVariant usbipdcpp::usbip::UsbIpCommand::get_cmd_from_socket(
        asio::ip::tcp::socket &sock, UrbExecutor *handler, usbipdcpp::error_code &ec) {
    auto command = read_u32(sock, ec);
    if (ec) {
        normalize_read_error(ec);
        return CmdVariant{};
    }
    SPDLOG_DEBUG("收到command: 0x{:04x}", command);

    switch (command) {
        case USBIP_CMD_SUBMIT: {
            auto cmd = UsbIpCmdSubmit{};
            cmd.from_socket(sock, ec);
            if (ec) {
                normalize_read_error(ec);
                return CmdVariant{};
            }
            if (!handler) [[unlikely]] {
                // 只解析固定部分的调用方（协议兼容性测试等）：没有 handler
                // 就无法分配 transfer，也不应消费 payload
                return cmd;
            }

            const bool out = cmd.header.direction == UsbIpDirection::Out;
            std::uint8_t real_ep = static_cast<std::uint8_t>(cmd.header.ep);
            if (!out) {
                real_ep |= 0x80;
            }
            const int num_iso = (cmd.number_of_packets != 0 && cmd.number_of_packets != 0xFFFFFFFF)
                                        ? static_cast<int>(cmd.number_of_packets)
                                        : 0;

            TransferRequest request{};
            request.id = cmd.header.seqnum;
            request.endpoint = real_ep;
            request.transfer_flags = cmd.transfer_flags;
            request.transfer_buffer_length = cmd.transfer_buffer_length;
            request.start_frame = cmd.start_frame;
            request.number_of_packets = cmd.number_of_packets;
            request.interval = cmd.interval;
            request.setup = cmd.setup;
            // USB/IP 的等时请求总带逐包描述符；长度为 0 的包是合法的，
            // 桥不能把它当成“描述符缺失”去按 max_packet_size 顶替
            request.iso_descriptors_provided = num_iso > 0;

            auto *leaf_op = handler->transfer_operator()->get_operator_for_ep(real_ep);
            void *raw = leaf_op->alloc_transfer_handle(request);
            if (!raw) [[unlikely]] {
                ec = std::make_error_code(std::errc::no_buffer_space);
                return CmdVariant{};
            }
            cmd.transfer = TransferHandle(raw, leaf_op);

            // OUT payload：先问 operator 能否在 socket 上直通，否则读进它的
            // payload 缓冲
            if (out && cmd.transfer_buffer_length > 0) {
                DirectTransferIo io{.handle = static_cast<std::intptr_t>(sock.native_handle())};
                const bool handled = leaf_op->receive_direct(raw, io, cmd.transfer_buffer_length, ec);
                if (!handled && !ec) {
                    const auto buffer = leaf_op->transfer_buffer(raw);
                    const auto offset = leaf_op->payload_offset(raw, cmd.transfer_buffer_length);
                    if (buffer.size() < offset + cmd.transfer_buffer_length) [[unlikely]] {
                        ec = std::make_error_code(std::errc::no_buffer_space);
                        return CmdVariant{};
                    }
                    asio::read(sock, asio::buffer(buffer.data() + offset, cmd.transfer_buffer_length), ec);
                    if (ec) {
                        return CmdVariant{};
                    }
                    leaf_op->set_actual_length(raw, cmd.transfer_buffer_length);
                    leaf_op->payload_received(raw, cmd.transfer_buffer_length);
                }
                if (ec) {
                    return CmdVariant{};
                }
            }

            // 等时描述符紧随 payload；operator 校验非法描述符
            for (int i = 0; i < num_iso; ++i) {
                UsbIpIsoPacketDescriptor wire{};
                wire.from_socket(sock, ec);
                if (ec) {
                    normalize_read_error(ec);
                    return CmdVariant{};
                }
                const IsoPacketDescriptor desc{
                        .offset = wire.offset,
                        .length = wire.length,
                        .actual_length = wire.actual_length,
                        .status = wire.status,
                };
                if (!leaf_op->set_iso_descriptor(raw, i, desc)) {
                    ec = std::make_error_code(std::errc::invalid_argument);
                    return CmdVariant{};
                }
            }
            return cmd;
        }
        case USBIP_CMD_UNLINK: {
            auto cmd = UsbIpCmdUnlink{};
            cmd.from_socket(sock, ec);
            if (ec) {
                normalize_read_error(ec);
                return CmdVariant{};
            }
            return cmd;
        }
        default: {
            ec = make_error_code(ErrorType::UNKNOWN_CMD);
            return CmdVariant{};
        }
    }
}
