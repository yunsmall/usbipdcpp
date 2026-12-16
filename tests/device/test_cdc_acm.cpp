//  CDC ACM 测试：线路编码、状态通知、bulk IN/OUT 与描述符。

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/devices/CdcAcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/functions/CdcAcmFunction.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

namespace {

struct CdcFixture {
    UsbDevice device = make_device();
    CdcAcmHandlers cdc{device.interfaces[0], device.interfaces[1]};
    DeviceHandler core{device};
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers{
            test_support::non_owning(cdc.communication), test_support::non_owning(cdc.data)};

    static UsbDevice make_device() {
        auto device = UsbDevice::make("1-1", 0x1234, 0x5678,
                                      {CdcAcmCommunicationInterfaceHandler::make_interface(0x82),
                                       CdcAcmDataInterfaceHandler::make_interface(0x81, 0x01)},
                                      1, 1, 0x02 /* device class CDC */, {}, UsbSpeed::Full, {0, 1, 0},
                                      0x00, 0x00, 1, 1);
        device->assign_interface_numbers();
        return *device;
    }

    CdcFixture() {
        core.bind_interface(0, handlers[0]);
        core.bind_interface(1, handlers[1]);
        EXPECT_FALSE(core.setup_interface_handlers());
        SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }

    ControlResult comm_control(std::uint8_t request, std::uint16_t value, std::uint16_t index,
                               std::span<const std::uint8_t> out = {},
                               std::span<std::uint8_t> in = {}) {
        SetupPacket setup{
                .request_type = 0x21,
                .request = request,
                .value = value,
                .index = index,
                .length = static_cast<std::uint16_t>(out.empty() ? in.size() : out.size()),
        };
        return core.control(setup, out, in);
    }
};

} // namespace

TEST(CdcAcm, ConfiguresThreeEndpoints) {
    CdcFixture f;
    ASSERT_EQ(f.core.active_endpoints().size(), 3u);
    EXPECT_EQ(f.core.active_endpoints()[0].endpoint.address, 0x82);
    EXPECT_EQ(f.core.active_endpoints()[1].endpoint.address, 0x81);
    EXPECT_EQ(f.core.active_endpoints()[2].endpoint.address, 0x01);
}

TEST(CdcAcm, LineCodingRoundTrip) {
    CdcFixture f;
    std::array<std::uint8_t, 7> buffer{};
    auto result = f.comm_control(static_cast<std::uint8_t>(CdcAcmRequest::GetLineCoding), 0, 0, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 7u);
    EXPECT_EQ(buffer[0], 115200 & 0xFF);

    const LineCoding coding{
            .dwDTERate = 9600,
            .bCharFormat = 1,
            .bParityType = 2,
            .bDataBits = 7,
    };
    const auto bytes = coding.to_bytes();
    ASSERT_EQ(f.comm_control(static_cast<std::uint8_t>(CdcAcmRequest::SetLineCoding), 0, 0, bytes).action,
              ControlAction::Handled);
    EXPECT_EQ(f.cdc.communication.get_line_coding().dwDTERate, 9600u);
    EXPECT_EQ(f.cdc.communication.get_line_coding().bDataBits, 7);
}

TEST(CdcAcm, SubclassHooksReceiveHostRequests) {
    class HookComm final : public CdcAcmCommunicationInterfaceHandler {
    public:
        using CdcAcmCommunicationInterfaceHandler::CdcAcmCommunicationInterfaceHandler;

        void on_set_line_coding(const LineCoding &coding) override {
            last_coding = coding;
            ++line_coding_calls;
        }
        void on_set_control_line_state(const ControlSignalState &) override {
            ++control_line_calls;
        }
        void on_send_break(std::uint16_t) override {
            ++break_calls;
        }

        LineCoding last_coding{};
        int line_coding_calls = 0;
        int control_line_calls = 0;
        int break_calls = 0;
    };

    class HookData final : public CdcAcmDataInterfaceHandler {
    public:
        using CdcAcmDataInterfaceHandler::CdcAcmDataInterfaceHandler;

        void on_rts_changed(bool rts) override {
            rts_value = rts;
            ++rts_calls;
        }

        bool rts_value = false;
        int rts_calls = 0;
    };

    UsbDevice device = CdcFixture::make_device();
    HookComm comm(device.interfaces[0]);
    HookData data(device.interfaces[1]);
    comm.set_data_handler(&data);
    data.set_comm_handler(&comm);

    DeviceHandler core(device);
    core.bind_interface(0, test_support::non_owning(comm));
    core.bind_interface(1, test_support::non_owning(data));
    ASSERT_FALSE(core.setup_interface_handlers());
    SetupPacket set_config{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    ASSERT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);

    auto comm_control = [&](std::uint8_t request, std::uint16_t value, std::span<const std::uint8_t> out) {
        SetupPacket setup{
                .request_type = 0x21,
                .request = request,
                .value = value,
                .index = 0,
                .length = static_cast<std::uint16_t>(out.size()),
        };
        return core.control(setup, out, {});
    };

    const LineCoding coding{.dwDTERate = 9600, .bCharFormat = 1, .bParityType = 2, .bDataBits = 7};
    const auto coding_bytes = coding.to_bytes();
    ASSERT_EQ(comm_control(static_cast<std::uint8_t>(CdcAcmRequest::SetLineCoding), 0, coding_bytes).action,
              ControlAction::Handled);
    EXPECT_EQ(comm.line_coding_calls, 1);
    EXPECT_EQ(comm.last_coding.dwDTERate, 9600u);
    EXPECT_EQ(comm.last_coding.bDataBits, 7);

    ASSERT_EQ(comm_control(static_cast<std::uint8_t>(CdcAcmRequest::SetControlLineState), 0x0003, {}).action,
              ControlAction::Handled);
    EXPECT_EQ(comm.control_line_calls, 1);
    EXPECT_EQ(data.rts_calls, 1);
    EXPECT_TRUE(data.rts_value);

    ASSERT_EQ(comm_control(static_cast<std::uint8_t>(CdcAcmRequest::SetControlLineState), 0x0000, {}).action,
              ControlAction::Handled);
    EXPECT_EQ(data.rts_calls, 2);
    EXPECT_FALSE(data.rts_value);

    ASSERT_EQ(comm_control(static_cast<std::uint8_t>(CdcAcmRequest::SendBreak), 0x1234, {}).action,
              ControlAction::Handled);
    EXPECT_EQ(comm.break_calls, 1);
}

TEST(CdcAcm, BulkInAndOut) {
    CdcFixture f;
    const std::vector<std::uint8_t> tx{1, 2, 3, 4};
    EXPECT_EQ(f.cdc.data.send_data(tx), tx.size());

    std::array<std::uint8_t, 8> buffer{};
    const auto in = f.core.read_in(0x81, buffer);
    ASSERT_EQ(in.status, InStatus::Data);
    EXPECT_EQ(in.length, 4u);
    EXPECT_EQ(std::vector<std::uint8_t>(buffer.begin(), buffer.begin() + 4), tx);

    const std::array<std::uint8_t, 3> out{9, 8, 7};
    f.core.write_out(0x01, out);
    const auto received = f.cdc.data.try_take_out();
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(*received, (std::vector<std::uint8_t>{9, 8, 7}));
}

TEST(CdcAcm, OutZlpCarriesNoData) {
    CdcFixture f;
    const std::array<std::uint8_t, 0> zlp{};
    f.core.write_out(0x01, zlp);
    EXPECT_FALSE(f.cdc.data.try_take_out().has_value());
}

TEST(CdcAcm, OutRingWrapAndPartialReads) {
    CdcFixture f;
    for (int round = 0; round < 8; ++round) {
        const std::array<std::uint8_t, 3> out{static_cast<std::uint8_t>(round),
                                              static_cast<std::uint8_t>(round + 1),
                                              static_cast<std::uint8_t>(round + 2)};
        ASSERT_TRUE(f.cdc.data.can_receive(0x01, out.size()));
        f.core.write_out(0x01, out);
        const auto received = f.cdc.data.try_take_out();
        ASSERT_TRUE(received.has_value());
        ASSERT_EQ(received->size(), out.size());
        EXPECT_EQ((*received)[0], out[0]);
        EXPECT_EQ((*received)[2], out[2]);
    }
}

TEST(CdcAcm, OutLengthCheckMatchesBufferCapacity) {
    CdcFixture f;
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_TRUE(f.cdc.data.can_receive(0x01, config::out_stream_bytes));
        EXPECT_FALSE(f.cdc.data.can_receive(0x01, config::out_stream_bytes + 1));
    }
    else {
        // 动态构建按需扩容，长度不设上限
        EXPECT_TRUE(f.cdc.data.can_receive(0x01, config::out_stream_bytes + 1));
    }
}

TEST(CdcAcm, OutTakeTimeout) {
    CdcFixture f;
    EXPECT_FALSE(f.cdc.data.try_take_out().has_value());
    // 无数据时阻塞取返回空（断连/超时语义由 take_out 注释约定）
    EXPECT_FALSE(f.cdc.data.take_out(1).has_value());
}

TEST(CdcAcm, SerialStateNotification) {
    CdcFixture f;
    f.cdc.communication.send_serial_state_notification(0x0003);
    std::array<std::uint8_t, 16> buffer{};
    const auto result = f.core.read_in(0x82, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 10u);
    EXPECT_EQ(buffer[0], 0xA1);
    EXPECT_EQ(buffer[1], 0x20);
    EXPECT_EQ(buffer[4], 0); // wIndex = 通信接口号
    EXPECT_EQ(buffer[8], 0x03);
}

TEST(CdcAcm, ClassDescriptorHasUnionWithDataInterface) {
    CdcFixture f;
    std::array<std::uint8_t, 255> descriptor_buffer{};
    const auto descriptor_length =
            f.cdc.communication.copy_class_specific_descriptor(descriptor_buffer);
    std::span<const std::uint8_t> descriptor(descriptor_buffer.data(), descriptor_length);
    ASSERT_EQ(descriptor.size(), 19u);
    // Header(5) + CallManagement(5) + ACM(4) + Union(5)
    EXPECT_EQ(descriptor[0], 5);
    EXPECT_EQ(descriptor[5], 5);
    EXPECT_EQ(descriptor[10], 4);
    EXPECT_EQ(descriptor[14], 5);
    EXPECT_EQ(descriptor[15], 0x24); // CS_INTERFACE
    EXPECT_EQ(descriptor[16], 0x06); // Union
    EXPECT_EQ(descriptor[17], 0);    // bMasterInterface
    EXPECT_EQ(descriptor[18], 1);    // bSlaveInterface0

    // Header 字段：bcdCDC=1.10（小端）
    EXPECT_EQ(descriptor[2], 0x00);
    EXPECT_EQ(descriptor[3], 0x10);
    EXPECT_EQ(descriptor[4], 0x01);
    // ACM 能力：支持 Line Coding 与 Serial State 通知
    EXPECT_EQ(descriptor[12], 0x02);
    EXPECT_EQ(descriptor[13], 0x02);
}

TEST(CdcAcm, DataInterfaceHasNoClassDescriptor) {
    auto interface = CdcAcmDataInterfaceHandler::make_interface(0x81, 0x01);
    CdcAcmDataInterfaceHandler handler(interface);
    std::array<std::uint8_t, 16> buffer{};
    EXPECT_EQ(handler.copy_class_specific_descriptor(buffer), 0u);
}

TEST(CdcAcm, LineCodingSerialization) {
    LineCoding coding{.dwDTERate = 115200, .bCharFormat = 1, .bParityType = 2, .bDataBits = 8};
    const auto bytes = coding.to_bytes();
    ASSERT_EQ(bytes.size(), 7u);
    EXPECT_EQ(bytes[0], 0x00); // 115200 = 0x1C200，小端
    EXPECT_EQ(bytes[1], 0xC2);
    EXPECT_EQ(bytes[2], 0x01);
    EXPECT_EQ(bytes[3], 0x00);
    EXPECT_EQ(bytes[4], 1);
    EXPECT_EQ(bytes[5], 2);
    EXPECT_EQ(bytes[6], 8);

    const auto restored = LineCoding::from_bytes(bytes);
    EXPECT_EQ(restored.dwDTERate, 115200u);
    EXPECT_EQ(restored.bCharFormat, 1);
    EXPECT_EQ(restored.bParityType, 2);
    EXPECT_EQ(restored.bDataBits, 8);
}

TEST(CdcAcm, LineCodingFromShortDataKeepsDefaults) {
    // 少于 7 字节时保持默认值，不能越界
    const std::array<std::uint8_t, 3> short_bytes{0x00, 0x01, 0x02};
    const auto coding = LineCoding::from_bytes(short_bytes);
    EXPECT_EQ(coding.dwDTERate, 115200u);
    EXPECT_EQ(coding.bCharFormat, 0);
    EXPECT_EQ(coding.bParityType, 0);
    EXPECT_EQ(coding.bDataBits, 8);
}

TEST(CdcAcm, ControlSignalStateRoundTrip) {
    ControlSignalState state{.dtr = true, .rts = false};
    auto restored = ControlSignalState::from_uint16(state.to_uint16());
    EXPECT_TRUE(restored.dtr);
    EXPECT_FALSE(restored.rts);

    state = {.dtr = false, .rts = true};
    restored = ControlSignalState::from_uint16(state.to_uint16());
    EXPECT_FALSE(restored.dtr);
    EXPECT_TRUE(restored.rts);

    state = {.dtr = true, .rts = true};
    restored = ControlSignalState::from_uint16(state.to_uint16());
    EXPECT_TRUE(restored.dtr);
    EXPECT_TRUE(restored.rts);
}

TEST(CdcAcm, ShortSetLineCodingKeepsDefaults) {
    CdcFixture f;
    // 少于 7 字节：按实际字节解析，缺失字段保持默认值，不能 STALL
    const std::array<std::uint8_t, 3> short_data{0x00, 0x01, 0x02};
    EXPECT_EQ(f.comm_control(static_cast<std::uint8_t>(CdcAcmRequest::SetLineCoding), 0, 0, short_data)
                      .action,
              ControlAction::Handled);
    const auto coding = f.cdc.communication.get_line_coding();
    EXPECT_EQ(coding.dwDTERate, 115200u);
    EXPECT_EQ(coding.bCharFormat, 0);
    EXPECT_EQ(coding.bParityType, 0);
    EXPECT_EQ(coding.bDataBits, 8);
}

// ==================== 功能装配 ====================

namespace {

DeviceHandler *built_core(const std::shared_ptr<UsbDevice> &device) {
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device->handler);
    if (!bridge) {
        return nullptr;
    }
    return dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
}

} // namespace

TEST(CdcAcmFunction, InterfaceTemplatesMatchDescriptorLayout) {
    CdcAcmFunction function;
    auto interfaces = function.make_interfaces(UsbSpeed::Full);
    ASSERT_EQ(interfaces.size(), 2u);
    EXPECT_EQ(interfaces[0].interface_class, 0x02);     // CDC
    EXPECT_EQ(interfaces[0].interface_subclass, 0x02);  // ACM
    EXPECT_EQ(interfaces[0].interface_protocol, 0x01);  // AT commands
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
                         .set_speed(UsbSpeed::Full)
                         .add(make_cdc_acm_function())
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2u);
    EXPECT_EQ(device.interfaces[0].interface_number, 0);
    EXPECT_EQ(device.interfaces[1].interface_number, 1);
    auto *core = built_core(build.device);
    ASSERT_NE(core, nullptr);
    ASSERT_NE(core->interface_handler(0), nullptr);
    ASSERT_NE(core->interface_handler(1), nullptr);
    EXPECT_EQ(device.device_class, 0x02);

    const auto iad = core->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->iFunction, core->interface_string_index(0));
}

TEST(CdcAcmFunction, IadIsEmittedBeforeFirstInterface) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .set_speed(UsbSpeed::Full)
                         .add(make_cdc_acm_function())
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    auto *core = built_core(build.device);
    ASSERT_NE(core, nullptr);

    std::array<std::uint8_t, 512> descriptor{};
    const SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::Configuration) << 8),
            .index = 0,
            .length = static_cast<std::uint16_t>(descriptor.size()),
    };
    const auto result = core->control(setup, {}, descriptor);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_GT(result.length, 9u + 8u + 9u);
    // 配置描述符头 9 字节，紧接着必须是 IAD，然后才是接口 0 描述符
    EXPECT_EQ(descriptor[9], 8);
    EXPECT_EQ(descriptor[10], 0x0B); // InterfaceAssociation
    EXPECT_EQ(descriptor[11], 0);    // bFirstInterface
    EXPECT_EQ(descriptor[12], 2);    // bInterfaceCount
    EXPECT_EQ(descriptor[17], 9);
    EXPECT_EQ(descriptor[18], 0x04); // Interface
    EXPECT_EQ(descriptor[19], 0);    // bInterfaceNumber
}
