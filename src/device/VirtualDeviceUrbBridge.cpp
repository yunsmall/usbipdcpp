#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"

#include <algorithm>
#include <utility>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/EndpointTypes.h"

namespace usbipdcpp::device {

namespace {

/// 从 transfer 里取 OUT/控制 OUT 的数据视图
[[nodiscard]] std::span<const std::uint8_t> payload_view(TransferOperator &op, void *handle,
                                                         std::size_t length) {
    const auto buffer = op.transfer_buffer(handle);
    const auto offset = op.payload_offset(handle, length);
    if (offset > buffer.size() || length > buffer.size() - offset) {
        return {};
    }
    return {reinterpret_cast<const std::uint8_t *>(buffer.data() + offset), length};
}

} // namespace

VirtualDeviceUrbBridge::VirtualDeviceUrbBridge(UsbDevice &device, std::shared_ptr<DeviceHandler> core) :
    UrbExecutor(device, std::make_unique<EndpointTransferRouter>()), core_(core),
    router_(static_cast<EndpointTransferRouter *>(transfer_operator())),
    iso_scheduler_(static_cast<UsbSpeed>(device.speed)), software_iso_pacer_(iso_scheduler_),
    iso_pacer_(&software_iso_pacer_) {
    core_->set_hooks(DeviceHooks{
            .context = this,
            .in_ready = in_ready_cb,
            .out_ready = out_ready_cb,
            .control_ready = control_ready_cb,
            .endpoint_operator = endpoint_operator_cb,
    });
}

VirtualDeviceUrbBridge::~VirtualDeviceUrbBridge() = default;

} // namespace usbipdcpp::device

namespace usbipdcpp::detail {

std::shared_ptr<UrbExecutor> attach_device_handler(UsbDevice &device,
                                                           std::shared_ptr<device::DeviceHandler> core) {
    return std::make_shared<device::VirtualDeviceUrbBridge>(device, std::move(core));
}

} // namespace usbipdcpp::detail

namespace usbipdcpp::device {

void VirtualDeviceUrbBridge::set_iso_scheduler_driver(IsoSchedulerDriver *driver) {
    iso_scheduler_.set_driver(driver);
}

bool VirtualDeviceUrbBridge::submit_direct_in(const TransferRequest &request, TransferHandle &transfer,
                                              std::uint8_t address, std::size_t length) {
    auto *op = transfer.get_operator();
    if (op == nullptr || !op->supports_direct_memory(transfer.get())) {
        return false;
    }
    DirectIoSource source;
    if (!core_->start_direct_in(address, length, source)) {
        return false;
    }
    // start_direct_in 成功即由适配器负责 complete：不能用这块内存时必须
    // 明确退回，设备类才能保持状态并允许普通 on_in 路径
    if (source.memory.empty() || source.length == 0) {
        if (source.complete != nullptr) {
            source.complete(source.context, 0, DIRECT_IO_NOT_CONSUMED);
        }
        return false;
    }
    if (!op->bind_direct_in(transfer.get(), source.memory, source.offset, source.length)) {
        if (source.complete != nullptr) {
            source.complete(source.context, 0, DIRECT_IO_NOT_CONSUMED);
        }
        return false;
    }
    if (source.complete != nullptr) {
        // 数据已经交给传输层，设备类的状态立即推进（发送失败由会话错误处理）
        source.complete(source.context, source.length, 0);
    }
    op->set_actual_length(transfer.get(), source.length);
    responder_->submit(
            TransferCompletion::ok_with_transfer(request.id, static_cast<std::uint32_t>(source.length),
                                                 std::move(transfer)));
    return true;
}

void VirtualDeviceUrbBridge::endpoint_operator_cb(void *context, std::uint8_t address,
                                                   TransferOperator *op) noexcept {
    auto *self = static_cast<VirtualDeviceUrbBridge *>(context);
    if (self->router_ != nullptr && op != nullptr) {
        // 装配阶段调用；同一端点重复 setup 时注册同一个操作器，属于幂等操作
        (void) self->router_->bind_endpoint_operator(address, op);
    }
}

void VirtualDeviceUrbBridge::in_ready_cb(void *context, std::uint8_t address) noexcept {
    static_cast<VirtualDeviceUrbBridge *>(context)->on_in_ready(address);
}

void VirtualDeviceUrbBridge::out_ready_cb(void *context, std::uint8_t address) noexcept {
    static_cast<VirtualDeviceUrbBridge *>(context)->on_out_ready(address);
}

void VirtualDeviceUrbBridge::control_ready_cb(void *context) noexcept {
    static_cast<VirtualDeviceUrbBridge *>(context)->on_control_ready();
}

void VirtualDeviceUrbBridge::on_control_ready() {
    std::lock_guard lock(mutex_);
    if (!pending_control_ || responder_ == nullptr) {
        return;
    }
    auto pending = std::move(*pending_control_);
    pending_control_.reset();
    error_code ec;
    handle_control(pending.request, std::move(pending.transfer), pending.endpoint, ec);
}

void VirtualDeviceUrbBridge::on_in_ready(std::uint8_t address) {
    std::lock_guard lock(mutex_);
    drain_in(address);
}

void VirtualDeviceUrbBridge::on_out_ready(std::uint8_t address) {
    std::lock_guard lock(mutex_);
    drain_out(address);
}

void VirtualDeviceUrbBridge::start(TransferResponder &responder, IsoPacing pacing, error_code &ec) {
    {
        std::lock_guard lock(mutex_);
        iso_pacer_ = pacing == IsoPacing::Software ? static_cast<IsoPacer *>(&software_iso_pacer_)
                                                   : static_cast<IsoPacer *>(&hardware_iso_pacer_);
    }
    UrbExecutor::start(responder, pacing, ec);
    if (ec) {
        return;
    }
    // 已物理移除的设备打不开：与真实后端的 open 失败保持一致，让导入按
    // “设备打不开”失败（USB/IP 回 NA），随后 release_device 会把它丢弃
    if (is_device_removed()) {
        remove_responder();
        ec = make_error_code(ErrorType::NO_DEVICE);
        return;
    }
    std::lock_guard lock(mutex_);
    responder_ = &responder;
    core_->notify_connection(true);
    if (iso_pacer_->pacing() == IsoPacing::Software) {
        iso_pacer_->start();
    }
}

void VirtualDeviceUrbBridge::stop(error_code &ec) {
    {
        std::lock_guard lock(mutex_);
        // 先停节拍器：它会丢弃尚未服务的 URB，之后 responder 才能安全清空
        iso_pacer_->stop();
        for (auto &list: in_parked_) {
            list.clear();
        }
        for (auto &list: out_parked_) {
            list.clear();
        }
        pending_control_.reset();
        core_->notify_connection(false);
        responder_ = nullptr;
    }
    UrbExecutor::stop(ec);
}

void VirtualDeviceUrbBridge::receive_urb(const TransferRequest &request, TransferHandle transfer, UsbEndpoint ep,
                                         usbipdcpp::error_code &ec) {
    std::lock_guard lock(mutex_);
    if (responder_ == nullptr) {
        ec = std::make_error_code(std::errc::not_connected);
        return;
    }

    if (request.is_control()) {
        handle_control(request, std::move(transfer), ep, ec);
        return;
    }
    if (request.iso_packet_count() > 0) {
        handle_iso(request, std::move(transfer), ep, ec);
        return;
    }
    if (request.is_in()) {
        handle_in(request, std::move(transfer), ep, ec);
    }
    else {
        handle_out(request, std::move(transfer), ep, ec);
    }
}

void VirtualDeviceUrbBridge::handle_control(const TransferRequest &request, TransferHandle transfer,
                                            const UsbEndpoint &ep, usbipdcpp::error_code &ec) {
    (void) ec;
    auto *op = transfer.get_operator();
    if (op == nullptr) {
        responder_->submit(TransferCompletion::stalled(request.id));
        return;
    }

    const auto transfer_buffer = op->transfer_buffer(transfer.get());
    std::span<std::uint8_t> in_buffer;
    if (request.is_in()) {
        const auto length = std::min<std::size_t>(request.transfer_buffer_length, transfer_buffer.size());
        in_buffer = {reinterpret_cast<std::uint8_t *>(transfer_buffer.data()), length};
    }

    std::span<const std::uint8_t> out_data;
    if (!request.is_in() && request.transfer_buffer_length > 0) {
        // OUT 方向以主机提交的长度为准，理由同 handle_out
        out_data = payload_view(*op, transfer.get(), request.transfer_buffer_length);
    }

    auto result = core_->control(request.setup, out_data, in_buffer);
    switch (result.action) {
        case ControlAction::Handled:
            // OUT 控制传输没有 IN 数据阶段，但主机驱动（如 uvcvideo 的
            // SET_CUR PROBE）会检查 usb_control_msg 的返回值：必须回报实际
            // 写入的字节数，回 0 会被当成失败
            responder_->submit(TransferCompletion::ok(
                    request.id, request.is_in() ? 0 : request.transfer_buffer_length));
            break;
        case ControlAction::DataIn:
            op->set_actual_length(transfer.get(), result.length);
            responder_->submit(TransferCompletion::ok_with_transfer(request.id,
                                                                     static_cast<std::uint32_t>(result.length),
                                                                     std::move(transfer)));
            break;
        case ControlAction::Stall:
            responder_->submit(TransferCompletion::stalled(request.id));
            break;
        case ControlAction::Deferred:
            if (!request.is_in() || pending_control_.has_value()) {
                // 只有 IN 数据阶段可以稍后回答；同一时刻只允许一笔待决控制
                responder_->submit(TransferCompletion::stalled(request.id));
                break;
            }
            // 保持主机请求挂起（USB/IP 不回 RET_SUBMIT = NAK），等设备类
            // notify_control_ready() 后用同一份 setup/IN 缓冲重新询问
            pending_control_.emplace(PendingControl{request, std::move(transfer), ep});
            break;
    }
}

void VirtualDeviceUrbBridge::handle_in(const TransferRequest &request, TransferHandle transfer,
                                       const UsbEndpoint &ep, usbipdcpp::error_code &ec) {
    (void) ec;
    auto *op = transfer.get_operator();
    if (op == nullptr) {
        responder_->submit(TransferCompletion::stalled(request.id));
        return;
    }
    // ENDPOINT_HALT 是端点级 STALL：URB 直接以 EPIPE 完成，不能再向设备类
    // 取数据（BOT 等设备类会主动 halt 端点来报告传输阶段错误）
    if (core_->is_endpoint_halted(ep.address)) {
        responder_->submit(TransferCompletion::stalled(request.id));
        return;
    }

    // 先试直接源：命中时不需要给操作器分配普通 payload 缓冲
    if (submit_direct_in(request, transfer, ep.address, request.transfer_buffer_length)) {
        return;
    }
    const auto transfer_buffer = op->transfer_buffer(transfer.get());
    const auto length = std::min<std::size_t>(request.transfer_buffer_length, transfer_buffer.size());
    const auto buffer = std::span<std::uint8_t>(reinterpret_cast<std::uint8_t *>(transfer_buffer.data()), length);
    const auto result = core_->read_in(ep.address, buffer);

    if (result.status == InStatus::NoData) {
        const auto slot = endpoint_slot(ep.address);
        if (!try_push_parked(in_parked_[slot], ParkedUrb{request, std::move(transfer), ep})) {
            // 每端点挂起 URB 数达到预算：回 EPIPE，避免无限占用内存
            responder_->submit(TransferCompletion::stalled(request.id));
        }
        return;
    }
    if (result.status == InStatus::ZeroLength) {
        responder_->submit(TransferCompletion::ok(request.id));
        return;
    }

    op->set_actual_length(transfer.get(), result.length);
    auto completion = TransferCompletion::ok_with_transfer(
            request.id, static_cast<std::uint32_t>(result.length), std::move(transfer));
    completion.zero_packet = result.zero_packet;
    responder_->submit(std::move(completion));
}

void VirtualDeviceUrbBridge::handle_out(const TransferRequest &request, TransferHandle transfer,
                                        const UsbEndpoint &ep, usbipdcpp::error_code &ec) {
    (void) ec;
    auto *op = transfer.get_operator();
    if (op == nullptr) {
        responder_->submit(TransferCompletion::stalled(request.id));
        return;
    }
    if (core_->is_endpoint_halted(ep.address)) {
        responder_->submit(TransferCompletion::stalled(request.id));
        return;
    }

    // 设备类知道后续数据量时把提示带在完成里，raw-gadget 可以一次挂多包；
    // 0 表示按端点包长处理
    auto complete_ok = [&](std::uint32_t actual) {
        auto completion = TransferCompletion::ok(request.id, actual);
        completion.next_out_transfer_length = core_->next_out_transfer_length(ep.address);
        responder_->submit(std::move(completion));
    };

    if (op->direct_out_received(transfer.get())) {
        // 数据已在 receive_direct 里直接落位并交给设备类，不能再走 on_out
        const auto actual = static_cast<std::uint32_t>(
                std::min<std::size_t>(op->get_actual_length(transfer.get()), request.transfer_buffer_length));
        complete_ok(actual);
        return;
    }

    // OUT 方向的 payload 长度由主机提交的 transfer_buffer_length 决定：
    // 未注册专用操作器的端点（generic_op_）在提交阶段 get_actual_length 可能
    // 仍为 0，把它当长度会把真实 payload 当空数据投递
    const auto actual = static_cast<std::uint32_t>(request.transfer_buffer_length);

    if (!core_->can_receive(ep.address, actual)) {
        const auto slot = endpoint_slot(ep.address);
        // 端点暂时没空间：等价于 USB 2.0 §8.5.1 的 NAK，URB 连同数据传输
        // 一起挂起，等 notify_out_ready 重试；固定容量满时以 EPIPE 结束
        if (!try_push_parked(out_parked_[slot], ParkedUrb{request, std::move(transfer), ep})) {
            responder_->submit(TransferCompletion::stalled(request.id));
        }
        return;
    }

    const auto data = payload_view(*op, transfer.get(), actual);
    if (actual > 0 && data.empty()) {
        responder_->submit(TransferCompletion::stalled(request.id));
        return;
    }
    core_->write_out(ep.address, data);
    complete_ok(actual);
}

void VirtualDeviceUrbBridge::handle_iso(const TransferRequest &request, TransferHandle transfer,
                                        const UsbEndpoint &ep, usbipdcpp::error_code &ec) {
    (void) ec;
    auto *op = transfer.get_operator();
    if (op == nullptr) {
        responder_->submit(TransferCompletion::stalled(request.id));
        return;
    }

    if (iso_pacer_->pacing() == IsoPacing::Software) {
        // 软件节拍：按设备类声明的音频/视频时长延迟服务，模拟总线帧节奏
        std::size_t declared = 0;
        const auto packets = static_cast<std::uint32_t>(request.iso_packet_count());
        for (std::uint32_t i = 0; i < packets; ++i) {
            declared += op->get_iso_descriptor(transfer.get(), static_cast<int>(i)).length;
        }
        const auto duration = core_->iso_service_duration(ep.address, declared);
        iso_pacer_->submit(*responder_, ep, EndpointAttributes::Isochronous, duration, request.id,
                           std::move(transfer),
                           [this, request](TransferResponder &responder, const UsbEndpoint &endpoint,
                                           std::uint32_t, TransferHandle &&handle) {
                               process_iso(request, std::move(handle), endpoint, responder);
                           });
        return;
    }

    process_iso(request, std::move(transfer), ep, *responder_);
}

void VirtualDeviceUrbBridge::process_iso(const TransferRequest &request, TransferHandle transfer,
                                         const UsbEndpoint &ep, TransferResponder &responder) {
    auto *op = transfer.get_operator();
    if (op == nullptr) {
        responder.submit(TransferCompletion::stalled(request.id));
        return;
    }

    const auto packets = static_cast<std::uint32_t>(request.iso_packet_count());
    const auto buffer = op->transfer_buffer(transfer.get());
    std::uint32_t total = 0;
    std::uint32_t errors = 0;

    for (std::uint32_t i = 0; i < packets; ++i) {
        auto descriptor = op->get_iso_descriptor(transfer.get(), static_cast<int>(i));
        if (!request.iso_descriptors_provided && descriptor.length == 0 && ep.max_packet_size != 0) {
            // 传输层没有提供包描述符（如 raw-gadget 只给 URB 长度）：按端点
            // 最大包长把 URB 缓冲均分成 packets 个槽位。有描述符时 length==0
            // 是合法的零长度包，必须原样保留，不能顶替成整包
            const auto offset = static_cast<std::size_t>(i) * ep.max_packet_size;
            if (offset < buffer.size()) {
                descriptor.offset = static_cast<std::uint32_t>(offset);
                descriptor.length = static_cast<std::uint32_t>(
                        std::min<std::size_t>(ep.max_packet_size, buffer.size() - offset));
            }
        }
        // 主机提供的 offset/length 不可信：包缓冲区间必须完整落在 transfer
        // 缓冲内，否则 subspan 会越界；越界包按 0 字节 + overrun 状态应答
        if (descriptor.offset > buffer.size() || descriptor.length > buffer.size() - descriptor.offset) {
            descriptor.actual_length = 0;
            descriptor.status = static_cast<std::uint32_t>(UrbStatusType::StatusEEOVERFLOW);
        }
        else {
            auto packet = buffer.subspan(descriptor.offset, descriptor.length);
            if (request.is_in()) {
                IsoFrameInfo frame{
                        .frame = request.start_frame,
                        .packet_index = i,
                        .packets_in_frame = packets,
                        .offset = descriptor.offset,
                        .length = descriptor.length,
                };
                const auto result = core_->read_iso_in(
                        ep.address, {reinterpret_cast<std::uint8_t *>(packet.data()), packet.size()}, frame);
                descriptor.actual_length = static_cast<std::uint32_t>(result.length);
                descriptor.status = result.status;
            }
            else {
                IsoFrameInfo frame{
                        .frame = request.start_frame,
                        .packet_index = i,
                        .packets_in_frame = packets,
                        .offset = descriptor.offset,
                        .length = descriptor.length,
                };
                // 内核 usb_submit_urb 会把 iso_frame_desc[n].status 初始化为
                // -EXDEV，必须显式覆盖；设备类返回该包状态（0 = 成功）。
                // 失败包没有“已交付的字节”，实际长度必须报 0
                const auto status = core_->write_iso_out(
                        ep.address, {reinterpret_cast<const std::uint8_t *>(packet.data()), packet.size()}, frame);
                descriptor.actual_length = status == 0 ? descriptor.length : 0;
                descriptor.status = status;
            }
        }
        op->set_iso_descriptor(transfer.get(), static_cast<int>(i), descriptor);
        total += descriptor.actual_length;
        if (descriptor.status != 0) {
            ++errors;
        }
    }

    auto completion = TransferCompletion::with_transfer(
            request.id, 0, total, packets, std::move(transfer));
    completion.error_count = errors;
    responder.submit(std::move(completion));
    iso_pacer_->on_urb_done(ep.address, request.id);
}

void VirtualDeviceUrbBridge::drain_in(std::uint8_t address) {
    if (!valid_endpoint_address(address)) {
        return;
    }
    auto &parked = in_parked_[endpoint_slot(address)];
    while (!parked.empty()) {
        auto entry = std::move(parked.front());
        parked.erase(parked.begin());

        auto *op = entry.transfer.get_operator();
        if (op == nullptr) {
            responder_->submit(TransferCompletion::stalled(entry.request.id));
            continue;
        }
        if (core_->is_endpoint_halted(entry.endpoint.address)) {
            // 挂起期间设备类置了 halt：已提交的 URB 也必须以 STALL 结束
            responder_->submit(TransferCompletion::stalled(entry.request.id));
            continue;
        }
        if (submit_direct_in(entry.request, entry.transfer, entry.endpoint.address,
                             entry.request.transfer_buffer_length)) {
            continue;
        }
        const auto transfer_buffer = op->transfer_buffer(entry.transfer.get());
        const auto length = std::min<std::size_t>(entry.request.transfer_buffer_length, transfer_buffer.size());
        const auto buffer =
                std::span<std::uint8_t>(reinterpret_cast<std::uint8_t *>(transfer_buffer.data()), length);
        const auto result = core_->read_in(entry.endpoint.address, buffer);

        if (result.status == InStatus::NoData) {
            parked.push_back(std::move(entry));
            std::rotate(parked.begin(), parked.end() - 1, parked.end());
            return;
        }
        if (result.status == InStatus::ZeroLength) {
            responder_->submit(TransferCompletion::ok(entry.request.id));
            continue;
        }
        op->set_actual_length(entry.transfer.get(), result.length);
        auto completion = TransferCompletion::ok_with_transfer(
                entry.request.id, static_cast<std::uint32_t>(result.length), std::move(entry.transfer));
        completion.zero_packet = result.zero_packet;
        responder_->submit(std::move(completion));
    }
}

void VirtualDeviceUrbBridge::drain_out(std::uint8_t address) {
    if (!valid_endpoint_address(address)) {
        return;
    }
    auto &parked = out_parked_[endpoint_slot(address)];
    while (!parked.empty()) {
        auto entry = std::move(parked.front());
        parked.erase(parked.begin());

        auto *op = entry.transfer.get_operator();
        if (op == nullptr) {
            responder_->submit(TransferCompletion::stalled(entry.request.id));
            continue;
        }
        if (core_->is_endpoint_halted(entry.endpoint.address)) {
            responder_->submit(TransferCompletion::stalled(entry.request.id));
            continue;
        }
        if (!core_->can_receive(entry.endpoint.address, entry.request.transfer_buffer_length)) {
            // 端点暂时不可接收：放回队首，等下一次 notify_out_ready
            parked.push_back(std::move(entry));
            std::rotate(parked.begin(), parked.end() - 1, parked.end());
            return;
        }
        if (op->direct_out_received(entry.transfer.get())) {
            const auto actual = static_cast<std::uint32_t>(
                    std::min<std::size_t>(op->get_actual_length(entry.transfer.get()),
                                          entry.request.transfer_buffer_length));
            responder_->submit(TransferCompletion::ok(entry.request.id, actual));
            continue;
        }
        // OUT 方向以主机提交的长度为准，理由同 handle_out
        const auto actual = static_cast<std::uint32_t>(entry.request.transfer_buffer_length);
        const auto data = payload_view(*op, entry.transfer.get(), actual);
        if (actual > 0 && data.empty()) {
            responder_->submit(TransferCompletion::stalled(entry.request.id));
            continue;
        }
        core_->write_out(entry.endpoint.address, data);
        responder_->submit(TransferCompletion::ok(entry.request.id, actual));
    }
}

CancelResult VirtualDeviceUrbBridge::cancel_transfer(std::uint32_t transfer_id, std::uint32_t cancel_token) {
    (void) cancel_token;
    std::lock_guard lock(mutex_);
    if (pending_control_ && pending_control_->request.id == transfer_id) {
        pending_control_.reset();
        return CancelResult::Cancelled;
    }
    for (auto &list: in_parked_) {
        auto it = std::find_if(list.begin(), list.end(), [transfer_id](const ParkedUrb &entry) {
            return entry.request.id == transfer_id;
        });
        if (it != list.end()) {
            list.erase(it);
            return CancelResult::Cancelled;
        }
    }
    for (auto &list: out_parked_) {
        auto it = std::find_if(list.begin(), list.end(), [transfer_id](const ParkedUrb &entry) {
            return entry.request.id == transfer_id;
        });
        if (it != list.end()) {
            list.erase(it);
            return CancelResult::Cancelled;
        }
    }
    if (iso_pacer_->cancel(transfer_id)) {
        return CancelResult::Cancelled;
    }
    return CancelResult::NotFound;
}

} // namespace usbipdcpp::device
