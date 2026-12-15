#include "usbipdcpp/device/devices/CdcAcmVirtualInterfaceHandler.h"

#include <algorithm>
#include <chrono>

#include "usbipdcpp/device/UsbClassConstants.h"

namespace usbipdcpp::device {

CdcAcmCommunicationInterfaceHandler::CdcAcmCommunicationInterfaceHandler(UsbInterface &interface) :
    VirtualInterfaceHandler(interface), interrupt_in_ep_(interface_endpoint(interface, 0, 0).address) {
}

UsbInterface CdcAcmCommunicationInterfaceHandler::make_interface(std::uint8_t interrupt_in_ep) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::CDC),
            .interface_subclass = 0x02, // ACM
            .interface_protocol = 0x01, // AT commands
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = interrupt_in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                .max_packet_size = 64,
                                .interval = 16},
            }},
            .interface_string = L"Usbipdcpp CDC ACM Control",
    };
}

std::optional<IadDesc> CdcAcmCommunicationInterfaceHandler::interface_association() const {
    // ACM 的通信/数据两个接口必须靠 IAD 归并成一个功能，Windows usbccgp
    // 才能交给同一个 usbser.sys 实例
    return IadDesc::make(2, static_cast<std::uint8_t>(ClassCode::CDC), 0x02, 0x01);
}

void CdcAcmCommunicationInterfaceHandler::rebuild_class_descriptor_locked() {
    class_descriptor_.clear();
    // Header Functional Descriptor：bcdCDC 1.10
    CdcHeaderFunctionalDesc{0x05, CS_INTERFACE, 0x00, 0x0110}.append_to(class_descriptor_);
    // Call Management：bDataInterface 是数据接口号，装配时由 set_data_handler
    // 关联后取实际接口号（复合设备里 COMM 不从 0 起，硬编码 1 会让主机驱动
    // 找不到数据接口）；未关联时退回单设备形态 COMM=0 → DATA=1
    const auto data_interface = data_handler_ != nullptr
                                        ? static_cast<std::uint8_t>(data_handler_->get_interface().interface_number)
                                        : std::uint8_t{1};
    CdcCallManagementDesc{0x05, CS_INTERFACE, 0x01, 0x00, data_interface}.append_to(class_descriptor_);
    // ACM Functional Descriptor：bmCapabilities bit1 = 支持 Line Coding 与
    // Serial State 通知（Set/Get_Line_Coding、Set_Control_Line_State、
    // SERIAL_STATE 中断通知）
    CdcAcmFunctionalDesc{0x04, CS_INTERFACE, 0x02, 0x02}.append_to(class_descriptor_);
    // Union：bMasterInterface=通信接口号，bSlaveInterface0=数据接口号
    CdcUnionFunctionalDesc{0x05, CS_INTERFACE, 0x06, interface_number(), data_interface}
            .append_to(class_descriptor_);
}

std::size_t CdcAcmCommunicationInterfaceHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    std::lock_guard lock(mutex_);
    const auto length = std::min(out.size(), class_descriptor_.size());
    std::copy_n(class_descriptor_.begin(), length, out.begin());
    return class_descriptor_.size();
}

std::error_code CdcAcmCommunicationInterfaceHandler::on_setup_interface_handlers() {
    {
        std::lock_guard lock(mutex_);
        rebuild_class_descriptor_locked();
    }
    return VirtualInterfaceHandler::on_setup_interface_handlers();
}

void CdcAcmCommunicationInterfaceHandler::on_connection() {
    // 上一会话没被取走的通知不能留给新主机（旧会话的串口状态对新连接无意义）
    std::lock_guard lock(mutex_);
    pending_notification_.reset();
}

void CdcAcmCommunicationInterfaceHandler::on_disconnection() {
    std::lock_guard lock(mutex_);
    pending_notification_.reset();
}

void CdcAcmCommunicationInterfaceHandler::set_data_handler(CdcAcmDataInterfaceHandler *handler) {
    std::lock_guard lock(mutex_);
    data_handler_ = handler;
}

const LineCoding &CdcAcmCommunicationInterfaceHandler::get_line_coding() const {
    return line_coding_;
}

ControlSignalState CdcAcmCommunicationInterfaceHandler::get_control_signal_state() const {
    std::lock_guard lock(mutex_);
    return control_signal_state_;
}

InResult CdcAcmCommunicationInterfaceHandler::on_in(std::uint8_t, std::span<std::uint8_t> buffer) {
    std::lock_guard lock(mutex_);
    // 通知端点只有一个槽位：序列状态变化低频，主机下一次轮询拿到最新值即可
    if (!pending_notification_.has_value()) {
        return InResult::no_data();
    }
    const auto &notification = *pending_notification_;
    const auto length = std::min(buffer.size(), notification.size());
    std::copy_n(notification.begin(), length, buffer.begin());
    pending_notification_.reset();
    return InResult::data(length);
}

ControlResult CdcAcmCommunicationInterfaceHandler::on_control(const SetupPacket &setup,
                                                     std::span<const std::uint8_t> out_data,
                                                     std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class) ||
        setup.calc_recipient() != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
        return ControlResult::stall();
    }

    switch (static_cast<CdcAcmRequest>(setup.request)) {
        case CdcAcmRequest::SetLineCoding: {
            // SET_LINE_CODING 数据阶段固定 7 字节：dwDTERate(4) + bCharFormat +
            // bParityType + bDataBits，多字节字段小端（CDC 1.2 §6.3 Table 13）。
            // 主机只发短包时按实际字节解析，缺失字段保持默认值，
            // 不能 STALL（部分驱动会发不完整请求）
            std::vector<std::uint8_t> bytes(out_data.begin(), out_data.end());
            LineCoding coding = LineCoding::from_bytes(bytes);
            {
                std::lock_guard lock(mutex_);
                line_coding_ = coding;
            }
            on_set_line_coding(coding);
            return ControlResult::handled();
        }
        case CdcAcmRequest::GetLineCoding: {
            LineCoding coding;
            {
                std::lock_guard lock(mutex_);
                coding = line_coding_;
            }
            const auto bytes = coding.to_bytes();
            const auto length = std::min(in_buffer.size(), bytes.size());
            std::copy_n(bytes.begin(), length, in_buffer.begin());
            return ControlResult::data_in(length);
        }
        case CdcAcmRequest::SetControlLineState: {
            // wValue 的 D0 = DTR、D1 = RTS（CDC PSTN 1.2 §6.3.12）
            const auto state = ControlSignalState::from_uint16(setup.value);
            {
                std::lock_guard lock(mutex_);
                control_signal_state_ = state;
            }
            on_set_control_line_state(state);
            // 数据接口按 RTS 决定是否允许发送（流控）
            if (data_handler_ != nullptr) {
                data_handler_->on_rts_changed(state.rts);
            }
            return ControlResult::handled();
        }
        case CdcAcmRequest::SendBreak:
            // wValue 是 break 时长（毫秒），wIndex 是接口号
            on_send_break(setup.value);
            return ControlResult::handled();
        default:
            return ControlResult::stall();
    }
}

void CdcAcmCommunicationInterfaceHandler::send_serial_state_notification(std::uint16_t state_bits) {
    // SERIAL_STATE 通知固定 10 字节（CDC PSTN 1.2 §6.5.4 Table 20）：
    // bmRequestType=0xA1（类/接口/IN）、bNotification=0x20、wValue=0、wIndex=
    // 接口号、wLength=2，后跟 2 字节状态位（D0=DCD，D1=DSR，D2=Break，
    // D3=Ring，D4=Framing，D5=Parity，D6=Overrun）
    std::array<std::uint8_t, 10> notification{
            0xA1,
            0x20, // SERIAL_STATE
            0x00,
            0x00,
            interface_number(),
            0x00,
            0x02,
            0x00,
            static_cast<std::uint8_t>(state_bits & 0xFF),
            static_cast<std::uint8_t>(state_bits >> 8),
    };
    {
        std::lock_guard lock(mutex_);
        pending_notification_ = notification;
    }
    notify_in_ready(interrupt_in_ep_);
}

CdcAcmDataInterfaceHandler::CdcAcmDataInterfaceHandler(UsbInterface &interface) :
    VirtualInterfaceHandler(interface), in_ep_(interface_endpoint(interface, 0, 0).address),
    out_ep_(interface_endpoint(interface, 0, 1).address) {
    // 动态构建在这里按初始容量分配；零堆构建容量由编译期预算决定
    tx_.set_capacity(tx_capacity_);
}

UsbInterface CdcAcmDataInterfaceHandler::make_interface(std::uint8_t in_ep, std::uint8_t out_ep,
                                                        std::uint16_t max_packet_size) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::CDCData),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = max_packet_size,
                                .interval = 0},
                    UsbEndpoint{.address = out_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = max_packet_size,
                                .interval = 0},
            }},
            .interface_string = L"Usbipdcpp CDC ACM Data",
    };
}

void CdcAcmDataInterfaceHandler::set_comm_handler(CdcAcmCommunicationInterfaceHandler *handler) {
    comm_handler_ = handler;
}

void CdcAcmDataInterfaceHandler::on_connection() {
    // 新会话从空队列开始：上一连接残留的 TX/RX 数据不能发给新主机
    {
        std::lock_guard lock(mutex_);
        tx_.clear();
        rx_.clear();
    }
    connected_.store(true, std::memory_order_release);
}

void CdcAcmDataInterfaceHandler::on_disconnection() {
    connected_.store(false, std::memory_order_release);
    // 清空两侧队列：断连后 take_out/send_data 不应再看到旧会话的数据
    {
        std::lock_guard lock(mutex_);
        tx_.clear();
        rx_.clear();
    }
    tx_cv_.notify_all();
    rx_cv_.notify_all();
}

InResult CdcAcmDataInterfaceHandler::on_in(std::uint8_t, std::span<std::uint8_t> buffer) {
    std::vector<std::uint8_t> generated;
    {
        std::lock_guard lock(mutex_);
        if (tx_.empty()) {
            // 允许设备类按需生成；回调不能访问本 handler 的锁
        }
    }
    generated = on_data_requested(static_cast<std::uint16_t>(buffer.size()));

    std::lock_guard lock(mutex_);
    if (!generated.empty()) {
        tx_.prepend(generated);
    }
    if (tx_.empty()) {
        return InResult::no_data();
    }
    const auto length = tx_.read(std::span<std::uint8_t>(buffer.data(), buffer.size()));
    if (tx_.empty()) {
        tx_cv_.notify_all();
    }
    // 不补 ZLP：ACM 是字节流，主机按短包判断本次传输结束即可（zero_packet
    // 只对需要“显式结束”的协议有用）
    return InResult::data(length, false);
}

bool CdcAcmDataInterfaceHandler::can_receive(std::uint8_t, std::size_t length) const {
    std::lock_guard lock(mutex_);
    // 本笔要整段放得下才接收。接收不下时传输层挂起 URB，等价于 USB 2.0
    // §8.5.1 的 NAK（端点没有空间，主机稍后重试），不能截断串口字节流
    return rx_.available() >= length;
}

void CdcAcmDataInterfaceHandler::on_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    (void) address;
    // 先给设备类当场消费的机会（如把数据生成响应塞给 IN 方向）；
    // true 表示已消费，不再进接收队列
    if (on_data_received(data)) {
        return;
    }
    if (data.empty()) {
        // 字节流没有消息边界，ZLP 不携带数据（CDC 1.2 §3.4.2）
        return;
    }
    {
        std::lock_guard lock(mutex_);
        if (rx_.available() < data.size()) {
            // can_receive(length) 已保证有空间；走到这里说明传输层没有按
            // 合同先问长度，整段拒绝而不是写半截（半截串口数据无法恢复）
            return;
        }
        rx_.append(data);
    }
    rx_cv_.notify_one();
}

std::size_t CdcAcmDataInterfaceHandler::send_data(const std::uint8_t *data, std::size_t size) {
    std::size_t written = 0;
    {
        std::lock_guard lock(mutex_);
        const auto capacity = effective_tx_capacity();
        const auto space = capacity > tx_.size() ? capacity - tx_.size() : 0;
        written = tx_.append(std::span<const std::uint8_t>(data, std::min(space, size)));
        if (written > 0) {
            tx_cv_.notify_all();
        }
    }
    if (written > 0) {
        notify_in_ready(in_ep_);
    }
    return written;
}

std::size_t CdcAcmDataInterfaceHandler::send_data(const std::vector<std::uint8_t> &data) {
    return send_data(data.data(), data.size());
}

std::size_t CdcAcmDataInterfaceHandler::send_data(std::vector<std::uint8_t> &&data) {
    return send_data(data.data(), data.size());
}

std::size_t CdcAcmDataInterfaceHandler::send_data(std::string_view data) {
    return send_data(reinterpret_cast<const std::uint8_t *>(data.data()), data.size());
}

std::size_t CdcAcmDataInterfaceHandler::send_data_blocking(const std::uint8_t *data, std::size_t size,
                                                  std::uint32_t timeout_ms) {
    std::size_t written = 0;
    std::unique_lock lock(mutex_);
    auto has_space = [this] {
        return tx_.size() < effective_tx_capacity() || !connected_.load(std::memory_order_acquire);
    };
    if (timeout_ms == 0) {
        tx_cv_.wait(lock, has_space);
    }
    else if (!tx_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_space)) {
        return 0;
    }
    if (!connected_.load(std::memory_order_acquire)) {
        return 0;
    }
    const auto capacity = effective_tx_capacity();
    const auto space = capacity > tx_.size() ? capacity - tx_.size() : 0;
    written = tx_.append(std::span<const std::uint8_t>(data, std::min(space, size)));
    lock.unlock();
    if (written > 0) {
        notify_in_ready(in_ep_);
    }
    return written;
}

std::size_t CdcAcmDataInterfaceHandler::send_data_blocking(const std::vector<std::uint8_t> &data,
                                                  std::uint32_t timeout_ms) {
    return send_data_blocking(data.data(), data.size(), timeout_ms);
}

std::size_t CdcAcmDataInterfaceHandler::send_data_blocking(std::vector<std::uint8_t> &&data,
                                                  std::uint32_t timeout_ms) {
    return send_data_blocking(data.data(), data.size(), timeout_ms);
}

std::size_t CdcAcmDataInterfaceHandler::send_data_blocking(std::string_view data, std::uint32_t timeout_ms) {
    return send_data_blocking(reinterpret_cast<const std::uint8_t *>(data.data()), data.size(), timeout_ms);
}

std::optional<CdcAcmDataInterfaceHandler::OutData> CdcAcmDataInterfaceHandler::take_out(
        std::uint32_t timeout_ms) {
    std::unique_lock lock(mutex_);
    auto has_data = [this] {
        return !rx_.empty() || !connected_.load(std::memory_order_acquire);
    };
    if (timeout_ms == 0) {
        rx_cv_.wait(lock, has_data);
    }
    else if (!rx_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_data)) {
        return std::nullopt;
    }
    if (rx_.empty()) {
        return std::nullopt;
    }
    // 取出整段已缓冲的字节；容量在构造期已保证能容纳一笔 OUT 传输
    OutData data;
    resize_for_overwrite(data, rx_.size());
    const auto length = rx_.read(std::span<std::uint8_t>(data.data(), data.size()));
    resize_for_overwrite(data, length);
    lock.unlock();
    // 队列腾出空间，唤醒 can_receive 期间被传输层挂起的 OUT 请求
    notify_out_ready(out_ep_);
    return data;
}

std::optional<CdcAcmDataInterfaceHandler::OutData> CdcAcmDataInterfaceHandler::try_take_out() {
    std::optional<OutData> data;
    {
        std::lock_guard lock(mutex_);
        if (rx_.empty()) {
            return std::nullopt;
        }
        OutData block;
        resize_for_overwrite(block, rx_.size());
        const auto length = rx_.read(std::span<std::uint8_t>(block.data(), block.size()));
        resize_for_overwrite(block, length);
        data = std::move(block);
    }
    notify_out_ready(out_ep_);
    return data;
}

void CdcAcmDataInterfaceHandler::set_tx_buffer_capacity(std::size_t capacity) {
    std::lock_guard lock(mutex_);
    tx_capacity_ = std::max<std::size_t>(1, capacity);
    // 只在连接建立前调用：动态构建这里分配存储，零堆构建忽略
    tx_.set_capacity(tx_capacity_);
}

void CdcAcmDataInterfaceHandler::set_tx_watermarks(std::size_t high, std::size_t low) {
    std::lock_guard lock(mutex_);
    tx_high_watermark_ = high;
    tx_low_watermark_ = low;
}

std::size_t CdcAcmDataInterfaceHandler::get_tx_buffer_size() const {
    std::lock_guard lock(mutex_);
    return tx_.size();
}

std::size_t CdcAcmDataInterfaceHandler::get_tx_buffer_available() const {
    std::lock_guard lock(mutex_);
    const auto capacity = effective_tx_capacity();
    return capacity > tx_.size() ? capacity - tx_.size() : 0;
}

bool CdcAcmDataInterfaceHandler::get_rts() const {
    return comm_handler_ != nullptr && comm_handler_->get_control_signal_state().rts;
}

} // namespace usbipdcpp::device
