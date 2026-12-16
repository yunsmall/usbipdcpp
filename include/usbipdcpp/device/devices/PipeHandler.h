#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/utils/EndpointTable.h"

namespace usbipdcpp::device {

class PipeInterfaceHandler;
class PipeDevice;

/**
 * @brief 管道 OUT 数据的容器
 *
 * 零堆构建用固定容量（USBIPDCPP_OUT_MESSAGE_BYTES）；一笔超过槽位的 OUT
 * 传输会被拆成多块排队（管道是字节流语义，块边界由调用方按 ep 自行拼回）。
 * 普通构建沿用 std::vector，不限制单笔大小。
 */
using PipeData = RuntimeQueue<std::uint8_t, config::out_message_bytes>;

// 一笔 OUT 传输会按单槽容量拆块；槽位总量必须覆盖一笔最大传输，否则
// can_receive 永远为 false，URB 会永久挂起
static_assert(!config::device_runtime_no_heap ||
                      config::out_message_slots * config::out_message_bytes >=
                              config::transfer_payload_bytes,
              "USBIPDCPP_OUT_MESSAGE_SLOTS * OUT_MESSAGE_BYTES must cover TRANSFER_PAYLOAD_BYTES");
static_assert(!config::device_runtime_no_heap || config::dcd_endpoint_bytes == 0 ||
                      config::out_message_slots * config::out_message_bytes >= config::dcd_endpoint_bytes,
              "USBIPDCPP_OUT_MESSAGE_SLOTS * OUT_MESSAGE_BYTES must cover DCD_ENDPOINT_BYTES");

/**
 * @brief 一次管道传输
 */
struct PipeXfer {
    /// 端点地址（含方向位）；控制请求时为 0
    std::uint8_t ep = 0;
    /// 非标准控制请求的 setup（仅 ep==0）
    std::optional<SetupPacket> setup;
    /// OUT 数据或控制请求数据
    PipeData data;
};

/**
 * @brief 接口/端点 recipient 标准请求的行为回调
 *
 * DeviceHandler 默认处理标准请求；未设置的回调交给默认行为（GET_INTERFACE 回
 * alt 0、SET_INTERFACE 接受定义里的 alt、端点 GET_STATUS 回 halt 位等）。
 * 回调运行在传输层控制请求上下文，必须快速返回。
 */
struct PipeStandardRequestHandler {
    std::function<void(PipeDevice &pipe, std::uint16_t feature_selector, std::uint32_t *p_status)>
            clear_feature;
    std::function<void(PipeDevice &pipe, std::uint16_t feature_selector, std::uint8_t ep_address,
                       std::uint32_t *p_status)>
            endpoint_clear_feature;
    std::function<std::uint8_t(PipeDevice &pipe, std::uint32_t *p_status)> get_interface;
    std::function<void(PipeDevice &pipe, std::uint16_t alternate_setting, std::uint32_t *p_status)>
            set_interface;
    std::function<std::uint16_t(PipeDevice &pipe, std::uint32_t *p_status)> get_status;
    std::function<std::uint16_t(PipeDevice &pipe, std::uint8_t ep_address, std::uint32_t *p_status)>
            endpoint_get_status;
    std::function<void(PipeDevice &pipe, std::uint16_t feature_selector, std::uint32_t *p_status)>
            set_feature;
    std::function<void(PipeDevice &pipe, std::uint16_t feature_selector, std::uint8_t ep_address,
                       std::uint32_t *p_status)>
            endpoint_set_feature;
};

/**
 * @brief 通用管道设备
 *
 * 把接口里的 bulk/interrupt 端点变成阻塞 FIFO：业务线程用 read() 取主机
 * OUT 数据/控制请求，用 write() 往 IN 端点写数据。标准请求由 DeviceHandler
 * 处理；非标准控制请求可以交给用户回调同步应答，未设置回调时 OUT 控制
 * 请求会进入 read() 队列。
 *
 * 复合设备里每个接口需要一个 PipeInterfaceHandler，用 add_interface() 创建，
 * 生命周期由 PipeDevice 拥有。
 */
class USBIPDCPP_DEVICE_API PipeDevice {
public:
    PipeDevice();
    ~PipeDevice();

    /**
     * @brief 创建一个接口处理器
     * @return 处理器指针，生命周期由 PipeDevice 拥有
     */
    [[nodiscard]] std::shared_ptr<PipeInterfaceHandler> add_interface(UsbInterface &interface);

    /**
     * @brief 设置每个 IN 端点的 FIFO 容量（默认 64KB），必须在连接前调用
     */
    void set_in_fifo_capacity(std::size_t capacity);

    /**
     * @brief 设置所有接口共享的 class-specific 描述符
     *
     * 追加在配置描述符的接口描述符之后。通用管道本身没有类描述符，需要特定
     * USB 类的设备必须设置（如 HID 设备的 HID 描述符 0x21，否则驱动无法加载）。
     * 必须在连接前调用。
     */
    void set_class_specific_descriptor(std::vector<std::uint8_t> descriptor);

    /**
     * @brief 设置自定义描述符
     *
     * GET_DESCRIPTOR 控制请求（recipient=接口、标准请求）按 type 返回对应
     * 数据。HID 设备必须设置 type=0x22 的报告描述符。必须在连接前调用。
     * @param type 描述符类型
     * @param descriptor 描述符内容
     */
    void set_custom_descriptor(std::uint8_t type, std::vector<std::uint8_t> descriptor);

    /**
     * @brief 设置非标准控制请求的同步处理回调
     *
     * 回调运行在传输层控制请求上下文，必须快速返回。未设置时 OUT 控制请求
     * 进入 read() 队列，IN 控制请求 STALL。
     */
    void set_control_handler(
            std::function<ControlResult(const SetupPacket &, std::span<const std::uint8_t>, std::span<std::uint8_t>)>
                    handler);

    /**
     * @brief 设置 OUT 数据的同步回调
     *
     * 设置后 OUT 数据在传输层服务上下文直接交给回调，不再进入 read() 队列，
     * 适合回显、协议解析这类不需要业务线程的场景。回调必须快速返回且不得
     * 阻塞；data 只在回调期间有效，需要保留必须拷贝。必须在连接前设置。
     * @param handler 回调；空函数恢复 read() 队列行为
     */
    void set_out_handler(
            std::function<void(std::uint8_t ep, std::span<const std::uint8_t> data)> handler);

    /**
     * @brief 设置接口/端点标准请求的行为回调
     * @param handler 回调结构体；未设置的成员保持 DeviceHandler 默认行为
     */
    void set_standard_request_handler(PipeStandardRequestHandler handler);

    /**
     * @brief 阻塞读取一个 OUT 传输或控制 OUT 请求
     * @param xfer 输出
     * @param timeout_ms 0 = 无限等待
     * @return true 有数据；false 超时/断连
     */
    bool read(PipeXfer &xfer, std::uint32_t timeout_ms = 0);

    /**
     * @brief 阻塞写数据到 IN 端点 FIFO（FIFO 满时等待主机取走）
     * @param xfer 目标端点（含方向位）
     * @param timeout_ms 0 = 无限等待
     * @return 实际写入字节数
     */
    std::size_t write(const PipeXfer &xfer, std::uint32_t timeout_ms = 0);

    /**
     * @brief 直接向 IN 端点写入一段数据（零堆调用方使用，不构造 PipeXfer）
     * @param ep IN 端点地址（含方向位）
     * @param data 数据
     * @param timeout_ms 0 = 无限等待
     * @return 实际写入字节数
     */
    std::size_t write(std::uint8_t ep, std::span<const std::uint8_t> data,
                      std::uint32_t timeout_ms = 0);

    /**
     * @brief 非阻塞写 IN 端点：FIFO 没有空间时立即返回 0
     *
     * 供同步 OUT 回调回显使用，避免在传输层回调里等待主机取走数据。
     * @param ep IN 端点地址（含方向位）
     * @param data 数据
     * @return 实际写入的字节数（可能小于 data.size()）
     */
    std::size_t try_write(std::uint8_t ep, std::span<const std::uint8_t> data);

private:
    friend class PipeInterfaceHandler;

    void on_out_data(std::uint8_t ep, std::span<const std::uint8_t> data);
    void on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                    std::span<std::uint8_t> in_buffer, ControlResult &result,
                    PipeInterfaceHandler *origin);
    bool can_receive(std::size_t length) const;
    void register_endpoint(std::uint8_t ep, PipeInterfaceHandler *handler);
    void unregister_endpoint(std::uint8_t ep);

    /**
     * @brief write(PipeXfer) 的 IN 分支：按端点写入字节流
     */
    std::size_t write_in(std::uint8_t ep, std::span<const std::uint8_t> data, std::uint32_t timeout_ms,
                         bool block = true);

    /// OUT 队列元素数上限：零堆构建是编译期槽位数，普通构建沿用 64
    [[nodiscard]] std::size_t out_queue_limit() const noexcept {
        if constexpr (config::device_runtime_no_heap) {
            return config::out_message_slots;
        }
        else {
            return 64;
        }
    }

    /// 把一笔 OUT 数据拆成不超过单槽容量的块放入队列；返回是否全部放入
    bool enqueue_out(std::uint8_t ep, std::optional<SetupPacket> setup,
                     std::span<const std::uint8_t> data);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool connected_ = false;

    /// IN 方向的端点 FIFO（零堆构建固定容量环形缓冲）
    EndpointArray<ByteQueue<config::in_stream_scratch_bytes>> in_buffers_;
    EndpointArray<PipeInterfaceHandler *> endpoint_handlers_;
    /// OUT 方向的业务线程队列。零堆构建用固定环形槽位（出队不搬移数据），
    /// 满时 can_receive 让传输层按 USB 2.0 §8.5.1 NAK/挂起 URB
    RuntimeRingQueue<PipeXfer, config::out_message_slots> out_queue_;
    std::vector<PipeInterfaceHandler *> handlers_;
    std::vector<std::shared_ptr<PipeInterfaceHandler>> owned_handlers_;

    std::size_t fifo_capacity_ = 64 * 1024;
    std::vector<std::uint8_t> class_descriptor_;
    std::map<std::uint8_t, std::vector<std::uint8_t>> custom_descriptors_;
    std::function<ControlResult(const SetupPacket &, std::span<const std::uint8_t>, std::span<std::uint8_t>)>
            control_handler_;
    std::function<void(std::uint8_t, std::span<const std::uint8_t>)> out_handler_;
    /// 标准请求回调快照：设置时整体替换，请求路径只拷贝 shared_ptr 后在锁外调用
    std::shared_ptr<const PipeStandardRequestHandler> standard_request_handler_;

    /**
     * @brief 一笔等待业务线程应答的非标准 IN 控制请求
     */
    struct PendingControl {
        bool active = false;
        bool data_ready = false;
        SetupPacket setup{};
        PipeData data;
        PipeInterfaceHandler *handler = nullptr;
    };
    PendingControl pending_control_;
};

/**
 * @brief 管道设备的一个接口
 *
 * 不保存数据面状态，所有端点共享 PipeDevice 的 FIFO。
 */
class USBIPDCPP_DEVICE_API PipeInterfaceHandler : public VirtualInterfaceHandler {
public:
    PipeInterfaceHandler(UsbInterface &interface, PipeDevice *pipe, std::uint8_t index);

    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    std::size_t class_specific_descriptor_data(std::uint8_t type, std::uint8_t index,
                                               std::span<std::uint8_t> out) override;

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override;
    [[nodiscard]] bool can_receive(std::uint8_t address, std::size_t length) const override;
    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_get_status(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_set_feature(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_clear_feature(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_get_interface(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_set_interface(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_endpoint_get_status(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_endpoint_set_feature(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::optional<ControlResult> request_endpoint_clear_feature(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) override;

    void on_connection() override;
    void on_disconnection() override;
    void on_endpoint_enable(const EndpointInfo &info) override;
    void on_endpoint_disable(const EndpointInfo &info) override;

    /**
     * @brief 设备级 write() 用来叫醒挂起的 IN 请求
     * @param ep 端点地址
     */
    void notify_in(std::uint8_t ep) {
        notify_in_ready(ep);
    }

    /**
     * @brief 设备级 write(ep=0) 用来叫醒挂起的控制 IN 请求
     */
    void notify_control() {
        notify_control_ready();
    }

    /**
     * @brief 业务线程取走 OUT 数据后叫醒传输层重试挂起的 OUT 请求
     * @param ep 端点地址
     */
    void notify_out_ready_for(std::uint8_t ep) {
        notify_out_ready(ep);
    }

    [[nodiscard]] std::uint8_t index() const noexcept {
        return index_;
    }

private:
    PipeDevice *pipe_ = nullptr;
    std::uint8_t index_ = 0;
};

} // namespace usbipdcpp::device
