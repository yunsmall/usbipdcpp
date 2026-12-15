#include "usbipdcpp/device/devices/UacHandler.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp::device {

using namespace usbipdcpp::device;

namespace {

bool high_speed_intervals(UsbSpeed speed) {
    return speed == UsbSpeed::High || speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus;
}

std::uint8_t iso_interval(UsbSpeed speed) {
    // High/Super：bInterval=4 → 2^(4-1)×125µs = 1ms；Full：1ms
    return high_speed_intervals(speed) ? 4 : 1;
}

std::uint32_t interval_us(UsbSpeed speed, std::uint8_t interval) {
    // 包间隔由等时端点 bInterval 与设备速度决定（USB 2.0 §9.6.6）：
    // High/Super 2^(bInterval-1)×125µs，Full bInterval×1ms。UAC 设备可以
    // 跑在全速，不能固定按每秒 1000 包算，否则全速下数据速率只有标称的 1/4
    if (!high_speed_intervals(speed)) {
        return static_cast<std::uint32_t>(interval) * 1000;
    }
    return (1u << (interval - 1)) * 125u;
}

std::vector<std::uint32_t> collect_rates(const std::vector<AudioFormatInfo> &formats,
                                         const AudioFormatInfo &current) {
    std::vector<std::uint32_t> rates;
    for (const auto &format: formats) {
        if (format.channels == current.channels && format.bits_per_sample == current.bits_per_sample) {
            rates.push_back(format.sample_rate);
        }
    }
    std::sort(rates.begin(), rates.end());
    rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
    return rates;
}

std::uint32_t bytes_per_second(const AudioFormatInfo &format) {
    return static_cast<std::uint32_t>(format.sample_rate) * format.channels * (format.bits_per_sample / 8);
}

void put_le24(std::uint8_t *out, std::uint32_t value) {
    out[0] = static_cast<std::uint8_t>(value & 0xFF);
    out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
    out[2] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
}

std::size_t copy_prefix(std::span<const std::uint8_t> descriptor, std::span<std::uint8_t> out) {
    const auto length = std::min(out.size(), descriptor.size());
    std::copy_n(descriptor.begin(), length, out.begin());
    return length;
}

} // namespace

// ==================== AudioControl ====================

UacAudioControlHandler::UacAudioControlHandler(UsbInterface &handle_interface, UsbSpeed speed) :
    VirtualInterfaceHandler(handle_interface), interrupt_in_ep_(interface_endpoint(handle_interface, 0, 0).address),
    interrupt_interval_(iso_interval(speed)) {
    build_class_descriptor();
}

UsbInterface UacAudioControlHandler::make_interface(std::uint8_t interrupt_in_ep, UsbSpeed speed) {
    return UsbInterface{
            .interface_class = CC_AUDIO,
            .interface_subclass = SC_AUDIOCONTROL,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = interrupt_in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                .max_packet_size = 2,
                                .interval = iso_interval(speed)},
            }},
            .interface_string = L"Usbipdcpp Audio Control",
    };
}

std::optional<IadDesc> UacAudioControlHandler::interface_association() const {
    // AC/AS 必须作为一个功能归并，Windows usbccgp 按 IAD 组合
    return IadDesc::make(2, CC_AUDIO, 0, 0);
}

void UacAudioControlHandler::set_config(const UacDeviceConfig &config) {
    config_ = config;
    // Feature Unit 的 bControlSize 固定 1 字节，声道数只支持 1（单声道）或
    // 2（立体声）；其他值会让 bmaControls 数组长度与描述符声明不一致
    if (config_.channels != 1 && config_.channels != 2) {
        config_.channels = 1;
    }
    std::lock_guard lock(mutex_);
    build_class_descriptor();
}

void UacAudioControlHandler::set_as_handler(VirtualInterfaceHandler *handler) {
    as_handler_ = handler;
    std::lock_guard lock(mutex_);
    build_class_descriptor();
}

std::uint8_t UacAudioControlHandler::as_interface_number() const {
    // 装配顺序不确定时（DeviceHandler 构造前）回退到常见的 1
    return as_handler_ != nullptr ? static_cast<std::uint8_t>(as_handler_->get_interface().interface_number)
                                  : static_cast<std::uint8_t>(1);
}

void UacAudioControlHandler::build_class_descriptor() {
    // UAC 1.0 拓扑：麦克风 IT(MIC) → FU → OT(USB streaming)；扬声器
    // IT(USB streaming) → FU → OT(Speaker)。方向由 input_terminal_type 判断：
    // 数据从 USB 流入（IT=TT_USB_STREAMING）即扬声器（对齐内核 gadget
    // f_uac1.c 的 usb_out_it_desc / io_out_ot_desc）
    const bool speaker = config_.input_terminal_type == TT_USB_STREAMING;
    const auto as_number = as_interface_number();
    // Feature Unit bmaControls 含 ch+1 项：master + 每个逻辑通道，所有声道
    // 共享同一组控制位。描述符长度：Header(9) + Input Terminal(12) +
    // Feature Unit(7+ch+1) + Output Terminal(9)
    const auto fu_length =
            static_cast<std::uint8_t>(AC_FEATURE_UNIT_FIXED_LEN + config_.channels + 1);

    // bmaControls 位：D0 = Mute，D1 = Volume
    std::uint8_t controls = 0;
    if (config_.feature_unit_mute) {
        controls |= 0x01;
    }
    if (config_.feature_unit_volume) {
        controls |= 0x02;
    }

    data_type descriptor;
    // AC Header 的 baInterfaceNr 是音频流（AS）接口号；复合设备里 AC 不一定
    // 从接口 0 起，必须由 set_as_handler 关联后取实际接口号，硬编码会让驱动
    // 找不到 AS 接口。wTotalLength 先占位，构建完回填。
    AcHeaderDesc{AC_HEADER_LEN, CS_INTERFACE, AC_DESC_HEADER, UAC_BCD_1_00, 0x00, 0x01, as_number}
            .append_to(descriptor);

    const auto channel_config = config_.channels == 2 ? CHANNEL_CONFIG_STEREO : CHANNEL_CONFIG_MONO;
    // Input Terminal：麦克风方向类型来自配置（默认麦克风），扬声器方向为
    // USB streaming（数据从 USB 流入）；bNrChannels + wChannelConfig 描述
    // 声道布局（单声道/立体声）
    AcInputTerminalDesc{AC_INPUT_TERMINAL_LEN, CS_INTERFACE, AC_DESC_INPUT_TERMINAL, UAC_ENTITY_INPUT_TERMINAL,
                        config_.input_terminal_type, 0x00, config_.channels, channel_config, 0x00, 0x00}
            .append_to(descriptor);

    // Feature Unit：bSourceID 指 Input Terminal，bControlSize=1，bmaControls
    // 数组长度 ch+1（master + 每声道）
    AcFeatureUnitHead{fu_length, CS_INTERFACE, AC_DESC_FEATURE_UNIT, UAC_ENTITY_FEATURE_UNIT,
                      UAC_ENTITY_INPUT_TERMINAL, 0x01}
            .append_to(descriptor, controls, config_.channels);

    // Output Terminal：bSourceID 指 Feature Unit；麦克风方向输出到 USB
    // streaming（数据从这里进 USB），扬声器方向输出到配置的终端类型
    const auto output_type = speaker ? config_.output_terminal_type : TT_USB_STREAMING;
    AcOutputTerminalDesc{AC_OUTPUT_TERMINAL_LEN, CS_INTERFACE, AC_DESC_OUTPUT_TERMINAL,
                         UAC_ENTITY_OUTPUT_TERMINAL, output_type, 0x00, UAC_ENTITY_FEATURE_UNIT, 0x00}
            .append_to(descriptor);

    // 回填 AC Header 的 wTotalLength（offset 5-6）为描述符实际总长
    descriptor[5] = static_cast<std::uint8_t>(descriptor.size() & 0xFF);
    descriptor[6] = static_cast<std::uint8_t>((descriptor.size() >> 8) & 0xFF);
    class_descriptor_ = std::move(descriptor);
}

std::size_t UacAudioControlHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    std::lock_guard lock(mutex_);
    (void) copy_prefix(class_descriptor_, out);
    return class_descriptor_.size();
}

InResult UacAudioControlHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    if (address != interrupt_in_ep_) {
        return InResult::no_data();
    }
    std::lock_guard lock(mutex_);
    // 中断端点的负载是 2 字节 UAC1 状态字：低字节 bit0 = IRQ pending、bits1-2
    // = 改动来源，高字节 = entity ID。没有状态变化时 NAK
    if (!has_pending_status_) {
        return InResult::no_data();
    }
    const auto length = std::min(buffer.size(), pending_status_.size());
    std::copy_n(pending_status_.begin(), length, buffer.begin());
    has_pending_status_ = false;
    return InResult::data(length);
}

void UacAudioControlHandler::send_ac_status(std::uint16_t status) {
    // 无挂起的中断 IN 时先缓存，主机下一次轮询立即拿到（对齐内核 f_uac1
    // audio_notify 的缓冲语义）；状态事件低频，单个槽位足够
    {
        std::lock_guard lock(mutex_);
        pending_status_[0] = static_cast<std::uint8_t>(status & 0xFF);
        pending_status_[1] = static_cast<std::uint8_t>((status >> 8) & 0xFF);
        has_pending_status_ = true;
    }
    notify_in_ready(interrupt_in_ep_);
}

ControlResult UacAudioControlHandler::on_control(const SetupPacket &setup,
                                                 std::span<const std::uint8_t> out_data,
                                                 std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class) ||
        setup.calc_recipient() != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
        return ControlResult::stall();
    }

    // UAC 1.0 §5.2.3：wValue 高字节是控制选择器，低字节是声道号
    // （master=0）；wIndex 高字节是 entity ID
    const auto entity = static_cast<std::uint8_t>(setup.index >> 8);
    const auto selector = static_cast<std::uint8_t>(setup.value >> 8);

    // Input/Output Terminal 没有可控制属性；ACK 空数据避免主机 STALL
    // （同 UVC 对 IT/OT 的做法）
    if (entity == UAC_ENTITY_INPUT_TERMINAL || entity == UAC_ENTITY_OUTPUT_TERMINAL) {
        return ControlResult::handled();
    }
    if (entity != UAC_ENTITY_FEATURE_UNIT) {
        return ControlResult::stall();
    }

    auto write_i16 = [&](std::int16_t value) -> ControlResult {
        if (in_buffer.size() < 2) {
            return ControlResult::stall();
        }
        in_buffer[0] = static_cast<std::uint8_t>(value & 0xFF);
        in_buffer[1] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
        return ControlResult::data_in(2);
    };

    switch (selector) {
        case FU_MUTE_CONTROL:
            if (!config_.feature_unit_mute) {
                return ControlResult::stall();
            }
            switch (setup.request) {
                case GET_CUR:
                    if (in_buffer.empty()) {
                        return ControlResult::stall();
                    }
                    in_buffer[0] = muted_.load(std::memory_order_relaxed) ? 1 : 0;
                    return ControlResult::data_in(1);
                case SET_CUR: {
                    if (!out_data.empty()) {
                        const bool new_mute = out_data[0] != 0;
                        if (new_mute != muted_.load(std::memory_order_relaxed)) {
                            muted_.store(new_mute, std::memory_order_relaxed);
                            // 状态变化经 AC 中断端点推送（对齐内核
                            // u_audio_mute_put 的 notify）
                            send_ac_status(static_cast<std::uint16_t>(
                                    UAC1_STATUS_TYPE_IRQ_PENDING | UAC1_STATUS_TYPE_ORIG_AUDIO_CONTROL_IF) |
                                           (static_cast<std::uint16_t>(UAC_ENTITY_FEATURE_UNIT) << 8));
                        }
                    }
                    return ControlResult::handled();
                }
                default:
                    return ControlResult::stall();
            }

        case FU_VOLUME_CONTROL:
            if (!config_.feature_unit_volume) {
                return ControlResult::stall();
            }
            // 音量单位是 1/256 dB（UAC 1.0 §5.2.3.2.3.1），GET_DEF 为 0dB，
            // 步进 1dB
            switch (setup.request) {
                case GET_CUR:
                    return write_i16(volume_db_.load(std::memory_order_relaxed));
                case GET_MIN:
                    return write_i16(config_.volume_min_db256);
                case GET_MAX:
                    return write_i16(config_.volume_max_db256);
                case GET_DEF:
                    return write_i16(0);
                case GET_RES:
                    return write_i16(0x0100); // 1dB 步进
                case SET_CUR: {
                    if (out_data.size() >= 2) {
                        const auto raw = static_cast<std::int16_t>(out_data[0] | (out_data[1] << 8));
                        // 主机可能发送超出声明范围的值：钳位到配置的音量范围，
                        // 避免线性增益溢出或静音阈值被绕过
                        const auto clamped = std::clamp(raw, config_.volume_min_db256, config_.volume_max_db256);
                        if (clamped != volume_db_.load(std::memory_order_relaxed)) {
                            volume_db_.store(clamped, std::memory_order_relaxed);
                            // Q16 线性增益：10^(dB/20)；低于 -120dB 视为静音
                            double linear = std::pow(10.0, (clamped / 256.0) / 20.0);
                            if (clamped <= -0x7800) {
                                linear = 0.0;
                            }
                            gain_q16_.store(static_cast<std::uint32_t>(linear * 65536.0 + 0.5),
                                            std::memory_order_relaxed);
                            // 状态变化经 AC 中断端点推送（对齐内核
                            // u_audio_volume_put 的 notify）
                            send_ac_status(static_cast<std::uint16_t>(
                                    UAC1_STATUS_TYPE_IRQ_PENDING | UAC1_STATUS_TYPE_ORIG_AUDIO_CONTROL_IF) |
                                           (static_cast<std::uint16_t>(UAC_ENTITY_FEATURE_UNIT) << 8));
                        }
                    }
                    return ControlResult::handled();
                }
                default:
                    return ControlResult::stall();
            }

        default:
            return ControlResult::stall();
    }
}

std::error_code UacAudioControlHandler::on_setup_interface_handlers() {
    std::lock_guard lock(mutex_);
    build_class_descriptor();
    return {};
}

void UacAudioControlHandler::on_connection() {
    std::lock_guard lock(mutex_);
    has_pending_status_ = false;
}

void UacAudioControlHandler::on_disconnection() {
    std::lock_guard lock(mutex_);
    has_pending_status_ = false;
}

// ==================== AudioStreaming Source ====================

UacAudioStreamingSourceHandler::UacAudioStreamingSourceHandler(UsbInterface &handle_interface,
                                                               std::unique_ptr<AudioSource> source, UsbSpeed speed) :
    // alt 0 是零带宽设置，ISO 端点在 alt 1（UAC 1.0 §3.7.2）
    VirtualInterfaceHandler(handle_interface), source_(std::move(source)),
    iso_in_ep_(interface_endpoint(handle_interface, 1, 0).address), endpoint_interval_(iso_interval(speed)),
    interval_us_(interval_us(speed, endpoint_interval_)) {
    // 按初始格式（采样率 × 包间隔）计算包调度参数；SET_CUR 改变采样率后
    // 由 update_packet_bytes() 重算
    update_packet_bytes();
    build_class_descriptor();
    endpoint_descriptor_.clear();
    // UAC 1.0 §4.6.1.2：AS 的 ISO 音频数据端点需要 class-specific endpoint
    // 描述符，bmAttributes 的 SamplingFreqControl 位是 snd-usb-audio 发起
    // 采样率 SET_CUR 协商的前提。
    // 标准端点描述符保持 7 字节：audio10.pdf Table 4-20 要求 9 字节，但
    // usbip-win2 的 Udecx.sys 按 7 字节解析配置描述符，9 字节会让后续描述符
    // 错位、Windows 枚举失败。7 字节实测可用，勿改。
    AsEpGeneralDesc{AS_EP_DESC_GENERAL_LEN, CS_ENDPOINT, AS_EP_DESC_GENERAL, AS_EP_ATTR_SAMPLING_FREQ, 0x00, 0x00}
            .append_to(endpoint_descriptor_);
}

UsbInterface UacAudioStreamingSourceHandler::make_interface(std::uint8_t iso_in_ep,
                                                            std::uint16_t max_packet_size, UsbSpeed speed) {
    return UsbInterface{
            .interface_class = CC_AUDIO,
            .interface_subclass = SC_AUDIOSTREAMING,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {
                    {},
                    {UsbEndpoint{.address = iso_in_ep,
                                 .attributes = static_cast<std::uint8_t>(
                                         static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                         static_cast<std::uint8_t>(IsoSyncType::Async)),
                                 .max_packet_size = max_packet_size,
                                 .interval = iso_interval(speed)}},
            },
            .interface_string = L"Usbipdcpp Microphone",
    };
}

void UacAudioStreamingSourceHandler::update_packet_bytes() {
    // 每包样本数 = 采样率 × 包间隔（分母 1e6 是 µs）；整数部分作为基准
    // 包长，余数折算成帧数逐包累加。包长恒为帧大小整数倍（样本交错结构
    // 不被切断），平均速率精确等于采样率，非 8kHz 整数倍（如 44100）也正确。
    // 算法对齐内核 gadget u_audio.c 的 u_audio_iso_complete PLAYBACK 分支。
    const auto format = source_->current_format();
    packet_framesize_ = static_cast<std::size_t>(format.channels) * (format.bits_per_sample / 8);
    const auto frames_scaled = static_cast<std::uint64_t>(format.sample_rate) * interval_us_;
    packet_base_ = packet_framesize_ * static_cast<std::size_t>(frames_scaled / 1'000'000);
    packet_residue_step_ = packet_framesize_ * static_cast<std::size_t>(frames_scaled % 1'000'000);
    packet_residue_acc_ = 0;
    bytes_per_second_.store(bytes_per_second(format), std::memory_order_relaxed);
}

std::vector<std::uint32_t>
UacAudioStreamingSourceHandler::supported_sample_rates(const AudioFormatInfo &format) const {
    return collect_rates(source_->supported_formats(), format);
}

void UacAudioStreamingSourceHandler::build_class_descriptor() {
    const auto format = source_->current_format();
    auto rates = supported_sample_rates(format);
    if (rates.empty()) {
        // UAC 1.0 §4.3.2.5：bSamFreqType=0 表示连续采样率，后面必须跟两个
        // 3 字节 tSamFreq（min/max）；空列表会生成缺字段的 8 字节描述符，
        // 主机解析越界。回退为只报当前采样率（离散 1 项），与 set_format
        // 实际能接受的值一致
        SPDLOG_WARN("UAC AS 描述符：当前格式没有支持的采样率，回退为当前值 {}", format.sample_rate);
        rates.push_back(format.sample_rate);
    }

    data_type descriptor;
    // AS General 的 bTerminalLink 指向 AC 的 Output Terminal（USB streaming）
    AsGeneralDesc{AS_GENERAL_LEN, CS_INTERFACE, AS_DESC_GENERAL, UAC_ENTITY_OUTPUT_TERMINAL, 0x01,
                  AUDIO_FORMAT_PCM}
            .append_to(descriptor);
    // Format Type I：16 位 PCM，采样率列表来自 source（UAC 1.0 允许最多 255 个）
    AsFormatTypeIHead{static_cast<std::uint8_t>(AS_FORMAT_TYPE_I_BASE_LEN + rates.size() * AS_SAMFREQ_ENTRY_LEN),
                      CS_INTERFACE, AS_DESC_FORMAT_TYPE, 0x01, static_cast<std::uint8_t>(format.channels), 0x02,
                      static_cast<std::uint8_t>(format.bits_per_sample), static_cast<std::uint8_t>(rates.size())}
            .append_to(descriptor, rates);
    class_descriptor_ = std::move(descriptor);
}

std::size_t UacAudioStreamingSourceHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    std::lock_guard lock(stream_mutex_);
    (void) copy_prefix(class_descriptor_, out);
    return class_descriptor_.size();
}

std::size_t UacAudioStreamingSourceHandler::copy_class_specific_endpoint_descriptor(
        const UsbEndpoint &endpoint, std::span<std::uint8_t> out) const {
    if ((endpoint.attributes & 0x03) == static_cast<std::uint8_t>(EndpointAttributes::Isochronous)) {
        (void) copy_prefix(endpoint_descriptor_, out);
        return endpoint_descriptor_.size();
    }
    return 0;
}

ControlResult UacAudioStreamingSourceHandler::on_control(const SetupPacket &setup,
                                                         std::span<const std::uint8_t> out_data,
                                                         std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class)) {
        return ControlResult::stall();
    }
    // 接口级请求的 wIndex 高字节是 entity；端点级请求的 wIndex 就是端点地址。
    // Linux snd-usb-audio 对 UAC1 的采样率控制发给端点（recipient=Endpoint，
    // wIndex=端点地址），而不是接口——UAC 1.0 允许这种实现差异，两个入口都
    // 必须处理
    if (setup.calc_recipient() == static_cast<std::uint8_t>(RequestRecipient::Interface) &&
        (setup.index >> 8) != 0) {
        return ControlResult::stall();
    }
    if ((setup.value >> 8) != AS_SAMPLING_FREQ_CONTROL) {
        return ControlResult::stall();
    }
    return handle_sampling_freq_control(setup, out_data, in_buffer);
}

ControlResult UacAudioStreamingSourceHandler::handle_sampling_freq_control(
        const SetupPacket &setup, std::span<const std::uint8_t> out_data, std::span<std::uint8_t> in_buffer) {
    // 与数据面互斥：SET_CUR 的 set_format 会重新分配 source 内部缓冲，
    // 不能与 fill_pcm 正在用的 chunk 指针并发（否则 UAF）
    std::lock_guard lock(stream_mutex_);
    const auto format = source_->current_format();

    auto write_rate = [&](std::uint32_t rate) -> ControlResult {
        if (in_buffer.size() < 3) {
            return ControlResult::stall();
        }
        put_le24(in_buffer.data(), rate);
        return ControlResult::data_in(3);
    };

    switch (setup.request) {
        case GET_CUR:
            return write_rate(format.sample_rate);
        case GET_MIN:
        case GET_MAX: {
            const auto rates = supported_sample_rates(format);
            // source 可能没在当前声道/位深下报任何采样率，此时 front()/back()
            // 是 UB，按不支持请求 STALL
            if (rates.empty()) {
                return ControlResult::stall();
            }
            return write_rate(setup.request == GET_MIN ? rates.front() : rates.back());
        }
        case SET_CUR: {
            if (out_data.size() < 3) {
                return ControlResult::stall();
            }
            const auto requested =
                    static_cast<std::uint32_t>(out_data[0] | (out_data[1] << 8) | (out_data[2] << 16));
            auto rates = supported_sample_rates(format);
            if (rates.empty()) {
                return ControlResult::stall();
            }
            // UAC 1.0 §5.2.3.2.3.1：离散采样率端点收到不支持的值时四舍五入
            // 到最近的支持值；min_element 对空区间返回 end()，上面已挡掉
            const auto nearest = *std::min_element(
                    rates.begin(), rates.end(), [requested](std::uint32_t a, std::uint32_t b) {
                        return std::abs(static_cast<std::int64_t>(a) - requested) <
                               std::abs(static_cast<std::int64_t>(b) - requested);
                    });
            if (!source_->set_format(format.channels, format.bits_per_sample, nearest)) {
                return ControlResult::stall();
            }
            chunk_data_ = nullptr;
            chunk_size_ = 0;
            chunk_offset_ = 0;
            update_packet_bytes();
            build_class_descriptor();
            return ControlResult::handled();
        }
        default:
            return ControlResult::stall();
    }
}

std::size_t UacAudioStreamingSourceHandler::next_packet_bytes() {
    // 残差累加够 1e6（一个整帧的缩放分母）时补一帧，包长恒为帧大小整数倍。
    // 非 1kHz 整数倍采样率（如 44100）下每 ms 88.2 字节由 88/90 字节包交替实现；
    // 短包合法（CS_ENDPOINT bmAttributes D7=0，MaxPacketsOnly 未置位）
    packet_residue_acc_ += packet_residue_step_;
    auto bytes = packet_base_;
    if (packet_residue_acc_ >= packet_framesize_ * 1'000'000) {
        bytes += packet_framesize_;
        packet_residue_acc_ -= packet_framesize_ * 1'000'000;
    }
    return bytes;
}

void UacAudioStreamingSourceHandler::fill_pcm(std::uint8_t *dst, std::size_t n) {
    // 静音直接填 0（对齐麦克风 fill_pcm 的增益处理）
    if (ac_handler_ != nullptr && ac_handler_->is_muted()) {
        std::memset(dst, 0, n);
        return;
    }
    const auto scale = ac_handler_ != nullptr ? ac_handler_->volume_scale_q16() : 65536;

    while (n > 0) {
        if (chunk_offset_ >= chunk_size_) {
            AudioChunk chunk;
            if (!source_->get_chunk(chunk)) {
                // 源无数据：剩余填静音，不能把未初始化内存发给主机
                std::memset(dst, 0, n);
                return;
            }
            chunk_data_ = chunk.data;
            chunk_size_ = chunk.size;
            chunk_offset_ = 0;
        }
        const auto take = std::min(n, chunk_size_ - chunk_offset_);
        if (scale == 65536) {
            // 0dB 快路径：直接拷贝
            std::memcpy(dst, chunk_data_ + chunk_offset_, take);
        }
        else if (scale == 0) {
            std::memset(dst, 0, take);
        }
        else {
            // 逐样本 Q16 缩放（16 位有符号小端）。chunk 游标与主机给的 ISO
            // offset 都可能让地址不对齐，用 memcpy 读写避免未对齐的 int16_t
            // 访问（x86 容忍，ARM/ESP32 会 fault）
            for (std::size_t i = 0; i + 1 < take; i += 2) {
                std::int16_t sample = 0;
                std::memcpy(&sample, chunk_data_ + chunk_offset_ + i, sizeof(sample));
                const auto scaled = static_cast<std::int16_t>((static_cast<std::int32_t>(sample) * scale) >> 16);
                std::memcpy(dst + i, &scaled, sizeof(scaled));
            }
        }
        dst += take;
        chunk_offset_ += take;
        n -= take;
    }
}

IsoInResult UacAudioStreamingSourceHandler::on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                                                      const IsoFrameInfo &frame) {
    (void) frame;
    if (address != iso_in_ep_) {
        return {};
    }
    std::lock_guard lock(stream_mutex_);
    if (!streaming_ || buffer.empty()) {
        return {0, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE)};
    }
    // 每包字节数由残差累加算法逐包计算；限速不在数据面做，交给
    // iso_service_duration 推迟应答完成时刻
    const auto want = std::min(buffer.size(), next_packet_bytes());
    fill_pcm(buffer.data(), want);
    return {want, 0};
}

std::chrono::microseconds UacAudioStreamingSourceHandler::iso_service_duration(std::uint8_t address,
                                                                              std::size_t bytes) const {
    (void) address;
    // 音频必须精确节流：服务时长 = 数据量对应的音频时长，传输层完成本次
    // 服务后才提交下一笔等时请求，完成节奏因此恒等于采样率。立即应答会让
    // 主机“完成→再提交”循环失去节流，实测超发上百倍
    const auto rate = bytes_per_second_.load(std::memory_order_relaxed);
    if (rate == 0 || bytes == 0) {
        return {};
    }
    return std::chrono::microseconds(static_cast<std::int64_t>(bytes) * 1'000'000 /
                                     static_cast<std::int64_t>(rate));
}

std::error_code UacAudioStreamingSourceHandler::on_setup_interface_handlers() {
    std::lock_guard lock(stream_mutex_);
    build_class_descriptor();
    return {};
}

void UacAudioStreamingSourceHandler::on_connection() {
    std::lock_guard lock(stream_mutex_);
    // 会话资源复位：旧连接的 chunk 游标不能带进新流，否则新主机从半块
    // 数据开始放音
    streaming_ = false;
    chunk_data_ = nullptr;
    chunk_size_ = 0;
    chunk_offset_ = 0;
}

void UacAudioStreamingSourceHandler::on_disconnection() {
    std::lock_guard lock(stream_mutex_);
    streaming_ = false;
    chunk_data_ = nullptr;
    chunk_size_ = 0;
    chunk_offset_ = 0;
}

void UacAudioStreamingSourceHandler::on_configuration(std::uint8_t configuration) {
    (void) configuration;
    std::lock_guard lock(stream_mutex_);
    // USB 2.0 §9.1.1.5：SET_CONFIGURATION 把接口复位到 alt 0。
    // 每个标准请求只有一个钩子，配置变化走这里。旧流的块游标和残差不能
    // 带进新配置
    streaming_ = false;
    chunk_data_ = nullptr;
    chunk_size_ = 0;
    chunk_offset_ = 0;
    packet_residue_acc_ = 0;
}

void UacAudioStreamingSourceHandler::on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    (void) interface_number;
    std::lock_guard lock(stream_mutex_);
    // alt 1 开流、alt 0 零带宽停流。已排队的等时请求不在设备层主动取消：
    // 停流时的取消由传输层处理，取消前已服务的数据本来就是这次流的合法数据，
    // 设备层主动丢弃反而会造成状态不一致
    streaming_ = alternate_setting == 1;
    if (streaming_) {
        // 重新开始拉数据，保证流起点干净（对齐 gadget 的 uac_pcm_open 重置）
        chunk_offset_ = 0;
        packet_residue_acc_ = 0;
    }
}

// ==================== AudioStreaming Sink ====================

UacAudioStreamingSinkHandler::UacAudioStreamingSinkHandler(UsbInterface &handle_interface,
                                                           std::unique_ptr<AudioSink> sink, UsbSpeed speed) :
    // alt 0 是零带宽设置，ISO 端点在 alt 1（UAC 1.0 §3.7.2）
    VirtualInterfaceHandler(handle_interface), sink_(std::move(sink)),
    iso_out_ep_(interface_endpoint(handle_interface, 1, 0).address), endpoint_interval_(iso_interval(speed)) {
    update_format_cache();
    build_class_descriptor();
    endpoint_descriptor_.clear();
    // UAC 1.0 §4.6.1.2：AS 的 ISO 音频数据端点需要 class-specific endpoint
    // 描述符，bmAttributes 的 SamplingFreqControl 位是 snd-usb-audio 发起
    // 采样率 SET_CUR 协商的前提。
    // 标准端点描述符保持 7 字节：audio10.pdf Table 4-20 要求 9 字节，但
    // usbip-win2 的 Udecx.sys 按 7 字节解析配置描述符，9 字节会让后续描述符
    // 错位、Windows 枚举失败。7 字节实测可用，勿改。
    AsEpGeneralDesc{AS_EP_DESC_GENERAL_LEN, CS_ENDPOINT, AS_EP_DESC_GENERAL, AS_EP_ATTR_SAMPLING_FREQ, 0x00, 0x00}
            .append_to(endpoint_descriptor_);
    (void) interval_us(speed, endpoint_interval_);
}

UsbInterface UacAudioStreamingSinkHandler::make_interface(std::uint8_t iso_out_ep,
                                                          std::uint16_t max_packet_size, UsbSpeed speed) {
    return UsbInterface{
            .interface_class = CC_AUDIO,
            .interface_subclass = SC_AUDIOSTREAMING,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {
                    {},
                    {UsbEndpoint{.address = iso_out_ep,
                                 .attributes = static_cast<std::uint8_t>(
                                         static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                         static_cast<std::uint8_t>(IsoSyncType::Adaptive)),
                                 .max_packet_size = max_packet_size,
                                 .interval = iso_interval(speed)}},
            },
            .interface_string = L"Usbipdcpp Speaker",
    };
}

void UacAudioStreamingSinkHandler::update_format_cache() {
    bytes_per_second_.store(bytes_per_second(sink_->current_format()), std::memory_order_relaxed);
}

void UacAudioStreamingSinkHandler::build_class_descriptor() {
    const auto format = sink_->current_format();
    auto rates = collect_rates(sink_->supported_formats(), format);
    if (rates.empty()) {
        // 同 Source：bSamFreqType=0 必须跟 min/max，空列表会生成不完整描述符；
        // 回退为只报当前采样率（离散 1 项）
        SPDLOG_WARN("UAC AS 描述符：当前格式没有支持的采样率，回退为当前值 {}", format.sample_rate);
        rates.push_back(format.sample_rate);
    }

    data_type descriptor;
    // AS General 的 bTerminalLink 指向 AC 的 Input Terminal（USB streaming）：
    // 扬声器方向数据从该终端流入（对齐内核 gadget f_uac1.c 的
    // as_out_header_desc 动态终端链接）
    AsGeneralDesc{AS_GENERAL_LEN, CS_INTERFACE, AS_DESC_GENERAL, UAC_ENTITY_INPUT_TERMINAL, 0x01,
                  AUDIO_FORMAT_PCM}
            .append_to(descriptor);
    // Format Type I：16 位 PCM，采样率列表来自 sink（UAC 1.0 允许最多 255 个）
    AsFormatTypeIHead{static_cast<std::uint8_t>(AS_FORMAT_TYPE_I_BASE_LEN + rates.size() * AS_SAMFREQ_ENTRY_LEN),
                      CS_INTERFACE, AS_DESC_FORMAT_TYPE, 0x01, static_cast<std::uint8_t>(format.channels), 0x02,
                      static_cast<std::uint8_t>(format.bits_per_sample), static_cast<std::uint8_t>(rates.size())}
            .append_to(descriptor, rates);
    class_descriptor_ = std::move(descriptor);
}

std::size_t UacAudioStreamingSinkHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    std::lock_guard lock(stream_mutex_);
    (void) copy_prefix(class_descriptor_, out);
    return class_descriptor_.size();
}

std::size_t UacAudioStreamingSinkHandler::copy_class_specific_endpoint_descriptor(
        const UsbEndpoint &endpoint, std::span<std::uint8_t> out) const {
    if ((endpoint.attributes & 0x03) == static_cast<std::uint8_t>(EndpointAttributes::Isochronous)) {
        (void) copy_prefix(endpoint_descriptor_, out);
        return endpoint_descriptor_.size();
    }
    return 0;
}

ControlResult UacAudioStreamingSinkHandler::on_control(const SetupPacket &setup,
                                                       std::span<const std::uint8_t> out_data,
                                                       std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class)) {
        return ControlResult::stall();
    }
    // 与 Source 方向相同：接口级请求 wIndex 高字节是 entity（AS 固定 0），
    // 端点级请求 wIndex 就是端点地址。Linux snd-usb-audio 对 UAC1 的采样率
    // 控制发给端点，两个入口都必须处理
    if (setup.calc_recipient() == static_cast<std::uint8_t>(RequestRecipient::Interface) &&
        (setup.index >> 8) != 0) {
        return ControlResult::stall();
    }
    if ((setup.value >> 8) != AS_SAMPLING_FREQ_CONTROL) {
        return ControlResult::stall();
    }
    return handle_sampling_freq_control(setup, out_data, in_buffer);
}

ControlResult UacAudioStreamingSinkHandler::handle_sampling_freq_control(
        const SetupPacket &setup, std::span<const std::uint8_t> out_data, std::span<std::uint8_t> in_buffer) {
    // 与数据面互斥：set_format 可能重配 sink 内部缓冲，不能与 write_pcm 并发
    //（AudioSink 实现不要求线程安全）
    std::lock_guard lock(stream_mutex_);
    const auto format = sink_->current_format();

    auto write_rate = [&](std::uint32_t rate) -> ControlResult {
        if (in_buffer.size() < 3) {
            return ControlResult::stall();
        }
        put_le24(in_buffer.data(), rate);
        return ControlResult::data_in(3);
    };

    switch (setup.request) {
        case GET_CUR:
            return write_rate(format.sample_rate);
        case GET_MIN:
        case GET_MAX: {
            const auto rates = collect_rates(sink_->supported_formats(), format);
            // supported_formats 可能为空或当前组合无匹配项，front()/back()
            // 会是 UB，按不支持请求 STALL
            if (rates.empty()) {
                return ControlResult::stall();
            }
            return write_rate(setup.request == GET_MIN ? rates.front() : rates.back());
        }
        case SET_CUR: {
            if (out_data.size() < 3) {
                return ControlResult::stall();
            }
            const auto requested =
                    static_cast<std::uint32_t>(out_data[0] | (out_data[1] << 8) | (out_data[2] << 16));
            auto rates = collect_rates(sink_->supported_formats(), format);
            if (rates.empty()) {
                return ControlResult::stall();
            }
            // UAC 1.0 §5.2.3.2.3.1：离散采样率端点收到不支持的值时四舍五入
            // 到最近的支持值；min_element 对空区间返回 end()，上面已挡掉
            const auto nearest = *std::min_element(
                    rates.begin(), rates.end(), [requested](std::uint32_t a, std::uint32_t b) {
                        return std::abs(static_cast<std::int64_t>(a) - requested) <
                               std::abs(static_cast<std::int64_t>(b) - requested);
                    });
            if (!sink_->set_format(format.channels, format.bits_per_sample, nearest)) {
                return ControlResult::stall();
            }
            update_format_cache();
            build_class_descriptor();
            // 采样率/帧大小变化后闭环窗口重新起算，旧窗口的速率和新格式
            // 不可比；修正量也清零，从标称时长重新收敛
            pacing_delta_us_.store(0, std::memory_order_relaxed);
            pacing_stat_bytes_ = 0;
            pacing_stat_last_bytes_ = 0;
            pacing_stat_last_time_us_ = 0;
            return ControlResult::handled();
        }
        default:
            return ControlResult::stall();
    }
}

std::uint32_t UacAudioStreamingSinkHandler::on_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                                                       const IsoFrameInfo &frame) {
    (void) frame;
    if (address != iso_out_ep_ || data.empty()) {
        return 0;
    }
    std::lock_guard lock(stream_mutex_);
    if (!streaming_) {
        return 0;
    }
    // 应用 AC 音量控制（mute/volume）——对齐麦克风 fill_pcm 的增益处理。
    // Windows 音量滑块走 FU 的 SET_CUR，音量状态在 AC handler，收流侧不应用
    // 则调节无效。改之前先拷到 scratch_，避免改传输层给的只读缓冲。
    // 等时传输没有握手、不能 NAK（USB 2.0 §5.6.5）；零堆暂存放不下整笔时
    // 只能丢这一帧，返回 0 让主机按包状态看到错误
    if (!scratch_.try_resize(data.size())) {
        return 0;
    }
    std::copy(data.begin(), data.end(), scratch_.data().begin());

    if (ac_handler_ != nullptr && ac_handler_->is_muted()) {
        std::fill(scratch_.data().begin(), scratch_.data().end(), 0);
    }
    else if (ac_handler_ != nullptr) {
        const auto scale = ac_handler_->volume_scale_q16();
        if (scale != 65536) {
            // 只处理完整采样；用字节运算拼/拆 16 位小端样本，避免未对齐
            // int16_t 访问（x86 容忍，ARM/ESP32 会 fault）
            auto samples_data = scratch_.data();
            const auto samples = samples_data.size() / 2 * 2;
            for (std::size_t i = 0; i < samples; i += 2) {
                auto sample = static_cast<std::int32_t>(
                        static_cast<std::int16_t>(samples_data[i] | (samples_data[i + 1] << 8)));
                sample = (sample * static_cast<std::int32_t>(scale)) >> 16;
                samples_data[i] = static_cast<std::uint8_t>(sample & 0xFF);
                samples_data[i + 1] = static_cast<std::uint8_t>((sample >> 8) & 0xFF);
            }
        }
    }
    sink_->write_pcm(scratch_.data().data(), scratch_.size());

    // 收流速率闭环：用约 1 秒的墙钟窗口测接收速率，反馈修正
    // iso_service_duration。不能用请求到达间隔（USB/IP 池机制下请求突发
    // 到达，间隔法窗口边界误差会把速率高估 ~1%，闭环误判已收敛导致持续
    // 欠载），也不能用瞬时水位（回调相位偏差把修正量推死限幅）。
    pacing_stat_bytes_ += data.size();
    const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
    if (pacing_stat_last_time_us_ == 0) {
        // 第一个窗口只取时间/字节基准；从 epoch 起算会把速率算成 0
        pacing_stat_last_time_us_ = now_us;
        pacing_stat_last_bytes_ = static_cast<std::int64_t>(pacing_stat_bytes_);
    }
    else if (now_us - pacing_stat_last_time_us_ >= 1'000'000) {
        const auto format = sink_->current_format();
        const auto frame_bytes =
                static_cast<std::int64_t>(format.bits_per_sample / 8) * format.channels;
        const auto time_delta = now_us - pacing_stat_last_time_us_;
        const auto bytes_delta = static_cast<std::int64_t>(pacing_stat_bytes_ - pacing_stat_last_bytes_);
        if (frame_bytes > 0 && time_delta > 0) {
            const auto measured_hz = bytes_delta * 1'000'000 / time_delta / frame_bytes;
            const auto target_hz = static_cast<std::int64_t>(format.sample_rate);
            // 1% 速率差 → 每轮修正约 50µs；限幅 ±600µs（±6%），防网络
            // 尖峰把响应延迟打飞
            auto delta = pacing_delta_us_.load(std::memory_order_relaxed) +
                         (measured_hz - target_hz) * 50 / 1000;
            delta = std::clamp<std::int64_t>(delta, -600, 600);
            pacing_delta_us_.store(delta, std::memory_order_relaxed);
        }
        pacing_stat_last_bytes_ = static_cast<std::int64_t>(pacing_stat_bytes_);
        pacing_stat_last_time_us_ = now_us;
    }
    return 0;
}

std::chrono::microseconds UacAudioStreamingSinkHandler::iso_service_duration(std::uint8_t address,
                                                                            std::size_t bytes) const {
    (void) address;
    // 与 Source 对称：应答延迟 = 数据量对应的音频时长 + 收流速率闭环修正，
    // 完成节奏恒等于主机数据速率（对齐真实自适应 OUT 端点的跟随行为）。
    // 立即应答会让主机 5 倍速灌入，消费跟不上被迫丢数据 → 播放快进/断续
    const auto rate = bytes_per_second_.load(std::memory_order_relaxed);
    if (rate == 0 || bytes == 0) {
        return {};
    }
    const auto base = static_cast<std::int64_t>(bytes) * 1'000'000 / static_cast<std::int64_t>(rate);
    const auto corrected = base + pacing_delta_us_.load(std::memory_order_relaxed);
    return std::chrono::microseconds(std::max<std::int64_t>(corrected, 0));
}

std::error_code UacAudioStreamingSinkHandler::on_setup_interface_handlers() {
    std::lock_guard lock(stream_mutex_);
    build_class_descriptor();
    return {};
}

void UacAudioStreamingSinkHandler::on_connection() {
    std::lock_guard lock(stream_mutex_);
    // 清空 sink 内部缓冲：上一个客户端没播完的数据不能拼进新流
    streaming_ = false;
    sink_->reset();
    // 闭环状态从零开始：新连接的水位/节奏与上次无关，时间基准留到第一个
    // 窗口再取当前时刻（从 epoch 起算会把接收速率算成 0）
    pacing_delta_us_.store(0, std::memory_order_relaxed);
    pacing_stat_bytes_ = 0;
    pacing_stat_last_bytes_ = 0;
    pacing_stat_last_time_us_ = 0;
}

void UacAudioStreamingSinkHandler::on_disconnection() {
    std::lock_guard lock(stream_mutex_);
    streaming_ = false;
    sink_->reset();
    pacing_delta_us_.store(0, std::memory_order_relaxed);
    pacing_stat_bytes_ = 0;
    pacing_stat_last_bytes_ = 0;
    pacing_stat_last_time_us_ = 0;
}

void UacAudioStreamingSinkHandler::on_configuration(std::uint8_t configuration) {
    (void) configuration;
    std::lock_guard lock(stream_mutex_);
    // 同麦克风方向：配置复位到 alt 0 即停流。已收到的数据不在这里清，
    // 新流由 SET_INTERFACE(alt 1) 的 on_alt_setting 重新清空并按新格式起算
    streaming_ = false;
}

void UacAudioStreamingSinkHandler::on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    (void) interface_number;
    std::lock_guard lock(stream_mutex_);
    // alt 1 开流、alt 0 停流。已排队的等时请求不主动丢：停流前收到的数据
    // 本来就是这次流的合法数据，取消由传输层处理
    streaming_ = alternate_setting == 1;
    if (streaming_) {
        // 清空缓冲，保证新流起点干净（对齐 gadget 的 uac_pcm_open）；闭环
        // 窗口也重新起算，停流期间的长间隔不能算进接收速率
        sink_->reset();
        pacing_stat_bytes_ = 0;
        pacing_stat_last_bytes_ = 0;
        pacing_stat_last_time_us_ = 0;
    }
}

} // namespace usbipdcpp::device
