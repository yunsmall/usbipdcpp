#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/video_sources/VideoSource.h"

namespace usbipdcpp::device {

class UvcVideoStreamingHandler;

/**
 * @brief UVC VideoControl 接口
 *
 * VC 类描述符（Header/Camera Terminal/PU/Output Terminal）、Video Power Mode
 * 与 Processing Unit 控制，以及经中断端点上报的状态事件。
 *
 * VC 类特定中断端点描述符见 UVC 1.5 §3.8.2.2 Table 3-12；状态事件格式见
 * §2.4.2。PROBE/COMMIT 控制见 §4.3.1.1 Table 4-75。
 */
class USBIPDCPP_DEVICE_API UvcVideoControlHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造 VideoControl 处理器
     * @param handle_interface 本处理器负责的接口（中断 IN 端点地址取自它）
     */
    explicit UvcVideoControlHandler(UsbInterface &handle_interface);

    /**
     * @brief 创建 VideoControl 接口描述
     * @param interrupt_in_ep 中断 IN 端点地址
     * @param max_packet_size 中断端点最大包长
     * @param interval 中断端点 bInterval
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t interrupt_in_ep, std::uint16_t max_packet_size = 16,
                                       std::uint8_t interval = 4);

    void set_vs_handler(UvcVideoStreamingHandler *handler) {
        vs_handler_ = handler;
    }

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;
    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::size_t copy_class_specific_endpoint_descriptor(
            const UsbEndpoint &endpoint, std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::error_code register_strings(StringPool &pool) override;

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    void on_connection() override;
    void on_disconnection() override;
    [[nodiscard]] std::error_code on_setup_interface_handlers() override;

    /**
     * @brief 推送一条 UVC 状态事件（中断端点）
     * @param status 状态事件字节（UVC 1.5 §2.4.2 格式）
     */
    void send_status(std::span<const std::uint8_t> status);

private:
    void build_class_descriptor();
    [[nodiscard]] std::uint8_t vs_interface_number() const;

    std::uint8_t interrupt_in_ep_ = 0;
    UvcVideoStreamingHandler *vs_handler_ = nullptr;
    bool power_on_ = true;

    /// VC 类描述符（Header/CameraTerminal/PU/OT），构建后长度回填
    std::vector<std::uint8_t> class_descriptor_;
    /// 中断端点的 class-specific endpoint 描述符（UVC 1.5 Table 3-12）
    std::vector<std::uint8_t> endpoint_descriptor_;

    mutable std::mutex mutex_;
    /// 待发状态事件；中断 IN 轮询时取走，没有则 NAK
    /// 待发的中断 IN 状态事件（单槽语义：新事件覆盖旧事件）
    ByteAccumulator<config::in_message_bytes> pending_status_;
};

/**
 * @brief UVC VideoStreaming 接口
 *
 * 处理 PROBE/COMMIT 协商（UVC 1.5 §4.3.1.1 Table 4-75），并把视频帧按
 * UVC payload header（§2.4.3.3 Table 2-5）打包进 ISO IN 包。帧率由帧时钟
 * 控制：帧间隔未到时发空包，避免主机拉得快导致快放。
 */
class USBIPDCPP_DEVICE_API UvcVideoStreamingHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造 VideoStreaming 处理器
     * @param source 视频帧源
     * @param iso_in_ep ISO IN 端点地址
     */
    UvcVideoStreamingHandler(UsbInterface &handle_interface, std::unique_ptr<VideoSource> source);

    /**
     * @brief 创建 VideoStreaming 接口描述（alt 0 零带宽，alt 1 ISO IN）
     * @param iso_in_ep ISO IN 端点地址
     * @param max_packet_size ISO 端点最大包长
     * @param interval ISO 端点 bInterval
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t iso_in_ep, std::uint16_t max_packet_size,
                                       std::uint8_t interval = 4);

    void set_vc_handler(UvcVideoControlHandler *handler) {
        vc_handler_ = handler;
    }

    [[nodiscard]] VideoSource *get_source() const noexcept {
        return source_.get();
    }

    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::error_code register_strings(StringPool &pool) override;

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    IsoInResult on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                          const IsoFrameInfo &frame) override;
    [[nodiscard]] std::chrono::microseconds iso_service_duration(std::uint8_t address,
                                                                 std::size_t bytes) const override;

    void on_connection() override;
    void on_disconnection() override;
    void on_configuration(std::uint8_t configuration) override;
    void on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) override;
    [[nodiscard]] std::error_code on_setup_interface_handlers() override;

    /**
     * @brief VC handler 通知停止流（Video Power Mode off 等场景）
     */
    void notify_stop_streaming();

private:
    void build_class_descriptor();

    UvcVideoControlHandler *vc_handler_ = nullptr;
    std::unique_ptr<VideoSource> source_;
    std::uint8_t iso_in_ep_ = 0;

    /** VS 类描述符（Input Header + Format + Frame [+ Color Matching]） */
    std::vector<std::uint8_t> class_descriptor_;
    /// 最近一次 PROBE 协商结果（COMMIT 后成为当前流参数）
    UvcStreamingControl probe_data_{};
    /// 主机是否已 COMMIT（跨连接保留，物理摄像头语义）
    bool committed_ = false;
    /// 主机是否已切到 alt 1 且已 COMMIT（允许出流）
    bool streaming_ = false;

    /// 当前帧直接引用 VideoSource 的缓冲（get_frame 保证在下一次调用前有效），
    /// 不再复制一份整帧，堆/零堆构建都省掉一次大块分配
    const std::uint8_t *frame_data_ = nullptr;
    std::size_t frame_size_ = 0;
    /// 当前帧已发送/已填充的偏移
    std::size_t frame_offset_ = 0;
    /// 当前帧的 FID（每帧翻转，主机靠它识别新帧）
    bool current_fid_ = false;

    // 帧时钟：本帧开始时刻 + 协商帧间隔。帧率由帧时钟决定，不随主机
    // 消费速度漂移：
    // - 帧传完但未到帧间隔 → 发空包等下一帧，避免主机拉得快时快放
    // - 帧传不完帧间隔（主机消费慢）→ 不切帧，完整传完当前帧再拉下一帧
    //   （半截帧会被主机驱动标记 corrupted 整帧丢弃，宁慢勿碎）
    // 首帧前为 epoch（now 恒 ≥ 它 + 间隔），保证开流第一帧立即开始
    std::chrono::steady_clock::time_point frame_started_at_{};
    std::chrono::microseconds frame_interval_{};

    mutable std::mutex stream_mutex_;
};

} // namespace usbipdcpp::device
