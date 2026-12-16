#include "usbipdcpp/transport/dcd/DcdBackend.h"

#include "usbipdcpp/utils/EndpointTable.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

#include <spdlog/spdlog.h>

#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/EndpointTypes.h"

namespace usbipdcpp::dcd {

namespace {

/// 硬件事件类型
struct HardwareEvent {
    enum class Type : std::uint8_t {
        Setup,
        XferComplete,
        BusReset,
        Suspend,
        Resume,
        Unplug,
    };

    Type type = Type::Setup;
    std::uint8_t setup[8]{};
    std::uint8_t address = 0;
    std::uint16_t length = 0;
    std::int32_t status = 0;
    UsbSpeed speed = UsbSpeed::Unknown;
};

/// 单生产者/单消费者硬件事件队列
class EventQueue {
public:
    explicit EventQueue(std::size_t capacity) : buffer_(std::max<std::size_t>(2, capacity)) {
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
        overflowed_.store(false, std::memory_order_relaxed);
        // 容量是 2 的幂时用位掩码代替取模：事件队列在 MCU 上每笔传输都要
        // push/pop 一次，取模是可见开销；非 2 的幂仍退回取模
        if ((buffer_.size() & (buffer_.size() - 1)) == 0) {
            index_mask_ = buffer_.size() - 1;
        }
    }

    bool push(const HardwareEvent &event) {
        const auto head = head_.load(std::memory_order_relaxed);
        const auto next = next_index(head);
        if (next == tail_.load(std::memory_order_acquire)) {
            overflowed_.store(true, std::memory_order_release);
            return false;
        }
        buffer_[head] = event;
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool pop(HardwareEvent &event) {
        const auto tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false;
        }
        event = buffer_[tail];
        tail_.store(next_index(tail), std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool empty() const {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool overflowed() const {
        return overflowed_.load(std::memory_order_acquire);
    }

    void reset() {
        tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
        overflowed_.store(false, std::memory_order_release);
    }

private:
    [[nodiscard]] std::size_t next_index(std::size_t index) const noexcept {
        return index_mask_ != 0 ? ((index + 1) & index_mask_) : ((index + 1) % buffer_.size());
    }

    std::vector<HardwareEvent> buffer_;
    /// 容量为 2 的幂时的下标掩码；0 表示需要取模
    std::size_t index_mask_ = 0;
    std::atomic<std::size_t> head_{0};
    std::atomic<std::size_t> tail_{0};
    std::atomic<bool> overflowed_{false};
};

/// 固定容量的端点缓冲：零堆构建下容量来自 DCD_ENDPOINT_BYTES，启用端点不分配
template<std::size_t Capacity>
class FixedEndpointBuffer {
public:
    void resize(std::size_t size) noexcept {
        // 调用方已按 DCD_ENDPOINT_BYTES 校验过 needed，这里再夹紧防止越界
        size_ = std::min(size, Capacity);
    }

    [[nodiscard]] std::uint8_t *data() noexcept {
        return storage_.data();
    }

    [[nodiscard]] const std::uint8_t *data() const noexcept {
        return storage_.data();
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

private:
    std::array<std::uint8_t, Capacity> storage_{};
    std::size_t size_ = 0;
};

/// 动态构建按需增长；零堆构建且配置了端点缓存预算时用固定存储
using EndpointBuffer = std::conditional_t<
        config::device_runtime_no_heap && config::dcd_endpoint_bytes != 0,
        FixedEndpointBuffer<config::dcd_endpoint_bytes>,
        std::vector<std::uint8_t>>;

/// 一个已启用端点
struct EndpointRuntime {
    UsbEndpoint endpoint;
    bool iso = false;
    bool halted = false;
    bool hw_in_flight = false;
    /// 直连 I/O：内存由设备类提供，完成前保持有效
    device::DirectIoSource direct_in{};
    device::DirectIoSink direct_out{};
    bool direct_in_active = false;
    bool direct_out_active = false;
    bool zlp_pending = false;
    std::size_t buffer_limit = 0;
    EndpointBuffer buffer;
};

enum class ControlPhase : std::uint8_t {
    Idle,
    OutData,
    InData,
};

} // namespace

class DcdBackend::Impl {
public:
    Impl(device::DeviceHandler &core, DcdOps &ops, DcdOptions options) :
        core_(core), ops_(ops), options_(std::move(options)), queue_(options_.event_queue_capacity) {
        options_.max_events_per_poll = std::max<std::size_t>(1, options_.max_events_per_poll);
    }

    ~Impl() {
        stop();
    }

    usbipdcpp::error_code start();
    void stop();
    bool poll();
    [[nodiscard]] bool has_pending_work() const;
    [[nodiscard]] bool is_started() const {
        return started_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool stop_requested() const {
        return stop_requested_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool overflowed() const {
        return queue_.overflowed();
    }

    void post_setup(const std::uint8_t *setup_bytes);
    void post_xfer_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status);
    void post_bus_reset(UsbSpeed speed);
    void post_suspend();
    void post_resume();
    void post_unplug();

private:
    static void in_ready_cb(void *context, std::uint8_t address) noexcept;
    static void out_ready_cb(void *context, std::uint8_t address) noexcept;
    static void control_ready_cb(void *context) noexcept;
    static void endpoint_enabled_cb(void *context, const device::EndpointInfo &info) noexcept;
    static void endpoint_disabled_cb(void *context, const device::EndpointInfo &info) noexcept;

    void enqueue(const HardwareEvent &event);
    void handle_event(const HardwareEvent &event);
    void handle_setup(const std::uint8_t *setup_bytes);
    void handle_ep0_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status);
    void handle_xfer_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status);

    void apply_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data);
    void send_control_data(const SetupPacket &setup, std::size_t length);
    void send_status(std::uint8_t address);
    void stall_ep0();

    void enable_endpoint(const device::EndpointInfo &info);
    void disable_endpoint(const device::EndpointInfo &info);
    void disable_all_endpoints();
    [[nodiscard]] EndpointRuntime *find_runtime(std::uint8_t address);

    void issue_in(EndpointRuntime &runtime);
    void issue_out(EndpointRuntime &runtime);
    /// 尝试直连 IN；返回 true 表示本次已由直连路径处理（成功或已置停止）
    bool try_direct_in(EndpointRuntime &runtime, std::size_t request_length);
    /// 尝试直连 OUT；返回 true 表示本次已由直连路径处理（成功或已置停止）
    bool try_direct_out(EndpointRuntime &runtime);
    /// 结束一笔直连并清状态，complete 恰好调用一次
    void finish_direct_in(EndpointRuntime &runtime, std::size_t actual, std::uint32_t status);
    void finish_direct_out(EndpointRuntime &runtime, std::size_t actual, std::uint32_t status);
    /// 中止所有在途直连；必须在关端点、断连通知之前调用
    void abort_all_direct_io();
    void sync_halted_endpoints();
    /// 处理 notify_*_ready 置位的端点（只在 USB 任务里调用）
    void drain_ready_endpoints();

    bool send_xfer(std::uint8_t address, std::uint8_t *buffer, std::uint16_t length, XferKind kind);

    device::DeviceHandler &core_;
    DcdOps &ops_;
    DcdOptions options_;
    DcdCapabilities capabilities_{};
    /// 平台是否接受直连内存；start() 时查询一次，传输路径不再每笔虚调用
    bool direct_capable_ = false;
    EventQueue queue_;

    /// 已启用端点：按地址索引、只为实际端点构造 runtime
    SparseEndpointMap<EndpointRuntime, config::max_endpoints> runtimes_;
    /// 设备类通过 notify_*_ready 置位（按端点槽位），由 USB 任务在 poll 里消费。
    /// 用位掩码而不是每端点一个原子布尔：poll 每轮只做两次 exchange，没有
    /// 就绪端点时直接返回，避免小传输路径被逐端点原子操作占满
    std::atomic<std::uint32_t> in_ready_mask_{0};
    std::atomic<std::uint32_t> out_ready_mask_{0};

    std::vector<std::uint8_t> control_buffer_;
    SetupPacket control_setup_{};
    ControlPhase control_phase_ = ControlPhase::Idle;
    bool control_status_pending_ = false;
    std::uint8_t control_status_address_ = 0;
    /// 设备类返回 Deferred 的 IN 控制请求；EP0 保持 NAK
    std::atomic_bool control_deferred_{false};
    /// 设备类在任意线程 notify_control_ready，由 USB 任务在 poll 里消费
    std::atomic_bool control_ready_pending_{false};
    bool pending_set_address_ = false;
    std::uint8_t pending_set_address_value_ = 0;
    /// 本轮端点禁用已经整组关闭过硬件（控制器不支持单端点关闭时用）
    bool bulk_close_done_ = false;
    bool overflow_reported_ = false;

    std::atomic<bool> started_{false};
    std::atomic<bool> stop_requested_{false};
};

DcdBackend::DcdBackend(device::DeviceHandler &core, DcdOps &ops, DcdOptions options) :
    impl_(std::make_unique<Impl>(core, ops, std::move(options))) {
}

DcdBackend::~DcdBackend() {
    stop();
}

bool DcdBackend::is_started() const noexcept {
    return impl_->is_started();
}

bool DcdBackend::stop_requested() const noexcept {
    return impl_->stop_requested();
}

bool DcdBackend::poll() {
    return impl_->poll();
}

bool DcdBackend::has_pending_work() const {
    return impl_->has_pending_work();
}

bool DcdBackend::overflowed() const noexcept {
    return impl_->overflowed();
}

usbipdcpp::error_code DcdBackend::start() {
    return impl_->start();
}

void DcdBackend::stop() {
    impl_->stop();
}

void DcdBackend::post_setup(const std::uint8_t *setup_bytes) {
    impl_->post_setup(setup_bytes);
}

void DcdBackend::post_xfer_complete(std::uint8_t address, std::uint16_t actual_length, std::int32_t status) {
    impl_->post_xfer_complete(address, actual_length, status);
}

void DcdBackend::post_bus_reset(UsbSpeed speed) {
    impl_->post_bus_reset(speed);
}

void DcdBackend::post_suspend() {
    impl_->post_suspend();
}

void DcdBackend::post_resume() {
    impl_->post_resume();
}

void DcdBackend::post_unplug() {
    impl_->post_unplug();
}

usbipdcpp::error_code DcdBackend::Impl::start() {
    if (started_.load(std::memory_order_acquire)) {
        return {};
    }
    // 接口没有绑定 handler 时 DeviceHandler 无效：启动直接失败，
    // 不能进入软连接后再让所有控制请求 STALL
    if (!core_.valid()) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    queue_.reset();
    control_phase_ = ControlPhase::Idle;
    control_status_pending_ = false;
    pending_set_address_ = false;
    bulk_close_done_ = false;
    stop_requested_.store(false, std::memory_order_release);
    capabilities_ = ops_.capabilities();
    direct_capable_ = ops_.supports_direct_memory();
    runtimes_.clear();
    control_buffer_.clear();
    // 控制传输的数据阶段缓冲在这里一次性预留：wLength 每次都可能不同，
    // 零堆构建不能在运行期因为 resize 重新分配。上限由 dcd_control_bytes
    // 在 handle_setup/apply_control 里强制，0 表示动态构建不设限
    if (config::dcd_control_bytes != 0) {
        control_buffer_.reserve(config::dcd_control_bytes);
    }
    control_deferred_ = false;
    control_ready_pending_.store(false, std::memory_order_release);
    in_ready_mask_.store(0, std::memory_order_relaxed);
    out_ready_mask_.store(0, std::memory_order_relaxed);

    core_.set_hooks(device::DeviceHooks{
            .context = this,
            .in_ready = in_ready_cb,
            .out_ready = out_ready_cb,
            .control_ready = control_ready_cb,
            .endpoint_enabled = endpoint_enabled_cb,
            .endpoint_disabled = endpoint_disabled_cb,
    });

    if (!ops_.init(static_cast<UsbSpeed>(core_.device().speed))) {
        return std::make_error_code(std::errc::resource_unavailable_try_again);
    }
    started_.store(true, std::memory_order_release);
    core_.notify_connection(true);
    ops_.connect(true);
    return {};
}

void DcdBackend::Impl::stop() {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    // 先让 DeviceHandler 关闭已启用端点（会触发 endpoint_disabled 关硬件），再兜底。
    // 直连必须在这之前 complete：总线复位会通知设备类断连并清理缓冲
    abort_all_direct_io();
    core_.bus_reset();
    disable_all_endpoints();
    control_deferred_ = false;
    control_ready_pending_.store(false, std::memory_order_release);
    core_.notify_connection(false);
    ops_.connect(false);
    ops_.deinit();
}

void DcdBackend::Impl::in_ready_cb(void *context, std::uint8_t address) noexcept {
    auto *self = static_cast<Impl *>(context);
    if (valid_endpoint_address(address)) {
        self->in_ready_mask_.fetch_or(std::uint32_t{1} << endpoint_slot(address),
                                      std::memory_order_release);
    }
    if (self->options_.notify_task != nullptr) {
        self->options_.notify_task(self->options_.notify_context);
    }
}

void DcdBackend::Impl::out_ready_cb(void *context, std::uint8_t address) noexcept {
    auto *self = static_cast<Impl *>(context);
    if (valid_endpoint_address(address)) {
        self->out_ready_mask_.fetch_or(std::uint32_t{1} << endpoint_slot(address),
                                       std::memory_order_release);
    }
    if (self->options_.notify_task != nullptr) {
        self->options_.notify_task(self->options_.notify_context);
    }
}

void DcdBackend::Impl::control_ready_cb(void *context) noexcept {
    auto *self = static_cast<Impl *>(context);
    self->control_ready_pending_.store(true, std::memory_order_release);
    if (self->options_.notify_task != nullptr) {
        self->options_.notify_task(self->options_.notify_context);
    }
}

void DcdBackend::Impl::endpoint_enabled_cb(void *context, const device::EndpointInfo &info) noexcept {
    static_cast<Impl *>(context)->enable_endpoint(info);
}

void DcdBackend::Impl::endpoint_disabled_cb(void *context, const device::EndpointInfo &info) noexcept {
    static_cast<Impl *>(context)->disable_endpoint(info);
}

void DcdBackend::Impl::enqueue(const HardwareEvent &event) {
    if (!queue_.push(event)) {
        stop_requested_.store(true, std::memory_order_release);
    }
    if (options_.notify_from_isr != nullptr) {
        options_.notify_from_isr(options_.notify_context);
    }
}

void DcdBackend::Impl::post_setup(const std::uint8_t *setup_bytes) {
    HardwareEvent event{};
    event.type = HardwareEvent::Type::Setup;
    std::memcpy(event.setup, setup_bytes, sizeof(event.setup));
    enqueue(event);
}

void DcdBackend::Impl::post_xfer_complete(std::uint8_t address, std::uint16_t actual_length,
                                          std::int32_t status) {
    HardwareEvent event{};
    event.type = HardwareEvent::Type::XferComplete;
    event.address = address;
    event.length = actual_length;
    event.status = status;
    enqueue(event);
}

void DcdBackend::Impl::post_bus_reset(UsbSpeed speed) {
    HardwareEvent event{};
    event.type = HardwareEvent::Type::BusReset;
    event.speed = speed;
    enqueue(event);
}

void DcdBackend::Impl::post_suspend() {
    HardwareEvent event{};
    event.type = HardwareEvent::Type::Suspend;
    enqueue(event);
}

void DcdBackend::Impl::post_resume() {
    HardwareEvent event{};
    event.type = HardwareEvent::Type::Resume;
    enqueue(event);
}

void DcdBackend::Impl::post_unplug() {
    HardwareEvent event{};
    event.type = HardwareEvent::Type::Unplug;
    enqueue(event);
}

bool DcdBackend::Impl::poll() {
    if (!started_.load(std::memory_order_acquire)) {
        return false;
    }
    if (queue_.overflowed() && !overflow_reported_) {
        overflow_reported_ = true;
        stop_requested_.store(true, std::memory_order_release);
    }

    bool worked = false;
    // 先普通读再 exchange：没有推迟的控制请求时不要每轮都做一次原子 RMW
    if (control_ready_pending_.load(std::memory_order_acquire) &&
        control_ready_pending_.exchange(false, std::memory_order_acq_rel) && control_deferred_) {
        // 设备类已经准备好 IN 数据：用同一份 setup/缓冲重新询问
        control_deferred_ = false;
        apply_control(control_setup_, {});
        worked = true;
    }
    HardwareEvent event;
    for (std::size_t i = 0; i < options_.max_events_per_poll; ++i) {
        if (!queue_.pop(event)) {
            break;
        }
        worked = true;
        handle_event(event);
    }
    drain_ready_endpoints();
    return worked;
}

bool DcdBackend::Impl::has_pending_work() const {
    if (!queue_.empty()) {
        return true;
    }
    if (control_deferred_ && control_ready_pending_.load(std::memory_order_acquire)) {
        return true;
    }
    if (in_ready_mask_.load(std::memory_order_acquire) != 0 ||
        out_ready_mask_.load(std::memory_order_acquire) != 0) {
        return true;
    }
    return false;
}

void DcdBackend::Impl::drain_ready_endpoints() {
    // 空闲路径用普通 load 判空，避免每轮 poll 两个原子 exchange
    if (in_ready_mask_.load(std::memory_order_relaxed) == 0 &&
        out_ready_mask_.load(std::memory_order_relaxed) == 0) {
        return;
    }
    const auto in_mask = in_ready_mask_.exchange(0, std::memory_order_acq_rel);
    const auto out_mask = out_ready_mask_.exchange(0, std::memory_order_acq_rel);
    if (in_mask == 0 && out_mask == 0) {
        return;
    }
    for (auto &entry: runtimes_.entries()) {
        auto &runtime = entry.value;
        const auto bit = std::uint32_t{1} << endpoint_slot(runtime.endpoint.address);
        if ((in_mask & bit) != 0) {
            issue_in(runtime);
        }
        if ((out_mask & bit) != 0) {
            issue_out(runtime);
        }
    }
}

void DcdBackend::Impl::handle_event(const HardwareEvent &event) {
    switch (event.type) {
        case HardwareEvent::Type::Setup:
            handle_setup(event.setup);
            break;
        case HardwareEvent::Type::XferComplete:
            handle_xfer_complete(event.address, event.length, event.status);
            break;
        case HardwareEvent::Type::BusReset:
            // 复位会清设备类状态，在途直连先 complete
            abort_all_direct_io();
            core_.bus_reset();
            disable_all_endpoints();
            control_phase_ = ControlPhase::Idle;
            control_status_pending_ = false;
            control_deferred_ = false;
            pending_set_address_ = false;
            break;
        case HardwareEvent::Type::Suspend:
        case HardwareEvent::Type::Resume:
            break;
        case HardwareEvent::Type::Unplug:
            abort_all_direct_io();
            core_.bus_reset();
            disable_all_endpoints();
            control_deferred_ = false;
            stop_requested_.store(true, std::memory_order_release);
            break;
    }
}

EndpointRuntime *DcdBackend::Impl::find_runtime(std::uint8_t address) {
    return runtimes_.find(address);
}

void DcdBackend::Impl::enable_endpoint(const device::EndpointInfo &info) {
    if (runtimes_.full()) {
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    if (!ops_.ep_open(info.endpoint)) {
        stop_requested_.store(true, std::memory_order_release);
        return;
    }

    EndpointRuntime runtime;
    runtime.endpoint = info.endpoint;
    runtime.iso = (info.endpoint.attributes & 0x03) == static_cast<std::uint8_t>(EndpointAttributes::Isochronous);

    std::uint32_t needed = info.endpoint.max_packet_size;
    if (!runtime.iso) {
        if (info.endpoint.is_in()) {
            needed = std::max<std::uint32_t>(needed, options_.in_request_length);
        }
        else {
            // 0 = 一包；非零按集成方给的单笔上限预挂。大帧协议（RNDIS/ECM/
            // MSC）由集成方显式调大，避免小内存平台按 64KB×端点数分配
            if (options_.max_out_request_length != 0) {
                needed = std::max<std::uint32_t>(needed, options_.max_out_request_length);
            }
        }
        if (config::dcd_endpoint_bytes != 0) {
            needed = std::min<std::uint32_t>(needed, config::dcd_endpoint_bytes);
            runtime.buffer_limit = needed;
        }
    }
    // 等时端点同样不能超过端点预算（文档：单包 MPS 超预算 = 配置错误）
    if (config::dcd_endpoint_bytes != 0) {
        needed = std::min<std::uint32_t>(needed, config::dcd_endpoint_bytes);
    }
    if (needed < info.endpoint.max_packet_size) {
        // 预算连一个包都装不下，配置错误
        ops_.ep_close(info.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    runtime.buffer.resize(needed);

    // 新的端点开始启用，下一次禁用轮次需要重新整组关闭硬件
    bulk_close_done_ = false;
    auto *added = runtimes_.emplace(info.endpoint.address);
    if (added == nullptr) {
        ops_.ep_close(info.endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    *added = std::move(runtime);
    if (added->endpoint.is_in()) {
        issue_in(*added);
    }
    else {
        issue_out(*added);
    }
}

void DcdBackend::Impl::disable_endpoint(const device::EndpointInfo &info) {
    // 先结束在途直连：关端点/断连后设备类的内存可能被清理，
    // 且 complete 必须恰好调用一次
    if (auto *runtime = find_runtime(info.endpoint.address); runtime != nullptr) {
        finish_direct_in(*runtime, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
        finish_direct_out(*runtime, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
    }
    if (capabilities_.per_endpoint_close) {
        ops_.ep_close(info.endpoint.address);
    }
    else if (!bulk_close_done_) {
        // 控制器不支持单端点关闭时只能整组关闭：DeviceHandler在配置/alt 切换时会
        // 逐个回调禁用，整组关闭只做一次，避免把同一轮里的后续端点重复关
        ops_.ep_close_all();
        bulk_close_done_ = true;
    }
    runtimes_.erase(info.endpoint.address);
}

void DcdBackend::Impl::disable_all_endpoints() {
    // 端点即将全部关闭：先让设备类收回在途直连内存
    abort_all_direct_io();
    if (capabilities_.per_endpoint_close) {
        for (auto &entry: runtimes_.entries()) {
            ops_.ep_close(entry.value.endpoint.address);
        }
    }
    else if (!runtimes_.empty()) {
        // 端点仍在本传输层手里才需要关；DeviceHandler 的禁用回调可能已经整组关过
        ops_.ep_close_all();
    }
    bulk_close_done_ = false;
    runtimes_.clear();
}

bool DcdBackend::Impl::send_xfer(std::uint8_t address, std::uint8_t *buffer, std::uint16_t length,
                                 XferKind kind) {
    return ops_.ep_xfer(DcdXfer{.address = address, .buffer = buffer, .length = length, .kind = kind});
}

bool DcdBackend::Impl::try_direct_in(EndpointRuntime &runtime, std::size_t request_length) {
    if (!direct_capable_) {
        return false;
    }
    // 传输层只调用 DeviceHandler；端点查找在 DeviceHandler 内部是下标表，O(1)
    device::DirectIoSource source{};
    if (!core_.start_direct_in(runtime.endpoint.address, request_length, source)) {
        return false;
    }
    const auto length = std::min({request_length, source.length, source.memory.size()});
    if (source.complete == nullptr || length == 0) {
        // 启动成功但内存不可用：按契约退回，设备类保持原状态并允许走 on_in
        if (source.complete != nullptr) {
            source.complete(source.context, 0, device::DIRECT_IO_NOT_CONSUMED);
        }
        return false;
    }

    runtime.direct_in = source;
    runtime.direct_in_active = true;
    // DcdXfer 的 buffer 类型非 const 是为了 OUT 复用同一结构；IN 方向后端
    // 按只读处理，设备类保证内存在 complete 前有效
    if (!send_xfer(runtime.endpoint.address, const_cast<std::uint8_t *>(source.memory.data()),
                   static_cast<std::uint16_t>(length), XferKind::Data)) {
        finish_direct_in(runtime, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
        stop_requested_.store(true, std::memory_order_release);
    }
    else {
        runtime.hw_in_flight = true;
    }
    return true;
}

bool DcdBackend::Impl::try_direct_out(EndpointRuntime &runtime) {
    if (!direct_capable_) {
        return false;
    }
    const auto requested = static_cast<std::uint16_t>(runtime.buffer.size());
    if (requested == 0) {
        return false;
    }
    device::DirectIoSink sink{};
    if (!core_.start_direct_out(runtime.endpoint.address, requested, sink)) {
        return false;
    }
    // bulk OUT 按挂上的长度收包：容量不足会让主机数据溢出/错位，必须退回
    // 普通缓冲路径由 can_receive 控制背压
    if (sink.complete == nullptr || sink.capacity != requested || sink.memory.size() < requested) {
        if (sink.complete != nullptr) {
            sink.complete(sink.context, 0, device::DIRECT_IO_NOT_CONSUMED);
        }
        return false;
    }

    runtime.direct_out = sink;
    runtime.direct_out_active = true;
    if (!send_xfer(runtime.endpoint.address, sink.memory.data(), requested, XferKind::Data)) {
        finish_direct_out(runtime, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
        stop_requested_.store(true, std::memory_order_release);
    }
    else {
        runtime.hw_in_flight = true;
    }
    return true;
}

void DcdBackend::Impl::finish_direct_in(EndpointRuntime &runtime, std::size_t actual, std::uint32_t status) {
    if (!runtime.direct_in_active) {
        return;
    }
    // 先清 active 再回调：回调里 notify_in_ready 等操作不能让同一笔再完整一次
    const auto source = runtime.direct_in;
    runtime.direct_in = {};
    runtime.direct_in_active = false;
    if (source.complete != nullptr) {
        source.complete(source.context, actual, status);
    }
}

void DcdBackend::Impl::finish_direct_out(EndpointRuntime &runtime, std::size_t actual, std::uint32_t status) {
    if (!runtime.direct_out_active) {
        return;
    }
    const auto sink = runtime.direct_out;
    runtime.direct_out = {};
    runtime.direct_out_active = false;
    if (sink.complete != nullptr) {
        sink.complete(sink.context, actual, status);
    }
}

void DcdBackend::Impl::abort_all_direct_io() {
    for (auto &entry: runtimes_.entries()) {
        finish_direct_in(entry.value, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
        finish_direct_out(entry.value, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
    }
}

void DcdBackend::Impl::issue_in(EndpointRuntime &runtime) {
    if (runtime.hw_in_flight || runtime.halted) {
        return;
    }
    if (core_.is_endpoint_halted(runtime.endpoint.address)) {
        if (!runtime.halted) {
            // 设备类主动 halt（如 BOT 无效 CBW）：让控制器真正回 STALL，
            // 只停发请求主机会看到 NAK 而不是端点 halt
            runtime.halted = true;
            ops_.ep_set_halt(runtime.endpoint.address, true);
        }
        return;
    }

    const auto address = runtime.endpoint.address;
    std::size_t request_length = runtime.iso
                                         ? runtime.endpoint.max_packet_size
                                         : std::min<std::size_t>(runtime.buffer.size(),
                                                                 std::max<std::uint32_t>(
                                                                         runtime.endpoint.max_packet_size,
                                                                         options_.in_request_length));
    if (runtime.buffer_limit != 0) {
        request_length = std::min(request_length, runtime.buffer_limit);
    }

    device::IsoFrameInfo frame{};
    std::uint32_t status = 0;
    std::size_t length = 0;

    if (runtime.iso) {
        frame.packet_index = 0;
        frame.packets_in_frame = 1;
        frame.length = static_cast<std::uint32_t>(request_length);
        const auto result = core_.read_iso_in(
                address,
                std::span<std::uint8_t>(runtime.buffer.data(), request_length), frame);
        length = result.length;
        status = result.status;
        if (status != 0) {
            // 等时包错误由主机通过描述符状态看到；当前后端没有 URB 描述符，
            // 直接把错误当作零长度帧，避免发出未定义数据
            length = 0;
        }
    }
    else {
        // 直连优先：设备类给出稳定内存时直接按它发，省掉整帧拷贝
        if (try_direct_in(runtime, request_length)) {
            return;
        }
        const auto result = core_.read_in(
                address, std::span<std::uint8_t>(runtime.buffer.data(), request_length));
        if (result.status == device::InStatus::NoData) {
            return;
        }
        if (result.status == device::InStatus::ZeroLength) {
            length = 0;
        }
        else {
            length = result.length;
            runtime.zlp_pending = result.zero_packet &&
                                  (length % runtime.endpoint.max_packet_size == 0);
        }
    }

    const auto kind = (!runtime.iso && length == 0) ? XferKind::Zlp : XferKind::Data;
    if (!send_xfer(address, runtime.buffer.data(), static_cast<std::uint16_t>(length), kind)) {
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    runtime.hw_in_flight = true;
}

void DcdBackend::Impl::issue_out(EndpointRuntime &runtime) {
    if (runtime.hw_in_flight || runtime.halted) {
        return;
    }
    if (core_.is_endpoint_halted(runtime.endpoint.address)) {
        if (!runtime.halted) {
            runtime.halted = true;
            ops_.ep_set_halt(runtime.endpoint.address, true);
        }
        return;
    }
    // 等时传输没有握手，不能靠 NAK 反压（USB 2.0 §5.6.5），缓冲区在启用
    // 端点时已按预算配足；bulk/interrupt 先试直连（设备类直接提供接收内存），
    // 不行再询问这一笔的完整长度，端点没空间就先不挂 OUT 请求（等价于
    // USB 2.0 §8.5.1 的 NAK）
    if (!runtime.iso && try_direct_out(runtime)) {
        return;
    }
    if (!runtime.iso &&
        !core_.can_receive(runtime.endpoint.address, runtime.buffer.size())) {
        return;
    }
    const auto length = runtime.iso ? runtime.endpoint.max_packet_size
                                    : static_cast<std::uint16_t>(runtime.buffer.size());
    if (!send_xfer(runtime.endpoint.address, runtime.buffer.data(), length, XferKind::Data)) {
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    runtime.hw_in_flight = true;
}

void DcdBackend::Impl::handle_xfer_complete(std::uint8_t address, std::uint16_t actual_length,
                                            std::int32_t status) {
    if ((address & 0x7F) == 0) {
        handle_ep0_complete(address, actual_length, status);
        return;
    }

    auto *runtime = find_runtime(address);
    if (runtime == nullptr) {
        return;
    }
    runtime->hw_in_flight = false;

    // 直连完成后先通知设备类（每笔恰好一次），再按原逻辑处理状态。
    // complete 回调在 USB 任务里同步执行，不会重入端点配置（设备类没有
    // 禁用端点的入口），runtime 指针保持有效，不需要重新查表
    const bool direct_in = runtime->direct_in_active;
    const bool direct_out = runtime->direct_out_active;
    if (direct_in) {
        finish_direct_in(*runtime, actual_length, static_cast<std::uint32_t>(status));
    }
    else if (direct_out) {
        finish_direct_out(*runtime, actual_length, static_cast<std::uint32_t>(status));
    }

    if (status != 0) {
        if (runtime->iso) {
            // 等时传输没有握手阶段：包错误只丢弃这一帧，不能升级成 STALL
            // 或结束会话（USB 2.0 §5.6.5）
            if (runtime->endpoint.is_in()) {
                issue_in(*runtime);
            }
            else {
                issue_out(*runtime);
            }
            return;
        }
        if (status == static_cast<std::int32_t>(UrbStatusType::StatusEPIPE)) {
            runtime->halted = true;
        }
        else {
            stop_requested_.store(true, std::memory_order_release);
        }
        return;
    }

    if (runtime->endpoint.is_in()) {
        if (runtime->zlp_pending) {
            runtime->zlp_pending = false;
            if (!send_xfer(address, nullptr, 0, XferKind::Zlp)) {
                stop_requested_.store(true, std::memory_order_release);
                return;
            }
            runtime->hw_in_flight = true;
            return;
        }
        issue_in(*runtime);
    }
    else {
        if (runtime->iso) {
            device::IsoFrameInfo frame{
                    .packet_index = 0,
                    .packets_in_frame = 1,
                    // 帧槽位长度固定为端点包长；实际收到的字节数由 data 的
                    // 长度表达（等时短包是合法的一帧）
                    .length = runtime->endpoint.max_packet_size,
            };
            core_.write_iso_out(
                    address,
                    std::span<const std::uint8_t>(runtime->buffer.data(),
                                                  std::min<std::size_t>(actual_length, runtime->buffer.size())),
                    frame);
        }
        else {
            // 直连时设备类已经直接收到数据（complete 回调里提交）；
            // 普通路径才需要把端点缓冲交给 DeviceHandler
            if (!direct_out) {
                core_.write_out(
                        address,
                        std::span<const std::uint8_t>(runtime->buffer.data(), actual_length));
            }
        }
        issue_out(*runtime);
    }
}

void DcdBackend::Impl::handle_setup(const std::uint8_t *setup_bytes) {
    if (control_phase_ != ControlPhase::Idle) {
        stall_ep0();
        return;
    }
    // 新 setup 到来意味着上一笔待决控制已经失效（主机取消/复位）
    control_deferred_ = false;

    SetupPacket::array_storage raw{};
    std::memcpy(raw.data(), setup_bytes, raw.size());
    control_setup_ = SetupPacket::parse(raw);
    control_status_pending_ = false;

    if (!control_setup_.is_in() && control_setup_.length > 0) {
        if (config::dcd_control_bytes != 0 && control_setup_.length > config::dcd_control_bytes) {
            stall_ep0();
            return;
        }
        control_buffer_.resize(control_setup_.length);
        control_phase_ = ControlPhase::OutData;
        if (!send_xfer(0x00, control_buffer_.data(), control_setup_.length, XferKind::Data)) {
            control_phase_ = ControlPhase::Idle;
            stall_ep0();
        }
        return;
    }

    apply_control(control_setup_, {});
}

void DcdBackend::Impl::handle_ep0_complete(std::uint8_t address, std::uint16_t actual_length,
                                           std::int32_t status) {
    if (control_status_pending_ && control_phase_ == ControlPhase::Idle &&
        address == control_status_address_) {
        control_status_pending_ = false;
        if (pending_set_address_) {
            pending_set_address_ = false;
            ops_.set_address(pending_set_address_value_);
        }
        return;
    }

    if (status != 0) {
        control_phase_ = ControlPhase::Idle;
        stall_ep0();
        return;
    }

    if (control_phase_ == ControlPhase::OutData && address == 0x00) {
        control_buffer_.resize(std::min<std::size_t>(actual_length, control_buffer_.size()));
        control_phase_ = ControlPhase::Idle;
        apply_control(control_setup_, control_buffer_);
        return;
    }
    if (control_phase_ == ControlPhase::InData && address == 0x80) {
        control_phase_ = ControlPhase::Idle;
        send_status(0x00);
    }
}

void DcdBackend::Impl::apply_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data) {
    if (config::dcd_control_bytes != 0 && setup.length > config::dcd_control_bytes) {
        stall_ep0();
        return;
    }

    // OUT 数据就在 control_buffer_ 里，不能再 resize（可能重新分配，让
    // out_data 悬空）；只有 IN 数据阶段才需要按 wLength 准备输出缓冲
    std::span<std::uint8_t> in_buffer;
    if (setup.is_in()) {
        control_buffer_.resize(setup.length);
        in_buffer = std::span<std::uint8_t>(control_buffer_.data(), control_buffer_.size());
    }
    const auto result = core_.control(setup, out_data, in_buffer);

    sync_halted_endpoints();

    switch (result.action) {
        case device::ControlAction::Deferred:
            // 只有 IN 数据阶段能挂起；EP0 不排任何 xfer，主机看到 NAK
            if (!setup.is_in()) {
                stall_ep0();
                return;
            }
            control_deferred_ = true;
            return;
        case device::ControlAction::Stall:
            stall_ep0();
            return;
        case device::ControlAction::DataIn: {
            const auto length = std::min<std::size_t>(result.length, control_buffer_.size());
            control_phase_ = ControlPhase::InData;
            const auto kind = length == 0 ? XferKind::Zlp : XferKind::Data;
            if (!send_xfer(0x80, length == 0 ? nullptr : control_buffer_.data(),
                           static_cast<std::uint16_t>(length), kind)) {
                control_phase_ = ControlPhase::Idle;
                stall_ep0();
            }
            return;
        }
        case device::ControlAction::Handled:
            control_phase_ = ControlPhase::Idle;
            if (setup.request == static_cast<std::uint8_t>(StandardRequest::SetAddress) &&
                setup.calc_request_type() == static_cast<std::uint8_t>(RequestType::Standard)) {
                const auto new_address = static_cast<std::uint8_t>(setup.value & 0x7F);
                if (capabilities_.address_before_status) {
                    ops_.set_address(new_address);
                    send_status(0x80);
                }
                else {
                    pending_set_address_ = true;
                    pending_set_address_value_ = new_address;
                    send_status(0x80);
                }
                return;
            }
            send_status(0x80);
            return;
    }
}

void DcdBackend::Impl::send_status(std::uint8_t address) {
    if (!send_xfer(address, nullptr, 0, XferKind::Status)) {
        control_status_pending_ = false;
        return;
    }
    control_status_pending_ = true;
    control_status_address_ = address;
}

void DcdBackend::Impl::stall_ep0() {
    control_phase_ = ControlPhase::Idle;
    control_status_pending_ = false;
    pending_set_address_ = false;
    ops_.ep_set_halt(0x00, true);
    ops_.ep_set_halt(0x80, true);
}

void DcdBackend::Impl::sync_halted_endpoints() {
    for (auto &entry: runtimes_.entries()) {
        auto &runtime = entry.value;
        if (core_.is_endpoint_halted(runtime.endpoint.address)) {
            if (!runtime.halted) {
                runtime.halted = true;
                ops_.ep_set_halt(runtime.endpoint.address, true);
            }
        }
        else if (runtime.halted) {
            runtime.halted = false;
            ops_.ep_set_halt(runtime.endpoint.address, false);
            if (runtime.endpoint.is_in()) {
                issue_in(runtime);
            }
            else {
                issue_out(runtime);
            }
        }
    }
}

} // namespace usbipdcpp::dcd
