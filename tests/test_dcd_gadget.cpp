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
    struct Xfer {
        std::uint8_t address = 0;
        std::vector<std::uint8_t> data; // IN 方向的数据；OUT 为空
        std::uint16_t length = 0;
        XferKind kind = XferKind::Data;
    };

    DcdCapabilities capabilities() const override {
        return caps;
    }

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

    void set_address(std::uint8_t address) override {
        addresses.push_back(address);
    }

    bool ep_open(const UsbEndpoint &endpoint) override {
        opened.push_back(endpoint.address);
        return open_ok;
    }

    void ep_close(std::uint8_t address) override {
        closed.push_back(address);
        pending_out_valid = false;
    }

    void ep_close_all() override {
        ++close_all_calls;
        pending_out_valid = false;
    }

    bool ep_xfer(const DcdXfer &xfer) override {
        if ((xfer.address & 0x80) != 0) {
            if (!xfer_in_ok) {
                return false;
            }
            Xfer record;
            record.address = xfer.address;
            record.length = xfer.length;
            record.kind = xfer.kind;
            if (xfer.length != 0) {
                record.data.assign(xfer.buffer, xfer.buffer + xfer.length);
            }
            xfers.push_back(std::move(record));
            return true;
        }

        if (!xfer_out_ok) {
            return false;
        }
        Xfer record;
        record.address = xfer.address;
        record.length = xfer.length;
        record.kind = xfer.kind;
        xfers.push_back(std::move(record));
        pending_out_address = xfer.address;
        pending_out_buffer = xfer.buffer;
        pending_out_length = xfer.length;
        pending_out_valid = true;
        return true;
    }

    void ep_set_halt(std::uint8_t address, bool halt) override {
        halts.emplace_back(address, halt);
    }

    /// 模拟主机把数据写进最近一次 OUT 传输并完成它
    bool deliver_out(const std::vector<std::uint8_t> &payload, std::int32_t status = 0) {
        if (!pending_out_valid || payload.size() > pending_out_length) {
            return false;
        }
        if (!payload.empty()) {
            std::memcpy(pending_out_buffer, payload.data(), payload.size());
        }
        const auto address = pending_out_address;
        const auto length = static_cast<std::uint16_t>(payload.size());
        pending_out_valid = false;
        gadget->post_xfer_complete(address, length, status);
        return true;
    }

    DcdGadget *gadget = nullptr;
    DcdCapabilities caps{};

    bool init_ok = true;
    bool open_ok = true;
    bool xfer_in_ok = true;
    bool xfer_out_ok = true;
    bool init_called = false;
    UsbSpeed init_speed = UsbSpeed::Unknown;
    int deinit_calls = 0;
    bool connected = false;
    int connect_calls = 0;

    std::vector<Xfer> xfers;
    std::vector<std::uint8_t> opened;
    std::vector<std::uint8_t> closed;
    std::vector<std::pair<std::uint8_t, bool>> halts;
    std::vector<std::uint8_t> addresses;
    int close_all_calls = 0;

    std::uint8_t pending_out_address = 0;
    std::uint8_t *pending_out_buffer = nullptr;
    std::uint16_t pending_out_length = 0;
    bool pending_out_valid = false;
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
    explicit DcdFixture(bool with_handler = true, bool two_alts = false,
                        DcdCapabilities caps = {}) {
        device = make_pipe_device(with_handler, &pipe, two_alts);
        ops.caps = caps;
        gadget = std::make_unique<DcdGadget>(device, ops);
        ops.gadget = gadget.get();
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

    /// 完成最近一次 OUT 传输（EP0 数据阶段或数据端点）
    void complete_out(const std::vector<std::uint8_t> &payload) {
        ASSERT_TRUE(ops.deliver_out(payload));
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

bool contains_halt(const MockDcd &ops, std::uint8_t address) {
    return std::any_of(ops.halts.begin(), ops.halts.end(),
                       [address](const std::pair<std::uint8_t, bool> &entry) {
                           return entry.first == address && entry.second;
                       });
}

/// 最近一次匹配地址/长度/阶段的传输下标；没有返回 npos
std::size_t find_last_xfer(const MockDcd &ops, std::uint8_t address, std::int32_t length = -1,
                           int kind = -1) {
    for (std::size_t i = ops.xfers.size(); i > 0; --i) {
        const auto &xfer = ops.xfers[i - 1];
        if (xfer.address == address && (length < 0 || xfer.length == static_cast<std::uint16_t>(length)) &&
            (kind < 0 || static_cast<int>(xfer.kind) == kind)) {
            return i - 1;
        }
    }
    return std::string::npos;
}

std::size_t count_xfers(const MockDcd &ops, std::uint8_t address, std::int32_t length = -1) {
    std::size_t count = 0;
    for (const auto &xfer: ops.xfers) {
        if (xfer.address == address && (length < 0 || xfer.length == static_cast<std::uint16_t>(length))) {
            ++count;
        }
    }
    return count;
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

    fixture.gadget->stop();
    EXPECT_EQ(fixture.ops.deinit_calls, 1);
    EXPECT_EQ(fixture.ops.connect_calls, 2);
}

TEST(TestDcdGadget, StartWithoutHandlerFails) {
    auto device = make_pipe_device(false);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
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
    ops.gadget = &gadget;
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

    ASSERT_EQ(count_xfers(fixture.ops, 0x80), 1u);
    const auto index = find_last_xfer(fixture.ops, 0x80, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    const auto &data = fixture.ops.xfers[index].data;
    ASSERT_EQ(data.size(), 18u);
    EXPECT_EQ(data[0], 18u); // bLength
    EXPECT_EQ(data[1], 1u);  // DEVICE 描述符

    // IN 数据阶段完成后才发状态 OUT ZLP
    fixture.gadget->post_xfer_complete(0x80, 18, 0);
    fixture.poll();
    EXPECT_NE(find_last_xfer(fixture.ops, 0x00, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(TestDcdGadget, SetConfigurationOpensEndpointsAndCompletesStatus) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.configure();

    EXPECT_TRUE(contains(fixture.ops.opened, 0x81));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x02));
    EXPECT_GE(fixture.ops.close_all_calls, 1);
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
    EXPECT_NE(find_last_xfer(fixture.ops, 0x02, -1, static_cast<int>(XferKind::Data)),
              std::string::npos);
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 0u);
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(TestDcdGadget, SetAddressBeforeStatusByDefault) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetAddress), 0x87, 0, 0);

    ASSERT_EQ(fixture.ops.addresses.size(), 1u);
    EXPECT_EQ(fixture.ops.addresses[0], 7u); // 只保留 7 位地址
    // 默认 address_before_status=true：先改地址，再发状态
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
}

TEST(TestDcdGadget, SetAddressAfterStatusWhenCapabilitySaysSo) {
    DcdFixture fixture(true, false, DcdCapabilities{.per_endpoint_close = false,
                                                    .address_before_status = false});
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetAddress), 7, 0, 0);

    // 先发状态，地址还没应用
    EXPECT_TRUE(fixture.ops.addresses.empty());
    ASSERT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);

    // 状态阶段完成后才应用地址
    fixture.gadget->post_xfer_complete(0x80, 0, 0);
    fixture.poll();
    ASSERT_EQ(fixture.ops.addresses.size(), 1u);
    EXPECT_EQ(fixture.ops.addresses[0], 7u);
}

TEST(TestDcdGadget, ClearConfigurationClosesEndpoints) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto close_all_before = fixture.ops.close_all_calls;

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 0, 0, 0);

    EXPECT_GT(fixture.ops.close_all_calls, close_all_before);
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
}

TEST(TestDcdGadget, PerEndpointCloseUsesEpCloseInsteadOfCloseAll) {
    DcdFixture fixture(true, true, DcdCapabilities{.per_endpoint_close = true,
                                                   .address_before_status = true});
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    EXPECT_EQ(fixture.ops.close_all_calls, 0);

    fixture.send_setup(0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0, 0);

    // 只关闭并重建该接口，不碰 close_all
    EXPECT_TRUE(contains(fixture.ops.closed, 0x81));
    EXPECT_TRUE(contains(fixture.ops.closed, 0x02));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x83));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x04));
    EXPECT_EQ(fixture.ops.close_all_calls, 0);
}

TEST(TestDcdGadget, ControlOutDataStageReachesDeviceAndCompletesStatus) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    // vendor 类型、接口 recipient 的 OUT 控制请求，数据阶段 4 字节
    fixture.send_setup(0x41, 0x01, 0, 0, 4);
    ASSERT_NE(find_last_xfer(fixture.ops, 0x00, 4, static_cast<int>(XferKind::Data)),
              std::string::npos);

    fixture.complete_out({0x01, 0x02, 0x03, 0x04});

    PipeXfer xfer;
    ASSERT_TRUE(fixture.pipe->read(xfer, 200));
    EXPECT_EQ(xfer.ep, 0u);
    ASSERT_TRUE(xfer.setup_req.has_value());
    EXPECT_EQ(xfer.setup_req->request, 0x01);
    EXPECT_EQ(xfer.data, (std::vector<std::uint8_t>{0x01, 0x02, 0x03, 0x04}));

    fixture.poll();
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(TestDcdGadget, ControlOutTransferFailureStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.xfer_out_ok = false;

    fixture.send_setup(0x41, 0x01, 0, 0, 4);

    EXPECT_TRUE(contains_halt(fixture.ops, 0x00));
    EXPECT_TRUE(contains_halt(fixture.ops, 0x80));
}

TEST(TestDcdGadget, OutAndInDataPlane) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.complete_out({0x10, 0x20, 0x30, 0x40, 0x50});

    PipeXfer read_xfer;
    ASSERT_TRUE(fixture.pipe->read(read_xfer, 200));
    EXPECT_EQ(read_xfer.ep, 0x02);
    EXPECT_EQ(read_xfer.data, (std::vector<std::uint8_t>{0x10, 0x20, 0x30, 0x40, 0x50}));

    const std::vector<std::uint8_t> payload = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, payload);
    EXPECT_EQ(fixture.ops.xfers[index].length, payload.size());

    fixture.gadget->post_xfer_complete(0x81, static_cast<std::uint16_t>(payload.size()), 0);
    fixture.poll();
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 1u);
}

TEST(TestDcdGadget, InTransferMultipleOfPacketSizeSendsZlp) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload(64, 0x5A);
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();

    auto index = find_last_xfer(fixture.ops, 0x81, 64, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);

    fixture.gadget->post_xfer_complete(0x81, 64, 0);
    fixture.poll();
    index = find_last_xfer(fixture.ops, 0x81, 0, static_cast<int>(XferKind::Zlp));
    EXPECT_NE(index, std::string::npos);

    fixture.gadget->post_xfer_complete(0x81, 0, 0);
    fixture.poll();
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 2u);
}

TEST(TestDcdGadget, InStallSetsHaltAndClearFeatureResumes) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    ASSERT_EQ(count_xfers(fixture.ops, 0x81), 1u);

    fixture.gadget->post_xfer_complete(0x81, 0, -EPIPE);
    fixture.poll();
    ASSERT_FALSE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x81, true}));

    fixture.send_setup(0x02, static_cast<std::uint8_t>(StandardRequest::ClearFeature), 0, 0x81, 0);
    ASSERT_GE(fixture.ops.halts.size(), 2u);
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x81, false}));

    const std::vector<std::uint8_t> next = {4, 5, 6};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = next}, 200), next.size());
    fixture.poll();
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 2u);
}

TEST(TestDcdGadget, BusResetClosesEndpointsAndAllowsReconfigure) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto opened_before = fixture.ops.opened.size();
    const auto close_before = fixture.ops.close_all_calls;

    fixture.gadget->post_bus_reset(UsbSpeed::Full);
    fixture.poll();
    EXPECT_GT(fixture.ops.close_all_calls, close_before);

    fixture.configure();
    EXPECT_EQ(fixture.ops.opened.size(), opened_before + 2);
}

TEST(TestDcdGadget, UnplugClosesEndpoints) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto close_before = fixture.ops.close_all_calls;

    fixture.gadget->post_unplug();
    fixture.poll();

    EXPECT_GT(fixture.ops.close_all_calls, close_before);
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
    ops.gadget = &gadget;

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

    EXPECT_TRUE(ops.xfers.empty());
    gadget.stop();
}

TEST(TestDcdGadget, StartTwiceIsIdempotent) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    usbipdcpp::error_code ec;
    fixture.gadget->start(ec);
    EXPECT_FALSE(ec);
    EXPECT_TRUE(fixture.ops.init_called);
    EXPECT_EQ(fixture.ops.connect_calls, 1);
}

TEST(TestDcdGadget, SetInterfaceSwitchesAlternateSetting) {
    DcdFixture fixture(true, true);
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto close_before = fixture.ops.close_all_calls;

    fixture.send_setup(0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0, 0);

    EXPECT_GT(fixture.ops.close_all_calls, close_before);
    EXPECT_TRUE(contains(fixture.ops.opened, 0x83));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x04));
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(TestDcdGadget, RejectedSetConfigurationStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 2, 0, 0);

    EXPECT_TRUE(contains_halt(fixture.ops, 0x00));
    EXPECT_TRUE(contains_halt(fixture.ops, 0x80));
    EXPECT_TRUE(fixture.ops.opened.empty());
}

TEST(TestDcdGadget, UnsupportedOtherSpeedDescriptorStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x80, static_cast<std::uint8_t>(StandardRequest::GetDescriptor), 0x0700, 0, 9);

    EXPECT_TRUE(contains_halt(fixture.ops, 0x00));
    EXPECT_TRUE(contains_halt(fixture.ops, 0x80));
    EXPECT_EQ(count_xfers(fixture.ops, 0x80), 0u);
}

TEST(TestDcdGadget, SetFeatureHaltCancelsPendingInTransfer) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.send_setup(0x02, static_cast<std::uint8_t>(StandardRequest::SetFeature), 0, 0x81, 0);
    ASSERT_FALSE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x81, true}));

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 0u);

    fixture.send_setup(0x02, static_cast<std::uint8_t>(StandardRequest::ClearFeature), 0, 0x81, 0);
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 1u);
}

TEST(TestDcdGadget, ControlInDataReachesEp0) {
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

    const auto index = find_last_xfer(fixture.ops, 0x80, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, payload);

    fixture.gadget->post_xfer_complete(0x80, 4, 0);
    fixture.poll();
    EXPECT_NE(find_last_xfer(fixture.ops, 0x00, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
}

TEST(TestDcdGadget, SetupWhileControlBusyStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0xC1, 0x01, 0, 0, 4);
    PipeXfer xfer;
    ASSERT_TRUE(fixture.pipe->read(xfer, 200));

    fixture.send_setup(0x80, static_cast<std::uint8_t>(StandardRequest::GetDescriptor), 0x0100, 0, 18);
    EXPECT_TRUE(contains_halt(fixture.ops, 0x00));
    EXPECT_TRUE(contains_halt(fixture.ops, 0x80));

    const std::vector<std::uint8_t> payload = {1, 2, 3, 4};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0, .data = payload}, 200), payload.size());
    fixture.poll();
    EXPECT_EQ(count_xfers(fixture.ops, 0x80), 0u);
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
    fixture.ops.xfer_in_ok = false;

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();

    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, QueueOutFailureRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.xfer_out_ok = false;

    fixture.configure();

    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, UnknownEndpointCompletionIsIgnored) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto xfers = fixture.ops.xfers.size();

    fixture.gadget->post_xfer_complete(0x85, 0, 0);
    fixture.poll();

    EXPECT_FALSE(fixture.gadget->stop_requested());
    EXPECT_EQ(fixture.ops.xfers.size(), xfers);
}

TEST(TestDcdGadget, InHardwareErrorRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    ASSERT_EQ(count_xfers(fixture.ops, 0x81), 1u);

    fixture.gadget->post_xfer_complete(0x81, 0, -5);
    fixture.poll();

    EXPECT_TRUE(fixture.gadget->stop_requested());
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(TestDcdGadget, OutStallSetsHaltWithoutRearm) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto xfers = count_xfers(fixture.ops, 0x02);

    fixture.gadget->post_xfer_complete(0x02, 0, -EPIPE);
    fixture.poll();

    ASSERT_FALSE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x02, true}));
    EXPECT_EQ(count_xfers(fixture.ops, 0x02), xfers);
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
