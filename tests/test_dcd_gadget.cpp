#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/PipeDeviceHandler.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;

namespace {

/// 记录调用并允许测试模拟硬件行为的 DCD
class MockDcd final : public DcdOps {
public:
    struct InQueue {
        std::uint8_t address = 0;
        std::vector<std::uint8_t> data;
        bool zlp = false;
    };

    bool init(UsbSpeed speed) override {
        init_called = true;
        init_speed = speed;
        return init_ok;
    }

    void deinit() override {
        ++deinit_calls;
    }

    void connect(bool connected) override {
        this->connected = connected;
        ++connect_calls;
    }

    int ep0_read(std::uint8_t *data, std::uint16_t length) override {
        ep0_read_lengths.push_back(length);
        if (ep0_read_error != 0) {
            return ep0_read_error;
        }
        const std::size_t available = ep0_read_data.size() - ep0_read_offset;
        const std::size_t count = std::min<std::size_t>(length, available);
        if (count != 0) {
            std::memcpy(data, ep0_read_data.data() + ep0_read_offset, count);
            ep0_read_offset += count;
        }
        return static_cast<int>(count);
    }

    int ep0_write(const std::uint8_t *data, std::uint16_t length) override {
        if (length == 0) {
            ep0_writes.emplace_back();
        }
        else {
            ep0_writes.emplace_back(data, data + length);
        }
        return length;
    }

    int ep0_status() override {
        ++ep0_status_calls;
        sequence.emplace_back("status");
        return 0;
    }

    void ep0_stall() override {
        ++ep0_stalls;
        sequence.emplace_back("stall");
    }

    bool ep_open(const UsbEndpoint &endpoint) override {
        opened.push_back(endpoint.address);
        return open_ok;
    }

    void ep_close(std::uint8_t address) override {
        closed.push_back(address);
    }

    bool ep_queue_in(std::uint8_t address, const std::uint8_t *data, std::uint16_t length,
                     bool zero_length_packet) override {
        InQueue queue;
        queue.address = address;
        queue.zlp = zero_length_packet;
        if (length != 0) {
            queue.data.assign(data, data + length);
        }
        in_queues.push_back(std::move(queue));
        return queue_in_ok;
    }

    bool ep_queue_out(std::uint8_t address, std::uint8_t *buffer, std::uint16_t length) override {
        out_address = address;
        out_buffer = buffer;
        out_length = length;
        ++out_queues;
        return queue_out_ok;
    }

    void ep_set_halt(std::uint8_t address, bool halt) override {
        halts.emplace_back(address, halt);
    }

    void set_address(std::uint8_t address) override {
        addresses.push_back(address);
        sequence.emplace_back("address");
    }

    bool init_ok = true;
    bool open_ok = true;
    bool queue_in_ok = true;
    bool queue_out_ok = true;
    bool init_called = false;
    UsbSpeed init_speed = UsbSpeed::Unknown;
    int deinit_calls = 0;
    bool connected = false;
    int connect_calls = 0;

    std::vector<std::uint16_t> ep0_read_lengths;
    std::vector<std::uint8_t> ep0_read_data;
    std::size_t ep0_read_offset = 0;
    int ep0_read_error = 0;
    std::vector<std::vector<std::uint8_t>> ep0_writes;
    int ep0_status_calls = 0;
    int ep0_stalls = 0;
    std::vector<std::string> sequence;

    std::vector<std::uint8_t> opened;
    std::vector<std::uint8_t> closed;
    std::vector<InQueue> in_queues;
    std::uint8_t out_address = 0;
    std::uint8_t *out_buffer = nullptr;
    std::uint16_t out_length = 0;
    int out_queues = 0;
    std::vector<std::pair<std::uint8_t, bool>> halts;
    std::vector<std::uint8_t> addresses;
};

std::shared_ptr<UsbDevice> make_pipe_device(bool with_handler = true, PipeDeviceHandler **out_pipe = nullptr,
                                            bool two_alts = false) {
    std::vector<std::vector<UsbEndpoint>> alt_settings = {{
            UsbEndpoint{.address = 0x81, .attributes = 0x02, .max_packet_size = 64, .interval = 0},
            UsbEndpoint{.address = 0x02, .attributes = 0x02, .max_packet_size = 64, .interval = 0},
    }};
    if (two_alts) {
        alt_settings.push_back({
                UsbEndpoint{.address = 0x83, .attributes = 0x02, .max_packet_size = 64, .interval = 0},
                UsbEndpoint{.address = 0x04, .attributes = 0x02, .max_packet_size = 64, .interval = 0},
        });
    }
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = std::move(alt_settings),
            },
    };
    auto device = std::make_shared<UsbDevice>(UsbDevice{
            .path = "/test/dcd_pipe",
            .busid = "1-1",
            .bus_num = 1,
            .dev_num = 1,
            .speed = static_cast<std::uint32_t>(UsbSpeed::Full),
            .vendor_id = 0x1234,
            .product_id = 0x5690,
            .device_bcd = 0x0100,
            .device_class = 0x00,
            .device_subclass = 0x00,
            .device_protocol = 0x00,
            .configuration_value = 1,
            .num_configurations = 1,
            .interfaces = interfaces,
            .ep0_in = UsbEndpoint::get_ep0_in(UsbSpeed::Full),
            .ep0_out = UsbEndpoint::get_ep0_out(UsbSpeed::Full),
    });
    if (with_handler) {
        auto pipe = device->with_handler<PipeDeviceHandler>();
        pipe->setup_interface_handlers();
        if (out_pipe) {
            *out_pipe = pipe.get();
        }
    }
    return device;
}

struct DcdFixture {
    explicit DcdFixture(bool with_handler = true, bool two_alts = false) {
        device = make_pipe_device(with_handler, &pipe, two_alts);
        gadget = std::make_unique<DcdGadget>(device, ops);
        gadget->start(ec);
    }

    ~DcdFixture() {
        gadget->stop();
    }

    void poll() {
        gadget->poll();
    }

    void send_setup(std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                    std::uint16_t index, std::uint16_t length) {
        SetupPacket setup{
                .request_type = request_type,
                .request = request,
                .value = value,
                .index = index,
                .length = length,
        };
        const auto bytes = setup.to_bytes();
        gadget->post_setup(bytes.data());
        poll();
    }

    void configure() {
        send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0, 0);
    }

    /// 模拟主机发来一笔 OUT 数据并完成
    void deliver_out(const std::vector<std::uint8_t> &payload) {
        ASSERT_NE(ops.out_buffer, nullptr);
        ASSERT_LE(payload.size(), static_cast<std::size_t>(ops.out_length));
        if (!payload.empty()) {
            std::memcpy(ops.out_buffer, payload.data(), payload.size());
        }
        gadget->post_xfer_complete(ops.out_address, static_cast<std::uint16_t>(payload.size()), 0);
        poll();
    }

    std::shared_ptr<UsbDevice> device;
    PipeDeviceHandler *pipe = nullptr;
    MockDcd ops;
    std::unique_ptr<DcdGadget> gadget;
    usbipdcpp::error_code ec;
};

bool contains(const std::vector<std::uint8_t> &values, std::uint8_t value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

} // namespace

TEST(TestDcdGadget, StartAndStopLifecycle) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    EXPECT_TRUE(fixture.gadget->is_started());
    EXPECT_TRUE(fixture.ops.init_called);
    EXPECT_EQ(fixture.ops.init_speed, UsbSpeed::Full);
    EXPECT_TRUE(fixture.ops.connected);
    EXPECT_EQ(fixture.ops.connect_calls, 1);

    fixture.gadget->stop();
    EXPECT_FALSE(fixture.gadget->is_started());
    EXPECT_FALSE(fixture.ops.connected);
    EXPECT_EQ(fixture.ops.deinit_calls, 1);

    // 幂等：再次 stop 不能再动硬件
    fixture.gadget->stop();
    EXPECT_EQ(fixture.ops.deinit_calls, 1);
    EXPECT_EQ(fixture.ops.connect_calls, 2);
}

TEST(TestDcdGadget, StartWithoutHandlerFails) {
    auto device = make_pipe_device(false);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    usbipdcpp::error_code ec;
    gadget.start(ec);
    EXPECT_TRUE(ec);
    EXPECT_FALSE(gadget.is_started());
    EXPECT_FALSE(ops.init_called);
    EXPECT_EQ(ops.connect_calls, 0);
}

TEST(TestDcdGadget, InitFailureFailsStart) {
    auto device = make_pipe_device();
    MockDcd ops;
    ops.init_ok = false;
    DcdGadget gadget(device, ops);
    usbipdcpp::error_code ec;
    gadget.start(ec);
    EXPECT_TRUE(ec);
    EXPECT_FALSE(gadget.is_started());
    EXPECT_TRUE(ops.init_called);
    EXPECT_EQ(ops.connect_calls, 0);
}

TEST(TestDcdGadget, GetDeviceDescriptorIsWrittenToEp0) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x80, static_cast<std::uint8_t>(StandardRequest::GetDescriptor), 0x0100, 0, 18);

    ASSERT_EQ(fixture.ops.ep0_writes.size(), 1u);
    const auto &data = fixture.ops.ep0_writes[0];
    ASSERT_EQ(data.size(), 18u);
    EXPECT_EQ(data[0], 18u);  // bLength
    EXPECT_EQ(data[1], 1u);   // DEVICE 描述符
    EXPECT_EQ(fixture.ops.ep0_stalls, 0);
    EXPECT_EQ(fixture.ops.ep0_status_calls, 0);
}

TEST(TestDcdGadget, SetConfigurationOpensEndpointsAndCompletesStatus) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.configure();

    EXPECT_TRUE(contains(fixture.ops.opened, 0x81));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x02));
    EXPECT_EQ(fixture.ops.ep0_status_calls, 1);
    EXPECT_EQ(fixture.ops.ep0_stalls, 0);
    // IN 端点在等设备模型产出数据，此时不应有硬件发送
    EXPECT_TRUE(fixture.ops.in_queues.empty());
    // OUT 端点应立即挂上接收缓冲
    ASSERT_NE(fixture.ops.out_buffer, nullptr);
    EXPECT_EQ(fixture.ops.out_address, 0x02);
    EXPECT_EQ(fixture.ops.out_length % 64, 0);
}

TEST(TestDcdGadget, SetAddressHappensAfterStatusStage) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetAddress), 0x87, 0, 0);

    ASSERT_EQ(fixture.ops.addresses.size(), 1u);
    EXPECT_EQ(fixture.ops.addresses[0], 7u);
    ASSERT_GE(fixture.ops.sequence.size(), 2u);
    EXPECT_EQ(fixture.ops.sequence[fixture.ops.sequence.size() - 2], "status");
    EXPECT_EQ(fixture.ops.sequence.back(), "address");
}

TEST(TestDcdGadget, ClearConfigurationClosesEndpoints) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 0, 0, 0);

    EXPECT_TRUE(contains(fixture.ops.closed, 0x81));
    EXPECT_TRUE(contains(fixture.ops.closed, 0x02));
    EXPECT_EQ(fixture.ops.ep0_status_calls, 2);
}

TEST(TestDcdGadget, ControlOutDataStageReachesDeviceAndCompletesStatus) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.ep0_read_data = {0x01, 0x02, 0x03, 0x04};

    // vendor 类型、接口 recipient 的 OUT 控制请求，数据阶段 4 字节
    fixture.send_setup(0x41, 0x01, 0, 0, 4);

    ASSERT_EQ(fixture.ops.ep0_read_lengths.size(), 1u);
    EXPECT_EQ(fixture.ops.ep0_read_lengths[0], 4u);

    PipeXfer xfer;
    ASSERT_TRUE(fixture.pipe->read(xfer, 200));
    EXPECT_EQ(xfer.ep, 0u);
    ASSERT_TRUE(xfer.setup_req.has_value());
    EXPECT_EQ(xfer.setup_req->request, 0x01);
    EXPECT_EQ(xfer.data, fixture.ops.ep0_read_data);

    // read() 取走即应答，下一次 poll 走状态阶段
    fixture.poll();
    EXPECT_EQ(fixture.ops.ep0_status_calls, 1);
    EXPECT_EQ(fixture.ops.ep0_stalls, 0);
}

TEST(TestDcdGadget, ControlOutReadFailureStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.ep0_read_error = -5;

    fixture.send_setup(0x40, 0x01, 0, 0, 4);

    EXPECT_EQ(fixture.ops.ep0_read_lengths.size(), 1u);
    EXPECT_EQ(fixture.ops.ep0_stalls, 1);
    EXPECT_TRUE(fixture.ops.ep0_writes.empty());
}

TEST(TestDcdGadget, OutAndInDataPlane) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.deliver_out({0x10, 0x20, 0x30, 0x40, 0x50});

    PipeXfer read_xfer;
    ASSERT_TRUE(fixture.pipe->read(read_xfer, 200));
    EXPECT_EQ(read_xfer.ep, 0x02);
    EXPECT_EQ(read_xfer.data, (std::vector<std::uint8_t>{0x10, 0x20, 0x30, 0x40, 0x50}));

    // 设备模型向 IN 端点写数据，DcdGadget 应交给硬件发送
    const std::vector<std::uint8_t> payload = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();

    ASSERT_EQ(fixture.ops.in_queues.size(), 1u);
    EXPECT_EQ(fixture.ops.in_queues[0].address, 0x81);
    EXPECT_EQ(fixture.ops.in_queues[0].data, payload);
    EXPECT_FALSE(fixture.ops.in_queues[0].zlp);

    // 硬件发送完成后再向设备模型要下一笔数据
    fixture.gadget->post_xfer_complete(0x81, static_cast<std::uint16_t>(payload.size()), 0);
    fixture.poll();
    EXPECT_EQ(fixture.ops.in_queues.size(), 1u);
}

TEST(TestDcdGadget, InTransferMultipleOfPacketSizeNeedsZlp) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload(64, 0x5A);
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();

    ASSERT_EQ(fixture.ops.in_queues.size(), 1u);
    EXPECT_EQ(fixture.ops.in_queues[0].data.size(), 64u);
    EXPECT_TRUE(fixture.ops.in_queues[0].zlp);
}

TEST(TestDcdGadget, InStallSetsHaltAndClearFeatureResumes) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    ASSERT_EQ(fixture.ops.in_queues.size(), 1u);

    // 硬件报告 STALL
    fixture.gadget->post_xfer_complete(0x81, 0, -EPIPE);
    fixture.poll();
    ASSERT_FALSE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x81, true}));

    // CLEAR_FEATURE(ENDPOINT_HALT)
    fixture.send_setup(0x02, static_cast<std::uint8_t>(StandardRequest::ClearFeature), 0, 0x81, 0);
    ASSERT_GE(fixture.ops.halts.size(), 2u);
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x81, false}));

    // 恢复后可以继续发送数据
    const std::vector<std::uint8_t> next = {4, 5, 6};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = next}, 200), next.size());
    fixture.poll();
    ASSERT_EQ(fixture.ops.in_queues.size(), 2u);
    EXPECT_EQ(fixture.ops.in_queues[1].data, next);
}

TEST(TestDcdGadget, BusResetClosesEndpointsAndAllowsReconfigure) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto opened_before = fixture.ops.opened.size();

    fixture.gadget->post_bus_reset(UsbSpeed::Full);
    fixture.poll();

    EXPECT_TRUE(contains(fixture.ops.closed, 0x81));
    EXPECT_TRUE(contains(fixture.ops.closed, 0x02));

    fixture.configure();
    EXPECT_EQ(fixture.ops.opened.size(), opened_before + 2);
}

TEST(TestDcdGadget, UnplugClosesEndpoints) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.gadget->post_unplug();
    fixture.poll();

    EXPECT_TRUE(contains(fixture.ops.closed, 0x81));
    EXPECT_TRUE(contains(fixture.ops.closed, 0x02));
    EXPECT_FALSE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, EventQueueOverflowRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    for (int i = 0; i < 40; ++i) {
        fixture.gadget->post_suspend();
    }
    fixture.poll();

    EXPECT_TRUE(fixture.gadget->overflowed());
    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, EventsPostedBeforeStartAreIgnored) {
    auto device = make_pipe_device();
    MockDcd ops;
    DcdGadget gadget(device, ops);

    SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = 0x0100,
            .index = 0,
            .length = 18,
    };
    const auto bytes = setup.to_bytes();
    gadget.post_setup(bytes.data());

    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    gadget.poll();

    EXPECT_TRUE(ops.ep0_writes.empty());
    gadget.stop();
}

TEST(TestDcdGadget, StartTwiceIsIdempotent) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    usbipdcpp::error_code ec;
    fixture.gadget->start(ec);
    EXPECT_FALSE(ec);
    EXPECT_EQ(fixture.ops.init_called, true);
    EXPECT_EQ(fixture.ops.connect_calls, 1);
}

TEST(TestDcdGadget, SetInterfaceSwitchesAlternateSetting) {
    DcdFixture fixture(true, true);
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.send_setup(0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0, 0);

    EXPECT_TRUE(contains(fixture.ops.closed, 0x81));
    EXPECT_TRUE(contains(fixture.ops.closed, 0x02));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x83));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x04));
    EXPECT_EQ(fixture.ops.ep0_status_calls, 2);
    EXPECT_EQ(fixture.ops.ep0_stalls, 0);
}

TEST(TestDcdGadget, RejectedSetConfigurationStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 2, 0, 0);

    EXPECT_EQ(fixture.ops.ep0_stalls, 1);
    EXPECT_EQ(fixture.ops.ep0_status_calls, 0);
    EXPECT_TRUE(fixture.ops.opened.empty());
}

TEST(TestDcdGadget, UnsupportedOtherSpeedDescriptorStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    // 全速设备没有 other-speed 配置描述符，设备模型回 EPIPE
    fixture.send_setup(0x80, static_cast<std::uint8_t>(StandardRequest::GetDescriptor), 0x0700, 0, 9);

    EXPECT_EQ(fixture.ops.ep0_stalls, 1);
    EXPECT_TRUE(fixture.ops.ep0_writes.empty());
}

TEST(TestDcdGadget, SetFeatureHaltCancelsPendingInTransfer) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    // 配置完成后 IN 请求挂在设备模型里等数据
    fixture.send_setup(0x02, static_cast<std::uint8_t>(StandardRequest::SetFeature), 0, 0x81, 0);
    ASSERT_FALSE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x81, true}));

    // HALT 期间设备模型写出的数据不能交给硬件
    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    EXPECT_TRUE(fixture.ops.in_queues.empty());

    // CLEAR_FEATURE 后重新拉起端点，数据才发出去
    fixture.send_setup(0x02, static_cast<std::uint8_t>(StandardRequest::ClearFeature), 0, 0x81, 0);
    ASSERT_EQ(fixture.ops.in_queues.size(), 1u);
    EXPECT_EQ(fixture.ops.in_queues[0].data, payload);
}

TEST(TestDcdGadget, ControlInDataReachesEp0Write) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0xC1, 0x01, 0, 0, 4);
    PipeXfer xfer;
    ASSERT_TRUE(fixture.pipe->read(xfer, 200));
    EXPECT_EQ(xfer.ep, 0u);
    ASSERT_TRUE(xfer.setup_req.has_value());

    const std::vector<std::uint8_t> payload = {0xAA, 0xBB, 0xCC, 0xDD};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0, .data = payload}, 200), payload.size());
    fixture.poll();

    ASSERT_EQ(fixture.ops.ep0_writes.size(), 1u);
    EXPECT_EQ(fixture.ops.ep0_writes[0], payload);
}

TEST(TestDcdGadget, SetupWhileControlBusyStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    // 先挂起一笔 vendor IN 控制请求
    fixture.send_setup(0xC1, 0x01, 0, 0, 4);
    PipeXfer xfer;
    ASSERT_TRUE(fixture.pipe->read(xfer, 200));

    // 上一笔没完成时再来 SETUP：必须 STALL，不能打乱 EP0 状态机
    fixture.send_setup(0x80, static_cast<std::uint8_t>(StandardRequest::GetDescriptor), 0x0100, 0, 18);
    EXPECT_EQ(fixture.ops.ep0_stalls, 1);

    const std::vector<std::uint8_t> payload = {1, 2, 3, 4};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0, .data = payload}, 200), payload.size());
    fixture.poll();
    ASSERT_EQ(fixture.ops.ep0_writes.size(), 1u);
    EXPECT_EQ(fixture.ops.ep0_writes[0], payload);
}

TEST(TestDcdGadget, EpOpenFailureRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.open_ok = false;

    fixture.configure();

    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, QueueInFailureRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    fixture.ops.queue_in_ok = false;

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();

    EXPECT_EQ(fixture.ops.in_queues.size(), 1u);
    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, QueueOutFailureRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.queue_out_ok = false;

    fixture.configure();

    EXPECT_EQ(fixture.ops.out_queues, 1);
    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, UnknownEndpointCompletionIsIgnored) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const int out_queues = fixture.ops.out_queues;

    fixture.gadget->post_xfer_complete(0x85, 0, 0);
    fixture.poll();

    EXPECT_FALSE(fixture.gadget->stop_requested());
    EXPECT_EQ(fixture.ops.out_queues, out_queues);
}

TEST(TestDcdGadget, InHardwareErrorRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    ASSERT_EQ(fixture.ops.in_queues.size(), 1u);

    // 非 STALL 的硬件错误无法安全重试
    fixture.gadget->post_xfer_complete(0x81, 0, -5);
    fixture.poll();

    EXPECT_TRUE(fixture.gadget->stop_requested());
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(TestDcdGadget, OutStallSetsHaltWithoutRearm) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const int out_queues = fixture.ops.out_queues;

    fixture.gadget->post_xfer_complete(0x02, 0, -EPIPE);
    fixture.poll();

    ASSERT_FALSE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x02, true}));
    EXPECT_EQ(fixture.ops.out_queues, out_queues);
    EXPECT_FALSE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, OutHardwareErrorRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.gadget->post_xfer_complete(0x02, 0, -5);
    fixture.poll();

    EXPECT_TRUE(fixture.gadget->stop_requested());
    EXPECT_TRUE(fixture.ops.halts.empty());
}
