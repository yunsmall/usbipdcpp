//  UAC 测试：AC 拓扑/Feature Unit、采样率协商、ISO 数据面与软件节拍。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/UacConstants.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sources/AudioSource.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/devices/UacHandler.h"
#include "usbipdcpp/device/functions/UacFunction.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

namespace {

class MockSource final : public AudioSource {
public:
    MockSource() {
        formats_ = {{1, 16, 48000}, {1, 16, 44100}, {2, 16, 48000}};
        current_ = formats_.front();
        pcm_.resize(4096);
        for (std::size_t i = 0; i + 1 < pcm_.size(); i += 2) {
            pcm_[i] = 0x11;
            pcm_[i + 1] = 0x22;
        }
    }

    std::vector<AudioFormatInfo> supported_formats() const override {
        return formats_;
    }

    AudioFormatInfo current_format() const override {
        return current_;
    }

    bool set_format(std::uint16_t channels, std::uint8_t bits, std::uint32_t rate) override {
        for (const auto &format: formats_) {
            if (format.channels == channels && format.bits_per_sample == bits && format.sample_rate == rate) {
                current_ = format;
                ++set_format_calls;
                return true;
            }
        }
        return false;
    }

    bool get_chunk(AudioChunk &chunk) override {
        chunk.data = pcm_.data();
        chunk.size = pcm_.size();
        ++get_chunk_calls;
        return true;
    }

    std::vector<AudioFormatInfo> formats_;
    AudioFormatInfo current_{};
    std::vector<std::uint8_t> pcm_;
    int set_format_calls = 0;
    int get_chunk_calls = 0;
};

class MockSink final : public AudioSink {
public:
    MockSink() {
        formats_ = {{1, 16, 48000}, {2, 16, 48000}};
        current_ = formats_.front();
    }

    std::vector<AudioFormatInfo> supported_formats() const override {
        return formats_;
    }

    AudioFormatInfo current_format() const override {
        return current_;
    }

    bool set_format(std::uint16_t channels, std::uint8_t bits, std::uint32_t rate) override {
        for (const auto &format: formats_) {
            if (format.channels == channels && format.bits_per_sample == bits && format.sample_rate == rate) {
                current_ = format;
                return true;
            }
        }
        return false;
    }

    void write_pcm(const std::uint8_t *data, std::size_t size) override {
        received.insert(received.end(), data, data + size);
    }

    void reset() override {
        received.clear();
    }

    std::vector<AudioFormatInfo> formats_;
    AudioFormatInfo current_{};
    std::vector<std::uint8_t> received;
};

void set_configuration(DeviceHandler &core) {
    const SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    ASSERT_EQ(core.control(setup, {}, {}).action, ControlAction::Handled);
}

void set_alt(DeviceHandler &core, std::uint8_t interface_number, std::uint8_t alt) {
    const SetupPacket setup{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = alt,
            .index = interface_number,
            .length = 0,
    };
    ASSERT_EQ(core.control(setup, {}, {}).action, ControlAction::Handled);
}

ControlResult class_control(DeviceHandler &core, std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                            std::uint16_t index, std::span<const std::uint8_t> out = {},
                            std::span<std::uint8_t> in = {}) {
    const SetupPacket setup{
            .request_type = request_type,
            .request = request,
            .value = value,
            .index = index,
            .length = static_cast<std::uint16_t>(out.empty() ? in.size() : out.size()),
    };
    return core.control(setup, out, in);
}

struct SourceFixture {
    UsbDevice device = make_device();
    std::unique_ptr<MockSource> source_owner = std::make_unique<MockSource>();
    MockSource *source = source_owner.get();
    UacAudioControlHandler control{device.interfaces[0], UsbSpeed::Full};
    UacAudioStreamingSourceHandler streaming{device.interfaces[1], std::move(source_owner), UsbSpeed::Full};
    std::unique_ptr<DeviceHandler> core;

    static UsbDevice make_device() {
        auto created = UsbDevice::make(
                "1-1", 0x1234, 0x5678,
                {UacAudioControlHandler::make_interface(0x82, UsbSpeed::Full),
                 UacAudioStreamingSourceHandler::make_interface(0x81, 200, UsbSpeed::Full)},
                1, 1, 0x01, {}, UsbSpeed::Full, {0, 1, 0}, 0x00, 0x00, 1, 1);
        created->assign_interface_numbers();
        return *created;
    }

    SourceFixture() {
        control.set_interface_number(0);
        streaming.set_interface_number(1);
        control.set_config(UacDeviceConfig{.channels = 1});
        control.set_as_handler(&streaming);
        streaming.set_ac_handler(&control);
        core = std::make_unique<DeviceHandler>(device);
        core->bind_interface(0, test_support::non_owning(control));
        core->bind_interface(1, test_support::non_owning(streaming));
        EXPECT_FALSE(core->setup_interface_handlers());
        set_configuration(*core);
        set_alt(*core, 1, 1);
    }
};

struct SinkFixture {
    UsbDevice device = make_device();
    std::unique_ptr<MockSink> sink_owner = std::make_unique<MockSink>();
    MockSink *sink = sink_owner.get();
    UacAudioControlHandler control{device.interfaces[0], UsbSpeed::Full};
    UacAudioStreamingSinkHandler streaming{device.interfaces[1], std::move(sink_owner), UsbSpeed::Full};
    std::unique_ptr<DeviceHandler> core;

    static UsbDevice make_device() {
        auto created = UsbDevice::make(
                "1-1", 0x1234, 0x5678,
                {UacAudioControlHandler::make_interface(0x82, UsbSpeed::Full),
                 UacAudioStreamingSinkHandler::make_interface(0x01, 200, UsbSpeed::Full)},
                1, 1, 0x01, {}, UsbSpeed::Full, {0, 1, 0}, 0x00, 0x00, 1, 1);
        created->assign_interface_numbers();
        return *created;
    }

    SinkFixture() {
        control.set_interface_number(0);
        streaming.set_interface_number(1);
        control.set_config(UacDeviceConfig{
                .input_terminal_type = TT_USB_STREAMING,
                .channels = 1,
        });
        control.set_as_handler(&streaming);
        streaming.set_ac_handler(&control);
        core = std::make_unique<DeviceHandler>(device);
        core->bind_interface(0, test_support::non_owning(control));
        core->bind_interface(1, test_support::non_owning(streaming));
        EXPECT_FALSE(core->setup_interface_handlers());
        set_configuration(*core);
        set_alt(*core, 1, 1);
    }
};

} // namespace

TEST(Uac, ControlDescriptorTopology) {
    SourceFixture f;
    std::array<std::uint8_t, 255> descriptor_buffer{};
    const auto descriptor_length = f.control.copy_class_specific_descriptor(descriptor_buffer);
    std::span<const std::uint8_t> descriptor(descriptor_buffer.data(), descriptor_length);
    ASSERT_EQ(descriptor.size(), 39u); // Header9 + IT12 + FU9 + OT9（单声道）
    EXPECT_EQ(descriptor[2], AC_DESC_HEADER);
    EXPECT_EQ(descriptor[9 + 2], AC_DESC_INPUT_TERMINAL);
    EXPECT_EQ(descriptor[9 + 12 + 2], AC_DESC_FEATURE_UNIT);
    EXPECT_EQ(descriptor[9 + 12 + 9 + 2], AC_DESC_OUTPUT_TERMINAL);
    // AC Header 的 baInterfaceNr 指向 AS 接口 1
    EXPECT_EQ(descriptor[8], 1);

    const auto iad = f.control.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, CC_AUDIO);
}

TEST(Uac, ClassDescriptorGetDescriptorDispatch) {
    SourceFixture f;
    std::array<std::uint8_t, 64> buffer{};
    const SetupPacket setup{
            .request_type = 0x81, // IN | Standard | Interface
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(CS_INTERFACE << 8),
            .index = 1,
            .length = buffer.size(),
    };
    const auto result = f.core->control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    std::array<std::uint8_t, 255> class_descriptor_buffer{};
    const auto class_descriptor_length =
            f.streaming.copy_class_specific_descriptor(class_descriptor_buffer);
    EXPECT_EQ(result.length, class_descriptor_length);
    EXPECT_EQ(buffer[2], AS_DESC_GENERAL);
}

TEST(Uac, MuteAndVolumeControls) {
    SourceFixture f;
    std::array<std::uint8_t, 2> buffer{};

    auto result = class_control(*f.core, 0xA1, GET_CUR, FU_MUTE_CONTROL << 8, UAC_ENTITY_FEATURE_UNIT << 8, {},
                                buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 0);

    const std::array<std::uint8_t, 1> mute_on{1};
    EXPECT_EQ(class_control(*f.core, 0x21, SET_CUR, FU_MUTE_CONTROL << 8, UAC_ENTITY_FEATURE_UNIT << 8, mute_on)
                      .action,
              ControlAction::Handled);
    EXPECT_TRUE(f.control.is_muted());

    // FU 状态变化经 AC 中断端点通知（2 字节 UAC1 状态字）
    std::array<std::uint8_t, 2> status{};
    const auto notification = f.core->read_in(0x82, status);
    ASSERT_EQ(notification.status, InStatus::Data);
    EXPECT_EQ(notification.length, 2u);
    EXPECT_NE(status[0] & UAC1_STATUS_TYPE_IRQ_PENDING, 0);

    result = class_control(*f.core, 0xA1, GET_MIN, FU_VOLUME_CONTROL << 8, UAC_ENTITY_FEATURE_UNIT << 8, {},
                           buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(static_cast<std::int16_t>(buffer[0] | (buffer[1] << 8)), -0x2A00);

    result = class_control(*f.core, 0xA1, GET_MAX, FU_VOLUME_CONTROL << 8, UAC_ENTITY_FEATURE_UNIT << 8, {},
                           buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(static_cast<std::int16_t>(buffer[0] | (buffer[1] << 8)), 0);
}

TEST(Uac, SamplingFrequencyNegotiation) {
    SourceFixture f;
    std::array<std::uint8_t, 3> buffer{};

    auto result = class_control(*f.core, 0xA1, GET_CUR, AS_SAMPLING_FREQ_CONTROL << 8, 1, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(static_cast<std::uint32_t>(buffer[0] | (buffer[1] << 8) | (buffer[2] << 16)), 48000u);

    // Linux 会把采样率请求发给端点而不是接口
    result = class_control(*f.core, 0xA2, GET_MIN, AS_SAMPLING_FREQ_CONTROL << 8, 0x81, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(static_cast<std::uint32_t>(buffer[0] | (buffer[1] << 8) | (buffer[2] << 16)), 44100u);

    const std::array<std::uint8_t, 3> requested{0x80, 0xAC, 0x00}; // 44100
    EXPECT_EQ(class_control(*f.core, 0x21, SET_CUR, AS_SAMPLING_FREQ_CONTROL << 8, 1, requested).action,
              ControlAction::Handled);
    EXPECT_EQ(f.source->current_.sample_rate, 44100u);
    EXPECT_EQ(f.source->set_format_calls, 1);
}

TEST(Uac, SamplingFrequencyWithoutSupportedRatesStalls) {
    // supported_formats 为空时 GET_MIN/GET_MAX/SET_CUR 不能解引用空区间
    SourceFixture source;
    source.source->formats_.clear();
    std::array<std::uint8_t, 3> buffer{};
    EXPECT_EQ(class_control(*source.core, 0xA2, GET_MIN, AS_SAMPLING_FREQ_CONTROL << 8, 0x81, {}, buffer).action,
              ControlAction::Stall);
    EXPECT_EQ(class_control(*source.core, 0xA2, GET_MAX, AS_SAMPLING_FREQ_CONTROL << 8, 0x81, {}, buffer).action,
              ControlAction::Stall);
    const std::array<std::uint8_t, 3> rate{0x80, 0xBB, 0x00};
    EXPECT_EQ(class_control(*source.core, 0x22, SET_CUR, AS_SAMPLING_FREQ_CONTROL << 8, 0x81, rate).action,
              ControlAction::Stall);

    SinkFixture sink;
    sink.sink->formats_.clear();
    EXPECT_EQ(class_control(*sink.core, 0xA2, GET_MIN, AS_SAMPLING_FREQ_CONTROL << 8, 0x01, {}, buffer).action,
              ControlAction::Stall);
    EXPECT_EQ(class_control(*sink.core, 0xA2, GET_MAX, AS_SAMPLING_FREQ_CONTROL << 8, 0x01, {}, buffer).action,
              ControlAction::Stall);
    EXPECT_EQ(class_control(*sink.core, 0x22, SET_CUR, AS_SAMPLING_FREQ_CONTROL << 8, 0x01, rate).action,
              ControlAction::Stall);
}

TEST(Uac, IsochInProducesPacketsAndSilenceWhenMuted) {
    SourceFixture f;
    std::array<std::uint8_t, 200> packet{};
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 4, .length = packet.size()};

    const auto result = f.core->read_iso_in(0x81, packet, frame);
    EXPECT_EQ(result.length, 96u); // 48kHz × 16bit × 1ch × 1ms
    EXPECT_EQ(result.status, 0u);
    EXPECT_EQ(packet[0], 0x11);
    EXPECT_EQ(packet[1], 0x22);

    const auto duration = f.core->iso_service_duration(0x81, 96);
    EXPECT_EQ(duration.count(), 1000);

    const std::array<std::uint8_t, 1> mute_on{1};
    ASSERT_EQ(class_control(*f.core, 0x21, SET_CUR, FU_MUTE_CONTROL << 8, UAC_ENTITY_FEATURE_UNIT << 8, mute_on)
                      .action,
              ControlAction::Handled);
    std::array<std::uint8_t, 200> muted{};
    const auto muted_result = f.core->read_iso_in(0x81, muted, frame);
    EXPECT_EQ(muted_result.length, 96u);
    EXPECT_TRUE(std::all_of(muted.begin(), muted.begin() + 96, [](std::uint8_t b) { return b == 0; }));
}

TEST(Uac, VolumeControlScalesMicrophonePcm) {
    SourceFixture f;
    // -12dB（1/256 dB 单位），作用到 ISO IN 的 16 位样本
    constexpr std::int16_t target_db = -0x0C00;
    const std::array<std::uint8_t, 2> volume{
            static_cast<std::uint8_t>(target_db & 0xFF),
            static_cast<std::uint8_t>((target_db >> 8) & 0xFF),
    };
    ASSERT_EQ(class_control(*f.core, 0x21, SET_CUR, FU_VOLUME_CONTROL << 8,
                            UAC_ENTITY_FEATURE_UNIT << 8, volume)
                      .action,
              ControlAction::Handled);

    std::array<std::uint8_t, 200> packet{};
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 4, .length = packet.size()};
    const auto result = f.core->read_iso_in(0x81, packet, frame);
    ASSERT_EQ(result.length, 96u);

    const auto linear = std::pow(10.0, (target_db / 256.0) / 20.0);
    const auto gain = static_cast<std::int32_t>(linear * 65536.0 + 0.5);
    const auto input = static_cast<std::int16_t>(0x11 | (0x22 << 8));
    const auto expected = static_cast<std::int16_t>((input * gain) >> 16);
    const auto got = static_cast<std::int16_t>(packet[0] | (packet[1] << 8));
    EXPECT_NE(got, input); // 确实缩放了
    EXPECT_EQ(got, expected);
}

TEST(Uac, IsochOutBeforeAltOneIsDropped) {
    // alt 0 是零带宽：端点未启用时写 ISO OUT 不能进 sink
    UsbDevice device = SinkFixture::make_device();
    std::unique_ptr<MockSink> sink_owner = std::make_unique<MockSink>();
    MockSink *sink = sink_owner.get();
    UacAudioControlHandler control{device.interfaces[0], UsbSpeed::Full};
    UacAudioStreamingSinkHandler streaming{device.interfaces[1], std::move(sink_owner), UsbSpeed::Full};
    control.set_interface_number(0);
    streaming.set_interface_number(1);
    control.set_config(UacDeviceConfig{.input_terminal_type = TT_USB_STREAMING, .channels = 1});
    control.set_as_handler(&streaming);
    streaming.set_ac_handler(&control);
    DeviceHandler core(device);
    core.bind_interface(0, test_support::non_owning(control));
    core.bind_interface(1, test_support::non_owning(streaming));
    ASSERT_FALSE(core.setup_interface_handlers());
    set_configuration(core);

    const std::array<std::uint8_t, 96> payload{1, 2, 3, 4};
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 1, .length = payload.size()};
    core.write_iso_out(0x01, payload, frame);
    EXPECT_TRUE(sink->received.empty());
}

TEST(Uac, SwitchingBackToAltZeroStopsStreaming) {
    SinkFixture f;
    const std::array<std::uint8_t, 96> payload{1, 2, 3, 4};
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 1, .length = payload.size()};

    set_alt(*f.core, 1, 0);
    f.sink->received.clear();
    f.core->write_iso_out(0x01, payload, frame);
    EXPECT_TRUE(f.sink->received.empty());

    set_alt(*f.core, 1, 1);
    f.core->write_iso_out(0x01, payload, frame);
    EXPECT_EQ(f.sink->received.size(), payload.size());
}

TEST(Uac, IsochOutWritesSink) {
    SinkFixture f;
    const std::array<std::uint8_t, 96> payload{1, 2, 3, 4};
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 1, .length = payload.size()};
    f.core->write_iso_out(0x01, payload, frame);
    ASSERT_EQ(f.sink->received.size(), payload.size());
    EXPECT_EQ(f.sink->received[0], 1);
    EXPECT_EQ(f.sink->received[3], 4);

    // 软件节拍按 48kHz/16bit/单声道换算：96 字节 = 1ms
    EXPECT_EQ(f.core->iso_service_duration(0x01, 96).count(), 1000);

    const std::array<std::uint8_t, 1> mute_on{1};
    ASSERT_EQ(class_control(*f.core, 0x21, SET_CUR, FU_MUTE_CONTROL << 8, UAC_ENTITY_FEATURE_UNIT << 8, mute_on)
                      .action,
              ControlAction::Handled);
    f.sink->received.clear();
    f.core->write_iso_out(0x01, payload, frame);
    ASSERT_EQ(f.sink->received.size(), payload.size());
    EXPECT_TRUE(std::all_of(f.sink->received.begin(), f.sink->received.end(),
                            [](std::uint8_t b) { return b == 0; }));
}

TEST(Uac, IsochOutOversizeFrameIsDroppedInFixedBuild) {
    SinkFixture f;
    // 等时传输没有握手，不能反压（USB 2.0 §5.6.5）：超过暂存预算只能丢帧
    const std::size_t size = config::device_runtime_no_heap ? config::transfer_payload_bytes + 2 : 8192;
    std::vector<std::uint8_t> payload(size, 0x5A);
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 1,
                       .length = static_cast<std::uint32_t>(payload.size())};
    f.core->write_iso_out(0x01, payload, frame);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_TRUE(f.sink->received.empty());
    }
    else {
        EXPECT_EQ(f.sink->received.size(), payload.size());
    }
}

// ==================== 功能装配 ====================

TEST(UacMicrophoneFunction, InterfaceTemplatesUseAsyncInAndFrameAlignedPacket) {
    UacMicrophoneFunction function(std::make_unique<MockSource>());
    auto interfaces = function.make_interfaces(UsbSpeed::High);
    ASSERT_EQ(interfaces.size(), 2u);
    EXPECT_EQ(interfaces[0].interface_class, 0x01);    // Audio
    EXPECT_EQ(interfaces[0].interface_subclass, 0x01); // AudioControl
    ASSERT_EQ(interfaces[1].endpoints.size(), 2u);     // alt 0 空 + alt 1 数据
    const auto &iso = interfaces[1].endpoints[1].at(0);
    EXPECT_EQ(iso.address, 0x81);
    EXPECT_EQ(iso.attributes,
              static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                      static_cast<std::uint8_t>(IsoSyncType::Async));
    // 48000Hz、16bit、单声道：ceil(48)×2×1 = 96
    EXPECT_EQ(iso.max_packet_size, 96);
    EXPECT_EQ(iso.interval, 4); // 高速 4 → 1ms

    const auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x01);
}

TEST(UacMicrophoneFunction, BuilderBindsControlAndStreamingHandlers) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5682)
                         .set_speed(UsbSpeed::High)
                         .add(make_uac_microphone_function(std::make_unique<MockSource>()))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2u);
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device.handler);
    ASSERT_NE(bridge, nullptr);
    auto *core = dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
    ASSERT_NE(core, nullptr);
    EXPECT_NE(dynamic_cast<UacAudioControlHandler *>(core->interface_handler(0)), nullptr);
    EXPECT_NE(dynamic_cast<UacAudioStreamingSourceHandler *>(core->interface_handler(1)), nullptr);

    const auto iad = core->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->iFunction, core->interface_handler(0)->get_string_interface_value());
}

TEST(UacSpeakerFunction, InterfaceTemplatesUseAdaptiveOutAndFrameAlignedPacket) {
    // MockSink 只支持 48000：ceil(48)=48，48×2=96
    UacSpeakerFunction function(std::make_unique<MockSink>());
    auto interfaces = function.make_interfaces(UsbSpeed::High);
    ASSERT_EQ(interfaces.size(), 2u);
    ASSERT_EQ(interfaces[1].endpoints.size(), 2u);
    const auto &iso = interfaces[1].endpoints[1].at(0);
    EXPECT_EQ(iso.address, 0x01); // OUT
    EXPECT_EQ(iso.attributes,
              static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                      static_cast<std::uint8_t>(IsoSyncType::Adaptive));
    EXPECT_EQ(iso.max_packet_size, 96);

    const auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x01);
}

TEST(UacSpeakerFunction, BuilderBindsSinkHandler) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5683)
                         .set_speed(UsbSpeed::High)
                         .add(make_uac_speaker_function(std::make_unique<MockSink>()))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2u);
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device.handler);
    ASSERT_NE(bridge, nullptr);
    auto *core = dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
    ASSERT_NE(core, nullptr);
    EXPECT_NE(dynamic_cast<UacAudioControlHandler *>(core->interface_handler(0)), nullptr);
    EXPECT_NE(dynamic_cast<UacAudioStreamingSinkHandler *>(core->interface_handler(1)), nullptr);
}
