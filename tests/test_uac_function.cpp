// UAC 麦克风/扬声器功能（UacMicrophoneFunction / UacSpeakerFunction）装配测试：
// 端点方向与同步类型、等时包长、IAD 和 handler 绑定。

#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/UacFunction.h"
#include "usbipdcpp/device/UacVirtualInterfaceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "virtual_function_test_utils.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

TEST(UacMicrophoneFunction, InterfaceTemplatesUseAsyncInAndFrameAlignedPacket) {
    UacMicrophoneFunction function(
            std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 0.5));
    auto interfaces = function.make_interfaces(UsbSpeed::High);
    ASSERT_EQ(interfaces.size(), 2);
    EXPECT_EQ(interfaces[0].interface_class, 0x01); // Audio
    EXPECT_EQ(interfaces[0].interface_subclass, 0x01); // AudioControl
    ASSERT_EQ(interfaces[1].endpoints.size(), 2); // alt 0 空 + alt 1 数据
    const auto &iso = interfaces[1].endpoints[1].at(0);
    EXPECT_EQ(iso.address, 0x81);
    EXPECT_EQ(iso.attributes,
              static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                      static_cast<std::uint8_t>(IsoSyncType::Async));
    // 48000Hz、16bit、单声道：ceil(48)×2×1 = 96
    EXPECT_EQ(iso.max_packet_size, 96);
    EXPECT_EQ(iso.interval, 4); // 高速 4 → 1ms

    auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x01);
}

TEST(UacMicrophoneFunction, BuilderBindsControlAndStreamingHandlers) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5682)
                         .set_speed(UsbSpeed::High)
                         .add(make_uac_microphone_function(
                                 std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 0.5)))
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device.handler);
    ASSERT_TRUE(handler);
    EXPECT_TRUE(dynamic_cast<UacAudioControlHandler *>(handler->interface_handler(0)));
    EXPECT_TRUE(dynamic_cast<UacAudioStreamingSourceHandler *>(handler->interface_handler(1)));

    auto iad = handler->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->iFunction, handler->interface_handler(0)->get_string_interface_value());
}

TEST(UacSpeakerFunction, InterfaceTemplatesUseAdaptiveOutAndFrameAlignedPacket) {
    // 44100：ceil(44.1)=45，45×2=90
    UacSpeakerFunction function(std::make_unique<usbipdcpp_test::StubAudioSink>(44100));
    auto interfaces = function.make_interfaces(UsbSpeed::High);
    ASSERT_EQ(interfaces.size(), 2);
    ASSERT_EQ(interfaces[1].endpoints.size(), 2);
    const auto &iso = interfaces[1].endpoints[1].at(0);
    EXPECT_EQ(iso.address, 0x01); // OUT
    EXPECT_EQ(iso.attributes,
              static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                      static_cast<std::uint8_t>(IsoSyncType::Adaptive));
    EXPECT_EQ(iso.max_packet_size, 90);

    auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x01);
}

TEST(UacSpeakerFunction, BuilderBindsSinkHandler) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5683)
                         .set_speed(UsbSpeed::High)
                         .add(make_uac_speaker_function(std::make_unique<usbipdcpp_test::StubAudioSink>(48000)))
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device.handler);
    ASSERT_TRUE(handler);
    EXPECT_TRUE(dynamic_cast<UacAudioControlHandler *>(handler->interface_handler(0)));
    EXPECT_TRUE(dynamic_cast<UacAudioStreamingSinkHandler *>(handler->interface_handler(1)));
}
