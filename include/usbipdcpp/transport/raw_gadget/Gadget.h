#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferSource.h"
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"

/// 内核 USB_RAW_EVENT_CONTROL 里携带的控制请求（定义在 linux/usb/ch9.h）
struct usb_ctrlrequest;

namespace usbipdcpp::raw_gadget {

/// Gadget 的构造参数
struct GadgetOptions {
    /// UDC 定位（driver_name / udc_name）
    UdcOptions udc{};
    /// 配置后向 UDC 声明的取电电流；与配置描述符的 bMaxPower 保持一致
    std::uint16_t max_power_ma = 500;
};

/**
 * @brief 把虚拟设备直接呈现到本机 UDC 上（Linux raw-gadget 传输）
 *
 * 一个 Gadget 就是一台进程内的 USB 设备：start() 打开 /dev/raw-gadget、
 * INIT、RUN，内核把设备枚举到本机总线上；业务代码照常通过接口 handler
 * 推数据。没有网络、没有客户端会话，stop()/析构即拔掉设备。
 *
 * 端点地址由调用方在创建设备时决定，必须先 query_endpoints() 查 UDC 支持
 * 哪些端点（固定编号的 UDC 如 dummy_hcd 只接受自己的编号）。start() 会
 * 校验设备声明的端点，不匹配直接报错，不会偷偷改地址。
 *
 * 线程模型：
 * - start()/stop() 在同一时刻只允许一个线程调用。
 * - 每个已配置的数据端点一个 worker 线程，事件线程处理 EP0 与总线事件。
 * - 设备的 receive_urb 由内部串行化提交，与 USB/IP 的单个收包线程等价。
 *
 * 已知限制（内核 raw-gadget 接口决定）：
 * - 带数据阶段的 OUT 控制请求：数据阶段必须先 EP0_READ 取出来才能交给
 *   设备，而内核在同一调用里完成状态阶段；设备之后返回 STALL 已无法再
 *   通知主机（只记日志）。无数据阶段的 OUT 请求（如 SET_CONFIGURATION）
 *   可以正常 STALL。
 * - 不支持等时端点：raw-gadget 无法表达等时包描述符，start() 遇到 ISO
 *   端点直接报错。dummy_hcd 本身也不提供 ISO 端点。
 * - 不支持 SuperSpeed 的端点伴随描述符（内核文档列为未实现）。
 */
class USBIPDCPP_RAW_GADGET_API Gadget {
public:
    /**
     * @param device 要呈现的设备（handler 必须已设置）
     * @param options UDC 与供电参数
     */
    explicit Gadget(std::shared_ptr<UsbDevice> device, GadgetOptions options = {});
    ~Gadget();

    Gadget(const Gadget &) = delete;
    Gadget &operator=(const Gadget &) = delete;
    Gadget(Gadget &&) = delete;
    Gadget &operator=(Gadget &&) = delete;

    /**
     * @brief 打开 raw-gadget、绑定 UDC、校验端点并开始服务
     *
     * 失败时撤销已建立的状态（解绑会话、关闭 fd），不留半开状态。
     * @param ec 错误码：打开/ioctl 失败为系统错误；端点与 UDC 不匹配为
     *        std::errc::operation_not_supported（含错误日志说明是哪个端点）
     */
    void start(usbipdcpp::error_code &ec);

    /**
     * @brief 停止服务并解绑 UDC（等价拔出设备）
     *
     * 停掉所有 worker 与事件线程、解绑设备会话。可重复调用；stop 后可以
     * 再次 start。
     */
    void stop();

    [[nodiscard]] bool is_started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }

    /**
     * @brief 设备侧请求停止传输（设备被移除等）时置位
     *
     * 与回环传输一致：只置标志，由持有者轮询后调用 stop()。
     */
    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_requested_.load(std::memory_order_acquire);
    }

    /// 正在呈现的设备（只读）
    [[nodiscard]] const UsbDevice &device() const noexcept {
        return *device_;
    }

private:
    /// 设备 handler 提交完成消息用的应答接口；不对外暴露
    class Responder;

    /// 一条等待完成的传输（合成 IN 请求或 EP0 控制请求）
    struct PendingCompletion {
        std::mutex mutex;
        std::condition_variable cv;
        std::uint8_t endpoint = 0;
        bool done = false;
        bool aborted = false;
        TransferCompletion completion;
    };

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

    std::shared_ptr<PendingCompletion> register_pending(std::uint32_t id, std::uint8_t endpoint,
                                                        const EndpointRuntime *runtime);
    void remove_pending(std::uint32_t id);
    bool wait_completion(const std::shared_ptr<PendingCompletion> &pending, TransferCompletion &completion);
    void abort_pending(const std::vector<std::uint8_t> &endpoints);
    void on_completion(TransferCompletion &&completion);
    void request_stop();

    usbipdcpp::error_code submit_to_device(const TransferRequest &request, TransferSource &source,
                                           const UsbEndpoint &endpoint);
    int ep0_io(bool write, std::uint8_t *data, std::uint32_t length);
    /// EP0 与数据端点共用的 ioctl 调用；storage 首部是 usb_raw_ep_io，
    /// 其后紧跟 length 字节数据（调用方保证容量，读方向由内核填入）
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
    std::unordered_map<std::uint32_t, std::shared_ptr<PendingCompletion>> pending_;

    std::vector<std::unique_ptr<EndpointRuntime>> endpoints_;
    std::unique_ptr<Responder> responder_;
};

} // namespace usbipdcpp::raw_gadget
