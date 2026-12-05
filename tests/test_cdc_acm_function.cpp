// CDC ACM 功能（CdcAcmFunction）装配测试：接口模板、IAD 内容、handler 绑定
// 和配置描述符里的 IAD 位置。

#include <gtest/gtest.h>

#include <memory>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/CdcAcmFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "virtual_function_test_utils.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

TEST(CdcAcmFunction, InterfaceTemplatesMatchDescriptorLayout) {
    CdcAcmFunction function;
    auto interfaces = function.make_interfaces(UsbSpeed::Full);
    ASSERT_EQ(interfaces.size(), 2);
    EXPECT_EQ(interfaces[0].interface_class, 0x02); // CDC
    EXPECT_EQ(interfaces[0].interface_subclass, 0x02); // ACM
    EXPECT_EQ(interfaces[0].interface_protocol, 0x01); // AT commands
    EXPECT_EQ(interfaces[0].endpoints.at(0).at(0).address, 0x83);
    EXPECT_EQ(interfaces[1].interface_class, 0x0A); // CDC Data
    EXPECT_EQ(interfaces[1].endpoints.at(0).at(0).address, 0x81);
    EXPECT_EQ(interfaces[1].endpoints.at(0).at(1).address, 0x02);

    auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x02);
    EXPECT_EQ(iad->bFunctionSubClass, 0x02);
    EXPECT_EQ(iad->bFunctionProtocol, 0x01);
}

TEST(CdcAcmFunction, BuilderBindsHandlersAndRegistersIad) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .with_device_handler<usbipdcpp_test::DescriptorProbeHandler>()
                         .add(make_cdc_acm_function())
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2);
    EXPECT_EQ(device.interfaces[0].interface_number, 0);
    EXPECT_EQ(device.interfaces[1].interface_number, 1);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device.handler);
    ASSERT_TRUE(handler);
    ASSERT_TRUE(handler->interface_handler(0));
    ASSERT_TRUE(handler->interface_handler(1));
    EXPECT_EQ(device.device_class, 0x02);

    auto iad = handler->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->iFunction, handler->interface_handler(0)->get_string_interface_value());
}

TEST(CdcAcmFunction, IadIsEmittedBeforeFirstInterface) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .with_device_handler<usbipdcpp_test::DescriptorProbeHandler>()
                         .add(make_cdc_acm_function())
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    auto probe = std::dynamic_pointer_cast<usbipdcpp_test::DescriptorProbeHandler>(build.device->handler);
    ASSERT_TRUE(probe);
    auto desc = probe->configuration_descriptor();
    ASSERT_GT(desc.size(), 9 + 8 + 9);
    // 配置描述符头 9 字节，紧接着必须是 IAD，然后才是接口 0 描述符
    EXPECT_EQ(desc[9], 8);
    EXPECT_EQ(desc[10], 0x0B); // DescriptorType::InterfaceAssociation
    EXPECT_EQ(desc[11], 0); // bFirstInterface
    EXPECT_EQ(desc[12], 2); // bInterfaceCount
    EXPECT_EQ(desc[17], 9);
    EXPECT_EQ(desc[18], 0x04); // DescriptorType::Interface
    EXPECT_EQ(desc[19], 0); // bInterfaceNumber
}
