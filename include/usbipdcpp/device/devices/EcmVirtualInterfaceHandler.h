#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/device/EcmConstants.h"
#include "usbipdcpp/device/network_backends/NetworkBackend.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device {

class EcmDataInterfaceHandler;

/**
 * @brief ECM 通信接口
 *
 * 对应 CDC ECM 的通信接口（类 02 / 子类 06 / 协议 00）。控制面只实现
 * SET_ETHERNET_PACKET_FILTER：过滤位图见 ECM 1.2 §6.2.4 Table 8（D0 混杂、
 * D1 全多播、D2 定向、D3 广播、D4 多播）。其余统计/电源管理请求在描述符里
 * 声明为不支持（bmEthernetStatistics=0、bNumberPowerFilters=0），对齐内核
 * f_ecm.c 的默认分支一律 STALL。
 *
 * 类描述符（Header/Union/Ethernet Networking）见 CDC 1.2 §5.2.3 与 ECM 1.2
 * §5.1；状态通知走中断 IN 端点，格式见 CDC 1.2 §6.3。
 */
class USBIPDCPP_DEVICE_API EcmCommunicationInterfaceHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造 ECM 通信接口
     * @param handle_interface 本处理器负责的接口（中断 IN 端点地址取自它）
     * @param mac_address 设备 MAC 地址；register_strings 时转成 12 个大写
     *        hex 字符的 iMACAddress（cdc_ether 主机驱动按此格式解析）
     */
    explicit EcmCommunicationInterfaceHandler(UsbInterface &handle_interface,
                                     std::array<std::uint8_t, 6> mac_address);

    /**
     * @brief 创建 ECM 通信接口描述
     *
     * 接口定义：CDC 类、Ethernet Networking Control Model 子类（02/06/00），
     * 一个中断 IN 端点。中断端点包长 16 字节（容纳 8 字节通知头 +
     * CONNECTION_SPEED_CHANGE 的 8 字节数据），bInterval=32 对齐内核
     * ECM_STATUS_INTERVAL_MS=32ms（Full Speed）。
     * @param interrupt_in_ep 中断 IN 端点地址
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t interrupt_in_ep);

    /**
     * @brief 关联数据接口处理器
     * @param handler 数据接口处理器（用于生成 Union 描述符，且收发帧直接交给它）
     */
    void set_data_handler(EcmDataInterfaceHandler *handler) {
        data_handler_ = handler;
    }

    /**
     * @brief 获取当前包过滤器位图（主机 SET_ETHERNET_PACKET_FILTER 设置）
     * @return ECM 1.2 §6.2.4 Table 8 的过滤位
     */
    [[nodiscard]] std::uint16_t get_packet_filter() const noexcept {
        return packet_filter_;
    }

    /**
     * @brief iMACAddress 的字符串索引
     * @return 索引；0 表示尚未登记
     */
    [[nodiscard]] std::uint8_t mac_string_index() const noexcept {
        return mac_string_index_;
    }

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;
    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::error_code on_setup_interface_handlers() override;
    [[nodiscard]] std::error_code register_strings(StringPool &pool) override;

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    void on_connection() override;
    void on_disconnection() override;

    /**
     * @brief 主机设置包过滤器时回调
     * @param filter 过滤位图（ECM 1.2 §6.2.4 Table 8：D0 混杂 / D1 全多播 /
     *        D2 定向 / D3 广播 / D4 多播）
     */
    virtual void on_set_packet_filter(std::uint16_t filter);

    /**
     * @brief 发送 NETWORK_CONNECTION 通知
     *
     * 对齐内核 f_ecm.c 的 ecm_do_notify：连接状态放 wValue（0/1），wLength=0，
     * 没有数据阶段。
     * @param up true 表示链路 up
     */
    void send_network_connection(bool up);
    /**
     * @brief 发送 CONNECTION_SPEED_CHANGE 通知
     *
     * 8 字节数据阶段 = up/down 各 4 字节小端（ECM 1.2 §6.3.1）。
     * @param up_speed 上行速率（bps）
     * @param down_speed 下行速率（bps）
     */
    void send_speed_change(std::uint32_t up_speed, std::uint32_t down_speed);

private:
    /// 装配阶段构建一次类描述符，枚举期间只读，避免主机请求时分配
    void rebuild_class_descriptor_locked();
    void push_notification(std::vector<std::uint8_t> notification);

    std::uint8_t interrupt_in_ep_ = 0;
    std::array<std::uint8_t, 6> mac_address_{};

    /// iMACAddress 的字符串索引，在 register_strings() 时从设备池分配
    std::uint8_t mac_string_index_ = 0;

    EcmDataInterfaceHandler *data_handler_ = nullptr;
    std::uint16_t packet_filter_ = 0;

    mutable std::mutex mutex_;
    mutable std::vector<std::uint8_t> class_descriptor_;
    MessageQueue<config::in_message_slots, config::in_message_bytes> notifications_;
};

/**
 * @brief ECM 数据接口
 *
 * 对应 ECM 数据接口（CDC Data 0A/00/00）。alt0 无端点、alt1 两个 bulk：
 * 主机只有在 alt1 激活后才开始收发帧，对齐内核 f_ecm.c 的 set_alt 打开
 * 数据面的语义。bulk OUT 按短包边界重组以太网帧，再交给 NetworkBackend 或
 * take_frame()；bulk IN 从发帧队列取一帧，帧比请求短时用短包结束该帧
 * （usbnet 主机按请求/短包边界定帧，不能把多帧拼进一个请求）。
 *
 * 线程模型：
 * - on_in()/on_out()/start_direct_in()/start_direct_out() 由传输层的服务
 *   线程调用，不能阻塞；
 * - send_frame()/take_frame()/try_take_frame() 线程安全，可从任意线程
 *   调用（take_frame 会阻塞，不能在传输回调里调用）；
 * - set_tx_max_pending()/set_rx_max_pending() 线程安全，但应在连接建立
 *   前配置，运行期调整只影响后续帧；
 * - 内部队列由 mutex_ 保护；直连 complete 只写原子完成标志，下一次
 *   start_direct_in()/on_in() 在锁内结算，不额外抢锁。
 */
class USBIPDCPP_DEVICE_API EcmDataInterfaceHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造 ECM 数据接口
     * @param handle_interface 本处理器负责的接口（alt 1 的 Bulk 端点取自它）
     * @param backend `NetworkBackend`（可空）。非空时主机发来的帧直接交给 backend
     *        消费；为空走挂起模式（on_frame_received / take_frame）
     */
    explicit EcmDataInterfaceHandler(UsbInterface &handle_interface, NetworkBackend *backend = nullptr);
    ~EcmDataInterfaceHandler() override;

    /**
     * @brief 创建 ECM 数据接口描述（alt0 无端点，alt1 两个 Bulk）
     * @param in_ep Bulk IN 端点地址
     * @param out_ep Bulk OUT 端点地址
     * @param max_packet_size Bulk 端点最大包长
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep,
                                       std::uint16_t max_packet_size = 64);

    [[nodiscard]] NetworkBackend *get_backend() const noexcept {
        return backend_;
    }

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override;
    [[nodiscard]] bool can_receive(std::uint8_t address, std::size_t length) const override;
    bool start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source) override;
    bool start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) override;
    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    void on_connection() override;
    void on_disconnection() override;

    /**
     * @brief 主机发来一帧时回调（未设置 NetworkBackend 时的消费入口）
     * @param frame 以太网帧（已跨多笔传输拼好）；返回 false 后完整帧进入
     *        take_frame() 队列
     * @return true 表示已消费；false 时帧进入 take_frame 队列
     */
    virtual bool on_frame_received(std::span<const std::uint8_t> frame);

    /**
     * @brief 非阻塞发一帧到主机
     * @param data 帧数据
     * @param size 帧长度
     * @return 入队字节数（0 = 断连/空帧）
     */
    /**
     * @brief 非阻塞发一帧到主机
     *
     * 缓冲超上限时丢最旧帧（网络数据可丢，由上层协议重传兜底），防止主机
     * 长期不读时内存无限增长。
     * @param data 帧数据
     * @param size 帧长度
     * @return 入队字节数（0 = 断连/空帧）
     */
    std::size_t send_frame(const std::uint8_t *data, std::size_t size);
    std::size_t send_frame(const std::vector<std::uint8_t> &frame);

    /**
     * @brief 阻塞取一帧主机数据
     *
     * 一帧可能跨多笔主机 OUT 传输：ECM 1.2 §3.3.1 规定段边界由短包
     * （长度不是 wMaxPacketSize 整数倍）或 ZLP 标识。
     * @param timeout_ms 超时（0 = 无限等）
     * @return 帧；超时/断连返回空
     */
    std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
    take_frame(std::uint32_t timeout_ms = 0);

    /**
     * @brief 非阻塞取一帧主机数据
     * @return 帧；无数据返回空
     */
    std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
    try_take_frame();

    /**
     * @brief 设置发帧缓冲上限
     * @param max_pending 条数，0 = 不限制；超限丢最旧帧
     */
    void set_tx_max_pending(std::size_t max_pending);

    /**
     * @brief 设置收帧缓冲上限
     * @param max_pending 完整帧条数，0 = 不限制；超限丢最旧帧
     */
    void set_rx_max_pending(std::size_t max_pending);

private:
    using RxFrame = typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message;

    static void direct_in_complete(void *context, std::size_t actual, std::uint32_t status) noexcept;
    static void direct_out_complete(void *context, std::size_t actual, std::uint32_t status) noexcept;
    /// 在持有队列锁时结算上一笔直连（complete 只记录结果，不抢锁）
    void finalize_direct_in_locked();
    /// 处理一段已追加进 out_frame_buffer_ 的数据；返回空帧表示尚未成帧
    [[nodiscard]] RxFrame process_appended_segment_locked(bool frame_end);
    /// 把完整帧交给网络后端/回调/接收队列（锁外调用）
    void dispatch_frame(RxFrame &frame);

    std::uint8_t in_ep_ = 0;
    std::uint8_t out_ep_ = 0;
    std::uint16_t max_packet_size_ = 64;
    NetworkBackend *backend_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable frame_cv_;
    /// 待发给主机的完整以太网帧（IN，零堆构建用固定槽位）
    MessageQueue<config::in_message_slots, config::in_message_bytes> tx_frames_;
    /// 直连 IN 直接引用 tx_frames_ 队头：队列槽位在弹出前保持稳定，
    /// 传输层在 complete 之前不会弹队头，所以不需要额外拷贝一帧。
    /// complete 只写 done/status，下一次 start/on_in 在锁内统一出队，
    /// 避免完成路径再抢一次 handler 锁
    std::atomic<bool> direct_in_owned_{false};
    std::atomic<bool> direct_in_done_{false};
    std::uint32_t direct_in_status_ = 0;
    /// 主机发来的完整帧（OUT）；零堆构建用固定槽位，满时 can_receive 反压
    MessageQueue<config::out_message_slots, config::out_message_bytes> rx_frames_;
    /// bulk OUT 跨包重组缓冲（OUT）；按 ECM 1.2 §3.3.1 的段边界组装
    ByteAccumulator<config::out_message_bytes> out_frame_buffer_;
    /// 当前段超过预算：丢弃到下一个段边界（主机发超过通告 MTU 的段属违规）
    bool dropping_frame_ = false;
    /// 队列上限（0 = 不限制）；超限丢最旧帧
    std::size_t tx_max_pending_ = 0;
    std::size_t rx_max_pending_ = 0;
    bool connected_ = false;
};

} // namespace usbipdcpp::device
