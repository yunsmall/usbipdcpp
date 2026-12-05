#pragma once

#include <cstdint>
#include <vector>

#include "usbipdcpp/device/MSOSSimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"

using namespace usbipdcpp::device;

namespace usbipdcpp_test {

/// 暴露配置描述符构造，用于检查 IAD 在描述符里的实际位置和字段
class DescriptorProbeHandler : public usbipdcpp::device::MSOSSimpleVirtualDeviceHandler {
public:
    using MSOSSimpleVirtualDeviceHandler::MSOSSimpleVirtualDeviceHandler;

    usbipdcpp::data_type configuration_descriptor() {
        std::uint32_t status = 0;
        return get_configuration_descriptor(0x0409, 0xFFFF, &status);
    }
};

/// 固定格式的音频接收器桩，用于验证扬声器功能的端点计算
class StubAudioSink : public usbipdcpp::device::AudioSink {
public:
    explicit StubAudioSink(std::uint32_t sample_rate) :
        format{1, 16, sample_rate} {
    }

    std::vector<usbipdcpp::device::AudioFormatInfo> supported_formats() const override {
        return {format};
    }

    usbipdcpp::device::AudioFormatInfo current_format() const override {
        return format;
    }

    bool set_format(std::uint16_t, std::uint8_t, std::uint32_t) override {
        return true;
    }

    void write_pcm(const std::uint8_t *, std::size_t) override {
    }

private:
    usbipdcpp::device::AudioFormatInfo format;
};

} // namespace usbipdcpp_test
