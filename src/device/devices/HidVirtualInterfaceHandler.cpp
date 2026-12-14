#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

#include <algorithm>
#include <chrono>

namespace usbipdcpp::device {

namespace {

constexpr std::uint8_t HID_DESCRIPTOR_TYPE = 0x21;
constexpr std::uint8_t HID_REPORT_DESCRIPTOR_TYPE = 0x22;

constexpr std::uint8_t HID_REQUEST_GET_REPORT = 0x01;
constexpr std::uint8_t HID_REQUEST_GET_IDLE = 0x02;
constexpr std::uint8_t HID_REQUEST_GET_PROTOCOL = 0x03;
constexpr std::uint8_t HID_REQUEST_SET_REPORT = 0x09;
constexpr std::uint8_t HID_REQUEST_SET_IDLE = 0x0A;
constexpr std::uint8_t HID_REQUEST_SET_PROTOCOL = 0x0B;

constexpr std::uint8_t HID_PROTOCOL_BOOT = 0;
constexpr std::uint8_t HID_PROTOCOL_REPORT = 1;

} // namespace

HidVirtualInterfaceHandler::HidVirtualInterfaceHandler(UsbInterface &interface, std::span<const std::uint8_t> report_descriptor) :
    HidVirtualInterfaceHandler(interface,
                               std::vector<std::uint8_t>(report_descriptor.begin(), report_descriptor.end())) {
}

HidVirtualInterfaceHandler::HidVirtualInterfaceHandler(UsbInterface &interface,
                                                       std::vector<std::uint8_t> report_descriptor) :
    VirtualInterfaceHandler(interface),
    in_ep_(interface.endpoints.empty() || interface.endpoints.front().empty()
                   ? std::uint8_t{0x81}
                   : interface.endpoints.front().front().address),
    report_descriptor_storage_(std::move(report_descriptor)),
    report_descriptor_(report_descriptor_storage_) {
    // 报告不会超过中断 IN 端点的 wMaxPacketSize；未知时按 64 字节兜底。
    // 零堆构建下报告缓冲是固定槽位，容量受 in_message_bytes 限制
    if (!interface.endpoints.empty() && !interface.endpoints.front().empty()) {
        const auto packet_size = interface.endpoints.front().front().max_packet_size;
        if (packet_size != 0) {
            max_report_size_ = packet_size;
        }
    }
    if constexpr (config::device_runtime_no_heap) {
        max_report_size_ = std::min<std::size_t>(max_report_size_, config::in_message_bytes);
    }
    const auto report_size = static_cast<std::uint16_t>(report_descriptor_.size());
    // HID 描述符（HID 1.11 §6.2.1）：9 字节，bcdHID=1.11，bNumDescriptors=1，
    // 后跟 Report 描述符类型 0x22 和长度（小端）
    class_descriptor_ = {
            0x09,
            HID_DESCRIPTOR_TYPE,
            0x11,
            0x01, // bcdHID 1.11
            0x00, // bCountryCode
            0x01, // bNumDescriptors
            HID_REPORT_DESCRIPTOR_TYPE,
            static_cast<std::uint8_t>(report_size & 0xFF),
            static_cast<std::uint8_t>(report_size >> 8),
    };
    // 报告描述符不进配置描述符：它只能通过 GET_DESCRIPTOR(0x22) 获取，
    // 否则主机会把报告字节当成后续描述符解析，接口端点全部丢失
}

void HidVirtualInterfaceHandler::on_connection() {
    {
        std::lock_guard lock(state_mutex_);
        // 旧会话没取走的报告不能留给新主机
        pending_reports_.clear();
        // 连接后只有“当前状态和主机上次收到的
        // 报告不同”才补发一帧（例如断连期间按下的键、按钮）。从没上报过
        // 且本次连接前没有任何状态变化时，不补发空报告。
        ReportBuffer report;
        resize_for_overwrite(report, max_report_size_);
        const auto length = fill_report(report);
        if (length > 0) {
            resize_for_overwrite(report, std::min(length, report.size()));
            const bool changed =
                    have_delivered_report_
                            ? (report.size() != last_delivered_report_.size() ||
                               !std::equal(report.begin(), report.end(), last_delivered_report_.begin()))
                            : had_state_change_;
            if (changed) {
                pending_reports_.push_back(std::move(report));
            }
        }
        had_state_change_ = false;
    }
    shutting_down_.store(false, std::memory_order_release);
    connected_.store(true, std::memory_order_release);
    connect_cv_.notify_all();
}

void HidVirtualInterfaceHandler::on_disconnection() {
    {
        std::lock_guard lock(state_mutex_);
        pending_reports_.clear();
    }
    shutting_down_.store(true, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    connect_cv_.notify_all();
}

InResult HidVirtualInterfaceHandler::on_in(std::uint8_t, std::span<std::uint8_t> buffer) {
    std::lock_guard lock(state_mutex_);
    // 报告在 mark_dirty 时已经快照入队：这里逐条弹出，主机取走的就是按键
    // 发生当时的状态，不会被后续状态覆盖
    if (pending_reports_.empty()) {
        return InResult::no_data();
    }
    auto report = std::move(pending_reports_.front());
    pending_reports_.pop_front();
    last_delivered_report_ = report;
    have_delivered_report_ = true;
    const auto length = std::min(buffer.size(), report.size());
    std::copy_n(report.begin(), length, buffer.begin());
    return InResult::data(length);
}

ControlResult HidVirtualInterfaceHandler::on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                         std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class) ||
        setup.calc_recipient() != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
        return ControlResult::stall();
    }

    switch (setup.request) {
        case HID_REQUEST_SET_REPORT:
            // 只有 Output 报告（wValue 高字节=2）有消费者；Input/Feature
            // 报告的 SET_REPORT 不能当成输出报告（例如键盘 LED）处理。
            // HID 1.11 §7.2.2：wValue 高字节是报告类型
            if ((setup.value >> 8) != 2) {
                return ControlResult::handled();
            }
            // 对齐内核 f_hid.c 的 ssreport 模式：无 OUT 端点时 SET_REPORT 经
            // ep0 接收，数据落 set_report_buf 供用户态读取。本项目默认没有
            // 消费者，接受并丢弃；键盘 LED 等需要输出报告的子类重写
            // on_output_report()
            on_output_report(out_data);
            return ControlResult::handled();
        case HID_REQUEST_GET_REPORT: {
            // 控制传输 GET_REPORT 只是兜底：真实报告走中断 IN。HID 1.11
            // §7.2.1：wValue 高字节是报告类型、低字节是 Report ID
            std::lock_guard lock(state_mutex_);
            const auto length = on_get_report(static_cast<std::uint8_t>(setup.value >> 8),
                                              static_cast<std::uint8_t>(setup.value & 0xFF), in_buffer);
            // 子类返回 0 表示不支持该 Report ID/类型：按 Request Error 处理，
            // 不能回 0 长度成功，否则主机会把不支持当成空报告
            if (length == 0) {
                return ControlResult::stall();
            }
            return ControlResult::data_in(length);
        }
        case HID_REQUEST_GET_IDLE:
            if (in_buffer.empty()) {
                return ControlResult::stall();
            }
            // HID 1.11 §7.2.3：GET_IDLE 的 wValue 高字节必须为 0，低字节才是
            // Report ID。不要和 GET_REPORT 的“高字节=Report Type、低字节=
            // Report ID”映射混淆
            in_buffer[0] = static_cast<std::uint8_t>(idle_speed_.load(std::memory_order_relaxed));
            return ControlResult::data_in(1);
        case HID_REQUEST_SET_IDLE:
            // 对齐内核 f_hid.c：无条件接受 SET_IDLE；空闲间隔 = wValue 高字节
            // （4ms 单位），低字节是 Report ID
            idle_speed_.store(static_cast<std::int16_t>(setup.value >> 8), std::memory_order_relaxed);
            return ControlResult::handled();
        case HID_REQUEST_GET_PROTOCOL:
            if (in_buffer.empty()) {
                return ControlResult::stall();
            }
            // 控制传输数据阶段统一小端（GetProtocol 返回 1 字节，大小端无
            // 区别，与 GetStatus 等保持一致）
            in_buffer[0] = boot_protocol_.load(std::memory_order_relaxed) ? HID_PROTOCOL_BOOT
                                                                          : HID_PROTOCOL_REPORT;
            return ControlResult::data_in(1);
        case HID_REQUEST_SET_PROTOCOL:
            // HID 1.11 §7.2.6：只有 Boot 子类接口（bInterfaceSubClass=1）
            // 实现该请求，其余必须 STALL；wValue 只允许 0/1
            if (handle_interface->interface_subclass != 0x01 || (setup.value & 0xFF) > HID_PROTOCOL_REPORT) {
                return ControlResult::stall();
            }
            boot_protocol_.store((setup.value & 0xFF) == HID_PROTOCOL_BOOT, std::memory_order_relaxed);
            return ControlResult::handled();
        default:
            return ControlResult::stall();
    }
}

std::size_t HidVirtualInterfaceHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    const auto length = std::min(out.size(), class_descriptor_.size());
    std::copy_n(class_descriptor_.begin(), length, out.begin());
    // 返回完整长度：空 out 的调用用于计算配置描述符总长
    return class_descriptor_.size();
}

std::size_t HidVirtualInterfaceHandler::class_specific_descriptor_data(std::uint8_t type, std::uint8_t index,
                                                           std::span<std::uint8_t> out) {
    (void) index;
    std::span<const std::uint8_t> source;
    if (type == HID_DESCRIPTOR_TYPE) {
        // GET_DESCRIPTOR(HID) 只返回 9 字节 HID 描述符本身
        source = std::span<const std::uint8_t>(class_descriptor_.data(), 9);
    }
    else if (type == HID_REPORT_DESCRIPTOR_TYPE) {
        source = report_descriptor_;
    }
    else {
        return 0;
    }
    const auto length = std::min(out.size(), source.size());
    std::copy_n(source.begin(), length, out.begin());
    return length;
}

void HidVirtualInterfaceHandler::mark_dirty() {
    bool queued = false;
    {
        std::lock_guard lock(state_mutex_);
        mark_dirty_locked();
        queued = !pending_reports_.empty();
    }
    if (queued) {
        notify_in_ready(in_ep_);
    }
}

void HidVirtualInterfaceHandler::mark_dirty_locked() {
    had_state_change_ = true;
    // 一次状态变化可能产生多份报告（键盘标准键 + Consumer 键）：循环排干，
    // fill_report 返回 0 或派生类报告没有更多内容时停止
    ReportBuffer report;
    resize_for_overwrite(report, max_report_size_);
    for (int emitted = 0; emitted < 8; ++emitted) {
        const auto length = fill_report(report);
        if (length == 0) {
            return;
        }
        const auto bounded = std::min(length, report.size());
        if (pending_reports_.size() >= max_pending_reports_) {
            pending_reports_.pop_front();
        }
        pending_reports_.emplace_back(report.begin(), report.begin() + static_cast<std::ptrdiff_t>(bounded));
        if (!has_pending_report()) {
            return;
        }
    }
}

void HidVirtualInterfaceHandler::set_max_pending_input_reports(std::size_t max_pending) {
    std::lock_guard lock(state_mutex_);
    max_pending_reports_ = std::max<std::size_t>(1, max_pending);
    pending_reports_.set_capacity(max_pending_reports_);
}

bool HidVirtualInterfaceHandler::has_pending_input_reports() const {
    std::lock_guard lock(state_mutex_);
    return !pending_reports_.empty();
}

bool HidVirtualInterfaceHandler::is_connected() const {
    return connected_.load(std::memory_order_acquire);
}

bool HidVirtualInterfaceHandler::wait_for_client(int timeout_ms) {
    std::unique_lock lock(connect_mutex_);
    auto ready = [this] {
        return connected_.load(std::memory_order_acquire) ||
               shutting_down_.load(std::memory_order_acquire);
    };
    if (timeout_ms < 0) {
        connect_cv_.wait(lock, ready);
    }
    else if (!connect_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready)) {
        return false;
    }
    return connected_.load(std::memory_order_acquire);
}

} // namespace usbipdcpp::device
