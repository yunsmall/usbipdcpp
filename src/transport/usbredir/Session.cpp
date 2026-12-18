#include "Session.h"
#include "StreamManager.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <iterator>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <spdlog/spdlog.h>

#include "usbipdcpp/core/handler/UrbExecutor.h"
#include "usbipdcpp/core/transfer/CompletionData.h"

namespace usbipdcpp::usbredir::detail {

namespace {

/// 中断流同时挂起的合成 IN 请求数（对齐 usbredirhost 的 transfer_count）
constexpr std::size_t max_stream_outstanding = 4;

/// 等时流的资源上限，与参考实现 usbredirhost 一致
constexpr std::uint32_t max_iso_packets_per_urb = 32;
constexpr std::uint32_t max_iso_urbs = 16;

/// 协议里接口/端点数组的固定长度（usb_redir_*_info_header 的数组维数）
constexpr std::size_t usbredir_max_interfaces = 32;
constexpr std::size_t usbredir_max_endpoints = 32;

/// usbredir 协议里端点数组的下标：方向位放到 bit4，端点号放低 4 位
constexpr std::uint8_t ep_to_index(std::uint8_t address) {
    return static_cast<std::uint8_t>(((address & 0x80) >> 3) | (address & 0x0F));
}

constexpr const char *usbredir_version = "usbipdcpp";

} // namespace


Session::Session(asio::ip::tcp::socket socket, std::shared_ptr<UsbDevice> device) :
    channel_(std::move(socket)), device_(std::move(device)),
    stream_manager_(std::make_unique<StreamManager>(*this, transfers_)) {
}

Session::~Session() {
    // run() 正常会自己收尾；异常路径下保证线程和 parser 不泄漏
    if (running_.load(std::memory_order_acquire)) {
        stop();
    }
    channel_.join_writer();
    if (parser_) {
        usbredirparser_destroy(parser_);
        parser_ = nullptr;
    }
}

void Session::run() {
    parser_ = usbredirparser_create();
    if (!parser_) {
        SPDLOG_ERROR("usbredir: 创建协议解析器失败");
        channel_.close();
        return;
    }
    parser_->priv = this;
    parser_->log_func = log_cb;
    parser_->read_func = read_cb;
    parser_->write_func = write_cb;
    parser_->alloc_lock_func = alloc_lock_cb;
    parser_->lock_func = lock_cb;
    parser_->unlock_func = unlock_cb;
    parser_->free_lock_func = free_lock_cb;
    parser_->hello_func = hello_cb;
    parser_->device_connect_func = device_connect_cb;
    parser_->device_disconnect_func = device_disconnect_cb;
    parser_->reset_func = reset_cb;
    parser_->interface_info_func = interface_info_cb;
    parser_->ep_info_func = ep_info_cb;
    parser_->set_configuration_func = set_configuration_cb;
    parser_->get_configuration_func = get_configuration_cb;
    parser_->set_alt_setting_func = set_alt_setting_cb;
    parser_->get_alt_setting_func = get_alt_setting_cb;
    parser_->start_interrupt_receiving_func = start_interrupt_receiving_cb;
    parser_->stop_interrupt_receiving_func = stop_interrupt_receiving_cb;
    parser_->start_iso_stream_func = start_iso_stream_cb;
    parser_->stop_iso_stream_func = stop_iso_stream_cb;
    parser_->cancel_data_packet_func = cancel_data_packet_cb;
    parser_->filter_reject_func = filter_reject_cb;
    parser_->filter_filter_func = filter_filter_cb;
    parser_->device_disconnect_ack_func = device_disconnect_ack_cb;
    parser_->control_packet_func = control_packet_cb;
    parser_->bulk_packet_func = bulk_packet_cb;
    parser_->iso_packet_func = iso_packet_cb;
    parser_->interrupt_packet_func = interrupt_packet_cb;
    parser_->buffered_bulk_packet_func = buffered_bulk_packet_cb;

    std::uint32_t caps[USB_REDIR_CAPS_SIZE] = {0};
    usbredirparser_caps_set_cap(caps, usb_redir_cap_ep_info_max_packet_size);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_64bits_ids);
    // QEMU 用 XHCI 连接 usb-redir 时要求这三个能力同时存在
    // （hw/usb/redirect.c usbredir_do_attach 的 SUPER 端口检查），
    // 少了任何一个都会报 "usb-redir-host lacks capabilities needed for use with XHCI"
    usbredirparser_caps_set_cap(caps, usb_redir_cap_32bits_bulk_length);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_connect_device_version);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_device_disconnect_ack);
    // 本端是"拥有 USB 设备的 host 侧"（usbredir 的命名），由它向 guest 发
    // device_connect/ep_info，并接收 guest 发来的控制/批量/中断请求
    usbredirparser_init(parser_, usbredir_version, caps, USB_REDIR_CAPS_SIZE,
                        usbredirparser_fl_usb_host);

    if (!device_ || !device_->handler) {
        SPDLOG_ERROR("usbredir: 设备或 handler 为空");
        channel_.close();
        {
            std::lock_guard lock(parser_mutex_);
            usbredirparser_destroy(parser_);
            parser_ = nullptr;
        }
        return;
    }

    error_code connect_ec;
    // usbredir 没有总线帧时钟，等时传输需要软件模拟帧节奏
    connect_ec = device_->handler->start(*this, IsoPacing::Software);
    if (connect_ec) {
        SPDLOG_ERROR("usbredir: 设备会话建立失败：{}", connect_ec.message());
        channel_.close();
        {
            std::lock_guard lock(parser_mutex_);
            usbredirparser_destroy(parser_);
            parser_ = nullptr;
        }
        return;
    }

    channel_.start_writer([this] { writer_loop(); });
    wake_writer(); // 初始 hello 已排队

    reader_loop();

    running_.store(false, std::memory_order_release);
    stream_manager_->stop_all_streams();
    stream_manager_->stop_all_iso_streams();
    cancel_all_contexts();
    wake_writer();

    // shutdown 用来唤醒阻塞的读写；close 必须等写线程退出后再做，
    // 否则 asio socket 内部状态会被并发访问
    channel_.shutdown();
    channel_.join_writer();
    channel_.close();

    if (device_ && device_->handler) {
        if (auto stop_ec = device_->handler->stop(); stop_ec) {
            SPDLOG_WARN("usbredir: 停止设备 handler 失败：{}", stop_ec.message());
        }
    }

    {
        std::lock_guard lock(parser_mutex_);
        usbredirparser_destroy(parser_);
        parser_ = nullptr;
    }
}

void Session::stop() {
    running_.store(false, std::memory_order_release);
    wake_writer();
    // 与 run() 的 shutdown/close 串行；stop 可以从任意线程调用
    channel_.shutdown();
}

void Session::request_device_disconnect() {
    // parser_mutex_ 同时保护 run() 末尾的 usbredirparser_destroy：
    // 这里通过 running_ 判断 parser 仍然有效，持锁发送避免销毁后 use-after-free
    std::lock_guard lock(parser_mutex_);
    if (!running_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire) ||
        disconnect_requested_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    usbredirparser_send_device_disconnect(parser_);
    wake_writer();
}

void Session::reader_loop() {
    while (running_.load(std::memory_order_acquire)) {
        const int ret = usbredirparser_do_read(parser_);
        if (ret == usbredirparser_read_parse_error) {
            // 解析器已跳过这个坏包并复位状态，继续读下一个
            continue;
        }
        if (ret < 0) {
            break;
        }
        // 回调里可能已经排了应答（完成消息走 submit 也会唤醒写线程）
        wake_writer();
    }
}

void Session::writer_loop() {
    while (true) {
        if (!channel_.wait_writer_request(running_)) {
            break;
        }
        if (usbredirparser_do_write(parser_) < 0) {
            running_.store(false, std::memory_order_release);
            break;
        }

        // 设备拔出：disconnect 包可能在本轮 do_write 之后才入队，再刷一次
        // 确保它先于 socket 关闭写出（上游 usbredirhost 也是先 send 再
        // 由主循环 flush）
        if (disconnect_requested_.load(std::memory_order_acquire)) {
            if (usbredirparser_do_write(parser_) < 0) {
                running_.store(false, std::memory_order_release);
                break;
            }
            // 标准行为：只有对端声明 device_disconnect_ack 能力才等 ack。
            // QEMU 不声明该能力，发完直接关闭
            if (usbredirparser_peer_has_cap(parser_, usb_redir_cap_device_disconnect_ack)) {
                std::unique_lock ack_lock(disconnect_mutex_);
                disconnect_cv_.wait_for(ack_lock, std::chrono::milliseconds(500), [this] {
                    return disconnect_ack_received_.load(std::memory_order_acquire);
                });
            }
            stop();
        }
    }
}

void Session::wake_writer() {
    channel_.wake_writer();
}

// ========== usbredirparser 回调 ==========

void Session::log_cb(void *, int level, const char *msg) {
    switch (level) {
        case usbredirparser_error:
            SPDLOG_ERROR("usbredir: {}", msg);
            break;
        case usbredirparser_warning:
            SPDLOG_WARN("usbredir: {}", msg);
            break;
        case usbredirparser_info:
            SPDLOG_INFO("usbredir: {}", msg);
            break;
        default:
            SPDLOG_DEBUG("usbredir: {}", msg);
            break;
    }
}

int Session::read_cb(void *priv, std::uint8_t *data, int count) {
    auto *self = static_cast<Session *>(priv);
    return self->channel_.read(data, count);
}

int Session::write_cb(void *priv, std::uint8_t *data, int count) {
    auto *self = static_cast<Session *>(priv);
    return self->channel_.write(data, count);
}

void *Session::alloc_lock_cb() {
    return new std::mutex();
}

void Session::lock_cb(void *lock) {
    static_cast<std::mutex *>(lock)->lock();
}

void Session::unlock_cb(void *lock) {
    static_cast<std::mutex *>(lock)->unlock();
}

void Session::free_lock_cb(void *lock) {
    delete static_cast<std::mutex *>(lock);
}

void Session::hello_cb(void *priv, usb_redir_hello_header *) {
    auto *self = static_cast<Session *>(priv);
    // peer 的版本/能力已收到，可以把设备信息发给它了
    if (!self->connected_.exchange(true)) {
        self->send_device_info();
        self->wake_writer();
    }
}

void Session::device_connect_cb(void *priv, usb_redir_device_connect_header *) {
    auto *self = static_cast<Session *>(priv);
    SPDLOG_DEBUG("usbredir: 忽略对端发来的 device_connect（本端是设备侧）");
    (void) self;
}

void Session::device_disconnect_cb(void *) {
    SPDLOG_DEBUG("usbredir: 忽略对端发来的 device_disconnect");
}

void Session::reset_cb(void *priv) {
    auto *self = static_cast<Session *>(priv);
    SPDLOG_INFO("usbredir: 主机请求总线复位");
    self->stream_manager_->stop_all_streams();
    self->stream_manager_->stop_all_iso_streams();
    self->cancel_all_contexts();

    // 虚拟设备没有独立的 reset 接口；SET_CONFIGURATION(0) 等价于回到未配置
    // 状态（同时复位各接口 alt/halt），静默执行、不回状态包
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::SetConfiguration;
    context->configuration = 0;
    context->silent = true;
    const SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 0,
            .index = 0,
            .length = 0,
    };
    self->submit_synthesized(context, setup, 0);
}

void Session::interface_info_cb(void *, usb_redir_interface_info_header *) {
    SPDLOG_DEBUG("usbredir: 忽略对端发来的 interface_info");
}

void Session::ep_info_cb(void *, usb_redir_ep_info_header *) {
    SPDLOG_DEBUG("usbredir: 忽略对端发来的 ep_info");
}

void Session::set_configuration_cb(void *priv, std::uint64_t id,
                                   usb_redir_set_configuration_header *header) {
    auto *self = static_cast<Session *>(priv);
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::SetConfiguration;
    context->redir_id = id;
    context->configuration = header->configuration;
    const SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = header->configuration,
            .index = 0,
            .length = 0,
    };
    self->submit_synthesized(context, setup, 0);
}

void Session::get_configuration_cb(void *priv, std::uint64_t id) {
    auto *self = static_cast<Session *>(priv);
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::GetConfiguration;
    context->redir_id = id;
    const SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetConfiguration),
            .value = 0,
            .index = 0,
            .length = 1,
    };
    self->submit_synthesized(context, setup, 1);
}

void Session::set_alt_setting_cb(void *priv, std::uint64_t id,
                                 usb_redir_set_alt_setting_header *header) {
    auto *self = static_cast<Session *>(priv);
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::SetAltSetting;
    context->redir_id = id;
    context->interface = header->interface;
    context->alt = header->alt;
    const SetupPacket setup{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = header->alt,
            .index = header->interface,
            .length = 0,
    };
    self->submit_synthesized(context, setup, 0);
}

void Session::get_alt_setting_cb(void *priv, std::uint64_t id,
                                 usb_redir_get_alt_setting_header *header) {
    auto *self = static_cast<Session *>(priv);
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::GetAltSetting;
    context->redir_id = id;
    context->interface = header->interface;
    const SetupPacket setup{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetInterface),
            .value = 0,
            .index = header->interface,
            .length = 1,
    };
    self->submit_synthesized(context, setup, 1);
}

void Session::start_interrupt_receiving_cb(void *priv, std::uint64_t id,
                                           usb_redir_start_interrupt_receiving_header *header) {
    auto *self = static_cast<Session *>(priv);
    self->stream_manager_->start_interrupt_stream(id, header->endpoint);
}

void Session::stop_interrupt_receiving_cb(void *priv, std::uint64_t id,
                                          usb_redir_stop_interrupt_receiving_header *header) {
    auto *self = static_cast<Session *>(priv);
    self->stream_manager_->stop_interrupt_stream(header->endpoint, true, id);
}

void Session::start_iso_stream_cb(void *priv, std::uint64_t id,
                                  usb_redir_start_iso_stream_header *header) {
    auto *self = static_cast<Session *>(priv);
    self->stream_manager_->start_iso_stream(id, *header);
}

void Session::stop_iso_stream_cb(void *priv, std::uint64_t id,
                                 usb_redir_stop_iso_stream_header *header) {
    auto *self = static_cast<Session *>(priv);
    self->stream_manager_->stop_iso_stream(header->endpoint, true, id);
}

void Session::cancel_data_packet_cb(void *priv, std::uint64_t id) {
    auto *self = static_cast<Session *>(priv);
    // 一个 redir id 可能对应多个在途包（等时 URB 拆包）：扫描在途表把它们
    // 全部标记取消。在途数很小，取消是低频操作，O(n) 扫描比维护反向索引
    // 更简单，也不会出现两张表失步
    const auto transfer_ids = self->transfers_.mark_cancelled_by_redir(id);
    for (const auto transfer_id: transfer_ids) {
        // 已同步取消的不会再产生完成，直接释放上下文；否则等完成消息到达后丢弃
        if (self->device_->handler->cancel_transfer(transfer_id, 0) == CancelResult::Cancelled) {
            const auto removed = self->transfers_.take(transfer_id);
            if (removed && removed->is_stream) {
                self->stream_manager_->stream_finished(removed->stream);
            }
        }
    }
}

void Session::filter_reject_cb(void *priv) {
    auto *self = static_cast<Session *>(priv);
    SPDLOG_INFO("usbredir: 主机拒绝该设备，结束会话");
    self->stop();
}

void Session::filter_filter_cb(void *, usbredirfilter_rule *rules, int) {
    // 规则数组所有权已转移给回调；本端不过滤，直接释放
    usbredirfilter_free(rules);
}

void Session::device_disconnect_ack_cb(void *priv) {
    auto *self = static_cast<Session *>(priv);
    if (!self->disconnect_requested_.load(std::memory_order_acquire)) {
        SPDLOG_ERROR("usbredir: 未发送 device_disconnect 却收到 ack");
        return;
    }
    self->disconnect_ack_received_.store(true, std::memory_order_release);
    self->disconnect_cv_.notify_all();
}

void Session::control_packet_cb(void *priv, std::uint64_t id,
                                usb_redir_control_packet_header *header, std::uint8_t *data,
                                int data_len) {
    auto *self = static_cast<Session *>(priv);
    self->submit_control(id, *header, data, data_len);
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
    self->wake_writer();
}

void Session::bulk_packet_cb(void *priv, std::uint64_t id, usb_redir_bulk_packet_header *header,
                             std::uint8_t *data, int data_len) {
    auto *self = static_cast<Session *>(priv);
    self->submit_bulk(id, *header, data, data_len);
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
    self->wake_writer();
}

void Session::iso_packet_cb(void *priv, std::uint64_t id, usb_redir_iso_packet_header *header,
                            std::uint8_t *data, int data_len) {
    auto *self = static_cast<Session *>(priv);
    self->stream_manager_->submit_iso(id, *header, data, data_len);
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
    self->wake_writer();
}

void Session::interrupt_packet_cb(void *priv, std::uint64_t id,
                                  usb_redir_interrupt_packet_header *header, std::uint8_t *data,
                                  int data_len) {
    auto *self = static_cast<Session *>(priv);
    self->submit_interrupt(id, *header, data, data_len);
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
    self->wake_writer();
}

void Session::buffered_bulk_packet_cb(void *priv, std::uint64_t id,
                                      usb_redir_buffered_bulk_packet_header *header,
                                      std::uint8_t *data, int data_len) {
    auto *self = static_cast<Session *>(priv);
    // 没有通告 bulk receiving 能力，正常不会收到；回错误让对端退回普通批量包
    usb_redir_bulk_receiving_status_header reply{};
    reply.stream_id = header->stream_id;
    reply.endpoint = header->endpoint;
    reply.status = usb_redir_inval;
    usbredirparser_send_bulk_receiving_status(self->parser_, id, &reply);
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
    self->wake_writer();
}

// ========== 设备信息 ==========

void Session::send_device_info() {
    send_interface_info();
    send_ep_info();

    usb_redir_device_connect_header header{};
    switch (static_cast<UsbSpeed>(device_->speed)) {
        case UsbSpeed::Low:
            header.speed = usb_redir_speed_low;
            break;
        case UsbSpeed::Full:
            header.speed = usb_redir_speed_full;
            break;
        case UsbSpeed::High:
            header.speed = usb_redir_speed_high;
            break;
        case UsbSpeed::Super:
        case UsbSpeed::SuperPlus:
            header.speed = usb_redir_speed_super;
            break;
        default:
            header.speed = usb_redir_speed_unknown;
            break;
    }
    header.device_class = device_->device_class;
    header.device_subclass = device_->device_subclass;
    header.device_protocol = device_->device_protocol;
    header.vendor_id = device_->vendor_id;
    header.product_id = device_->product_id;
    header.device_version_bcd = static_cast<std::uint16_t>(device_->device_bcd);
    usbredirparser_send_device_connect(parser_, &header);
}

void Session::send_interface_info() {
    const auto count = std::min(device_->interfaces.size(), usbredir_max_interfaces);
    if (device_->interfaces.size() > usbredir_max_interfaces) {
        SPDLOG_WARN("usbredir: 接口数 {} 超过协议上限 {}，只通告前 {} 个", device_->interfaces.size(),
                    usbredir_max_interfaces, usbredir_max_interfaces);
    }
    usb_redir_interface_info_header header{};
    header.interface_count = static_cast<std::uint32_t>(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto &intf = device_->interfaces[i];
        header.interface[i] = intf.interface_number;
        header.interface_class[i] = intf.interface_class;
        header.interface_subclass[i] = intf.interface_subclass;
        header.interface_protocol[i] = intf.interface_protocol;
    }
    usbredirparser_send_interface_info(parser_, &header);
}

void Session::send_ep_info() {
    usb_redir_ep_info_header header{};
    std::fill(std::begin(header.type), std::end(header.type),
              static_cast<std::uint8_t>(usb_redir_type_invalid));

    // 与上游 usbredirhost_parse_config 一致：低 4 位为 0 的槽位是控制端点
    // （0x00、0x10 ... 0x70），即使设备描述符里没有对应端点也要标成 control
    for (std::size_t i = 0; i < usbredir_max_endpoints; ++i) {
        if ((i & 0x0f) == 0) {
            header.type[i] = static_cast<std::uint8_t>(usb_redir_type_control);
        }
    }

    for (const auto &intf: device_->interfaces) {
        for (const auto &endpoint: intf.current_endpoints()) {
            if (endpoint.is_ep0()) {
                continue;
            }
            const auto index = ep_to_index(endpoint.address);
            if (index >= usbredir_max_endpoints) {
                continue;
            }
            header.type[index] = static_cast<std::uint8_t>(endpoint.attributes & 0x03);
            header.interval[index] = endpoint.interval;
            header.interface[index] = intf.interface_number;
            header.max_packet_size[index] = endpoint.max_packet_size;
            header.max_streams[index] = 0;
        }
    }
    usbredirparser_send_ep_info(parser_, &header);
}

// ========== 提交与完成 ==========

bool Session::submit_transfer(const std::shared_ptr<TransferContext> &context,
                              TransferRequest &request, std::span<const std::byte> payload,
                              std::span<const IsoPacketDescriptor> iso_descriptors,
                              const UsbEndpoint &endpoint) {
    std::lock_guard lock(submit_mutex_);
    // usbredirparser 的包缓冲只在回调期间有效，且设备模型可能把 transfer
    // 挂起到稍后完成；这里不绑定外部 storage，由 submit_urb 拷进 transfer
    error_code ec = device_->handler->submit_urb(request, endpoint, {}, payload, false, iso_descriptors);
    if (ec) {
        if (transfers_.take(context->transfer_id) &&
            !disconnect_requested_.load(std::memory_order_acquire)) {
            if (context->iso_stream) {
                // 等时流没有逐包应答，用流状态把端点级错误告诉主机
                stream_manager_->send_iso_stream_status(0, context->endpoint, usb_redir_ioerror);
            }
            else {
                send_error_response(*context, usb_redir_ioerror);
            }
        }
        stream_manager_->finish_context_stream(context);
        // 物理设备已拔出：不再等主机主动断开，直接结束会话，
        // 由 Server 的会话收尾统一通知应用
        if (device_->handler->is_device_removed()) {
            stop();
        }
        return false;
    }
    return true;
}

void Session::submit_control(std::uint64_t redir_id, const usb_redir_control_packet_header &header,
                             const std::uint8_t *data, int data_len) {
    const auto found = device_->find_ep(header.endpoint);
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::Control;
    context->redir_id = redir_id;
    context->endpoint = header.endpoint;
    context->control = header;
    context->transfer_id = transfers_.alloc_id();
    transfers_.insert(context);

    if (!found || (found->first.attributes & 0x03) !=
                          static_cast<std::uint8_t>(EndpointAttributes::Control)) {
        transfers_.take(context->transfer_id);
        send_error_response(*context, usb_redir_inval);
        return;
    }

    TransferRequest request{};
    request.id = context->transfer_id;
    request.endpoint = header.endpoint;
    request.transfer_buffer_length = (header.endpoint & 0x80)
                                             ? static_cast<std::uint32_t>(header.length)
                                             : static_cast<std::uint32_t>(data_len);
    request.setup = SetupPacket{header.requesttype, header.request, header.value, header.index,
                                header.length};

    std::span<const std::byte> payload;
    if (!(header.endpoint & 0x80) && data_len > 0) {
        payload = std::span<const std::byte>(reinterpret_cast<const std::byte *>(data),
                                             static_cast<std::size_t>(data_len));
    }
    submit_transfer(context, request, payload, {}, found->first);
}

void Session::submit_bulk(std::uint64_t redir_id, const usb_redir_bulk_packet_header &header,
                          const std::uint8_t *data, int data_len) {
    const auto found = device_->find_ep(header.endpoint);
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::Bulk;
    context->redir_id = redir_id;
    context->endpoint = header.endpoint;
    context->bulk = header;
    context->transfer_id = transfers_.alloc_id();
    transfers_.insert(context);

    if (!found || (found->first.attributes & 0x03) !=
                          static_cast<std::uint8_t>(EndpointAttributes::Bulk)) {
        transfers_.take(context->transfer_id);
        send_error_response(*context, usb_redir_inval);
        return;
    }

    const std::uint32_t length =
            (static_cast<std::uint32_t>(header.length_high) << 16) | header.length;
    TransferRequest request{};
    request.id = context->transfer_id;
    request.endpoint = header.endpoint;
    request.transfer_buffer_length = (header.endpoint & 0x80)
                                             ? length
                                             : static_cast<std::uint32_t>(data_len);
    request.setup = SetupPacket{};

    std::span<const std::byte> payload;
    if (!(header.endpoint & 0x80) && data_len > 0) {
        payload = std::span<const std::byte>(reinterpret_cast<const std::byte *>(data),
                                             static_cast<std::size_t>(data_len));
    }
    submit_transfer(context, request, payload, {}, found->first);
}


void Session::submit_interrupt(std::uint64_t redir_id,
                               const usb_redir_interrupt_packet_header &header,
                               const std::uint8_t *data, int data_len) {
    const auto found = device_->find_ep(header.endpoint);
    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::Interrupt;
    context->redir_id = redir_id;
    context->endpoint = header.endpoint;
    context->interrupt = header;
    context->transfer_id = transfers_.alloc_id();
    transfers_.insert(context);

    if (!found || (found->first.attributes & 0x03) !=
                          static_cast<std::uint8_t>(EndpointAttributes::Interrupt)) {
        transfers_.take(context->transfer_id);
        send_error_response(*context, usb_redir_inval);
        return;
    }

    TransferRequest request{};
    request.id = context->transfer_id;
    request.endpoint = header.endpoint;
    request.transfer_buffer_length = (header.endpoint & 0x80)
                                             ? static_cast<std::uint32_t>(header.length)
                                             : static_cast<std::uint32_t>(data_len);
    request.setup = SetupPacket{};

    std::span<const std::byte> payload;
    if (!(header.endpoint & 0x80) && data_len > 0) {
        payload = std::span<const std::byte>(reinterpret_cast<const std::byte *>(data),
                                             static_cast<std::size_t>(data_len));
    }
    submit_transfer(context, request, payload, {}, found->first);
}

void Session::submit_synthesized(const std::shared_ptr<TransferContext> &context,
                                 const SetupPacket &setup, std::uint32_t length) {
    context->endpoint = (setup.request_type & 0x80) ? 0x80 : 0x00;
    context->transfer_id = transfers_.alloc_id();
    transfers_.insert(context);

    TransferRequest request{};
    request.id = context->transfer_id;
    request.endpoint = context->endpoint;
    request.transfer_buffer_length = length;
    request.setup = setup;

    const UsbEndpoint &endpoint = (context->endpoint == 0x80) ? device_->ep0_in : device_->ep0_out;
    submit_transfer(context, request, {}, {}, endpoint);
}

void Session::submit(TransferCompletion &&completion) {
    auto context = transfers_.take(completion.id);
    if (!context) {
        return;
    }
    // 已发送 device_disconnect：协议上设备已经不在，后续完成包不再发给主机
    if (disconnect_requested_.load(std::memory_order_acquire)) {
        stream_manager_->finish_context_stream(context);
        return;
    }
    if (context->cancelled || context->silent) {
        stream_manager_->finish_context_stream(context);
        return;
    }

    // 等时流：完成里带着整 URB 的包，按流协议逐包上报或合并错误
    if (context->iso_stream) {
        stream_manager_->handle_iso_stream_completion(*context, completion);
        stream_manager_->finish_context_stream(context);
        wake_writer();
        if (device_->handler->is_device_removed()) {
            stop();
        }
        return;
    }

    const auto status = to_redir_status(completion.status);
    std::span<const std::uint8_t> payload;
    // 只有 IN 方向才需要把数据回给主机；OUT 完成的 transfer 里是主机发来的
    // 数据，读取后再回发会变成回显。直接引用 transfer 缓冲，不构造中间拷贝
    if (completion.status == 0 && (context->endpoint & 0x80)) {
        const auto buffer = completion_buffer_view(completion);
        const auto length = std::min<std::size_t>(completion.actual_length, buffer.size());
        payload = buffer.first(length);
    }

    switch (context->kind) {
        case TransferContext::Kind::Control:
            send_control_response(*context, status, completion.actual_length, payload);
            break;
        case TransferContext::Kind::Bulk:
            send_bulk_response(*context, status, completion.actual_length, payload);
            break;
        case TransferContext::Kind::Interrupt:
            send_interrupt_response(*context, status, completion.actual_length, payload);
            break;
        case TransferContext::Kind::Iso:
            // 等时上下文一律走上面的流分支
            break;
        case TransferContext::Kind::SetConfiguration:
            send_configuration_response(*context, status, context->configuration);
            break;
        case TransferContext::Kind::GetConfiguration:
            send_configuration_response(*context, status, payload.empty() ? 0 : payload[0]);
            break;
        case TransferContext::Kind::SetAltSetting:
            send_alt_setting_response(*context, status, context->alt);
            if (status == usb_redir_success) {
                // alt 切换后端点集合可能变化，重新通告
                send_interface_info();
                send_ep_info();
            }
            break;
        case TransferContext::Kind::GetAltSetting:
            send_alt_setting_response(*context, status, payload.empty() ? 0 : payload[0]);
            break;
    }

    stream_manager_->finish_context_stream(context);
    wake_writer();

    // 异步完成返回 NO_DEVICE 时 handler 已标记设备移除：结束会话，
    // 由 Server 的会话收尾统一通知应用
    if (device_->handler->is_device_removed()) {
        stop();
    }
}

void Session::stop_transfer() {
    // 已经请求发送 device_disconnect 且会话仍活着时，由写线程刷出
    // （必要时等 ack）后关闭；这里立刻 stop 会把还没写出的包丢掉。
    // 写线程已退出（running_ 为 false）时没有 flush 机会，照常停止
    if (disconnect_requested_.load(std::memory_order_acquire) &&
        running_.load(std::memory_order_acquire)) {
        return;
    }
    stop();
}

// ========== 应答包 ==========

std::uint8_t Session::to_redir_status(std::uint32_t urb_status) {
    switch (static_cast<std::int32_t>(urb_status)) {
        case 0:
            return usb_redir_success;
        case -EPIPE:
            return usb_redir_stall;
        case -ETIMEDOUT:
            return usb_redir_timeout;
        case -EOVERFLOW:
            return usb_redir_babble;
        case -ECONNRESET:
            return usb_redir_cancelled;
        case -EINVAL:
            return usb_redir_inval;
        default:
            return usb_redir_ioerror;
    }
}

void Session::send_control_response(const TransferContext &context, std::uint8_t status,
                                    std::uint32_t actual_length,
                                    std::span<const std::uint8_t> payload) {
    auto header = context.control;
    header.status = status;
    header.length = static_cast<std::uint16_t>(
            std::min<std::uint32_t>(actual_length, 0xFFFF));
    usbredirparser_send_control_packet(parser_, context.redir_id, &header,
                                       payload.empty() ? nullptr
                                                       : const_cast<std::uint8_t *>(payload.data()),
                                       static_cast<int>(payload.size()));
}

void Session::send_bulk_response(const TransferContext &context, std::uint8_t status,
                                 std::uint32_t actual_length,
                                 std::span<const std::uint8_t> payload) {
    auto header = context.bulk;
    header.status = status;
    header.length = static_cast<std::uint16_t>(actual_length & 0xFFFF);
    header.length_high = static_cast<std::uint16_t>(actual_length >> 16);
    usbredirparser_send_bulk_packet(parser_, context.redir_id, &header,
                                    payload.empty() ? nullptr
                                                    : const_cast<std::uint8_t *>(payload.data()),
                                    static_cast<int>(payload.size()));
}

void Session::send_interrupt_response(const TransferContext &context, std::uint8_t status,
                                      std::uint32_t actual_length,
                                      std::span<const std::uint8_t> payload) {
    auto header = context.interrupt;
    header.status = status;
    header.length = static_cast<std::uint16_t>(
            std::min<std::uint32_t>(actual_length, 0xFFFF));
    usbredirparser_send_interrupt_packet(parser_, context.redir_id, &header,
                                         payload.empty() ? nullptr
                                                         : const_cast<std::uint8_t *>(payload.data()),
                                         static_cast<int>(payload.size()));
}

void Session::send_configuration_response(const TransferContext &context, std::uint8_t status,
                                          std::uint8_t configuration) {
    usb_redir_configuration_status_header header{};
    header.status = status;
    header.configuration = configuration;
    usbredirparser_send_configuration_status(parser_, context.redir_id, &header);
}

void Session::send_alt_setting_response(const TransferContext &context, std::uint8_t status,
                                        std::uint8_t alt) {
    usb_redir_alt_setting_status_header header{};
    header.status = status;
    header.interface = context.interface;
    header.alt = alt;
    usbredirparser_send_alt_setting_status(parser_, context.redir_id, &header);
}

void Session::send_error_response(const TransferContext &context, std::uint8_t status) {
    switch (context.kind) {
        case TransferContext::Kind::Control:
            send_control_response(context, status, 0, {});
            break;
        case TransferContext::Kind::Bulk:
            send_bulk_response(context, status, 0, {});
            break;
        case TransferContext::Kind::Interrupt:
            send_interrupt_response(context, status, 0, {});
            break;
        case TransferContext::Kind::Iso:
            // 等时上下文没有逐包应答，错误走 iso_stream_status
            break;
        case TransferContext::Kind::SetConfiguration:
        case TransferContext::Kind::GetConfiguration:
            send_configuration_response(context, status, context.configuration);
            break;
        case TransferContext::Kind::SetAltSetting:
        case TransferContext::Kind::GetAltSetting:
            send_alt_setting_response(context, status, context.alt);
            break;
    }
    wake_writer();
}

// ========== 中断 IN 流 ==========


void Session::cancel_all_contexts() {
    const auto targets = transfers_.mark_all_cancelled();
    for (const auto &context: targets) {
        if (device_->handler->cancel_transfer(context->transfer_id, 0) ==
            CancelResult::Cancelled) {
            transfers_.take(context->transfer_id);
        }
    }
}

} // namespace usbipdcpp::usbredir::detail
