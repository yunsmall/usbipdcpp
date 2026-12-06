#include "usbipdcpp/device/UacFunction.h"

#include <algorithm>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"

namespace usbipdcpp::device {

namespace {

bool uses_high_speed_intervals(UsbSpeed speed) {
    return speed == UsbSpeed::High || speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus;
}

/// 高速等时端点 bInterval=4 → 每 1ms 一包；全速用 1（1ms）保持同样的包节奏
std::uint8_t iso_interval(UsbSpeed speed) {
    return uses_high_speed_intervals(speed) ? 4 : 1;
}

std::uint8_t interrupt_interval(UsbSpeed speed) {
    return uses_high_speed_intervals(speed) ? 4 : 1;
}

/// 按最高采样率帧向上取整预留等时包长。
///
/// 包调度（对齐内核 gadget u_audio.c）为“基准包长 + 残差溢出补一帧”：溢出包
/// 比基准大一帧，所以 wMaxPacketSize 必须按帧向上取整（帧大小 ×
/// ceil(max_rate/1000)）。非 1kHz 整数倍采样率（如 44100 单声道 =
/// 88.2 字节/ms → 88/90 字节包交替）下按字节取整会截断溢出包、切碎帧。
/// 必须用源实际支持格式的最大采样率：软失败降级格式（48000）可能不在命令行
/// 配置里，按命令行算端点会偏小，等时数据被截断。
std::uint16_t iso_packet_size(const std::vector<AudioFormatInfo> &formats, std::uint8_t channels) {
    if (formats.empty()) {
        return static_cast<std::uint16_t>(((48000 + 999) / 1000) * 2 * channels);
    }
    const auto fastest = std::max_element(formats.begin(), formats.end(),
                                          [](const AudioFormatInfo &a, const AudioFormatInfo &b) {
                                              return a.sample_rate < b.sample_rate;
                                          });
    const auto bytes_per_sample = std::max<std::size_t>(1, fastest->bits_per_sample / 8);
    const auto frames_per_ms = (static_cast<std::uint32_t>(fastest->sample_rate) + 999) / 1000;
    const auto packet = static_cast<std::size_t>(frames_per_ms) * bytes_per_sample * channels;
    return static_cast<std::uint16_t>(std::min<std::size_t>(packet, 0xFFFF));
}

std::vector<UsbInterface> make_uac_interfaces(UsbSpeed speed, std::uint16_t packet_size,
                                              const std::uint8_t ac_interrupt_in,
                                              const std::uint8_t as_iso_address,
                                              const std::uint8_t as_sync_type) {
    return {
            // AudioControl：中断 IN 端点用于状态通知。wMaxPacketSize=2 容纳
            // UAC1 状态字（bStatusType + bOriginator），bInterval 对齐内核
            // gadget f_uac1.c 的 ac_int_ep_desc（高速 4 → 1ms）
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOCONTROL,
                    .interface_protocol = 0x00,
                    .endpoints = {{UsbEndpoint{
                            .address = ac_interrupt_in,
                            .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                            .max_packet_size = 2,
                            .interval = interrupt_interval(speed),
                    }}},
            },
            // AudioStreaming：alt 0 零带宽，alt 1 ISO 端点
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOSTREAMING,
                    .interface_protocol = 0x00,
                    .endpoints = {{},
                                  {UsbEndpoint{
                                          .address = as_iso_address,
                                          .attributes = static_cast<std::uint8_t>(
                                                  static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                                  as_sync_type),
                                          .max_packet_size = packet_size,
                                          .interval = iso_interval(speed),
                                  }}},
            },
    };
}

std::optional<IadDesc> uac_interface_association() {
    // AC 接口声明 IAD，Windows usbccgp 按它归并 AC/AS。复合设备（如
    // UVC+UAC 一体摄像头）里 UAC 组没有 IAD 时 AC/AS 会被拆成两个独立
    // 功能分别启动，usbaudio.sys 凑不齐 AC+AS 组合而启动失败
    // （Windows 实测 CM_PROB_FAILED_START）；音频没有 UVC 那种
    // "interface collection" 子类概念，bFunctionSubClass 填 0
    return IadDesc::make(2, CC_AUDIO, 0, 0);
}

} // namespace

UacMicrophoneFunction::UacMicrophoneFunction(std::unique_ptr<AudioSource> source,
                                             UacDeviceConfig config,
                                             UacFunctionEndpointConfig endpoints) :
    source(std::move(source)), config(config), endpoints(endpoints) {
}

std::vector<UsbInterface> UacMicrophoneFunction::make_interfaces(UsbSpeed speed) const {
    std::vector<AudioFormatInfo> formats;
    std::uint8_t channels = config.channels;
    if (source) {
        formats = source->supported_formats();
        if (channels == 0) {
            channels = source->current_format().channels;
        }
    }
    if (channels == 0) {
        channels = 1;
    }
    // 同步类型用 Async：麦克风是 asynchronous source，采样率隐含在每帧
    // 样本数里（USB 2.0 §5.12.4.1），不需要 feedback endpoint。feedback
    // 只用于 asynchronous sink（OUT，主机→设备）或 adaptive source（IN）；
    // 内核 f_uac1.c 同样是 Async IN + Adaptive OUT、无 feedback。
    return make_uac_interfaces(speed, iso_packet_size(formats, channels), endpoints.ac_interrupt_in,
                               endpoints.as_iso, static_cast<std::uint8_t>(IsoSyncType::Async));
}

std::optional<IadDesc> UacMicrophoneFunction::interface_association() const {
    return uac_interface_association();
}

std::error_code UacMicrophoneFunction::configure_device_handler(VirtualDeviceHandler &handler) {
    // 麦克风 IN 推流需要按等时帧节奏发送：软件节拍下由设备级调度器限速，
    // 硬件节拍下由控制器 SOF 驱动（调度线程不会启动）
    handler.set_use_transfer_scheduler(true);
    return {};
}

std::error_code UacMicrophoneFunction::bind_interfaces(VirtualDeviceHandler &device_handler,
                                                       std::span<UsbInterface *> interfaces,
                                                       UsbSpeed speed) {
    (void) speed;
    if (!source) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto control = create_control_handler(*interfaces[0]);
    if (!control) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto streaming = create_streaming_handler(*interfaces[1]);
    if (!streaming) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    device_handler.bind_interface(*interfaces[0], control);
    device_handler.bind_interface(*interfaces[1], streaming);
    auto resolved = config;
    if (resolved.channels == 0) {
        resolved.channels = streaming->get_source()->current_format().channels;
    }
    control->set_config(resolved);
    streaming->set_ac_handler(control.get());
    control->set_as_handler(streaming.get());
    return {};
}

std::shared_ptr<UacAudioControlHandler>
UacMicrophoneFunction::create_control_handler(UsbInterface &interface) {
    return std::make_shared<UacAudioControlHandler>(interface);
}

std::shared_ptr<UacAudioStreamingSourceHandler>
UacMicrophoneFunction::create_streaming_handler(UsbInterface &interface) {
    return std::make_shared<UacAudioStreamingSourceHandler>(interface, std::move(source));
}

UacSpeakerFunction::UacSpeakerFunction(std::unique_ptr<AudioSink> sink, UacDeviceConfig config,
                                       UacSpeakerEndpointConfig endpoints) :
    sink(std::move(sink)), config(config), endpoints(endpoints) {
}

std::vector<UsbInterface> UacSpeakerFunction::make_interfaces(UsbSpeed speed) const {
    std::vector<AudioFormatInfo> formats;
    std::uint8_t channels = config.channels;
    if (sink) {
        formats = sink->supported_formats();
        if (channels == 0) {
            channels = sink->current_format().channels;
        }
    }
    if (channels == 0) {
        channels = 1;
    }
    // 扬声器方向：ISO OUT 端点用 Adaptive 同步类型（USB 2.0 Table 9-13），
    // 与麦克风 IN 的 Async 不同（对齐 examples/mock_speaker 与内核 f_uac1.c）。
    // Adaptive sink 的速率反馈隐含在数据流里（USB 2.0 §5.12.4.1），同样
    // 不需要 feedback endpoint。
    return make_uac_interfaces(speed, iso_packet_size(formats, channels), endpoints.ac_interrupt_in,
                               endpoints.as_iso, static_cast<std::uint8_t>(IsoSyncType::Adaptive));
}

std::optional<IadDesc> UacSpeakerFunction::interface_association() const {
    return uac_interface_association();
}

std::error_code UacSpeakerFunction::configure_device_handler(VirtualDeviceHandler &handler) {
    // 扬声器收流（OUT）在软件节拍下需要帧调度：立即回 RET 会让主机（usbip-win
    // vhci 的发送节奏被 RET 反馈驱动）以为管道随时空闲而超发（实测 5 倍速
    // 灌入），延迟响应把发送速率限制回 1 倍。硬件节拍下主机的发送节奏由
    // 控制器帧时钟决定，不启动调度线程；Linux vhci 按自己的帧时钟发不受影响
    handler.set_use_transfer_scheduler(true);
    return {};
}

std::error_code UacSpeakerFunction::bind_interfaces(VirtualDeviceHandler &device_handler,
                                                    std::span<UsbInterface *> interfaces,
                                                    UsbSpeed speed) {
    (void) speed;
    if (!sink) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto control = create_control_handler(*interfaces[0]);
    if (!control) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto streaming = create_streaming_handler(*interfaces[1]);
    if (!streaming) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    device_handler.bind_interface(*interfaces[0], control);
    device_handler.bind_interface(*interfaces[1], streaming);
    auto resolved = config;
    // 扬声器工厂强制 USB streaming 输入终端：AC 拓扑方向由 input_terminal_type
    // 决定，调用方漏传会生成麦克风拓扑（IT=mic/OT=USB streaming）配 OUT 数据
    // 端点，Windows usbaudio 启动失败
    resolved.input_terminal_type = TT_USB_STREAMING;
    if (resolved.channels == 0) {
        resolved.channels = streaming->get_sink()->current_format().channels;
    }
    control->set_config(resolved);
    streaming->set_ac_handler(control.get());
    control->set_as_handler(streaming.get());
    return {};
}

std::shared_ptr<UacAudioControlHandler>
UacSpeakerFunction::create_control_handler(UsbInterface &interface) {
    return std::make_shared<UacAudioControlHandler>(interface);
}

std::shared_ptr<UacAudioStreamingSinkHandler>
UacSpeakerFunction::create_streaming_handler(UsbInterface &interface) {
    return std::make_shared<UacAudioStreamingSinkHandler>(interface, std::move(sink));
}

std::unique_ptr<VirtualFunction> make_uac_microphone_function(std::unique_ptr<AudioSource> source,
                                                              UacDeviceConfig config,
                                                              UacFunctionEndpointConfig endpoints) {
    return std::make_unique<UacMicrophoneFunction>(std::move(source), config, endpoints);
}

std::unique_ptr<VirtualFunction> make_uac_speaker_function(std::unique_ptr<AudioSink> sink,
                                                           UacDeviceConfig config,
                                                           UacSpeakerEndpointConfig endpoints) {
    return std::make_unique<UacSpeakerFunction>(std::move(sink), config, endpoints);
}

} // namespace usbipdcpp::device
