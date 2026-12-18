#include "StreamManager.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include <spdlog/spdlog.h>

#include "Session.h"
#include "usbipdcpp/core/handler/UrbExecutor.h"
#include "usbipdcpp/core/transfer/CompletionData.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp::usbredir::detail {

namespace {

/// 中断流同时挂起的合成 IN 请求数（对齐 usbredirhost 的 transfer_count）
constexpr std::size_t max_stream_outstanding = 4;

/// 等时流的资源上限，与参考实现 usbredirhost 一致
constexpr std::uint32_t max_iso_packets_per_urb = 32;
constexpr std::uint32_t max_iso_urbs = 16;

} // namespace

StreamManager::StreamManager(Session &session, TransferTable &transfers) :
    session_(session), transfers_(transfers) {
}

StreamManager::~StreamManager() = default;

void StreamManager::submit_iso(std::uint64_t redir_id, const usb_redir_iso_packet_header &header,
                         const std::uint8_t *data, int data_len) {
    auto stream = find_iso_stream(header.endpoint);
    // 协议规定等时包只出现在已启动的流上，IN 方向的数据由本端主动推，
    // 主机不会发请求包
    if (!stream || stream->is_in) {
        send_iso_stream_status(redir_id, header.endpoint, usb_redir_inval);
        return;
    }
    if (data_len < 0 || static_cast<std::uint32_t>(data_len) > stream->max_packet_size) {
        send_iso_stream_status(redir_id, header.endpoint, usb_redir_inval);
        return;
    }

    std::vector<std::uint8_t> payload;
    std::vector<IsoPacketDescriptor> descriptors;
    bool submit = false;
    {
        std::lock_guard lock(stream->mutex);
        if (stream->stop.load(std::memory_order_acquire)) {
            return;
        }
        if (stream->drop_packets > 0) {
            --stream->drop_packets;
            return;
        }
        // 全部 URB 缓冲都在途、又还没有正在攒的 URB：丢掉半个队列的包，
        // 等主机消费完积压再恢复（参考实现的等时 OUT 降载策略）
        if (stream->out_packet_count == 0 && stream->outstanding >= stream->no_urbs) {
            stream->drop_packets = std::max<std::size_t>(
                    1, static_cast<std::size_t>(stream->pkts_per_urb) * stream->no_urbs / 2);
            return;
        }

        const auto offset = static_cast<std::uint32_t>(stream->out_data.size());
        if (data_len > 0) {
            stream->out_data.insert(stream->out_data.end(), data, data + data_len);
        }
        IsoPacketDescriptor descriptor{};
        descriptor.offset = offset;
        descriptor.length = static_cast<std::uint32_t>(data_len);
        stream->out_descriptors.push_back(descriptor);
        ++stream->out_packet_count;
        if (stream->out_packet_count >= stream->pkts_per_urb) {
            payload = std::move(stream->out_data);
            descriptors = std::move(stream->out_descriptors);
            stream->out_packet_count = 0;
            ++stream->outstanding;
            submit = true;
        }
    }

    if (!submit) {
        return;
    }

    const auto found = session_.device_->find_ep(stream->endpoint);
    if (!found) {
        iso_urb_finished(stream);
        return;
    }

    auto context = std::make_shared<TransferContext>();
    context->kind = TransferContext::Kind::Iso;
    context->endpoint = stream->endpoint;
    context->iso_stream = stream;
    context->transfer_id = transfers_.alloc_id();
    transfers_.insert(context);

    TransferRequest request{};
    request.id = context->transfer_id;
    request.endpoint = stream->endpoint;
    request.transfer_buffer_length = static_cast<std::uint32_t>(payload.size());
    request.number_of_packets = static_cast<std::uint32_t>(descriptors.size());
    request.interval = stream->interval;
    const auto payload_bytes = std::span<const std::byte>(
            reinterpret_cast<const std::byte *>(payload.data()), payload.size());
    session_.submit_transfer(context, request, payload_bytes,
                    std::span<const IsoPacketDescriptor>(descriptors), found->first);

    // 跟 IN worker 相同的竞态窗口：流在登记/提交之间被停掉时补一次取消
    if (stream->stop.load(std::memory_order_acquire) &&
        session_.device_->handler->cancel_transfer(context->transfer_id, 0) ==
                CancelResult::Cancelled) {
        if (transfers_.take(context->transfer_id)) {
            iso_urb_finished(stream);
        }
    }

    // 缓冲还回流里，下一轮组包不用重新分配
    {
        std::lock_guard lock(stream->mutex);
        stream->out_data = std::move(payload);
        stream->out_data.clear();
        stream->out_descriptors = std::move(descriptors);
        stream->out_descriptors.clear();
    }
}

void StreamManager::start_interrupt_stream(std::uint64_t id, std::uint8_t endpoint) {
    const auto found = session_.device_->find_ep(endpoint);
    if (!found || (found->first.attributes & 0x03) !=
                          static_cast<std::uint8_t>(EndpointAttributes::Interrupt) ||
        (endpoint & 0x80) == 0) {
        usb_redir_interrupt_receiving_status_header reply{};
        reply.endpoint = endpoint;
        reply.status = usb_redir_inval;
        usbredirparser_send_interrupt_receiving_status(session_.parser_, id, &reply);
        session_.wake_writer();
        return;
    }

    auto stream = std::make_shared<InterruptStream>();
    stream->endpoint = endpoint;
    stream->next_redir_id = id;

    {
        std::lock_guard lock(streams_mutex_);
        auto *slot = streams_.at(endpoint);
        if (slot == nullptr || *slot) {
            usb_redir_interrupt_receiving_status_header reply{};
            reply.endpoint = endpoint;
            reply.status = usb_redir_inval;
            usbredirparser_send_interrupt_receiving_status(session_.parser_, id, &reply);
            session_.wake_writer();
            return;
        }
        *slot = stream;
        // 在持锁状态下启动 worker：stop_interrupt_stream 也要拿同一把锁，
        // 保证它看到 stream 时 worker 一定已经可 join
        stream->worker = std::thread([this, stream] { stream_worker(stream); });
    }

    usb_redir_interrupt_receiving_status_header reply{};
    reply.endpoint = endpoint;
    reply.status = usb_redir_success;
    usbredirparser_send_interrupt_receiving_status(session_.parser_, id, &reply);
    session_.wake_writer();
}

void StreamManager::stop_interrupt_stream(std::uint8_t endpoint, bool send_status, std::uint64_t id) {
    std::shared_ptr<InterruptStream> stream;
    {
        std::lock_guard lock(streams_mutex_);
        auto *slot = streams_.at(endpoint);
        if (slot == nullptr || !*slot) {
            if (send_status) {
                usb_redir_interrupt_receiving_status_header reply{};
                reply.endpoint = endpoint;
                reply.status = usb_redir_inval;
                usbredirparser_send_interrupt_receiving_status(session_.parser_, id, &reply);
                session_.wake_writer();
            }
            return;
        }
        stream = std::move(*slot);
    }

    stream->stop.store(true, std::memory_order_release);
    stream->cv.notify_all();
    cancel_stream_contexts(stream);
    if (stream->worker.joinable()) {
        stream->worker.join();
    }

    if (send_status) {
        usb_redir_interrupt_receiving_status_header reply{};
        reply.endpoint = endpoint;
        reply.status = usb_redir_success;
        usbredirparser_send_interrupt_receiving_status(session_.parser_, id, &reply);
        session_.wake_writer();
    }
}

void StreamManager::stop_all_streams() {
    std::vector<std::shared_ptr<InterruptStream>> streams;
    {
        std::lock_guard lock(streams_mutex_);
        for (auto &stream: streams_.slots()) {
            if (stream) {
                streams.push_back(std::move(stream));
            }
        }
        streams_.reset();
    }
    for (auto &stream: streams) {
        stream->stop.store(true, std::memory_order_release);
        stream->cv.notify_all();
        cancel_stream_contexts(stream);
        if (stream->worker.joinable()) {
            stream->worker.join();
        }
    }
}

void StreamManager::stream_worker(const std::shared_ptr<InterruptStream> &stream) {
    const auto found = session_.device_->find_ep(stream->endpoint);
    if (!found) {
        return;
    }
    const UsbEndpoint endpoint = found->first;

    while (!stream->stop.load(std::memory_order_acquire) &&
           session_.running_.load(std::memory_order_acquire)) {
        {
            std::unique_lock lock(stream->mutex);
            stream->cv.wait(lock, [&] {
                return stream->stop.load(std::memory_order_acquire) ||
                       !session_.running_.load(std::memory_order_acquire) ||
                       stream->outstanding < max_stream_outstanding;
            });
            if (stream->stop.load(std::memory_order_acquire) ||
                !session_.running_.load(std::memory_order_acquire)) {
                break;
            }
        }

        auto context = std::make_shared<TransferContext>();
        context->kind = TransferContext::Kind::Interrupt;
        context->redir_id = stream->next_redir_id++;
        context->endpoint = stream->endpoint;
        context->interrupt.endpoint = stream->endpoint;
        context->interrupt.status = 0;
        context->interrupt.length = 0;
        context->is_stream = true;
        context->stream = stream;
        context->transfer_id = transfers_.alloc_id();
        transfers_.insert(context);

        {
            std::lock_guard lock(stream->mutex);
            stream->outstanding++;
        }

        TransferRequest request{};
        request.id = context->transfer_id;
        request.endpoint = endpoint.address;
        request.transfer_buffer_length = endpoint.max_packet_size;
        if (!session_.submit_transfer(context, request, {}, {}, endpoint)) {
            break;
        }
    }
}

void StreamManager::stream_finished(const std::shared_ptr<InterruptStream> &stream) {
    {
        std::lock_guard lock(stream->mutex);
        if (stream->outstanding > 0) {
            stream->outstanding--;
        }
    }
    stream->cv.notify_one();
}

void StreamManager::cancel_stream_contexts(const std::shared_ptr<InterruptStream> &stream) {
    const auto targets = transfers_.mark_cancelled_for_stream(stream);
    for (const auto &context: targets) {
        if (session_.device_->handler->cancel_transfer(context->transfer_id, 0) ==
            CancelResult::Cancelled) {
            if (transfers_.take(context->transfer_id)) {
                stream_finished(stream);
            }
        }
    }
}


std::shared_ptr<IsoStream> StreamManager::find_iso_stream(std::uint8_t endpoint) {
    std::lock_guard lock(streams_mutex_);
    auto *slot = iso_streams_.at(endpoint);
    return (slot != nullptr) ? *slot : nullptr;
}

void StreamManager::send_iso_stream_status(std::uint64_t id, std::uint8_t endpoint,
                                     std::uint8_t status) {
    usb_redir_iso_stream_status_header header{};
    header.status = status;
    header.endpoint = endpoint;
    usbredirparser_send_iso_stream_status(session_.parser_, id, &header);
    session_.wake_writer();
}

void StreamManager::start_iso_stream(std::uint64_t id,
                               const usb_redir_start_iso_stream_header &header) {
    const auto found = session_.device_->find_ep(header.endpoint);
    const bool valid =
            found && (found->first.attributes & 0x03) ==
                             static_cast<std::uint8_t>(EndpointAttributes::Isochronous) &&
            header.pkts_per_urb >= 1 && header.pkts_per_urb <= max_iso_packets_per_urb &&
            header.no_urbs >= 1 && header.no_urbs <= max_iso_urbs &&
            found->first.max_packet_size > 0;
    if (!valid) {
        send_iso_stream_status(id, header.endpoint, usb_redir_inval);
        return;
    }

    auto stream = std::make_shared<IsoStream>();
    stream->endpoint = header.endpoint;
    stream->pkts_per_urb = header.pkts_per_urb;
    stream->no_urbs = header.no_urbs;
    stream->max_packet_size = found->first.max_packet_size;
    stream->interval = found->first.interval;
    stream->is_in = (header.endpoint & 0x80) != 0;
    // 写队列水位按一份完整流缓冲的 1/2 ~ 3 倍设置（参考实现的做法）
    const auto reference = static_cast<std::uint64_t>(stream->pkts_per_urb) *
                           stream->no_urbs * stream->max_packet_size;
    stream->drop_low = reference / 2;
    stream->drop_high = reference * 3;

    {
        std::lock_guard lock(streams_mutex_);
        auto *slot = iso_streams_.at(header.endpoint);
        if (slot == nullptr || *slot) {
            send_iso_stream_status(id, header.endpoint, usb_redir_inval);
            return;
        }
        *slot = stream;
        // 与中断流一致：持锁启动 worker，stop 拿同一把锁能看到可 join 的线程
        if (stream->is_in) {
            stream->worker = std::thread([this, stream] { iso_stream_worker(stream); });
        }
    }

    // OUT 方向此时只分配了逻辑缓冲，真正“流起来”要等主机发满半个队列，
    // 协议允许直接回 success
    send_iso_stream_status(id, header.endpoint, usb_redir_success);
}

void StreamManager::stop_iso_stream(std::uint8_t endpoint, bool send_status, std::uint64_t id) {
    std::shared_ptr<IsoStream> stream;
    {
        std::lock_guard lock(streams_mutex_);
        auto *slot = iso_streams_.at(endpoint);
        if (slot == nullptr || !*slot) {
            if (send_status) {
                send_iso_stream_status(id, endpoint, usb_redir_inval);
            }
            return;
        }
        stream = std::move(*slot);
    }

    // 置 stop 与 worker 的“检查 stop + 登记上下文”用同一把锁串行化，
    // 否则取消扫描可能漏掉刚登记、还没提交的 URB
    {
        std::lock_guard lock(stream->mutex);
        stream->stop.store(true, std::memory_order_release);
    }
    stream->cv.notify_all();
    cancel_iso_stream_contexts(stream);

    // 先回状态再等 worker：worker 可能短暂卡在写线程/parser 锁后面，主机
    // 不应为了一个停止确认一直等到它退出；协议允许停止后仍有在途包
    if (send_status) {
        send_iso_stream_status(id, endpoint, usb_redir_success);
    }

    if (stream->worker.joinable()) {
        stream->worker.join();
    }

    // 没攒满的 OUT URB 直接丢弃：主机已经停了这条流
    {
        std::lock_guard lock(stream->mutex);
        stream->out_data.clear();
        stream->out_descriptors.clear();
        stream->out_packet_count = 0;
        stream->drop_packets = 0;
    }
}

void StreamManager::stop_all_iso_streams() {
    std::vector<std::shared_ptr<IsoStream>> streams;
    {
        std::lock_guard lock(streams_mutex_);
        for (auto &stream: iso_streams_.slots()) {
            if (stream) {
                streams.push_back(std::move(stream));
            }
        }
        iso_streams_.reset();
    }
    for (auto &stream: streams) {
        {
            std::lock_guard lock(stream->mutex);
            stream->stop.store(true, std::memory_order_release);
        }
        stream->cv.notify_all();
        cancel_iso_stream_contexts(stream);
        if (stream->worker.joinable()) {
            stream->worker.join();
        }
    }
}

void StreamManager::iso_stream_worker(const std::shared_ptr<IsoStream> &stream) {
    const auto found = session_.device_->find_ep(stream->endpoint);
    if (!found) {
        return;
    }
    const UsbEndpoint endpoint = found->first;

    while (!stream->stop.load(std::memory_order_acquire) &&
           session_.running_.load(std::memory_order_acquire)) {
        std::shared_ptr<TransferContext> context;
        {
            std::unique_lock lock(stream->mutex);
            stream->cv.wait(lock, [&] {
                return stream->stop.load(std::memory_order_acquire) ||
                       !session_.running_.load(std::memory_order_acquire) ||
                       stream->outstanding < stream->no_urbs;
            });
            if (stream->stop.load(std::memory_order_acquire) ||
                !session_.running_.load(std::memory_order_acquire)) {
                break;
            }
            // 检查 stop 与登记上下文必须在同一把锁内：stop 的取消扫描
            // 才不会漏掉刚登记、尚未提交的 URB
            context = std::make_shared<TransferContext>();
            context->kind = TransferContext::Kind::Iso;
            context->endpoint = stream->endpoint;
            context->iso_stream = stream;
            context->transfer_id = transfers_.alloc_id();
            transfers_.insert(context);
            ++stream->outstanding;
        }

        TransferRequest request{};
        request.id = context->transfer_id;
        request.endpoint = endpoint.address;
        request.transfer_buffer_length =
                static_cast<std::uint32_t>(stream->max_packet_size) * stream->pkts_per_urb;
        request.number_of_packets = stream->pkts_per_urb;
        request.interval = stream->interval;
        if (!session_.submit_transfer(context, request, {}, {}, endpoint)) {
            break;
        }
        // 登记之后、提交之前 stop 可能已经发生：那时取消扫描看不到这笔
        // 传输，这里补一次取消，避免 URB 挂在后端直到会话结束
        if (stream->stop.load(std::memory_order_acquire) &&
            session_.device_->handler->cancel_transfer(context->transfer_id, 0) ==
                    CancelResult::Cancelled) {
            if (transfers_.take(context->transfer_id)) {
                iso_urb_finished(stream);
            }
        }
    }
}

void StreamManager::iso_urb_finished(const std::shared_ptr<IsoStream> &stream) {
    {
        std::lock_guard lock(stream->mutex);
        if (stream->outstanding > 0) {
            --stream->outstanding;
        }
    }
    stream->cv.notify_one();
}

void StreamManager::finish_context_stream(const std::shared_ptr<TransferContext> &context) {
    if (context->is_stream) {
        stream_finished(context->stream);
    }
    if (context->iso_stream) {
        iso_urb_finished(context->iso_stream);
    }
}

void StreamManager::cancel_iso_stream_contexts(const std::shared_ptr<IsoStream> &stream) {
    const auto targets = transfers_.mark_cancelled_for_iso_stream(stream);
    for (const auto &context: targets) {
        if (session_.device_->handler->cancel_transfer(context->transfer_id, 0) ==
            CancelResult::Cancelled) {
            if (transfers_.take(context->transfer_id)) {
                iso_urb_finished(stream);
            }
        }
    }
}


void StreamManager::send_iso_in_packet(const std::shared_ptr<IsoStream> &stream, std::uint8_t status,
                                 const std::uint8_t *data, std::size_t length) {
    const auto clamped = std::min<std::size_t>(length, 0xFFFF);
    std::uint64_t redir_id = 0;
    {
        std::lock_guard lock(stream->mutex);
        if (stream->stop.load(std::memory_order_acquire)) {
            return;
        }
        // 主机消费不过来时丢弃等时包：等时数据过期就没用了，积压写队列
        // 只会让延迟越来越大
        const auto queued = usbredirparser_get_bufferered_output_size(session_.parser_);
        if (queued >= stream->drop_high) {
            stream->dropping = true;
        }
        else if (queued < stream->drop_low) {
            stream->dropping = false;
        }
        if (stream->dropping) {
            return;
        }
        redir_id = stream->next_redir_id++;
    }

    usb_redir_iso_packet_header header{};
    header.endpoint = stream->endpoint;
    header.status = status;
    header.length = static_cast<std::uint16_t>(clamped);
    usbredirparser_send_iso_packet(session_.parser_, redir_id, &header,
                                   clamped > 0 ? const_cast<std::uint8_t *>(data) : nullptr,
                                   static_cast<int>(clamped));
}

void StreamManager::handle_iso_stream_completion(const TransferContext &context,
                                           TransferCompletion &completion) {
    const auto stream = context.iso_stream;
    if (!stream) {
        return;
    }

    if (!stream->is_in) {
        // OUT 方向没有逐包应答；出错时按协议回一条端点级流状态，
        // 主机会把它作为下一个 OUT 令牌的错误
        if (completion.status != 0) {
            send_iso_stream_status(0, stream->endpoint, session_.to_redir_status(completion.status));
        }
        return;
    }

    const auto urb_status = session_.to_redir_status(completion.status);
    if (urb_status != usb_redir_success) {
        // 整个 URB 失败：回一个错误包，让主机当前 URB 失败而不是挂死
        send_iso_in_packet(stream, urb_status, nullptr, 0);
        return;
    }

    const auto buffer = completion_buffer_view(completion);
    auto *op = completion.transfer ? completion.transfer.get_operator() : nullptr;
    void *handle = completion.transfer.get();

    if (completion.number_of_packets == 0) {
        // handler 没有填描述符：整块数据当成一个包，避免直接丢数据
        const auto length = std::min<std::size_t>(completion.actual_length, buffer.size());
        send_iso_in_packet(stream, usb_redir_success,
                           length > 0 ? buffer.data() : nullptr, length);
        return;
    }
    if (op == nullptr) {
        send_iso_in_packet(stream, usb_redir_success, nullptr, 0);
        return;
    }

    for (std::uint32_t i = 0; i < completion.number_of_packets; ++i) {
        const auto descriptor = op->get_iso_descriptor(handle, static_cast<int>(i));
        const auto status = session_.to_redir_status(descriptor.status);
        const bool ok = status == usb_redir_success;
        // 描述符可能越界：该包不带数据，不能越过 transfer 缓冲
        const bool in_bounds = descriptor.offset <= buffer.size() &&
                               descriptor.actual_length <= buffer.size() - descriptor.offset;
        const bool has_data = ok && in_bounds && descriptor.actual_length > 0;
        // 出错的包不带数据，主机据此把该包标记为失败
        send_iso_in_packet(stream, status,
                           has_data ? buffer.data() + descriptor.offset : nullptr,
                           has_data ? descriptor.actual_length : 0);
    }
}

} // namespace usbipdcpp::usbredir::detail
