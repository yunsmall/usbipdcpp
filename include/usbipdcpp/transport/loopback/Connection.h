#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferSource.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/transport/MemoryTransferSource.h"

namespace usbipdcpp::loopback {

/**
 * @brief 进程内回环传输：把一台虚拟设备的 handler 直接接到调用方
 *
 * 不起 socket、不经过任何线格式。submit_urb 把 URB 同步交给设备 handler；
 * 设备可以同步完成（在 submit_urb 返回前回调），也可以在后台线程完成
 * （等时调度器、存储后端、HID 发送线程等）。
 *
 * 线程模型：
 * - submit_urb 是单生产者接口：和 USB/IP 的收包线程一样，同一时刻只允许
 *   一个线程提交；设备内部假设 URB 按顺序到达。
 * - 完成回调可能在设备后台线程执行，必须线程安全；不要在里面直接析构
 *   Connection（先 stop）。
 * - set_completion_handler 必须在 start 之前调用。
 */
class USBIPDCPP_LOOPBACK_API Connection final : public TransferResponder {
public:
    /// 完成回调（可能在任意设备线程调用，含 submit_urb 内部）
    using CompletionHandler = std::function<void(TransferCompletion &&)>;

    /**
     * @param device 要驱动的设备；Connection 持有 shared_ptr，设备与 handler
     *        在 stop 前保持存活
     */
    explicit Connection(std::shared_ptr<UsbDevice> device);
    ~Connection() override;

    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;
    Connection(Connection &&) = delete;
    Connection &operator=(Connection &&) = delete;

    /**
     * @brief 设置完成回调（必须在 start 之前）
     * @param handler 回调；为空时完成的 transfer 直接释放
     */
    void set_completion_handler(CompletionHandler handler);

    /**
     * @brief 建立设备会话：调用设备 handler 的 on_new_connection
     * @param ec 设备返回的错误；失败时不进入 started 状态
     */
    void start(usbipdcpp::error_code &ec);

    /**
     * @brief 断开设备会话并等待设备侧清理完成
     *
     * 调用 handler->on_disconnection；返回后设备不得再提交完成（TransferResponder
     * 的契约）。可重复调用；stop 后可以再次 start（模拟重连）。
     */
    void stop();

    [[nodiscard]] bool is_started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }

    /**
     * @brief 设备 side 请求停止传输（设备拔出/停止）时置位
     * @return 是否已收到停止请求
     */
    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_requested_.load(std::memory_order_acquire);
    }

    /**
     * @brief 提交一条 URB（payload 由 source 提供，调用返回前读完）
     * @param request 请求描述
     * @param source 本次请求的字节源；本函数返回后 source 不再被引用
     * @return 设备处理返回的错误；端点不存在时会投递一条 ENOENT 完成并返回空
     */
    usbipdcpp::error_code submit_urb(const TransferRequest &request, TransferSource &source);

    /**
     * @brief 提交一条 URB（payload 在内存里）
     * @param request 请求描述
     * @param payload OUT 方向的 payload；IN 方向为空
     * @param iso_descriptors 等时包描述符
     */
    usbipdcpp::error_code submit_urb(const TransferRequest &request, std::span<const std::byte> payload,
                                     std::span<const IsoPacketDescriptor> iso_descriptors = {});

    /**
     * @brief 取消一条在途传输
     * @param transfer_id 要取消的传输 id
     * @param cancel_token 取消令牌，0 表示不需要回传；非 0 时若取消是异步完成的，
     *        完成消息的 cancel_token 会带回该值
     * @return 取消结果（语义见 CancelResult）
     */
    CancelResult cancel(std::uint32_t transfer_id, std::uint32_t cancel_token = 0);

    /// 正在驱动的设备（只读）
    [[nodiscard]] const UsbDevice &device() const noexcept {
        return *device_;
    }

    // ========== TransferResponder ==========
    void submit(TransferCompletion &&completion) override;
    void submit_unlink(std::uint32_t unlink_cmd_id, std::uint32_t status) override;
    void stop_transfer() override;

private:
    std::shared_ptr<UsbDevice> device_;
    CompletionHandler completion_handler_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stop_requested_{false};
};

/**
 * @brief 读取完成消息里的 IN 数据
 *
 * 通过完成持有的 TransferOperator 把 payload 写进 out；等时传输的描述符
 * （若有）追加到 iso_descriptors。IN 数据为零或完成不携带 transfer 时
 * 返回 0，不修改 out。
 * @param completion 完成消息
 * @param out 输出 payload（追加写入）
 * @param iso_descriptors 可选输出等时描述符
 * @param ec 错误码
 * @return 写入 out 的 payload 字节数
 */
USBIPDCPP_LOOPBACK_API std::size_t read_completion_data(
        TransferCompletion &completion, data_type &out,
        std::vector<IsoPacketDescriptor> *iso_descriptors, std::error_code &ec);

/// 同上，不需要等时描述符时的重载
inline std::size_t read_completion_data(TransferCompletion &completion, data_type &out,
                                        std::error_code &ec) {
    return read_completion_data(completion, out, nullptr, ec);
}

} // namespace usbipdcpp::loopback
