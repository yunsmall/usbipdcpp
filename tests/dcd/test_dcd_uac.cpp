// UAC 麦克风/扬声器在 DCD 传输层上的集成测试：端点事件直接进入
// DeviceHandler，ISO IN/OUT 按每帧一个包收发。

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/functions/UacFunction.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

struct RecordingSink final : public AudioSink {
    std::vector<AudioFormatInfo> supported_formats() const override {
        return {{1, 16, 48000}};
    }

    AudioFormatInfo current_format() const override {
        return format;
    }

    bool set_format(std::uint16_t channels, std::uint8_t bits_per_sample, std::uint32_t sample_rate) override {
        if (bits_per_sample != 16 || channels != 1) {
            return false;
        }
        format = {channels, bits_per_sample, sample_rate};
        return true;
    }

    void write_pcm(const std::uint8_t *data, std::size_t size) override {
        pcm.insert(pcm.end(), data, data + size);
    }

    AudioFormatInfo format{1, 16, 48000};
    std::vector<std::uint8_t> pcm;
};

struct DcdAudioFixture {
    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<DeviceHandler> core;
    MockDcd ops;
    std::unique_ptr<dcd::DcdBackend> backend;

    explicit DcdAudioFixture(std::unique_ptr<VirtualFunction> function, UsbSpeed speed) {
        auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5682)
                             .set_speed(speed)
                             .add(std::move(function))
                             .build();
        EXPECT_TRUE(build) << build.error.message();
        if (!build) {
            return;
        }
        device = build.device;
        auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device->handler);
        EXPECT_NE(bridge, nullptr);
        core = std::dynamic_pointer_cast<DeviceHandler>(bridge->device_handler());
        EXPECT_NE(core, nullptr);
        backend = std::make_unique<dcd::DcdBackend>(*core, ops);
        ops.backend = backend.get();
        error_code ec;
        backend->start(ec);
        EXPECT_FALSE(ec);
        post_setup(SetupPacket{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        });
    }

    ~DcdAudioFixture() {
        if (backend) {
            backend->stop();
        }
    }

    void post_setup(const SetupPacket &setup) {
        const auto bytes = setup.to_bytes();
        backend->post_setup(bytes.data());
        backend->poll();
    }

    void select_alt(std::uint8_t interface_number, std::uint8_t alt) {
        post_setup(SetupPacket{
                .request_type = 0x01,
                .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
                .value = alt,
                .index = interface_number,
                .length = 0,
        });
    }
};

} // namespace

TEST(TestDcdUac, MicrophoneIsoInProducesFrames) {
    DcdAudioFixture f(
            make_uac_microphone_function(std::make_unique<SineWaveSource>(
                    440, std::vector<std::uint32_t>{48000}, 1, 1.0)),
            UsbSpeed::Full);
    f.ops.xfers.clear();
    f.select_alt(1, 1);

    // 端点使能早于 on_alt_setting：开流后的第一笔 IN 可能先回空包，
    // 完成它之后才是真正的音频帧
    auto index = find_last_xfer(f.ops, 0x81);
    ASSERT_NE(index, std::string::npos);
    if (f.ops.xfers[index].length == 0) {
        f.backend->post_xfer_complete(0x81, 0, 0);
        f.backend->poll();
        index = find_last_xfer(f.ops, 0x81);
        ASSERT_NE(index, std::string::npos);
    }

    // 全速 bInterval=4 → 1ms；48kHz 单声道 16bit → 每帧 96 字节
    EXPECT_EQ(f.ops.xfers[index].length, 96u);
    EXPECT_EQ(f.ops.xfers[index].kind, XferKind::Data);
    const auto data_count = count_xfers(f.ops, 0x81);

    // 硬件完成一帧后立刻产出下一帧
    f.backend->post_xfer_complete(0x81, 96, 0);
    f.backend->poll();
    EXPECT_EQ(count_xfers(f.ops, 0x81), data_count + 1);
    EXPECT_FALSE(f.backend->stop_requested());
}

TEST(TestDcdUac, SpeakerIsoOutConsumesFrames) {
    auto sink_owner = std::make_unique<RecordingSink>();
    auto *sink = sink_owner.get();
    DcdAudioFixture f(make_uac_speaker_function(std::move(sink_owner)), UsbSpeed::High);
    f.ops.xfers.clear();
    f.select_alt(1, 1);

    // 每帧一个 96 字节的接收包（48kHz 单声道 16bit，高速 1ms）
    const auto index = find_last_xfer(f.ops, 0x01);
    ASSERT_NE(index, std::string::npos);
    ASSERT_EQ(f.ops.xfers[index].length, 96u);

    std::vector<std::uint8_t> payload(96);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i);
    }
    f.ops.last_out_address = 0x01;
    ASSERT_TRUE(f.ops.deliver_out_for(0x01, payload));
    f.backend->poll();

    EXPECT_EQ(sink->pcm, payload);
    EXPECT_EQ(count_xfers(f.ops, 0x01), 2u);
    EXPECT_FALSE(f.backend->stop_requested());
}
