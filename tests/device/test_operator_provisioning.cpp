// 端点传输操作器的装配测试：操作器由接口 handler 自己提供，DeviceHandler
// 在 setup_interface_handlers 阶段自动按端点接线，调用方不需要注册。

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <span>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

UsbInterface make_vendor_interface(std::uint8_t in_ep) {
    return UsbInterface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .endpoints = {{UsbEndpoint{.address = in_ep,
                                       .attributes = 0x03,
                                       .max_packet_size = 64,
                                       .interval = 1}}},
    };
}

class PlainHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;
};

/// 接口 handler 自己继承 TransferOperator，直接返回 this；不需要额外的
/// 成员对象或所有权包装
class SelfOperatorHandler final : public VirtualInterfaceHandler, public GenericTransferOperator {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    [[nodiscard]] TransferOperator *get_transfer_operator() override {
        return this;
    }
};

/// 另一种写法：操作器是 handler 的成员，返回成员地址（MSC 用这种）
class MemberOperatorHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    [[nodiscard]] TransferOperator *get_transfer_operator() override {
        return &op;
    }

    GenericTransferOperator op;
};

struct Fixture {
    std::shared_ptr<UsbDevice> device = UsbDevice::make(
            "1-1", 0x1234, 0x5678,
            {make_vendor_interface(0x81), make_vendor_interface(0x82)});
    DeviceHandler core{*device};
    VirtualDeviceUrbBridge bridge{*device, test_support::non_owning(core)};
    PlainHandler first{device->interfaces[0]};
    PlainHandler second{device->interfaces[1]};

    Fixture() {
        device->assign_interface_numbers();
        core.bind_interface(0, test_support::non_owning(first));
        core.bind_interface(1, test_support::non_owning(second));
        EXPECT_FALSE(core.setup_interface_handlers());
    }

    [[nodiscard]] TransferOperator *operator_for(std::uint8_t ep) const {
        return bridge.transfer_operator()->get_operator_for_ep(ep);
    }
};

TEST(DeviceOperatorProvisioning, DefaultOperatorIsAllocatedPerInterface) {
    Fixture f;
    const auto *first = f.operator_for(0x81);
    const auto *second = f.operator_for(0x82);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    // 每个接口独立一个通用操作器；共享一个会让并发传输互相抢池槽
    EXPECT_NE(first, second);
    EXPECT_NE(dynamic_cast<const GenericTransferOperator *>(first), nullptr);
    EXPECT_NE(dynamic_cast<const GenericTransferOperator *>(second), nullptr);
}

TEST(DeviceOperatorProvisioning, HandlerCanProvideItself) {
    auto device = UsbDevice::make("1-2", 0x1234, 0x5679, {make_vendor_interface(0x81)});
    device->assign_interface_numbers();
    DeviceHandler core{*device};
    VirtualDeviceUrbBridge bridge{*device, test_support::non_owning(core)};
    SelfOperatorHandler handler{device->interfaces[0]};
    core.bind_interface(0, test_support::non_owning(handler));

    ASSERT_FALSE(core.setup_interface_handlers());
    EXPECT_EQ(bridge.transfer_operator()->get_operator_for_ep(0x81),
              static_cast<TransferOperator *>(&handler));
}

TEST(DeviceOperatorProvisioning, HandlerCanProvideMemberOperator) {
    auto device = UsbDevice::make("1-4", 0x1234, 0x5681, {make_vendor_interface(0x81)});
    device->assign_interface_numbers();
    DeviceHandler core{*device};
    VirtualDeviceUrbBridge bridge{*device, test_support::non_owning(core)};
    MemberOperatorHandler handler{device->interfaces[0]};
    core.bind_interface(0, test_support::non_owning(handler));

    ASSERT_FALSE(core.setup_interface_handlers());
    EXPECT_EQ(bridge.transfer_operator()->get_operator_for_ep(0x81), static_cast<TransferOperator *>(&handler.op));
}

TEST(DeviceOperatorProvisioning, DcdWithoutUrbHookDoesNotCreateOperators) {
    // DCD 后端不安装 endpoint_operator 钩子；setup 不应该为接口分配
    // 运行期用不到的传输池。这里只能从外部行为验证 setup 成功且不要求
    // handler 提供操作器。
    auto device = UsbDevice::make("1-3", 0x1234, 0x5680, {make_vendor_interface(0x81)});
    device->assign_interface_numbers();
    DeviceHandler core{*device};
    PlainHandler handler{device->interfaces[0]};
    core.bind_interface(0, test_support::non_owning(handler));
    EXPECT_FALSE(core.setup_interface_handlers());
}

} // namespace
