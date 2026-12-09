#include "usbipdcpp/device/HidVirtualInterfaceHandler.h"

#include "usbipdcpp/utils/utils.h"

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
using namespace usbipdcpp::device;

// ========== 中断传输处理 ==========

void usbipdcpp::device::HidVirtualInterfaceHandler::handle_interrupt_transfer(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                                      std::uint32_t transfer_flags,
                                                                      std::uint32_t transfer_buffer_length,
                                                                      TransferHandle transfer, std::error_code &ec) {
    if (ep.is_in()) {
        // 中断 IN：主机请求输入报告
        // 先把请求挂进通道，再让子类现场生成报告（pull 模型）。顺序不能反：
        // 子类在 on_input_report_requested 里调用 send_input_report 时，通道
        // 里已有挂起请求，数据可以直接写进 transfer，稳态下零消息缓冲分配
        input_channel.on_in_request(ep.address, seqnum, transfer_buffer_length, std::move(transfer));
        on_input_report_requested(transfer_buffer_length);
    }
    else {
        // 中断 OUT：主机发送输出报告。数据可能由传输层直接放在端点缓冲里，
        // 统一用 operator 视图读取
        auto *trx = GenericTransfer::from_handle(transfer.get());
        const auto view = trx->payload_span();
        const auto report = std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>(view.data()), view.size());
        const auto received_size = static_cast<std::uint32_t>(report.size());
        on_output_report_received(report);

        // transfer 析构时自动释放
        responder->submit(
                TransferCompletion::ok(seqnum, received_size));
    }
}

// ========== 发送输入报告 ==========

void usbipdcpp::device::HidVirtualInterfaceHandler::send_input_report(std::span<const std::uint8_t> data) {
    // 有挂起请求时直接写进 transfer（稳态零分配）；否则入缓冲等待
    // （超上限丢最旧，见 MAX_PENDING_INPUT_REPORTS）
    input_channel.push(data);
}

// ========== 回调默认实现 ==========

void usbipdcpp::device::HidVirtualInterfaceHandler::on_input_report_requested(std::uint16_t length) {
    // 默认空实现，子类可重写
}

void usbipdcpp::device::HidVirtualInterfaceHandler::on_output_report_received(std::span<const std::uint8_t> data) {
    // 默认空实现，子类可重写
}

// ========== 连接生命周期 ==========

void usbipdcpp::device::HidVirtualInterfaceHandler::on_new_connection(TransferResponder &current_session, error_code &ec) {
    // 父类先设 session 指针（通道应答请求要用），再绑定通道并重置断连状态
    VirtualInterfaceHandler::on_new_connection(current_session, ec);
    input_channel.on_new_connection(&current_session);
}

void usbipdcpp::device::HidVirtualInterfaceHandler::on_disconnection(std::error_code &ec) {
    // 先清通道（缓冲 + 挂起请求，TransferHandle 析构时自动释放），再调父类清 session
    input_channel.on_disconnection();
    VirtualInterfaceHandler::on_disconnection(ec);
}

// ========== UNLINK 处理 ==========

bool usbipdcpp::device::HidVirtualInterfaceHandler::cancel_pending_urb(std::uint32_t unlink_seqnum) {
    // 只报告是否取消，应答由设备级汇总后统一提交（多接口设备不能各回一条
    // RET_UNLINK，否则主机收到重复应答）。内核 vudc 也是命中才回
    // -ECONNRESET、未命中回 0（vudc_rx.c v_recv_cmd_unlink）
    return input_channel.cancel_pending(unlink_seqnum);
}

// ========== 控制请求处理 ==========

void usbipdcpp::device::HidVirtualInterfaceHandler::handle_non_standard_request_type_control_urb(
        std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
        const SetupPacket &setup_packet, TransferHandle transfer, std::error_code &ec) {
    auto *trx = GenericTransfer::from_handle(transfer.get());
    auto type = static_cast<RequestType>(setup_packet.calc_request_type());
    switch (type) {
        case RequestType::Class: {
            auto request = static_cast<HIDRequest>(setup_packet.request);
            std::uint32_t status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
            if (!setup_packet.is_out()) {
                data_type result;
                switch (request) {
                    case HIDRequest::GetIdle: {
                        // HID 1.11 §7.2.3：GET_IDLE 的 wValue 高字节必须为 0，
                        // 低字节才是 Report ID（与 GET_REPORT 的"高字节=Report
                        // Type、低字节=Report ID"不同，别把这里的映射改成
                        // 高字节当 Report ID）。第一个参数只为与 GET_REPORT
                        // 的调用形式保持一致，恒为 0
                        result = request_get_idle(static_cast<std::uint8_t>(setup_packet.value >> 8),
                                                  static_cast<std::uint8_t>(setup_packet.value & 0x00FF),
                                                  setup_packet.length, &status);
                        if (setup_packet.length < result.size()) {
                            result.resize(setup_packet.length);
                        }
                        break;
                    }
                    case HIDRequest::GetProtocol: {
                        auto ret = request_get_protocol(&status);
                        // 控制传输数据阶段统一小端（GetProtocol 返回 1 字节，
                        // 大小端无区别，与 GetStatus 等保持一致）
                        vector_append_to_le(result, ret);
                        break;
                    }
                    case HIDRequest::GetReport: {
                        result = request_get_report(setup_packet.value >> 8, setup_packet.value, setup_packet.length,
                                                    &status);
                        if (setup_packet.length < result.size()) {
                            result.resize(setup_packet.length);
                        }
                        break;
                    }
                    default: {
                        SPDLOG_ERROR("Unknown HID request 0x{:x}", setup_packet.request);
                        status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                    }
                }
                // 将数据写入 transfer_handle
                if (status != 0) {
                    // 失败（如未知请求回 EPIPE）不能当成功应答：数据阶段清空，
                    // 由 status 让主机看到 STALL
                    result.clear();
                }
                trx->data = std::move(result);
                trx->actual_length = trx->data.size();
                trx->data_offset = 0;

                responder->submit(TransferCompletion::with_transfer(
                        seqnum, status, static_cast<std::uint32_t>(trx->actual_length), std::move(transfer)));
            }
            else {
                // 从 transfer_handle 获取 OUT 数据：主机可能只发短包，
                // 声明的 wLength 不能超过实际收到的字节数
                const auto copy_len = std::min<std::size_t>(transfer_buffer_length, trx->data.size());
                data_type out_data(trx->data.begin(), trx->data.begin() + copy_len);
                switch (request) {
                    case HIDRequest::SetIdle: {
                        request_set_idle(setup_packet.value >> 8, &status);
                        break;
                    }
                    case HIDRequest::SetProtocol: {
                        request_set_protocol(setup_packet.value, &status);
                        break;
                    }
                    case HIDRequest::SetReport: {
                        request_set_report(setup_packet.value >> 8, setup_packet.value, setup_packet.length, out_data,
                                           &status);
                        break;
                    }
                    default: {
                        SPDLOG_ERROR("Unknown HID request 0x{:x}", setup_packet.request);
                        status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
                    }
                }
                // transfer 析构时自动释放
                responder->submit(
                        TransferCompletion::with_status(seqnum, status, 0));
            }
            break;
        }
        default: {
            handle_non_hid_request_type_control_urb(seqnum, ep, transfer_flags, transfer_buffer_length, setup_packet,
                                                    std::move(transfer), ec);
        }
    }
}

usbipdcpp::data_type usbipdcpp::device::HidVirtualInterfaceHandler::request_get_descriptor(std::uint8_t type,
                                                                                   std::uint8_t language_id,
                                                                                   std::uint16_t descriptor_length,
                                                                                   std::uint32_t *p_status) {
    auto hid_type = static_cast<HidDescriptorType>(type);
    switch (hid_type) {
        case HidDescriptorType::Hid: {
            // HID 1.11 §7.1.1：主机用 GET_DESCRIPTOR(HID, 0x21) 单独取
            // HID 类描述符（bNumDescriptors/wDescriptorLength），
            // 不能只依赖配置描述符里内嵌的那一份
            return get_class_specific_descriptor();
        }
        case HidDescriptorType::Report: {
            return get_report_descriptor();
        }
        default: {
            SPDLOG_ERROR("Unimplement descriptor type: {:x}", static_cast<std::uint32_t>(hid_type));
            *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
            return {};
        }
    }
}

usbipdcpp::data_type usbipdcpp::device::HidVirtualInterfaceHandler::get_class_specific_descriptor() {
    auto report_descriptor_size = get_report_descriptor_size();
    return {
            0x09, // bLength
            HidDescriptorType::Hid, // bDescriptorType: HID
            0x11,
            0x01, // bcdHID 1.11
            0x00, // bCountryCode
            0x01, // bNumDescriptors
            HidDescriptorType::Report, // bDescriptorType[0] HID
            static_cast<std::uint8_t>(report_descriptor_size),
            static_cast<std::uint8_t>(report_descriptor_size >> 8), // wDescriptorLength[0]
    };
}

// ========== 非HID请求默认实现 ==========

void usbipdcpp::device::HidVirtualInterfaceHandler::handle_non_hid_request_type_control_urb(
        std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
        const SetupPacket &setup_packet, TransferHandle transfer, std::error_code &ec) {
    // transfer 析构时自动释放
    responder->submit(TransferCompletion::stalled(seqnum, 0));
}

// ========== 报告请求默认实现 ==========

usbipdcpp::data_type usbipdcpp::device::HidVirtualInterfaceHandler::request_get_report(std::uint8_t type,
                                                                               std::uint8_t report_id,
                                                                               std::uint16_t length,
                                                                               std::uint32_t *p_status) {
    // 形式响应（对齐内核 f_hid.c hidg_setup：GET_REPORT 返回全 0 空报告，
    // 长度由主机 wLength 决定）。真实报告数据走中断 IN 端点，控制传输
    // GET_REPORT 只是兜底应答；子类需要真实数据时重写
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
    return data_type(length, 0);
}

void usbipdcpp::device::HidVirtualInterfaceHandler::request_set_report(std::uint8_t type, std::uint8_t report_id,
                                                               std::uint16_t length, const data_type &data,
                                                               std::uint32_t *p_status) {
    // 对齐内核 f_hid.c ssreport 模式（无 OUT 端点时 SET_REPORT 经 ep0 接收，
    // 数据落 set_report_buf 供用户态读取）。本项目默认没有消费者，接受并
    // 丢弃；子类需要输出报告（如键盘 LED）时重写本函数
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
}
