#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/devices/UacHandler.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sources/AudioSource.h"

namespace usbipdcpp::device {

/// UAC 麦克风功能的端点参数（ISO IN，默认值对齐 examples/mock_audio）
struct UacFunctionEndpointConfig {
    std::uint8_t ac_interrupt_in = 0x82;
    std::uint8_t as_iso = 0x81;
};

/// UAC 扬声器功能的端点参数（ISO OUT，默认值对齐 examples/mock_speaker）
struct UacSpeakerEndpointConfig {
    std::uint8_t ac_interrupt_in = 0x82;
    std::uint8_t as_iso = 0x01;
};

/**
 * @brief UAC 麦克风功能（AudioControl + AudioStreaming IN）
 *
 * 音频源在 bind 时移交 AS handler，功能对象只能装配一次。
 */
class USBIPDCPP_DEVICE_API UacMicrophoneFunction : public VirtualFunction {
public:
    UacMicrophoneFunction(std::unique_ptr<AudioSource> source, UacDeviceConfig config = {},
                          UacFunctionEndpointConfig endpoints = {});

    UacMicrophoneFunction(const UacMicrophoneFunction &) = delete;
    UacMicrophoneFunction &operator=(const UacMicrophoneFunction &) = delete;
    UacMicrophoneFunction(UacMicrophoneFunction &&) = default;
    UacMicrophoneFunction &operator=(UacMicrophoneFunction &&) = default;

    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override;

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;

    [[nodiscard]] const char *name() const override {
        return "UAC Microphone";
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler, std::span<UsbInterface *> interfaces,
                                    UsbSpeed speed) override;

protected:
    [[nodiscard]] virtual std::shared_ptr<UacAudioControlHandler>
    create_control_handler(UsbInterface &interface, UsbSpeed speed);

    [[nodiscard]] virtual std::shared_ptr<UacAudioStreamingSourceHandler>
    create_streaming_handler(UsbInterface &interface, UsbSpeed speed);

private:
    std::unique_ptr<AudioSource> source;
    UacDeviceConfig config;
    UacFunctionEndpointConfig endpoints;
};

/**
 * @brief UAC 扬声器功能（AudioControl + AudioStreaming OUT）
 *
 * 音频接收器在 bind 时移交 AS handler，功能对象只能装配一次。
 */
class USBIPDCPP_DEVICE_API UacSpeakerFunction : public VirtualFunction {
public:
    UacSpeakerFunction(std::unique_ptr<AudioSink> sink, UacDeviceConfig config = {},
                       UacSpeakerEndpointConfig endpoints = {});

    UacSpeakerFunction(const UacSpeakerFunction &) = delete;
    UacSpeakerFunction &operator=(const UacSpeakerFunction &) = delete;
    UacSpeakerFunction(UacSpeakerFunction &&) = default;
    UacSpeakerFunction &operator=(UacSpeakerFunction &&) = default;

    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override;

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;

    [[nodiscard]] const char *name() const override {
        return "UAC Speaker";
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler, std::span<UsbInterface *> interfaces,
                                    UsbSpeed speed) override;

protected:
    [[nodiscard]] virtual std::shared_ptr<UacAudioControlHandler>
    create_control_handler(UsbInterface &interface, UsbSpeed speed);

    [[nodiscard]] virtual std::shared_ptr<UacAudioStreamingSinkHandler>
    create_streaming_handler(UsbInterface &interface, UsbSpeed speed);

private:
    std::unique_ptr<AudioSink> sink;
    UacDeviceConfig config;
    UacSpeakerEndpointConfig endpoints;
};

/**
 * @brief 创建 UAC 麦克风功能（工厂函数）
 * @param source PCM 源（生命周期移交给功能）
 * @param config 设备配置
 * @param endpoints 端点参数
 * @return 功能对象
 */
USBIPDCPP_DEVICE_API std::unique_ptr<VirtualFunction>
make_uac_microphone_function(std::unique_ptr<AudioSource> source, UacDeviceConfig config = {},
                             UacFunctionEndpointConfig endpoints = {});

/**
 * @brief 创建 UAC 扬声器功能（工厂函数）
 * @param sink PCM 消费端（生命周期移交给功能）
 * @param config 设备配置
 * @param endpoints 端点参数
 * @return 功能对象
 */
USBIPDCPP_DEVICE_API std::unique_ptr<VirtualFunction>
make_uac_speaker_function(std::unique_ptr<AudioSink> sink, UacDeviceConfig config = {},
                          UacSpeakerEndpointConfig endpoints = {});

} // namespace usbipdcpp::device
