#include "usbipdcpp/transport/dcd/DcdGadget.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/handler/DeviceHandler.h"
#include "usbipdcpp/core/transfer/CompletionData.h"
#include "usbipdcpp/core/transfer/OutRequestSizing.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/utils/FixedVector.h"

#include "../device_core/DeviceControl.h"

namespace usbipdcpp::dcd {

namespace {

using device_core::ControlStage;

/// 事件队列的编译期上限；运行容量由 DcdGadgetOptions::event_queue_capacity
/// 指定，超过上限时按上限截断
constexpr std::size_t event_queue_max_capacity = 64;

/**
 * @brief 控制器中断投递给 USB 任务的事件
 *
 * 固定大小的 POD，事件队列不分配内存。
 */
struct HardwareEvent {
    enum class Type : std::uint8_t {
        Setup,
        XferComplete,
        BusReset,
        Suspend,
        Resume,
        Unplug
    };

    Type type = Type::Suspend;
    std::uint8_t address = 0;
    std::uint8_t speed = 0;
    std::uint16_t length = 0;
    std::int32_t status = 0;
    std::uint8_t setup[8] = {};
};

/**
 * @brief 单生产者（中断）/单消费者（USB 任务）的无锁事件队列
 *
 * 容量留一个空位区分满/空。溢出不阻塞中断，只置标志；消费者发现后把
 * 设备标记为停止请求，避免在丢了 setup/完成事件后继续跑一个必然卡住的会话。
 */
class EventQueue {
public:
    explicit EventQueue(std::size_t capacity) :
        capacity_(std::clamp<std::size_t>(capacity, 2, event_queue_max_capacity)) {
    }

    bool push(const HardwareEvent &event) {
        const auto tail = tail_.load(std::memory_order_relaxed);
        const auto next = (tail + 1) % capacity_;
        if (next == head_.load(std::memory_order_acquire)) {
            overflowed_.store(true, std::memory_order_relaxed);
            return false;
        }
        slots_[tail] = event;
        tail_.store(next, std::memory_order_release);
        return true;
    }

    bool pop(HardwareEvent &event) {
        const auto head = head_.load(std::memory_order_relaxed);
        if (head == tail_.load(std::memory_order_acquire)) {
            return false;
        }
        event = slots_[head];
        head_.store((head + 1) % capacity_, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool overflowed() const noexcept {
        return overflowed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool has_data() const noexcept {
        return head_.load(std::memory_order_acquire) != tail_.load(std::memory_order_acquire);
    }

    void reset_overflow() noexcept {
        overflowed_.store(false, std::memory_order_release);
    }

private:
    std::array<HardwareEvent, event_queue_max_capacity> slots_{};
    std::size_t capacity_;
    std::atomic<std::size_t> head_{0};
    std::atomic<std::size_t> tail_{0};
    std::atomic<bool> overflowed_{false};
};

/// 一条已提交给设备模型、等待完成消息的传输
struct PendingTransfer {
    enum class Kind : std::uint8_t {
        Control,
        In,
        Out
    };

    std::uint32_t id = 0;
    std::uint8_t endpoint_address = 0;
    Kind kind = Kind::Control;
    SetupPacket setup{};
    ControlStage stage = ControlStage::NoData;
    bool completion_ready = false;
    TransferCompletion completion;
};

/// 一个已启用的数据端点
struct EndpointRuntime {
    UsbEndpoint endpoint;
    std::uint8_t interface_number = 0;
    /// 等时端点：按帧收发单个包，不补 ZLP、不按短包结束请求
    bool is_iso = false;
    /// 硬件上有一笔在途传输（数据或 ZLP）
    bool hw_in_flight = false;
    /// 已提交给设备模型，等完成消息
    bool waiting_model = false;
    /// 设备判定 STALL，等 CLEAR_FEATURE(HALT)
    bool halted = false;
    /// 数据传完后还需要补一个零长度包
    bool zlp_pending = false;
    /// 等待中的模型传输 id（端点关闭时用来取消）
    std::uint32_t pending_id = 0;
    /// 等待中的模型传输；槽位由 USB 任务独占
    PendingTransfer pending;
    /// IN：待发送数据；OUT：接收缓冲
    std::vector<std::uint8_t> buffer;
    /// IN 数据使用 transfer 自身缓冲发送时，handle 必须活到硬件完成
    TransferHandle in_flight_transfer;
    /// 预算模式下该端点单笔缓冲上限（0 = 未启用，按需分配）
    std::size_t buffer_limit = 0;
    /// 设备模型对下一笔 OUT 的精确长度（0 = 由传输层决定）
    std::uint32_t next_out_transfer_length = 0;
};

/**
 * @brief 当前线程正在 submit_urb 的 pending 槽
 *
 * handler 在 submit_urb 内同步提交完成时，on_transfer_completed 在同一个线程
 * 能看到这个上下文，直接把完成写回槽位并跳过完成队列和任务通知。异步完成
 * （设备线程/定时器）走完成队列，语义不受影响。
 */
struct InlineSubmitContext {
    const void *owner = nullptr;
    PendingTransfer *slot = nullptr;
};

thread_local InlineSubmitContext inline_submit_context{};

} // namespace

class DcdGadget::Impl {
public:
    Impl(std::shared_ptr<UsbDevice> device, DcdOps &ops, DcdGadgetOptions options);
    ~Impl();

    void start(usbipdcpp::error_code &ec);
    void stop();
    [[nodiscard]] bool is_started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_requested_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool overflowed() const noexcept {
        return queue_.overflowed();
    }
    [[nodiscard]] const UsbDevice &device() const noexcept {
        return *device_;
    }

    bool poll();
    [[nodiscard]] bool has_pending_work() const;
    void post_setup(const std::uint8_t *setup_bytes);
    void post_xfer_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status);
    void post_bus_reset(UsbSpeed speed);
    void post_suspend();
    void post_resume();
    void post_unplug();

private:
    /// 设备 handler 提交完成消息用的应答接口
    class Responder;

    /// EP0 控制传输当前所处的阶段
    enum class ControlPhase {
        Idle,
        OutData, ///< 已发起 OUT 数据阶段，等完成事件
        Model,   ///< 已交给设备模型，等完成消息
        InData   ///< 已发起 IN 数据阶段，等完成事件
    };

    void handle_event(const HardwareEvent &event);
    /// 中断里把事件写进队列并触发唤醒钩子（包括溢出场景）
    void enqueue(const HardwareEvent &event);
    void handle_setup(const std::uint8_t *setup_bytes);
    void handle_ep0_xfer_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status);
    void handle_xfer_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status);
    void reset_to_default();

    void submit_control(const SetupPacket &setup, ControlStage stage,
                        const std::vector<std::uint8_t> *out_data);
    void handle_control_completion(PendingTransfer &pending);
    void send_status(std::uint8_t address);
    void stall_ep0();
    bool send_xfer(std::uint8_t address, std::uint8_t *buffer, std::uint16_t length, XferKind kind);

    void submit_in(EndpointRuntime &runtime);
    void submit_out(EndpointRuntime &runtime, std::uint16_t actual_length);

    void drain_completions(std::size_t budget);
    [[nodiscard]] bool has_ready_completion() const;
    void on_transfer_completed(TransferCompletion &&completion);
    void request_stop();

    /// 找到 id 对应的 pending 槽（控制或数据端点）
    PendingTransfer *find_pending(std::uint32_t id);
    /// 同步完成的槽当场处理，处理前先清空槽以便重挂时复用
    void finish_inline(PendingTransfer &slot);
    /// 把异步完成按 id 路由到对应的 pending 槽
    bool route_completion(TransferCompletion &&completion);

    void handle_in_completion(PendingTransfer &pending);
    void handle_out_completion(PendingTransfer &pending);

    void issue_in(EndpointRuntime &runtime);
    void issue_out(EndpointRuntime &runtime);

    void enable_endpoint(const device_core::EndpointBinding &binding);
    void teardown_all_endpoints();
    void teardown_interface_endpoints(std::uint8_t interface_number);
    void cancel_runtime_transfer(EndpointRuntime &runtime);
    void rebuild_endpoints();
    [[nodiscard]] EndpointRuntime *find_runtime(std::uint8_t address);

    void apply_standard_endpoint_changes(const SetupPacket &setup);
    void update_endpoint_halt(std::uint8_t address, bool halt);

    void abort_all_pending();
    void remove_pending(std::uint32_t id);

    std::shared_ptr<UsbDevice> device_;
    DcdOps &ops_;
    DcdGadgetOptions options_;
    DcdCapabilities capabilities_{};

    std::uint8_t current_configuration_ = 0;
    ControlPhase control_phase_ = ControlPhase::Idle;
    SetupPacket control_setup_{};
    std::uint32_t control_pending_id_ = 0;
    /// 已发起状态阶段：完成事件可能被硬件过滤，也可能晚到，需要能识别并忽略
    bool control_status_pending_ = false;
    std::uint8_t control_status_address_ = 0;
    /// address_before_status=false 时，等状态阶段完成后再应用地址
    bool pending_set_address_ = false;
    std::uint8_t pending_set_address_value_ = 0;
    bool overflow_reported_ = false;

    std::atomic<bool> started_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::uint32_t> next_id_{1};

    EventQueue queue_;
    std::unique_ptr<Responder> responder_;

    /// EP0 控制传输的数据缓冲（OUT 数据阶段与 IN 应答共用）
    std::vector<std::uint8_t> control_buffer_;

    /// 设备模型完成消息可能来自其它线程；只保护异步完成队列。
    mutable std::mutex pending_mutex_;
    /// 异步完成队列：设备线程/定时器提交的完成先入队，USB 任务按 id 路由。
    /// 容量是结构性上界（每端点一笔 + EP0），不是主机队列深度。
    FixedVector<TransferCompletion, config::max_endpoints + 1> async_completions_;

    /// EP0 当前等待完成的模型传输；由 USB 任务独占
    PendingTransfer control_pending_;

    FixedVector<EndpointRuntime, config::max_endpoints> endpoints_;
};

class DcdGadget::Impl::Responder final : public TransferResponder {
public:
    explicit Responder(Impl &owner) : owner_(owner) {
    }

    void submit(TransferCompletion &&completion) override {
        owner_.on_transfer_completed(std::move(completion));
    }

    void stop_transfer() override {
        owner_.request_stop();
    }

private:
    Impl &owner_;
};

DcdGadget::Impl::Impl(std::shared_ptr<UsbDevice> device, DcdOps &ops, DcdGadgetOptions options) :
    device_(std::move(device)), ops_(ops), options_(options), queue_(options.event_queue_capacity) {
    // 预算为 0 会让 poll 永不处理事件，按 1 兜底
    options_.max_events_per_poll = std::max<std::size_t>(1, options_.max_events_per_poll);
    options_.max_completions_per_poll = std::max<std::size_t>(1, options_.max_completions_per_poll);
}

DcdGadget::Impl::~Impl() {
    stop();
}

void DcdGadget::Impl::start(usbipdcpp::error_code &ec) {
    ec.clear();
    if (started_.load(std::memory_order_acquire)) {
        return;
    }
    if (!device_ || !device_->handler) {
        ec = make_error_code(ErrorType::INVALID_ARG);
        SPDLOG_ERROR("dcd: 设备或 handler 为空");
        return;
    }

    // 清掉上一轮残留：事件、完成消息和端点状态都不能跨会话复用
    HardwareEvent stale;
    while (queue_.pop(stale)) {
    }
    queue_.reset_overflow();
    overflow_reported_ = false;
    current_configuration_ = 0;
    control_phase_ = ControlPhase::Idle;
    control_pending_id_ = 0;
    control_status_pending_ = false;
    pending_set_address_ = false;
    stop_requested_.store(false, std::memory_order_release);
    capabilities_ = ops_.capabilities();
    control_pending_ = PendingTransfer{};
    for (auto &runtime: endpoints_) {
        runtime.pending = PendingTransfer{};
        runtime.pending_id = 0;
    }
    {
        std::lock_guard lock(pending_mutex_);
        async_completions_.clear();
    }

    if (config::dcd_control_bytes != 0) {
        // 预算模式：EP0 控制缓冲一次性预留，运行期 append/resize 不再分配
        control_buffer_.reserve(config::dcd_control_bytes);
    }

    if (!ops_.init(static_cast<UsbSpeed>(device_->speed))) {
        ec = std::make_error_code(std::errc::resource_unavailable_try_again);
        SPDLOG_ERROR("dcd: 控制器初始化失败");
        return;
    }

    // 先绑会话再软连接：主机一旦看到设备，setup 就必须能交给 handler
    responder_ = std::make_unique<Responder>(*this);
    // 控制器按 SOF 给等时节拍，设备栈只准备/消费一帧的数据；
    // 不能再叠加软件调度延迟，否则每帧都会晚一拍
    device_->handler->set_iso_pacing(IsoPacing::Hardware);
    device_->handler->on_new_connection(*responder_, ec);
    if (ec) {
        SPDLOG_ERROR("dcd: 设备会话建立失败：{}", ec.message());
        responder_.reset();
        ops_.deinit();
        return;
    }

    started_.store(true, std::memory_order_release);
    ops_.connect(true);
}

void DcdGadget::Impl::stop() {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    reset_to_default();

    if (device_ && device_->handler) {
        error_code ec;
        device_->handler->on_disconnection(ec);
    }
    ops_.connect(false);
    ops_.deinit();
    responder_.reset();

    HardwareEvent stale;
    while (queue_.pop(stale)) {
    }
}

bool DcdGadget::Impl::poll() {
    if (!started_.load(std::memory_order_acquire)) {
        return false;
    }
    if (queue_.overflowed() && !overflow_reported_) {
        overflow_reported_ = true;
        SPDLOG_ERROR("dcd: 事件队列溢出，硬件事件丢失，停止会话");
        stop_requested_.store(true, std::memory_order_release);
    }

    bool worked = false;
    HardwareEvent event;
    for (std::size_t i = 0; i < options_.max_events_per_poll; ++i) {
        if (!queue_.pop(event)) {
            break;
        }
        worked = true;
        handle_event(event);
    }
    // 处理事件时可能同步提交模型传输并立即拿到完成消息；先看一眼再决定
    // 要不要进入完成队列，避免空转加锁
    if (has_ready_completion()) {
        drain_completions(options_.max_completions_per_poll);
        worked = true;
    }
    return worked;
}

bool DcdGadget::Impl::has_pending_work() const {
    return queue_.has_data() || has_ready_completion();
}

bool DcdGadget::Impl::has_ready_completion() const {
    std::lock_guard lock(pending_mutex_);
    return !async_completions_.empty();
}

void DcdGadget::Impl::handle_event(const HardwareEvent &event) {
    switch (event.type) {
        case HardwareEvent::Type::Setup:
            handle_setup(event.setup);
            break;
        case HardwareEvent::Type::XferComplete:
            handle_xfer_complete(event.address, event.length, event.status);
            break;
        case HardwareEvent::Type::BusReset:
            SPDLOG_INFO("dcd: USB 总线复位（速度 {}）", event.speed);
            reset_to_default();
            break;
        case HardwareEvent::Type::Suspend:
            SPDLOG_DEBUG("dcd: 主机挂起总线");
            break;
        case HardwareEvent::Type::Resume:
            SPDLOG_DEBUG("dcd: 主机恢复总线");
            break;
        case HardwareEvent::Type::Unplug:
            SPDLOG_INFO("dcd: 主机断开");
            reset_to_default();
            break;
    }
}

void DcdGadget::Impl::handle_setup(const std::uint8_t *setup_bytes) {
    if (control_phase_ != ControlPhase::Idle) {
        // 上一笔控制传输没完成主机就发了新 setup，违反 USB 协议
        SPDLOG_WARN("dcd: 控制传输未完成时收到新的 SETUP，返回 STALL");
        stall_ep0();
        return;
    }

    SetupPacket::array_storage raw_setup{};
    std::memcpy(raw_setup.data(), setup_bytes, raw_setup.size());
    const SetupPacket setup = SetupPacket::parse(raw_setup);
    const auto stage = device_core::control_stage(setup);
    control_setup_ = setup;
    control_status_pending_ = false;

    if (stage == ControlStage::OutData) {
        if (config::dcd_control_bytes != 0 && setup.length > config::dcd_control_bytes) {
            // OUT 数据长度由主机决定；超过设备预算的请求属于无法支持的请求，
            // 按 USB 规范回 STALL，不能分配超过预算的缓冲
            SPDLOG_WARN("dcd: 控制 OUT 长度 {} 超过 DCD 缓冲预算 {}，返回 STALL",
                        setup.length, config::dcd_control_bytes);
            stall_ep0();
            return;
        }
        control_buffer_.clear();
        control_buffer_.resize(setup.length);
        control_phase_ = ControlPhase::OutData;
        if (!send_xfer(0x00, control_buffer_.data(), setup.length, XferKind::Data)) {
            SPDLOG_ERROR("dcd: EP0 OUT 数据阶段启动失败");
            control_phase_ = ControlPhase::Idle;
            stall_ep0();
        }
        return;
    }

    control_phase_ = ControlPhase::Model;
    submit_control(setup, stage, nullptr);
}

void DcdGadget::Impl::handle_ep0_xfer_complete(std::uint8_t address, std::uint16_t actual_length,
                                               std::int32_t status) {
    if (control_status_pending_ && control_phase_ == ControlPhase::Idle &&
        address == control_status_address_) {
        control_status_pending_ = false;
        if (pending_set_address_) {
            // address_before_status=false：状态阶段完成后才应用地址
            pending_set_address_ = false;
            ops_.set_address(pending_set_address_value_);
        }
        return;
    }

    if (status != 0) {
        SPDLOG_DEBUG("dcd: EP0 传输失败（阶段 {}）：{}", static_cast<int>(control_phase_), status);
        control_phase_ = ControlPhase::Idle;
        stall_ep0();
        return;
    }

    switch (control_phase_) {
        case ControlPhase::OutData:
            if (address != 0x00) {
                return;
            }
            control_buffer_.resize(std::min<std::size_t>(actual_length, control_buffer_.size()));
            control_phase_ = ControlPhase::Model;
            submit_control(control_setup_, ControlStage::OutData, &control_buffer_);
            return;
        case ControlPhase::InData:
            if (address != 0x80) {
                return;
            }
            // 数据阶段完成；状态阶段方向相反（OUT）。完成事件可能被硬件过滤，
            // 不能在这里等待它
            control_phase_ = ControlPhase::Idle;
            send_status(0x00);
            return;
        case ControlPhase::Model:
        case ControlPhase::Idle:
            return;
    }
}

void DcdGadget::Impl::submit_control(const SetupPacket &setup, ControlStage stage,
                                     const std::vector<std::uint8_t> *out_data) {
    control_pending_ = PendingTransfer{};
    control_pending_.id = next_id_.fetch_add(1, std::memory_order_relaxed);
    control_pending_.endpoint_address = setup.calc_ep0_address();
    control_pending_.kind = PendingTransfer::Kind::Control;
    control_pending_.setup = setup;
    control_pending_.stage = stage;
    const std::uint32_t id = control_pending_.id;
    control_pending_id_ = id;

    TransferRequest request{};
    request.id = id;
    request.endpoint = setup.calc_ep0_address();
    // IN 的缓冲长度是主机 wLength，OUT 是实际取到的数据长度
    request.transfer_buffer_length = stage == ControlStage::InData
                                             ? static_cast<std::uint32_t>(setup.length)
                                             : static_cast<std::uint32_t>(out_data ? out_data->size() : 0);
    request.setup = setup;

    const UsbEndpoint &endpoint = request.endpoint == 0x80 ? device_->ep0_in : device_->ep0_out;
    const std::vector<std::uint8_t> empty;
    const auto &data = out_data ? *out_data : empty;
    const auto payload = std::span<const std::byte>(
            reinterpret_cast<const std::byte *>(data.data()), data.size());

    error_code ec;
    inline_submit_context = {this, &control_pending_};
    device_->handler->submit_urb(request, endpoint, {}, payload, false, {}, ec);
    inline_submit_context = {};
    if (!ec) {
        // 同步完成的控制请求当场推进，不等完成队列
        finish_inline(control_pending_);
    }
    else {
        control_pending_id_ = 0;
        control_phase_ = ControlPhase::Idle;
        remove_pending(id);
        SPDLOG_ERROR("dcd: 控制请求 0x{:02x} 处理失败：{}", setup.request, ec.message());
        stall_ep0();
    }
}

void DcdGadget::Impl::handle_control_completion(PendingTransfer &pending) {
    control_pending_id_ = 0;
    if (control_phase_ != ControlPhase::Model) {
        // 总线复位/停止时已经取消，完成消息晚到
        return;
    }

    const SetupPacket &setup = pending.setup;
    if (pending.completion.status != 0) {
        control_phase_ = ControlPhase::Idle;
        stall_ep0();
        return;
    }

    switch (pending.stage) {
        case ControlStage::InData: {
            error_code read_ec;
            if (config::dcd_control_bytes != 0 &&
                pending.completion.actual_length > config::dcd_control_bytes) {
                // 设备侧应答超过预算属于配置错误，不能为它扩容
                SPDLOG_ERROR("dcd: 控制 IN 应答 {} 字节超过 DCD 缓冲预算 {}",
                             pending.completion.actual_length, config::dcd_control_bytes);
                control_phase_ = ControlPhase::Idle;
                stall_ep0();
                return;
            }
            control_buffer_.clear();
            read_completion_data(pending.completion, control_buffer_, read_ec);
            if (read_ec) {
                SPDLOG_ERROR("dcd: 读取控制完成数据失败：{}", read_ec.message());
                control_phase_ = ControlPhase::Idle;
                stall_ep0();
                return;
            }
            if (control_buffer_.size() > setup.length) {
                control_buffer_.resize(setup.length);
            }
            control_phase_ = ControlPhase::InData;
            const auto kind = control_buffer_.empty() ? XferKind::Zlp : XferKind::Data;
            if (!send_xfer(0x80, control_buffer_.empty() ? nullptr : control_buffer_.data(),
                           static_cast<std::uint16_t>(control_buffer_.size()), kind)) {
                SPDLOG_DEBUG("dcd: EP0 IN 数据阶段启动失败");
                control_phase_ = ControlPhase::Idle;
                stall_ep0();
            }
            return;
        }
        case ControlStage::NoData:
            // SET_CONFIGURATION/SET_INTERFACE 必须在状态阶段返回前生效
            apply_standard_endpoint_changes(setup);
            control_phase_ = ControlPhase::Idle;
            if (device_core::is_set_address(setup)) {
                const auto new_address = static_cast<std::uint8_t>(setup.value & 0x7F);
                if (capabilities_.address_before_status) {
                    ops_.set_address(new_address);
                    send_status(0x80);
                }
                else {
                    // 状态阶段完成后再改地址；后端必须上报这次状态完成
                    pending_set_address_ = true;
                    pending_set_address_value_ = new_address;
                    send_status(0x80);
                }
            }
            else {
                send_status(0x80);
            }
            return;
        case ControlStage::OutData:
            // 数据阶段已由 handle_ep0_xfer_complete 取走，这里补状态阶段
            apply_standard_endpoint_changes(setup);
            control_phase_ = ControlPhase::Idle;
            send_status(0x80);
            return;
    }
}

void DcdGadget::Impl::send_status(std::uint8_t address) {
    if (!send_xfer(address, nullptr, 0, XferKind::Status)) {
        SPDLOG_DEBUG("dcd: EP0 状态阶段启动失败（0x{:02x}）", address);
        control_status_pending_ = false;
        return;
    }
    control_status_pending_ = true;
    control_status_address_ = address;
}

bool DcdGadget::Impl::send_xfer(std::uint8_t address, std::uint8_t *buffer, std::uint16_t length,
                                XferKind kind) {
    return ops_.ep_xfer(DcdXfer{.address = address, .buffer = buffer, .length = length, .kind = kind});
}

void DcdGadget::Impl::stall_ep0() {
    if (control_pending_id_ != 0) {
        const std::uint32_t id = control_pending_id_;
        control_pending_id_ = 0;
        remove_pending(id);
        if (device_ && device_->handler) {
            device_->handler->cancel_transfer(id, 0);
        }
    }
    control_phase_ = ControlPhase::Idle;
    control_status_pending_ = false;
    pending_set_address_ = false;
    ops_.ep_set_halt(0x00, true);
    ops_.ep_set_halt(0x80, true);
}

void DcdGadget::Impl::handle_xfer_complete(std::uint8_t address, std::uint16_t actual_length,
                                           std::int32_t status) {
    if ((address & 0x7F) == 0) {
        handle_ep0_xfer_complete(address, actual_length, status);
        return;
    }

    EndpointRuntime *runtime = find_runtime(address);
    if (!runtime) {
        // 端点已随配置切换/复位关闭，硬件完成事件是清理过程中的残留
        return;
    }
    runtime->hw_in_flight = false;
    // 硬件已经用完 IN 数据缓冲，可以归还 transfer
    runtime->in_flight_transfer.reset();

    if (runtime->halted) {
        runtime->zlp_pending = false;
        return;
    }

    if (status != 0) {
        runtime->zlp_pending = false;
        if (runtime->is_iso) {
            // 等时的一帧出错只丢这一帧，不能像块传输那样升级为会话结束；
            // 保持端点排下一帧，主机侧看到的是正常的丢包
            SPDLOG_DEBUG("dcd: 等时端点 0x{:02x} 丢帧：{}", address, status);
            if (runtime->endpoint.is_in()) {
                issue_in(*runtime);
            }
            else {
                issue_out(*runtime);
            }
            return;
        }
        if (status == static_cast<std::int32_t>(UrbStatusType::StatusEPIPE)) {
            update_endpoint_halt(address, true);
        }
        else {
            // 非 STALL 的硬件错误无法判断传输进行到哪一步，结束会话重新枚举
            SPDLOG_ERROR("dcd: 端点 0x{:02x} 传输失败：{}", address, status);
            stop_requested_.store(true, std::memory_order_release);
        }
        return;
    }

    if (runtime->endpoint.is_in()) {
        if (runtime->zlp_pending) {
            runtime->zlp_pending = false;
            runtime->hw_in_flight = send_xfer(address, nullptr, 0, XferKind::Zlp);
            if (!runtime->hw_in_flight) {
                SPDLOG_ERROR("dcd: IN 端点 0x{:02x} ZLP 启动失败", address);
                stop_requested_.store(true, std::memory_order_release);
            }
            return;
        }
        issue_in(*runtime);
        return;
    }

    const auto length = static_cast<std::uint16_t>(
            std::min<std::size_t>(actual_length, runtime->buffer.size()));
    submit_out(*runtime, length);
}

void DcdGadget::Impl::submit_in(EndpointRuntime &runtime) {
    runtime.pending = PendingTransfer{};
    runtime.pending.id = next_id_.fetch_add(1, std::memory_order_relaxed);
    runtime.pending.endpoint_address = runtime.endpoint.address;
    runtime.pending.kind = PendingTransfer::Kind::In;
    const std::uint32_t id = runtime.pending.id;
    runtime.pending_id = id;
    runtime.waiting_model = true;

    TransferRequest request{};
    request.id = id;
    request.endpoint = runtime.endpoint.address;
    if (runtime.is_iso) {
        // 等时 IN 由 SOF 驱动：一次只准备一帧的包，后端在下一帧发出；
        // 不能像块传输那样一次要一大段数据，否则第一帧就会晚到
        request.transfer_buffer_length = runtime.endpoint.max_packet_size;
        request.number_of_packets = 1;
        request.interval = runtime.endpoint.interval;
        request.transfer_flags = static_cast<std::uint32_t>(TransferFlag::URB_ISO_ASAP);
    }
    else {
        request.transfer_buffer_length =
                std::max<std::uint32_t>(runtime.endpoint.max_packet_size, options_.in_request_length);
        if (runtime.buffer_limit != 0) {
            // 预算模式下请求长度不能超过预留的端点缓冲
            request.transfer_buffer_length =
                    std::min<std::uint32_t>(request.transfer_buffer_length,
                                            static_cast<std::uint32_t>(runtime.buffer_limit));
        }
    }

    // 等时包描述符给了模型才知道这一帧的槽位大小；块传输没有描述符
    IsoPacketDescriptor iso_packet{};
    std::span<const IsoPacketDescriptor> iso_descriptors;
    if (runtime.is_iso) {
        iso_packet.offset = 0;
        iso_packet.length = runtime.endpoint.max_packet_size;
        iso_descriptors = std::span<const IsoPacketDescriptor>(&iso_packet, 1);
    }

    error_code ec;
    inline_submit_context = {this, &runtime.pending};
    device_->handler->submit_urb(request, runtime.endpoint, {}, {}, false, iso_descriptors, ec);
    inline_submit_context = {};
    if (!ec) {
        // 同步完成的 IN 当场发出，异步完成留在槽里等完成队列
        finish_inline(runtime.pending);
    }
    else {
        runtime.waiting_model = false;
        runtime.pending_id = 0;
        remove_pending(id);
        SPDLOG_ERROR("dcd: IN 端点 0x{:02x} 提交失败：{}", runtime.endpoint.address, ec.message());
    }
}

void DcdGadget::Impl::submit_out(EndpointRuntime &runtime, std::uint16_t actual_length) {
    runtime.pending = PendingTransfer{};
    runtime.pending.id = next_id_.fetch_add(1, std::memory_order_relaxed);
    runtime.pending.endpoint_address = runtime.endpoint.address;
    runtime.pending.kind = PendingTransfer::Kind::Out;
    const std::uint32_t id = runtime.pending.id;
    runtime.pending_id = id;
    runtime.waiting_model = true;

    TransferRequest request{};
    request.id = id;
    request.endpoint = runtime.endpoint.address;
    request.transfer_buffer_length = actual_length;

    // 主机数据已经在端点缓冲里：作为建议存储传给 operator，接受时由
    // transfer_buffer 直接指向这块内存；ISO handler 直接操作 transfer
    // 内部缓冲，不传存储（由 submit_urb 拷入）
    std::span<std::byte> storage;
    if (!runtime.is_iso && actual_length > 0) {
        storage = std::span<std::byte>(
                reinterpret_cast<std::byte *>(runtime.buffer.data()), actual_length);
    }

    IsoPacketDescriptor iso_packet{};
    std::span<const IsoPacketDescriptor> iso_descriptors;
    if (runtime.is_iso) {
        request.number_of_packets = 1;
        request.interval = runtime.endpoint.interval;
        request.transfer_flags = static_cast<std::uint32_t>(TransferFlag::URB_ISO_ASAP);
        iso_packet.offset = 0;
        iso_packet.length = runtime.endpoint.max_packet_size;
        iso_packet.actual_length = actual_length;
        iso_descriptors = std::span<const IsoPacketDescriptor>(&iso_packet, 1);
    }

    const auto payload = std::span<const std::byte>(
            reinterpret_cast<const std::byte *>(runtime.buffer.data()), actual_length);
    error_code ec;
    inline_submit_context = {this, &runtime.pending};
    device_->handler->submit_urb(request, runtime.endpoint, storage, payload, true, iso_descriptors, ec);
    inline_submit_context = {};
    if (!ec) {
        // 同步完成的 OUT 当场重挂，异步完成留在槽里等完成队列
        finish_inline(runtime.pending);
    }
    else {
        runtime.waiting_model = false;
        runtime.pending_id = 0;
        remove_pending(id);
        SPDLOG_ERROR("dcd: OUT 端点 0x{:02x} 提交失败：{}", runtime.endpoint.address, ec.message());
        issue_out(runtime);
    }
}

void DcdGadget::Impl::drain_completions(std::size_t budget) {
    while (budget-- > 0) {
        TransferCompletion completion;
        {
            std::lock_guard lock(pending_mutex_);
            if (async_completions_.empty()) {
                break;
            }
            completion = std::move(async_completions_.front());
            async_completions_.erase(async_completions_.begin());
        }
        route_completion(std::move(completion));
    }
}

PendingTransfer *DcdGadget::Impl::find_pending(std::uint32_t id) {
    if (id == 0) {
        return nullptr;
    }
    if (control_pending_.id == id) {
        return &control_pending_;
    }
    for (auto &runtime: endpoints_) {
        if (runtime.pending.id == id) {
            return &runtime.pending;
        }
    }
    return nullptr;
}

void DcdGadget::Impl::finish_inline(PendingTransfer &slot) {
    if (!slot.completion_ready) {
        return;
    }
    // 先清空槽再处理：完成处理里的重挂可能马上复用同一个端点槽
    PendingTransfer pending = std::move(slot);
    slot = PendingTransfer{};
    switch (pending.kind) {
        case PendingTransfer::Kind::Control:
            handle_control_completion(pending);
            break;
        case PendingTransfer::Kind::In:
            handle_in_completion(pending);
            break;
        case PendingTransfer::Kind::Out:
            handle_out_completion(pending);
            break;
    }
}

bool DcdGadget::Impl::route_completion(TransferCompletion &&completion) {
    PendingTransfer *slot = find_pending(completion.id);
    if (slot == nullptr) {
        // 端点关闭/复位时已取消，完成消息晚到，直接丢弃
        return false;
    }
    PendingTransfer pending = std::move(*slot);
    *slot = PendingTransfer{};
    pending.completion = std::move(completion);
    pending.completion_ready = true;
    switch (pending.kind) {
        case PendingTransfer::Kind::Control:
            handle_control_completion(pending);
            break;
        case PendingTransfer::Kind::In:
            handle_in_completion(pending);
            break;
        case PendingTransfer::Kind::Out:
            handle_out_completion(pending);
            break;
    }
    return true;
}

void DcdGadget::Impl::on_transfer_completed(TransferCompletion &&completion) {
    // 同步完成：handler 在 submit_urb 内、同一个线程上提交，直接写回槽位
    if (inline_submit_context.owner == this && inline_submit_context.slot != nullptr &&
        inline_submit_context.slot->id == completion.id) {
        inline_submit_context.slot->completion = std::move(completion);
        inline_submit_context.slot->completion_ready = true;
        return;
    }

    bool notify = false;
    {
        std::lock_guard lock(pending_mutex_);
        // 队列非空说明 USB 任务已经被通知过，合并这次通知
        notify = async_completions_.empty();
        if (!async_completions_.try_push_back(std::move(completion))) {
            SPDLOG_ERROR("DCD 完成队列已满，丢弃完成消息");
            stop_requested_.store(true, std::memory_order_release);
            return;
        }
    }
    if (notify && options_.notify_task != nullptr) {
        options_.notify_task(options_.notify_context);
    }
}

void DcdGadget::Impl::request_stop() {
    stop_requested_.store(true, std::memory_order_release);
}

void DcdGadget::Impl::handle_in_completion(PendingTransfer &pending) {
    EndpointRuntime *runtime = find_runtime(pending.endpoint_address);
    if (!runtime) {
        return;
    }
    runtime->waiting_model = false;
    runtime->pending_id = 0;

    if (runtime->halted) {
        // HALT 期间产出的数据丢弃，等 CLEAR_FEATURE 重新拉起端点
        return;
    }

    if (pending.completion.status != 0) {
        if (pending.completion.status == static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE)) {
            update_endpoint_halt(runtime->endpoint.address, true);
        }
        else {
            SPDLOG_DEBUG("dcd: IN 端点 0x{:02x} 完成状态 {}", runtime->endpoint.address,
                         static_cast<std::int32_t>(pending.completion.status));
        }
        return;
    }

    if (runtime->buffer_limit != 0 && pending.completion.actual_length > runtime->buffer_limit) {
        // 设备侧应答超过端点预算属于配置错误，不能为它扩容
        SPDLOG_ERROR("dcd: IN 端点 0x{:02x} 应答 {} 字节超过缓冲预算 {}",
                     runtime->endpoint.address, pending.completion.actual_length, runtime->buffer_limit);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }

    // 优先直接用 transfer 的连续缓冲发送（模型写入的 IN 数据就在里面），
    // handle 保活到硬件完成；operator 不暴露连续缓冲时回退到运行时缓冲
    std::span<const std::byte> payload;
    bool using_transfer_buffer = false;
    if (pending.completion.transfer) {
        auto *op = pending.completion.transfer.get_operator();
        auto buffer = op ? op->transfer_buffer(pending.completion.transfer.get()) : std::span<std::byte>{};
        if (!buffer.empty()) {
            using_transfer_buffer = true;
            const auto length = std::min<std::size_t>(
                    std::min<std::size_t>(pending.completion.actual_length, buffer.size()), 0xFFFF);
            if (length > 0) {
                runtime->in_flight_transfer = std::move(pending.completion.transfer);
                payload = std::span<const std::byte>(
                        reinterpret_cast<const std::byte *>(buffer.data()), length);
            }
        }
    }
    if (!using_transfer_buffer) {
        error_code read_ec;
        runtime->buffer.clear();
        read_completion_data(pending.completion, runtime->buffer, read_ec);
        if (read_ec) {
            SPDLOG_ERROR("dcd: 读取 IN 完成数据失败：{}", read_ec.message());
            return;
        }
        if (runtime->buffer.size() > 0xFFFF) {
            runtime->buffer.resize(0xFFFF);
        }
        payload = std::span<const std::byte>(
                reinterpret_cast<const std::byte *>(runtime->buffer.data()), runtime->buffer.size());
    }

    if (!runtime->is_iso) {
        // ZLP 由设备类决定（对应 usb_request.zero）：MSC 等协议的数据后面
        // 紧跟下一阶段数据，补零会污染主机下一笔 URB
        runtime->zlp_pending =
                pending.completion.zero_packet &&
                device_core::needs_zero_length_packet(payload.size(), runtime->endpoint.max_packet_size);
    }
    // 等时的空包是合法的一帧，不能补 ZLP；ZLP 只属于块/中断传输
    const auto kind = (payload.empty() && !runtime->is_iso) ? XferKind::Zlp : XferKind::Data;
    // IN 方向后端只读；底层内存来自 runtime->buffer，本身不是 const 对象
    runtime->hw_in_flight = send_xfer(
            runtime->endpoint.address,
            payload.empty() ? nullptr : const_cast<std::uint8_t *>(
                                                    reinterpret_cast<const std::uint8_t *>(payload.data())),
            static_cast<std::uint16_t>(payload.size()), kind);
    if (!runtime->hw_in_flight) {
        SPDLOG_ERROR("dcd: IN 端点 0x{:02x} 启动传输失败", runtime->endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
    }
}

void DcdGadget::Impl::handle_out_completion(PendingTransfer &pending) {
    EndpointRuntime *runtime = find_runtime(pending.endpoint_address);
    if (!runtime) {
        return;
    }
    runtime->waiting_model = false;
    runtime->pending_id = 0;

    if (pending.completion.status != 0) {
        runtime->next_out_transfer_length = 0;
        if (pending.completion.status == static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE)) {
            update_endpoint_halt(runtime->endpoint.address, true);
            return;
        }
        SPDLOG_DEBUG("dcd: OUT 端点 0x{:02x} 完成状态 {}", runtime->endpoint.address,
                     static_cast<std::int32_t>(pending.completion.status));
    }
    else {
        runtime->next_out_transfer_length = pending.completion.next_out_transfer_length;
    }
    issue_out(*runtime);
}

void DcdGadget::Impl::issue_in(EndpointRuntime &runtime) {
    if (!started_.load(std::memory_order_acquire) || runtime.halted || runtime.waiting_model ||
        runtime.hw_in_flight || runtime.zlp_pending) {
        return;
    }
    submit_in(runtime);
}

void DcdGadget::Impl::issue_out(EndpointRuntime &runtime) {
    if (!started_.load(std::memory_order_acquire) || runtime.halted || runtime.waiting_model ||
        runtime.hw_in_flight) {
        return;
    }
    const std::size_t packet = runtime.endpoint.max_packet_size;
    if (packet == 0) {
        SPDLOG_ERROR("dcd: 端点 0x{:02x} 的包长为 0", runtime.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    std::size_t size = 0;
    if (runtime.is_iso) {
        // 等时 OUT 每帧收一个包；短包是正常的一帧，不能补齐到整包
        size = packet;
    }
    else {
        // 设备模型可以按协议给出下一笔 OUT 的精确长度（如 MSC 从 CBW 得到
        // 数据阶段总长）。提示经统一规则对齐到包长、夹到单笔上限后使用，
        // 省掉“每包一次完成/重挂”；提示不可用时退回一包
        const auto hint = runtime.next_out_transfer_length;
        runtime.next_out_transfer_length = 0;
        auto limit = std::min<std::uint32_t>(options_.max_out_request_length, 0xFFFF);
        if (runtime.buffer_limit != 0) {
            // 预算是硬上限：提示和 options 的上限都要夹到预留容量内
            limit = std::min<std::uint32_t>(limit, static_cast<std::uint32_t>(runtime.buffer_limit));
        }
        const auto hinted = align_out_request_length(hint, static_cast<std::uint32_t>(packet), limit);
        if (hinted != 0) {
            size = hinted;
        }
        else {
            if (hint != 0 && limit != 0) {
                SPDLOG_DEBUG("dcd: 端点 0x{:02x} 的 OUT 长度提示 {} 无法对齐到包长 {}（上限 {}），回退一包",
                             runtime.endpoint.address, hint, packet, limit);
            }
            // 一包：主机任意长度的传输都由整包序列加最后一包短包/ZLP 完成，
            // 不依赖主机补 ZLP（usb-storage 不补）
            size = packet;
        }
    }
    runtime.buffer.resize(size);
    runtime.hw_in_flight = send_xfer(runtime.endpoint.address, runtime.buffer.data(),
                                     static_cast<std::uint16_t>(size), XferKind::Data);
    if (!runtime.hw_in_flight) {
        SPDLOG_ERROR("dcd: OUT 端点 0x{:02x} 启动接收失败", runtime.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
    }
}

void DcdGadget::Impl::enable_endpoint(const device_core::EndpointBinding &binding) {
    if (binding.endpoint.max_packet_size == 0) {
        SPDLOG_ERROR("端点 0x{:02x} 的 wMaxPacketSize 为 0，DCD 无法启用", binding.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    if (endpoints_.full()) {
        // 设备端点总数超过 USBIPDCPP_MAX_ENDPOINTS：属于配置错误，
        // 不能继续（否则 back()/路由表会越界）
        SPDLOG_ERROR("DCD 端点表已满（上限 {}），无法启用端点 0x{:02x}",
                     config::max_endpoints, binding.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }

    // 预算模式下按端点方向和 options 算出单笔最大长度；预算是唯一硬上限，
    // options 里的长度超过预算时按预算夹紧。只有单包 MPS 本身装不下才属于
    // 配置错误（连一包都收/发不了）
    const auto packet = static_cast<std::uint32_t>(binding.endpoint.max_packet_size);
    const bool is_iso = (binding.endpoint.attributes & 0x03) ==
                        static_cast<std::uint8_t>(EndpointAttributes::Isochronous);
    const auto budget = config::dcd_endpoint_bytes == 0
                                ? std::numeric_limits<std::uint32_t>::max()
                                : static_cast<std::uint32_t>(config::dcd_endpoint_bytes);
    if (packet > budget) {
        SPDLOG_ERROR("端点 0x{:02x} 的包长 {} 超过 DCD 缓冲预算 {}（USBIPDCPP_DCD_ENDPOINT_BYTES）",
                     binding.endpoint.address, packet, config::dcd_endpoint_bytes);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    std::uint32_t needed = packet;
    if (!is_iso) {
        needed = binding.endpoint.is_in()
                         ? std::min(std::max(packet, options_.in_request_length), budget)
                         : std::min(std::max(packet, std::min<std::uint32_t>(options_.max_out_request_length, 0xFFFF)),
                                    budget);
    }

    if (!ops_.ep_open(binding.endpoint)) {
        SPDLOG_ERROR("dcd: 启用端点 0x{:02x} 失败", binding.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }

    EndpointRuntime runtime;
    runtime.endpoint = binding.endpoint;
    runtime.interface_number = binding.interface_number;
    runtime.is_iso = is_iso;
    if (config::dcd_endpoint_bytes != 0) {
        runtime.buffer_limit = needed;
        runtime.buffer.reserve(needed);
    }
    if (!endpoints_.try_push_back(std::move(runtime))) {
        SPDLOG_ERROR("DCD 端点表已满（上限 {}），无法启用端点 0x{:02x}",
                     config::max_endpoints, binding.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    EndpointRuntime &raw = endpoints_.back();

    if (raw.endpoint.is_in()) {
        issue_in(raw);
    }
    else {
        issue_out(raw);
    }
}

void DcdGadget::Impl::cancel_runtime_transfer(EndpointRuntime &runtime) {
    if (runtime.pending_id != 0) {
        const std::uint32_t id = runtime.pending_id;
        runtime.pending_id = 0;
        runtime.waiting_model = false;
        remove_pending(id);
        if (device_ && device_->handler) {
            device_->handler->cancel_transfer(id, 0);
        }
    }
    runtime.hw_in_flight = false;
    runtime.zlp_pending = false;
}

void DcdGadget::Impl::teardown_all_endpoints() {
    for (auto &runtime: endpoints_) {
        cancel_runtime_transfer(runtime);
    }
    if (capabilities_.per_endpoint_close) {
        for (auto &runtime: endpoints_) {
            ops_.ep_close(runtime.endpoint.address);
        }
    }
    else {
        ops_.ep_close_all();
    }
    endpoints_.clear();
}

void DcdGadget::Impl::teardown_interface_endpoints(std::uint8_t interface_number) {
    for (auto it = endpoints_.begin(); it != endpoints_.end();) {
        if (it->interface_number != interface_number) {
            ++it;
            continue;
        }
        cancel_runtime_transfer(*it);
        ops_.ep_close(it->endpoint.address);
        it = endpoints_.erase(it);
    }
}

void DcdGadget::Impl::rebuild_endpoints() {
    teardown_all_endpoints();
    if (current_configuration_ == 0) {
        return;
    }
    for (const auto &binding: device_core::collect_active_endpoints(*device_)) {
        enable_endpoint(binding);
    }
}

EndpointRuntime *DcdGadget::Impl::find_runtime(std::uint8_t address) {
    const auto it = std::find_if(endpoints_.begin(), endpoints_.end(),
                                 [address](const EndpointRuntime &runtime) {
                                     return runtime.endpoint.address == address;
                                 });
    return it == endpoints_.end() ? nullptr : &*it;
}

void DcdGadget::Impl::apply_standard_endpoint_changes(const SetupPacket &setup) {
    const auto change = device_core::classify_endpoint_change(setup);
    switch (change.kind) {
        case device_core::EndpointChange::Kind::None:
            return;
        case device_core::EndpointChange::Kind::SetConfiguration:
            current_configuration_ = change.configuration;
            rebuild_endpoints();
            return;
        case device_core::EndpointChange::Kind::SetInterface:
            if (capabilities_.per_endpoint_close) {
                teardown_interface_endpoints(change.interface_number);
                if (current_configuration_ != 0) {
                    for (const auto &binding: device_core::collect_interface_endpoints(
                                 *device_, change.interface_number)) {
                        enable_endpoint(binding);
                    }
                }
            }
            else {
                // 只支持 close_all 的后端：全量重建，其他接口的端点也会短暂重建
                rebuild_endpoints();
            }
            return;
        case device_core::EndpointChange::Kind::SetEndpointHalt:
            update_endpoint_halt(change.endpoint_address, change.halt);
            return;
    }
}

void DcdGadget::Impl::update_endpoint_halt(std::uint8_t address, bool halt) {
    EndpointRuntime *runtime = find_runtime(address);
    if (!runtime) {
        return;
    }
    runtime->halted = halt;
    if (halt && runtime->waiting_model && runtime->pending_id != 0) {
        // 设备模型里还挂着一笔数据，不能让它在 HALT 之后继续发出去
        const std::uint32_t id = runtime->pending_id;
        runtime->pending_id = 0;
        runtime->waiting_model = false;
        remove_pending(id);
        if (device_ && device_->handler) {
            device_->handler->cancel_transfer(id, 0);
        }
    }
    ops_.ep_set_halt(address, halt);
    if (!halt) {
        // 清除 HALT 后恢复该端点的数据流
        if (runtime->endpoint.is_in()) {
            issue_in(*runtime);
        }
        else {
            issue_out(*runtime);
        }
    }
}

void DcdGadget::Impl::abort_all_pending() {
    FixedVector<std::uint32_t, config::max_endpoints + 1> ids;
    if (control_pending_.id != 0) {
        ids.push_back(control_pending_.id);
        control_pending_ = PendingTransfer{};
    }
    for (auto &runtime: endpoints_) {
        if (runtime.pending.id != 0) {
            ids.push_back(runtime.pending.id);
            runtime.pending = PendingTransfer{};
            runtime.pending_id = 0;
        }
    }
    {
        std::lock_guard lock(pending_mutex_);
        async_completions_.clear();
    }
    if (device_ && device_->handler) {
        for (const auto id: ids) {
            device_->handler->cancel_transfer(id, 0);
        }
    }
}

void DcdGadget::Impl::remove_pending(std::uint32_t id) {
    // 槽位由 USB 任务独占；晚到的异步完成按 id 匹配不到，会自然丢弃
    if (control_pending_.id == id) {
        control_pending_ = PendingTransfer{};
        return;
    }
    for (auto &runtime: endpoints_) {
        if (runtime.pending.id == id) {
            runtime.pending = PendingTransfer{};
            runtime.pending_id = 0;
            return;
        }
    }
}

void DcdGadget::Impl::reset_to_default() {
    teardown_all_endpoints();
    abort_all_pending();
    current_configuration_ = 0;
    control_phase_ = ControlPhase::Idle;
    control_pending_id_ = 0;
    control_status_pending_ = false;
    pending_set_address_ = false;
}

void DcdGadget::Impl::enqueue(const HardwareEvent &event) {
    queue_.push(event);
    // 溢出时也要通知：任务醒来后 poll() 会看到 overflowed 并置停止标志
    if (options_.notify_from_isr) {
        options_.notify_from_isr(options_.notify_context);
    }
}

void DcdGadget::Impl::post_setup(const std::uint8_t *setup_bytes) {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    HardwareEvent event;
    event.type = HardwareEvent::Type::Setup;
    std::memcpy(event.setup, setup_bytes, sizeof(event.setup));
    enqueue(event);
}

void DcdGadget::Impl::post_xfer_complete(std::uint8_t address, std::uint16_t actual_length,
                                         std::int32_t status) {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    HardwareEvent event;
    event.type = HardwareEvent::Type::XferComplete;
    event.address = address;
    event.length = actual_length;
    event.status = status;
    enqueue(event);
}

void DcdGadget::Impl::post_bus_reset(UsbSpeed speed) {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    HardwareEvent event;
    event.type = HardwareEvent::Type::BusReset;
    event.speed = static_cast<std::uint8_t>(speed);
    enqueue(event);
}

void DcdGadget::Impl::post_suspend() {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    HardwareEvent event;
    event.type = HardwareEvent::Type::Suspend;
    enqueue(event);
}

void DcdGadget::Impl::post_resume() {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    HardwareEvent event;
    event.type = HardwareEvent::Type::Resume;
    enqueue(event);
}

void DcdGadget::Impl::post_unplug() {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    HardwareEvent event;
    event.type = HardwareEvent::Type::Unplug;
    enqueue(event);
}

// ========== 公开接口：全部转发到 Impl ==========

DcdGadget::DcdGadget(std::shared_ptr<UsbDevice> device, DcdOps &ops, DcdGadgetOptions options) :
    impl_(std::make_unique<Impl>(std::move(device), ops, options)) {
}

DcdGadget::~DcdGadget() = default;

void DcdGadget::start(usbipdcpp::error_code &ec) {
    impl_->start(ec);
}

void DcdGadget::stop() {
    impl_->stop();
}

bool DcdGadget::is_started() const noexcept {
    return impl_->is_started();
}

bool DcdGadget::stop_requested() const noexcept {
    return impl_->stop_requested();
}

const UsbDevice &DcdGadget::device() const noexcept {
    return impl_->device();
}

bool DcdGadget::poll() {
    return impl_->poll();
}

bool DcdGadget::has_pending_work() const {
    return impl_->has_pending_work();
}

bool DcdGadget::overflowed() const noexcept {
    return impl_->overflowed();
}

void DcdGadget::post_setup(const std::uint8_t *setup_bytes) {
    impl_->post_setup(setup_bytes);
}

void DcdGadget::post_xfer_complete(std::uint8_t address, std::uint16_t actual_length,
                                   std::int32_t status) {
    impl_->post_xfer_complete(address, actual_length, status);
}

void DcdGadget::post_bus_reset(UsbSpeed speed) {
    impl_->post_bus_reset(speed);
}

void DcdGadget::post_suspend() {
    impl_->post_suspend();
}

void DcdGadget::post_resume() {
    impl_->post_resume();
}

void DcdGadget::post_unplug() {
    impl_->post_unplug();
}

} // namespace usbipdcpp::dcd
