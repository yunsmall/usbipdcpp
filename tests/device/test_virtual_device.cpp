// 装配测试：with_device_handler 接桥、builder 用功能装配设备。

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/OsDescriptorProvider.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

/// 测试用单端点功能：接口数与端点地址由测试指定
class TestFunction final : public VirtualFunction {
public:
    TestFunction(std::uint8_t endpoint, std::size_t count = 1) : endpoint(endpoint), count(count) {
    }

    [[nodiscard]] std::size_t interface_count() const override {
        return count;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override {
        (void) speed;
        std::vector<UsbInterface> interfaces;
        for (std::size_t i = 0; i < count; ++i) {
            interfaces.push_back(KeyboardHandler::make_interface(
                    static_cast<std::uint8_t>(endpoint + i)));
        }
        return interfaces;
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed speed) override {
        (void) speed;
        for (auto *interface: interfaces) {
            device_handler.bind_interface(*interface, std::make_shared<KeyboardHandler>(*interface));
        }
        return {};
    }

    [[nodiscard]] const char *name() const override {
        return "test";
    }

private:
    std::uint8_t endpoint;
    std::size_t count;
};

/// 只声明需要 MS OS 描述符、不自己配置的功能；用于验证 builder 的能力
/// 校验发生在绑定接口之前
class MsOsRequiringFunction final : public VirtualFunction {
public:
    explicit MsOsRequiringFunction(std::uint8_t endpoint) : endpoint(endpoint) {
    }

    [[nodiscard]] std::size_t interface_count() const override {
        return 1;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed) const override {
        return {KeyboardHandler::make_interface(endpoint)};
    }

    [[nodiscard]] bool requires_feature(DeviceFeature feature) const override {
        return feature == DeviceFeature::MsOsDescriptors;
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed) override {
        device_handler.bind_interface(*interfaces[0], std::make_shared<KeyboardHandler>(*interfaces[0]));
        return {};
    }

    [[nodiscard]] const char *name() const override {
        return "ms-os-requiring";
    }

private:
    std::uint8_t endpoint;
};

class RejectingFeatureHandler final : public DeviceHandler {
public:
    using DeviceHandler::DeviceHandler;

    [[nodiscard]] bool supports_feature(DeviceFeature) const override {
        return false;
    }
};

/// 非 MS OS 的操作系统描述符提供者：验证 DeviceHandler 不再特判 Windows
class FakeOsProvider final : public OsDescriptorProvider {
public:
    explicit FakeOsProvider(std::uint8_t index) : index(index) {
    }

    [[nodiscard]] bool claims_special_string(std::uint8_t value) const override {
        return value == index;
    }

    [[nodiscard]] std::size_t special_string(std::uint8_t value,
                                             std::span<std::uint8_t> out) const override {
        if (value != index) {
            return 0;
        }
        if (out.size() >= 2) {
            out[0] = 0xAA;
            out[1] = 0xBB;
        }
        return 2;
    }

    [[nodiscard]] bool claims_control(const SetupPacket &setup) const override {
        return setup.request_type == 0xC0 && setup.request == 0x42;
    }

    [[nodiscard]] bool control(const SetupPacket &, std::span<std::uint8_t> in_buffer,
                               ControlResult &result) const override {
        if (!in_buffer.empty()) {
            in_buffer[0] = 0x5A;
        }
        result = ControlResult::data_in(in_buffer.empty() ? 0 : 1);
        return true;
    }

private:
    std::uint8_t index;
};

} // namespace

TEST(VirtualDevice, OsDescriptorProvidersAreGeneric) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {});
    DeviceHandler core{*device};
    ASSERT_FALSE(core.setup_interface_handlers());
    auto provider = std::make_shared<FakeOsProvider>(0x10);
    ASSERT_FALSE(core.add_os_descriptor_provider(provider));

    std::array<std::uint8_t, 8> out{};
    std::uint32_t status = 0;
    EXPECT_EQ(core.copy_string_descriptor(0x10, core.get_string_language_id(), out, &status), 2u);
    EXPECT_EQ(out[0], 0xAA);
    EXPECT_EQ(out[1], 0xBB);

    const SetupPacket setup{
            .request_type = 0xC0,
            .request = 0x42,
            .value = 0,
            .index = 0,
            .length = 1,
    };
    const auto result = core.control(setup, {}, out);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 1u);
    EXPECT_EQ(out[0], 0x5A);
}

TEST(VirtualDevice, OsDescriptorProviderConflictsAreRejected) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {});
    DeviceHandler core{*device};
    ASSERT_FALSE(core.setup_interface_handlers());
    ASSERT_FALSE(core.add_os_descriptor_provider(std::make_shared<FakeOsProvider>(0x10)));
    const auto ec = core.add_os_descriptor_provider(std::make_shared<FakeOsProvider>(0x10));
    EXPECT_EQ(ec, make_error_code(ErrorType::OS_DESCRIPTOR_CONFLICT));
}

TEST(VirtualDevice, WithDeviceHandlerInstallsBridge) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core, nullptr);
    ASSERT_NE(device->handler, nullptr);
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device->handler);
    ASSERT_NE(bridge, nullptr);
    EXPECT_EQ(bridge->device_handler().get(), core.get());
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());

    const SetupPacket get_config{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetConfiguration),
            .value = 0,
            .index = 0,
            .length = 1,
    };
    std::array<std::uint8_t, 1> buffer{};
    EXPECT_EQ(core->control(get_config, {}, buffer).action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 0); // 未配置
}

TEST(VirtualDevice, SetupBuildsClassDescriptor) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());

    const SetupPacket get_config{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(DescriptorType::Configuration) << 8,
            .index = 0,
            .length = 9,
    };
    std::array<std::uint8_t, 9> buffer{};
    const auto result = core->control(get_config, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::Configuration));
}

TEST(VirtualDevice, MsOsDescriptorStringAndCompatibleId) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());
    core->set_ms_os_descriptor(MsOsDescriptor{"RNDIS", "5162001"});

    std::array<std::uint8_t, 32> string_buffer{};
    const SetupPacket get_string{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(DescriptorType::String) << 8 | 0xEE,
            .index = 0x0409,
            .length = string_buffer.size(),
    };
    auto result = core->control(get_string, {}, string_buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 18u);
    EXPECT_EQ(string_buffer[0], 18);
    EXPECT_EQ(string_buffer[2], 'M');
    EXPECT_EQ(string_buffer[3], 0);
    EXPECT_EQ(string_buffer[16], 0x01); // bMS_VendorCode

    std::array<std::uint8_t, 64> compat_buffer{};
    const SetupPacket get_compat{
            .request_type = 0xC0, // IN | Vendor | Device
            .request = 0x01,
            .value = 0,
            .index = 4,
            .length = compat_buffer.size(),
    };
    result = core->control(get_compat, {}, compat_buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 40u);
    EXPECT_EQ(compat_buffer[16], 0); // bFirstInterface
    EXPECT_EQ(compat_buffer[18], 'R');
    EXPECT_EQ(compat_buffer[19], 'N');
    EXPECT_EQ(compat_buffer[20], 'D');
    EXPECT_EQ(compat_buffer[21], 'I');
    EXPECT_EQ(compat_buffer[22], 'S');
    EXPECT_EQ(compat_buffer[26], '5');
}

TEST(VirtualDeviceBuilder, NumbersInterfacesAndAppliesDeviceFields) {
    VirtualDeviceBuilder builder("2-1", 0x1234, 0x5678);
    builder.set_speed(UsbSpeed::Full)
            .set_path("/test/builder")
            .set_device_bcd(Version{1, 2, 3})
            .add(std::make_unique<TestFunction>(0x81, 2));
    auto build = builder.build();
    ASSERT_TRUE(build) << build.error.message();
    const auto &interfaces = build.device->interfaces;
    ASSERT_EQ(interfaces.size(), 2u);
    EXPECT_EQ(interfaces[0].interface_number, 0);
    EXPECT_EQ(interfaces[1].interface_number, 1);
    EXPECT_EQ(build.device->path, "/test/builder");
    EXPECT_EQ(build.device->device_bcd.major, 1);
    EXPECT_EQ(build.device->device_bcd.minor, 2);
    EXPECT_EQ(build.device->device_bcd.patch, 3);
}

TEST(VirtualDeviceBuilder, SetInterfaceStringOverridesDefaultAndValidatesNumber) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .add(std::make_unique<TestFunction>(0x81, 2))
                         .set_interface_string(0, L"Custom Zero")
                         .set_interface_string(1, L"")
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    const auto &interfaces = build.device->interfaces;
    ASSERT_EQ(interfaces.size(), 2u);
    EXPECT_EQ(interfaces[0].interface_string, L"Custom Zero");
    EXPECT_TRUE(interfaces[1].interface_string.empty());

    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(build.device->handler);
    ASSERT_NE(bridge, nullptr);
    auto *core = dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
    ASSERT_NE(core, nullptr);
    EXPECT_NE(core->interface_string_index(0), 0);
    EXPECT_EQ(core->interface_string_index(1), 0);

    auto bad = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                       .add(std::make_unique<TestFunction>(0x81, 1))
                       .set_interface_string(1, L"Missing")
                       .build();
    EXPECT_FALSE(bad);
    EXPECT_EQ(bad.error, make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDeviceBuilder, RejectsDuplicateEndpointAddress) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    // 两个接口都声明 0x81：端点号设备内必须唯一
    builder.add(std::make_unique<TestFunction>(0x81, 1));
    builder.add(std::make_unique<TestFunction>(0x81, 1));
    auto build = builder.build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::ENDPOINT_CONFLICT));
}

TEST(VirtualDeviceBuilder, RejectsUnsupportedFeature) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    builder.add(std::make_unique<MsOsRequiringFunction>(0x81));
    builder.with_device_handler<RejectingFeatureHandler>();
    auto build = builder.build();
    ASSERT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::DEVICE_FEATURE_UNSUPPORTED));
}

TEST(VirtualDeviceBuilder, DefaultHandlerSatisfiesMsOsFeature) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    builder.add(std::make_unique<MsOsRequiringFunction>(0x81));
    auto build = builder.build();
    ASSERT_TRUE(build) << build.error.message();
}

TEST(VirtualDeviceBuilder, RejectsEmptyBuilder) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    auto build = builder.build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::INVALID_ARG));
}

// ==================== IAD 登记 ====================

namespace {

struct TwoInterfaceCore {
    std::shared_ptr<UsbDevice> device;
    std::unique_ptr<DeviceHandler> core;
};

TwoInterfaceCore make_two_interface_core() {
    auto device = UsbDevice::make(
            "1-1", 0x1234, 0x5678,
            {KeyboardHandler::make_interface(0x81), KeyboardHandler::make_interface(0x82)});
    device->assign_interface_numbers();
    auto core = std::make_unique<DeviceHandler>(*device);
    core->bind_interface<KeyboardHandler>(0);
    core->bind_interface<KeyboardHandler>(1);
    EXPECT_FALSE(core->setup_interface_handlers());
    return {std::move(device), std::move(core)};
}

} // namespace

TEST(VirtualDevice, IadRegistersAndFillsFirstInterface) {
    auto f = make_two_interface_core();
    EXPECT_FALSE(f.core->add_interface_association(0, IadDesc::make(2, 0x03, 0x00, 0x00)));

    const auto iad = f.core->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x03);
    // iFunction 自动取功能首个接口的 iInterface 索引
    EXPECT_NE(iad->iFunction, 0);
    EXPECT_EQ(iad->iFunction, f.core->interface_string_index(0));
    EXPECT_FALSE(f.core->get_interface_association(1).has_value());
}

TEST(VirtualDevice, IadRejectsMissingInterface) {
    auto f = make_two_interface_core();
    EXPECT_EQ(f.core->add_interface_association(5, IadDesc::make(1, 0x03, 0, 0)),
              make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDevice, IadRejectsCountOverflow) {
    auto f = make_two_interface_core();
    EXPECT_EQ(f.core->add_interface_association(0, IadDesc::make(3, 0x03, 0, 0)),
              make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDevice, IadRejectsMalformedDescriptor) {
    auto f = make_two_interface_core();
    IadDesc malformed{};
    malformed.bLength = 0;
    EXPECT_EQ(f.core->add_interface_association(0, malformed),
              make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDevice, IadRejectsOverlap) {
    auto device = UsbDevice::make(
            "1-1", 0x1234, 0x5678,
            {KeyboardHandler::make_interface(0x81), KeyboardHandler::make_interface(0x82),
             KeyboardHandler::make_interface(0x83)});
    device->assign_interface_numbers();
    DeviceHandler core(*device);
    core.bind_interface<KeyboardHandler>(0);
    core.bind_interface<KeyboardHandler>(1);
    core.bind_interface<KeyboardHandler>(2);
    ASSERT_FALSE(core.setup_interface_handlers());

    EXPECT_FALSE(core.add_interface_association(0, IadDesc::make(2, 0x03, 0, 0)));
    EXPECT_EQ(core.add_interface_association(1, IadDesc::make(2, 0x03, 0, 0)),
              make_error_code(ErrorType::INTERFACE_ASSOCIATION_CONFLICT));
}

// ==================== MS OS 描述符请求 ====================

TEST(VirtualDevice, MsOsCompatIdRequestReturnsDescriptor) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());
    core->set_ms_os_descriptor(MsOsDescriptor{"RNDIS", "5162001"});

    std::array<std::uint8_t, 40> buffer{};
    const SetupPacket setup{
            .request_type = 0xC0, // Vendor | Device | IN
            .request = 0x01,      // bMS_VendorCode
            .value = 0,
            .index = 4,
            .length = buffer.size(),
    };
    const auto result = core->control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 40u);
    // 40 字节 = 16 字节头 + 24 字节功能节
    EXPECT_EQ(buffer[0], 40);
    EXPECT_EQ(buffer[1], 0);
    EXPECT_EQ(buffer[4], 0x00); // bcdVersion = 0x0100
    EXPECT_EQ(buffer[5], 0x01);
    EXPECT_EQ(buffer[8], 1); // bCount
    EXPECT_EQ(std::string(buffer.begin() + 18, buffer.begin() + 23), "RNDIS");
    EXPECT_EQ(std::string(buffer.begin() + 26, buffer.begin() + 33), "5162001");
}

TEST(VirtualDevice, MsOsCompatIdRejectsWrongParameters) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());
    core->set_ms_os_descriptor(MsOsDescriptor{"RNDIS", "5162001"});

    std::array<std::uint8_t, 40> buffer{};
    const auto request = [&](std::uint8_t type, std::uint8_t req, std::uint16_t value,
                             std::uint16_t index) {
        const SetupPacket setup{
                .request_type = type,
                .request = req,
                .value = value,
                .index = index,
                .length = buffer.size(),
        };
        return core->control(setup, {}, buffer).action;
    };
    EXPECT_EQ(request(0xC0, 0x01, 0, 5), ControlAction::Stall);  // 错误 wIndex
    EXPECT_EQ(request(0xC0, 0x01, 1, 4), ControlAction::Stall);  // 错误 wValue
    EXPECT_EQ(request(0xC0, 0x02, 0, 4), ControlAction::Stall);  // 错误请求号
    EXPECT_EQ(request(0x40, 0x01, 0, 4), ControlAction::Stall);  // OUT 方向

    // 自定义 vendor code
    core->set_ms_os_descriptor(MsOsDescriptor{"RNDIS", "5162001", 0x42});
    EXPECT_EQ(request(0xC0, 0x42, 0, 4), ControlAction::DataIn);
}

TEST(VirtualDevice, MsOsCompatIdTruncatedByBufferLength) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());
    core->set_ms_os_descriptor(MsOsDescriptor{"RNDIS", "5162001"});

    std::array<std::uint8_t, 10> buffer{};
    const SetupPacket setup{
            .request_type = 0xC0,
            .request = 0x01,
            .value = 0,
            .index = 4,
            .length = buffer.size(),
    };
    const auto result = core->control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 10u);
}

TEST(VirtualDevice, MsOsCompatIdNotConfiguredStalls) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());

    std::array<std::uint8_t, 40> buffer{};
    const SetupPacket setup{
            .request_type = 0xC0,
            .request = 0x01,
            .value = 0,
            .index = 4,
            .length = buffer.size(),
    };
    EXPECT_EQ(core->control(setup, {}, buffer).action, ControlAction::Stall);
}

// ==================== Builder 复合功能/IAD ====================

namespace {

/// 每个接口一个端点的功能；可声明 IAD 与设备级类信息
class CompositeFunction final : public VirtualFunction {
public:
    CompositeFunction(std::vector<std::uint8_t> endpoints,
                      std::optional<DeviceClassInfo> device_class = std::nullopt,
                      bool with_iad = false) :
        endpoints_(std::move(endpoints)), device_class_(device_class), with_iad_(with_iad) {
    }

    [[nodiscard]] std::size_t interface_count() const override {
        return endpoints_.size();
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed) const override {
        std::vector<UsbInterface> interfaces;
        for (const auto endpoint: endpoints_) {
            interfaces.push_back(KeyboardHandler::make_interface(endpoint));
        }
        return interfaces;
    }

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override {
        return device_class_;
    }

    [[nodiscard]] std::optional<IadDesc> interface_association() const override {
        if (!with_iad_) {
            return std::nullopt;
        }
        const auto class_code = device_class_ ? device_class_->class_code : std::uint8_t{0x03};
        return IadDesc::make(static_cast<std::uint8_t>(endpoints_.size()), class_code, 0x00, 0x00);
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed) override {
        for (auto *interface: interfaces) {
            device_handler.bind_interface(*interface, std::make_shared<KeyboardHandler>(*interface));
        }
        return {};
    }

    [[nodiscard]] const char *name() const override {
        return "composite";
    }

private:
    std::vector<std::uint8_t> endpoints_;
    std::optional<DeviceClassInfo> device_class_;
    bool with_iad_;
};

/// 只用于数量上限测试：产生 N 个无端点接口
class ManyInterfacesFunction final : public VirtualFunction {
public:
    explicit ManyInterfacesFunction(std::size_t count) : count_(count) {
    }

    [[nodiscard]] std::size_t interface_count() const override {
        return count_;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed) const override {
        return std::vector<UsbInterface>(count_);
    }

    std::error_code bind_interfaces(DeviceHandler &, std::span<UsbInterface *>, UsbSpeed) override {
        return {};
    }

    [[nodiscard]] const char *name() const override {
        return "many";
    }

private:
    std::size_t count_;
};

} // namespace

TEST(VirtualDeviceBuilder, CompositeFunctionsGetIndependentIads) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x81, 0x82},
                                                    DeviceClassInfo{0x03, 0, 0}, true));
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x83, 0x84},
                                                    DeviceClassInfo{0x03, 0, 0}, true));
    auto build = builder.build();
    ASSERT_TRUE(build) << build.error.message();
    ASSERT_EQ(build.device->interfaces.size(), 4u);
    EXPECT_EQ(build.device->interfaces[0].interface_number, 0);
    EXPECT_EQ(build.device->interfaces[3].interface_number, 3);

    auto core = ensure_virtual_device_handler(*build.device);
    ASSERT_NE(core, nullptr);
    const auto first = core->get_interface_association(0);
    const auto second = core->get_interface_association(2);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(first->bFirstInterface, 0);
    EXPECT_EQ(first->bInterfaceCount, 2);
    EXPECT_EQ(second->bFirstInterface, 2);
    EXPECT_EQ(second->bInterfaceCount, 2);
}

TEST(VirtualDeviceBuilder, ThreeFunctionsGetSequentialInterfaces) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x81, 0x82}));
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x83}));
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x84, 0x85}));
    auto build = builder.build();
    ASSERT_TRUE(build) << build.error.message();
    ASSERT_EQ(build.device->interfaces.size(), 5u);
    for (std::size_t i = 0; i < build.device->interfaces.size(); ++i) {
        EXPECT_EQ(build.device->interfaces[i].interface_number, i);
    }
}

TEST(VirtualDeviceBuilder, DuplicateSameClassFunctionsAreSupported) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x81},
                                                    DeviceClassInfo{0x03, 0, 0}));
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x82},
                                                    DeviceClassInfo{0x03, 0, 0}));
    auto build = builder.build();
    ASSERT_TRUE(build) << build.error.message();
    EXPECT_EQ(build.device->device_class, 0x03);
}

TEST(VirtualDeviceBuilder, DeviceClassConflictRequiresExplicitChoice) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x81},
                                                    DeviceClassInfo{0x03, 0, 0}));
    builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x82},
                                                    DeviceClassInfo{0x08, 0, 0}));
    auto build = builder.build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::DEVICE_CLASS_CONFLICT));

    // 显式指定后可以装配
    VirtualDeviceBuilder explicit_builder("1-1", 0x1234, 0x5678);
    explicit_builder.set_device_class(0xEF, 0x02, 0x01);
    explicit_builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x81},
                                                             DeviceClassInfo{0x03, 0, 0}));
    explicit_builder.add(std::make_unique<CompositeFunction>(std::vector<std::uint8_t>{0x82},
                                                             DeviceClassInfo{0x08, 0, 0}));
    auto explicit_build = explicit_builder.build();
    ASSERT_TRUE(explicit_build) << explicit_build.error.message();
    EXPECT_EQ(explicit_build.device->device_class, 0xEF);
    EXPECT_EQ(explicit_build.device->device_subclass, 0x02);
    EXPECT_EQ(explicit_build.device->device_protocol, 0x01);
}

TEST(VirtualDeviceBuilder, RejectsMoreThan255Interfaces) {
    VirtualDeviceBuilder builder("1-1", 0x1234, 0x5678);
    builder.add(std::make_unique<ManyInterfacesFunction>(256));
    auto build = builder.build();
    EXPECT_FALSE(build);
    EXPECT_EQ(build.error, make_error_code(ErrorType::INVALID_ARG));
}

namespace {

/// 不碰端点的空 handler：只用于装配阶段验证
class EmptyInterfaceHandler final : public VirtualInterfaceHandler {
public:
    explicit EmptyInterfaceHandler(UsbInterface &interface) : VirtualInterfaceHandler(interface) {
    }
};

/// 同一接口 alt0 空、alt1 有端点（UVC/UAC 形态）
class MultiAltFunction final : public VirtualFunction {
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

    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed) override {
        device_handler.bind_interface(*interfaces[0],
                                      std::make_shared<EmptyInterfaceHandler>(*interfaces[0]));
        return {};
    }
};

} // namespace

TEST(VirtualDeviceBuilder, AllowsSameEndpointAcrossAlternateSettingsOfOneInterface) {
    // 同一接口的 alt0/alt1 复用端点地址是合法的（UVC/UAC 的典型形态）
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .set_speed(UsbSpeed::High)
                         .add(std::make_unique<MultiAltFunction>())
                         .build();
    EXPECT_TRUE(build) << build.error.message();
}

TEST(VirtualDeviceBuilder, AttachFunctionRejectsMissingInterfaces) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    CompositeFunction function({0x82, 0x83});
    EXPECT_EQ(attach_function(*device, function, 0), make_error_code(ErrorType::INVALID_ARG));
}

TEST(VirtualDevice, MsOsSpecialStringNotConfiguredFallsThrough) {
    // 没配置 MS OS 描述符时，字符串 0xEE 只是普通未知索引，必须 STALL，
    // 不能凭空返回 MSFT 签名误导 Windows
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());

    std::array<std::uint8_t, 32> buffer{};
    const SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(DescriptorType::String) << 8 | 0xEE,
            .index = 0x0409,
            .length = buffer.size(),
    };
    EXPECT_EQ(core->control(setup, {}, buffer).action, ControlAction::Stall);
}

TEST(VirtualDevice, MsOsSpecialStringUsesCustomVendorCode) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    auto core = device->with_device_handler<DeviceHandler>();
    ASSERT_NE(core->bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core->setup_interface_handlers());
    core->set_ms_os_descriptor(MsOsDescriptor{"WINUSB", "SUB", 0x42});

    std::array<std::uint8_t, 32> string_buffer{};
    const SetupPacket get_string{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(DescriptorType::String) << 8 | 0xEE,
            .index = 0x0409,
            .length = string_buffer.size(),
    };
    const auto result = core->control(get_string, {}, string_buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(string_buffer[16], 0x42); // bMS_VendorCode

    // Compatible ID 必须用同一个自定义 vendor code
    std::array<std::uint8_t, 40> compat{};
    const SetupPacket get_compat{
            .request_type = 0xC0,
            .request = 0x42,
            .value = 0,
            .index = MS_OS_COMPAT_ID_WINDEX,
            .length = compat.size(),
    };
    EXPECT_EQ(core->control(get_compat, {}, compat).action, ControlAction::DataIn);
    EXPECT_EQ(std::string(compat.begin() + 18, compat.begin() + 24), "WINUSB");
}
