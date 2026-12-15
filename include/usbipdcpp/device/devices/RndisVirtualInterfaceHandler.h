#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/device/RndisConstants.h"
#include "usbipdcpp/device/network_backends/NetworkBackend.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device {

class RndisDataInterfaceHandler;

/**
 * @brief RNDIS 设备状态机（对齐内核 rndis.c）
 *
 * UNINITIALIZED → INITIALIZED → DATA_INITIALIZED（SET_CURRENT_PACKET_FILTER
 * 非 0 后 carrier on）；HALT 或断连回到 UNINITIALIZED。
 */
enum class RndisState : std::uint8_t {
    Uninitialized,
    Initialized,
    DataInitialized,
};

/**
 * @brief RNDIS 通信接口
 *
 * 控制接口用 CDC ACM 外壳（02/02/FF：COMM 类 + ACM 子类 + Vendor 协议，
 * 对齐内核 f_rndis.c）。Windows rndis_host 与 Linux rndis_host 都按这个
 * 组合匹配，不需要微软专有 RNDIS 描述符。RNDIS 命令（INITIALIZE / QUERY /
 * SET / KEEPALIVE / RESET / HALT）经 SEND_ENCAPSULATED_COMMAND 送入，
 * 响应排队由 GET_ENCAPSULATED_RESPONSE 取走；每条响应入队时经中断端点发
 * 8 字节 RESPONSE_AVAILABLE {1,0}（对齐内核 resp_avail）。
 */
class USBIPDCPP_DEVICE_API RndisCommunicationInterfaceHandler : public VirtualInterfaceHandler {
public:
    /// Windows rndismp 驱动匹配用的 MS OS Compatible ID
    static constexpr const char *MS_OS_COMPATIBLE_ID = "RNDIS";
    static constexpr const char *MS_OS_SUB_COMPATIBLE_ID = "5162001";

    /**
     * @brief 构造 RNDIS 通信接口
     * @param handle_interface 本处理器负责的接口（中断 IN 端点地址取自它）
     * @param mac_address 设备 MAC 地址
     * @param speed 设备速度；用于 OID_GEN_LINK_SPEED 上报，单位 100bps，
     *        例如 High Speed 上报 13×512×8×1000×8 / 100（对齐内核
     *        f_rndis.c 的 bitrate()/100）
     */
    RndisCommunicationInterfaceHandler(UsbInterface &handle_interface,
                              std::array<std::uint8_t, 6> mac_address, UsbSpeed speed);

    /**
     * @brief 创建 RNDIS 通信接口描述
     *
     * 接口定义：COMM 类 + ACM 子类 + Vendor 协议（02/02/FF），一个中断 IN
     * 端点。端点 mps=8（cdc_ether 绑定 RNDIS 的硬性要求）、bInterval=32
     * （对齐内核 fs_control_intf_ep）——RESPONSE_AVAILABLE 通知只放 8 字节。
     * @param interrupt_in_ep 中断 IN 端点地址
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t interrupt_in_ep);

    /**
     * @brief 关联数据接口处理器
     * @param handler 数据接口处理器（数据链路状态与初始化复位都转发给它）
     */
    void set_data_handler(RndisDataInterfaceHandler *handler) {
        data_handler_ = handler;
    }

    /**
     * @brief 数据面是否已初始化（OID_GEN_CURRENT_PACKET_FILTER 非 0）
     * @return true 表示主机已打开数据通道
     */
    [[nodiscard]] bool is_data_enabled() const noexcept {
        return state_ == RndisState::DataInitialized;
    }

    /**
     * @brief 当前 RNDIS 状态机状态
     * @return 状态（见 RndisState）
     */
    [[nodiscard]] RndisState get_state() const noexcept {
        return state_;
    }

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;
    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::error_code on_setup_interface_handlers() override;
    [[nodiscard]] std::optional<MsOsDescriptor> required_ms_os_descriptor() const override {
        return MsOsDescriptor{MS_OS_COMPATIBLE_ID, MS_OS_SUB_COMPATIBLE_ID};
    }

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    void on_connection() override;
    void on_disconnection() override;

private:
    /// 装配阶段构建一次类描述符，枚举期间只读，避免主机请求时分配
    void rebuild_class_descriptor_locked();
    /// 一条 RNDIS 控制响应（零堆构建固定容量，普通构建动态增长）
    using RndisResponse = typename MessageQueue<config::in_message_slots, config::in_message_bytes>::Message;

    void process_rndis_message(std::span<const std::uint8_t> message);
    void enqueue_response(std::span<const std::uint8_t> response);
    void reset_device_state();
    void clear_session_state();
    /// 把 OID 查询结果写入 out；返回 false 表示不支持（外层回 NOT_SUPPORTED）
    [[nodiscard]] bool query_oid(std::uint32_t oid, RndisResponse &out) const;

    std::uint8_t interrupt_in_ep_ = 0;
    std::array<std::uint8_t, 6> mac_address_{};
    std::uint32_t link_speed_100bps_ = 0;
    std::uint8_t data_interface_number_ = 1;
    RndisDataInterfaceHandler *data_handler_ = nullptr;

    mutable std::mutex mutex_;
    mutable std::vector<std::uint8_t> class_descriptor_;
    /// 待主机 GET_ENCAPSULATED_RESPONSE 取走的响应（IN 方向，零堆固定槽位）
    MessageQueue<config::in_message_slots, config::in_message_bytes> responses_;
    /// 中断 IN 通知（IN 方向，零堆构建固定槽位）
    MessageQueue<config::in_message_slots, config::in_message_bytes> notifications_;
    RndisState state_ = RndisState::Uninitialized;
    std::uint16_t packet_filter_ = 0;
};

/**
 * @brief RNDIS 数据接口
 *
 * 对应 RNDIS 数据接口（CDC Data 0A/00/00，只有 alt0，没有 ECM 的 NOP
 * altsetting——RNDIS 用 OID 包过滤器控制收发，不靠 altsetting 切数据面）。
 * 主机发来的 bulk OUT 是 RNDIS_MSG_PACKET：主机方向固定头 24 字节，
 * 设备方向固定头 44 字节（DataOffset=36，数据从消息偏移 8+36=44 起），
 * 见 [MS-RNDIS] §2.2.14。一次传输可聚合多条消息，超长消息会跨传输重组。
 * 设备发帧时自动包 44 字节头；总长是 maxpacket 整数倍时补 1 字节防止
 * 主机发 ZLP（RNDIS 不允许 ZLP，对齐内核 u_ether.c）。
 *
 * 线程模型：
 * - on_in()/on_out()/start_direct_in()/start_direct_out() 由传输层的服务
 *   线程调用，不能阻塞；
 * - send_frame()/take_frame()/try_take_frame() 线程安全，可从任意线程
 *   调用（take_frame 会阻塞，不能在传输回调里调用）；
 * - set_tx_max_pending()/set_rx_max_pending()/set_rx_max_buffer() 线程
 *   安全，但应在连接建立前配置；
 * - 内部队列由 mutex_ 保护；直连 complete 只写原子完成标志，下一次
 *   start_direct_in()/on_in() 在锁内结算，不额外抢锁。
 */
class USBIPDCPP_DEVICE_API RndisDataInterfaceHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造 RNDIS 数据接口
     * @param handle_interface 本处理器负责的接口（两个 Bulk 端点取自它）
     * @param backend `NetworkBackend`（可空）
     * @param comm 通信接口（状态机归属方）
     */
    explicit RndisDataInterfaceHandler(UsbInterface &handle_interface, NetworkBackend *backend = nullptr,
                              RndisCommunicationInterfaceHandler *comm = nullptr);
    ~RndisDataInterfaceHandler() override;

    /**
     * @brief 创建 RNDIS 数据接口描述
     *
     * 接口定义：CDC Data 类（0A/00/00），只有 alt0、两个 Bulk 端点。
     * @param in_ep Bulk IN 端点地址
     * @param out_ep Bulk OUT 端点地址
     * @param max_packet_size Bulk 端点最大包长
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep,
                                       std::uint16_t max_packet_size = 64);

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
     * @param frame 以太网帧
     * @return true 表示已消费；false 时帧进入 take_frame 队列
     */
    virtual bool on_frame_received(std::span<const std::uint8_t> frame);

    /**
     * @brief 发一帧到主机
     *
     * 自动包 RNDIS_MSG_PACKET 头（44 字节，DataOffset=36），必要时补 1 字节
     * 防 ZLP；返回实际入队字节数（含 RNDIS 头），断连返回 0。缓冲超上限时
     * 丢最旧帧。
     */
    std::size_t send_frame(const std::uint8_t *data, std::size_t size);
    std::size_t send_frame(const std::vector<std::uint8_t> &frame);

    /**
     * @brief 阻塞取一条主机发来的完整以太网帧
     *
     * 返回剥掉 RNDIS 头后的帧数据（[MS-RNDIS] §2.2.14：帧由 DataOffset/
     * DataLength 定位）。队列空时 timeout_ms=0 无限等待。返回空表示超时/断连。
     */
    std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
    take_frame(std::uint32_t timeout_ms = 0);

    /**
     * @brief 非阻塞取一条主机发来的完整以太网帧
     * @return 帧；无数据返回空
     */
    std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
    try_take_frame();

    /**
     * @brief 设置发帧缓冲上限
     * @param max_pending 条数；0 在零堆构建恢复编译期槽数上限，普通构建不限制；超限丢最旧
     */
    void set_tx_max_pending(std::size_t max_pending);
    /**
     * @brief 设置收消息挂起上限
     * @param max_pending 完整消息条数；0 在零堆构建恢复编译期槽数上限，普通构建不限制；
     *        满了 can_receive 返回 false，由传输层 NAK，极端竞态下丢最旧
     */
    void set_rx_max_pending(std::size_t max_pending);
    /**
     * @brief 设置跨传输重组缓冲上限
     * @param max_bytes 字节数（默认 64 KiB；超限丢弃并清空缓冲）
     */
    void set_rx_max_buffer(std::size_t max_bytes);

private:
    using RxFrame = typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message;

    static void direct_in_complete(void *context, std::size_t actual, std::uint32_t status) noexcept;
    static void direct_out_complete(void *context, std::size_t actual, std::uint32_t status) noexcept;
    /// 在持有队列锁时结算上一笔直连（complete 只记录结果，不抢锁）
    void finalize_direct_in_locked();
    /// 按 MessageLength 从重组缓冲拆包并派发（不持锁调用）
    void drain_stream();

    std::uint8_t in_ep_ = 0;
    std::uint8_t out_ep_ = 0;
    std::uint16_t max_packet_size_ = 64;
    NetworkBackend *backend_ = nullptr;
    RndisCommunicationInterfaceHandler *comm_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable frame_cv_;
    /// 待发给主机的 RNDIS_MSG_PACKET（IN，零堆构建固定槽位/单条上限）
    MessageQueue<config::in_message_slots, config::in_message_bytes> tx_frames_;
    /// 直连 IN 直接引用 tx_frames_ 队头：队列槽位在弹出前保持稳定，
    /// 传输层在 complete 之前不会弹队头，所以不需要额外拷贝一条消息。
    /// complete 只写 done/status，下一次 start/on_in 在锁内统一出队，
    /// 避免完成路径再抢一次 handler 锁
    std::atomic<bool> direct_in_owned_{false};
    std::atomic<bool> direct_in_done_{false};
    std::uint32_t direct_in_status_ = 0;
    /// 主机发来的完整帧（OUT）；零堆构建用固定槽位，满时 can_receive 反压
    MessageQueue<config::out_message_slots, config::out_message_bytes> rx_frames_;
    /// bulk OUT 消息流重组缓冲；按 [MS-RNDIS] §2.2.14 的 MessageLength 定界
    ByteAccumulator<config::out_message_bytes> out_stream_buffer_;
    /// 队列/重组上限（0 = 不限制）
    std::size_t tx_max_pending_ = 0;
    std::size_t rx_max_pending_ = 0;
    std::size_t rx_max_buffer_ = 64 * 1024;
    bool connected_ = false;
};

} // namespace usbipdcpp::device
