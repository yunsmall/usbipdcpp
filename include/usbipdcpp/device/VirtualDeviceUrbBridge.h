#pragma once

// URB 传输到 设备核心的桥。
//
// USB/IP、usbredir、loopback 说的是 URB 语义；设备类说的是端点语义。这个
// 桥把 URB 翻译成 DeviceHandler 的端点操作：
// - IN NoData：把 URB 挂在桥里，等 notify_in_ready 后重试；
// - OUT 不可接收：把 URB 挂起，等 notify_out_ready；
// - 控制传输：凑齐 setup/OUT 数据后调用 DeviceHandler::control；
// - 等时：按包描述符逐包调用端点回调。
//
// DCD/raw-gadget 不经过这个桥，直接调用 DeviceHandler。

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/handler/UrbExecutor.h"
#include "usbipdcpp/device/IsoPacer.h"
#include "usbipdcpp/device/TransferScheduler.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/EndpointTransferRouter.h"
#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/utils/FixedVector.h"

namespace usbipdcpp::device {

/**
 * @brief 把 URB 请求翻译成 DeviceHandler 端点操作的桥
 *
 * 一个桥实例对应一台设备。它实现 UrbExecutor 合同，因此
 * USB/IP、usbredir、loopback 不需要改动就能驱动设备。
 */
class USBIPDCPP_DEVICE_API VirtualDeviceUrbBridge final : public UrbExecutor {
public:
    /**
     * @brief 构造桥
     * @param device 设备描述（与 DeviceHandler 共享同一份定义）
     * @param core 设备级处理器
     */
    VirtualDeviceUrbBridge(UsbDevice &device, std::shared_ptr<DeviceHandler> core);

    ~VirtualDeviceUrbBridge() override;

    /**
     * @brief 桥接的设备级处理器
     * @return 设备模型（与桥共享所有权）
     */
    [[nodiscard]] std::shared_ptr<DeviceHandler> device_handler() const noexcept {
        return core_;
    }

    /**
     * @brief 为某个端点安装专用传输算子
     *
     * 需要零拷贝、固定缓冲等特殊数据路径的端点（如 MSC 的 Bulk 端点）
     * 通过这里接入；未注册的端点仍走通用缓冲。必须在会话建立前调用。
     * @param ep 端点地址（含方向位）
     * @param op 端点算子，生命周期由调用方保证覆盖桥
     * @return 成功返回空；端点冲突时返回错误
     */
    [[nodiscard]] std::error_code register_endpoint_operator(std::uint8_t ep, TransferOperator *op);

    /**
     * @brief 安装软件节拍的唤醒驱动
     *
     * 没有硬件帧时钟的传输（USB/IP、usbredir、loopback）用软件节拍服务等时
     * 端点。PC 上默认使用内置的 std::thread 驱动；RTOS 应用需要避免
     * std::thread 时，可在会话建立（start）之前注入自己的定时器驱动，
     * 由它在到点时调用 TransferScheduler::poll。
     * @param driver 驱动实现；nullptr 表示使用内置驱动
     *
     * 驱动对象须活到 stop 返回；同一个桥先后连接不同后端时可以在两次
     * 会话之间重新安装。
     */
    void set_iso_scheduler_driver(IsoSchedulerDriver *driver);

    /**
     * @brief 处理一笔 URB
     * @param request URB 请求
     * @param transfer 传输层已分配的 transfer
     * @param ep 端点信息
     * @param ec 错误码
     */
    void receive_urb(const TransferRequest &request, TransferHandle transfer, UsbEndpoint ep,
                     usbipdcpp::error_code &ec) override;

    /**
     * @brief 取消一笔挂起的 URB
     * @param transfer_id URB id
     * @param cancel_token 取消令牌
     * @return 取消结果
     */
    CancelResult cancel_transfer(std::uint32_t transfer_id, std::uint32_t cancel_token) override;

    /**
     * @brief 建立会话
     * @param responder 完成出口
     * @param pacing 等时节拍来源
     * @param ec 错误码
     */
    void start(TransferResponder &responder, IsoPacing pacing, error_code &ec) override;

    /**
     * @brief 结束会话
     * @param ec 错误码
     */
    void stop(error_code &ec) override;

private:
    /// 一笔等待设备数据的 URB
    struct ParkedUrb {
        TransferRequest request;
        TransferHandle transfer;
        UsbEndpoint endpoint;
    };

    /// 一笔设备类返回 Deferred 的控制传输
    struct PendingControl {
        TransferRequest request;
        TransferHandle transfer;
        UsbEndpoint endpoint;
    };

    static void in_ready_cb(void *context, std::uint8_t address) noexcept;
    static void out_ready_cb(void *context, std::uint8_t address) noexcept;
    static void control_ready_cb(void *context) noexcept;

    void on_in_ready(std::uint8_t address);
    void on_out_ready(std::uint8_t address);
    void on_control_ready();

    void handle_control(const TransferRequest &request, TransferHandle transfer, const UsbEndpoint &ep,
                        usbipdcpp::error_code &ec);
    void handle_in(const TransferRequest &request, TransferHandle transfer, const UsbEndpoint &ep,
                   usbipdcpp::error_code &ec);
    void handle_out(const TransferRequest &request, TransferHandle transfer, const UsbEndpoint &ep,
                    usbipdcpp::error_code &ec);
    void handle_iso(const TransferRequest &request, TransferHandle transfer, const UsbEndpoint &ep,
                    usbipdcpp::error_code &ec);

    /**
     * @brief 在节拍器服务时刻真正处理一笔等时 URB
     * @param request URB 请求
     * @param transfer 传输句柄
     * @param ep 端点
     * @param responder 完成出口
     */
    void process_iso(const TransferRequest &request, TransferHandle transfer, const UsbEndpoint &ep,
                     TransferResponder &responder);

    /**
     * @brief 尝试把设备类提供的直接源绑定到 transfer 并立即完成
     * @param request URB 请求
     * @param transfer 传输句柄
     * @param address 端点地址
     * @param length 本次最多发送字节数
     * @return true 表示已提交；false 时 transfer 不变
     */
    bool submit_direct_in(const TransferRequest &request, TransferHandle &transfer, std::uint8_t address,
                          std::size_t length);

    /**
     * @brief 重试挂起的 IN URB，直到没有数据或没有挂起项
     * @param address 端点地址
     */
    void drain_in(std::uint8_t address);

    /**
     * @brief 重试挂起的 OUT URB
     * @param address 端点地址
     */
    void drain_out(std::uint8_t address);

    std::shared_ptr<DeviceHandler> core_;
    EndpointTransferRouter *router_ = nullptr;
    TransferResponder *responder_ = nullptr;
    TransferScheduler iso_scheduler_;
    SoftwareIsoPacer software_iso_pacer_;
    HardwareIsoPacer hardware_iso_pacer_;
    IsoPacer *iso_pacer_ = &software_iso_pacer_;
    std::recursive_mutex mutex_;
    /// 每端点挂起 IN URB 的上限：零堆构建来自 config::in_requests_per_endpoint
    static constexpr std::size_t in_parked_capacity =
            config::in_requests_per_endpoint > 0 ? config::in_requests_per_endpoint : 8;
    using InParkedQueue = std::conditional_t<config::device_runtime_no_heap,
                                             FixedVector<ParkedUrb, in_parked_capacity>,
                                             std::vector<ParkedUrb>>;
    std::array<InParkedQueue, EndpointArray<bool>::capacity> in_parked_;
    /// OUT 挂起出现在所有 URB 桥路径（USB/IP、usbredir、raw-gadget、loopback）。
    /// 这些传输适配器不在设备模型零堆契约内，因此沿用动态队列；零堆承诺只
    /// 覆盖 DCD 驱动的 DeviceHandler + 设备类
    std::array<std::vector<ParkedUrb>, EndpointArray<bool>::capacity> out_parked_;
    std::optional<PendingControl> pending_control_;

    /**
     * @brief 把一笔 URB 放入挂起队列
     * @return false 表示固定容量队列已满，调用方应以 EPIPE 完成该 URB
     */
    template<typename Queue>
    static bool try_push_parked(Queue &queue, ParkedUrb &&urb) {
        if constexpr (requires { queue.try_push_back(std::move(urb)); }) {
            return queue.try_push_back(std::move(urb));
        }
        else {
            queue.push_back(std::move(urb));
            return true;
        }
    }
};

} // namespace usbipdcpp::device
