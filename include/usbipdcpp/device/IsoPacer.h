#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/IsoPacing.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp {
class TransferResponder;
}

namespace usbipdcpp::device {

class TransferScheduler;

/**
 * @brief 等时 URB 的服务节拍
 *
 * 哪个实现生效由传输层声明：没有总线帧时钟的传输层用软件节拍按数据时长
 * 延迟应答，有真实控制器的传输层用硬件节拍立即处理。接口只覆盖等时数据面，
 * bulk/interrupt 不经过这里。
 */
class USBIPDCPP_CORE_API IsoPacer {
public:
    /// URB 处理回调：handler 在这里填充或消费数据并提交响应
    using Processor = std::function<void(TransferResponder &responder, const UsbEndpoint &ep,
                                         std::uint32_t seqnum, TransferHandle &&transfer)>;

    virtual ~IsoPacer() = default;

    /// 本实现对应的节拍来源
    [[nodiscard]] virtual IsoPacing pacing() const = 0;

    /// 会话建立/断开时启动、停止节拍资源（硬件节拍没有资源，保持空实现）
    virtual void start() {
    }

    virtual void stop() {
    }

    /**
     * @brief 提交一次等时 URB
     * @param responder 当前会话
     * @param ep 端点（取 address 和 interval）
     * @param type 传输类型
     * @param data_duration 软件节拍的数据时长；硬件节拍忽略
     * @param seqnum URB 序号
     * @param transfer 设备模型持有的数据
     * @param processor 处理回调
     */
    virtual void submit(TransferResponder &responder, const UsbEndpoint &ep, EndpointAttributes type,
                        std::chrono::microseconds data_duration, std::uint32_t seqnum,
                        TransferHandle transfer, Processor processor) = 0;

    /// handler 处理完一个 URB（软件节拍据此放行同端点下一个 URB）
    virtual void on_urb_done(std::uint8_t ep_address, std::uint32_t seqnum) {
        (void) ep_address;
        (void) seqnum;
    }

    /// 取消尚未处理的 URB；返回 true 表示同步取消成功
    virtual bool cancel(std::uint32_t seqnum) {
        (void) seqnum;
        return false;
    }
};

/**
 * @brief 硬件节拍：控制器按 SOF 给节拍，提交即处理
 *
 * 同端点的一帧只有一个 URB 在途，串行由传输层或 DCD 后端保证（`DcdBackend` 在完成
 * 事件里才提交下一帧），因此这里不需要排队和 on_urb_done 放行。
 */
class USBIPDCPP_CORE_API HardwareIsoPacer final : public IsoPacer {
public:
    [[nodiscard]] IsoPacing pacing() const override {
        return IsoPacing::Hardware;
    }

    void submit(TransferResponder &responder, const UsbEndpoint &ep, EndpointAttributes type,
                std::chrono::microseconds data_duration, std::uint32_t seqnum,
                TransferHandle transfer, Processor processor) override {
        (void) type;
        (void) data_duration;
        processor(responder, ep, seqnum, std::move(transfer));
    }
};

/// 软件节拍：把等时 URB 交给 TransferScheduler 按数据时长延迟处理
class USBIPDCPP_CORE_API SoftwareIsoPacer final : public IsoPacer {
public:
    explicit SoftwareIsoPacer(TransferScheduler &scheduler);

    [[nodiscard]] IsoPacing pacing() const override {
        return IsoPacing::Software;
    }

    void start() override;
    void stop() override;
    void submit(TransferResponder &responder, const UsbEndpoint &ep, EndpointAttributes type,
                std::chrono::microseconds data_duration, std::uint32_t seqnum,
                TransferHandle transfer, Processor processor) override;
    void on_urb_done(std::uint8_t ep_address, std::uint32_t seqnum) override;
    bool cancel(std::uint32_t seqnum) override;

private:
    TransferScheduler &scheduler_;
};

} // namespace usbipdcpp::device
