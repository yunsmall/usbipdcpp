// VirtualDeviceUrbBridge 的契约测试：URB 到端点操作的映射。
//
// 不启动 USB/IP：用 FakeResponder 收集完成，直接调用 submit_urb。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/EndpointTypes.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

class FakeResponder final : public TransferResponder {
public:
    void submit(TransferCompletion &&completion) override {
        std::lock_guard lock(mutex_);
        completions_.push_back(std::move(completion));
    }

    void stop_transfer() override {
        stop_called = true;
    }

    std::vector<TransferCompletion> take() {
        std::lock_guard lock(mutex_);
        return std::move(completions_);
    }

    bool stop_called = false;

private:
    std::mutex mutex_;
    std::vector<TransferCompletion> completions_;
};

/**
 * @brief 声明支持直连、但 bind_direct_in 仍失败的通用操作器
 *
 * 覆盖“设备类已经给出直连源、操作器却无法绑定”的回退路径。
 */
class DirectClaimOperator final : public GenericTransferOperator {
public:
    [[nodiscard]] bool supports_direct_memory(void *) const override {
        return supported;
    }

    bool bind_direct_in(void *, std::span<const std::uint8_t> memory, std::uint64_t,
                        std::size_t length) override {
        return bind_succeeds && !memory.empty() && length <= memory.size();
    }

    void set_direct_in_complete(void *handle, std::size_t length,
                                void (*complete)(void *, std::size_t, std::uint32_t) noexcept,
                                void *context) override {
        if (!defer_complete) {
            if (complete != nullptr) {
                complete(context, length, 0);
            }
            return;
        }
        pending_complete = complete;
        pending_context = context;
        pending_length = length;
    }

    void release_deferred() {
        auto complete = pending_complete;
        auto *context = pending_context;
        const auto length = pending_length;
        pending_complete = nullptr;
        pending_context = nullptr;
        pending_length = 0;
        if (complete != nullptr) {
            complete(context, length, 0);
        }
    }

    bool supported = true;
    bool bind_succeeds = false;
    bool defer_complete = false;
    void (*pending_complete)(void *, std::size_t, std::uint32_t) noexcept = nullptr;
    void *pending_context = nullptr;
    std::size_t pending_length = 0;
};

class BridgeHandler final : public VirtualInterfaceHandler {
public:
    explicit BridgeHandler(UsbInterface &interface) : VirtualInterfaceHandler(interface) {
    }

    [[nodiscard]] TransferOperator *get_transfer_operator() override {
        return &direct_op_;
    }

    bool start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source) override {
        ++direct_in_calls;
        if (!direct_in_enabled || address != 0x81 || direct_data.empty() || max_length == 0) {
            return false;
        }
        const auto length = std::min(max_length, direct_data.size());
        source.memory = {direct_data.data(), length};
        source.length = length;
        source.complete = &BridgeHandler::note_direct_in;
        source.context = this;
        return true;
    }

    static void note_direct_in(void *context, std::size_t actual, std::uint32_t status) noexcept {
        auto *self = static_cast<BridgeHandler *>(context);
        ++self->direct_completions;
        self->direct_complete_actual = actual;
        self->direct_complete_status = status;
    }

    InResult on_in(std::uint8_t, std::span<std::uint8_t> buffer) override {
        if (in_data.empty()) {
            return zero_length ? InResult::zero_length() : InResult::no_data();
        }
        const auto count = std::min(buffer.size(), in_data.size());
        std::copy_n(in_data.begin(), count, buffer.begin());
        in_data.erase(in_data.begin(), in_data.begin() + static_cast<std::ptrdiff_t>(count));
        return InResult::data(count);
    }

    void on_out(std::uint8_t, std::span<const std::uint8_t> data) override {
        last_out.assign(data.begin(), data.end());
    }

    IsoInResult on_iso_in(std::uint8_t, std::span<std::uint8_t> buffer,
                          const IsoFrameInfo &) override {
        iso_packet_lengths.push_back(buffer.size());
        if (buffer.empty()) {
            return {0, 0};
        }
        std::fill(buffer.begin(), buffer.end(), 0x5A);
        return {static_cast<std::uint32_t>(buffer.size()), 0};
    }

    std::uint32_t on_iso_out(std::uint8_t, std::span<const std::uint8_t> data,
                             const IsoFrameInfo &frame) override {
        iso_out_packet_lengths.push_back(data.size());
        if (frame.packet_index == fail_iso_out_packet) {
            return static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        }
        return 0;
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t> in_buffer) override {
        if (setup.request == 0x44) {
            if (!control_data_ready) {
                return ControlResult::deferred();
            }
            control_data_ready = false;
            if (in_buffer.empty()) {
                return ControlResult::stall();
            }
            in_buffer[0] = 0x7E;
            return ControlResult::data_in(1);
        }
        return ControlResult::handled();
    }

    void provide_control_data() {
        control_data_ready = true;
        notify_control_ready();
    }

    bool can_receive(std::uint8_t, std::size_t) const override {
        return out_ready;
    }

    void push_in(std::initializer_list<std::uint8_t> data) {
        in_data.assign(data.begin(), data.end());
        notify_in_ready(0x81);
    }

    void set_out_ready(bool ready) {
        out_ready = ready;
        if (ready) {
            notify_out_ready(0x01);
        }
    }

    void request_stall(std::uint8_t address) {
        report_endpoint_stall(address);
    }

    std::vector<std::uint8_t> in_data;
    std::vector<std::uint8_t> last_out;
    std::vector<std::size_t> iso_packet_lengths;
    std::vector<std::size_t> iso_out_packet_lengths;
    std::size_t fail_iso_out_packet = static_cast<std::size_t>(-1);
    bool out_ready = true;
    bool zero_length = false;
    bool control_data_ready = false;

    DirectClaimOperator direct_op_;
    bool direct_in_enabled = false;
    std::vector<std::uint8_t> direct_data;
    int direct_in_calls = 0;
    int direct_completions = 0;
    std::size_t direct_complete_actual = 0;
    std::uint32_t direct_complete_status = 0;
};

UsbDevice make_device() {
    UsbInterface intf{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = 0x01,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = 64,
                                .interval = 0},
                    UsbEndpoint{.address = 0x81,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = 64,
                                .interval = 0},
                    UsbEndpoint{.address = 0x82,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                                .max_packet_size = 1024,
                                .interval = 1},
                    UsbEndpoint{.address = 0x03,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                                .max_packet_size = 1024,
                                .interval = 1},
            }},
    };
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {intf});
    return *device;
}

struct Fixture {
    UsbDevice device = make_device();
    BridgeHandler handler{device.interfaces[0]};
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers{test_support::non_owning(handler)};
    DeviceHandler core{device};
    FakeResponder responder;
    VirtualDeviceUrbBridge bridge{device, test_support::non_owning(core)};

    Fixture() {
        core.bind_interface(0, handlers[0]);
        EXPECT_FALSE(core.setup_interface_handlers());
        error_code ec = bridge.start(responder, IsoPacing::Software);
        EXPECT_FALSE(ec);
        SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }

    UsbEndpoint out_ep() const {
        return UsbEndpoint{.address = 0x01,
                           .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                           .max_packet_size = 64,
                           .interval = 0};
    }

    UsbEndpoint in_ep() const {
        return UsbEndpoint{.address = 0x81,
                           .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                           .max_packet_size = 64,
                           .interval = 0};
    }

    void submit_in(std::uint32_t id, std::uint32_t length) {
        TransferRequest request{
                .id = id,
                .endpoint = 0x81,
                .transfer_buffer_length = length,
        };
        error_code ec = bridge.submit_urb(request, in_ep(), {}, {}, false, {});
        ASSERT_FALSE(ec);
    }

    void submit_out(std::uint32_t id, std::span<const std::uint8_t> data) {
        TransferRequest request{
                .id = id,
                .endpoint = 0x01,
                .transfer_buffer_length = static_cast<std::uint32_t>(data.size()),
        };
        error_code ec = bridge.submit_urb(request, out_ep(), {}, std::as_bytes(data), false, {});
        ASSERT_FALSE(ec);
    }
};

std::vector<std::uint8_t> completion_data(TransferCompletion &completion) {
    if (!completion.transfer) {
        return {};
    }
    auto *op = completion.transfer.get_operator();
    if (op == nullptr) {
        return {};
    }
    const auto buffer = op->transfer_buffer(completion.transfer.get());
    const auto length = std::min<std::size_t>(completion.actual_length, buffer.size());
    std::vector<std::uint8_t> data(length);
    std::copy_n(reinterpret_cast<const std::uint8_t *>(buffer.data()), length, data.begin());
    return data;
}

} // namespace

TEST(VirtualDeviceUrbBridge, InNoDataParksUntilReady) {
    Fixture f;
    f.submit_in(1, 8);
    EXPECT_TRUE(f.responder.take().empty());

    f.handler.push_in({1, 2, 3});
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 1u);
    EXPECT_EQ(completions[0].actual_length, 3u);
    EXPECT_EQ(completion_data(completions[0]), (std::vector<std::uint8_t>{1, 2, 3}));
}

TEST(VirtualDeviceUrbBridge, InDataCompletesImmediately) {
    Fixture f;
    f.handler.in_data = {9, 8};
    f.submit_in(2, 8);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 2u);
    EXPECT_EQ(completion_data(completions[0]), (std::vector<std::uint8_t>{9, 8}));
}

TEST(VirtualDeviceUrbBridge, DirectSourceNotConsumedFallsBackToBufferedPath) {
    Fixture f;
    f.handler.direct_in_enabled = true;
    f.handler.direct_data = {1, 2, 3};
    f.handler.in_data = {9, 8, 7, 6};
    f.submit_in(4, 64);

    // 操作器声明支持直连但 bind 失败：必须先 NOT_CONSUMED，再走 on_in
    EXPECT_EQ(f.handler.direct_in_calls, 1);
    EXPECT_EQ(f.handler.direct_completions, 1);
    EXPECT_EQ(f.handler.direct_complete_status, DIRECT_IO_NOT_CONSUMED);
    EXPECT_EQ(f.handler.direct_complete_actual, 0u);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 4u);
    EXPECT_EQ(completions[0].actual_length, 4u);
    EXPECT_EQ(completion_data(completions[0]), (std::vector<std::uint8_t>{9, 8, 7, 6}));
}

TEST(VirtualDeviceUrbBridge, DirectNotAskedWhenOperatorLacksSupport) {
    Fixture f;
    f.handler.direct_op_.supported = false;
    f.handler.direct_in_enabled = true;
    f.handler.direct_data = {1, 2, 3};
    f.handler.in_data = {9, 8};
    f.submit_in(5, 64);

    // 通用操作器不能消费直连内存：桥不应触碰设备类的直连状态
    EXPECT_EQ(f.handler.direct_in_calls, 0);
    EXPECT_EQ(f.handler.direct_completions, 0);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 2u);
    EXPECT_EQ(completion_data(completions[0]), (std::vector<std::uint8_t>{9, 8}));
}

TEST(VirtualDeviceUrbBridge, DirectInCompleteWaitsForTransportRelease) {
    Fixture f;
    f.handler.direct_op_.bind_succeeds = true;
    f.handler.direct_op_.defer_complete = true;
    f.handler.direct_in_enabled = true;
    f.handler.direct_data = {1, 2, 3};
    f.submit_in(6, 64);

    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 6u);
    EXPECT_EQ(completions[0].actual_length, 3u);
    // 桥必须把 complete 交给操作器延迟触发，不能提交时立即回调
    EXPECT_EQ(f.handler.direct_completions, 0);

    f.handler.direct_op_.release_deferred();
    EXPECT_EQ(f.handler.direct_completions, 1);
    EXPECT_EQ(f.handler.direct_complete_actual, 3u);
    EXPECT_EQ(f.handler.direct_complete_status, 0u);
}

TEST(VirtualDeviceUrbBridge, OutDeliversPayloadAndCompletes) {
    Fixture f;
    const std::array<std::uint8_t, 3> payload{4, 5, 6};
    f.submit_out(3, payload);
    EXPECT_EQ(f.handler.last_out, (std::vector<std::uint8_t>{4, 5, 6}));
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 3u);
}

TEST(VirtualDeviceUrbBridge, OutBackpressureParksUntilReady) {
    Fixture f;
    f.handler.set_out_ready(false);
    const std::array<std::uint8_t, 2> payload{7, 8};
    f.submit_out(4, payload);
    EXPECT_TRUE(f.responder.take().empty());
    EXPECT_TRUE(f.handler.last_out.empty());

    f.handler.set_out_ready(true);
    EXPECT_EQ(f.handler.last_out, (std::vector<std::uint8_t>{7, 8}));
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 2u);
}

TEST(VirtualDeviceUrbBridge, ZeroLengthInCompletesWithoutTransfer) {
    Fixture f;
    f.handler.zero_length = true;
    f.submit_in(5, 8);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 0u);
}

TEST(VirtualDeviceUrbBridge, CancelRemovesParkedIn) {
    Fixture f;
    f.submit_in(6, 8);
    EXPECT_TRUE(f.responder.take().empty());
    EXPECT_EQ(f.bridge.cancel_transfer(6, 0), CancelResult::Cancelled);
    EXPECT_EQ(f.bridge.cancel_transfer(6, 0), CancelResult::NotFound);
    f.handler.push_in({1});
    EXPECT_TRUE(f.responder.take().empty());
}

TEST(VirtualDeviceUrbBridge, ControlGetDescriptorUsesCoreDescriptor) {
    Fixture f;
    TransferRequest request{
            .id = 7,
            .endpoint = 0x80,
            .transfer_buffer_length = 64,
            .setup = SetupPacket{
                    .request_type = 0x80,
                    .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
                    .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::Device) << 8),
                    .index = 0,
                    .length = 64,
            },
    };
    UsbEndpoint ep{.address = 0x80,
                   .attributes = static_cast<std::uint8_t>(EndpointAttributes::Control),
                   .max_packet_size = 64,
                   .interval = 0};
    error_code ec;
    ec = f.bridge.submit_urb(request, ep, {}, {}, false, {});
    ASSERT_FALSE(ec);

    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 18u);
    auto data = completion_data(completions[0]);
    ASSERT_EQ(data.size(), 18u);
    EXPECT_EQ(data[0], 18);
    EXPECT_EQ(data[1], static_cast<std::uint8_t>(DescriptorType::Device));
}

TEST(VirtualDeviceUrbBridge, DeferredControlHoldsUrbUntilReady) {
    Fixture f;
    TransferRequest request{
            .id = 9,
            .endpoint = 0x80,
            .transfer_buffer_length = 8,
            .setup = SetupPacket{
                    .request_type = 0xC1,
                    .request = 0x44,
                    .value = 0,
                    .index = 0,
                    .length = 8,
            },
    };
    UsbEndpoint ep{.address = 0x80,
                   .attributes = static_cast<std::uint8_t>(EndpointAttributes::Control),
                   .max_packet_size = 64,
                   .interval = 0};
    error_code ec;
    ec = f.bridge.submit_urb(request, ep, {}, {}, false, {});
    ASSERT_FALSE(ec);
    // 设备类返回 Deferred：主机请求必须保持挂起，不能回完成
    EXPECT_TRUE(f.responder.take().empty());

    f.handler.provide_control_data();
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 9u);
    EXPECT_EQ(completions[0].actual_length, 1u);
    const auto data = completion_data(completions[0]);
    ASSERT_EQ(data.size(), 1u);
    EXPECT_EQ(data[0], 0x7E);
}

TEST(VirtualDeviceUrbBridge, DeferredControlCanBeCancelled) {
    Fixture f;
    TransferRequest request{
            .id = 10,
            .endpoint = 0x80,
            .transfer_buffer_length = 8,
            .setup = SetupPacket{
                    .request_type = 0xC1,
                    .request = 0x44,
                    .value = 0,
                    .index = 0,
                    .length = 8,
            },
    };
    UsbEndpoint ep{.address = 0x80,
                   .attributes = static_cast<std::uint8_t>(EndpointAttributes::Control),
                   .max_packet_size = 64,
                   .interval = 0};
    error_code ec;
    ec = f.bridge.submit_urb(request, ep, {}, {}, false, {});
    ASSERT_FALSE(ec);

    EXPECT_EQ(f.bridge.cancel_transfer(10, 0), CancelResult::Cancelled);
    f.handler.provide_control_data();
    EXPECT_TRUE(f.responder.take().empty());
}

TEST(VirtualDeviceUrbBridge, CancelUnknownReturnsNotFound) {
    Fixture f;
    EXPECT_EQ(f.bridge.cancel_transfer(123, 0), CancelResult::NotFound);
}

TEST(VirtualDeviceUrbBridge, HaltedEndpointsCompleteWithStall) {
    Fixture f;
    f.handler.request_stall(0x81);
    f.handler.request_stall(0x01);
    EXPECT_TRUE(f.core.is_endpoint_halted(0x81));
    EXPECT_TRUE(f.core.is_endpoint_halted(0x01));

    f.submit_in(1, 16);
    f.submit_out(2, std::array<std::uint8_t, 4>{1, 2, 3, 4});
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 2u);
    EXPECT_EQ(completions[0].status, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE));
    EXPECT_EQ(completions[1].status, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE));
}

TEST(VirtualDeviceUrbBridge, ReportStallRejectsForeignEndpoint) {
    Fixture f;
    BridgeHandler other(f.device.interfaces[0]);
    // 端点 0x81 属于 handler，不属于 other：报告必须被拒绝
    EXPECT_FALSE(f.core.report_endpoint_stall(0x81, &other));
    EXPECT_FALSE(f.core.is_endpoint_halted(0x81));
}

TEST(VirtualDeviceUrbBridge, StartStopCanRepeatAcrossSessions) {
    // USB/IP 同一台设备会被客户端反复导入/断开：start/stop 必须可以成对重复，
    // 每次会话用新的 responder，上一会话挂起的 URB 不能泄漏到下一会话。
    Fixture f;
    error_code ec = f.bridge.stop();
    ASSERT_FALSE(ec);

    // 会话停止后旧 responder 不得再收到任何完成
    EXPECT_TRUE(f.responder.take().empty());

    FakeResponder second;
    error_code start_ec = f.bridge.start(second, IsoPacing::Software);
    ASSERT_FALSE(start_ec);
    f.handler.push_in({0x11, 0x22, 0x33});
    f.submit_in(2, 16);
    auto completions = second.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].status, 0u);
    EXPECT_EQ(completions[0].actual_length, 3u);

    ec = f.bridge.stop();
    ASSERT_FALSE(ec);

    FakeResponder third;
    start_ec = f.bridge.start(third, IsoPacing::Software);
    ASSERT_FALSE(start_ec);
    f.handler.push_in({0x44});
    f.submit_in(3, 16);
    completions = third.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 1u);
    ec = f.bridge.stop();
    EXPECT_FALSE(ec);
}

TEST(VirtualDeviceUrbBridge, IsoZeroLengthPacketKeepsProvidedDescriptor) {
    // USB 等时传输允许零长度包。传输层提供了逐包描述符时，length==0 必须
    // 原样交给设备类；按 max_packet_size 顶替会造成越界包并让主机断开设备。
    Fixture f;
    error_code ec;
    // 硬件节拍让桥同步处理 ISO，不依赖软件调度线程
    ec = f.bridge.stop();
    ASSERT_FALSE(ec);
    ec = f.bridge.start(f.responder, IsoPacing::Hardware);
    ASSERT_FALSE(ec);

    const std::array<std::uint8_t, 24> payload{};
    const std::vector<IsoPacketDescriptor> descriptors{
            {.offset = 0, .length = 16},
            {.offset = 16, .length = 0},
            {.offset = 16, .length = 8},
    };
    TransferRequest request{
            .id = 41,
            .endpoint = 0x82,
            .transfer_buffer_length = 24,
            .number_of_packets = 3,
    };
    UsbEndpoint ep{.address = 0x82,
                   .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                   .max_packet_size = 1024,
                   .interval = 1};
    ec = f.bridge.submit_urb(request, ep, {}, std::as_bytes(std::span(payload)), false, descriptors);
    ASSERT_FALSE(ec);

    EXPECT_EQ(f.handler.iso_packet_lengths, (std::vector<std::size_t>{16, 0, 8}));

    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    ASSERT_TRUE(completions[0].transfer);
    auto *op = completions[0].transfer.get_operator();
    const auto second = op->get_iso_descriptor(completions[0].transfer.get(), 1);
    EXPECT_EQ(second.actual_length, 0u);
    EXPECT_EQ(second.status, 0u);
}

TEST(VirtualDeviceUrbBridge, IsoOutPacketStatusReachesCompletion) {
    // 等时 OUT 没有 STALL，设备类只能通过包状态上报失败；失败包的实际
    // 长度必须是 0，否则主机会把“已交付的字节”和错误状态混在一起
    Fixture f;
    error_code ec;
    ec = f.bridge.stop();
    ASSERT_FALSE(ec);
    ec = f.bridge.start(f.responder, IsoPacing::Hardware);
    ASSERT_FALSE(ec);

    f.handler.fail_iso_out_packet = 1;
    const std::array<std::uint8_t, 24> payload{};
    const std::vector<IsoPacketDescriptor> descriptors{
            {.offset = 0, .length = 8},
            {.offset = 8, .length = 8},
            {.offset = 16, .length = 8},
    };
    TransferRequest request{
            .id = 42,
            .endpoint = 0x03,
            .transfer_buffer_length = 24,
            .number_of_packets = 3,
    };
    UsbEndpoint ep{.address = 0x03,
                   .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                   .max_packet_size = 1024,
                   .interval = 1};
    ec = f.bridge.submit_urb(request, ep, {}, std::as_bytes(std::span(payload)), false, descriptors);
    ASSERT_FALSE(ec);

    EXPECT_EQ(f.handler.iso_out_packet_lengths, (std::vector<std::size_t>{8, 8, 8}));
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    ASSERT_TRUE(completions[0].transfer);
    auto *op = completions[0].transfer.get_operator();
    const auto failed = op->get_iso_descriptor(completions[0].transfer.get(), 1);
    EXPECT_EQ(failed.status, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE));
    EXPECT_EQ(failed.actual_length, 0u);
    const auto ok = op->get_iso_descriptor(completions[0].transfer.get(), 2);
    EXPECT_EQ(ok.status, 0u);
    EXPECT_EQ(ok.actual_length, 8u);
}

TEST(VirtualDeviceUrbBridge, NotifyDeviceRemovedStopsSession) {
    Fixture f;
    f.bridge.notify_device_removed();
    EXPECT_TRUE(f.bridge.is_device_removed());
    EXPECT_TRUE(f.responder.stop_called);

    // 已移除是单向终态：之后的 start 必须失败，且不能把 responder 留在注册表里
    FakeResponder next;
    error_code ec = f.bridge.start(next, IsoPacing::Software);
    EXPECT_TRUE(ec);
    ec = f.bridge.stop();
    EXPECT_FALSE(ec);
}
