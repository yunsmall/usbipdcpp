// mock_webcam（UVC 摄像头 + UAC 麦克风复合设备）装配层测试：
// 校验接口编号、端点唯一性，以及两个功能的 IAD 声明。
// 各 handler 的行为分别由 test_uvc / test_uac 覆盖。

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <set>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/UacHandler.h"
#include "usbipdcpp/device/devices/UvcHandler.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

namespace {

struct WebcamTestEnv {
    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<UvcVideoControlHandler> uvc_control;
    std::shared_ptr<UvcVideoStreamingHandler> uvc_streaming;
    std::shared_ptr<UacAudioControlHandler> uac_control;
    std::shared_ptr<UacAudioStreamingSourceHandler> uac_streaming;

    WebcamTestEnv() {
        device = UsbDevice::make("1-1", 0x1234, 0x5685,
                                 {UvcVideoControlHandler::make_interface(0x87),
                                  UvcVideoStreamingHandler::make_interface(0x81, 1024),
                                  UacAudioControlHandler::make_interface(0x82, UsbSpeed::High),
                                  UacAudioStreamingSourceHandler::make_interface(0x83, 200, UsbSpeed::High)},
                                 1, 1, 0xEF, {}, UsbSpeed::High, Version{0, 1, 0}, 0x02, 0x01);
        device->assign_interface_numbers();
        auto core = device->with_device_handler<DeviceHandler>();

        uvc_control = std::make_shared<UvcVideoControlHandler>(device->interfaces[0]);
        uvc_streaming = std::make_shared<UvcVideoStreamingHandler>(
                device->interfaces[1], std::make_unique<ColorBarSource>(320, 240, 15));
        uac_control = std::make_shared<UacAudioControlHandler>(device->interfaces[2], UsbSpeed::High);
        uac_streaming = std::make_shared<UacAudioStreamingSourceHandler>(
                device->interfaces[3],
                std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 0.5),
                UsbSpeed::High);

        uvc_control->set_vs_handler(uvc_streaming.get());
        uvc_streaming->set_vc_handler(uvc_control.get());
        uac_control->set_config(UacDeviceConfig{.channels = 1});
        uac_streaming->set_ac_handler(uac_control.get());
        uac_control->set_as_handler(uac_streaming.get());

        core->bind_interface(0, uvc_control);
        core->bind_interface(1, uvc_streaming);
        core->bind_interface(2, uac_control);
        core->bind_interface(3, uac_streaming);
        if (core->setup_interface_handlers()) {
            ADD_FAILURE() << "webcam build failed";
        }
    }
};

} // namespace

TEST(WebcamDevice, InterfacesNumberedInOrder) {
    WebcamTestEnv env;
    ASSERT_NE(env.device, nullptr);
    const auto &interfaces = env.device->interfaces;
    ASSERT_EQ(interfaces.size(), 4u);
    for (std::size_t i = 0; i < interfaces.size(); ++i) {
        EXPECT_EQ(interfaces[i].interface_number, i);
    }
}

TEST(WebcamDevice, EndpointsAreUnique) {
    WebcamTestEnv env;
    ASSERT_NE(env.device, nullptr);
    std::set<std::uint8_t> addresses;
    for (const auto &interface: env.device->interfaces) {
        for (const auto &alt_setting: interface.endpoints) {
            for (const auto &endpoint: alt_setting) {
                EXPECT_TRUE(addresses.insert(endpoint.address).second)
                        << "duplicate endpoint " << static_cast<int>(endpoint.address);
            }
        }
    }
}

TEST(WebcamDevice, FunctionGroupIadsDeclared) {
    WebcamTestEnv env;
    ASSERT_NE(env.device, nullptr);

    const auto uvc_iad = env.uvc_control->interface_association();
    ASSERT_TRUE(uvc_iad.has_value());
    EXPECT_EQ(uvc_iad->bInterfaceCount, 2);
    EXPECT_EQ(uvc_iad->bFunctionClass, 0x0E); // CC_VIDEO

    const auto uac_iad = env.uac_control->interface_association();
    ASSERT_TRUE(uac_iad.has_value());
    EXPECT_EQ(uac_iad->bInterfaceCount, 2);
    EXPECT_EQ(uac_iad->bFunctionClass, 0x01); // CC_AUDIO
}
