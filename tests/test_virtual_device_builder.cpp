// 虚拟设备构建器（VirtualDeviceBuilder）通用装配测试：IAD 登记校验、接口编号、
// 设备类仲裁、端点冲突、设备级能力校验等与具体设备类无关的行为。
// 各内置功能生成的接口模板由各自的 test_*_function.cpp 覆盖。

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/CdcAcmFunction.h"
#include "usbipdcpp/device/MSOSSimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/UacFunction.h"
#include "usbipdcpp/device/UvcCameraFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"
#include "virtual_function_test_utils.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

/// 最小功能：一个接口、一个端点，用来构造冲突/边界场景
class DummyFunction : public VirtualFunction {
public:
    DummyFunction(std::uint8_t endpoint, std::optional<DeviceClassInfo> device_class = std::nullopt,
                  std::size_t interface_count = 1) :
        endpoint(endpoint), class_info(device_class), count(interface_count) {
    }

    [[nodiscard]] std::size_t interface_count() const override {
        return count;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override {
        (void) speed;
        std::vector<UsbInterface> result;
        result.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            result.push_back(UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0,
                    .interface_protocol = 0,
                    .endpoints = {{UsbEndpoint{.address = endpoint,
                                               .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                               .max_packet_size = 64,
                                               .interval = 0}}},
            });
        }
        return result;
    }

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override {
        return class_info;
    }

    [[nodiscard]] const char *name() const override {
        return "Dummy";
    }

    std::error_code bind_interfaces(VirtualDeviceHandler &, std::span<UsbInterface *> interfaces,
                                    UsbSpeed speed) override {
        (void) interfaces;
        (void) speed;
        return {};
    }

private:
    std::uint8_t endpoint;
    std::optional<DeviceClassInfo> class_info;
    std::size_t count;
};

std::shared_ptr<UsbDevice> make_handler_device(std::size_t interface_count) {
    std::vector<UsbInterface> interfaces(interface_count);
    for (std::size_t i = 0; i < interfaces.size(); ++i) {
        interfaces[i].interface_class = 0xFF;
        interfaces[i].interface_number = static_cast<std::uint8_t>(i);
    }
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, std::move(interfaces));
    device->with_handler<MSOSSimpleVirtualDeviceHandler>();
    return device;
}

} // namespace

// ==================== IAD 登记校验 ====================

TEST(VirtualDeviceHandlerIad, RegistersAndFillsFirstInterface) {
    auto device = make_handler_device(2);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device->handler);
    ASSERT_TRUE(handler);

    auto ec = handler->add_interface_association(0, IadDesc::make(2, 0x02, 0x02, 0x01));
    ASSERT_FALSE(ec);

    auto iad = handler->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x02);
    // 没绑定 handler 时 iFunction 保持 0
    EXPECT_EQ(iad->iFunction, 0);
}

TEST(VirtualDeviceHandlerIad, RejectsMissingInterface) {
    auto device = make_handler_device(2);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device->handler);
    ASSERT_TRUE(handler);

    // 覆盖 0..2，但设备只有 0、1 两个接口
    auto ec = handler->add_interface_association(0, IadDesc::make(3, 0x02, 0x02, 0x01));
    EXPECT_EQ(ec, make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDeviceHandlerIad, RejectsOverlap) {
    auto device = make_handler_device(4);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device->handler);
    ASSERT_TRUE(handler);

    ASSERT_FALSE(handler->add_interface_association(0, IadDesc::make(2, 0x02, 0x02, 0x01)));
    auto ec = handler->add_interface_association(1, IadDesc::make(2, 0x02, 0x06, 0));
    EXPECT_EQ(ec, make_error_code(ErrorType::INTERFACE_ASSOCIATION_CONFLICT));
}

TEST(VirtualDeviceHandlerIad, RejectsCountOverflow) {
    auto device = make_handler_device(4);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device->handler);
    ASSERT_TRUE(handler);

    auto ec = handler->add_interface_association(0xF0, IadDesc::make(0x20, 0x02, 0x02, 0x01));
    EXPECT_EQ(ec, make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDeviceHandlerIad, RejectsMalformedDescriptor) {
    auto device = make_handler_device(2);
    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(device->handler);
    ASSERT_TRUE(handler);

    auto bad_length = IadDesc::make(2, 0x02, 0x02, 0x01);
    bad_length.bLength = 7;
    EXPECT_EQ(handler->add_interface_association(0, bad_length), make_error_code(ErrorType::INVALID_ARG));

    auto zero_count = IadDesc::make(0, 0x02, 0x02, 0x01);
    EXPECT_EQ(handler->add_interface_association(0, zero_count), make_error_code(ErrorType::INVALID_ARG));
}

// ==================== 构建器通用行为 ====================

TEST(VirtualDeviceBuilder, CompositeFunctionsGetIndependentIads) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5685)
                         .set_speed(UsbSpeed::High)
                         .with_device_handler<usbipdcpp_test::DescriptorProbeHandler>()
                         .add(make_uvc_camera_function(std::make_unique<ColorBarSource>(320, 240, 15)))
                         .add(make_uac_microphone_function(
                                 std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 0.5),
                                 {}, UacFunctionEndpointConfig{.as_iso = 0x83}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(build.device->handler);
    ASSERT_TRUE(handler);
    auto uvc = handler->get_interface_association(0);
    auto uac = handler->get_interface_association(2);
    ASSERT_TRUE(uvc.has_value());
    ASSERT_TRUE(uac.has_value());
    EXPECT_EQ(uvc->bFunctionClass, 0x0E);
    EXPECT_EQ(uac->bFunctionClass, 0x01);
    EXPECT_FALSE(handler->get_interface_association(1).has_value());
    EXPECT_FALSE(handler->get_interface_association(3).has_value());
    // UVC 声明 EF/02/01，UAC 未声明，最终设备类应取 UVC 的值
    EXPECT_EQ(build.device->device_class, 0xEF);
    EXPECT_EQ(build.device->device_subclass, 0x02);
    EXPECT_EQ(build.device->device_protocol, 0x01);
    EXPECT_EQ(build.device->interfaces[3].endpoints[1].at(0).address, 0x83);
}

TEST(VirtualDeviceBuilder, ThreeFunctionsGetSequentialInterfacesAndIads) {
    // 3 个功能：UVC(2) + UAC 麦克风(2) + UAC 扬声器(2)，接口连续编号，
    // 每个功能的 IAD 落在自己的首接口上，端点地址互不冲突。
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5686)
                         .set_speed(UsbSpeed::High)
                         .with_device_handler<usbipdcpp_test::DescriptorProbeHandler>()
                         .add(make_uvc_camera_function(
                                 std::make_unique<ColorBarSource>(320, 240, 15),
                                 UvcEndpointConfig{.vc_interrupt_in = 0x85, .vs_in = 0x84}))
                         .add(make_uac_microphone_function(
                                 std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 0.5),
                                 {}, UacFunctionEndpointConfig{.ac_interrupt_in = 0x86, .as_iso = 0x83}))
                         .add(make_uac_speaker_function(
                                 std::make_unique<usbipdcpp_test::StubAudioSink>(48000), {},
                                 UacSpeakerEndpointConfig{.ac_interrupt_in = 0x89, .as_iso = 0x01}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    EXPECT_EQ(build.device->interfaces.size(), 6u);
    for (std::size_t i = 0; i < build.device->interfaces.size(); ++i) {
        EXPECT_EQ(build.device->interfaces[i].interface_number, i);
    }

    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(build.device->handler);
    ASSERT_TRUE(handler);
    auto uvc = handler->get_interface_association(0);
    auto mic = handler->get_interface_association(2);
    auto speaker = handler->get_interface_association(4);
    ASSERT_TRUE(uvc.has_value());
    ASSERT_TRUE(mic.has_value());
    ASSERT_TRUE(speaker.has_value());
    EXPECT_EQ(uvc->bInterfaceCount, 2);
    EXPECT_EQ(mic->bInterfaceCount, 2);
    EXPECT_EQ(speaker->bInterfaceCount, 2);
    EXPECT_EQ(uvc->bFunctionClass, 0x0E);
    EXPECT_EQ(mic->bFunctionClass, 0x01);
    EXPECT_EQ(speaker->bFunctionClass, 0x01);
    EXPECT_FALSE(handler->get_interface_association(1).has_value());
    EXPECT_FALSE(handler->get_interface_association(3).has_value());
    EXPECT_FALSE(handler->get_interface_association(5).has_value());
}

TEST(VirtualDeviceBuilder, DuplicateSameClassFunctionsAreSupported) {
    // 同一类功能出现两次（两个 CDC ACM）：builder 不能按“类”去重，
    // 接口编号和 IAD 仍按添加顺序独立分配。
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5687)
                         .set_speed(UsbSpeed::High)
                         .with_device_handler<usbipdcpp_test::DescriptorProbeHandler>()
                         .add(make_cdc_acm_function(CdcAcmEndpointConfig{
                                 .interrupt_in = 0x81, .data_in = 0x82, .data_out = 0x01}))
                         .add(make_cdc_acm_function(CdcAcmEndpointConfig{
                                 .interrupt_in = 0x83, .data_in = 0x84, .data_out = 0x02}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();

    EXPECT_EQ(build.device->interfaces.size(), 4u);
    for (std::size_t i = 0; i < build.device->interfaces.size(); ++i) {
        EXPECT_EQ(build.device->interfaces[i].interface_number, i);
    }

    auto handler = std::dynamic_pointer_cast<VirtualDeviceHandler>(build.device->handler);
    ASSERT_TRUE(handler);
    auto first = handler->get_interface_association(0);
    auto second = handler->get_interface_association(2);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(first->bInterfaceCount, 2);
    EXPECT_EQ(second->bInterfaceCount, 2);
    EXPECT_EQ(first->bFunctionClass, 0x02);
    EXPECT_EQ(second->bFunctionClass, 0x02);
    // 同为 CDC 设备类，取值一致不冲突
    EXPECT_EQ(build.device->device_class, 0x02);
}

TEST(VirtualDeviceBuilder, DeviceClassConflictRequiresExplicitChoice) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .add(std::make_unique<DummyFunction>(0x81, DeviceClassInfo{0x01, 0, 0}))
                         .add(std::make_unique<DummyFunction>(0x82, DeviceClassInfo{0x02, 0, 0}))
                         .build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::DEVICE_CLASS_CONFLICT));

    auto resolved = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                            .set_device_class(0xEF, 0x02, 0x01)
                            .add(std::make_unique<DummyFunction>(0x81, DeviceClassInfo{0x01, 0, 0}))
                            .add(std::make_unique<DummyFunction>(0x82, DeviceClassInfo{0x02, 0, 0}))
                            .build();
    ASSERT_TRUE(resolved) << resolved.error.message();
    EXPECT_EQ(resolved.device->device_class, 0xEF);
}

TEST(VirtualDeviceBuilder, RejectsEndpointAddressConflictAcrossInterfaces) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .add(std::make_unique<DummyFunction>(0x81))
                         .add(std::make_unique<DummyFunction>(0x81))
                         .build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::ENDPOINT_CONFLICT));
}

TEST(VirtualDeviceBuilder, AllowsSameEndpointAcrossAlternateSettingsOfOneInterface) {
    // UVC/UAC 的 alt0 空、alt1 有端点；同一接口内复用地址合法
    class MultiAltFunction : public VirtualFunction {
    public:
        [[nodiscard]] std::size_t interface_count() const override {
            return 1;
        }
        [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed) const override {
            return {UsbInterface{
                    .interface_class = 0xFF,
                    .endpoints = {{},
                                  {UsbEndpoint{.address = 0x81,
                                               .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                               .max_packet_size = 64,
                                               .interval = 0}}},
            }};
        }
        [[nodiscard]] const char *name() const override {
            return "MultiAlt";
        }
        std::error_code bind_interfaces(VirtualDeviceHandler &, std::span<UsbInterface *>, UsbSpeed) override {
            return {};
        }
    };

    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .add(std::make_unique<MultiAltFunction>())
                         .build();
    EXPECT_TRUE(build) << build.error.message();
}

TEST(VirtualDeviceBuilder, EmptyFunctionListIsRejected) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678).build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDeviceBuilder, RejectsMoreThan255Interfaces) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .add(std::make_unique<DummyFunction>(0x81, std::nullopt, 256))
                         .build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDeviceBuilder, AttachFunctionRejectsMissingInterfaces) {
    std::vector<UsbInterface> interfaces(1);
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, std::move(interfaces));
    UvcCameraFunction function(std::make_unique<ColorBarSource>(320, 240, 15)); // 需要 2 个接口
    auto ec = attach_function(*device, function, 0);
    EXPECT_EQ(ec, make_error_code(ErrorType::INVALID_ARG));
}
