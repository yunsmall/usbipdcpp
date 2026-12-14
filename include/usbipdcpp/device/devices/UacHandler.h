#pragma once

#include <array>
#include <atomic>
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
#include "usbipdcpp/device/UacConstants.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sources/AudioSource.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief UAC AudioControl 接口
 *
 * 负责 AC 类描述符（Header/Input Terminal/Feature Unit/Output Terminal）、
 * Feature Unit 的静音/音量控制，以及经中断端点推送的 UAC1 状态字。
 *
 * 类描述符布局见 UAC 1.0 §4.3：AC Header 的 baInterfaceNr 指向 AS 接口；
 * Feature Unit 的 bmaControls 含 master + 每个逻辑通道共 ch+1 项。控制请求
 * 见 UAC 1.0 §5.2.3：wValue 高字节是控制选择器、低字节是声道号（master=0），
 * wIndex 高字节是 entity ID。状态字经 AC 中断端点推送（对齐内核 f_uac1.c
 * audio_notify；无挂起的中断 IN 请求时缓存，主机下一次中断 IN 立即拿到）。
 */
class USBIPDCPP_DEVICE_API UacAudioControlHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造 AudioControl 处理器
     * @param handle_interface 本处理器负责的接口（中断 IN 端点地址取自它）
     * @param speed 设备总线速度，用于推导端点 bInterval
     */
    explicit UacAudioControlHandler(UsbInterface &handle_interface,
                                    UsbSpeed speed = UsbSpeed::Full);

    /**
     * @brief 创建 AudioControl 接口描述
     * @param interrupt_in_ep 中断 IN 端点地址
     * @param speed 设备总线速度
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t interrupt_in_ep, UsbSpeed speed = UsbSpeed::Full);

    /**
     * @brief 设置设备配置（拓扑方向、声道数、Feature Unit 能力、音量范围）
     *
     * 必须在 UacMicrophoneFunction/UacSpeakerFunction 调用
     * setup_interface_handlers 之前完成：类描述符在 setup 时一次性生成。
     * @param config 配置
     */
    void set_config(const UacDeviceConfig &config);

    /**
     * @brief 关联 AudioStreaming 接口（AC Header 的 baInterfaceNr）
     * @param handler AS 接口处理器
     */
    void set_as_handler(VirtualInterfaceHandler *handler);

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;
    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;

    [[nodiscard]] std::wstring interface_string_to_register() const override {
        return L"Usbipdcpp Audio Control";
    }

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    void on_connection() override;
    void on_disconnection() override;
    [[nodiscard]] std::error_code on_setup_interface_handlers() override;

    /**
     * @brief 当前静音状态
     * @return 是否静音（AS 数据面读取）
     */
    [[nodiscard]] bool is_muted() const noexcept {
        return muted_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 当前音量线性增益
     * @return Q16 增益（0dB = 65536，0 = 静音）
     */
    [[nodiscard]] std::uint32_t volume_scale_q16() const noexcept {
        return gain_q16_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 当前设备配置
     * @return 配置
     */
    [[nodiscard]] const UacDeviceConfig &config() const noexcept {
        return config_;
    }

private:
    void build_class_descriptor();

    /**
     * @brief 经 AC 中断端点推送 UAC1 状态字
     *
     * 对齐内核 f_uac1.c 的 audio_notify：无挂起请求时缓存，主机后续提交的
     * 中断 IN 请求立即拿到，状态不丢（只保留最新一条）。
     * @param status UAC1 状态字（UAC1_STATUS_TYPE_* 位）
     */
    void send_ac_status(std::uint16_t status);

    [[nodiscard]] std::uint8_t as_interface_number() const;

    std::uint8_t interrupt_in_ep_ = 0;
    std::uint16_t interrupt_interval_ = 1;
    UacDeviceConfig config_;
    VirtualInterfaceHandler *as_handler_ = nullptr;

    std::vector<std::uint8_t> class_descriptor_;

    std::atomic<bool> muted_{false};
    /// 音量单位 1/256 dB，0 表示 0dB
    std::atomic<std::int16_t> volume_db_{0};
    /// 10^(volume_db/256/20) 的 Q16 表示，供 AS 数据面缩放样本
    std::atomic<std::uint32_t> gain_q16_{65536};

    mutable std::mutex mutex_;
    /// AC 中断端点待发状态字（2 字节）；无挂起请求时缓存最新一条
    std::array<std::uint8_t, 2> pending_status_{};
    bool has_pending_status_ = false;
};

/**
 * @brief UAC AudioStreaming 接口（麦克风方向，ISO IN）
 *
 * 每个等时包从 AudioSource 拉 PCM，应用 Feature Unit 的静音/音量后写入
 * 传输层缓冲。采样率通过类控制请求协商。
 *
 * AS 类描述符（General + Format Type I）必须出现在每个 alt，否则主机驱动在
 * alt 1 找不到格式描述符无法解析。ISO 数据端点需要 class-specific endpoint
 * 描述符（UAC 1.0 §4.6.1.2）：bmAttributes 的 SamplingFreqControl 位是
 * snd-usb-audio 发起采样率 SET_CUR 协商的前提。Linux snd-usb-audio 对 UAC1
 * 的采样率控制发给端点（recipient=Endpoint、wIndex=端点地址），接口级和
 * 端点级入口都要处理。
 */
class USBIPDCPP_DEVICE_API UacAudioStreamingSourceHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造麦克风推流处理器
     * @param handle_interface 本处理器负责的接口（ISO IN 端点地址取自 alt 1）
     * @param source PCM 源
     * @param speed 设备总线速度
     */
    UacAudioStreamingSourceHandler(UsbInterface &handle_interface, std::unique_ptr<AudioSource> source,
                                   UsbSpeed speed = UsbSpeed::Full);

    /**
     * @brief 创建 AudioStreaming 接口描述（alt 0 零带宽，alt 1 ISO IN）
     * @param iso_in_ep ISO IN 端点地址
     * @param max_packet_size 端点最大包长
     * @param speed 设备总线速度
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t iso_in_ep, std::uint16_t max_packet_size,
                                       UsbSpeed speed = UsbSpeed::Full);

    void set_ac_handler(UacAudioControlHandler *handler) {
        ac_handler_ = handler;
    }

    [[nodiscard]] AudioSource *get_source() const noexcept {
        return source_.get();
    }

    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::size_t copy_class_specific_endpoint_descriptor(
            const UsbEndpoint &endpoint, std::span<std::uint8_t> out) const override;

    [[nodiscard]] bool class_specific_descriptor_in_all_alts() const override {
        return true;
    }
    [[nodiscard]] std::wstring interface_string_to_register() const override {
        return L"Usbipdcpp Microphone";
    }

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

private:
    void build_class_descriptor();

    /**
     * @brief 按当前采样率更新 ISO 包调度参数（对齐内核 gadget u_audio.c）
     */
    void update_packet_bytes();

    /**
     * @brief 收集当前声道数/位深下 source 支持的所有采样率
     * @param format 当前格式
     * @return 升序去重的采样率列表（GET_MIN/GET_MAX 与 SET_CUR 校验用）
     */
    [[nodiscard]] std::vector<std::uint32_t> supported_sample_rates(const AudioFormatInfo &format) const;
    /**
     * @brief 处理采样率控制（接口级与端点级共用）
     * @param setup Setup 包
     * @param out_data OUT 数据阶段
     * @param in_buffer IN 数据缓冲
     * @return 控制结果
     */
    ControlResult handle_sampling_freq_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                               std::span<std::uint8_t> in_buffer);

    /**
     * @brief 计算下一个等时包的字节数（残差累加）
     * @return 包字节数
     */
    std::size_t next_packet_bytes();

    /**
     * @brief 向目标缓冲填 PCM，不足填静音，并应用静音/音量
     * @param dst 目标缓冲
     * @param n 字节数
     */
    void fill_pcm(std::uint8_t *dst, std::size_t n);

    UacAudioControlHandler *ac_handler_ = nullptr;
    std::unique_ptr<AudioSource> source_;
    std::uint8_t iso_in_ep_ = 0;
    std::uint8_t endpoint_interval_ = 1;
    std::uint32_t interval_us_ = 1000;

    std::vector<std::uint8_t> class_descriptor_;
    std::vector<std::uint8_t> endpoint_descriptor_;

    bool streaming_ = false;
    // ISO IN 包调度参数，对齐内核 gadget u_audio.c：
    // 每包字节数 = 基准包长 + 残差累加溢出时补一帧，包长恒为帧大小整数倍
    //（样本交错结构不被切断），平均速率精确匹配采样率，非 8kHz 整数倍
    // 采样率（如 44100）也正确。采样率变化时由 update_packet_bytes() 重算
    std::size_t packet_framesize_ = 0;    // 一帧 PCM 字节数 = 声道数 × 样本字节
    std::size_t packet_base_ = 0;         // 基准包长 = 帧大小 × (采样率 × 间隔 / 1e6)
    std::size_t packet_residue_step_ = 0; // 每包累加的残差 = 帧大小 × (采样率 × 间隔 % 1e6)
    std::size_t packet_residue_acc_ = 0;  // 残差累加器（跨包/跨服务请求连续）
    std::atomic<std::uint32_t> bytes_per_second_{0};

    // 当前音频块引用 + 已消费偏移（跨服务请求连续流）；chunk_data_ 由 source
    // 持有，set_format 会重新分配内部缓冲，所以控制面与数据面共用 stream_mutex_
    const std::uint8_t *chunk_data_ = nullptr;
    std::size_t chunk_size_ = 0;
    std::size_t chunk_offset_ = 0;

    mutable std::mutex stream_mutex_;
};

/**
 * @brief UAC AudioStreaming 接口（扬声器方向，ISO OUT）
 *
 * 与麦克风方向对称：数据面消费主机发来的 PCM 写入 AudioSink，控制面
 * （采样率协商、类描述符）逻辑相同。AS General 的 bTerminalLink 指向 AC 的
 * Input Terminal（USB streaming），数据从该终端流入（对齐内核 f_uac1.c 的
 * as_out_header_desc 动态终端链接）。
 */
class USBIPDCPP_DEVICE_API UacAudioStreamingSinkHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造扬声器收流处理器
     * @param handle_interface 本处理器负责的接口（ISO OUT 端点地址取自 alt 1）
     * @param sink PCM 消费端
     * @param speed 设备总线速度
     */
    UacAudioStreamingSinkHandler(UsbInterface &handle_interface, std::unique_ptr<AudioSink> sink,
                                 UsbSpeed speed = UsbSpeed::Full);

    /**
     * @brief 创建 AudioStreaming 接口描述（alt 0 零带宽，alt 1 ISO OUT）
     * @param iso_out_ep ISO OUT 端点地址
     * @param max_packet_size 端点最大包长
     * @param speed 设备总线速度
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t iso_out_ep, std::uint16_t max_packet_size,
                                       UsbSpeed speed = UsbSpeed::Full);

    void set_ac_handler(UacAudioControlHandler *handler) {
        ac_handler_ = handler;
    }

    [[nodiscard]] AudioSink *get_sink() const noexcept {
        return sink_.get();
    }

    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;
    [[nodiscard]] std::size_t copy_class_specific_endpoint_descriptor(
            const UsbEndpoint &endpoint, std::span<std::uint8_t> out) const override;

    [[nodiscard]] bool class_specific_descriptor_in_all_alts() const override {
        return true;
    }
    [[nodiscard]] std::wstring interface_string_to_register() const override {
        return L"Usbipdcpp Speaker";
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;
    std::uint32_t on_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                             const IsoFrameInfo &frame) override;
    [[nodiscard]] std::chrono::microseconds iso_service_duration(std::uint8_t address,
                                                                 std::size_t bytes) const override;

    void on_connection() override;
    void on_disconnection() override;
    void on_configuration(std::uint8_t configuration) override;
    void on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) override;
    [[nodiscard]] std::error_code on_setup_interface_handlers() override;

private:
    void build_class_descriptor();

    /**
     * @brief 按 sink 当前格式刷新收流换算缓存（帧字节数等）
     */
    void update_format_cache();

    /**
     * @brief 处理采样率控制请求（GET_CUR/GET_MIN/GET_MAX/SET_CUR）
     *
     * 接口级与端点级入口共用：Linux snd-usb-audio 对 UAC1 的采样率控制发给
     * 端点（recipient=Endpoint、wIndex=端点地址）。
     * @param setup Setup 包
     * @param out_data OUT 数据阶段
     * @param in_buffer IN 数据缓冲
     * @return 控制结果
     */
    ControlResult handle_sampling_freq_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                               std::span<std::uint8_t> in_buffer);

    UacAudioControlHandler *ac_handler_ = nullptr;
    std::unique_ptr<AudioSink> sink_;
    std::uint8_t iso_out_ep_ = 0;
    std::uint8_t endpoint_interval_ = 1;

    std::vector<std::uint8_t> class_descriptor_;
    std::vector<std::uint8_t> endpoint_descriptor_;
    /// 收流暂存：先拷贝再应用音量，避免修改传输层给的只读缓冲。
    /// 等时传输不能反压（USB 2.0 §5.6.5），容量按单笔传输预算配置
    ByteAccumulator<config::transfer_payload_bytes> scratch_;
    bool streaming_ = false;
    std::atomic<std::uint32_t> bytes_per_second_{0};

    // 收流速率闭环：软件节拍下主机每次提交有固定开销（传输层
    // 完成→再提交的往返，实测 ~60µs），固定按数据时长延迟响应会让接收
    // 速率略低于消费速率，缓冲水位缓降导致周期性欠载（播放沙沙）。用墙钟
    // 窗口实测接收速率做反馈，修正响应延迟（负 = 提前响应），把接收速率
    // 锁到标称采样率。单位 µs，传输层线程读、数据面写，用原子量。
    mutable std::atomic<std::int64_t> pacing_delta_us_{0};
    /// 墙钟窗口：上一次统计时刻和累计字节，约 1 秒算一次接收速率；
    /// 只在 on_iso_out 持有 stream_mutex_ 时访问
    std::uint64_t pacing_stat_bytes_ = 0;
    std::int64_t pacing_stat_last_bytes_ = 0;
    std::int64_t pacing_stat_last_time_us_ = 0;

    mutable std::mutex stream_mutex_;
};

} // namespace usbipdcpp::device
