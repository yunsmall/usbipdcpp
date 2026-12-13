#include "usbipdcpp/transport/raw_gadget/Gadget.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <endian.h>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <span>
#include <sys/ioctl.h>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/handler/UrbExecutor.h"
#include "usbipdcpp/core/transfer/CompletionData.h"
#include "usbipdcpp/core/transfer/OutRequestSizing.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/utils/utils.h"

// 必须在 Internal.h 之前包含：Internal.h 里的内核 ch9.h 宏会破坏
// SetupPacket 的同名静态常量
#include "../device_core/DeviceControl.h"

#include "Internal.h"

namespace usbipdcpp::raw_gadget {

namespace {

using detail::errno_code;
using detail::fill_name;
using detail::raw_gadget_device_path;
using detail::to_kernel_speed;

/// 合成 IN 请求的长度下限：一次让设备尽量多产出数据，减少 ioctl 次数。
/// 设备侧按自己的消息/流规则截断，不影响 USB 协议语义
constexpr std::uint32_t min_in_request_length = 4096;

/// OUT 请求的长度上限：完成提示超过它时按上限取整，避免为单笔请求分配
/// 不受控的内存（提示来自 MSC 数据阶段总长等，可以被主机报得很大；
/// 超过上限的部分只是多拆几笔，事件数不会回到按包拆的数量级）
constexpr std::uint32_t max_out_request_length = 64 * 1024;

void disable_cancellation() {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
}

/**
 * @brief 在阻塞 ioctl 前后切换到"可被异步取消"的状态
 *
 * raw-gadget 的 ioctl 内部 wait_for_completion_interruptible，但 glibc 的
 * ioctl 包装不是取消点，默认的延迟取消只会留下挂起标志、阻塞的 ioctl 不会
 * 返回（信号处理带 SA_RESTART，等待会被重启）。异步取消类型下信号一到达
 * 就立即 forced unwind，这是停掉永久阻塞在 EP_READ/EP_WRITE/EVENT_FETCH
 * 上的线程的唯一手段（raw-gadget 没有 dequeue 接口，EP_DISABLE 又要求
 * 没有在途请求）。
 *
 * 只在 ioctl 调用这一小段启用：调用点不持有任何锁，forced unwind 穿过
 * 线程栈时只是销毁局部对象。
 */
void begin_interruptible_ioctl() {
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, nullptr);
    pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, nullptr);
    // 取消请求可能在取消被禁用期间已经送达（挂起标志已置位）
    pthread_testcancel();
}

void end_interruptible_ioctl() {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
    pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, nullptr);
}

/// USB_RAW_IOCTL_EVENT_FETCH 的接收缓冲（控制事件携带 8 字节 setup 包）
struct EventBuffer {
    std::uint32_t type;
    std::uint32_t length;
    std::uint8_t data[256];
};

/// ioctl 缓冲首部的 usb_raw_ep_io（柔性数组成员 data[] 紧跟其后）
usb_raw_ep_io *io_header(std::vector<std::uint8_t> &storage) {
    return reinterpret_cast<usb_raw_ep_io *>(storage.data());
}

/// ioctl 缓冲里的数据区
std::uint8_t *io_data(std::vector<std::uint8_t> &storage) {
    return io_header(storage)->data;
}

} // namespace

/// Gadget 的实现全部藏在公开头之外：内核 uapi、线程、锁和状态机都不进
/// 公开头，公开头只保留 GadgetOptions 与几个生命周期方法
class Gadget::Impl {
public:
    Impl(std::shared_ptr<UsbDevice> device, GadgetOptions options);
    ~Impl();

    void start(usbipdcpp::error_code &ec);
    void stop();
    [[nodiscard]] bool is_started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_requested_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const UsbDevice &device() const noexcept {
        return *device_;
    }

private:
    /// 设备 handler 提交完成消息用的应答接口；不对外暴露
    class Responder;

    /// 一条等待完成的传输（合成 IN 请求、EP0 控制请求或 OUT 请求）。
    /// 每个端点槽位复用：worker 串行处理，同一端点同时只有一笔在途。
    struct PendingCompletion {
        std::condition_variable cv;
        std::uint32_t id = 0;
        std::uint8_t endpoint = 0;
        bool active = false;
        bool done = false;
        bool aborted = false;
        TransferCompletion completion;
    };

    /// pending 槽位数：USB 端点地址硬上限（EP0 + 15 IN + 15 OUT）

    /// 一个已启用的 UDC 数据端点及其 worker
    struct EndpointRuntime {
        UsbEndpoint endpoint;
        std::uint8_t interface_number = 0;
        int handle = -1;
        std::atomic<bool> stop{false};
        std::mutex halt_mutex;
        std::condition_variable halt_cv;
        bool halted = false;
        std::thread worker;
    };

    void event_loop();
    void handle_event(std::uint32_t type, const std::uint8_t *data, std::uint32_t length);
    void handle_control(const usb_ctrlrequest &ctrl);
    void apply_standard_endpoint_changes(const SetupPacket &setup);

    void rebuild_endpoints();
    void rebuild_interface_endpoints(std::uint8_t interface_number);
    void enable_endpoint(const UsbEndpoint &endpoint, std::uint8_t interface_number);
    void teardown_endpoints(const std::function<bool(const EndpointRuntime &)> &selected);
    void halt_endpoint(EndpointRuntime &runtime);
    void wait_while_halted(EndpointRuntime *runtime);
    void update_udc_halt(std::uint8_t address, bool halt);

    void run_in_worker(EndpointRuntime *runtime);
    void run_out_worker(EndpointRuntime *runtime);

    PendingCompletion *register_pending(std::uint32_t id, std::uint8_t endpoint,
                                        const EndpointRuntime *runtime);
    void remove_pending(PendingCompletion &pending);
    bool wait_completion(PendingCompletion &pending, TransferCompletion &completion);
    void abort_pending(const std::vector<std::uint8_t> &endpoints);
    void on_completion(TransferCompletion &&completion);
    void request_stop();

    usbipdcpp::error_code submit_to_device(const TransferRequest &request, std::span<const std::byte> payload,
                                           bool payload_preplaced,
                                           std::span<const IsoPacketDescriptor> iso_descriptors,
                                           const UsbEndpoint &endpoint, std::span<std::byte> storage);
    int ep0_io(bool write, std::uint8_t *data, std::uint32_t length);
    int ep_io(bool write, int handle, std::vector<std::uint8_t> &storage, std::uint32_t length,
              bool zero);
    int ep0_stall();

    usbipdcpp::error_code validate_endpoints(const std::vector<EndpointInfo> &udc_endpoints) const;
    void close_device();

    std::shared_ptr<UsbDevice> device_;
    GadgetOptions options_;

    int fd_ = -1;
    std::uint8_t current_configuration_ = 0;

    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::uint32_t> next_id_{1};

    std::thread event_thread_;
    /// 设备内部假设 URB 按顺序到达（同 USB/IP 单收包线程），这里串行化
    std::mutex submit_mutex_;
    /// EP0 ioctl 的复用缓冲（只有事件线程使用）
    std::vector<std::uint8_t> ep0_storage_;

    std::mutex pending_mutex_;
    /// 每个端点一个固定完成槽位；字段由 pending_mutex_ 保护，cv 常驻复用。
    /// 用 EndpointArray 按地址直接索引，不做哈希/节点分配。
    EndpointArray<PendingCompletion> pending_slots_;

    std::vector<std::unique_ptr<EndpointRuntime>> endpoints_;
    std::unique_ptr<Responder> responder_;
};

class Gadget::Impl::Responder final : public TransferResponder {
public:
    explicit Responder(Impl &owner) : owner_(owner) {
    }

    void submit(TransferCompletion &&completion) override {
        owner_.on_completion(std::move(completion));
    }

    void stop_transfer() override {
        owner_.request_stop();
    }

private:
    Impl &owner_;
};

Gadget::Impl::Impl(std::shared_ptr<UsbDevice> device, GadgetOptions options) :
    device_(std::move(device)), options_(std::move(options)) {
}

Gadget::Impl::~Impl() {
    stop();
}

void Gadget::Impl::start(usbipdcpp::error_code &ec) {
    ec.clear();
    if (started_.load(std::memory_order_acquire)) {
        return;
    }
    if (!device_ || !device_->handler) {
        ec = make_error_code(ErrorType::INVALID_ARG);
        SPDLOG_ERROR("raw-gadget: 设备或 handler 为空");
        return;
    }
    const auto kernel_speed = to_kernel_speed(static_cast<UsbSpeed>(device_->speed));
    if (!kernel_speed) {
        ec = make_error_code(ErrorType::INVALID_ARG);
        SPDLOG_ERROR("raw-gadget 不支持设备速度 {}", device_->speed);
        return;
    }

    fd_ = ::open(raw_gadget_device_path, O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
        ec = errno_code();
        SPDLOG_ERROR("打开 {} 失败：{}", raw_gadget_device_path, std::strerror(errno));
        return;
    }

    usb_raw_init init{};
    if (!fill_name(init.driver_name, options_.udc.driver_name) ||
        !fill_name(init.device_name, options_.udc.udc_name)) {
        ec = make_error_code(ErrorType::INVALID_ARG);
        SPDLOG_ERROR("UDC 名字过长：driver={} device={}", options_.udc.driver_name, options_.udc.udc_name);
        close_device();
        return;
    }
    init.speed = *kernel_speed;
    if (::ioctl(fd_, USB_RAW_IOCTL_INIT, &init) < 0) {
        ec = errno_code();
        SPDLOG_ERROR("USB_RAW_IOCTL_INIT 失败：{}", std::strerror(errno));
        close_device();
        return;
    }
    if (::ioctl(fd_, USB_RAW_IOCTL_RUN, 0) < 0) {
        ec = errno_code();
        SPDLOG_ERROR("USB_RAW_IOCTL_RUN 失败（UDC {} 不存在或被占用）：{}", options_.udc.udc_name,
                     std::strerror(errno));
        close_device();
        return;
    }

    // 端点能力只有 gadget 绑定之后（RUN 成功）才查得到，在开始服务前校验，
    // 让地址不匹配在这里明确报错，而不是枚举到一半失败
    usb_raw_eps_info eps_info{};
    const int eps_count = ::ioctl(fd_, USB_RAW_IOCTL_EPS_INFO, &eps_info);
    if (eps_count < 0) {
        ec = errno_code();
        SPDLOG_ERROR("USB_RAW_IOCTL_EPS_INFO 失败：{}", std::strerror(errno));
        close_device();
        return;
    }
    ec = validate_endpoints(endpoint_infos_from_raw(eps_info, eps_count));
    if (ec) {
        close_device();
        return;
    }

    stop_requested_.store(false, std::memory_order_release);
    stopping_.store(false, std::memory_order_release);
    current_configuration_ = 0;
    responder_ = std::make_unique<Responder>(*this);

    // 先绑会话再起事件线程：事件一到达 responder 就必须已经注册到设备上
    // raw-gadget 背后是真实 UDC，等时节拍由控制器帧时钟提供
    device_->handler->start(*responder_, IsoPacing::Hardware, ec);
    if (ec) {
        SPDLOG_ERROR("raw-gadget: 设备会话建立失败：{}", ec.message());
        responder_.reset();
        close_device();
        return;
    }

    started_.store(true, std::memory_order_release);
    event_thread_ = std::thread([this] { event_loop(); });
}

void Gadget::Impl::stop() {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    stopping_.store(true, std::memory_order_release);
    stop_requested_.store(false, std::memory_order_release);

    // 先唤醒所有等待完成消息的线程（控制请求与合成 IN 请求）
    abort_pending({});

    // 事件线程阻塞在 EVENT_FETCH 上，靠取消信号让它退出
    if (event_thread_.joinable()) {
        ::pthread_cancel(event_thread_.native_handle());
        event_thread_.join();
    }

    teardown_endpoints([](const EndpointRuntime &) { return true; });

    if (device_ && device_->handler) {
        error_code ec;
        device_->handler->stop(ec);
    }

    close_device();
    responder_.reset();
    current_configuration_ = 0;
    stopping_.store(false, std::memory_order_release);
}

void Gadget::Impl::event_loop() {
    disable_cancellation();
    while (!stopping_.load(std::memory_order_acquire)) {
        EventBuffer buffer{};
        // EVENT_FETCH 的 length 是入参：内核按 min(它, 事件长度) 复制数据，
        // 不填就一个字节的 setup 包都拿不到
        buffer.length = sizeof(buffer.data);
        begin_interruptible_ioctl();
        const int ret = ::ioctl(fd_, USB_RAW_IOCTL_EVENT_FETCH, &buffer);
        const int ioctl_error = errno;
        end_interruptible_ioctl();
        errno = ioctl_error;
        if (ret < 0) {
            if (errno == EINTR) {
                // stop() 取消事件线程；循环顶部检查 stopping_
                continue;
            }
            SPDLOG_ERROR("raw-gadget 事件获取失败：{}，传输停止", std::strerror(errno));
            stop_requested_.store(true, std::memory_order_release);
            break;
        }
        handle_event(buffer.type, buffer.data, buffer.length);
    }
}

void Gadget::Impl::handle_event(std::uint32_t type, const std::uint8_t *data, std::uint32_t length) {
    switch (type) {
        case USB_RAW_EVENT_CONNECT:
            SPDLOG_DEBUG("raw-gadget: 设备已绑定到 UDC {}", options_.udc.udc_name);
            break;
        case USB_RAW_EVENT_CONTROL: {
            if (length < sizeof(usb_ctrlrequest)) {
                SPDLOG_WARN("控制事件长度异常：{}", length);
                ep0_stall();
                break;
            }
            usb_ctrlrequest ctrl{};
            std::memcpy(&ctrl, data, sizeof(ctrl));
            handle_control(ctrl);
            break;
        }
        case USB_RAW_EVENT_RESET:
            // 总线复位后设备回到 Default 状态，所有数据端点失效，等主机重新
            // SET_CONFIGURATION；设备 handler 的配置状态与 USB/IP 重连一致
            // 不在此复位（再次 SET_CONFIGURATION 会重置 alt/halt）
            SPDLOG_INFO("raw-gadget: USB 总线复位");
            teardown_endpoints([](const EndpointRuntime &) { return true; });
            current_configuration_ = 0;
            break;
        case USB_RAW_EVENT_DISCONNECT:
            SPDLOG_INFO("raw-gadget: 主机断开");
            teardown_endpoints([](const EndpointRuntime &) { return true; });
            current_configuration_ = 0;
            break;
        case USB_RAW_EVENT_SUSPEND:
        case USB_RAW_EVENT_RESUME:
            break;
        default:
            SPDLOG_DEBUG("raw-gadget: 未知事件 {}", type);
            break;
    }
}

void Gadget::Impl::handle_control(const usb_ctrlrequest &ctrl) {
    SetupPacket::array_storage raw_setup{};
    std::memcpy(raw_setup.data(), &ctrl, sizeof(ctrl));
    const SetupPacket setup = SetupPacket::parse(raw_setup);
    const auto stage = device_core::control_stage(setup);

    std::vector<std::uint8_t> out_data;
    if (stage == device_core::ControlStage::OutData) {
        // OUT 数据阶段：数据在 UDC 里，必须先取出来才能交给设备。EP0_READ 在
        // 取完数据时一并完成状态阶段，所以这笔请求如果设备随后判定 STALL，
        // 已经无法再通知主机（raw-gadget 的接口限制，见类注释）
        out_data.resize(setup.length);
        const int got = ep0_io(false, out_data.data(), setup.length);
        if (got < 0) {
            if (got != -EINTR) {
                SPDLOG_ERROR("EP0 OUT 数据阶段读取失败：{}", std::strerror(-got));
            }
            return;
        }
        out_data.resize(static_cast<std::size_t>(got));
    }

    const std::uint32_t id = next_id_.fetch_add(1, std::memory_order_relaxed);
    auto pending = register_pending(id, setup.calc_ep0_address(), nullptr);
    if (!pending) {
        return; // 正在停止
    }

    TransferRequest request{};
    request.id = id;
    request.endpoint = setup.calc_ep0_address();
    // IN 的缓冲长度是主机 wLength，OUT 是实际取到的数据长度
    request.transfer_buffer_length = stage == device_core::ControlStage::InData
                                             ? static_cast<std::uint32_t>(setup.length)
                                             : static_cast<std::uint32_t>(out_data.size());
    request.setup = setup;

    const UsbEndpoint &ep = request.endpoint == 0x80 ? device_->ep0_in : device_->ep0_out;
    const auto payload = std::span<const std::byte>(
            reinterpret_cast<const std::byte *>(out_data.data()), out_data.size());
    const auto submit_ec = submit_to_device(request, payload, false, {}, ep, {});
    if (submit_ec) {
        remove_pending(*pending);
        SPDLOG_ERROR("控制请求 0x{:02x} 处理失败：{}", setup.request, submit_ec.message());
        ep0_stall();
        return;
    }

    TransferCompletion completion;
    if (!wait_completion(*pending, completion)) {
        return; // stop() 打断
    }

    if (completion.status != 0) {
        if (stage != device_core::ControlStage::OutData) {
            ep0_stall();
        }
        else {
            // 数据与状态阶段已经由上面的 EP0_READ 完成，只能记日志
            SPDLOG_WARN("OUT 数据阶段的控制请求 0x{:02x} 被设备拒绝（{}），"
                        "但状态阶段已由 UDC 完成，无法再回 STALL",
                        setup.request, static_cast<std::int32_t>(completion.status));
        }
        return;
    }

    if (stage == device_core::ControlStage::InData) {
        data_type data;
        error_code read_ec;
        read_completion_data(completion, data, read_ec);
        if (read_ec) {
            SPDLOG_ERROR("读取控制完成数据失败：{}", read_ec.message());
            ep0_stall();
            return;
        }
        if (data.size() > setup.length) {
            data.resize(setup.length);
        }
        if (ep0_io(true, data.data(), static_cast<std::uint32_t>(data.size())) < 0) {
            SPDLOG_DEBUG("EP0 IN 数据阶段写回失败");
            return;
        }
    }
    else if (stage == device_core::ControlStage::NoData) {
        // 无数据阶段的 OUT（SET_CONFIGURATION/SET_INTERFACE 等）：必须在
        // 完成状态阶段之前让新配置在 UDC 上生效。USB 2.0 §9.4.7 要求设备
        // 在状态阶段返回时配置已应用；否则主机紧接着提交的数据请求会落到
        // 尚未启用的端点上，dummy_hcd 回 -EPROTO（libusb 报 EIO）
        apply_standard_endpoint_changes(setup);
        // 用零长度 EP0_READ 完成状态阶段
        if (ep0_io(false, nullptr, 0) < 0) {
            SPDLOG_DEBUG("EP0 状态阶段完成失败");
        }
        return;
    }
    // OUT 带数据：状态阶段已随 EP0_READ 完成

    apply_standard_endpoint_changes(setup);
}

void Gadget::Impl::apply_standard_endpoint_changes(const SetupPacket &setup) {
    const auto change = device_core::classify_endpoint_change(setup);
    switch (change.kind) {
        case device_core::EndpointChange::Kind::None:
            return;
        case device_core::EndpointChange::Kind::SetConfiguration:
            // 设备侧已经把接口 alt/halt 复位到默认值，这里只同步 UDC 端点
            current_configuration_ = change.configuration;
            rebuild_endpoints();
            if (current_configuration_ != 0) {
                if (::ioctl(fd_, USB_RAW_IOCTL_CONFIGURE, 0) < 0) {
                    SPDLOG_DEBUG("USB_RAW_IOCTL_CONFIGURE 失败：{}", std::strerror(errno));
                }
                if (::ioctl(fd_, USB_RAW_IOCTL_VBUS_DRAW, options_.max_power_ma / 2) < 0) {
                    SPDLOG_DEBUG("USB_RAW_IOCTL_VBUS_DRAW 失败：{}", std::strerror(errno));
                }
            }
            return;
        case device_core::EndpointChange::Kind::SetInterface:
            rebuild_interface_endpoints(change.interface_number);
            return;
        case device_core::EndpointChange::Kind::SetEndpointHalt:
            update_udc_halt(change.endpoint_address, change.halt);
            return;
    }
}

void Gadget::Impl::rebuild_endpoints() {
    teardown_endpoints([](const EndpointRuntime &) { return true; });
    if (current_configuration_ == 0) {
        return;
    }
    for (const auto &binding: device_core::collect_active_endpoints(*device_)) {
        enable_endpoint(binding.endpoint, binding.interface_number);
    }
}

void Gadget::Impl::rebuild_interface_endpoints(std::uint8_t interface_number) {
    teardown_endpoints([interface_number](const EndpointRuntime &runtime) {
        return runtime.interface_number == interface_number;
    });
    if (current_configuration_ == 0) {
        return;
    }
    for (const auto &binding: device_core::collect_interface_endpoints(*device_, interface_number)) {
        enable_endpoint(binding.endpoint, interface_number);
    }
}

void Gadget::Impl::enable_endpoint(const UsbEndpoint &endpoint, std::uint8_t interface_number) {
    if (endpoint.max_packet_size == 0) {
        SPDLOG_ERROR("端点 0x{:02x} 的 wMaxPacketSize 为 0，UDC 无法启用", endpoint.address);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }

    usb_endpoint_descriptor desc{};
    desc.bLength = USB_DT_ENDPOINT_SIZE;
    desc.bDescriptorType = USB_DT_ENDPOINT;
    desc.bEndpointAddress = endpoint.address;
    desc.bmAttributes = endpoint.attributes;
    desc.wMaxPacketSize = htole(endpoint.max_packet_size);
    desc.bInterval = endpoint.interval;

    const int handle = ::ioctl(fd_, USB_RAW_IOCTL_EP_ENABLE, &desc);
    if (handle < 0) {
        SPDLOG_ERROR("启用端点 0x{:02x}（类型 {}，{} 字节）失败：{}", endpoint.address,
                     endpoint.attributes & 0x03, endpoint.max_packet_size, std::strerror(errno));
        stop_requested_.store(true, std::memory_order_release);
        return;
    }

    auto runtime = std::make_unique<EndpointRuntime>();
    runtime->endpoint = endpoint;
    runtime->interface_number = interface_number;
    runtime->handle = handle;
    auto *raw = runtime.get();
    if (endpoint.is_in()) {
        runtime->worker = std::thread([this, raw] { run_in_worker(raw); });
    }
    else {
        runtime->worker = std::thread([this, raw] { run_out_worker(raw); });
    }
    endpoints_.push_back(std::move(runtime));
    SPDLOG_DEBUG("raw-gadget: 启用端点 0x{:02x}（handle {}）", endpoint.address, handle);
}

void Gadget::Impl::teardown_endpoints(const std::function<bool(const EndpointRuntime &)> &selected) {
    std::vector<std::uint8_t> addresses;
    {
        std::lock_guard lock(pending_mutex_);
        for (auto &runtime: endpoints_) {
            if (selected(*runtime)) {
                runtime->stop.store(true, std::memory_order_release);
                addresses.push_back(runtime->endpoint.address);
            }
        }
    }
    // 与 register_pending 共用 pending_mutex_：要么 worker 先登记（这里能扫到），
    // 要么它看到 stop 标志后拒绝登记，不存在漏唤醒
    abort_pending(addresses);

    for (auto &runtime: endpoints_) {
        if (!selected(*runtime)) {
            continue;
        }
        runtime->halt_cv.notify_all();
        if (runtime->worker.joinable()) {
            // worker 阻塞在 EP_READ/EP_WRITE 上时只能靠取消信号让 ioctl 返回
            ::pthread_cancel(runtime->worker.native_handle());
            runtime->worker.join();
        }
        if (runtime->handle >= 0 && fd_ >= 0) {
            if (::ioctl(fd_, USB_RAW_IOCTL_EP_DISABLE, runtime->handle) < 0) {
                SPDLOG_DEBUG("禁用端点 0x{:02x} 失败：{}", runtime->endpoint.address, std::strerror(errno));
            }
        }
        runtime->handle = -1;
    }
    std::erase_if(endpoints_, [&selected](const std::unique_ptr<EndpointRuntime> &runtime) {
        return selected(*runtime);
    });
}

void Gadget::Impl::halt_endpoint(EndpointRuntime &runtime) {
    if (::ioctl(fd_, USB_RAW_IOCTL_EP_SET_HALT, runtime.handle) < 0 && errno != EAGAIN) {
        SPDLOG_DEBUG("端点 0x{:02x} SET_HALT 失败：{}", runtime.endpoint.address, std::strerror(errno));
    }
    {
        std::lock_guard lock(runtime.halt_mutex);
        runtime.halted = true;
    }
}

void Gadget::Impl::wait_while_halted(EndpointRuntime *runtime) {
    std::unique_lock lock(runtime->halt_mutex);
    runtime->halt_cv.wait(lock, [&] {
        return !runtime->halted || runtime->stop.load(std::memory_order_acquire) ||
               stopping_.load(std::memory_order_acquire);
    });
}

void Gadget::Impl::update_udc_halt(std::uint8_t address, bool halt) {
    const auto it = std::find_if(endpoints_.begin(), endpoints_.end(),
                                 [address](const std::unique_ptr<EndpointRuntime> &runtime) {
                                     return runtime->endpoint.address == address;
                                 });
    if (it == endpoints_.end()) {
        return;
    }
    auto &runtime = **it;
    if (halt) {
        halt_endpoint(runtime);
    }
    else {
        {
            std::lock_guard lock(runtime.halt_mutex);
            runtime.halted = false;
        }
        runtime.halt_cv.notify_all();
        if (::ioctl(fd_, USB_RAW_IOCTL_EP_CLEAR_HALT, runtime.handle) < 0) {
            SPDLOG_DEBUG("端点 0x{:02x} CLEAR_HALT 失败：{}", address, std::strerror(errno));
        }
    }
}

void Gadget::Impl::run_in_worker(EndpointRuntime *runtime) {
    disable_cancellation();
    const UsbEndpoint endpoint = runtime->endpoint;
    const auto request_length =
            std::max<std::uint32_t>(endpoint.max_packet_size, options_.in_request_length);
    // 数据区提前分配并作为 payload 存储交给模型：IN 数据直接写进 ioctl
    // 缓冲，EP_WRITE 时不再从中转缓冲拷贝
    std::vector<std::uint8_t> io_storage(sizeof(usb_raw_ep_io) + request_length);
    std::uint8_t *buffer = io_data(io_storage);

    while (!runtime->stop.load(std::memory_order_acquire) &&
           !stopping_.load(std::memory_order_acquire)) {
        // 设备侧把端点判定为 STALL 后挂起，等主机 CLEAR_FEATURE(HALT)
        wait_while_halted(runtime);
        if (runtime->stop.load(std::memory_order_acquire) ||
            stopping_.load(std::memory_order_acquire)) {
            break;
        }

        // 合成一个主机 IN 请求：raw-gadget 只在设备主动 EP_WRITE 时才有数据
        // 上的动作，没有“主机提交 IN URB”的事件。设备没数据时请求会挂在
        // 通道里，总线上表现为 NAK，与真实主机不停重提交 IN 等价
        const auto id = next_id_.fetch_add(1, std::memory_order_relaxed);
        auto pending = register_pending(id, endpoint.address, runtime);
        if (!pending) {
            break;
        }

        TransferRequest request{};
        request.id = id;
        request.endpoint = endpoint.address;
        request.transfer_buffer_length = request_length;
        const auto storage = std::span<std::byte>(
                reinterpret_cast<std::byte *>(buffer), request_length);
        const auto submit_ec = submit_to_device(request, {}, false, {}, endpoint, storage);
        if (submit_ec) {
            remove_pending(*pending);
            SPDLOG_ERROR("IN 端点 0x{:02x} 提交失败：{}", endpoint.address, submit_ec.message());
            break;
        }

        TransferCompletion completion;
        if (!wait_completion(*pending, completion)) {
            if (runtime->stop.load(std::memory_order_acquire) ||
                stopping_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        const auto status = static_cast<std::int32_t>(completion.status);
        if (status != 0) {
            if (status == static_cast<std::int32_t>(UrbStatusType::StatusEPIPE)) {
                halt_endpoint(*runtime);
                continue;
            }
            SPDLOG_DEBUG("IN 端点 0x{:02x} 完成状态 {}", endpoint.address, status);
            continue;
        }

        // operator 接受了 ioctl 缓冲时（transfer_buffer 指向数据区）直接
        // EP_WRITE；否则把数据拷进 ioctl 缓冲再发
        data_type data;
        std::span<const std::byte> payload;
        bool in_io_buffer = false;
        if (completion.transfer) {
            auto *op = completion.transfer.get_operator();
            const auto transfer_data = op ? op->transfer_buffer(completion.transfer.get()) : std::span<std::byte>{};
            const auto *io_start = reinterpret_cast<const std::byte *>(io_data(io_storage));
            if (!transfer_data.empty() && transfer_data.data() == io_start) {
                const auto length = std::min<std::size_t>(
                        std::min<std::size_t>(completion.actual_length, transfer_data.size()), 0xFFFF);
                payload = std::span<const std::byte>(io_start, length);
                in_io_buffer = true;
            }
        }
        if (!in_io_buffer) {
            error_code read_ec;
            read_completion_data(completion, data, read_ec);
            if (read_ec) {
                SPDLOG_ERROR("读取 IN 完成数据失败：{}", read_ec.message());
                break;
            }
            payload = std::span<const std::byte>(
                    reinterpret_cast<const std::byte *>(data.data()), data.size());
            if (payload.size() > 0xFFFF) {
                payload = payload.first(0xFFFF);
            }
        }
        const bool zero = completion.zero_packet &&
                          device_core::needs_zero_length_packet(payload.size(), endpoint.max_packet_size);
        if (!in_io_buffer) {
            io_storage.resize(sizeof(usb_raw_ep_io) + payload.size());
            if (!payload.empty()) {
                std::memcpy(io_data(io_storage), payload.data(), payload.size());
            }
            buffer = io_data(io_storage);
        }
        const int sent = ep_io(true, runtime->handle, io_storage,
                               static_cast<std::uint32_t>(payload.size()), zero);
        if (sent < 0) {
            if (sent == -EINTR || sent == -ESHUTDOWN) {
                break;
            }
            SPDLOG_ERROR("IN 端点 0x{:02x} 写出失败：{}", endpoint.address, std::strerror(-sent));
            break;
        }
    }
}

void Gadget::Impl::run_out_worker(EndpointRuntime *runtime) {
    disable_cancellation();
    const UsbEndpoint endpoint = runtime->endpoint;
    const auto mps = static_cast<std::uint32_t>(endpoint.max_packet_size);
    // OUT 请求长度必须是一包的整数倍。gadget 侧看不到主机 URB 的边界，UDC 只在
    // 请求被填满或收到短包/ZLP 时完成它：主机发一个整包（恰好 maxpacket，
    // usb-storage 又不设 URB_ZERO_PACKET）时，比它大的请求永远等不到完成，
    // 表现为主机发了数据、设备再也收不到、主机等 CSW 超时复位。默认一包时，
    // 任意长度的主机传输都由若干整包请求加最后一包短包完成。设备模型知道
    // 后续数据量时（MSC 数据阶段、ECM 整帧、RNDIS 整条消息）会在完成里带
    // 提示，按提示一次收完可以避免按包拆分带来的完成事件放大
    std::uint32_t buffer_length = mps;
    // 内核把 EP_READ 的数据直接写进 storage 的数据区，交给设备侧时不再拷贝
    std::vector<std::uint8_t> io_storage(sizeof(usb_raw_ep_io) + buffer_length);
    std::uint8_t *buffer = io_data(io_storage);

    while (!runtime->stop.load(std::memory_order_acquire) &&
           !stopping_.load(std::memory_order_acquire)) {
        const int got = ep_io(false, runtime->handle, io_storage, buffer_length, false);
        if (got < 0) {
            if (got == -EINTR || got == -ESHUTDOWN) {
                break;
            }
            SPDLOG_ERROR("OUT 端点 0x{:02x} 读取失败：{}", endpoint.address, std::strerror(-got));
            break;
        }

        const auto id = next_id_.fetch_add(1, std::memory_order_relaxed);
        auto pending = register_pending(id, endpoint.address, runtime);
        if (!pending) {
            break;
        }
        TransferRequest request{};
        request.id = id;
        request.endpoint = endpoint.address;
        request.transfer_buffer_length = static_cast<std::uint32_t>(got);
        // 数据已经在 ioctl 缓冲里：作为建议存储交给 operator，接受时直接
        // 借用，不再拷进 transfer
        const auto storage = got > 0
                                     ? std::span<std::byte>(
                                               reinterpret_cast<std::byte *>(buffer), static_cast<std::size_t>(got))
                                     : std::span<std::byte>{};
        const auto payload = std::span<const std::byte>(
                reinterpret_cast<const std::byte *>(buffer), static_cast<std::size_t>(got));
        const auto submit_ec = submit_to_device(request, payload, true, {}, endpoint, storage);
        if (submit_ec) {
            remove_pending(*pending);
            SPDLOG_ERROR("OUT 端点 0x{:02x} 处理失败：{}", endpoint.address, submit_ec.message());
            break;
        }

        // 等设备模型处理完这一笔再读下一包：主机的数据在 ep_io 返回时已被
        // UDC ACK，这里等的是设备侧处理（ECM/RNDIS 挂起模式要到 take_frame()
        // 才应答，等待同时给主机侧背压）。完成里带下一笔请求长度提示
        TransferCompletion completion;
        if (!wait_completion(*pending, completion)) {
            if (runtime->stop.load(std::memory_order_acquire) ||
                stopping_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        const auto next_length =
                out_request_length_or_packet(completion.next_out_transfer_length, mps,
                                             options_.max_out_request_length);
        if (next_length != buffer_length) {
            buffer_length = next_length;
            io_storage.resize(sizeof(usb_raw_ep_io) + buffer_length);
            buffer = io_data(io_storage);
        }
    }
}

Gadget::Impl::PendingCompletion *Gadget::Impl::register_pending(std::uint32_t id,
                                                                std::uint8_t endpoint,
                                                                const EndpointRuntime *runtime) {
    std::lock_guard lock(pending_mutex_);
    if (stopping_.load(std::memory_order_acquire) ||
        (runtime && runtime->stop.load(std::memory_order_acquire))) {
        return nullptr;
    }
    auto *slot = pending_slots_.at(endpoint);
    if (slot == nullptr) {
        SPDLOG_ERROR("raw-gadget: 非法端点地址 0x{:02x}", endpoint);
        return nullptr;
    }
    auto &pending = *slot;
    if (pending.active) {
        // 每个端点同时只允许一笔在途；出现重叠说明 worker 状态机写错了
        SPDLOG_ERROR("raw-gadget: 端点 0x{:02x} 已有在途请求", endpoint);
        return nullptr;
    }
    pending.id = id;
    pending.endpoint = endpoint;
    pending.done = false;
    pending.aborted = false;
    pending.active = true;
    return &pending;
}

void Gadget::Impl::remove_pending(PendingCompletion &pending) {
    std::lock_guard lock(pending_mutex_);
    pending.active = false;
}

bool Gadget::Impl::wait_completion(PendingCompletion &pending, TransferCompletion &completion) {
    std::unique_lock lock(pending_mutex_);
    pending.cv.wait(lock, [&pending] { return pending.done || pending.aborted; });
    pending.active = false;
    if (!pending.done) {
        return false;
    }
    completion = std::move(pending.completion);
    return true;
}

void Gadget::Impl::abort_pending(const std::vector<std::uint8_t> &endpoints) {
    std::vector<std::uint32_t> ids;
    {
        std::lock_guard lock(pending_mutex_);
        for (auto &pending: pending_slots_.slots()) {
            if (!pending.active) {
                continue;
            }
            const bool match = endpoints.empty() ||
                               std::find(endpoints.begin(), endpoints.end(), pending.endpoint) !=
                                       endpoints.end();
            if (!match) {
                continue;
            }
            ids.push_back(pending.id);
            pending.aborted = true;
            pending.active = false;
            pending.cv.notify_all();
        }
    }
    // 让设备侧把还挂在通道里的合成 IN 请求撤掉（同步取消，不会再产生完成）。
    // 必须在释放 pending_mutex_ 后调用：取消可能同步回到 on_completion。
    if (!ids.empty() && device_ && device_->handler) {
        for (auto id: ids) {
            device_->handler->cancel_transfer(id, 0);
        }
    }
}

void Gadget::Impl::on_completion(TransferCompletion &&completion) {
    std::lock_guard lock(pending_mutex_);
    for (auto &pending: pending_slots_.slots()) {
        if (!pending.active || pending.id != completion.id) {
            continue;
        }
        pending.completion = std::move(completion);
        pending.done = true;
        pending.active = false;
        pending.cv.notify_one();
        return;
    }
    // OUT 端点没有等待者：数据阶段主机已经 ACK，状态无法再回报；
    // 控制/IN 的完成在等待方取消后到达也走这里
    if (completion.status != 0) {
        SPDLOG_TRACE("丢弃无人等待的完成 id={} status={}", completion.id,
                     static_cast<std::int32_t>(completion.status));
    }
}

void Gadget::Impl::request_stop() {
    stop_requested_.store(true, std::memory_order_release);
}

usbipdcpp::error_code Gadget::Impl::submit_to_device(const TransferRequest &request,
                                                     std::span<const std::byte> payload,
                                                     bool payload_preplaced,
                                                     std::span<const IsoPacketDescriptor> iso_descriptors,
                                                     const UsbEndpoint &endpoint,
                                                     std::span<std::byte> storage) {
    // 设备 handler 假设 URB 按顺序到达（与 USB/IP 的单个收包线程一致），
    // 多个端点 worker 与事件线程并发提交必须串行化
    std::lock_guard lock(submit_mutex_);
    error_code ec;
    device_->handler->submit_urb(request, endpoint, storage, payload, payload_preplaced,
                                 iso_descriptors, ec);
    return ec;
}

int Gadget::Impl::ep0_io(bool write, std::uint8_t *data, std::uint32_t length) {
    ep0_storage_.resize(sizeof(usb_raw_ep_io) + length);
    auto *io = io_header(ep0_storage_);
    io->ep = 0;
    io->flags = 0;
    io->length = length;
    if (write && length != 0) {
        std::memcpy(io->data, data, length);
    }

    begin_interruptible_ioctl();
    int ret = ::ioctl(fd_, write ? USB_RAW_IOCTL_EP0_WRITE : USB_RAW_IOCTL_EP0_READ, io);
    const int ioctl_error = errno;
    end_interruptible_ioctl();
    errno = ioctl_error;
    if (ret < 0) {
        return -errno;
    }
    if (!write && ret > 0) {
        std::memcpy(data, io->data, std::min<std::size_t>(static_cast<std::size_t>(ret), length));
    }
    return ret;
}

int Gadget::Impl::ep_io(bool write, int handle, std::vector<std::uint8_t> &storage, std::uint32_t length,
                  bool zero) {
    auto *io = io_header(storage);
    io->ep = static_cast<std::uint16_t>(handle);
    io->flags = zero ? USB_RAW_IO_FLAGS_ZERO : 0;
    io->length = length;

    begin_interruptible_ioctl();
    int ret = ::ioctl(fd_, write ? USB_RAW_IOCTL_EP_WRITE : USB_RAW_IOCTL_EP_READ, io);
    const int ioctl_error = errno;
    end_interruptible_ioctl();
    errno = ioctl_error;
    if (ret < 0) {
        return -errno;
    }
    return ret;
}

int Gadget::Impl::ep0_stall() {
    if (fd_ < 0) {
        return -EBADF;
    }
    if (::ioctl(fd_, USB_RAW_IOCTL_EP0_STALL, 0) < 0) {
        // 已经提交过请求或没有待处理请求时内核回 EBUSY，不视为致命
        const int error = errno;
        SPDLOG_DEBUG("EP0 STALL 失败：{}", std::strerror(error));
        return -error;
    }
    return 0;
}

usbipdcpp::error_code Gadget::Impl::validate_endpoints(const std::vector<EndpointInfo> &udc_endpoints) const {
    const auto needs = device_core::collect_required_endpoints(*device_);

    std::vector<bool> used(udc_endpoints.size(), false);
    for (const auto &need: needs) {
        const auto type = static_cast<EndpointAttributes>(need.attributes & 0x03);
        const bool in = (need.address & 0x80) != 0;
        if (type == EndpointAttributes::Isochronous) {
            SPDLOG_ERROR("raw-gadget 不支持等时端点 0x{:02x}（内核无法表达等时包描述符）",
                         need.address);
            return std::make_error_code(std::errc::operation_not_supported);
        }
        if (need.max_packet_size == 0) {
            SPDLOG_ERROR("端点 0x{:02x} 的 wMaxPacketSize 为 0", need.address);
            return make_error_code(ErrorType::INVALID_ARG);
        }

        int matched = -1;
        for (std::size_t i = 0; i < udc_endpoints.size(); ++i) {
            const auto &udc_endpoint = udc_endpoints[i];
            if (used[i] || !udc_endpoint.supports(type, in, need.max_packet_size)) {
                continue;
            }
            if (!udc_endpoint.address_is_assignable &&
                udc_endpoint.number == (need.address & 0x7F)) {
                // 固定编号的端点优先精确匹配；EP_ENABLE 也是先按编号找
                matched = static_cast<int>(i);
                break;
            }
            if (matched < 0) {
                matched = static_cast<int>(i);
            }
        }
        if (matched < 0) {
            SPDLOG_ERROR("UDC {} 上没有能承载端点 0x{:02x}（类型 {}，{}，{} 字节）的端点；"
                         "请先 query_endpoints() 查 UDC 支持哪些端点再创建设备",
                         options_.udc.udc_name, need.address, static_cast<int>(type),
                         in ? "IN" : "OUT", need.max_packet_size);
            return std::make_error_code(std::errc::operation_not_supported);
        }
        used[static_cast<std::size_t>(matched)] = true;
    }
    return {};
}

void Gadget::Impl::close_device() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

// ========== 公开接口：全部转发到 Impl ==========

Gadget::Gadget(std::shared_ptr<UsbDevice> device, GadgetOptions options) :
    impl_(std::make_unique<Impl>(std::move(device), std::move(options))) {
}

Gadget::~Gadget() = default;

void Gadget::start(usbipdcpp::error_code &ec) {
    impl_->start(ec);
}

void Gadget::stop() {
    impl_->stop();
}

bool Gadget::is_started() const noexcept {
    return impl_->is_started();
}

bool Gadget::stop_requested() const noexcept {
    return impl_->stop_requested();
}

const UsbDevice &Gadget::device() const noexcept {
    return impl_->device();
}

} // namespace usbipdcpp::raw_gadget
