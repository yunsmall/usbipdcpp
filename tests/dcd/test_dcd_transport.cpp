#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/device/devices/PipeHandler.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"
#include "usbipdcpp/utils/BuildConfig.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

std::shared_ptr<UsbDevice> make_pipe_device(bool with_handler = true, std::shared_ptr<PipeDevice> *out_pipe = nullptr,
                                            bool two_alts = false, std::uint16_t mps = 64) {
    std::vector<std::vector<UsbEndpoint>> alt_settings = {{
            UsbEndpoint{.address = 0x81, .attributes = 0x02, .max_packet_size = mps, .interval = 0},
            UsbEndpoint{.address = 0x02, .attributes = 0x02, .max_packet_size = mps, .interval = 0},
    }};
    if (two_alts) {
        alt_settings.push_back({
                UsbEndpoint{.address = 0x83, .attributes = 0x02, .max_packet_size = mps, .interval = 0},
                UsbEndpoint{.address = 0x04, .attributes = 0x02, .max_packet_size = mps, .interval = 0},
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
        auto pipe = std::make_shared<PipeDevice>();
        if (out_pipe) {
            *out_pipe = pipe;
        }
    }
    return device;
}

constexpr std::uint16_t iso_packet_size = 8;

/**
 * @brief 等时设备的测试 handler
 *
 * 记录收到的等时包与帧信息；IN 方向按 in_response 给出数据。
 */
class IsoTestHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    struct Packet {
        std::uint8_t address = 0;
        IsoFrameInfo frame;
        std::vector<std::uint8_t> payload;
    };

    IsoInResult on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                          const IsoFrameInfo &frame) override {
        std::lock_guard lock(mutex_);
        in_packets.push_back(Packet{address, frame, {}});
        const auto length = std::min<std::size_t>(in_response.size(), buffer.size());
        std::copy_n(in_response.begin(), length, buffer.begin());
        return {length, 0};
    }

    std::uint32_t on_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                             const IsoFrameInfo &frame) override {
        std::lock_guard lock(mutex_);
        out_packets.push_back(Packet{address, frame,
                                     std::vector<std::uint8_t>(data.begin(), data.end())});
        return 0;
    }

    std::vector<std::uint8_t> in_response;
    std::vector<Packet> in_packets;
    std::vector<Packet> out_packets;

private:
    mutable std::mutex mutex_;
};

std::shared_ptr<UsbDevice> make_iso_device(std::shared_ptr<IsoTestHandler> *out_handler) {
    std::vector<std::vector<UsbEndpoint>> alt_settings = {{
            UsbEndpoint{.address = 0x81,
                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                        .max_packet_size = iso_packet_size,
                        .interval = 1},
            UsbEndpoint{.address = 0x02,
                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                        .max_packet_size = iso_packet_size,
                        .interval = 1},
    }};
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = std::move(alt_settings),
            },
    };
    auto device = std::make_shared<UsbDevice>(UsbDevice{
            .path = "/test/dcd_iso",
            .busid = "1-2",
            .bus_num = 1,
            .dev_num = 2,
            .speed = static_cast<std::uint32_t>(UsbSpeed::Full),
            .vendor_id = 0x1234,
            .product_id = 0x5691,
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
    if (out_handler) {
        *out_handler = std::make_shared<IsoTestHandler>(device->interfaces[0]);
    }
    return device;
}

std::shared_ptr<UsbDevice> make_bulk_in_device(std::shared_ptr<IsoTestHandler> *out_handler) {
    std::vector<std::vector<UsbEndpoint>> alt_settings = {{
            UsbEndpoint{.address = 0x81,
                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                        .max_packet_size = 64,
                        .interval = 0},
    }};
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = std::move(alt_settings),
            },
    };
    auto device = std::make_shared<UsbDevice>(UsbDevice{
            .path = "/test/dcd_bulk_in",
            .busid = "1-3",
            .bus_num = 1,
            .dev_num = 3,
            .speed = static_cast<std::uint32_t>(UsbSpeed::Full),
            .vendor_id = 0x1234,
            .product_id = 0x5692,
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
    if (out_handler) {
        *out_handler = std::make_shared<IsoTestHandler>(device->interfaces[0]);
    }
    return device;
}

struct IsoDcdFixture {
    IsoDcdFixture() {
        device = make_iso_device(&handler);
        core = std::make_shared<DeviceHandler>(*device);
        core->bind_interface(0, handler);
        (void) core->setup_interface_handlers();
        backend = std::make_unique<dcd::DcdBackend>(*core, ops);
        ops.backend = backend.get();
        ec = backend->start();
    }

    ~IsoDcdFixture() {
        backend->stop();
    }

    void poll() {
        backend->poll();
    }

    void configure() {
        SetupPacket setup{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        const auto bytes = setup.to_bytes();
        backend->post_setup(bytes.data());
        poll();
    }

    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<IsoTestHandler> handler;
    std::shared_ptr<DeviceHandler> core;
    MockDcd ops;
    std::unique_ptr<dcd::DcdBackend> backend;
    usbipdcpp::error_code ec;
};

struct DcdFixture {
    explicit DcdFixture(bool with_handler = true, bool two_alts = false,
                        DcdCapabilities caps = {}, DcdOptions options = {}) {
        device = make_pipe_device(with_handler, &pipe, two_alts);
        core = std::make_shared<DeviceHandler>(*device);
        if (with_handler) {
            core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
            (void) core->setup_interface_handlers();
        }
        ops.caps = caps;
        backend = std::make_unique<dcd::DcdBackend>(*core, ops, options);
        ops.backend = backend.get();
        ec = backend->start();
    }

    ~DcdFixture() {
        backend->stop();
    }

    void poll() {
        backend->poll();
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
        backend->post_setup(bytes.data());
        poll();
    }

    void configure() {
        send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0, 0);
    }

    /**
     * @brief 完成最近一次 OUT 传输（EP0 数据阶段或数据端点）
     * @param payload 主机写出的数据
     */
    void complete_out(const std::vector<std::uint8_t> &payload) {
        ASSERT_TRUE(ops.deliver_out(payload));
        poll();
    }

    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<PipeDevice> pipe;
    std::shared_ptr<DeviceHandler> core;
    MockDcd ops;
    std::unique_ptr<dcd::DcdBackend> backend;
    usbipdcpp::error_code ec;
};

/**
 * @brief 验证 IN 数据由传输层缓冲直接承载的测试 handler
 */
class PayloadStorageProbeHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    InResult on_in(std::uint8_t, std::span<std::uint8_t> buffer) override {
        ++in_submissions;
        last_in_buffer_size = buffer.size();
        if (defer_in && !ready_) {
            return InResult::no_data();
        }
        ready_ = false;
        const auto length = std::min<std::size_t>(in_pattern.size(), buffer.size());
        std::copy_n(in_pattern.begin(), length, buffer.begin());
        if (length == 0) {
            return InResult::zero_length();
        }
        return InResult::data(length);
    }

    void on_out(std::uint8_t, std::span<const std::uint8_t> data) override {
        out_data.assign(data.begin(), data.end());
    }

    /**
     * @brief 完成被 defer_in 拦住的那笔 IN
     */
    void finish_deferred() {
        ready_ = true;
        notify_in_ready(0x81);
    }

    std::vector<std::uint8_t> in_pattern = {0xDE, 0xAD, 0xBE, 0xEF};
    std::vector<std::uint8_t> out_data;
    bool defer_in = false;
    std::uint64_t in_submissions = 0;
    /// 最近一次 on_in 收到的缓冲大小（DCD 的请求长度提示就体现在这里）
    std::size_t last_in_buffer_size = 0;

private:
    bool ready_ = false;
};

std::shared_ptr<UsbDevice> make_payload_probe_device(std::shared_ptr<PayloadStorageProbeHandler> *out_handler,
                                                     std::uint8_t attributes = 0x02) {
    std::vector<std::vector<UsbEndpoint>> alt_settings = {{
            UsbEndpoint{.address = 0x81, .attributes = attributes, .max_packet_size = 64, .interval = 0},
            UsbEndpoint{.address = 0x02, .attributes = attributes, .max_packet_size = 64, .interval = 0},
    }};
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0x00,
                    .interface_protocol = 0x00,
                    .endpoints = std::move(alt_settings),
            },
    };
    auto device = std::make_shared<UsbDevice>(UsbDevice{
            .path = "/test/dcd_payload_probe",
            .busid = "1-4",
            .bus_num = 1,
            .dev_num = 4,
            .speed = static_cast<std::uint32_t>(UsbSpeed::Full),
            .vendor_id = 0x1234,
            .product_id = 0x5693,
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
    if (out_handler) {
        *out_handler = std::make_shared<PayloadStorageProbeHandler>(device->interfaces[0]);
    }
    return device;
}

struct PayloadProbeFixture {
    explicit PayloadProbeFixture(std::uint8_t attributes = 0x02) {
        device = make_payload_probe_device(&handler, attributes);
        core = std::make_shared<DeviceHandler>(*device);
        core->bind_interface(0, handler);
        (void) core->setup_interface_handlers();
        backend = std::make_unique<dcd::DcdBackend>(*core, ops);
        ops.backend = backend.get();
        ec = backend->start();
    }

    ~PayloadProbeFixture() {
        backend->stop();
    }

    void poll() {
        backend->poll();
    }

    void configure() {
        SetupPacket setup{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        const auto bytes = setup.to_bytes();
        backend->post_setup(bytes.data());
        poll();
    }

    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<PayloadStorageProbeHandler> handler;
    std::shared_ptr<DeviceHandler> core;
    MockDcd ops;
    std::unique_ptr<dcd::DcdBackend> backend;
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

/**
 * @brief OUT 端点接收开关：验证 can_receive 对请求挂载的门控
 */
class GateOutInterface final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    bool can_receive(std::uint8_t, std::size_t) const override {
        return open_.load(std::memory_order_acquire);
    }

    void on_out(std::uint8_t, std::span<const std::uint8_t> data) override {
        received.assign(data.begin(), data.end());
    }

    void open_gate() {
        open_.store(true, std::memory_order_release);
        notify_out_ready(0x02);
    }

    void close_gate() {
        open_.store(false, std::memory_order_release);
    }

    std::vector<std::uint8_t> received;

private:
    std::atomic<bool> open_{true};
};

std::shared_ptr<UsbDevice> make_gate_out_device(std::shared_ptr<GateOutInterface> *out_handler) {
    std::vector<UsbInterface> interfaces = {
            UsbInterface{.interface_class = 0xFF,
                         .interface_subclass = 0x00,
                         .interface_protocol = 0x00,
                         .endpoints = {{UsbEndpoint{.address = 0x02,
                                                    .attributes = 0x02,
                                                    .max_packet_size = 64,
                                                    .interval = 0}}}}};
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, std::move(interfaces), 1, 1, 0, {}, UsbSpeed::Full);
    device->assign_interface_numbers();
    if (out_handler) {
        *out_handler = std::make_shared<GateOutInterface>(device->interfaces[0]);
    }
    return device;
}

/**
 * @brief 单接口、alt1 才有一个等时 OUT 端点的设备
 */
std::shared_ptr<UsbDevice> make_iso_hint_device(std::shared_ptr<IsoTestHandler> *out_handler) {
    std::vector<UsbInterface> interfaces = {
            UsbInterface{.interface_class = 0xFF,
                         .interface_subclass = 0x00,
                         .interface_protocol = 0x00,
                         .endpoints = {{},
                                       {UsbEndpoint{.address = 0x02,
                                                    .attributes = 0x01, // Isochronous
                                                    .max_packet_size = 64,
                                                    .interval = 1}}}}};
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, std::move(interfaces), 1, 1, 0, {}, UsbSpeed::Full);
    device->assign_interface_numbers();
    if (out_handler) {
        *out_handler = std::make_shared<IsoTestHandler>(device->interfaces[0]);
    }
    return device;
}

std::uint16_t last_out_request_length(const MockDcd &ops) {
    const auto index = find_last_xfer(ops, 0x02, -1, static_cast<int>(XferKind::Data));
    return index == std::string::npos ? 0 : ops.xfers[index].length;
}

/**
 * @brief 延迟应答的 IN 控制请求 handler
 *
 * 用于验证 CdcBackend 在控制阶段忙时对第二个 setup 回 STALL。
 */
class DeferredControlInterface final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t> in_buffer) override {
        if (setup.request != 0x44) {
            return ControlResult::stall();
        }
        if (!ready_) {
            return ControlResult::deferred();
        }
        ready_ = false;
        if (in_buffer.empty()) {
            return ControlResult::stall();
        }
        in_buffer[0] = 0x7E;
        return ControlResult::data_in(1);
    }

    void provide() {
        ready_ = true;
        notify_control_ready();
    }

private:
    bool ready_ = false;
};

struct DeferredControlFixture {
    DeferredControlFixture() {
        std::vector<UsbInterface> interfaces = {
                UsbInterface{.interface_class = 0xFF,
                             .interface_subclass = 0,
                             .interface_protocol = 0,
                             .interface_number = 0,
                             .endpoints = {{
                                     UsbEndpoint{.address = 0x81,
                                                 .attributes = static_cast<std::uint8_t>(
                                                         EndpointAttributes::Bulk),
                                                 .max_packet_size = 64,
                                                 .interval = 0},
                             }}}};
        device = std::make_shared<UsbDevice>(
                *UsbDevice::make("1-1", 0x1234, 0x5678, std::move(interfaces)));
        handler = std::make_shared<DeferredControlInterface>(device->interfaces[0]);
        core = std::make_shared<DeviceHandler>(*device);
        core->bind_interface(0, handler);
        (void) core->setup_interface_handlers();
        backend = std::make_unique<dcd::DcdBackend>(*core, ops);
        ops.backend = backend.get();
        ec = backend->start();
    }

    ~DeferredControlFixture() {
        backend->stop();
    }

    void poll() {
        backend->poll();
    }

    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<DeferredControlInterface> handler;
    std::shared_ptr<DeviceHandler> core;
    MockDcd ops;
    std::unique_ptr<dcd::DcdBackend> backend;
    usbipdcpp::error_code ec;
};

void send_standard_setup(dcd::DcdBackend &backend, std::uint8_t request_type, std::uint8_t request,
                         std::uint16_t value, std::uint16_t index, std::uint16_t length = 0) {
    SetupPacket setup{
            .request_type = request_type,
            .request = request,
            .value = value,
            .index = index,
            .length = length,
    };
    const auto bytes = setup.to_bytes();
    backend.post_setup(bytes.data());
    backend.poll();
}

} // namespace

TEST(DcdTransport, StartAndStopLifecycle) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    EXPECT_TRUE(fixture.backend->is_started());
    EXPECT_TRUE(fixture.ops.init_called);
    EXPECT_EQ(fixture.ops.init_speed, UsbSpeed::Full);
    EXPECT_TRUE(fixture.ops.connected);
    EXPECT_EQ(fixture.ops.connect_calls, 1);

    fixture.backend->stop();
    EXPECT_FALSE(fixture.backend->is_started());
    EXPECT_FALSE(fixture.ops.connected);
    EXPECT_EQ(fixture.ops.deinit_calls, 1);

    fixture.backend->stop();
    EXPECT_EQ(fixture.ops.deinit_calls, 1);
    EXPECT_EQ(fixture.ops.connect_calls, 2);
}

TEST(DcdTransport, DestructorStopsStartedBackend) {
    auto device = make_pipe_device(false);
    auto core = std::make_shared<DeviceHandler>(*device);
    auto pipe = std::make_shared<PipeDevice>();
    ASSERT_TRUE(core->bind_interface(0, pipe->add_interface(device->interfaces[0])));
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    {
        dcd::DcdBackend backend(*core, ops);
        ops.backend = &backend;
        usbipdcpp::error_code ec = backend.start();
        ASSERT_FALSE(ec);
        ASSERT_TRUE(backend.is_started());
    }
    EXPECT_EQ(ops.deinit_calls, 1);
    EXPECT_FALSE(ops.connected);
}

TEST(DcdTransport, StartWithoutHandlerFails) {
    auto device = make_pipe_device(false);
    auto core = std::make_shared<DeviceHandler>(*device);
    MockDcd ops;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    EXPECT_TRUE(ec);
    EXPECT_FALSE(backend.is_started());
    EXPECT_FALSE(ops.init_called);
    EXPECT_EQ(ops.connect_calls, 0);
}

TEST(DcdTransport, InitFailureFailsStart) {
    auto device = make_pipe_device(false);
    auto core = std::make_shared<DeviceHandler>(*device);
    auto pipe = std::make_shared<PipeDevice>();
    core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    ops.init_ok = false;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    EXPECT_TRUE(ec);
    EXPECT_FALSE(backend.is_started());
    EXPECT_TRUE(ops.init_called);
    EXPECT_EQ(ops.connect_calls, 0);
}

TEST(DcdTransport, GetDeviceDescriptorIsWrittenToEp0) {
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
    fixture.backend->post_xfer_complete(0x80, 18, 0);
    fixture.poll();
    EXPECT_NE(find_last_xfer(fixture.ops, 0x00, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(DcdTransport, SetConfigurationOpensEndpointsAndCompletesStatus) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.configure();

    EXPECT_TRUE(contains(fixture.ops.opened, 0x81));
    EXPECT_TRUE(contains(fixture.ops.opened, 0x02));
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
    const auto out_index = find_last_xfer(fixture.ops, 0x02, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(out_index, std::string::npos);
    // 默认 max_out_request_length=0：每个 OUT 端点只挂一个 max_packet_size
    EXPECT_EQ(fixture.ops.xfers[out_index].length, 64u);
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 0u);
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(DcdTransport, OutRequestUsesConfiguredLength) {
    if (config::dcd_endpoint_bytes != 0) {
        GTEST_SKIP() << "预算模式改写长度，本用例只验证非预算行为";
    }
    //  OUT 请求长度由端点缓冲/后端配置决定，不再有逐笔长度提示
    auto run = [](std::uint32_t configured, std::uint16_t expected, DcdOptions options = {}) {
        options.max_out_request_length = configured;
        auto device = make_pipe_device(false);
        auto pipe = std::make_shared<PipeDevice>();
        auto core = std::make_shared<DeviceHandler>(*device);
        core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
        ASSERT_FALSE(core->setup_interface_handlers());
        MockDcd ops;
        dcd::DcdBackend backend(*core, ops, options);
        ops.backend = &backend;
        usbipdcpp::error_code ec = backend.start();
        ASSERT_FALSE(ec);

        send_standard_setup(backend, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                            1, 0);
        EXPECT_EQ(last_out_request_length(ops), expected);
        backend.stop();
    };

    run(0, 64);       // 未配置：一包
    run(128, 128);    // 按配置长度
    run(256, 256);
}

TEST(DcdTransport, OutCanReceiveGatesRequest) {
    // can_receive=false 时不挂 OUT 请求；端点重新可接收后由 notify_out_ready 唤起
    std::shared_ptr<GateOutInterface> handler;
    auto device = make_gate_out_device(&handler);
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, handler);
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    dcd::DcdBackend backend(*core, ops, DcdOptions{.max_out_request_length = 64});
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);
    send_standard_setup(backend, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);

    ASSERT_EQ(last_out_request_length(ops), 64u);
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x11)));
    backend.poll();
    // 完成一笔后立即重挂；handler 仍可接收
    ASSERT_EQ(last_out_request_length(ops), 64u);

    // 关闭接收门：主机已经发来的这一笔仍会交付，但完成后不再挂新请求
    handler->close_gate();
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x22)));
    backend.poll();
    ASSERT_EQ(count_xfers(ops, 0x02), 2u);
    EXPECT_EQ(handler->received, std::vector<std::uint8_t>(64, 0x22));

    // 重新打开：由 notify_out_ready 唤起挂请求
    handler->open_gate();
    backend.poll();
    EXPECT_EQ(last_out_request_length(ops), 64u);

    backend.stop();
}

TEST(DcdTransport, SetAddressBeforeStatusByDefault) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetAddress), 0x87, 0, 0);

    ASSERT_EQ(fixture.ops.addresses.size(), 1u);
    EXPECT_EQ(fixture.ops.addresses[0], 7u); // 只保留 7 位地址
    // 默认 address_before_status=true：先改地址，再发状态
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
}

TEST(DcdTransport, SetAddressAfterStatusWhenCapabilitySaysSo) {
    DcdFixture fixture(true, false, DcdCapabilities{.per_endpoint_close = false,
                                                    .address_before_status = false});
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetAddress), 7, 0, 0);

    // 先发状态，地址还没应用
    EXPECT_TRUE(fixture.ops.addresses.empty());
    ASSERT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);

    // 状态阶段完成后才应用地址
    fixture.backend->post_xfer_complete(0x80, 0, 0);
    fixture.poll();
    ASSERT_EQ(fixture.ops.addresses.size(), 1u);
    EXPECT_EQ(fixture.ops.addresses[0], 7u);
}

TEST(DcdTransport, ClearConfigurationClosesEndpoints) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto close_all_before = fixture.ops.close_all_calls;

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 0, 0, 0);

    EXPECT_GT(fixture.ops.close_all_calls, close_all_before);
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
}

TEST(DcdTransport, PerEndpointCloseUsesEpCloseInsteadOfCloseAll) {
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

TEST(DcdTransport, ControlOutDataStageReachesDeviceAndCompletesStatus) {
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
    ASSERT_TRUE(xfer.setup.has_value());
    EXPECT_EQ(xfer.setup->request, 0x01);
    EXPECT_EQ(xfer.data, (std::vector<std::uint8_t>{0x01, 0x02, 0x03, 0x04}));

    fixture.poll();
    EXPECT_NE(find_last_xfer(fixture.ops, 0x80, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(DcdTransport, ControlOutTransferFailureStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.xfer_out_ok = false;

    fixture.send_setup(0x41, 0x01, 0, 0, 4);

    EXPECT_TRUE(contains_halt(fixture.ops, 0x00));
    EXPECT_TRUE(contains_halt(fixture.ops, 0x80));
}

TEST(DcdTransport, OutAndInDataPlane) {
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

    fixture.backend->post_xfer_complete(0x81, static_cast<std::uint16_t>(payload.size()), 0);
    fixture.poll();
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 1u);
}

/**
 * @brief 只回一包整包数据并要求补 ZLP 的测试 handler
 */
class ZeroPacketProbeHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    InResult on_in(std::uint8_t, std::span<std::uint8_t> buffer) override {
        if (sent_) {
            return InResult::no_data();
        }
        sent_ = true;
        const auto length = std::min<std::size_t>(buffer.size(), 64);
        std::fill_n(buffer.begin(), length, std::uint8_t{0x5A});
        return InResult::data(length, true);
    }

private:
    bool sent_ = false;
};

TEST(DcdTransport, InTransferMultipleOfPacketSizeSendsZlp) {
    auto device = make_pipe_device(false);
    auto handler = std::make_shared<ZeroPacketProbeHandler>(device->interfaces[0]);
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, handler);
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);
    send_standard_setup(backend, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);

    auto index = find_last_xfer(ops, 0x81, 64, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);

    backend.post_xfer_complete(0x81, 64, 0);
    backend.poll();
    index = find_last_xfer(ops, 0x81, 0, static_cast<int>(XferKind::Zlp));
    ASSERT_NE(index, std::string::npos);

    backend.post_xfer_complete(0x81, 0, 0);
    backend.poll();
    EXPECT_EQ(count_xfers(ops, 0x81), 2u);
    backend.stop();
}

TEST(DcdTransport, InStallSetsHaltAndClearFeatureResumes) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    ASSERT_EQ(count_xfers(fixture.ops, 0x81), 1u);

    fixture.backend->post_xfer_complete(0x81, 0, -EPIPE);
    fixture.poll();
    // 硬件已用 EPIPE 完成，后端只需记住端点被 halt，不能重新挂请求
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 1u);

    fixture.send_setup(0x02, static_cast<std::uint8_t>(StandardRequest::ClearFeature), 0, 0x81, 0);
    ASSERT_GE(fixture.ops.halts.size(), 1u);
    EXPECT_EQ(fixture.ops.halts.back(), (std::pair<std::uint8_t, bool>{0x81, false}));

    const std::vector<std::uint8_t> next = {4, 5, 6};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = next}, 200), next.size());
    fixture.poll();
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 2u);
}

TEST(DcdTransport, BusResetClosesEndpointsAndAllowsReconfigure) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto opened_before = fixture.ops.opened.size();
    const auto close_before = fixture.ops.close_all_calls;

    fixture.backend->post_bus_reset(UsbSpeed::Full);
    fixture.poll();
    EXPECT_GT(fixture.ops.close_all_calls, close_before);

    fixture.configure();
    EXPECT_EQ(fixture.ops.opened.size(), opened_before + 2);
}

TEST(DcdTransport, UnplugClosesEndpointsAndRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto close_before = fixture.ops.close_all_calls;

    fixture.backend->post_unplug();
    fixture.poll();

    EXPECT_GT(fixture.ops.close_all_calls, close_before);
    // 主机断开后设备不会自行重连，集成方应停止 USB 任务等待下次连接
    EXPECT_TRUE(fixture.backend->stop_requested());
}

TEST(DcdTransport, EventQueueOverflowRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    for (int i = 0; i < 40; ++i) {
        fixture.backend->post_suspend();
    }
    fixture.poll();

    EXPECT_TRUE(fixture.backend->overflowed());
    EXPECT_TRUE(fixture.backend->stop_requested());
}

TEST(DcdTransport, CustomEventQueueCapacityIsHonored) {
    DcdFixture fixture(true, false, {}, DcdOptions{.event_queue_capacity = 4});
    ASSERT_FALSE(fixture.ec);

    // 容量 4、留一个空位：第 4 个事件必然溢出
    for (int i = 0; i < 4; ++i) {
        fixture.backend->post_suspend();
    }
    EXPECT_TRUE(fixture.backend->overflowed());

    fixture.poll();
    EXPECT_TRUE(fixture.backend->stop_requested());
}

TEST(DcdTransport, IsrNotifyRunsEvenWhenQueueOverflows) {
    std::atomic<int> notified{0};
    DcdOptions options{};
    options.event_queue_capacity = 2;
    options.notify_from_isr = [](void *context) noexcept {
        static_cast<std::atomic<int> *>(context)->fetch_add(1, std::memory_order_relaxed);
    };
    options.notify_context = &notified;

    DcdFixture fixture(true, false, {}, options);
    ASSERT_FALSE(fixture.ec);
    EXPECT_EQ(notified.load(std::memory_order_relaxed), 0);

    // 容量 2、留一个空位：第 2 个事件起溢出，但每次 post 都要唤醒任务，
    // 否则任务睡着时看不到 overflow 导致的停止请求
    for (int i = 0; i < 3; ++i) {
        fixture.backend->post_suspend();
    }
    EXPECT_EQ(notified.load(std::memory_order_relaxed), 3);
    EXPECT_TRUE(fixture.backend->overflowed());

    fixture.poll();
    EXPECT_TRUE(fixture.backend->stop_requested());
}

TEST(DcdTransport, PollReportsProgressAndPendingWork) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    EXPECT_FALSE(fixture.backend->has_pending_work());

    fixture.backend->post_suspend();
    EXPECT_TRUE(fixture.backend->has_pending_work());
    EXPECT_TRUE(fixture.backend->poll());
    EXPECT_FALSE(fixture.backend->has_pending_work());
    EXPECT_FALSE(fixture.backend->poll());
}

TEST(DcdTransport, TaskNotifyRunsOnEndpointReady) {
    std::atomic<int> notified{0};
    DcdOptions options{};
    options.notify_task = [](void *context) noexcept {
        static_cast<std::atomic<int> *>(context)->fetch_add(1, std::memory_order_relaxed);
    };
    options.notify_context = &notified;

    DcdFixture fixture(true, false, {}, options);
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    // 设备类往 IN 端点写数据会 notify_in_ready，后端据此唤醒 USB 任务
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = {1, 2, 3}}, 200), 3u);
    EXPECT_GT(notified.load(std::memory_order_relaxed), 0);
}

TEST(DcdTransport, EventsPostedBeforeStartAreIgnored) {
    auto device = make_pipe_device(false);
    auto core = std::make_shared<DeviceHandler>(*device);
    auto pipe = std::make_shared<PipeDevice>();
    core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;

    SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = 0x0100,
            .index = 0,
            .length = 18,
    };
    const auto bytes = setup.to_bytes();
    backend.post_setup(bytes.data());

    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);
    backend.poll();

    EXPECT_TRUE(ops.xfers.empty());
    backend.stop();
}

TEST(DcdTransport, StartTwiceIsIdempotent) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    auto ec = fixture.backend->start();
    EXPECT_FALSE(ec);
    EXPECT_TRUE(fixture.ops.init_called);
    EXPECT_EQ(fixture.ops.connect_calls, 1);
}

TEST(DcdTransport, SetInterfaceSwitchesAlternateSetting) {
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

TEST(DcdTransport, RejectedSetConfigurationStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 2, 0, 0);

    EXPECT_TRUE(contains_halt(fixture.ops, 0x00));
    EXPECT_TRUE(contains_halt(fixture.ops, 0x80));
    EXPECT_TRUE(fixture.ops.opened.empty());
}

TEST(DcdTransport, UnsupportedOtherSpeedDescriptorStalls) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);

    fixture.send_setup(0x80, static_cast<std::uint8_t>(StandardRequest::GetDescriptor), 0x0700, 0, 9);

    EXPECT_TRUE(contains_halt(fixture.ops, 0x00));
    EXPECT_TRUE(contains_halt(fixture.ops, 0x80));
    EXPECT_EQ(count_xfers(fixture.ops, 0x80), 0u);
}

TEST(DcdTransport, SetFeatureHaltCancelsPendingInTransfer) {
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

TEST(DcdTransport, ControlInDataReachesEp0) {
    DeferredControlFixture fixture;
    ASSERT_FALSE(fixture.ec);

    SetupPacket setup{
            .request_type = 0xC1,
            .request = 0x44,
            .value = 0,
            .index = 0,
            .length = 4,
    };
    const auto bytes = setup.to_bytes();
    fixture.backend->post_setup(bytes.data());
    fixture.poll();
    EXPECT_TRUE(fixture.ops.xfers.empty());

    fixture.handler->provide();
    fixture.poll();
    const auto index = find_last_xfer(fixture.ops, 0x80, 1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, (std::vector<std::uint8_t>{0x7E}));

    fixture.backend->post_xfer_complete(0x80, 1, 0);
    fixture.poll();
    EXPECT_NE(find_last_xfer(fixture.ops, 0x00, 0, static_cast<int>(XferKind::Status)),
              std::string::npos);
}

TEST(DcdTransport, NewSetupAbortsDeferredControl) {
    DeferredControlFixture fixture;
    ASSERT_FALSE(fixture.ec);

    SetupPacket setup{
            .request_type = 0xC1,
            .request = 0x44,
            .value = 0,
            .index = 0,
            .length = 4,
    };
    const auto bytes = setup.to_bytes();
    fixture.backend->post_setup(bytes.data());
    fixture.poll();
    EXPECT_TRUE(fixture.ops.xfers.empty());

    // USB 2.0 §8.5.3.4：控制传输未完成时主机发来新的 SETUP，之前那笔控制
    // 传输被中止，设备处理新的请求
    fixture.backend->post_setup(SetupPacket{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = 0x0100,
            .index = 0,
            .length = 18,
    }.to_bytes().data());
    fixture.poll();
    ASSERT_EQ(fixture.ops.xfers.size(), 1u);
    EXPECT_EQ(fixture.ops.xfers[0].address, 0x80);
    EXPECT_EQ(fixture.ops.xfers[0].length, 18u);

    fixture.handler->provide();
    fixture.poll();
    // 被中止的延迟控制不能再冒出一笔数据
    EXPECT_EQ(count_xfers(fixture.ops, 0x80, 1), 0u);
}

TEST(DcdTransport, EpOpenFailureRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.open_ok = false;

    fixture.configure();

    EXPECT_TRUE(fixture.backend->stop_requested());
}

TEST(DcdTransport, QueueInFailureRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    fixture.ops.xfer_in_ok = false;

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();

    EXPECT_TRUE(fixture.backend->stop_requested());
}

TEST(DcdTransport, QueueOutFailureRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.ops.xfer_out_ok = false;

    fixture.configure();

    EXPECT_TRUE(fixture.backend->stop_requested());
}

TEST(DcdTransport, UnknownEndpointCompletionIsIgnored) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto xfers = fixture.ops.xfers.size();

    fixture.backend->post_xfer_complete(0x85, 0, 0);
    fixture.poll();

    EXPECT_FALSE(fixture.backend->stop_requested());
    EXPECT_EQ(fixture.ops.xfers.size(), xfers);
}

TEST(DcdTransport, InHardwareErrorRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {1, 2, 3};
    ASSERT_EQ(fixture.pipe->write(PipeXfer{.ep = 0x81, .data = payload}, 200), payload.size());
    fixture.poll();
    ASSERT_EQ(count_xfers(fixture.ops, 0x81), 1u);

    fixture.backend->post_xfer_complete(0x81, 0, -5);
    fixture.poll();

    EXPECT_TRUE(fixture.backend->stop_requested());
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(DcdTransport, OutStallSetsHaltWithoutRearm) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    const auto xfers = count_xfers(fixture.ops, 0x02);

    fixture.backend->post_xfer_complete(0x02, 0, -EPIPE);
    fixture.poll();

    // 硬件已经用 EPIPE 完成这一笔，后端不再重挂；由主机 CLEAR_FEATURE 恢复
    EXPECT_EQ(count_xfers(fixture.ops, 0x02), xfers);
    EXPECT_FALSE(fixture.backend->stop_requested());
}

TEST(DcdTransport, OutHardwareErrorRequestsStop) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    fixture.backend->post_xfer_complete(0x02, 0, -5);
    fixture.poll();

    EXPECT_TRUE(fixture.backend->stop_requested());
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(DcdTransport, IsoInSubmitsOnePacketPerFrame) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_response = {1, 2, 3, 4};

    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81);
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].length, 4);
    EXPECT_EQ(fixture.ops.xfers[index].kind, XferKind::Data);
    EXPECT_EQ(fixture.ops.xfers[index].data, (std::vector<std::uint8_t>{1, 2, 3, 4}));
    ASSERT_EQ(fixture.handler->in_packets.size(), 1u);
    EXPECT_EQ(fixture.handler->in_packets[0].frame.packet_index, 0u);
    EXPECT_EQ(fixture.handler->in_packets[0].frame.packets_in_frame, 1u);
    EXPECT_EQ(fixture.handler->in_packets[0].frame.length, iso_packet_size);

    // 模型回了 4 字节，硬件只发这 4 字节，不能补齐也不能补 ZLP
    EXPECT_EQ(count_xfers(fixture.ops, 0x81, 0), 0u);
    EXPECT_TRUE(fixture.ops.halts.empty());
    EXPECT_FALSE(fixture.backend->stop_requested());
}

TEST(DcdTransport, IsoInFullPacketDoesNotAppendZlp) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_response = {1, 2, 3, 4, 5, 6, 7, 8};

    fixture.configure();

    EXPECT_EQ(count_xfers(fixture.ops, 0x81, iso_packet_size), 1u);
    EXPECT_EQ(count_xfers(fixture.ops, 0x81, 0), 0u);

    // 这一帧完成后继续排下一帧；满包也不触发补零
    fixture.backend->post_xfer_complete(0x81, iso_packet_size, 0);
    fixture.poll();

    EXPECT_EQ(count_xfers(fixture.ops, 0x81, 0), 0u);
    EXPECT_GE(fixture.handler->in_packets.size(), 2u);
}

TEST(DcdTransport, IsoOutSubmitsShortFrameWithDescriptor) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    ASSERT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), 1u);

    ASSERT_TRUE(fixture.ops.deliver_out({1, 2, 3}));
    fixture.poll();

    ASSERT_EQ(fixture.handler->out_packets.size(), 1u);
    const auto &packet = fixture.handler->out_packets[0];
    EXPECT_EQ(packet.frame.packet_index, 0u);
    EXPECT_EQ(packet.frame.packets_in_frame, 1u);
    EXPECT_EQ(packet.frame.length, iso_packet_size);
    EXPECT_EQ(packet.payload, (std::vector<std::uint8_t>{1, 2, 3}));

    // 模型收下这一帧后立刻再挂一帧
    EXPECT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), 2u);
    EXPECT_FALSE(fixture.backend->stop_requested());
}

TEST(DcdTransport, IsoOutEmptyPacketIsValidFrame) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    ASSERT_TRUE(fixture.ops.deliver_out({}));
    fixture.poll();

    ASSERT_EQ(fixture.handler->out_packets.size(), 1u);
    EXPECT_TRUE(fixture.handler->out_packets[0].payload.empty());
    EXPECT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), 2u);
}

TEST(DcdTransport, IsoHardwareErrorDropsFrameAndContinues) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto in_before = fixture.handler->in_packets.size();
    const auto out_before = count_xfers(fixture.ops, 0x02, iso_packet_size);

    fixture.backend->post_xfer_complete(0x81, 0, static_cast<std::int32_t>(UrbStatusType::StatusEEOVERFLOW));
    fixture.backend->post_xfer_complete(0x02, 0, static_cast<std::int32_t>(UrbStatusType::StatusEEOVERFLOW));
    fixture.poll();

    // 等时丢一帧不能升级成结束会话或 STALL 端点
    EXPECT_FALSE(fixture.backend->stop_requested());
    EXPECT_TRUE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.handler->in_packets.size(), in_before + 1);
    EXPECT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), out_before + 1);
}

TEST(DcdTransport, IsoInEmptyFrameIsSentAsZeroLengthData) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_response.clear();

    fixture.configure();

    // 等时 IN 的 0 字节是合法的一帧，用 Data + 长度 0 表达，不能当成 ZLP
    const auto index = find_last_xfer(fixture.ops, 0x81, 0, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_TRUE(fixture.ops.xfers[index].data.empty());
    for (const auto &xfer: fixture.ops.xfers) {
        if (xfer.address == 0x81) {
            EXPECT_NE(xfer.kind, XferKind::Zlp);
        }
    }
    EXPECT_FALSE(fixture.backend->stop_requested());
}

TEST(DcdTransport, IsoOutUsesEndpointPacketSize) {
    // 等时端点固定一帧一包，后端配置的 OUT 请求长度不参与等时请求
    std::shared_ptr<IsoTestHandler> handler;
    auto device = make_iso_hint_device(&handler);
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, handler);
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    dcd::DcdBackend backend(*core, ops, DcdOptions{.max_out_request_length = 192});
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);
    send_standard_setup(backend, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);
    // 切到 alt1 才打开 ISO OUT 端点
    send_standard_setup(backend, 0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0);

    ASSERT_EQ(last_out_request_length(ops), 64u);
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x33)));
    backend.poll();
    EXPECT_EQ(last_out_request_length(ops), 64u);

    backend.stop();
}

TEST(DcdTransport, IsoEndpointOpenFailureStopsSession) {
    auto device = make_iso_device(nullptr);
    auto handler = std::make_shared<IsoTestHandler>(device->interfaces[0]);
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, handler);
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    ops.open_ok = false;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);

    SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    const auto bytes = setup.to_bytes();
    backend.post_setup(bytes.data());
    backend.poll();

    EXPECT_TRUE(backend.stop_requested());
    EXPECT_TRUE(contains(ops.opened, 0x81) || contains(ops.opened, 0x02));
}

// ==================== 预算模式（USBIPDCPP_DCD_ENDPOINT_BYTES / DCD_CONTROL_BYTES） ====================

namespace {

/**
 * @brief 发送 SET_CONFIGURATION(1) 并 poll 一次
 * @param backend DCD 后端
 */
void send_set_configuration(dcd::DcdBackend &backend) {
    SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    const auto bytes = setup.to_bytes();
    backend.post_setup(bytes.data());
    backend.poll();
}

bool ep0_halted(const MockDcd &ops) {
    return std::any_of(ops.halts.begin(), ops.halts.end(), [](const auto &entry) {
        return entry.first == 0x00 && entry.second;
    });
}

} // namespace

TEST(DcdTransport, DcdBufferBudgetClampsInRequestLength) {
    if (config::dcd_endpoint_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_ENDPOINT_BYTES > 0）";
    }
    auto device = make_bulk_in_device(nullptr);
    // bulk IN 端点要有数据，后端才会真正下发 xfer；否则 read_in 回 NoData
    auto shared_handler = std::make_shared<PayloadStorageProbeHandler>(device->interfaces[0]);
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, shared_handler);
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    DcdOptions options{};
    options.in_request_length = static_cast<std::uint32_t>(config::dcd_endpoint_bytes + 64);
    dcd::DcdBackend backend(*core, ops, options);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);

    send_set_configuration(backend);
    // 预算是硬上限：IN 请求长度夹到预算，不是配置错误
    EXPECT_FALSE(backend.stop_requested());
    // ep_xfer 的 length 是实际数据长度；预算夹紧体现在 handler 收到的缓冲上
    const auto index = find_last_xfer(ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(shared_handler->last_in_buffer_size, config::dcd_endpoint_bytes);
    backend.stop();
}

TEST(DcdTransport, DcdBufferBudgetRejectsPacketLargerThanBudget) {
    if (config::dcd_endpoint_bytes == 0 || config::dcd_endpoint_bytes >= 0xFFC0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_ENDPOINT_BYTES > 0 且远小于 16 位）";
    }
    // 单包 MPS 本身就超过预算：连一包都装不下，属于配置错误
    auto device = make_pipe_device(true, nullptr, false,
                                   static_cast<std::uint16_t>(config::dcd_endpoint_bytes + 64));
    auto pipe = std::make_shared<PipeDevice>();
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);

    send_set_configuration(backend);
    EXPECT_TRUE(backend.stop_requested());
}

TEST(DcdTransport, DcdBufferBudgetAcceptsMatchingConfiguration) {
    if (config::dcd_endpoint_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_ENDPOINT_BYTES > 0）";
    }
    auto device = make_pipe_device(false);
    auto pipe = std::make_shared<PipeDevice>();
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    DcdOptions options{};
    options.in_request_length = static_cast<std::uint32_t>(config::dcd_endpoint_bytes);
    options.max_out_request_length = static_cast<std::uint32_t>(config::dcd_endpoint_bytes);
    dcd::DcdBackend backend(*core, ops, options);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);

    send_set_configuration(backend);
    EXPECT_FALSE(backend.stop_requested());
    EXPECT_FALSE(ops.opened.empty());
    backend.stop();
}

TEST(DcdTransport, DcdBufferBudgetStallsOversizedControlOut) {
    if (config::dcd_control_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_CONTROL_BYTES > 0）";
    }
    if (config::dcd_control_bytes >= 0xFFFF) {
        GTEST_SKIP() << "预算已覆盖 16 位 wLength 上限，没有超限长度可取";
    }
    auto device = make_pipe_device(false);
    auto pipe = std::make_shared<PipeDevice>();
    auto core = std::make_shared<DeviceHandler>(*device);
    core->bind_interface(0, pipe->add_interface(device->interfaces[0]));
    ASSERT_FALSE(core->setup_interface_handlers());
    MockDcd ops;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;
    usbipdcpp::error_code ec = backend.start();
    ASSERT_FALSE(ec);

    // 主机请求的 OUT 数据长度超过预算：协议层拒绝（STALL），不分配超预算缓冲
    SetupPacket setup{
            .request_type = 0x00,
            .request = 0x40,
            .value = 0,
            .index = 0,
            .length = static_cast<std::uint16_t>(config::dcd_control_bytes + 1),
    };
    const auto bytes = setup.to_bytes();
    backend.post_setup(bytes.data());
    backend.poll();

    EXPECT_TRUE(ep0_halted(ops));
    backend.stop();
}

TEST(DcdTransport, InSendsDeviceDataFromBuffer) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(DcdTransport, InShortResponseSendsOnlyActualLength) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    // 模型只回了 4 字节：后端只发实际长度，不把 64 字节请求缓冲整块发出去
    EXPECT_EQ(fixture.ops.xfers[index].length, 4);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(DcdTransport, InCompletesMultipleRequests) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    // 手动完成两轮硬件 IN，让后端连续重挂
    for (int i = 0; i < 2; ++i) {
        const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
        ASSERT_NE(index, std::string::npos);
        fixture.backend->post_xfer_complete(0x81, fixture.ops.xfers[index].length, 0);
        fixture.poll();
    }
    EXPECT_GE(fixture.handler->in_submissions, 3u);
}

TEST(DcdTransport, DeferredInCompletionSendsData) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->defer_in = true;
    fixture.configure();

    EXPECT_EQ(fixture.handler->in_submissions, 1u);
    EXPECT_EQ(find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data)),
              std::string::npos);

    fixture.handler->defer_in = false;
    fixture.handler->finish_deferred();
    fixture.poll();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(DcdTransport, InZeroLengthResponseProducesZlp) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_pattern.clear();
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Zlp));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].length, 0);
    EXPECT_TRUE(fixture.ops.xfers[index].data.empty());
}

TEST(DcdTransport, InterruptInSendsDeviceData) {
    PayloadProbeFixture fixture(static_cast<std::uint8_t>(EndpointAttributes::Interrupt));
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(DcdTransport, OutDataReachesDeviceHandler) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {0x10, 0x20, 0x30};
    ASSERT_TRUE(fixture.ops.deliver_out(payload));
    fixture.poll();
    EXPECT_EQ(fixture.handler->out_data, payload);
}
