//  通用管道设备测试：IN/OUT FIFO、控制 OUT 队列、自定义描述符。

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/PipeHandler.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

struct PipeFixture {
    UsbDevice device = make_device();
    PipeDevice pipe;
    std::shared_ptr<PipeInterfaceHandler> handler = pipe.add_interface(device.interfaces[0]);
    DeviceHandler core{device};

    static UsbDevice make_device() {
        return *UsbDevice::make("1-1", 0x1234, 0x5678,
                                {UsbInterface{
                                        .interface_class = 0xFF,
                                        .interface_subclass = 0,
                                        .interface_protocol = 0,
                                        .interface_number = 0,
                                        .endpoints = {{
                                                UsbEndpoint{.address = 0x01,
                                                            .attributes = static_cast<std::uint8_t>(
                                                                    EndpointAttributes::Bulk),
                                                            .max_packet_size = 64,
                                                            .interval = 0},
                                                UsbEndpoint{.address = 0x81,
                                                            .attributes = static_cast<std::uint8_t>(
                                                                    EndpointAttributes::Bulk),
                                                            .max_packet_size = 64,
                                                            .interval = 0},
                                        }},
                                }});
    }

    PipeFixture() {
        core.bind_interface(0, handler);
        EXPECT_FALSE(core.setup_interface_handlers());
        const SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
        core.notify_connection(true);
    }
};

} // namespace

TEST(Pipe, OutDataReachesReader) {
    PipeFixture f;
    const std::vector<std::uint8_t> payload{1, 2, 3, 4};
    f.core.write_out(0x01, payload);

    PipeXfer xfer;
    ASSERT_TRUE(f.pipe.read(xfer, 0));
    EXPECT_EQ(xfer.ep, 0x01);
    EXPECT_EQ(xfer.data, payload);
    EXPECT_FALSE(xfer.setup.has_value());
}

TEST(Pipe, OutHandlerConsumesSynchronously) {
    PipeFixture f;
    std::uint8_t seen_ep = 0;
    std::vector<std::uint8_t> seen;
    f.pipe.set_out_handler([&](std::uint8_t ep, std::span<const std::uint8_t> data) {
        seen_ep = ep;
        seen.assign(data.begin(), data.end());
    });

    const std::vector<std::uint8_t> payload{5, 6, 7};
    f.core.write_out(0x01, payload);
    EXPECT_EQ(seen_ep, 0x01);
    EXPECT_EQ(seen, payload);

    // 同步回调已经消费数据，不再进入 read() 队列
    PipeXfer xfer;
    EXPECT_FALSE(f.pipe.read(xfer, 1));
    // 不占队列槽位，任意长度都允许
    EXPECT_TRUE(f.handler->can_receive(0x01, 1U << 20));
}

TEST(Pipe, TryWriteIsNonBlocking) {
    PipeFixture f;
    f.pipe.set_in_fifo_capacity(4);

    const std::array<std::uint8_t, 4> first{1, 2, 3, 4};
    EXPECT_EQ(f.pipe.try_write(0x81, first), 4U);

    const std::array<std::uint8_t, 2> second{5, 6};
    EXPECT_EQ(f.pipe.try_write(0x81, second), 0U);
}

TEST(Pipe, OutLargeTransferSplitsOnlyInFixedBuild) {
    PipeFixture f;
    const std::size_t size = config::device_runtime_no_heap ? config::out_message_bytes + 100 : 8192;
    std::vector<std::uint8_t> payload(size);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i);
    }
    ASSERT_TRUE(f.handler->can_receive(0x01, payload.size()));
    f.core.write_out(0x01, payload);

    PipeXfer first;
    ASSERT_TRUE(f.pipe.read(first, 0));
    EXPECT_EQ(first.data.size(), config::device_runtime_no_heap ? config::out_message_bytes : payload.size());
    EXPECT_EQ(first.data[0], 0);

    if constexpr (config::device_runtime_no_heap) {
        // 单笔超过槽位时按字节流拆成多块，块边界不影响内容
        EXPECT_EQ(first.data.back(), static_cast<std::uint8_t>((config::out_message_bytes - 1) % 256));
        PipeXfer second;
        ASSERT_TRUE(f.pipe.read(second, 0));
        EXPECT_EQ(second.data.size(), 100u);
        EXPECT_EQ(second.data[0], static_cast<std::uint8_t>(config::out_message_bytes % 256));
        EXPECT_EQ(second.data[99], static_cast<std::uint8_t>((size - 1) % 256));
        EXPECT_FALSE(f.pipe.read(second, 1));
    }
    else {
        EXPECT_FALSE(f.pipe.read(first, 1));
    }
}

TEST(Pipe, InWriteBuildsInResult) {
    PipeFixture f;
    PipeXfer xfer;
    xfer.ep = 0x81;
    xfer.data = {9, 8, 7};
    ASSERT_EQ(f.pipe.write(xfer, 0), 3u);

    std::array<std::uint8_t, 16> buffer{};
    const auto result = f.core.read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 3u);
    EXPECT_EQ(buffer[0], 9);
    EXPECT_EQ(buffer[2], 7);
}

TEST(Pipe, FifoCapacityLimitsWrite) {
    PipeFixture f;
    f.pipe.set_in_fifo_capacity(4);
    PipeXfer xfer;
    xfer.ep = 0x81;
    xfer.data = {1, 2, 3, 4, 5, 6};
    // 单次写最多填满容量，剩余由调用方重试
    EXPECT_EQ(f.pipe.write(xfer, 0), 4u);

    std::array<std::uint8_t, 16> buffer{};
    const auto result = f.core.read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 4u);
}

TEST(Pipe, ReadNotifiesOutReadyWhenQueueWasFull) {
    PipeFixture f;
    int notifications = 0;
    DeviceHooks hooks{};
    hooks.context = &notifications;
    hooks.out_ready = [](void *context, std::uint8_t) noexcept {
        ++*static_cast<int *>(context);
    };
    f.core.set_hooks(hooks);

    const std::size_t limit = config::device_runtime_no_heap ? config::out_message_slots : 64;
    const std::vector<std::uint8_t> payload(8, 0x5A);
    for (std::size_t i = 0; i < limit; ++i) {
        ASSERT_TRUE(f.handler->can_receive(0x01, payload.size()));
        f.core.write_out(0x01, payload);
    }
    EXPECT_FALSE(f.handler->can_receive(0x01, payload.size()));

    // 取走一笔后必须通知适配器，否则 DCD 不会再挂 OUT 请求
    PipeXfer xfer;
    ASSERT_TRUE(f.pipe.read(xfer, 0));
    EXPECT_EQ(notifications, 1);
    EXPECT_TRUE(f.handler->can_receive(0x01, payload.size()));
}

TEST(Pipe, ControlOutQueuedForReader) {
    PipeFixture f;
    const std::array<std::uint8_t, 2> payload{0xAA, 0xBB};
    const SetupPacket setup{
            .request_type = 0x21, // OUT | Class | Interface
            .request = 0x01,
            .value = 0,
            .index = 0,
            .length = payload.size(),
    };
    ASSERT_EQ(f.core.control(setup, payload, {}).action, ControlAction::Handled);

    PipeXfer xfer;
    ASSERT_TRUE(f.pipe.read(xfer, 0));
    EXPECT_EQ(xfer.ep, 0);
    ASSERT_TRUE(xfer.setup.has_value());
    EXPECT_EQ(xfer.setup->request, 0x01);
    EXPECT_EQ(xfer.data, (std::vector<std::uint8_t>{0xAA, 0xBB}));
}

TEST(Pipe, ControlInHandlerResponds) {
    PipeFixture f;
    f.pipe.set_control_handler([](const SetupPacket &, std::span<const std::uint8_t>,
                                  std::span<std::uint8_t> in) -> ControlResult {
        if (in.size() < 2) {
            return ControlResult::stall();
        }
        in[0] = 0x5A;
        in[1] = 0xA5;
        return ControlResult::data_in(2);
    });
    const SetupPacket setup{
            .request_type = 0xA1, // IN | Class | Interface
            .request = 0x02,
            .value = 0,
            .index = 0,
            .length = 2,
    };
    std::array<std::uint8_t, 2> buffer{};
    const auto result = f.core.control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 2u);
    EXPECT_EQ(buffer[0], 0x5A);
    EXPECT_EQ(buffer[1], 0xA5);
}

TEST(Pipe, CustomDescriptorDispatch) {
    PipeFixture f;
    f.pipe.set_custom_descriptor(0x22, {0x05, 0x01, 0x09, 0x06});
    std::array<std::uint8_t, 16> buffer{};
    const SetupPacket setup{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = 0x2200,
            .index = 0,
            .length = buffer.size(),
    };
    const auto result = f.core.control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 4u);
    EXPECT_EQ(buffer[3], 0x06);
}

TEST(Pipe, ControlInDeferredViaReadWrite) {
    PipeFixture f;
    const SetupPacket setup{
            .request_type = 0xC1, // IN | Vendor | Interface
            .request = 0x33,
            .value = 0,
            .index = 0,
            .length = 4,
    };
    std::array<std::uint8_t, 4> buffer{};
    EXPECT_EQ(f.core.control(setup, {}, buffer).action, ControlAction::Deferred);

    // 业务线程从 read() 拿到 IN 控制请求
    PipeXfer request;
    ASSERT_TRUE(f.pipe.read(request, 100));
    EXPECT_EQ(request.ep, 0);
    ASSERT_TRUE(request.setup.has_value());
    EXPECT_EQ(request.setup->request, 0x33);

    // 数据还没写：重问仍然是 Deferred
    EXPECT_EQ(f.core.control(setup, {}, buffer).action, ControlAction::Deferred);

    // write(ep=0) 应答后，适配器重问拿到 DataIn
    PipeXfer reply;
    reply.ep = 0;
    reply.data = {7, 8, 9};
    EXPECT_EQ(f.pipe.write(reply, 0), 3u);
    const auto result = f.core.control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 3u);
    EXPECT_EQ(buffer[0], 7);
    EXPECT_EQ(buffer[2], 9);
}

TEST(Pipe, StandardRequestHandlerOverrides) {
    PipeFixture f;
    int set_interface_calls = 0;
    std::uint16_t last_alt = 0;
    PipeStandardRequestHandler handler;
    handler.get_interface = [](PipeDevice &, std::uint32_t *status) {
        *status = 0;
        return std::uint8_t{4};
    };
    handler.set_interface = [&](PipeDevice &, std::uint16_t alt, std::uint32_t *status) {
        ++set_interface_calls;
        last_alt = alt;
        *status = 0;
    };
    handler.endpoint_get_status = [](PipeDevice &, std::uint8_t ep, std::uint32_t *status) {
        *status = 0;
        return static_cast<std::uint16_t>(ep == 0x81 ? 1 : 0);
    };
    f.pipe.set_standard_request_handler(handler);

    const SetupPacket get_interface{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::GetInterface),
            .value = 0,
            .index = 0,
            .length = 1,
    };
    std::array<std::uint8_t, 2> buffer{};
    auto result = f.core.control(get_interface, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 4);

    const SetupPacket set_interface{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = 2,
            .index = 0,
            .length = 0,
    };
    EXPECT_EQ(f.core.control(set_interface, {}, {}).action, ControlAction::Handled);
    EXPECT_EQ(set_interface_calls, 1);
    EXPECT_EQ(last_alt, 2);

    const SetupPacket endpoint_status{
            .request_type = 0x82,
            .request = static_cast<std::uint8_t>(StandardRequest::GetStatus),
            .value = 0,
            .index = 0x81,
            .length = 2,
    };
    result = f.core.control(endpoint_status, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 2u);
    EXPECT_EQ(buffer[0], 1);
    EXPECT_EQ(buffer[1], 0);
}

TEST(Pipe, ReadTimesOutWithoutData) {
    PipeFixture f;
    PipeXfer xfer;
    EXPECT_FALSE(f.pipe.read(xfer, 10));
}

TEST(Pipe, DisconnectUnblocksReadAndWrite) {
    PipeFixture f;
    f.core.notify_connection(false);

    PipeXfer xfer;
    EXPECT_FALSE(f.pipe.read(xfer, 1000)); // 不应等满超时
    EXPECT_EQ(f.pipe.write(PipeXfer{.ep = 0x81, .data = {1, 2, 3}}, 1000), 0u);
}

TEST(Pipe, FifoFullWriteWaitsForHost) {
    PipeFixture f;
    f.pipe.set_in_fifo_capacity(1);

    // 容量 1：一次只能写 1 字节
    EXPECT_EQ(f.pipe.write(PipeXfer{.ep = 0x81, .data = {1, 2, 3}}, 10), 1u);
    EXPECT_EQ(f.pipe.write(PipeXfer{.ep = 0x81, .data = {4, 5}}, 10), 0u); // 满了

    // 主机取走后腾出空间
    std::array<std::uint8_t, 8> buffer{};
    const auto result = f.core.read_in(0x81, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    ASSERT_EQ(result.length, 1u);
    EXPECT_EQ(buffer[0], 1);
    EXPECT_EQ(f.pipe.write(PipeXfer{.ep = 0x81, .data = {4, 5}}, 10), 1u);
}

TEST(Pipe, ReadPreservesGlobalRequestOrderAcrossEndpoints) {
    // 数据 OUT 与控制 OUT 共用一个 FIFO：read() 必须按到达顺序返回，
    // 不能按端点分队列打乱业务层看到的请求序列
    PipeFixture f;
    f.core.write_out(0x01, std::vector<std::uint8_t>{1});
    const std::array<std::uint8_t, 1> control_payload{2};
    const SetupPacket setup{
            .request_type = 0x21,
            .request = 0x01,
            .value = 0,
            .index = 0,
            .length = control_payload.size(),
    };
    ASSERT_EQ(f.core.control(setup, control_payload, {}).action, ControlAction::Handled);
    f.core.write_out(0x01, std::vector<std::uint8_t>{3});

    PipeXfer xfer;
    ASSERT_TRUE(f.pipe.read(xfer, 0));
    EXPECT_EQ(xfer.ep, 0x01);
    EXPECT_EQ(xfer.data, (std::vector<std::uint8_t>{1}));

    ASSERT_TRUE(f.pipe.read(xfer, 0));
    EXPECT_EQ(xfer.ep, 0);
    ASSERT_TRUE(xfer.setup.has_value());
    EXPECT_EQ(xfer.data, (std::vector<std::uint8_t>{2}));

    ASSERT_TRUE(f.pipe.read(xfer, 0));
    EXPECT_EQ(xfer.ep, 0x01);
    EXPECT_EQ(xfer.data, (std::vector<std::uint8_t>{3}));
}
