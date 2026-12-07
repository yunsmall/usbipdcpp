#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

#include "usbipdcpp/device/InChannel.h"
#include "usbipdcpp/device/OutMessageChannel.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/network_backends/NetworkBackend.h"

namespace usbipdcpp::device {

class RndisDataInterfaceHandler;

// RNDIS 设备状态机（对齐内核 rndis.c：UNINITIALIZED → INITIALIZED →
// DATA_INITIALIZED（SET filter≠0 后 carrier on），HALT/断连回 UNINITIALIZED）
enum class RndisState : std::uint8_t {
    Uninitialized,
    Initialized,
    DataInitialized,
};

/**
 * @brief RNDIS 通信接口处理器：响应 CDC 封装命令，维护 RNDIS 状态机与响应队列
 *
 * 对应 RNDIS 的控制接口（02/02/0xFF：COMM 类 + ACM 子类 + Vendor 协议，
 * 对齐内核 f_rndis.c——Windows 与 Linux rndis_host 均按此匹配，不用微软
 * 专有 RNDIS 描述符）。RNDIS 控制消息（INIT/QUERY/SET/KEEPALIVE/RESET/HALT）
 * 全部经 ep0 的 SEND_ENCAPSULATED_COMMAND 送入，响应排队由
 * GET_ENCAPSULATED_RESPONSE 取走；每条响应入队都经中断 IN 端点发
 * RESPONSE_AVAILABLE 通知（对齐 rndis.c 的 resp_avail 回调）。
 */
class USBIPDCPP_API RndisCommunicationInterfaceHandler : public VirtualInterfaceHandler {
public:
    /**
     * @param handle_interface 本接口
     * @param mac_address 设备 MAC 地址（OID_802_3_*_ADDRESS 查询返回）
     * @param speed 设备速度（OID_GEN_LINK_SPEED 按此上报，100bps 单位，对齐
     *        内核 f_rndis.c 的 bitrate()）
     */
    RndisCommunicationInterfaceHandler(UsbInterface &handle_interface,
                                       std::array<std::uint8_t, 6> mac_address, UsbSpeed speed);

    /**
     * @brief 创建 RNDIS 通信接口（描述符模板，未绑定 handler）
     *
     * 接口定义：COMM 类 + ACM 子类 + Vendor 协议（02/02/0xFF），一个中断 IN
     * 端点（mps=8、interval=32ms，RESPONSE_AVAILABLE 通知；对齐内核
     * f_rndis.c 的 fs_control_intf_ep：状态端点 mps≥8 且 interval≠0 是
     * cdc_ether 主机驱动绑定 RNDIS 的硬性要求）。
     * @param interrupt_in_ep 中断 IN 端点地址（设备→主机，状态通知）
     * @return 未绑定 handler 的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t interrupt_in_ep);

    /**
     * @brief 关联数据接口处理器（装配时调用）
     *
     * 通信接口类特定描述符的 bDataInterface（CallManagement/Union）引用
     * 数据接口号，装配时从数据 handler 的 get_interface() 取——复合设备里
     * 通信接口不从接口 0 起，硬编码 1 会让主机驱动（rndis_host/Windows
     * rndismp）找不到数据接口
     * @param handler 数据接口 handler
     */
    void set_data_handler(RndisDataInterfaceHandler *handler) {
        data_handler_ = handler;
    }

    // ========== 内部实现（子类无需关心） ==========

    void handle_non_standard_request_type_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                      std::uint32_t transfer_flags,
                                                      std::uint32_t transfer_buffer_length,
                                                      const SetupPacket &setup_packet, TransferHandle transfer,
                                                      std::error_code &ec) override;

    void handle_interrupt_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                                   std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                   std::error_code &ec) override;

    [[nodiscard]] data_type get_class_specific_descriptor() override;

    // ========== 状态查询 API ==========

    /// 数据通道是否已启用：INIT 且主机设置了非零包过滤器（对齐 rndis.c 的
    /// RNDIS_DATA_INITIALIZED——filter≠0 才 carrier on 开始收发）
    [[nodiscard]] bool is_data_enabled() const {
        return state_ == RndisState::DataInitialized;
    }

    /// 当前 RNDIS 状态机状态
    [[nodiscard]] RndisState get_state() const {
        return state_;
    }

    // ========== 内部实现（子类无需关心） ==========

    void on_new_connection(TransferResponder &current_session, std::error_code &ec) override;

    void on_disconnection(std::error_code &ec) override;

    bool cancel_pending_urb(std::uint32_t unlink_seqnum) override;

protected:
    // 响应队列：GET_ENCAPSULATED_RESPONSE 按序取走（对齐 rndis.c 的响应队列）。
    // 状态机与队列是 RNDIS 协议核心，数据接口经 is_data_enabled() 查询
    std::deque<data_type> response_queue_;
    RndisState state_ = RndisState::Uninitialized;
    std::uint16_t packet_filter_ = 0;
    std::array<std::uint8_t, 6> mac_address_{};
    std::uint32_t link_speed_100bps_ = 0; // OID_GEN_LINK_SPEED 返回值（100bps 单位）
    std::uint8_t interface_number_; // 本接口号（通知 wIndex 用，构造时从接口对象取）
    RndisDataInterfaceHandler *data_handler_ = nullptr; // set_data_handler 装配时写入

    /// 状态通知通道（中断 IN 端点）：一条通知 = 一个完整消息（8 字节
    /// RESPONSE_AVAILABLE）。有挂起请求直接应答，否则入缓冲（上限 30 条）
    InMessageChannel notification_channel;

    // 消息处理（对齐 rndis.c 的 rndis_msg_parser）
    void process_rndis_message(const data_type &msg);
    /// 入队一条响应并发 RESPONSE_AVAILABLE 通知（超上限丢最旧）
    void enqueue_response(data_type &&response);
    /// 查询 OID 返回数据区字节；未知 OID 返回空（组装 NOT_SUPPORTED 的 QUERY_C）
    data_type query_oid(std::uint32_t oid);
    /// HALT 请求：回 UNINITIALIZED、清包过滤和响应队列（RNDIS 规范的设备状态复位）
    void reset_device_state();
    /// 连接/断连时只清会话资源：旧主机未取走的响应队列；类状态保留
    void clear_session_state();
};

/**
 * @brief RNDIS 数据接口处理器：bulk 收发 RNDIS_MSG_PACKET 封装的以太网帧
 *
 * 对应 RNDIS 数据接口（0A/00/00，无 altsetting，对齐内核 f_rndis.c 的
 * rndis_data_intf——RNDIS 不需要 ECM 的 NOP altsetting）。主机发来的
 * bulk OUT 是 RNDIS_MSG_PACKET 消息（头 24 字节 + 以太网帧，一次传输可
 * 聚合多包/带尾填充），剥头后逐帧交给 NetworkBackend；发往主机的帧包上
 * 44 字节头（DataOffset=36，数据从字节 44 起）。封装格式对齐内核 rndis.c
 * 的 rndis_add_hdr / rndis_rm_hdr
 */
class USBIPDCPP_API RndisDataInterfaceHandler : public VirtualInterfaceHandler {
public:
    /**
     * @param handle_interface 本接口
     * @param backend 网络后端（可空）。非空时主机发来的帧解析剥头后直接交给
     *        backend 消费并立即应答；为空走挂起模式（on_frame_received /
     *        take_frame，取的是原始 RNDIS 消息）
     * @param comm 通信接口处理器（RNDIS 状态机归属方），需活得比本 handler 久
     */
    RndisDataInterfaceHandler(UsbInterface &handle_interface, NetworkBackend *backend,
                              RndisCommunicationInterfaceHandler *comm);

    /**
     * @brief 析构时清除后端发帧回调
     *
     * backend 由外部传入，生命周期可能比 handler 长；不清回调会留下捕获
     * 已销毁 this 的 std::function（后端线程再发帧即 use-after-free）
     */
    ~RndisDataInterfaceHandler() override;

    /**
     * @brief 创建 RNDIS 数据接口（描述符模板，未绑定 handler）
     *
     * 接口定义：CDC Data 类（0A/00/00），两个 Bulk 端点（Full speed，mps=64）。
     * @param in_ep Bulk IN 端点地址（设备→主机，发帧）
     * @param out_ep Bulk OUT 端点地址（主机→设备，收帧）
     * @return 未绑定 handler 的 UsbInterface
     */
    static UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep);

    // ========== 内部实现（子类无需关心） ==========

    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                              std::uint32_t transfer_buffer_length, TransferHandle transfer,
                              std::error_code &ec) override;

    void handle_non_standard_request_type_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                      std::uint32_t transfer_flags,
                                                      std::uint32_t transfer_buffer_length,
                                                      const SetupPacket &setup_packet, TransferHandle transfer,
                                                      std::error_code &ec) override;

    [[nodiscard]] data_type get_class_specific_descriptor() override;

    // ========== 子类可选重写的回调 ==========

    /**
     * @brief 主机发来一帧时回调（未设置 NetworkBackend 时的消费入口）
     * @param frame 以太网帧（右值引用，已剥 RNDIS 头）。契约：返回 false 表示
     *        未处理，该帧及其后尚未处理的原始消息挂起入通道，等 take_frame()
     *        取走（一次 bulk OUT 聚合了多帧时，本帧之前已经返回 true 的帧不会
     *        再出现在 take_frame() 的数据里）
     * @return true=已消费这条帧；false=未处理，挂起
     */
    virtual bool on_frame_received(data_type &&frame);

    // ========== 发帧 API（设备→主机，消息模式，非阻塞） ==========

    /**
     * @brief 发一帧到主机（自动包 RNDIS_MSG_PACKET 头；非阻塞，缓冲超上限时
     * 丢最旧——网络数据可丢，TCP 重传兜底）
     * @return 实际入缓冲字节数（含 RNDIS 头）；断连返回 0
     */
    std::size_t send_frame(const std::uint8_t *data, std::size_t size);

    /// 发一帧到主机（非阻塞）
    std::size_t send_frame(const data_type &frame);

    // ========== 取帧 API（主机→设备，挂起模式） ==========

    /**
     * @brief 阻塞取一条主机发来的原始 RNDIS 消息流。timeout_ms=0 无限等；
     * 断连返回 nullopt。消息可能跨多笔主机 OUT 传输，handler 按 message_length
     * 拼好后入通道，取走时才对最后一笔传输应答。一次传输聚合多条消息且部分
     * 已被 on_frame_received 消费时，只包含尚未处理的那部分。
     * 通道的应答不携带 next_out_transfer_length，下一笔回到默认长度；后续
     * 传输在 handler 里的应答会重新带上提示
     */
    std::optional<OutMessageChannel::Message> take_frame(std::uint32_t timeout_ms = 0);

    /// 非阻塞取一帧；无数据返回 nullopt
    std::optional<OutMessageChannel::Message> try_take_frame();

    // ========== 缓冲区配置 API ==========

    /// 设置发帧缓冲上限（条数，默认 0 = 无限；超限丢最旧）
    void set_tx_max_pending(std::size_t max_pending);

    /// 设置收消息挂起上限（完整消息条数，默认 0 = 无限；超限回 EPIPE）
    void set_rx_max_pending(std::size_t max_pending);

    /// 设置跨传输重组缓冲上限（字节，默认 64 KiB；超限丢弃并清空缓冲）
    void set_rx_max_buffer(std::size_t max_bytes);

    // ========== 内部实现（子类无需关心） ==========

    void on_new_connection(TransferResponder &current_session, std::error_code &ec) override;

    void on_disconnection(std::error_code &ec) override;

    bool cancel_pending_urb(std::uint32_t unlink_seqnum) override;

protected:
    /// 发帧通道（消息模式）：一个 URB 恰好一帧（一条 RNDIS_MSG_PACKET 消息），
    /// 帧比请求短发短包结束——主机 usbnet 按消息长度拆包，字节流分片会坏帧
    InMessageChannel in_channel;

    /// 收消息通道：完整 RNDIS 消息排队，take_frame() 取走时才对最后一笔
    /// 主机传输应答
    OutMessageChannel out_message_channel;

    NetworkBackend *backend_ = nullptr;
    RndisCommunicationInterfaceHandler *comm_ = nullptr; // RNDIS 状态机归属方

private:
    /// 跨传输重组缓冲：DCD/raw-gadget 按包交付时，一条消息会跨多笔传输
    data_type out_stream_buffer_;
    /// 保护 out_stream_buffer_（OUT 回调与断连清理可能来自不同线程）
    std::mutex out_stream_mutex_;
    /// 重组缓冲上限；超过说明流已经错位或消费方长期不取，直接丢弃
    std::size_t out_stream_max_bytes_ = 64 * 1024;

    /// 当前重组缓冲里半条消息的剩余长度（向下对齐到 mps，0 = 不预取）；
    /// 调用者必须持有 out_stream_mutex_
    std::uint32_t next_out_length_hint_locked(std::size_t mps) const;
};

} // namespace usbipdcpp::device
