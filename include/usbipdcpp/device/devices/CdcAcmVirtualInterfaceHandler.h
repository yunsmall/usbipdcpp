#pragma once

//  CDC ACM：通信接口（线路编码/状态通知）+ 数据接口（bulk 收发）。

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/CdcAcmConstants.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device {

using LineCoding = usbipdcpp::device::LineCoding;
using ControlSignalState = usbipdcpp::device::ControlSignalState;

class CdcAcmDataInterfaceHandler;

/**
 * @brief CDC ACM 通信接口处理器
 *
 * 处理 SET/GET_LINE_CODING、SET_CONTROL_LINE_STATE、SEND_BREAK 和串口状态
 * 通知中断端点。可关联数据接口生成 Union/Call Management 描述符。
 *
 * 请求码与语义见 CDC 1.2 §6.2（Class-Specific Requests）；线路编码 7 字节
 * 布局见 CDC PSTN 1.2 §6.3 Table 13（dwDTERate 4 字节小端 + bCharFormat /
 * bParityType / bDataBits）。串口状态通知格式见 CDC 1.2 §6.3（8 字节
 * 通知头），SERIAL_STATE 的 bNotification=0x20、wLength=2 及状态位定义见
 * CDC PSTN 1.2 §6.5.4。
 */
class USBIPDCPP_DEVICE_API CdcAcmCommunicationInterfaceHandler : public VirtualInterfaceHandler {
public:
    explicit CdcAcmCommunicationInterfaceHandler(UsbInterface &interface);

    /**
     * @brief 创建 CDC ACM 通信接口模板
     *
     * 接口定义：CDC 类、ACM 子类、AT 命令协议（02/02/01），一个中断 IN
     * 端点（bInterval 16，Full/High Speed 下分别对应 16ms/4ms 轮询）。
     * @param interrupt_in_ep 中断 IN 端点地址
     * @return 未绑定 handler 的接口描述
     */
    static UsbInterface make_interface(std::uint8_t interrupt_in_ep = 0x82);

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;
    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::error_code on_setup_interface_handlers() override;
    [[nodiscard]] InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    [[nodiscard]] ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                           std::span<std::uint8_t> in_buffer) override;
    void on_connection() override;
    void on_disconnection() override;

    /**
     * @brief 关联数据接口处理器
     * @param handler 数据接口处理器指针（用于生成 Union/Call Management 描述符）
     */
    void set_data_handler(CdcAcmDataInterfaceHandler *handler);

    /**
     * @brief 获取当前线路编码
     * @return 最近一次 SET_LINE_CODING 设置的值
     */
    [[nodiscard]] const LineCoding &get_line_coding() const;

    /**
     * @brief 获取当前 DTR/RTS 状态
     * @return 最近一次 SET_CONTROL_LINE_STATE 设置的位
     */
    [[nodiscard]] ControlSignalState get_control_signal_state() const;

    /**
     * @brief 主机设置线路编码时回调
     * @param coding 新的线路编码
     */
    virtual void on_set_line_coding(const LineCoding &coding) {
        (void) coding;
    }

    /**
     * @brief 主机设置 DTR/RTS 时回调
     * @param state 新的控制线状态
     */
    virtual void on_set_control_line_state(const ControlSignalState &state) {
        (void) state;
    }

    /**
     * @brief 主机请求 BREAK 时回调
     * @param duration break 时长（毫秒）
     */
    virtual void on_send_break(std::uint16_t duration) {
        (void) duration;
    }

    /**
     * @brief 发送串口状态通知
     *
     * 通知走通信接口的中断 IN 端点，8 字节头（CDC 1.2 §6.3）之后跟 2 字节
     * SERIAL_STATE 位图（CDC PSTN 1.2 §6.5.4）。主机未读时只保留最新一条
     * （bNotification 频率低，状态变化才发），避免缓冲无限增长。
     * @param state_bits UART 状态位（CdcAcmSerialState；CDC ACM 没有 CTS 位）
     */
    void send_serial_state_notification(std::uint16_t state_bits);

private:
    /// 装配阶段构建一次类描述符，枚举期间只读，避免主机请求时分配
    void rebuild_class_descriptor_locked();
    std::uint8_t interrupt_in_ep_;
    mutable std::mutex mutex_;
    LineCoding line_coding_;
    ControlSignalState control_signal_state_;
    CdcAcmDataInterfaceHandler *data_handler_ = nullptr;
    std::optional<std::array<std::uint8_t, 10>> pending_notification_;
    mutable std::vector<std::uint8_t> class_descriptor_;
};

/**
 * @brief CDC ACM 数据接口处理器
 *
 * bulk IN 发送队列 + bulk OUT 接收队列。send_data()/take_out() 提供
 * 阻塞/非阻塞 API；OUT 队列满时 can_receive() 返回 false，由适配器 NAK。
 * 接口类为 CDC Data（0x0A），通信/数据接口用 Union 功能描述符关联
 * （CDC 1.2 §5.2.3.2 Table 6）。
 */
class USBIPDCPP_DEVICE_API CdcAcmDataInterfaceHandler : public VirtualInterfaceHandler {
public:
    explicit CdcAcmDataInterfaceHandler(UsbInterface &interface);

    /**
     * @brief 创建 CDC ACM 数据接口模板
     *
     * 接口定义：CDC Data 类（0A/00/00），一个 Bulk IN + 一个 Bulk OUT。
     * @param in_ep bulk IN 端点地址
     * @param out_ep bulk OUT 端点地址
     * @param max_packet_size 端点包长（全速 64，高速 512，超速 1024）
     * @return 未绑定 handler 的接口描述
     */
    static UsbInterface make_interface(std::uint8_t in_ep = 0x81, std::uint8_t out_ep = 0x01,
                                       std::uint16_t max_packet_size = 64);

    [[nodiscard]] InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    [[nodiscard]] bool can_receive(std::uint8_t address, std::size_t length) const override;
    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override;
    void on_connection() override;
    void on_disconnection() override;

    /**
     * @brief 关联通信接口处理器
     * @param handler 通信接口处理器指针（RTS 流控状态从它读取）
     */
    void set_comm_handler(CdcAcmCommunicationInterfaceHandler *handler);

    /**
     * @brief 非阻塞发送数据到主机
     * @param data 数据指针
     * @param size 数据大小
     * @return 实际写入缓冲区的字节数，缓冲区满时可能小于请求值
     */
    std::size_t send_data(const std::uint8_t *data, std::size_t size);
    std::size_t send_data(const std::vector<std::uint8_t> &data);
    std::size_t send_data(std::vector<std::uint8_t> &&data);
    std::size_t send_data(std::string_view data);

    /**
     * @brief 阻塞发送数据到主机，等待缓冲区有空间
     * @param data 数据指针
     * @param size 数据大小
     * @param timeout_ms 超时时间（毫秒），0 表示无限等待
     * @return 实际写入缓冲区的字节数，超时或断连时可能小于请求值
     */
    std::size_t send_data_blocking(const std::uint8_t *data, std::size_t size, std::uint32_t timeout_ms = 0);
    std::size_t send_data_blocking(const std::vector<std::uint8_t> &data, std::uint32_t timeout_ms = 0);
    std::size_t send_data_blocking(std::vector<std::uint8_t> &&data, std::uint32_t timeout_ms = 0);
    std::size_t send_data_blocking(std::string_view data, std::uint32_t timeout_ms = 0);

    /**
     * @brief 主机 OUT 数据的返回容器
     *
     * 零堆构建用固定容量（容量必须容纳一笔 OUT 传输，见
     * USBIPDCPP_OUT_STREAM_BYTES），普通构建沿用 std::vector。
     * CDC 数据接口是纯字节流（CDC 1.2 §3.4.2：“The data is always a byte
     * stream”），所以这里按字节块返回，不定义消息边界。
     */
    using OutData = RuntimeQueue<std::uint8_t, config::out_stream_bytes>;

    // OUT 环形缓冲必须能整笔放下一笔传输，否则 can_receive 永远为 false，
    // URB 会永久挂起。DCD 的 OUT 请求长度可能大于传输池的 payload 预算，
    // 因此两处上限都要覆盖
    static_assert(!config::device_runtime_no_heap ||
                          config::out_stream_bytes >= config::transfer_payload_bytes,
                  "USBIPDCPP_OUT_STREAM_BYTES must cover USBIPDCPP_TRANSFER_PAYLOAD_BYTES");
    static_assert(!config::device_runtime_no_heap || config::dcd_endpoint_bytes == 0 ||
                          config::out_stream_bytes >= config::dcd_endpoint_bytes,
                  "USBIPDCPP_OUT_STREAM_BYTES must cover USBIPDCPP_DCD_ENDPOINT_BYTES");

    /**
     * @brief 阻塞取一条主机 OUT 数据
     * @param timeout_ms 超时时间（毫秒），0 表示无限等待
     * @return 收到的数据；超时或断连返回空
     */
    std::optional<OutData> take_out(std::uint32_t timeout_ms = 0);

    /**
     * @brief 非阻塞取一条主机 OUT 数据
     * @return 收到的数据；无数据返回空
     */
    std::optional<OutData> try_take_out();

    /**
     * @brief 设置 TX 缓冲区容量
     * @param capacity 缓冲区大小（字节）
     */
    void set_tx_buffer_capacity(std::size_t capacity);

    /**
     * @brief 设置 TX 水位线
     * @param high 高水位线，缓冲区超过此值时建议触发流控
     * @param low 低水位线，缓冲区低于此值时建议恢复发送
     */
    void set_tx_watermarks(std::size_t high, std::size_t low);

    /**
     * @brief 获取 TX 缓冲区当前数据量
     * @return 缓冲区中已使用字节数
     */
    [[nodiscard]] std::size_t get_tx_buffer_size() const;

    /**
     * @brief 获取 TX 缓冲区剩余空间
     * @return 缓冲区可用字节数
     */
    [[nodiscard]] std::size_t get_tx_buffer_available() const;

    /**
     * @brief 获取当前 RTS 状态（来自主机）
     * @return RTS 状态，true=主机愿意接收数据
     */
    [[nodiscard]] bool get_rts() const;

    /**
     * @brief 主机改变 RTS 状态时回调
     * @param rts 新的 RTS 状态，true=主机愿意接收数据
     */
    virtual void on_rts_changed(bool rts) {
        (void) rts;
    }

    /**
     * @brief 可选：主机 OUT 数据到达时的回调
     *
     * 供子类当场根据输入生成数据（通常把生成的数据塞给 IN 方向，如回显）。
     * @param data 主机发来的数据
     * @return true=已消费（不再入接收队列）；false=未消费，数据入接收队列等 take_out()
     */
    virtual bool on_data_received(std::span<const std::uint8_t> data) {
        (void) data;
        return false;
    }

    /**
     * @brief 可选：主机请求 IN 数据且发送队列为空时按需生成
     * @param length 主机本次请求的最大长度
     * @return 生成的数据；空表示没有数据
     * @warning 禁止在这里调用 send_data 等本类的函数，会死锁。这里就是让你按需
     * 生成数据的，返回后数据会直接被发走，不需要也不允许再调用 send_data。
     */
    virtual std::vector<std::uint8_t> on_data_requested(std::uint16_t length) {
        (void) length;
        return {};
    }

private:
    std::uint8_t in_ep_;
    std::uint8_t out_ep_;
    CdcAcmCommunicationInterfaceHandler *comm_handler_ = nullptr;

    /// 发送缓冲实际可用的容量：零堆构建的环形缓冲可能小于 tx_capacity_，
    /// 所有容量判断都必须用它。调用者需持有 mutex_
    [[nodiscard]] std::size_t effective_tx_capacity() const {
        return std::min(tx_capacity_, tx_.capacity());
    }

    mutable std::mutex mutex_;
    std::condition_variable tx_cv_;
    std::condition_variable rx_cv_;
    /// 待发字节流（IN，ACM 是字节流，不是消息边界）；零堆构建用固定容量环形缓冲
    ByteQueue<config::in_stream_scratch_bytes> tx_;
    /// 主机发来的字节流（OUT 方向）。CDC 1.2 §3.4.2：数据接口不定义流格式，
    /// 总是字节流；零堆构建用固定容量环形缓冲，满时 can_receive 返回 false
    /// 让适配器按 USB 2.0 §8.5.1 以 NAK/挂起 URB 反压，不会截断数据
    ByteQueue<config::out_stream_bytes> rx_;
    /// 发送 FIFO 容量与水印：超过高水位让 can_receive 背压，降到低水位恢复
    std::size_t tx_capacity_ = 64 * 1024;
    std::size_t tx_high_watermark_ = 48 * 1024;
    std::size_t tx_low_watermark_ = 16 * 1024;
    std::atomic_bool connected_{false};
};

/**
 * @brief 同时创建 CDC ACM 的通信/数据接口模板与处理器
 */
struct CdcAcmHandlers {
    CdcAcmCommunicationInterfaceHandler communication;
    CdcAcmDataInterfaceHandler data;

    CdcAcmHandlers(UsbInterface &comm_interface, UsbInterface &data_interface) :
        communication(comm_interface), data(data_interface) {
        communication.set_data_handler(&data);
        data.set_comm_handler(&communication);
    }
};

} // namespace usbipdcpp::device
