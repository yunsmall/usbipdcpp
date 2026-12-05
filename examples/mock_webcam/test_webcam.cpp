// mock_webcam（UVC 摄像头 + UAC 麦克风复合设备）装配层测试：两个功能经
// builder 装配到同一 UsbDevice 的布局正确性（接口号、IAD 归属、端点唯一性、
// handler 类型）。各 handler 的行为已由 test_uvc_handler /
// test_uac_speaker_stream 覆盖

#include <gtest/gtest.h>

#include <memory>
#include <set>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/UacFunction.h"
#include "usbipdcpp/device/UacVirtualInterfaceHandler.h"
#include "usbipdcpp/device/UvcCameraFunction.h"
#include "usbipdcpp/device/UvcVirtualInterfaceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

// 与 mock_webcam_main 相同的装配流程：UVC(VC/VS) 接口 0-1 + UAC 麦克风(AC/AS) 接口 2-3
struct WebcamTestEnv {
    std::shared_ptr<UsbDevice> device;

    WebcamTestEnv() {
        // 与 mock_webcam_main 相同的装配流程：UVC(VC/VS) 接口 0-1 +
        // UAC 麦克风(AC/AS) 接口 2-3。UAC AS 用 0x83 避开 UVC VS 的 0x81
        // （端点号设备内唯一，对齐内核 g_webcam 的 uvc ep1 + uac ep2/3 分配）
        auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5685)
                             .set_path("/usbipdcpp/mock_webcam")
                             .set_speed(UsbSpeed::High)
                             .set_device_bcd(Version{1, 0, 0})
                             .add(make_uvc_camera_function(std::make_unique<ColorBarSource>(320, 240, 15)))
                             .add(make_uac_microphone_function(
                                     std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 0.5),
                                     {}, UacFunctionEndpointConfig{.as_iso = 0x83}))
                             .build();
        if (!build) {
            ADD_FAILURE() << "webcam build failed: " << build.error.message();
            // 构造失败时给一个空壳，让各测试用自己的断言报告而不是解引用空指针
            device = UsbDevice::make("1-1", 0x1234, 0x5685, std::vector<UsbInterface>(4));
            device->assign_interface_numbers();
            return;
        }
        device = std::move(build.device);
    }
};

} // namespace

TEST(WebcamDevice, InterfacesNumberedInOrder) {
    WebcamTestEnv env;
    for (std::size_t i = 0; i < env.device->interfaces.size(); i++) {
        EXPECT_EQ(env.device->interfaces[i].interface_number, i);
    }
}

TEST(WebcamDevice, FunctionGroupIadsDeclared) {
    WebcamTestEnv env;
    // IAD 由各功能装配时登记到设备级（UVC 组 = 接口 0，UAC 组 = 接口 2）。
    // 复合设备（0xEF）里 usbccgp 只按 IAD 归并接口组，UAC 组没有 IAD 时
    // AC/AS 被拆开，usbaudio.sys 启动失败（Windows 实测 CM_PROB_FAILED_START）
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(env.device->handler);
    ASSERT_TRUE(handler);

    auto uvc_iad = handler->get_interface_association(0);
    ASSERT_TRUE(uvc_iad.has_value());
    EXPECT_EQ(uvc_iad->bInterfaceCount, 2);
    EXPECT_EQ(uvc_iad->bFunctionClass, 0x0E); // CC_VIDEO
    EXPECT_EQ(uvc_iad->bFunctionSubClass, 0x03); // SC_VIDEO_INTERFACE_COLLECTION

    auto uac_iad = handler->get_interface_association(2);
    ASSERT_TRUE(uac_iad.has_value());
    EXPECT_EQ(uac_iad->bInterfaceCount, 2);
    EXPECT_EQ(uac_iad->bFunctionClass, 0x01); // CC_AUDIO
    EXPECT_EQ(uac_iad->bFunctionSubClass, 0); // 音频无 collection 子类概念
    EXPECT_EQ(uac_iad->iFunction,
              dynamic_cast<UacAudioControlHandler *>(handler->interface_handler(2))->get_string_interface_value());
    // 组内非首接口不声明 IAD
    EXPECT_FALSE(handler->get_interface_association(1).has_value());
    EXPECT_FALSE(handler->get_interface_association(3).has_value());
}

TEST(WebcamDevice, EndpointAddressesUnique) {
    WebcamTestEnv env;
    // 端点号设备内唯一：UAC AS 用 0x83 避开 UVC VS 的 0x81（组合设备的
    // 经典错误——单设备各自正常，复合后端点冲突）
    std::set<std::uint8_t> seen;
    for (auto &intf: env.device->interfaces) {
        for (auto &alt_eps: intf.endpoints) {
            for (auto &ep: alt_eps) {
                EXPECT_TRUE(seen.insert(ep.address).second) << "重复端点地址 0x" << std::hex
                                                            << static_cast<int>(ep.address);
            }
        }
    }
}

TEST(WebcamDevice, HandlerTypesCorrect) {
    WebcamTestEnv env;
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(env.device->handler);
    ASSERT_TRUE(handler);
    EXPECT_NE(dynamic_cast<UvcVideoControlHandler *>(handler->interface_handler(0)), nullptr);
    EXPECT_NE(dynamic_cast<UvcVideoStreamingHandler *>(handler->interface_handler(1)), nullptr);
    EXPECT_NE(dynamic_cast<UacAudioControlHandler *>(handler->interface_handler(2)), nullptr);
    EXPECT_NE(dynamic_cast<UacAudioStreamingSourceHandler *>(handler->interface_handler(3)), nullptr);
}

TEST(WebcamDevice, DeviceClassIsIadProtocol) {
    WebcamTestEnv env;
    // bDeviceClass=0xEF/0x02/0x01（IAD 协议）：Windows usbccgp 按 IAD 拆分
    // 功能组，UVC/UAC 各自绑定类驱动（同 mock_uvc）
    EXPECT_EQ(env.device->device_class, 0xEF);
    EXPECT_EQ(env.device->device_subclass, 0x02);
    EXPECT_EQ(env.device->device_protocol, 0x01);
}
