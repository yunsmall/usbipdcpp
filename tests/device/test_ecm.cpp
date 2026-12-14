//  ECM 测试：类描述符、MAC 字符串、包过滤、通知与 bulk 帧重组。

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/EcmConstants.h"
#include "usbipdcpp/device/network_backends/NetworkBackend.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/functions/EcmFunction.h"

#include "non_owning.h"
#include "usbipdcpp/device/devices/EcmVirtualInterfaceHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

namespace {

class MockBackend final : public NetworkBackend {
public:
    void send_frame(const std::uint8_t *data, std::size_t size) override {
        count_rx(size);
        received.emplace_back(data, data + size);
    }

    void emit(const std::vector<std::uint8_t> &frame) {
        send_to_host(frame.data(), frame.size());
    }

    std::vector<std::vector<std::uint8_t>> received;
};

struct EcmFixture {
    MockBackend backend;
    UsbDevice device = make_device();
    EcmCommunicationInterfaceHandler communication{device.interfaces[0], {0x02, 0x12, 0x34, 0x56, 0x78, 0x9A}};
    EcmDataInterfaceHandler data{device.interfaces[1], &backend};
    std::unique_ptr<DeviceHandler> core;

    static UsbDevice make_device() {
        auto created = UsbDevice::make(
                "1-1", 0x1234, 0x5678,
                {EcmCommunicationInterfaceHandler::make_interface(0x83), EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64)},
                1, 1, 0x02, {}, UsbSpeed::Full, {0, 1, 0}, 0x00, 0x00, 1, 1);
        created->assign_interface_numbers();
        return *created;
    }

    EcmFixture() {
        communication.set_interface_number(0);
        data.set_interface_number(1);
        communication.set_data_handler(&data);
        core = std::make_unique<DeviceHandler>(device);
        core->bind_interface(0, test_support::non_owning(communication));
        core->bind_interface(1, test_support::non_owning(data));
        EXPECT_FALSE(core->setup_interface_handlers());
        const SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core->control(set_config, {}, {}).action, ControlAction::Handled);
        const SetupPacket set_alt{
                .request_type = 0x01,
                .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
                .value = 1,
                .index = 1,
                .length = 0,
        };
        EXPECT_EQ(core->control(set_alt, {}, {}).action, ControlAction::Handled);
    }
};

ControlResult class_control(DeviceHandler &core, std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                            std::uint16_t index, std::span<const std::uint8_t> out = {},
                            std::span<std::uint8_t> in = {}) {
    const SetupPacket setup{
            .request_type = request_type,
            .request = request,
            .value = value,
            .index = index,
            .length = static_cast<std::uint16_t>(out.empty() ? in.size() : out.size()),
    };
    return core.control(setup, out, in);
}

} // namespace

TEST(Ecm, DescriptorAndMacString) {
    EcmFixture f;
    std::array<std::uint8_t, 255> descriptor_buffer{};
    const auto descriptor_length =
            f.communication.copy_class_specific_descriptor(descriptor_buffer);
    std::span<const std::uint8_t> descriptor(descriptor_buffer.data(), descriptor_length);
    ASSERT_EQ(descriptor.size(), 23u); // Header5 + Union5 + Ethernet13
    EXPECT_EQ(descriptor[5 + 2], 0x06); // Union subtype
    EXPECT_EQ(descriptor[5 + 4], 1); // 数据接口号
    ASSERT_NE(f.communication.mac_string_index(), 0);
    EXPECT_EQ(descriptor[10 + 3], f.communication.mac_string_index()); // iMACAddress

    const auto iad = f.communication.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);

    const auto mac = f.core->get_string_pool().get_string(f.communication.mac_string_index());
    ASSERT_TRUE(mac.has_value());
    EXPECT_EQ(*mac, L"02123456789A");
}

TEST(Ecm, StringDescriptorThroughCore) {
    EcmFixture f;
    std::array<std::uint8_t, 64> buffer{};
    const SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::String) << 8 |
                                                f.communication.mac_string_index()),
            .index = 0x0409,
            .length = buffer.size(),
    };
    const auto result = f.core->control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 2u + 12 * 2);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::String));
    EXPECT_EQ(buffer[2], '0');
    EXPECT_EQ(buffer[24], 'A');
}

TEST(Ecm, PacketFilterAndNotification) {
    EcmFixture f;
    EXPECT_EQ(class_control(*f.core, 0x21, static_cast<std::uint8_t>(EcmRequest::SetEthernetPacketFilter), 0x001F, 0,
                            {})
                      .action,
              ControlAction::Handled);
    EXPECT_EQ(f.communication.get_packet_filter(), 0x001F);

    f.communication.send_network_connection(true);
    std::array<std::uint8_t, 16> notification{};
    const auto result = f.core->read_in(0x83, notification);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 8u);
    EXPECT_EQ(notification[1], static_cast<std::uint8_t>(EcmNotification::NetworkConnection));
    EXPECT_EQ(notification[2], 1); // wValue = up
    EXPECT_EQ(notification[4], 0); // wIndex = 通信接口 0
}

TEST(Ecm, BulkOutReassemblesShortPacketFrame) {
    EcmFixture f;
    std::vector<std::uint8_t> first(64, 0x11);
    std::vector<std::uint8_t> second(36, 0x22);
    f.core->write_out(0x01, first);
    EXPECT_TRUE(f.core->can_receive(0x01, 0));
    EXPECT_TRUE(f.backend.received.empty());
    f.core->write_out(0x01, second);

    ASSERT_EQ(f.backend.received.size(), 1u);
    const auto &frame = f.backend.received[0];
    ASSERT_EQ(frame.size(), 100u);
    EXPECT_EQ(frame[0], 0x11);
    EXPECT_EQ(frame[99], 0x22);
}

TEST(Ecm, BulkInSendsQueuedFrame) {
    EcmFixture f;
    f.data.on_connection();
    const std::vector<std::uint8_t> frame(60, 0xAB);
    ASSERT_EQ(f.data.send_frame(frame), 60u);

    std::array<std::uint8_t, 128> buffer{};
    const auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 60u);
    EXPECT_EQ(buffer[0], 0xAB);
}

TEST(Ecm, BackendBridgesBothDirections) {
    EcmFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> host_frame(60, 0x42);
    f.core->write_out(0x01, host_frame);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0].size(), 60u);

    std::vector<std::uint8_t> device_frame(50, 0x99);
    f.backend.emit(device_frame);
    std::array<std::uint8_t, 128> buffer{};
    const auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 50u);
    EXPECT_EQ(buffer[0], 0x99);
}

TEST(Ecm, BulkInHangsThenSendFrameServesIt) {
    EcmFixture f;
    f.data.on_connection();
    std::array<std::uint8_t, 128> buffer{};
    EXPECT_EQ(f.core->read_in(0x81, buffer).status, InStatus::NoData);

    const std::vector<std::uint8_t> frame{9, 8, 7, 6};
    ASSERT_EQ(f.data.send_frame(frame), frame.size());
    const auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    ASSERT_EQ(result.length, frame.size());
    EXPECT_EQ(std::vector<std::uint8_t>(buffer.begin(), buffer.begin() + result.length), frame);
}

TEST(Ecm, TxBufferDropsOldestOverLimit) {
    EcmFixture f;
    f.data.on_connection();
    f.data.set_tx_max_pending(2);
    f.data.send_frame(std::vector<std::uint8_t>{1, 1, 1});
    f.data.send_frame(std::vector<std::uint8_t>{2, 2, 2});
    f.data.send_frame(std::vector<std::uint8_t>{3, 3, 3}); // 挤掉第 1 帧

    std::array<std::uint8_t, 128> buffer{};
    auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(std::vector<std::uint8_t>(buffer.begin(), buffer.begin() + result.length),
              (std::vector<std::uint8_t>{2, 2, 2}));
    result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(std::vector<std::uint8_t>(buffer.begin(), buffer.begin() + result.length),
              (std::vector<std::uint8_t>{3, 3, 3}));
    EXPECT_EQ(f.core->read_in(0x81, buffer).status, InStatus::NoData);
}

TEST(Ecm, FrameLongerThanInRequestTruncated) {
    EcmFixture f;
    f.data.on_connection();
    f.data.send_frame(std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6});

    std::array<std::uint8_t, 4> buffer{};
    const auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 4u);
    EXPECT_EQ((std::vector<std::uint8_t>{buffer.begin(), buffer.begin() + 4}),
              (std::vector<std::uint8_t>{1, 2, 3, 4}));
}

TEST(Ecm, ExactMultipleFrameEndedByZlp) {
    EcmFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> frame(128, 0x5A); // 两个满包，必须靠 ZLP 结束
    f.core->write_out(0x01, frame);
    EXPECT_TRUE(f.backend.received.empty());
    f.core->write_out(0x01, std::vector<std::uint8_t>{});
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0].size(), 128u);
}

TEST(Ecm, EmptyZlpWithoutFrameIsIgnored) {
    EcmFixture f;
    f.data.on_connection();
    f.core->write_out(0x01, std::vector<std::uint8_t>{});
    EXPECT_TRUE(f.backend.received.empty());
}

TEST(Ecm, PartialFrameDroppedOnDisconnection) {
    EcmFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> partial(64, 0x11); // 满包，还没收到帧结束
    f.core->write_out(0x01, partial);
    EXPECT_TRUE(f.backend.received.empty());

    f.data.on_disconnection();
    f.data.on_connection();
    const std::vector<std::uint8_t> frame{1, 2, 3};
    f.core->write_out(0x01, frame);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame); // 旧半帧已被丢弃
}

TEST(Ecm, OversizedSegmentIsDroppedUntilBoundary) {
    auto interface = EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    EcmDataInterfaceHandler data(interface, nullptr);
    data.on_connection();

    // 第一笔填满重组预算（长度是 max packet size 整数倍，不构成段结束）；
    // 第二笔让段超预算；第三笔短包是边界，必须在这里整段丢弃并恢复
    const std::size_t budget = config::device_runtime_no_heap ? config::out_message_bytes : 256;
    std::vector<std::uint8_t> full(budget, 0xAA);
    std::array<std::uint8_t, 64> more{};
    std::array<std::uint8_t, 32> boundary{};
    data.on_out(0x01, full);
    data.on_out(0x01, more);
    data.on_out(0x01, boundary);

    const auto dropped = data.try_take_frame();
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(dropped.has_value());
    }
    else {
        // 动态构建不设重组上限，三笔合成一帧
        ASSERT_TRUE(dropped.has_value());
        EXPECT_EQ(dropped->size(), full.size() + more.size() + boundary.size());
    }

    // 重新同步后下一帧必须正常交付
    const std::array<std::uint8_t, 14> frame{0x02, 0x00, 0x00, 0x01, 0x02, 0x03, 0x00,
                                             0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00};
    data.on_out(0x01, frame);
    const auto recovered = data.try_take_frame();
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(recovered->size(), frame.size());
}

TEST(Ecm, SendFrameAfterDisconnectReturnsZero) {
    EcmFixture f;
    f.data.on_connection();
    f.data.on_disconnection();
    EXPECT_EQ(f.data.send_frame(std::vector<std::uint8_t>{1, 2, 3}), 0u);
}

// ==================== 无后端队列路径 ====================

TEST(Ecm, NoBackendFramesDeliveredThroughTakeFrame) {
    // 没有 NetworkBackend 时完整帧进入 take_frame 队列，由业务层自己消费
    UsbInterface interface = EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    EcmDataInterfaceHandler data(interface);
    data.on_connection();

    const std::vector<std::uint8_t> first(20, 0x11);
    const std::vector<std::uint8_t> second(30, 0x22);
    data.on_out(0x01, first);
    data.on_out(0x01, second);

    auto frame = data.try_take_frame();
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(*frame, first);
    frame = data.try_take_frame();
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(*frame, second);
    EXPECT_FALSE(data.try_take_frame().has_value());
}

TEST(Ecm, CanReceiveFalseWhenRxQueueFull) {
    // 队列满时 can_receive 返回 false，由传输层暂缓提交 OUT（等效主机 NAK）
    UsbInterface interface = EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    EcmDataInterfaceHandler data(interface);
    data.on_connection();
    data.set_rx_max_pending(1);
    EXPECT_TRUE(data.can_receive(0x01, 0));

    data.on_out(0x01, std::vector<std::uint8_t>(20, 0x11));
    EXPECT_FALSE(data.can_receive(0x01, 0));

    ASSERT_TRUE(data.try_take_frame().has_value());
    EXPECT_TRUE(data.can_receive(0x01, 0));
}

TEST(Ecm, TakingFrameNotifiesOutReady) {
    // 传输层在 can_receive 为 false 时会停止提交 OUT；设备类取走帧后必须
    // 通知传输层重试，否则队列排空一次后 OUT 会永久停住
    UsbDevice device = EcmFixture::make_device();
    EcmCommunicationInterfaceHandler communication{device.interfaces[0],
                                                   {0x02, 0x12, 0x34, 0x56, 0x78, 0x9A}};
    EcmDataInterfaceHandler data{device.interfaces[1]};
    communication.set_interface_number(0);
    data.set_interface_number(1);
    communication.set_data_handler(&data);
    DeviceHandler core(device);
    core.bind_interface(0, test_support::non_owning(communication));
    core.bind_interface(1, test_support::non_owning(data));
    ASSERT_FALSE(core.setup_interface_handlers());
    const SetupPacket set_config{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    ASSERT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    const SetupPacket set_alt{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = 1,
            .index = 1,
            .length = 0,
    };
    ASSERT_EQ(core.control(set_alt, {}, {}).action, ControlAction::Handled);

    struct Probe {
        int count = 0;
        std::uint8_t endpoint = 0;
    } probe;
    core.set_hooks(DeviceHooks{
            .context = &probe,
            .out_ready = [](void *context, std::uint8_t address) noexcept {
                auto *p = static_cast<Probe *>(context);
                ++p->count;
                p->endpoint = address;
            },
    });

    // 短包（20 < mps 64）构成一帧
    const std::vector<std::uint8_t> segment(20, 0x11);
    data.on_out(0x01, segment);
    ASSERT_TRUE(data.try_take_frame().has_value());
    EXPECT_EQ(probe.count, 1);
    EXPECT_EQ(probe.endpoint, 0x01);

    data.on_out(0x01, segment);
    ASSERT_TRUE(data.take_frame(0).has_value());
    EXPECT_EQ(probe.count, 2);
    EXPECT_EQ(probe.endpoint, 0x01);
}

TEST(Ecm, RxMaxPendingDropsOldest) {
    // 队列上限满时丢最旧帧（网络数据可丢，靠上层协议重传）
    UsbInterface interface = EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    EcmDataInterfaceHandler data(interface);
    data.on_connection();
    data.set_rx_max_pending(1);

    const std::vector<std::uint8_t> first(20, 0x11);
    const std::vector<std::uint8_t> second(20, 0x22);
    data.on_out(0x01, first);
    data.on_out(0x01, second);

    auto frame = data.try_take_frame();
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(*frame, second);
    EXPECT_FALSE(data.try_take_frame().has_value());
}

// ==================== 功能装配 ====================

TEST(EcmFunction, InterfaceTemplatesMatchDescriptorLayout) {
    EcmFunction function(nullptr, {0x02, 0x00, 0x00, 0x00, 0x00, 0x01});
    auto interfaces = function.make_interfaces(UsbSpeed::Full);
    ASSERT_EQ(interfaces.size(), 2u);
    EXPECT_EQ(interfaces[0].interface_class, 0x02);     // CDC
    EXPECT_EQ(interfaces[0].interface_subclass, 0x06);  // Ethernet Networking
    EXPECT_EQ(interfaces[1].interface_class, 0x0A);     // CDC Data
    ASSERT_EQ(interfaces[1].endpoints.size(), 2u);      // alt0 空 + alt1 双 bulk
    EXPECT_TRUE(interfaces[1].endpoints[0].empty());
    EXPECT_EQ(interfaces[1].endpoints[1].at(0).address, 0x81);
    EXPECT_EQ(interfaces[1].endpoints[1].at(1).address, 0x02);

    const auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x02);
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);
}

TEST(EcmFunction, BuilderBindsHandlersAndRegistersIad) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x56E1)
                         .set_speed(UsbSpeed::Full)
                         .add(make_ecm_function(nullptr, {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2u);
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device.handler);
    ASSERT_NE(bridge, nullptr);
    auto *core = dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
    ASSERT_NE(core, nullptr);
    EXPECT_NE(dynamic_cast<EcmCommunicationInterfaceHandler *>(core->interface_handler(0)), nullptr);
    EXPECT_NE(dynamic_cast<EcmDataInterfaceHandler *>(core->interface_handler(1)), nullptr);
    EXPECT_EQ(device.device_class, 0x02);

    const auto iad = core->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);
}

// ==================== 直连 I/O ====================

TEST(Ecm, DirectInServesQueuedFrameFromStableMemory) {
    EcmFixture f;
    f.data.on_connection();
    const std::vector<std::uint8_t> frame(60, 0x5A);
    ASSERT_EQ(f.data.send_frame(frame), frame.size());

    DirectIoSource source;
    ASSERT_TRUE(f.data.start_direct_in(0x81, 128, source));
    ASSERT_EQ(source.length, frame.size());
    EXPECT_EQ(std::vector<std::uint8_t>(source.memory.begin(), source.memory.end()), frame);

    // 直连持有期间普通 on_in 不能把同一帧再给一遍
    std::array<std::uint8_t, 128> buffer{};
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);

    ASSERT_NE(source.complete, nullptr);
    source.complete(source.context, source.length, 0);
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);
    EXPECT_FALSE(f.data.start_direct_in(0x81, 128, source));
}

TEST(Ecm, DirectInNotConsumedKeepsFrameForBufferedPath) {
    EcmFixture f;
    f.data.on_connection();
    const std::vector<std::uint8_t> frame(40, 0x6B);
    ASSERT_EQ(f.data.send_frame(frame), frame.size());

    DirectIoSource source;
    ASSERT_TRUE(f.data.start_direct_in(0x81, 128, source));
    source.complete(source.context, 0, DIRECT_IO_NOT_CONSUMED);

    std::array<std::uint8_t, 128> buffer{};
    const auto result = f.data.on_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, frame.size());
    EXPECT_EQ(std::vector<std::uint8_t>(buffer.begin(), buffer.begin() + result.length), frame);
}

TEST(Ecm, DirectInDisconnectReleasesHeldFrame) {
    EcmFixture f;
    f.data.on_connection();
    ASSERT_EQ(f.data.send_frame(std::vector<std::uint8_t>(32, 0x71)), 32u);

    DirectIoSource source;
    ASSERT_TRUE(f.data.start_direct_in(0x81, 128, source));
    f.data.on_disconnection();

    std::array<std::uint8_t, 128> buffer{};
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);
    EXPECT_FALSE(f.data.start_direct_in(0x81, 128, source));
}

TEST(Ecm, DirectOutWritesReassemblyBufferAndAssemblesFrame) {
    EcmFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> frame(100, 0x33);

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, 64, sink));
    ASSERT_EQ(sink.capacity, 64u);
    ASSERT_GE(sink.memory.size(), 64u);
    std::copy_n(frame.begin(), 64, sink.memory.begin());
    sink.complete(sink.context, 64, 0);
    EXPECT_TRUE(f.backend.received.empty());

    ASSERT_TRUE(f.data.start_direct_out(0x01, 64, sink));
    std::copy(frame.begin() + 64, frame.end(), sink.memory.begin());
    sink.complete(sink.context, 36, 0);

    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame);
}

TEST(Ecm, DirectOutNotConsumedFallsBackToOnOut) {
    EcmFixture f;
    f.data.on_connection();

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, 64, sink));
    sink.complete(sink.context, 0, DIRECT_IO_NOT_CONSUMED);

    const std::vector<std::uint8_t> frame(60, 0x44);
    f.data.on_out(0x01, frame);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame);
}

TEST(Ecm, DirectOutAbortKeepsReassemblyState) {
    EcmFixture f;
    f.data.on_connection();

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, 64, sink));
    sink.complete(sink.context, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
    EXPECT_TRUE(f.backend.received.empty());

    // 中止的数据不生效，下一段完整帧仍能正常重组
    const std::vector<std::uint8_t> frame(60, 0x55);
    f.data.on_out(0x01, frame);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame);
}

TEST(Ecm, DirectOutZlpEndsExactMultipleFrame) {
    EcmFixture f;
    f.data.on_connection();
    const std::vector<std::uint8_t> frame(64, 0x66);

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, 64, sink));
    std::copy(frame.begin(), frame.end(), sink.memory.begin());
    sink.complete(sink.context, 64, 0);
    EXPECT_TRUE(f.backend.received.empty());

    // ZLP（actual=0）是短包边界，结束恰好整包长的帧
    ASSERT_TRUE(f.data.start_direct_out(0x01, 64, sink));
    sink.complete(sink.context, 0, 0);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame);
}

TEST(Ecm, DirectOutRejectedWhenRxQueueIsFull) {
    // 不带 backend 时完整帧进 rx_frames_；队列满必须让主机收到 NAK，不能直连
    auto device = EcmFixture::make_device();
    EcmDataInterfaceHandler data{device.interfaces[1], nullptr};
    data.set_interface_number(1);
    data.on_connection();
    data.set_rx_max_pending(1);
    data.on_out(0x01, std::vector<std::uint8_t>(60, 0x77));

    DirectIoSink sink;
    EXPECT_FALSE(data.start_direct_out(0x01, 64, sink));
}
