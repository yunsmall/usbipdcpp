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
     * @param request 传输无关的请求描述（id/端点/长度/setup/等时包数）
     * @param transfer 传输层已经分配好的 transfer；OUT 的 payload 已由传输层
     *                 写入（或通过 storage 直接落位），IN 为空等设备填充
     * @param ep 端点信息
     * @param ec 错误码
     */
    virtual void receive_urb(const TransferRequest &request, TransferHandle transfer, UsbEndpoint ep,
                             usbipdcpp::error_code &ec) = 0;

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
     * @param ec 错误码
     */
    void submit_urb(const TransferRequest &request, UsbEndpoint ep, std::span<std::byte> storage,
                    std::span<const std::byte> payload, bool payload_preplaced,
                    std::span<const IsoPacketDescriptor> iso_descriptors, usbipdcpp::error_code &ec);

    /**
     * @brief 建立会话
     * @param current_responder 本次会话的完成出口
     * @param pacing 等时节拍来源：libusb/raw-gadget 用硬件帧时钟，USB/IP/usbredir
     *               等没有帧时钟的传输用软件模拟
     * @param ec 错误码；它是输出参数，成功时必须为空，进入时先清空调用方
     *           可能残留的旧值
     *
     * 子类实现时请在函数开头调用基类版本（注册 responder）。失败回滚由
     * 实现自行负责：返回错误前必须撤销本次调用已建立的状态（包括 responder
     * 注册、已启动的线程/调度器、已打开的接口）。
     */
    virtual void start(TransferResponder &current_responder, IsoPacing pacing, error_code &ec) {
        (void) pacing;
        ec.clear();
        register_responder(current_responder);
    }

    /**
     * @brief 注册当前通信的应答接口（记录 responder 指针）。
     *
     * 内部基础设施：由基类的 start() 调用；子类在 start() 后半段失败（如打开
     * 设备失败）时必须手动调用 remove_responder() 撤销注册。
     */
    void register_responder(TransferResponder &current_responder) {
        std::lock_guard lock(session_mutex_);
        responder = &current_responder;
    }

    /**
     * @brief 移除已注册的 Session（清空 session 指针）。
     *
     * 内部基础设施：由基类的 stop() 调用，也供子类在连接建立失败时手动调用。
     */
    void remove_responder() {
        std::lock_guard lock(session_mutex_);
        responder = nullptr;
    }

    /**
     * @brief 结束会话
     * @param ec 错误码；它是输出参数，成功时必须为空，调用方可能复用带旧值
     *           的 ec，因此基类在这里清空
     *
     * 子类实现时请在函数末尾调用基类版本（撤销 responder 注册）。返回后
     * 禁止再调用 responder。
     */
    virtual void stop(error_code &ec) {
        // 子类若在停止过程中遇到非致命问题只记录日志、不设置 ec，所以在这里
        // 清空即代表“本次停止成功”，不会覆盖子类设置的错误
        ec.clear();
        remove_responder();
    }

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
