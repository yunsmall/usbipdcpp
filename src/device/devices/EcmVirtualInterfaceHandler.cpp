#include "usbipdcpp/device/devices/EcmVirtualInterfaceHandler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <type_traits>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/UsbClassConstants.h"

namespace usbipdcpp::device {

using namespace usbipdcpp::device;

namespace {

/// 通知待发上限 30 条：网络状态通知低频（连接/速率变化才一条），正常使用
/// 远低于此；上限只是防主机长期不读时内存堆积，超限丢最旧
constexpr std::size_t max_pending_notifications = 30;

/// 把一段数据装进消息容器：零堆的 FixedVector 用 try_assign，普通构建用 assign
template<typename Container>
bool assign_frame(Container &container, std::span<const std::uint8_t> data) {
    return try_assign_bytes(container, data.begin(), data.end());
}

} // namespace

// ==================== EcmCommunicationInterfaceHandler ====================

EcmCommunicationInterfaceHandler::EcmCommunicationInterfaceHandler(UsbInterface &handle_interface,
                                                 std::array<std::uint8_t, 6> mac_address) :
    VirtualInterfaceHandler(handle_interface),
    interrupt_in_ep_(interface_endpoint(handle_interface, 0, 0).address), mac_address_(mac_address) {
    notifications_.set_capacity(max_pending_notifications);
}

void EcmCommunicationInterfaceHandler::rebuild_class_descriptor_locked() {
    // Header + Union + Ethernet Networking（对齐内核 f_ecm.c 的 ecm_*_descriptor）
    class_descriptor_.clear();
    CdcHeaderFunctionalDesc{0x05, CS_INTERFACE, 0x00, 0x0110 /* bcdCDC: 1.10 */}.append_to(
            class_descriptor_);

    const auto data_interface = data_handler_ != nullptr
                                        ? static_cast<std::uint8_t>(data_handler_->get_interface().interface_number)
                                        : std::uint8_t{1};
    // Union：bMasterInterface=本接口号，bSlaveInterface0=数据接口号。复合设备
    // 里通信接口不一定从 0 起，必须从关联 handler 取实际接口号，硬编码会让
    // 主机驱动找不到数据接口；未关联时退回单设备形态 COMM=0 → DATA=1。
    CdcUnionFunctionalDesc{0x05, CS_INTERFACE, 0x06, interface_number(), data_interface}.append_to(
            class_descriptor_);

    CdcEthernetFunctionalDesc{0x0D, CS_INTERFACE, 0x0F /* EthernetNetworking */, mac_string_index_,
                              0, // bmEthernetStatistics: 不收集统计
                              1514, // wMaxSegmentSize: 对齐内核 ETH_FRAME_LEN
                              0, // wNumberMCFilters
                              0} // bNumberPowerFilters
            .append_to(class_descriptor_);
}

std::size_t EcmCommunicationInterfaceHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    std::lock_guard lock(mutex_);
    const auto length = std::min(out.size(), class_descriptor_.size());
    std::copy_n(class_descriptor_.begin(), length, out.begin());
    return class_descriptor_.size();
}

std::error_code EcmCommunicationInterfaceHandler::on_setup_interface_handlers() {
    if (mac_string_index_ == 0) {
        char hex[13];
        // iMACAddress 是 12 个大写 hex 字符的 Unicode 字符串，cdc_ether 主机驱动
        // 按这个格式解析 MAC；长度和大小写都不能变
        std::snprintf(hex, sizeof(hex), "%02X%02X%02X%02X%02X%02X", mac_address_[0], mac_address_[1],
                      mac_address_[2], mac_address_[3], mac_address_[4], mac_address_[5]);
        std::wstring text;
        text.reserve(12);
        for (char c: hex) {
            if (c == '\0') {
                break;
            }
            text.push_back(static_cast<wchar_t>(c));
        }
        auto index = get_string_pool().try_new_string(text);
        if (!index) {
            return make_error_code(ErrorType::STRING_POOL_FULL);
        }
        mac_string_index_ = *index;
    }
    {
        std::lock_guard lock(mutex_);
        rebuild_class_descriptor_locked();
    }
    return VirtualInterfaceHandler::on_setup_interface_handlers();
}

UsbInterface EcmCommunicationInterfaceHandler::make_interface(std::uint8_t interrupt_in_ep) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::CDC),
            .interface_subclass = 0x06, // Ethernet Networking Control Model
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = interrupt_in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                // 16 字节：8 字节通知头 + CONNECTION_SPEED_CHANGE 的 8 字节数据
                                .max_packet_size = 16,
                                // 对齐内核 ECM_STATUS_INTERVAL_MS=32ms（Full Speed）
                                .interval = 32},
            }},
            .interface_string = L"Usbipdcpp CDC ECM Control",
    };
}

std::optional<IadDesc> EcmCommunicationInterfaceHandler::interface_association() const {
    // IAD 是功能属性、不属于单个接口：ECM 的通信接口 + 数据接口必须靠它
    // 归并成一个功能，Windows usbccgp 才能把两个接口交给同一个 cdc_ether
    // 实例；IAD 本身由 EcmFunction 装配时登记，bFirstInterface 由 DeviceHandler 回填
    return IadDesc::make(2, static_cast<std::uint8_t>(ClassCode::CDC), 0x06, 0x00);
}

InResult EcmCommunicationInterfaceHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    if (address != interrupt_in_ep_) {
        return InResult::no_data();
    }
    std::lock_guard lock(mutex_);
    if (notifications_.empty()) {
        return InResult::no_data();
    }
    auto &notification = notifications_.front();
    const auto length = std::min(buffer.size(), notification.size());
    std::copy_n(notification.begin(), length, buffer.begin());
    notifications_.pop_front();
    return InResult::data(length);
}

void EcmCommunicationInterfaceHandler::push_notification(std::vector<std::uint8_t> notification) {
    {
        std::lock_guard lock(mutex_);
        // 状态通知只保留最新：通知低频，主机长期不读时丢旧保新，避免内存增长
        if (notifications_.size() >= max_pending_notifications) {
            notifications_.pop_front();
        }
        // 用区间构造统一两种构建：零堆版逐字节截断到槽位上限
        notifications_.emplace_back(notification.begin(), notification.end());
    }
    notify_in_ready(interrupt_in_ep_);
}

void EcmCommunicationInterfaceHandler::send_network_connection(bool up) {
    // NETWORK_CONNECTION 通知：状态放 wValue（0/1），无数据字节，对齐内核
    // ecm_do_notify
    push_notification(make_cdc_notification(EcmNotification::NetworkConnection, up ? 1 : 0, interface_number(),
                                            nullptr, 0));
}

void EcmCommunicationInterfaceHandler::send_speed_change(std::uint32_t up_speed, std::uint32_t down_speed) {
    // CONNECTION_SPEED_CHANGE 数据 8 字节：上行/下行各 4 字节小端（bps），
    // 对齐内核 ecm_do_notify
    std::uint8_t data[8];
    for (int i = 0; i < 4; ++i) {
        data[i] = static_cast<std::uint8_t>((up_speed >> (i * 8)) & 0xFF);
        data[4 + i] = static_cast<std::uint8_t>((down_speed >> (i * 8)) & 0xFF);
    }
    push_notification(
            make_cdc_notification(EcmNotification::ConnectionSpeedChange, 0, interface_number(), data, sizeof(data)));
}

ControlResult EcmCommunicationInterfaceHandler::on_control(const SetupPacket &setup,
                                                  std::span<const std::uint8_t> out_data,
                                                  std::span<std::uint8_t> in_buffer) {
    (void) out_data;
    (void) in_buffer;
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class) ||
        setup.calc_recipient() != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
        return ControlResult::stall();
    }
    if (setup.is_in()) {
        // 统计/电源过滤在描述符里声明了不支持
        return ControlResult::stall();
    }
    if (static_cast<EcmRequest>(setup.request) == EcmRequest::SetEthernetPacketFilter) {
        // CDC ECM 1.2 §6.2.4：无数据阶段，wValue 是过滤位图、wIndex 是
        // 接口号；wLength != 0 属于非法请求（对齐内核 ecm_setup）
        if (setup.length != 0) {
            return ControlResult::stall();
        }
        packet_filter_ = setup.value;
        on_set_packet_filter(packet_filter_);
        return ControlResult::handled();
    }
    return ControlResult::stall();
}

void EcmCommunicationInterfaceHandler::on_set_packet_filter(std::uint16_t filter) {
    (void) filter;
}

void EcmCommunicationInterfaceHandler::on_connection() {
    std::lock_guard lock(mutex_);
    notifications_.clear();
}

void EcmCommunicationInterfaceHandler::on_disconnection() {
    std::lock_guard lock(mutex_);
    notifications_.clear();
}

// ==================== EcmDataInterfaceHandler ====================

EcmDataInterfaceHandler::EcmDataInterfaceHandler(UsbInterface &handle_interface, NetworkBackend *backend) :
    // alt 0 是零带宽设置，bulk 端点在 alt 1
    VirtualInterfaceHandler(handle_interface), in_ep_(interface_endpoint(handle_interface, 1, 0).address),
    out_ep_(interface_endpoint(handle_interface, 1, 1).address),
    max_packet_size_(interface_endpoint(handle_interface, 1, 0).max_packet_size), backend_(backend) {
    if (backend_ != nullptr) {
        backend_->set_send_to_host([this](const std::uint8_t *data, std::size_t size) {
            send_frame(data, size);
        });
    }
}

EcmDataInterfaceHandler::~EcmDataInterfaceHandler() {
    if (backend_ != nullptr) {
        backend_->set_send_to_host({});
    }
}

UsbInterface EcmDataInterfaceHandler::make_interface(std::uint8_t in_ep, std::uint8_t out_ep,
                                            std::uint16_t max_packet_size) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::CDCData),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {
                    {},
                    {UsbEndpoint{.address = in_ep,
                                 .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                 .max_packet_size = max_packet_size,
                                 .interval = 0},
                     UsbEndpoint{.address = out_ep,
                                 .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                 .max_packet_size = max_packet_size,
                                 .interval = 0}},
            },
            .interface_string = L"Usbipdcpp CDC ECM Data",
    };
}

InResult EcmDataInterfaceHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    if (address != in_ep_) {
        return InResult::no_data();
    }
    std::lock_guard lock(mutex_);
    finalize_direct_in_locked();
    // 传输层正在直连发送：同一帧不能再通过 on_in 发第二次
    if (direct_in_owned_.load(std::memory_order_relaxed)) {
        return InResult::no_data();
    }
    // 每次 IN 服务发一帧：ECM 以太网帧按短包/ZLP 分界（CDC ECM 1.2
    // §3.3.1），一次请求里塞多帧会让主机无法判断帧边界
    if (tx_frames_.empty()) {
        return InResult::no_data();
    }
    auto frame = std::move(tx_frames_.front());
    tx_frames_.pop_front();
    const auto length = std::min(buffer.size(), frame.size());
    std::copy_n(frame.begin(), length, buffer.begin());
    return InResult::data(length);
}

bool EcmDataInterfaceHandler::can_receive(std::uint8_t address, std::size_t length) const {
    (void) length;
    if (address != out_ep_) {
        return false;
    }
    std::lock_guard lock(mutex_);
    // 接收队列满时不再挂接收请求，让主机端按 USB 2.0 §8.5.1 收到 NAK
    // 并稍后重试，靠传输层背压而非无限占内存。
    // 长度不参与判断：ECM 的段边界由短包/ZLP 决定（ECM 1.2 §3.3.1），
    // 一笔超长段必须收到边界才能丢弃并恢复，NAK 它就会永久卡住主机；
    // 段超过预算时 on_out 整段丢弃，不会把半帧交给上层。
    return !rx_frames_.full();
}

void EcmDataInterfaceHandler::on_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    if (address != out_ep_) {
        return;
    }

    RxFrame frame;
    {
        std::lock_guard lock(mutex_);
        // ECM 帧边界：短包（长度不是 max packet size 的整数倍）或 ZLP 表示
        // 一帧结束（CDC ECM 1.2 §3.3.1）。短包后若还有字节，它们属于下一帧，
        // 但主机不会在同一个请求里跨帧发送，直接清空缓冲
        const bool frame_end =
                data.empty() || (max_packet_size_ != 0 && data.size() % max_packet_size_ != 0);

        if (dropping_frame_) {
            // 上一段超过预算：丢弃到边界为止，下一段重新同步
            if (frame_end) {
                dropping_frame_ = false;
                out_frame_buffer_.clear();
            }
            return;
        }
        if (!out_frame_buffer_.append(data)) {
            // 段超过通告的 MTU/缓冲预算。主机的段本身违反 ECM 1.2 §3.3.2
            // 协商的最大段长；NAK 无法推进边界，只能整段丢弃到短包/ZLP
            out_frame_buffer_.clear();
            dropping_frame_ = !frame_end;
            return;
        }
        frame = process_appended_segment_locked(frame_end);
    }
    dispatch_frame(frame);
}

EcmDataInterfaceHandler::RxFrame EcmDataInterfaceHandler::process_appended_segment_locked(bool frame_end) {
    RxFrame frame;
    if (!frame_end) {
        return frame;
    }
    if (!assign_frame(frame, out_frame_buffer_.data())) {
        // 单帧超过槽位上限（配置错误）：丢弃，不能截断以太网帧
        out_frame_buffer_.clear();
        return frame;
    }
    out_frame_buffer_.clear();
    return frame;
}

void EcmDataInterfaceHandler::dispatch_frame(RxFrame &frame) {
    if (frame.empty()) {
        return;
    }
    if (backend_ != nullptr) {
        backend_->send_frame(frame.data(), frame.size());
        return;
    }
    if (on_frame_received(frame)) {
        return;
    }
    {
        std::lock_guard lock(mutex_);
        // 队列满时丢最旧帧（网络数据可丢，由 TCP 等上层协议重传兜底）
        rx_frames_.push_back(std::move(frame));
    }
    frame_cv_.notify_one();
}

bool EcmDataInterfaceHandler::start_direct_in(std::uint8_t address, std::size_t max_length,
                                              DirectIoSource &source) {
    if (address != in_ep_ || max_length == 0) {
        return false;
    }
    std::lock_guard lock(mutex_);
    finalize_direct_in_locked();
    if (direct_in_owned_.load(std::memory_order_relaxed) || !connected_ || tx_frames_.empty()) {
        return false;
    }
    // 引用队头而不是 move 出去：FixedVector 的 move 仍是一次整帧拷贝，
    // 而传输层在 complete 之前不会让队头出队，槽位地址保持有效
    auto &frame = tx_frames_.front();
    const auto length = std::min(max_length, frame.size());
    if (length == 0) {
        return false;
    }
    direct_in_owned_.store(true, std::memory_order_relaxed);
    source.memory = {frame.data(), length};
    source.length = length;
    source.complete = &EcmDataInterfaceHandler::direct_in_complete;
    source.context = this;
    return true;
}

bool EcmDataInterfaceHandler::start_direct_out(std::uint8_t address, std::size_t length,
                                               DirectIoSink &sink) {
    if (address != out_ep_ || length == 0) {
        return false;
    }
    std::lock_guard lock(mutex_);
    // 丢弃阶段不能直连：这段数据本来就要扔掉，不能写进重组缓冲
    if (!connected_ || dropping_frame_ || rx_frames_.full()) {
        return false;
    }
    auto writable = out_frame_buffer_.writable_span(length);
    if (writable.size() < length) {
        return false;
    }
    sink.memory = writable.first(length);
    sink.capacity = length;
    sink.complete = &EcmDataInterfaceHandler::direct_out_complete;
    sink.context = this;
    return true;
}

void EcmDataInterfaceHandler::finalize_direct_in_locked() {
    if (!direct_in_owned_.load(std::memory_order_acquire) ||
        !direct_in_done_.load(std::memory_order_acquire)) {
        return;
    }
    direct_in_owned_.store(false, std::memory_order_relaxed);
    direct_in_done_.store(false, std::memory_order_relaxed);
    if (direct_in_status_ != DIRECT_IO_NOT_CONSUMED) {
        // 成功、短写或会话中止：这一帧已经离开队头
        tx_frames_.pop_front();
    }
    // NOT_CONSUMED 时帧留在队头，on_in 会正常发出去
}

void EcmDataInterfaceHandler::direct_in_complete(void *context, std::size_t,
                                                 std::uint32_t status) noexcept {
    auto *self = static_cast<EcmDataInterfaceHandler *>(context);
    if (!self->direct_in_owned_.load(std::memory_order_acquire)) {
        // 断连后迟到的完成：状态已由 on_disconnection 清理
        return;
    }
    // 完成路径不碰队列，也不抢锁：传输层随后会在同一任务里重新询问
    // start_direct_in 或调用 on_in，由它们持锁统一出队
    self->direct_in_status_ = status;
    self->direct_in_done_.store(true, std::memory_order_release);
}

void EcmDataInterfaceHandler::direct_out_complete(void *context, std::size_t actual,
                                                  std::uint32_t status) noexcept {
    auto *self = static_cast<EcmDataInterfaceHandler *>(context);
    if (status != 0) {
        // 数据没有写进重组缓冲，保持原有半帧状态等下一段
        return;
    }
    RxFrame frame;
    {
        std::lock_guard lock(self->mutex_);
        if (!self->out_frame_buffer_.commit_uninitialized(actual)) {
            return;
        }
        // 本次传输的包长决定段边界；ZLP（actual=0）同样结束一帧
        const bool frame_end =
                actual == 0 || (self->max_packet_size_ != 0 && actual % self->max_packet_size_ != 0);
        frame = self->process_appended_segment_locked(frame_end);
    }
    self->dispatch_frame(frame);
}

bool EcmDataInterfaceHandler::on_frame_received(std::span<const std::uint8_t> frame) {
    (void) frame;
    return false;
}

std::size_t EcmDataInterfaceHandler::send_frame(const std::uint8_t *data, std::size_t size) {
    if (data == nullptr || size == 0) {
        return 0;
    }
    {
        std::lock_guard lock(mutex_);
        if (!connected_) {
            return 0;
        }
        if (tx_max_pending_ != 0 && tx_frames_.size() >= tx_max_pending_) {
            if (direct_in_owned_.load(std::memory_order_relaxed)) {
                // 直连正在读队头，不能丢最旧；丢新帧（网络数据可丢，
                // 由上层协议重传兜底）
                return 0;
            }
            // 发送队列满：丢最旧帧，网络数据可丢，由上层协议重传兜底
            tx_frames_.pop_front();
        }
        if (!tx_frames_.emplace_back(data, data + size)) {
            // 零堆构建的单帧上限小于帧长（MTU 配大了）：帧不入队
            return 0;
        }
    }
    notify_in_ready(in_ep_);
    return size;
}

std::size_t EcmDataInterfaceHandler::send_frame(const std::vector<std::uint8_t> &frame) {
    return send_frame(frame.data(), frame.size());
}

std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
EcmDataInterfaceHandler::take_frame(std::uint32_t timeout_ms) {
    std::unique_lock lock(mutex_);
    // 断开时也要唤醒：等帧的线程必须能退出，不能永久挂到超时
    auto has_frame = [this] {
        return !rx_frames_.empty() || !connected_;
    };
    if (timeout_ms == 0) {
        frame_cv_.wait(lock, has_frame);
    }
    else if (!frame_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_frame)) {
        return std::nullopt;
    }
    if (rx_frames_.empty()) {
        return std::nullopt;
    }
    auto frame = std::move(rx_frames_.front());
    rx_frames_.pop_front();
    lock.unlock();
    // 队列腾出空间：传输层之前因 can_receive 为 false 停掉了 OUT 请求，
    // 必须通知它重试，否则队列排空一次后 OUT 会永久停住（USB 2.0 §8.5.1
    // 的 NAK 恢复语义）
    notify_out_ready(out_ep_);
    return frame;
}

std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
EcmDataInterfaceHandler::try_take_frame() {
    std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
            frame;
    {
        std::unique_lock lock(mutex_);
        if (rx_frames_.empty()) {
            return std::nullopt;
        }
        frame = std::move(rx_frames_.front());
        rx_frames_.pop_front();
        lock.unlock();
    }
    // 同 take_frame：取走数据后必须重新唤起挂起的 OUT 请求
    notify_out_ready(out_ep_);
    return frame;
}

void EcmDataInterfaceHandler::set_tx_max_pending(std::size_t max_pending) {
    std::lock_guard lock(mutex_);
    tx_max_pending_ = max_pending;
    tx_frames_.set_capacity(max_pending);
}

void EcmDataInterfaceHandler::set_rx_max_pending(std::size_t max_pending) {
    std::lock_guard lock(mutex_);
    rx_max_pending_ = max_pending;
    // 零堆构建只会在容量更小时截断；普通构建按运行时上限丢最旧
    rx_frames_.set_capacity(max_pending);
}

ControlResult EcmDataInterfaceHandler::on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                         std::span<std::uint8_t> in_buffer) {
    (void) setup;
    (void) out_data;
    (void) in_buffer;
    return ControlResult::stall();
}

void EcmDataInterfaceHandler::on_connection() {
    std::lock_guard lock(mutex_);
    // 新会话从空队列开始：上一连接残留的 TX/RX 帧不能发给新主机
    connected_ = true;
    out_frame_buffer_.clear();
    dropping_frame_ = false;
    tx_frames_.clear();
    direct_in_owned_.store(false, std::memory_order_relaxed);
    direct_in_done_.store(false, std::memory_order_relaxed);
    rx_frames_.clear();
}

void EcmDataInterfaceHandler::on_disconnection() {
    {
        std::lock_guard lock(mutex_);
        connected_ = false;
        out_frame_buffer_.clear();
        dropping_frame_ = false;
        tx_frames_.clear();
        // 传输层按契约先 complete 再通知断连；这里只是兜底释放
        direct_in_owned_.store(false, std::memory_order_relaxed);
        direct_in_done_.store(false, std::memory_order_relaxed);
        rx_frames_.clear();
    }
    frame_cv_.notify_all();
    if (backend_ != nullptr) {
        backend_->reset();
    }
}

} // namespace usbipdcpp::device
