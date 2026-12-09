#pragma once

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
 * @brief USB 设备处理抽象基类。
 *
 * 每个导入的设备对应一个 DeviceHandler 实例。传输数据的读写通过
 * TransferOperator 完成，由 get_transfer_operator() 获取。
 * 默认使用 GenericTransferOperator，子类可替换。
 */
class USBIPDCPP_CORE_API AbstDeviceHandler {
public:
    explicit AbstDeviceHandler(UsbDevice &handle_device, std::unique_ptr<TransferOperator> op = nullptr) :
        handle_device(handle_device), transfer_op_(op ? std::move(op) : std::make_unique<GenericTransferOperator>()) {
    }

    // 禁止移动：handle_device 是引用成员无法重新绑定，transfer_op_ 与 session
    // 若按默认移动则丢失子类替换的 operator 和会话指针，静默产生错误行为。
    // 当前无任何调用方，直接删除以杜绝未来误用
    AbstDeviceHandler(AbstDeviceHandler &&other) = delete;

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
     * （DCD/raw-gadget 已收进端点缓冲），operator 接受 storage 时不重复拷贝。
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
     * @brief 声明本会话的等时节拍来源
     * @param pacing 软件模拟或硬件帧时钟
     *
     * 由传输后端在 on_new_connection 之前调用；每次会话重建都要重新声明，
     * 同一个设备先后挂到不同后端时必须按当前后端切换。默认按 Software
     * 处理，兼容没有声明该能力的调用方。
     */
    virtual void set_iso_pacing(IsoPacing pacing) {
        (void) pacing;
    }

    /**
     * @brief 新的客户端连接时会调这个函数，可以阻塞。子类实现时请在函数开头调用这个函数
     * @param responder 请自行储存通信用的应答接口
     * @param ec 发生的ec
     *
     * @attention 失败回滚由本函数内部负责：返回错误（ec 置位）之前，本次调用
     * 已建立的状态必须由实现者自行撤销干净——撤销 responder 注册、停掉已启动
     * 的线程/调度器、断开已建连的接口（子类在基类调用之后才失败时同样如此）。
     * 调用方不会代调 on_disconnection 兜底：带着半开状态（仍有运行中的线程）
     * 的设备被释放析构时会因 joinable 线程直接 terminate。
     */
    virtual void on_new_connection(TransferResponder &responder, error_code &ec) {
        register_responder(responder);
    }

    /**
     * @brief 注册当前通信的应答接口（记录 responder 指针）。
     *
     * 内部基础设施：由基类的 on_new_connection 调用；子类在 on_new_connection
     * 后半段失败（如打开设备失败）时，必须手动调用 remove_responder() 撤销注册。
     * 残留指针并非无害：设备回 available 后若再次被导入，try_moving_device_to_using
     * 先把它移入 using，在本次 on_new_connection 重新注册之前的窗口内设备拔出，
     * trigger_session_stop 会通过上次连接残留的悬垂指针访问已析构的 Session
     */
    void register_responder(TransferResponder &current_responder) {
        std::lock_guard lock(session_mutex_);
        responder = &current_responder;
    }

    /**
     * @brief 移除已注册的 Session（清空 session 指针）。
     *
     * 内部基础设施：由基类的 on_disconnection 调用，也供子类在连接建立
     * 失败时手动调用。仅清指针，不做资源收尾（资源回滚由各自的失败路径负责）
     */
    void remove_responder() {
        std::lock_guard lock(session_mutex_);
        responder = nullptr;
    }

    /**
     * @brief 当发生错误等情况需要完全终止传输时会调用这个函数。被调用后禁止再提交消息和使用Session对象\n
     * 可以阻塞，处理所有需要处理的事务。子类实现时请在函数末尾调用这个函数
     */
    virtual void on_disconnection(error_code &ec) {
        remove_responder();
    }

    /**
     * @brief 检查设备是否已被移除
     * @return true 表示设备已物理拔出
     *
     * @note 返回 true 后 Server 会把设备当"已消失"处理：释放（会话断开 / stop）
     * 时直接从使用中列表丢弃、不再放回可用列表（后端只在拔出那一刻扫一遍列表，
     * 放回去就是没人再清得掉的僵尸），此后的导入尝试也必然失败。默认恒
     * false（虚拟设备不涉及物理拔出）；后端（如 libusb）在检测到拔出时覆盖
     *
     * @attention 禁止返回 true 之后再改回 false：已移除是单向终态——返回 true
     * 后设备随时可能被丢弃析构，不可能复活
     */
    virtual bool is_device_removed() const {
        return false; // 默认实现
    }

    /**
     * @brief 通知 handler"设备理论上已被移除"，请做相应处理（何时让
     *        is_device_removed() 返回 true 由实现自行决定，两者不强制绑定）
     *
     * 不由核心框架调用，一般用于其他后端收到系统拔出通知后回调（如 libusb
     * 后端的 hotplug / 传输错误路径）
     */
    virtual void on_device_removed() {
    }

    /**
     * @brief 线程安全地停止 Session
     */
    void trigger_session_stop();

    /**
     * @brief 尽力取消一笔待处理传输（传输无关的取消入口）
     *
     * 传输适配器收到自己的取消命令（如 USB/IP 的 CMD_UNLINK）时调用。实现
     * 返回：
     * - NotFound：没有该 id 的待处理传输（已完成或不存在），不会再产生完成；
     * - Cancelled：已同步取消，不会再产生完成；
     * - CancelPending：取消请求已提交，稍后会以完成消息返回；完成消息里的
     *   cancel_token 原样带回本函数的 token，适配器据此把它翻译成自己的
     *   取消应答。
     *
     * @param transfer_id 要取消的传输 id（TransferRequest::id）
     * @param cancel_token 取消方令牌，0 表示不需要回传（一般传输适配器都会给）
     * @return 取消结果
     */
    virtual CancelResult cancel_transfer(std::uint32_t transfer_id, std::uint32_t cancel_token) = 0;

    // ========== TransferOperator 接口 ==========

    /**
     * @brief 获取传输操作器（子类可重写以替换默认实现）
     */
    TransferOperator *get_transfer_operator() const {
        return transfer_op_.get();
    }

    /**
     * @brief 替换传输操作器（所有权转移）
     */
    void set_transfer_operator(std::unique_ptr<TransferOperator> op) {
        transfer_op_ = std::move(op);
    }

    virtual ~AbstDeviceHandler() = default;

protected:
    UsbDevice &handle_device;
    TransferResponder *responder = nullptr;
    mutable std::mutex session_mutex_;
    std::unique_ptr<TransferOperator> transfer_op_ = std::make_unique<GenericTransferOperator>();
};
} // namespace usbipdcpp
