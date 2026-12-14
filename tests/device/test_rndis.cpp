//  RNDIS 测试：控制消息状态机、OID 查询、通知与数据面封装/解封装。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/CdcAcmConstants.h"
#include "usbipdcpp/device/RndisConstants.h"
#include "usbipdcpp/device/network_backends/NetworkBackend.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/functions/RndisFunction.h"

#include "non_owning.h"
#include "usbipdcpp/device/devices/RndisVirtualInterfaceHandler.h"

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

struct RndisFixture {
    MockBackend backend;
    UsbDevice device = make_device(UsbSpeed::High);
    RndisCommunicationInterfaceHandler communication{device.interfaces[0],
                                             {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, UsbSpeed::High};
    RndisDataInterfaceHandler data{device.interfaces[1], &backend};
    std::unique_ptr<DeviceHandler> core;

    static UsbDevice make_device(UsbSpeed speed) {
        auto created = UsbDevice::make(
                "1-1", 0x1234, 0x5678,
                {RndisCommunicationInterfaceHandler::make_interface(0x83),
                 RndisDataInterfaceHandler::make_interface(0x81, 0x01, 64)},
                1, 1, 0x02, {}, speed, {0, 1, 0}, 0x00, 0x00, 1, 1);
        created->assign_interface_numbers();
        return *created;
    }

    explicit RndisFixture(UsbSpeed speed = UsbSpeed::High) :
        device(make_device(speed)),
        communication(device.interfaces[0], {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, speed),
        data(device.interfaces[1], &backend) {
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
    }

    ControlResult command(const std::vector<std::uint8_t> &message) {
        const SetupPacket setup{
                .request_type = 0x21,
                .request = static_cast<std::uint8_t>(CdcAcmRequest::SendEncapsulatedCommand),
                .value = 0,
                .index = 0,
                .length = static_cast<std::uint16_t>(message.size()),
        };
        return core->control(setup, message, {});
    }

    std::vector<std::uint8_t> response(std::size_t buffer_size = 1558) {
        std::vector<std::uint8_t> buffer(buffer_size);
        const SetupPacket setup{
                .request_type = 0xA1,
                .request = static_cast<std::uint8_t>(CdcAcmRequest::GetEncapsulatedResponse),
                .value = 0,
                .index = 0,
                .length = static_cast<std::uint16_t>(buffer.size()),
        };
        const auto result = core->control(setup, {}, buffer);
        EXPECT_EQ(result.action, ControlAction::DataIn);
        buffer.resize(result.length);
        return buffer;
    }
};

std::vector<std::uint8_t> make_init(std::uint32_t request_id) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Init), 24u, request_id, RNDIS_MAJOR_VERSION,
                        RNDIS_MINOR_VERSION, 1558u);
    return message;
}

std::vector<std::uint8_t> make_query(std::uint32_t request_id, std::uint32_t oid) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Query), 28u, request_id, oid, 0u, 0u, 0u);
    return message;
}

std::vector<std::uint8_t> make_set_filter(std::uint32_t request_id, std::uint32_t filter) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Set), 32u, request_id,
                        OID_GEN_CURRENT_PACKET_FILTER, 4u, 20u, 0u);
    vector_append_to_le(message, filter);
    return message;
}

std::vector<std::uint8_t> make_packet(const std::vector<std::uint8_t> &frame) {
    std::vector<std::uint8_t> message;
    // 主机方向只发 24 字节头：DataOffset=16 → 数据从 8+16=24 开始
    vector_append_to_le(message, rndis_msg(RndisMessageType::Packet),
                        static_cast<std::uint32_t>(24 + frame.size()), 16u,
                        static_cast<std::uint32_t>(frame.size()), 0u, 0u);
    message.insert(message.end(), frame.begin(), frame.end());
    return message;
}

std::vector<std::uint8_t> make_keepalive(std::uint32_t request_id) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Keepalive), 12u, request_id);
    return message;
}

std::vector<std::uint8_t> make_reset(std::uint32_t request_id) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Reset), 12u, request_id);
    return message;
}

std::vector<std::uint8_t> make_halt(std::uint32_t request_id) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Halt), 12u, request_id);
    return message;
}

std::uint32_t le32_at(const std::vector<std::uint8_t> &data, std::size_t offset) {
    return static_cast<std::uint32_t>(data[offset] | (data[offset + 1] << 8) |
                                      (data[offset + 2] << 16) | (data[offset + 3] << 24));
}

} // namespace

TEST(Rndis, DescriptorAndIad) {
    RndisFixture f;
    std::array<std::uint8_t, 255> descriptor_buffer{};
    const auto descriptor_length =
            f.communication.copy_class_specific_descriptor(descriptor_buffer);
    std::span<const std::uint8_t> descriptor(descriptor_buffer.data(), descriptor_length);
    ASSERT_EQ(descriptor.size(), 19u); // Header5 + CallMgmt5 + ACM4 + Union5
    EXPECT_EQ(descriptor[0], 5);
    EXPECT_EQ(descriptor[5 + 4], 1); // bDataInterface
    EXPECT_EQ(descriptor[15], 0x24);
    EXPECT_EQ(descriptor[16], 0x06); // Union
    EXPECT_EQ(descriptor[18], 1);

    const auto iad = f.communication.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFunctionSubClass, 0x02);
    EXPECT_EQ(iad->bFunctionProtocol, 0xFF);
}

TEST(Rndis, InitAndQueryState) {
    RndisFixture f;
    ASSERT_EQ(f.command(make_init(7)).action, ControlAction::Handled);

    // INIT_C 响应
    auto init_response = f.response();
    ASSERT_GE(init_response.size(), 52u);
    EXPECT_EQ(init_response[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::InitComplete)));
    EXPECT_EQ(init_response[12], 0); // status success
    EXPECT_EQ(f.communication.get_state(), RndisState::Initialized);

    // MEDIA_CONNECT 通知
    std::array<std::uint8_t, 8> notification{};
    const auto notify = f.core->read_in(0x83, notification);
    ASSERT_EQ(notify.status, InStatus::Data);
    EXPECT_EQ(notification[0], 1);

    // MEDIA_CONNECT 作为第二条响应排队；先取掉它
    auto connect = f.response();
    EXPECT_EQ(connect[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::Indicate)));

    ASSERT_EQ(f.command(make_query(8, OID_802_3_PERMANENT_ADDRESS)).action, ControlAction::Handled);
    auto mac_response = f.response();
    ASSERT_EQ(mac_response.size(), 30u); // 24 头 + 6 MAC
    EXPECT_EQ(mac_response[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::QueryComplete)));
    EXPECT_EQ(mac_response[24], 0x02);
    EXPECT_EQ(mac_response[29], 0x55);

    ASSERT_EQ(f.command(make_set_filter(9, 0x2D)).action, ControlAction::Handled);
    auto set_response = f.response();
    EXPECT_EQ(set_response[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::SetComplete)));
    EXPECT_EQ(f.communication.get_state(), RndisState::DataInitialized);
}

TEST(Rndis, DataOutUnwrapsFrame) {
    RndisFixture f;
    std::vector<std::uint8_t> frame(60, 0x77);
    frame[0] = 0x02; // 以太网头至少 14 字节，这里整帧当测试数据
    f.core->write_out(0x01, make_packet(frame));
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0].size(), frame.size());
    EXPECT_EQ(f.backend.received[0][0], 0x02);
}

TEST(Rndis, DataInWrapsFrame) {
    RndisFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> frame(60, 0x88);
    EXPECT_EQ(f.data.send_frame(frame), 60u);

    std::array<std::uint8_t, 256> buffer{};
    const auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    ASSERT_GE(result.length, 44u + frame.size());
    EXPECT_EQ(buffer[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::Packet)));
    EXPECT_EQ(buffer[8], 36); // DataOffset
    EXPECT_EQ(buffer[44], 0x88);
}

TEST(Rndis, BackendBridgesBothDirections) {
    RndisFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> host_frame(60, 0x42);
    f.core->write_out(0x01, make_packet(host_frame));
    ASSERT_EQ(f.backend.received.size(), 1u);

    f.backend.emit(host_frame);
    std::array<std::uint8_t, 256> buffer{};
    const auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(buffer[44], 0x42);
}

TEST(Rndis, QueryUnsupportedOidReturnsNotSupported) {
    RndisFixture f;
    ASSERT_EQ(f.command(make_query(11, 0x12345678)).action, ControlAction::Handled);
    const auto response = f.response();
    ASSERT_EQ(response.size(), 24u); // 只有头，无数据
    EXPECT_EQ(response[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::QueryComplete)));
    EXPECT_EQ(le32_at(response, 12), rndis_status(RndisStatus::NotSupported));
}

TEST(Rndis, KeepaliveRespondsSuccess) {
    RndisFixture f;
    ASSERT_EQ(f.command(make_keepalive(7)).action, ControlAction::Handled);
    const auto response = f.response();
    ASSERT_EQ(response.size(), 16u);
    EXPECT_EQ(response[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::KeepaliveComplete)));
    EXPECT_EQ(le32_at(response, 8), 7u); // RequestID 回显
    EXPECT_EQ(le32_at(response, 12), rndis_status(RndisStatus::Success));
}

TEST(Rndis, ResetClearsQueueAndResponds) {
    RndisFixture f;
    ASSERT_EQ(f.command(make_init(20)).action, ControlAction::Handled); // 入队 INIT_C + INDICATE
    ASSERT_EQ(f.command(make_reset(21)).action, ControlAction::Handled);

    const auto reset = f.response();
    ASSERT_EQ(reset.size(), 16u);
    EXPECT_EQ(reset[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::ResetComplete)));
    EXPECT_EQ(le32_at(reset, 8), rndis_status(RndisStatus::Success));
    EXPECT_EQ(le32_at(reset, 12), 1u); // AddressingReset

    // 旧队列已被清掉：重新 INIT 后第一条是新的 INIT_C
    ASSERT_EQ(f.command(make_init(22)).action, ControlAction::Handled);
    const auto init = f.response();
    ASSERT_EQ(init.size(), 52u);
    EXPECT_EQ(init[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::InitComplete)));
}

TEST(Rndis, HaltResetsStateWithoutResponse) {
    RndisFixture f;
    ASSERT_EQ(f.command(make_init(30)).action, ControlAction::Handled);
    f.response(); // INIT_C
    f.response(); // MEDIA_CONNECT
    ASSERT_EQ(f.command(make_set_filter(31, 0x2D)).action, ControlAction::Handled);
    f.response();
    EXPECT_TRUE(f.communication.is_data_enabled());

    ASSERT_EQ(f.command(make_halt(32)).action, ControlAction::Handled);
    EXPECT_EQ(f.communication.get_state(), RndisState::Uninitialized);
    EXPECT_FALSE(f.communication.is_data_enabled());

    // HALT 不产生响应：GET_ENCAPSULATED_RESPONSE 必须 STALL
    std::vector<std::uint8_t> buffer(64);
    const SetupPacket setup{
            .request_type = 0xA1,
            .request = static_cast<std::uint8_t>(CdcAcmRequest::GetEncapsulatedResponse),
            .value = 0,
            .index = 0,
            .length = 64,
    };
    EXPECT_EQ(f.core->control(setup, {}, buffer).action, ControlAction::Stall);
}

TEST(Rndis, DataInPadsMultipleOfMaxPacket) {
    RndisFixture f;
    f.data.on_connection();
    // 44 字节头 + 20 字节数据 = 64，正好是端点包长整数倍，必须补 1 字节
    const std::vector<std::uint8_t> frame(20, 0x66);
    ASSERT_EQ(f.data.send_frame(frame), 20u);

    std::array<std::uint8_t, 256> buffer{};
    const auto result = f.core->read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 65u);
    EXPECT_EQ(buffer[64], 0x00);
}

TEST(Rndis, DataOutHandlesAggregatedPackets) {
    RndisFixture f;
    // 帧长必须 >= 14（以太网头），否则按内核 u_ether 行为丢弃
    const std::vector<std::uint8_t> first(14, 0x11);
    const std::vector<std::uint8_t> second(20, 0x22);
    auto stream = make_packet(first);
    const auto second_packet = make_packet(second);
    stream.insert(stream.end(), second_packet.begin(), second_packet.end());

    f.core->write_out(0x01, stream);
    ASSERT_EQ(f.backend.received.size(), 2u);
    EXPECT_EQ(f.backend.received[0], first);
    EXPECT_EQ(f.backend.received[1], second);
}

TEST(Rndis, DisconnectKeepsClassStateButClearsSession) {
    RndisFixture f;
    ASSERT_EQ(f.command(make_init(40)).action, ControlAction::Handled);
    f.response();
    f.response();
    ASSERT_EQ(f.command(make_set_filter(41, 0x2D)).action, ControlAction::Handled);
    f.response();

    f.data.on_disconnection();
    f.data.on_connection();
    f.communication.on_disconnection();
    f.communication.on_connection();

    // 状态是设备级状态，跨会话保留
    EXPECT_EQ(f.communication.get_state(), RndisState::DataInitialized);
    EXPECT_TRUE(f.communication.is_data_enabled());

    // 旧响应队列已清空
    std::vector<std::uint8_t> buffer(64);
    const SetupPacket setup{
            .request_type = 0xA1,
            .request = static_cast<std::uint8_t>(CdcAcmRequest::GetEncapsulatedResponse),
            .value = 0,
            .index = 0,
            .length = 64,
    };
    EXPECT_EQ(f.core->control(setup, {}, buffer).action, ControlAction::Stall);
}

TEST(Rndis, VirtualDeviceAutoConfiguresMsOsDescriptor) {
    MockBackend backend;
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                         .set_speed(UsbSpeed::High)
                         .add(make_rndis_function(&backend, {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(build.device->handler);
    ASSERT_NE(bridge, nullptr);
    auto core = std::dynamic_pointer_cast<DeviceHandler>(bridge->device_handler());
    ASSERT_NE(core, nullptr);

    // 字符串 0xEE 的 MS OS 签名串
    const SetupPacket get_os_string{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(0x0300 | MS_OS_STRING_INDEX),
            .index = 0x0409,
            .length = sizeof(MsOsStringDesc),
    };
    std::array<std::uint8_t, sizeof(MsOsStringDesc)> os_string{};
    const auto string_result = core->control(get_os_string, {}, os_string);
    ASSERT_EQ(string_result.action, ControlAction::DataIn);
    ASSERT_EQ(string_result.length, sizeof(MsOsStringDesc));
    EXPECT_EQ(os_string[0], static_cast<std::uint8_t>(sizeof(MsOsStringDesc)));
    EXPECT_EQ(os_string[1], 0x03);
    const std::vector<std::uint8_t> expected_signature{'M', 0, 'S', 0, 'F', 0, 'T'};
    EXPECT_EQ(std::vector<std::uint8_t>(os_string.begin() + 2, os_string.begin() + 9), expected_signature);

    // Compatible ID 厂商请求返回 RNDIS/5162001
    const SetupPacket get_compat_id{
            .request_type = 0xC0,
            .request = MS_OS_DEFAULT_VENDOR_CODE,
            .value = 0,
            .index = MS_OS_COMPAT_ID_WINDEX,
            .length = 40,
    };
    std::array<std::uint8_t, 40> compat_id{};
    const auto compat_result = core->control(get_compat_id, {}, compat_id);
    ASSERT_EQ(compat_result.action, ControlAction::DataIn);
    ASSERT_GE(compat_result.length, 40u);
    EXPECT_EQ(std::string(compat_id.begin() + 18, compat_id.begin() + 23), "RNDIS");
    EXPECT_EQ(std::string(compat_id.begin() + 26, compat_id.begin() + 33), "5162001");
}

// ==================== 数据面重组与异常流 ====================

namespace {

/// 构造主机方向数据包（24 字节头）：data_offset 以消息偏移 8 为基准，
/// message_length 只算头+帧，oob 字段可非零、头与数据之间可插填充
std::vector<std::uint8_t> make_host_packet(const std::vector<std::uint8_t> &frame,
                                           std::uint32_t data_offset = 16,
                                           std::uint32_t oob_len = 0,
                                           std::size_t gap_padding = 0) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Packet),
                        static_cast<std::uint32_t>(24 + frame.size()), data_offset,
                        static_cast<std::uint32_t>(frame.size()), 0u, oob_len);
    message.insert(message.end(), gap_padding, 0xEE);
    message.insert(message.end(), frame.begin(), frame.end());
    return message;
}

/// 半条消息：声明 message_length=200，只给出前 prefix_len 字节
std::vector<std::uint8_t> partial_host_packet(std::size_t prefix_len) {
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, rndis_msg(RndisMessageType::Packet), 200u, 16u, 176u, 0u, 0u);
    message.resize(prefix_len, 0x00);
    return message;
}

const std::vector<std::uint8_t> TEST_FRAME{0x02, 0x00, 0x00, 0x01, 0x02, 0x03,
                                           0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00};

} // namespace

TEST(Rndis, LinkSpeedFollowsUsbSpeed) {
    // OID_GEN_LINK_SPEED 单位 100bps，对齐内核 f_rndis.c 的 bitrate()/100
    RndisFixture full(UsbSpeed::Full);
    ASSERT_EQ(full.command(make_query(1, OID_GEN_LINK_SPEED)).action, ControlAction::Handled);
    auto full_response = full.response();
    ASSERT_EQ(full_response.size(), 28u);
    EXPECT_EQ(le32_at(full_response, 12), 0u); // status success
    EXPECT_EQ(le32_at(full_response, 24), 97'280u);

    RndisFixture high(UsbSpeed::High);
    ASSERT_EQ(high.command(make_query(1, OID_GEN_LINK_SPEED)).action, ControlAction::Handled);
    auto high_response = high.response();
    ASSERT_EQ(high_response.size(), 28u);
    EXPECT_EQ(le32_at(high_response, 24), 4'259'840u);
}

TEST(Rndis, PacketFilterZeroClosesDataGate) {
    RndisFixture f;
    ASSERT_EQ(f.command(make_init(1)).action, ControlAction::Handled);
    f.response(); // INIT_C
    f.response(); // MEDIA_CONNECT

    ASSERT_EQ(f.command(make_set_filter(2, 0x2D)).action, ControlAction::Handled);
    f.response();
    EXPECT_TRUE(f.communication.is_data_enabled());
    EXPECT_EQ(f.communication.get_state(), RndisState::DataInitialized);

    // filter=0：回到 INITIALIZED，数据闸门关闭
    ASSERT_EQ(f.command(make_set_filter(3, 0)).action, ControlAction::Handled);
    f.response();
    EXPECT_FALSE(f.communication.is_data_enabled());
    EXPECT_EQ(f.communication.get_state(), RndisState::Initialized);
}

TEST(Rndis, EmptyResponseQueueStalls) {
    // 主机 rndis_command 以约 40ms 间隔轮询，空队列必须 STALL 而不是回 0 长度
    RndisFixture f;
    std::vector<std::uint8_t> buffer(64);
    const SetupPacket setup{
            .request_type = 0xA1,
            .request = static_cast<std::uint8_t>(CdcAcmRequest::GetEncapsulatedResponse),
            .value = 0,
            .index = 0,
            .length = 64,
    };
    EXPECT_EQ(f.core->control(setup, {}, buffer).action, ControlAction::Stall);
}

TEST(Rndis, OutMessageSplitAcrossTransfersReassembled) {
    RndisFixture f;
    const auto payload = make_packet(TEST_FRAME);

    // 在消息头内部和消息体中各切一刀：8 + 20 + 剩余
    const std::size_t first = 8;
    const std::size_t second = 28;
    f.core->write_out(0x01, std::span(payload.data(), first));
    EXPECT_TRUE(f.backend.received.empty());
    f.core->write_out(0x01, std::span(payload.data() + first, second - first));
    EXPECT_TRUE(f.backend.received.empty());
    f.core->write_out(0x01, std::span(payload.data() + second, payload.size() - second));

    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], TEST_FRAME);
}

TEST(Rndis, OutPartialTailWaitsForNextTransfer) {
    RndisFixture f;
    auto first_message = make_packet(TEST_FRAME);
    auto second_message = make_packet(TEST_FRAME);
    std::vector<std::uint8_t> payload = first_message;
    payload.insert(payload.end(), second_message.begin(), second_message.end());

    // 第一笔只到第二条消息的一半：第一条必须立即投递，第二条留待下一笔
    const std::size_t split = first_message.size() + second_message.size() / 2;
    f.core->write_out(0x01, std::span(payload.data(), split));
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], TEST_FRAME);

    f.core->write_out(0x01, std::span(payload.data() + split, payload.size() - split));
    ASSERT_EQ(f.backend.received.size(), 2u);
    EXPECT_EQ(f.backend.received[1], TEST_FRAME);
}

TEST(Rndis, OutToleratesOobAndPadding) {
    // 异常主机：OOB 非零、DataOffset 非标准（数据前有 4 字节填充）、尾部填充。
    // 按 DataOffset/DataLength 定位帧，OOB 直接忽略（对齐内核 rndis_rm_hdr）
    RndisFixture f;
    auto payload = make_host_packet(TEST_FRAME, 20, 4, 4);
    payload.push_back(0xFF); // 消息外尾部填充

    f.core->write_out(0x01, payload);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], TEST_FRAME);
}

TEST(Rndis, OutBufferCapDropsAndResyncs) {
    RndisFixture f;
    f.data.set_rx_max_buffer(50);

    // 半条消息不断累积；消息头一旦完整且声明的长度超过上限，整段丢弃
    f.core->write_out(0x01, partial_host_packet(20));
    f.core->write_out(0x01, partial_host_packet(20));
    EXPECT_TRUE(f.backend.received.empty());

    // 缓冲已清空，下一条完整消息（38 字节 < 50）正常解析
    f.core->write_out(0x01, make_packet(TEST_FRAME));
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], TEST_FRAME);
}

TEST(Rndis, OutInvalidHeaderClearsBuffer) {
    RndisFixture f;
    // message_length = 8 < 24：非法，流已失步，整段丢弃
    std::vector<std::uint8_t> invalid(24, 0x00);
    invalid[0] = static_cast<std::uint8_t>(rndis_msg(RndisMessageType::Packet));
    invalid[4] = 8;
    f.core->write_out(0x01, invalid);
    EXPECT_TRUE(f.backend.received.empty());

    // 下一条完整消息仍能正常解析
    f.core->write_out(0x01, make_packet(TEST_FRAME));
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], TEST_FRAME);
}

TEST(Rndis, OutNonPacketMessageClearsBuffer) {
    RndisFixture f;
    // 数据面出现控制消息（INIT_C）说明主机流异常，清空重组缓冲
    std::vector<std::uint8_t> wrong_type;
    vector_append_to_le(wrong_type, rndis_msg(RndisMessageType::InitComplete), 24u, 1u);
    wrong_type.resize(24, 0x00); // 补足一条完整消息
    f.core->write_out(0x01, wrong_type);
    EXPECT_TRUE(f.backend.received.empty());

    f.core->write_out(0x01, make_packet(TEST_FRAME));
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], TEST_FRAME);
}

TEST(Rndis, OutDisconnectDropsPartialMessage) {
    RndisFixture f;
    f.data.on_connection();
    f.core->write_out(0x01, partial_host_packet(20));

    f.data.on_disconnection();
    f.data.on_connection();

    // 半条消息不能和新会话的流拼接
    f.core->write_out(0x01, make_packet(TEST_FRAME));
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], TEST_FRAME);
}

TEST(Rndis, OutRxMaxPendingDropsOldest) {
    // 无 backend 时完整帧进入 take_frame 队列；上限满时丢最旧的（对齐
    // 有界队列语义，不能无限占内存）
    UsbInterface data_interface = RndisDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    RndisDataInterfaceHandler data(data_interface);
    data.on_connection();
    data.set_rx_max_pending(1);

    const std::vector<std::uint8_t> first(20, 0x11);
    const std::vector<std::uint8_t> second(20, 0x22);
    data.on_out(0x01, make_packet(first));
    data.on_out(0x01, make_packet(second));

    auto frame = data.try_take_frame();
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(*frame, second);
    EXPECT_FALSE(data.try_take_frame().has_value());
}

TEST(Rndis, TakingFrameNotifiesOutReady) {
    // 传输层在 can_receive 为 false 时会停止提交 OUT；设备类取走帧后必须
    // 通知传输层重试，否则队列排空一次后 OUT 会永久停住
    UsbDevice device = RndisFixture::make_device(UsbSpeed::High);
    RndisCommunicationInterfaceHandler communication{device.interfaces[0],
                                                     {0x02, 0x11, 0x22, 0x33, 0x44, 0x55},
                                                     UsbSpeed::High};
    RndisDataInterfaceHandler data{device.interfaces[1]};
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

    const std::vector<std::uint8_t> frame(20, 0x11);
    data.on_out(0x01, make_packet(frame));
    ASSERT_TRUE(data.try_take_frame().has_value());
    EXPECT_EQ(probe.count, 1);
    EXPECT_EQ(probe.endpoint, 0x01);

    data.on_out(0x01, make_packet(frame));
    ASSERT_TRUE(data.take_frame(0).has_value());
    EXPECT_EQ(probe.count, 2);
    EXPECT_EQ(probe.endpoint, 0x01);
}

// ==================== 功能装配 ====================

TEST(RndisFunction, InterfaceTemplatesMatchDescriptorLayout) {
    RndisFunction function(nullptr, {0x02, 0x00, 0x00, 0x00, 0x00, 0x01});
    auto interfaces = function.make_interfaces(UsbSpeed::Full);
    ASSERT_EQ(interfaces.size(), 2u);
    EXPECT_EQ(interfaces[0].interface_class, 0x02);     // COMM
    EXPECT_EQ(interfaces[0].interface_subclass, 0x02);  // ACM 外壳
    EXPECT_EQ(interfaces[0].interface_protocol, 0xFF);  // Vendor
    EXPECT_EQ(interfaces[1].interface_class, 0x0A);     // CDC Data
    EXPECT_EQ(interfaces[1].endpoints.at(0).at(0).address, 0x81);
    EXPECT_EQ(interfaces[1].endpoints.at(0).at(1).address, 0x02);

    const auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x02);
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);
}

TEST(RndisFunction, DeclaresWindowsCompositeClassAndMsOsFeature) {
    RndisFunction function(nullptr, {0x02, 0x00, 0x00, 0x00, 0x00, 0x01});
    const auto class_info = function.device_class();
    ASSERT_TRUE(class_info.has_value());
    EXPECT_EQ(class_info->class_code, 0xEF);
    EXPECT_EQ(class_info->subclass, 0x04);
    EXPECT_EQ(class_info->protocol, 0x01);
    EXPECT_TRUE(function.requires_feature(DeviceFeature::MsOsDescriptors));
}

TEST(RndisFunction, BuilderConfiguresMsOsCompatibleId) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x56E5)
                         .set_speed(UsbSpeed::Full)
                         .add(make_rndis_function(nullptr, {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    EXPECT_EQ(build.device->device_class, 0xEF);
    EXPECT_EQ(build.device->device_subclass, 0x04);
    EXPECT_EQ(build.device->device_protocol, 0x01);

    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(build.device->handler);
    ASSERT_NE(bridge, nullptr);
    auto *core = dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
    ASSERT_NE(core, nullptr);
    const auto iad = core->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFunctionSubClass, 0x06);

    // Windows rndismp 按这两个值匹配；走真实 vendor 请求验证下发到了 DeviceHandler
    const SetupPacket get_compat_id{
            .request_type = 0xC0,
            .request = MS_OS_DEFAULT_VENDOR_CODE,
            .value = 0,
            .index = MS_OS_COMPAT_ID_WINDEX,
            .length = 40,
    };
    std::array<std::uint8_t, 40> buffer{};
    const auto result = core->control(get_compat_id, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(std::string(buffer.begin() + 18, buffer.begin() + 23), "RNDIS");
    EXPECT_EQ(std::string(buffer.begin() + 26, buffer.begin() + 33), "5162001");
}

TEST(RndisProtocol, PacketHeaderWriteToMatchesAppendTo) {
    const RndisPacketHeader header{
            static_cast<std::uint32_t>(rndis_msg(RndisMessageType::Packet)), 44u + 1500u, 36u, 1500u,
    };
    std::array<std::uint8_t, sizeof(RndisPacketHeader)> direct{};
    header.write_to(direct);

    std::vector<std::uint8_t> appended;
    ASSERT_TRUE(header.append_to(appended));
    ASSERT_EQ(appended.size(), direct.size());
    EXPECT_TRUE(std::equal(appended.begin(), appended.end(), direct.begin()));

    // 字段按小端线格式写入，与 host 解析的 DataOffset 基准一致
    RndisPacketHeader parsed{};
    std::memcpy(&parsed, direct.data(), sizeof(parsed));
    EXPECT_EQ(parsed.message_length, 1544u);
    EXPECT_EQ(data_start_offset(parsed), 44u);
}

// ==================== 直连 I/O ====================

TEST(Rndis, DirectInServesQueuedMessage) {
    RndisFixture f;
    f.data.on_connection();
    const std::vector<std::uint8_t> frame(60, 0x88);
    ASSERT_EQ(f.data.send_frame(frame), frame.size());

    DirectIoSource source;
    ASSERT_TRUE(f.data.start_direct_in(0x81, 2048, source));
    ASSERT_GE(source.length, 44u + frame.size());
    EXPECT_EQ(source.memory[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::Packet)));
    EXPECT_EQ(source.memory[44], 0x88);

    std::array<std::uint8_t, 256> buffer{};
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);

    ASSERT_NE(source.complete, nullptr);
    source.complete(source.context, source.length, 0);
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);
    EXPECT_FALSE(f.data.start_direct_in(0x81, 2048, source));
}

TEST(Rndis, DirectInNotConsumedKeepsMessageForBufferedPath) {
    RndisFixture f;
    f.data.on_connection();
    const std::vector<std::uint8_t> frame(50, 0x99);
    ASSERT_EQ(f.data.send_frame(frame), frame.size());

    DirectIoSource source;
    ASSERT_TRUE(f.data.start_direct_in(0x81, 2048, source));
    source.complete(source.context, 0, DIRECT_IO_NOT_CONSUMED);

    std::array<std::uint8_t, 256> buffer{};
    const auto result = f.data.on_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(buffer[0], static_cast<std::uint8_t>(rndis_msg(RndisMessageType::Packet)));
    EXPECT_EQ(buffer[44], 0x99);
}

TEST(Rndis, DirectInDisconnectReleasesHeldMessage) {
    RndisFixture f;
    f.data.on_connection();
    ASSERT_EQ(f.data.send_frame(std::vector<std::uint8_t>(32, 0x71)), 32u);

    DirectIoSource source;
    ASSERT_TRUE(f.data.start_direct_in(0x81, 2048, source));
    f.data.on_disconnection();

    std::array<std::uint8_t, 256> buffer{};
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);
    EXPECT_FALSE(f.data.start_direct_in(0x81, 2048, source));
}

TEST(Rndis, DirectOutWritesReassemblyBufferAndDecodesPackets) {
    RndisFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> frame(60, 0x42);
    frame[0] = 0x02;
    const auto message = make_packet(frame);
    const auto split = static_cast<std::size_t>(64);

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, split, sink));
    ASSERT_EQ(sink.capacity, split);
    std::copy_n(message.begin(), split, sink.memory.begin());
    sink.complete(sink.context, split, 0);
    EXPECT_TRUE(f.backend.received.empty());

    ASSERT_TRUE(f.data.start_direct_out(0x01, split, sink));
    const auto remaining = message.size() - split;
    std::copy(message.begin() + static_cast<std::ptrdiff_t>(split), message.end(), sink.memory.begin());
    sink.complete(sink.context, remaining, 0);

    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame);
}

TEST(Rndis, DirectOutHandlesAggregatedMessages) {
    RndisFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> first(20, 0x11);
    std::vector<std::uint8_t> second(30, 0x22);
    first[0] = 0x02;
    second[0] = 0x02;
    auto message = make_packet(first);
    const auto second_message = make_packet(second);
    message.insert(message.end(), second_message.begin(), second_message.end());

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, message.size(), sink));
    std::copy(message.begin(), message.end(), sink.memory.begin());
    sink.complete(sink.context, message.size(), 0);

    ASSERT_EQ(f.backend.received.size(), 2u);
    EXPECT_EQ(f.backend.received[0], first);
    EXPECT_EQ(f.backend.received[1], second);
}

TEST(Rndis, DirectOutNotConsumedFallsBackToOnOut) {
    RndisFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> frame(60, 0x43);
    frame[0] = 0x02;
    const auto message = make_packet(frame);

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, message.size(), sink));
    sink.complete(sink.context, 0, DIRECT_IO_NOT_CONSUMED);

    f.data.on_out(0x01, message);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame);
}

TEST(Rndis, DirectOutAbortKeepsStreamState) {
    RndisFixture f;
    f.data.on_connection();
    std::vector<std::uint8_t> frame(40, 0x54);
    frame[0] = 0x02;
    const auto message = make_packet(frame);

    DirectIoSink sink;
    ASSERT_TRUE(f.data.start_direct_out(0x01, message.size(), sink));
    sink.complete(sink.context, 0, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));
    EXPECT_TRUE(f.backend.received.empty());

    // 中止写入的数据不能进入消息流，下一笔普通传输仍能解析
    f.data.on_out(0x01, message);
    ASSERT_EQ(f.backend.received.size(), 1u);
    EXPECT_EQ(f.backend.received[0], frame);
}

TEST(Rndis, DirectOutRejectedWhenRxQueueIsFull) {
    auto device = RndisFixture::make_device(UsbSpeed::High);
    RndisDataInterfaceHandler data{device.interfaces[1], nullptr};
    data.set_interface_number(1);
    data.on_connection();
    data.set_rx_max_pending(1);
    std::vector<std::uint8_t> frame(20, 0x66);
    frame[0] = 0x02;
    data.on_out(0x01, make_packet(frame));

    DirectIoSink sink;
    EXPECT_FALSE(data.start_direct_out(0x01, 64, sink));
}
