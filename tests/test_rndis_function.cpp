// RNDIS 功能（RndisFunction）装配测试：接口模板、设备类、MS OS 能力要求
// 和 Compatible ID 配置。

#include <gtest/gtest.h>

#include <memory>

#include "usbipdcpp/Device.h"
#include "usbipdcpp/constant.h"
#include "usbipdcpp/virtual_device/MSOSSimpleVirtualDeviceHandler.h"
#include "usbipdcpp/virtual_device/MsOsDescriptorHost.h"
#include "usbipdcpp/virtual_device/RndisFunction.h"
#include "usbipdcpp/virtual_device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/virtual_device/VirtualDeviceBuilder.h"
#include "usbipdcpp/virtual_device/VirtualDeviceHandler.h"

using namespace usbipdcpp;

namespace {

/// 自定义 handler：只实现 MS OS 能力接口，不派生自内置 MSOS handler。
/// 用于验证功能按“能力接口”而不是具体子类选择 handler。
class CustomMsOsHandler : public SimpleVirtualDeviceHandler, public MsOsDescriptorHost {
public:
    using SimpleVirtualDeviceHandler::SimpleVirtualDeviceHandler;

    void set_ms_os_compatible_id(std::string compatible_id) override {
        compatible_id_ = std::move(compatible_id);
    }

    void set_ms_os_sub_compatible_id(std::string sub_compatible_id) override {
        sub_compatible_id_ = std::move(sub_compatible_id);
    }

    const std::string &compatible_id() const {
        return compatible_id_;
    }

    const std::string &sub_compatible_id() const {
        return sub_compatible_id_;
    }

private:
    std::string compatible_id_;
    std::string sub_compatible_id_;
};

} // namespace

TEST(RndisFunction, InterfaceTemplatesMatchDescriptorLayout) {
    RndisFunction function(nullptr, {0x02, 0, 0, 0, 0, 0x01});
    auto interfaces = function.make_interfaces(UsbSpeed::Full);
    ASSERT_EQ(interfaces.size(), 2);
    EXPECT_EQ(interfaces[0].interface_class, 0x02); // COMM
    EXPECT_EQ(interfaces[0].interface_subclass, 0x02); // ACM 外壳
    EXPECT_EQ(interfaces[0].interface_protocol, 0xFF); // Vendor
    EXPECT_EQ(interfaces[1].interface_class, 0x0A); // CDC Data
    EXPECT_EQ(interfaces[1].endpoints.at(0).at(0).address, 0x81);
    EXPECT_EQ(interfaces[1].endpoints.at(0).at(1).address, 0x02);

    auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x02);
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);
}

TEST(RndisFunction, DeclaresWindowsCompositeClassAndMsOsFeature) {
    RndisFunction function(nullptr, {0x02, 0, 0, 0, 0, 0x01});
    auto class_info = function.device_class();
    ASSERT_TRUE(class_info.has_value());
    EXPECT_EQ(class_info->class_code, 0xEF);
    EXPECT_EQ(class_info->subclass, 0x04);
    EXPECT_EQ(class_info->protocol, 0x01);
    EXPECT_TRUE(function.requires_feature(DeviceFeature::MsOsDescriptors));
}

TEST(RndisFunction, BuilderConfiguresMsOsCompatibleId) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x56E5)
                         .add(make_rndis_function(nullptr, {0x02, 0, 0, 0, 0, 0x01}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    EXPECT_EQ(build.device->device_class, 0xEF);
    EXPECT_EQ(build.device->device_subclass, 0x04);
    EXPECT_EQ(build.device->device_protocol, 0x01);

    auto ms_os = std::dynamic_pointer_cast<MSOSSimpleVirtualDeviceHandler>(build.device->handler);
    ASSERT_TRUE(ms_os);
    // Windows rndismp 按这两个值匹配，空值会退回 usbser
    EXPECT_EQ(ms_os->get_ms_os_compatible_id(), "RNDIS");
    EXPECT_EQ(ms_os->get_ms_os_sub_compatible_id(), "5162001");

    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(build.device->handler);
    ASSERT_TRUE(handler);
    auto iad = handler->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);
}

TEST(RndisFunction, RejectsHandlerWithoutMsOsSupport) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x56E5)
                         .with_device_handler<SimpleVirtualDeviceHandler>()
                         .add(make_rndis_function(nullptr, {0x02, 0, 0, 0, 0, 0x01}))
                         .build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::DEVICE_FEATURE_UNSUPPORTED));
}

TEST(RndisFunction, AcceptsCustomHandlerImplementingMsOsCapability) {
    // 能力按接口组合：自定义 handler 只要实现 MsOsDescriptorHost，
    // 不需要派生自内置 MSOSSimpleVirtualDeviceHandler
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x56E5)
                         .with_device_handler<CustomMsOsHandler>()
                         .add(make_rndis_function(nullptr, {0x02, 0, 0, 0, 0, 0x01}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    auto custom = std::dynamic_pointer_cast<CustomMsOsHandler>(build.device->handler);
    ASSERT_TRUE(custom);
    EXPECT_EQ(custom->compatible_id(), "RNDIS");
    EXPECT_EQ(custom->sub_compatible_id(), "5162001");
}
