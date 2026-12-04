// UVC 摄像头功能（UvcCameraFunction）装配测试：接口模板、IAD 与 handler 互连。

#include <gtest/gtest.h>

#include <memory>

#include "usbipdcpp/Device.h"
#include "usbipdcpp/constant.h"
#include "usbipdcpp/virtual_device/UvcCameraFunction.h"
#include "usbipdcpp/virtual_device/UvcVirtualInterfaceHandler.h"
#include "usbipdcpp/virtual_device/VirtualDeviceBuilder.h"
#include "usbipdcpp/virtual_device/VirtualDeviceHandler.h"
#include "usbipdcpp/virtual_device/video_sources/ColorBarSource.h"

using namespace usbipdcpp;

TEST(UvcCameraFunction, InterfaceTemplatesMatchDescriptorLayout) {
    UvcCameraFunction function(std::make_unique<ColorBarSource>(320, 240, 15));
    auto interfaces = function.make_interfaces(UsbSpeed::High);
    ASSERT_EQ(interfaces.size(), 2);
    EXPECT_EQ(interfaces[0].interface_class, 0x0E); // Video
    EXPECT_EQ(interfaces[0].interface_subclass, 0x01); // VideoControl
    EXPECT_EQ(interfaces[0].interface_protocol, 0x01); // PC_PROTOCOL_15
    EXPECT_EQ(interfaces[1].interface_subclass, 0x02); // VideoStreaming
    ASSERT_EQ(interfaces[1].endpoints.size(), 2);
    EXPECT_TRUE(interfaces[1].endpoints[0].empty());
    const auto &iso = interfaces[1].endpoints[1].at(0);
    EXPECT_EQ(iso.address, 0x81);
    EXPECT_EQ(iso.attributes,
              static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                      static_cast<std::uint8_t>(IsoSyncType::Async));

    auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x0E);
    EXPECT_EQ(iad->bFunctionSubClass, 0x03); // Video Interface Collection
}

TEST(UvcCameraFunction, BuilderBindsAndWiresHandlers) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5681)
                         .set_speed(UsbSpeed::High)
                         .add(make_uvc_camera_function(std::make_unique<ColorBarSource>(320, 240, 15)))
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2);
    EXPECT_EQ(device.device_class, 0xEF);
    EXPECT_EQ(device.device_subclass, 0x02);
    EXPECT_EQ(device.device_protocol, 0x01);
    EXPECT_TRUE(std::dynamic_pointer_cast<UvcVideoControlHandler>(device.interfaces[0].handler));
    EXPECT_TRUE(std::dynamic_pointer_cast<UvcVideoStreamingHandler>(device.interfaces[1].handler));

    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device.handler);
    ASSERT_TRUE(handler);
    auto iad = handler->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->iFunction, device.interfaces[0].handler->get_string_interface_value());
}
