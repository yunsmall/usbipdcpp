#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/IsoPacing.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/type.h"


namespace usbipdcpp {
struct UsbEndpoint;
struct SetupPacket;

class TransferResponder;

/**
 * @brief URB 执行器：主机侧传输与设备实现之间的唯一数据面合同。
 *
 * 上层 USB/IP、usbredir、loopback 通过本接口提交 URB、取消传输、建立/结束
 * 会话。raw-gadget 原生是 gadget 侧 EP_READ/EP_WRITE，没有 URB；它把每笔
 * 传输包装成内部 TransferRequest 后同样从这里进入。接口只认识 URB 和
 * TransferOperator：
 * - libusb 实现把 URB 变成对真实设备的 libusb 传输；
 * - 虚拟设备实现把 URB 拆成 DeviceHandler 的端点回调。
 * DCD 直接调用 DeviceHandler，不经过本接口。
 *
 * 数据读写通过 TransferOperator 完成，由 transfer_operator() 获取。
 * 默认使用 GenericTransferOperator，子类可替换。
 */
class USBIPDCPP_CORE_API UrbExecutor {
public:
    explicit UrbExecutor(UsbDevice &handle_device, std::unique_ptr<TransferOperator> op = nullptr) :
        handle_device(handle_device), transfer_op_(op ? std::move(op) : std::make_unique<GenericTransferOperator>()) {
    }

    // 禁止移动：handle_device 是引用成员无法重新绑定，transfer_op_ 与 session
    // 若按默认移动则丢失子类替换的 operator 和会话指针，静默产生错误行为。
    // 当前无任何调用方，直接删除以杜绝未来误用
    UrbExecutor(UrbExecutor &&other) = delete;

    /**
     * @brief 处理 URB 请求的统一入口
     *
     * transfer 的所有权随调用转移给执行器；无论成功还是返回错误，执行器都
     * 已消费（完成、排队或释放）这笔 transfer，调用方不得再访问它。
     * @param request 传输无关的请求描述（id/端点/长度/setup/等时包数）
     * @param transfer 传输层已经分配好的 transfer；OUT 的 payload 已由传输层
     *                 写入（或通过 storage 直接落位），IN 为空等设备填充
     * @param ep 端点信息
     * @return 会话级致命错误（如设备已移除）；成功提交/完成返回空
     */
    virtual std::error_code receive_urb(const TransferRequest &request, TransferHandle transfer,
                                        UsbEndpoint ep) = 0;

    /**
     * @brief 传输层构造并提交一笔 URB
     *
     * 传输层按自己的协议拿到请求描述后调用：分配该设备的 transfer（可建议
     * 自己的 storage），把 payload / 等时描述符写进 transfer，再交给
     * receive_urb。
     *
     * payload_preplaced=true 表示 payload 已经在 storage 指向的内存里
     * （调用方如 raw-gadget 已收进 ioctl 缓冲），operator 接受 storage 时不重复拷贝。
     *
     * @param request 请求描述
     * @param ep 端点
     * @param storage 建议的 payload 存储（可为空）
     * @param payload OUT payload（IN 为空）
     * @param payload_preplaced payload 是否已经位于 storage
     * @param iso_descriptors 等时包描述符
     * @return 提交错误；失败时 transfer 已由内部释放，调用方不再持有
     */
    std::error_code submit_urb(const TransferRequest &request, UsbEndpoint ep, std::span<std::byte> storage,
                               std::span<const std::byte> payload, bool payload_preplaced,
                               std::span<const IsoPacketDescriptor> iso_descriptors);

    /**
     * @brief 建立会话
     *
     * 非虚入口统一负责 responder 注册与失败撤销：先注册 responder，再调用
     * do_start()；任何失败都会自动 remove_responder()。
     * @param current_responder 本次会话的完成出口
     * @param pacing 等时节拍来源：libusb/raw-gadget 用硬件帧时钟，USB/IP/usbredir
     *               等没有帧时钟的传输用软件模拟
     * @return 错误码
     */
    std::error_code start(TransferResponder &current_responder, IsoPacing pacing) {
        register_responder(current_responder);
        if (auto ec = do_start(current_responder, pacing)) {
            remove_responder();
            return ec;
        }
        return {};
    }

    /**
     * @brief 结束会话
     *
     * 非虚入口保证无论 do_stop() 返回什么都会撤销 responder 注册。
     * @return 错误码
     */
    std::error_code stop() {
        auto ec = do_stop();
        remove_responder();
        return ec;
    }

protected:
    /**
     * @brief 子类实现会话启动
     *
     * 调用时 responder 已经注册；失败返回错误码，基类会自动撤销注册。
     */
    virtual std::error_code do_start(TransferResponder &, IsoPacing) {
        return {};
    }

    /**
     * @brief 子类实现会话停止
     *
     * 返回后基类会撤销 responder 注册，之后不得再提交完成。
     */
    virtual std::error_code do_stop() {
        return {};
    }

private:
    /**
     * @brief 注册当前通信的应答接口（记录 responder 指针）。
     */
    void register_responder(TransferResponder &current_responder) {
        std::lock_guard lock(session_mutex_);
        responder = &current_responder;
    }

    /**
     * @brief 移除已注册的 Session（清空 session 指针）。
     */
    void remove_responder() {
        std::lock_guard lock(session_mutex_);
        responder = nullptr;
    }

public:

    /**
     * @brief 检查设备是否已被移除
     * @return true 表示设备已物理拔出
     *
     * 返回 true 后 Server 会把设备当"已消失"处理：释放时直接从使用中列表
     * 丢弃，不再放回可用列表。已移除是单向终态，禁止改回 false。
     */
    virtual bool is_device_removed() const {
        return device_removed_.load(std::memory_order_acquire);
    }

    /**
     * @brief 设备已被物理移除：置状态并停止当前会话
     *
     * 由 hotplug、传输错误等发现设备消失的路径调用。实现执行器可以在
     * 覆盖时先做自己的清理，但必须置位移除标记；基类负责停止会话。
     */
    virtual void notify_device_removed() {
        device_removed_.store(true, std::memory_order_release);
        trigger_session_stop();
    }

    /**
     * @brief 线程安全地停止 Session
     */
    void trigger_session_stop();

    /**
     * @brief 尽力取消一笔待处理传输（传输无关的取消入口）
     *
     * 传输层收到自己的取消命令（如 USB/IP 的 CMD_UNLINK）时调用。实现
     * 返回：
     * - NotFound：没有该 id 的待处理传输（已完成或不存在），不会再产生完成；
     * - Cancelled：已同步取消，不会再产生完成；
     * - CancelPending：取消请求已提交，稍后会以完成消息返回；完成消息里的
     *   cancel_token 原样带回本函数的 token，传输层据此把它翻译成自己的
     *   取消应答。
     *
     * @param transfer_id 要取消的传输 id（TransferRequest::id）
     * @param cancel_token 取消方令牌，0 表示不需要回传（一般传输层都会给）
     * @return 取消结果
     */
    virtual CancelResult cancel_transfer(std::uint32_t transfer_id, std::uint32_t cancel_token) = 0;

    // ========== TransferOperator 接口 ==========

    /**
     * @brief 获取传输操作器（子类可重写以替换默认实现）
     */
    TransferOperator *transfer_operator() const {
        return transfer_op_.get();
    }

    /**
     * @brief 取端点使用的传输操作器
     *
     * 默认把请求交给 transfer_operator() 的路由接口；虚拟设备桥重写为直接
     * 查询 DeviceHandler 的端点绑定表，避免维护两份端点路由状态。
     * @param endpoint 端点地址
     * @return 该端点对应的传输操作器
     */
    virtual TransferOperator *operator_for_endpoint(std::uint8_t endpoint) const {
        return transfer_op_->get_operator_for_ep(endpoint);
    }

    /**
     * @brief 替换传输操作器（所有权转移）
     */
    void set_transfer_operator(std::unique_ptr<TransferOperator> op) {
        transfer_op_ = std::move(op);
    }

    virtual ~UrbExecutor() = default;

protected:
    UsbDevice &handle_device;
    TransferResponder *responder = nullptr;
    mutable std::mutex session_mutex_;
    std::unique_ptr<TransferOperator> transfer_op_ = std::make_unique<GenericTransferOperator>();
    /// 设备是否已被物理移除（单向终态）
    std::atomic_bool device_removed_{false};
};
} // namespace usbipdcpp
