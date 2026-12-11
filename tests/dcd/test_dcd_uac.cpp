// UAC 麦克风/扬声器在 DCD 传输层上的集成测试：验证硬件节拍下 UAC 直接按帧
// 产出/消费数据，不启动软件调度器；两种节拍在同一设备换后端时正确切换。

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "dcd_test_utils.h"
#include "dcd_virtual_device_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/UacConstants.h"
#include "usbipdcpp/device/UacFunction.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

/**
 * @brief 记录写入内容的音频汇：只支持单声道 16 位 48000
 */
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
    data_type pcm;
};

} // namespace

TEST(TestDcdUac, MicrophoneIsoInUsesHardwarePacingAndSwitchesPerSession) {
    // 与 UAC 麦克风一致：AC 中断 IN + AS alt0 空 / alt1 ISO IN（全速 bInterval=4）
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOCONTROL,
                    .interface_protocol = 0x00,
                    .endpoints = {{UsbEndpoint{
                            .address = 0x82,
                            .attributes = 0x03,
                            .max_packet_size = 2,
                            .interval = 4,
                    }}},
            },
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOSTREAMING,
                    .interface_protocol = 0x00,
                    .endpoints = {{},
                                  {UsbEndpoint{
                                          .address = 0x81,
                                          .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                                        static_cast<std::uint8_t>(IsoSyncType::Async),
                                          .max_packet_size = 512,
                                          .interval = 4,
                                  }}},
            },
    };
    auto device = UsbDevice::make("/test/dcd_uac", 0x1234, 0x5682, std::move(interfaces), 1, 1, 0,
                                  "/usbipdcpp/dcd_uac", UsbSpeed::Full, 0x0100);
    device->assign_interface_numbers();

    UacMicrophoneFunction function(
            std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 1.0));
    ASSERT_FALSE(attach_function(*device, function, 0));
    auto *device_handler = dynamic_cast<VirtualDeviceHandler *>(device->handler.get());
    ASSERT_NE(device_handler, nullptr);
    (void) device_handler->setup_interface_handlers();

    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    // DCD 在建连前声明硬件节拍，UAC 即使声明需要软件节拍也不能启动调度线程
    EXPECT_EQ(device_handler->get_iso_pacer().pacing(), IsoPacing::Hardware);

    configure(gadget);
    // 切到 AS alt1：ISO IN 端点打开后 UAC 立即产出这一帧的数据
    select_alt(gadget, 1, 1);

    // 硬件节拍下不应经过 4ms 的软件延迟：poll 结束时就已挂到硬件。
    // 全速 bInterval=4，48kHz 单声道 16bit → 每帧 384 字节
    const auto index = find_last_xfer(ops, 0x81);
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(ops.xfers[index].length, 384);
    EXPECT_EQ(ops.xfers[index].kind, XferKind::Data);

    // 硬件完成一帧后立刻产出下一帧
    gadget.post_xfer_complete(0x81, 384, 0);
    gadget.poll();
    EXPECT_EQ(count_xfers(ops, 0x81), 2u);

    gadget.stop();

    // 同一个设备改挂到软件后端：新会话应切换回软件节拍
    StubResponder stub;
    device_handler->set_iso_pacing(IsoPacing::Software);
    device_handler->on_new_connection(stub, ec);
    ASSERT_FALSE(ec);
    EXPECT_EQ(device_handler->get_iso_pacer().pacing(), IsoPacing::Software);

    device_handler->on_disconnection(ec);
}

TEST(TestDcdUac, SpeakerIsoOutUsesHardwarePacing) {
    // 高速扬声器：AC 中断 IN + AS alt1 ISO OUT 0x01，bInterval=4（1ms）
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOCONTROL,
                    .interface_protocol = 0x00,
                    .endpoints = {{UsbEndpoint{
                            .address = 0x82,
                            .attributes = 0x03,
                            .max_packet_size = 2,
                            .interval = 4,
                    }}},
            },
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOSTREAMING,
                    .interface_protocol = 0x00,
                    .endpoints = {{},
                                  {UsbEndpoint{
                                          .address = 0x01,
                                          .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                                        static_cast<std::uint8_t>(IsoSyncType::Adaptive),
                                          .max_packet_size = 192,
                                          .interval = 4,
                                  }}},
            },
    };
    auto device = UsbDevice::make("/test/dcd_uac_out", 0x1234, 0x5683, std::move(interfaces), 1, 1, 0,
                                  "/usbipdcpp/dcd_uac_out", UsbSpeed::High, 0x0100);
    device->assign_interface_numbers();

    auto sink = std::make_unique<RecordingSink>();
    auto *sink_ptr = sink.get();
    UacSpeakerFunction function(std::move(sink));
    ASSERT_FALSE(attach_function(*device, function, 0));
    auto *device_handler = dynamic_cast<VirtualDeviceHandler *>(device->handler.get());
    ASSERT_NE(device_handler, nullptr);
    (void) device_handler->setup_interface_handlers();

    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    EXPECT_EQ(device_handler->get_iso_pacer().pacing(), IsoPacing::Hardware);

    configure(gadget);
    select_alt(gadget, 1, 1);

    // 每帧一个 192 字节的接收包；主机送来一帧后模型立即消费并再挂下一帧
    ASSERT_EQ(count_xfers(ops, 0x01, 192), 1u);
    std::vector<std::uint8_t> payload(192);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i);
    }
    ASSERT_TRUE(ops.deliver_out(payload));
    gadget.poll();

    EXPECT_EQ(sink_ptr->pcm, payload);
    EXPECT_EQ(count_xfers(ops, 0x01, 192), 2u);
    EXPECT_FALSE(gadget.stop_requested());
}
