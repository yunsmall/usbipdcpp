// CDC ECM 功能（EcmFunction）装配测试：接口模板、IAD 与设备类。

#include <gtest/gtest.h>

#include <memory>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/EcmFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

TEST(EcmFunction, InterfaceTemplatesMatchDescriptorLayout) {
    EcmFunction function(nullptr, {0x02, 0, 0, 0, 0, 0x01});
    auto interfaces = function.make_interfaces(UsbSpeed::Full);
    ASSERT_EQ(interfaces.size(), 2);
    EXPECT_EQ(interfaces[0].interface_class, 0x02); // CDC
    EXPECT_EQ(interfaces[0].interface_subclass, 0x06); // Ethernet Networking
    EXPECT_EQ(interfaces[1].interface_class, 0x0A); // CDC Data
    ASSERT_EQ(interfaces[1].endpoints.size(), 2); // alt0 空 + alt1 双 bulk
    EXPECT_TRUE(interfaces[1].endpoints[0].empty());
    EXPECT_EQ(interfaces[1].endpoints[1].at(0).address, 0x81);
    EXPECT_EQ(interfaces[1].endpoints[1].at(1).address, 0x02);

    auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x02);
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);
}

TEST(EcmFunction, BuilderBindsHandlersAndRegistersIad) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x56E1)
                         .add(make_ecm_function(nullptr, {0x02, 0, 0, 0, 0, 0x01}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device.handler);
    ASSERT_TRUE(handler);
    ASSERT_TRUE(handler->interface_handler(0));
    ASSERT_TRUE(handler->interface_handler(1));
    EXPECT_EQ(device.device_class, 0x02);

    auto iad = handler->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);
}
