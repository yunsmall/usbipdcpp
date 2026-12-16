#include "usbipdcpp/device/devices/PipeHandler.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp::device {

namespace {

/// 单槽可容纳的字节数：零堆为编译期预算，动态构建无上限
constexpr std::size_t out_chunk_capacity() {
    if constexpr (config::device_runtime_no_heap) {
        return config::out_message_bytes;
    }
    else {
        return static_cast<std::size_t>(-1);
    }
}

} // namespace

PipeDevice::PipeDevice() = default;

PipeDevice::~PipeDevice() = default;

std::shared_ptr<PipeInterfaceHandler> PipeDevice::add_interface(UsbInterface &interface) {
    auto handler = std::make_shared<PipeInterfaceHandler>(interface, this,
                                                          static_cast<std::uint8_t>(owned_handlers_.size()));
    handlers_.push_back(handler.get());
    owned_handlers_.push_back(handler);
    return handler;
}

void PipeDevice::set_in_fifo_capacity(std::size_t capacity) {
    std::lock_guard lock(mutex_);
    fifo_capacity_ = std::max<std::size_t>(1, capacity);
}

void PipeDevice::set_class_specific_descriptor(std::vector<std::uint8_t> descriptor) {
    class_descriptor_ = std::move(descriptor);
}

void PipeDevice::set_custom_descriptor(std::uint8_t type, std::vector<std::uint8_t> descriptor) {
    custom_descriptors_[type] = std::move(descriptor);
}

void PipeDevice::set_control_handler(
        std::function<ControlResult(const SetupPacket &, std::span<const std::uint8_t>, std::span<std::uint8_t>)>
                handler) {
    control_handler_ = std::move(handler);
}

void PipeDevice::set_out_handler(
        std::function<void(std::uint8_t, std::span<const std::uint8_t>)> handler) {
    std::lock_guard lock(mutex_);
    out_handler_ = std::move(handler);
}

void PipeDevice::set_standard_request_handler(PipeStandardRequestHandler handler) {
    // 整体快照替换，避免请求路径逐字段拷贝 std::function（零堆构建可能分配）
    auto replacement = std::make_shared<PipeStandardRequestHandler>(std::move(handler));
    std::lock_guard lock(mutex_);
    standard_request_handler_ = std::move(replacement);
}

bool PipeDevice::read(PipeXfer &xfer, std::uint32_t timeout_ms) {
    PipeInterfaceHandler *handler = nullptr;
    std::uint8_t endpoint = 0;
    {
        std::unique_lock lock(mutex_);
        // 所有接口的 OUT 数据/控制 OUT 请求共用一个队列，业务线程按到达顺序
        // 取走；断连时也要唤醒，让阻塞的读者及时返回
        auto has_data = [this] {
            return !out_queue_.empty() || !connected_;
        };
        if (timeout_ms == 0) {
            cv_.wait(lock, has_data);
        }
        else if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_data)) {
            return false;
        }
        if (out_queue_.empty()) {
            return false;
        }
        xfer = std::move(out_queue_.front());
        pop_front_runtime(out_queue_);
        // 队列腾出空间：取走数据后必须通知传输层，否则 can_receive 变 false
        // 之后 DCD/桥不会再发起 OUT 请求（数据端点才需要，EP0 不走 OUT 队列）
        endpoint = xfer.ep;
        if (endpoint != 0) {
            auto *slot = endpoint_handlers_.at(endpoint);
            if (slot != nullptr) {
                handler = *slot;
            }
        }
    }
    if (handler != nullptr) {
        handler->notify_out_ready_for(endpoint);
    }
    return true;
}

std::size_t PipeDevice::write(const PipeXfer &xfer, std::uint32_t timeout_ms) {
    if (xfer.ep == 0) {
        // 非标准 IN 控制请求的延时应答（FunctionFS 的 write(ep0) 语义）：
        // 只有之前 on_control 挂起了控制 IN 请求时才有意义
        PipeInterfaceHandler *handler = nullptr;
        std::size_t length = 0;
        {
            std::lock_guard lock(mutex_);
            if (!pending_control_.active) {
                return 0;
            }
            try_assign_bytes(pending_control_.data, xfer.data.begin(), xfer.data.end());
            pending_control_.data_ready = true;
            handler = pending_control_.handler;
            length = pending_control_.data.size();
        }
        // 回调传输层重问 on_control；不能持锁，重问路径会再拿这把锁
        if (handler != nullptr) {
            handler->notify_control();
        }
        return length;
    }
    return write_in(xfer.ep, std::span<const std::uint8_t>(xfer.data.data(), xfer.data.size()), timeout_ms);
}

std::size_t PipeDevice::write(std::uint8_t ep, std::span<const std::uint8_t> data, std::uint32_t timeout_ms) {
    if (ep == 0) {
        // 控制应答需要 PipeXfer.setup 语义，走 write(PipeXfer)
        return 0;
    }
    return write_in(ep, data, timeout_ms);
}

std::size_t PipeDevice::try_write(std::uint8_t ep, std::span<const std::uint8_t> data) {
    return write_in(ep, data, 0, false);
}

std::size_t PipeDevice::write_in(std::uint8_t ep, std::span<const std::uint8_t> data, std::uint32_t timeout_ms,
                                 bool block) {
    if ((ep & 0x80) == 0) {
        // 只有 IN 端点能由设备写
        return 0;
    }
    // 阻塞写：端点 FIFO 满时等主机取走（timeout_ms=0 无限等）；断连时
    // 返回已写入量。注意不能持锁调用 notify_in：宿主 IN 请求路径也要这把锁
    std::unique_lock lock(mutex_);
    // 动态构建的端点 FIFO 在首次使用时按 fifo_capacity_ 分配；零堆构建容量固定
    auto *target_buffer = in_buffers_.at(ep);
    if (target_buffer != nullptr && target_buffer->capacity() != fifo_capacity_) {
        target_buffer->set_capacity(fifo_capacity_);
    }
    auto has_space = [this, ep] {
        auto *buffer = in_buffers_.at(ep);
        return !connected_ ||
               (buffer != nullptr && buffer->size() < std::min(fifo_capacity_, buffer->capacity()));
    };
    if (!block) {
        if (!connected_ || !has_space()) {
            return 0;
        }
    }
    else {
        if (timeout_ms == 0) {
            cv_.wait(lock, has_space);
        }
        else if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_space)) {
            return 0;
        }
        if (!connected_) {
            return 0;
        }
    }
    auto *buffer = in_buffers_.at(ep);
    if (buffer == nullptr) {
        return 0;
    }
    const auto usable = std::min(fifo_capacity_, buffer->capacity());
    const auto space = usable > buffer->size() ? usable - buffer->size() : 0;
    const auto length = std::min(space, data.size());
    buffer->append(data.first(length));
    auto *handler = endpoint_handlers_.at(ep) != nullptr ? *endpoint_handlers_.at(ep) : nullptr;
    lock.unlock();
    if (handler != nullptr && length > 0) {
        handler->notify_in(ep);
    }
    return length;
}

bool PipeDevice::enqueue_out(std::uint8_t ep, std::optional<SetupPacket> setup,
                             std::span<const std::uint8_t> data) {
    // 调用方必须持有 mutex_。一笔 OUT 按单槽容量拆块：零堆构建的单笔可能
    // 大于一个槽位；管道本身是字节流，块边界不影响数据内容（USB 2.0 的
    // bulk 端点不携带消息边界）。control OUT 的数据属于同一请求，不拆，
    // 由 can_receive 的长度检查保证能整笔放入。
    const auto capacity = out_chunk_capacity();
    const auto limit = out_queue_limit();
    std::size_t offset = 0;
    std::size_t added = 0;
    bool first = true;
    do {
        if (out_queue_.size() >= limit) {
            for (; added > 0; --added) {
                pop_back_runtime(out_queue_);
            }
            return false;
        }
        const auto length = std::min(capacity, data.size() - offset);
        // 直接在队列槽位里构造，避免临时 PipeXfer 再整体搬移一次
        auto *xfer = try_emplace_runtime(out_queue_);
        if (xfer == nullptr) {
            for (; added > 0; --added) {
                pop_back_runtime(out_queue_);
            }
            return false;
        }
        ++added;
        xfer->ep = ep;
        if (first) {
            xfer->setup = std::move(setup);
        }
        if (!try_assign_bytes(xfer->data, data.begin() + static_cast<std::ptrdiff_t>(offset),
                              data.begin() + static_cast<std::ptrdiff_t>(offset + length))) {
            pop_back_runtime(out_queue_);
            return false;
        }
        offset += length;
        first = false;
    } while (offset < data.size());
    return true;
}

void PipeDevice::on_out_data(std::uint8_t ep, std::span<const std::uint8_t> data) {
    std::function<void(std::uint8_t, std::span<const std::uint8_t>)> handler;
    {
        std::lock_guard lock(mutex_);
        handler = out_handler_;
        if (!handler) {
            // 接口处理器把端点数据统一转发到这里：业务线程 read() 不关心数据来自
            // 哪个接口，复合设备的多个端点共享同一条 FIFO
            // can_receive(length) 已保证槽位足够；若竞态下放不下就整笔丢弃，
            // 不能只写入半笔（管道数据没有边界，半笔无法恢复）
            if (!enqueue_out(ep, std::nullopt, data)) {
                return;
            }
        }
    }
    if (handler) {
        handler(ep, data);
    }
    else {
        cv_.notify_all();
    }
}

void PipeDevice::on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                            std::span<std::uint8_t> in_buffer, ControlResult &result,
                            PipeInterfaceHandler *origin) {
    std::function<ControlResult(const SetupPacket &, std::span<const std::uint8_t>, std::span<std::uint8_t>)>
            callback;
    {
        std::lock_guard lock(mutex_);
        callback = control_handler_;
        // 同一笔延迟中的 IN 请求被重问：有数据就回答，没有就继续等
        if (pending_control_.active &&
            pending_control_.setup.request_type == setup.request_type &&
            pending_control_.setup.request == setup.request &&
            pending_control_.setup.value == setup.value &&
            pending_control_.setup.index == setup.index &&
            pending_control_.setup.length == setup.length) {
            if (!pending_control_.data_ready) {
                result = ControlResult::deferred();
                return;
            }
            const auto length = std::min(in_buffer.size(), pending_control_.data.size());
            std::copy_n(pending_control_.data.begin(), length, in_buffer.begin());
            pending_control_ = PendingControl{};
            result = ControlResult::data_in(length);
            return;
        }
    }
    if (callback) {
        result = callback(setup, out_data, in_buffer);
        return;
    }
    if (setup.is_out()) {
        // 没有同步回调：OUT 控制请求交给业务线程读取
        {
            std::lock_guard lock(mutex_);
            // control 数据整笔入队（不拆块）；放不下说明配置错误或主机
            // 请求超预算，按 USB 2.0 §9.3 对该请求回 STALL
            if (!enqueue_out(0, setup, out_data)) {
                result = ControlResult::stall();
                return;
            }
        }
        cv_.notify_all();
        result = ControlResult::handled();
        return;
    }

    // 非标准 IN 控制请求：交给业务线程应答（read 拿到 setup，write(ep=0)
    // 提供数据），在此之前传输层保持 EP0 挂起
    {
        std::lock_guard lock(mutex_);
        pending_control_.active = true;
        pending_control_.data_ready = false;
        pending_control_.setup = setup;
        pending_control_.data.clear();
        pending_control_.handler = origin;
        if (!enqueue_out(0, setup, {})) {
            // 队列满：请求没有交给业务线程，保持 EP0 未挂起状态并 STALL
            pending_control_ = PendingControl{};
            result = ControlResult::stall();
            return;
        }
    }
    cv_.notify_all();
    result = ControlResult::deferred();
}

bool PipeDevice::can_receive(std::size_t length) const {
    std::lock_guard lock(mutex_);
    // 同步回调自己负责消费整笔数据（回显/解析），不占 OUT 队列槽位
    if (out_handler_) {
        return true;
    }
    const auto used = out_queue_.size();
    const auto limit = out_queue_limit();
    if (used >= limit) {
        return false;
    }
    if constexpr (!config::device_runtime_no_heap) {
        // 动态构建的单槽可以容纳任意长度，一笔传输占一个队列元素
        return true;
    }
    else {
        // 固定槽位：一笔传输按 out_message_bytes 拆块，必须能放下所有块
        // 才返回 true；放不下时传输层挂起 URB（NAK），等业务线程取走
        const auto chunks = length == 0 ? std::size_t{1}
                                        : (length + config::out_message_bytes - 1) / config::out_message_bytes;
        return limit - used >= chunks;
    }
}

void PipeDevice::register_endpoint(std::uint8_t ep, PipeInterfaceHandler *handler) {
    std::lock_guard lock(mutex_);
    auto *slot = endpoint_handlers_.at(ep);
    if (slot != nullptr) {
        *slot = handler;
    }
}

void PipeDevice::unregister_endpoint(std::uint8_t ep) {
    std::lock_guard lock(mutex_);
    auto *slot = endpoint_handlers_.at(ep);
    if (slot != nullptr) {
        *slot = nullptr;
    }
}

// ==================== PipeInterfaceHandler ====================

PipeInterfaceHandler::PipeInterfaceHandler(UsbInterface &interface, PipeDevice *pipe, std::uint8_t index) :
    VirtualInterfaceHandler(interface), pipe_(pipe), index_(index) {
}

std::size_t PipeInterfaceHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    std::lock_guard lock(pipe_->mutex_);
    const auto length = std::min(out.size(), pipe_->class_descriptor_.size());
    std::copy_n(pipe_->class_descriptor_.begin(), length, out.begin());
    return pipe_->class_descriptor_.size();
}

std::size_t PipeInterfaceHandler::class_specific_descriptor_data(std::uint8_t type, std::uint8_t index,
                                                                 std::span<std::uint8_t> out) {
    (void) index;
    const auto it = pipe_->custom_descriptors_.find(type);
    if (it == pipe_->custom_descriptors_.end()) {
        return 0;
    }
    const auto length = std::min(out.size(), it->second.size());
    std::copy_n(it->second.begin(), length, out.begin());
    return length;
}

InResult PipeInterfaceHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    std::lock_guard lock(pipe_->mutex_);
    auto *in_buffer = pipe_->in_buffers_.at(address);
    if (in_buffer == nullptr || in_buffer->empty()) {
        return InResult::no_data();
    }
    const auto length = in_buffer->read(buffer);
    pipe_->cv_.notify_all();
    return InResult::data(length);
}

void PipeInterfaceHandler::on_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    pipe_->on_out_data(address, data);
}

bool PipeInterfaceHandler::can_receive(std::uint8_t address, std::size_t length) const {
    (void) address;
    return pipe_->can_receive(length);
}

ControlResult PipeInterfaceHandler::on_control(const SetupPacket &setup,
                                               std::span<const std::uint8_t> out_data,
                                               std::span<std::uint8_t> in_buffer) {
    ControlResult result = ControlResult::stall();
    pipe_->on_control(setup, out_data, in_buffer, result, this);
    return result;
}

std::optional<ControlResult> PipeInterfaceHandler::request_get_status(
        const SetupPacket &, std::span<const std::uint8_t>, std::span<std::uint8_t> in_buffer) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->get_status) {
        return std::nullopt;
    }
    std::uint32_t status = 0;
    const auto value = handler->get_status(*pipe_, &status);
    if (status != 0 || in_buffer.size() < 2) {
        return ControlResult::stall();
    }
    in_buffer[0] = static_cast<std::uint8_t>(value & 0xFF);
    in_buffer[1] = static_cast<std::uint8_t>(value >> 8);
    return ControlResult::data_in(2);
}

std::optional<ControlResult> PipeInterfaceHandler::request_set_feature(
        const SetupPacket &setup, std::span<const std::uint8_t>, std::span<std::uint8_t>) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->set_feature) {
        return std::nullopt;
    }
    std::uint32_t status = 0;
    handler->set_feature(*pipe_, setup.value, &status);
    return status == 0 ? ControlResult::handled() : ControlResult::stall();
}

std::optional<ControlResult> PipeInterfaceHandler::request_clear_feature(
        const SetupPacket &setup, std::span<const std::uint8_t>, std::span<std::uint8_t>) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->clear_feature) {
        return std::nullopt;
    }
    std::uint32_t status = 0;
    handler->clear_feature(*pipe_, setup.value, &status);
    return status == 0 ? ControlResult::handled() : ControlResult::stall();
}

std::optional<ControlResult> PipeInterfaceHandler::request_get_interface(
        const SetupPacket &, std::span<const std::uint8_t>, std::span<std::uint8_t> in_buffer) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->get_interface) {
        return std::nullopt;
    }
    if (in_buffer.empty()) {
        return ControlResult::stall();
    }
    std::uint32_t status = 0;
    in_buffer[0] = handler->get_interface(*pipe_, &status);
    return status == 0 ? ControlResult::data_in(1) : ControlResult::stall();
}

std::optional<ControlResult> PipeInterfaceHandler::request_set_interface(
        const SetupPacket &setup, std::span<const std::uint8_t>, std::span<std::uint8_t>) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->set_interface) {
        return std::nullopt;
    }
    std::uint32_t status = 0;
    handler->set_interface(*pipe_, setup.value, &status);
    return status == 0 ? ControlResult::handled() : ControlResult::stall();
}

std::optional<ControlResult> PipeInterfaceHandler::request_endpoint_get_status(
        const SetupPacket &setup, std::span<const std::uint8_t>, std::span<std::uint8_t> in_buffer) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->endpoint_get_status) {
        return std::nullopt;
    }
    const auto ep_address = static_cast<std::uint8_t>(setup.index & 0xFF);
    std::uint32_t status = 0;
    const auto value = handler->endpoint_get_status(*pipe_, ep_address, &status);
    if (status != 0 || in_buffer.size() < 2) {
        return ControlResult::stall();
    }
    in_buffer[0] = static_cast<std::uint8_t>(value & 0xFF);
    in_buffer[1] = static_cast<std::uint8_t>(value >> 8);
    return ControlResult::data_in(2);
}

std::optional<ControlResult> PipeInterfaceHandler::request_endpoint_set_feature(
        const SetupPacket &setup, std::span<const std::uint8_t>, std::span<std::uint8_t>) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->endpoint_set_feature) {
        return std::nullopt;
    }
    const auto ep_address = static_cast<std::uint8_t>(setup.index & 0xFF);
    std::uint32_t status = 0;
    handler->endpoint_set_feature(*pipe_, setup.value, ep_address, &status);
    return status == 0 ? ControlResult::handled() : ControlResult::stall();
}

std::optional<ControlResult> PipeInterfaceHandler::request_endpoint_clear_feature(
        const SetupPacket &setup, std::span<const std::uint8_t>, std::span<std::uint8_t>) {
    std::shared_ptr<const PipeStandardRequestHandler> handler;
    {
        std::lock_guard lock(pipe_->mutex_);
        handler = pipe_->standard_request_handler_;
    }
    if (handler == nullptr || !handler->endpoint_clear_feature) {
        return std::nullopt;
    }
    const auto ep_address = static_cast<std::uint8_t>(setup.index & 0xFF);
    std::uint32_t status = 0;
    handler->endpoint_clear_feature(*pipe_, setup.value, ep_address, &status);
    return status == 0 ? ControlResult::handled() : ControlResult::stall();
}

void PipeInterfaceHandler::on_connection() {
    std::lock_guard lock(pipe_->mutex_);
    pipe_->connected_ = true;
    pipe_->pending_control_ = PipeDevice::PendingControl{};
    for (auto &buffer: pipe_->in_buffers_.slots()) {
        buffer.clear();
    }
    pipe_->out_queue_.clear();
    pipe_->cv_.notify_all();
}

void PipeInterfaceHandler::on_disconnection() {
    std::lock_guard lock(pipe_->mutex_);
    pipe_->connected_ = false;
    pipe_->pending_control_ = PipeDevice::PendingControl{};
    for (auto &buffer: pipe_->in_buffers_.slots()) {
        buffer.clear();
    }
    pipe_->out_queue_.clear();
    pipe_->cv_.notify_all();
}

void PipeInterfaceHandler::on_endpoint_enable(const EndpointInfo &info) {
    pipe_->register_endpoint(info.endpoint.address, this);
}

void PipeInterfaceHandler::on_endpoint_disable(const EndpointInfo &info) {
    pipe_->unregister_endpoint(info.endpoint.address);
}

} // namespace usbipdcpp::device
