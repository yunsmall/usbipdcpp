// DCD 直连 I/O 契约测试：设备类提供稳定内存时直接收发，能力关闭/拒绝/
// 容量不足/中止时完整回退到普通缓冲路径，complete 恰好一次。

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/RndisConstants.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/devices/EcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/devices/RndisVirtualInterfaceHandler.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

constexpr std::uint8_t direct_in_ep = 0x81;
constexpr std::uint8_t direct_out_ep = 0x02;
constexpr std::uint16_t direct_max_packet = 64;

UsbInterface make_direct_interface() {
    return UsbInterface{
            .interface_class = 0xFF,
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = direct_in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = direct_max_packet,
                                .interval = 0},
                    UsbEndpoint{.address = direct_out_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = direct_max_packet,
                                .interval = 0},
            }},
    };
}

/**
 * @brief 可切换直连行为的测试设备类
 */
class DirectIoTestHandler final : public VirtualInterfaceHandler {
public:
    explicit DirectIoTestHandler(UsbInterface &handle_interface) :
        VirtualInterfaceHandler(handle_interface),
        in_ep_(handle_interface.endpoints[0][0].address),
        out_ep_(handle_interface.endpoints[0][1].address) {
    }

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override {
        if (address != in_ep_) {
            return InResult::no_data();
        }
        ++in_calls;
        if (tx_offset >= tx.size()) {
            return InResult::no_data();
        }
        const auto length = std::min(buffer.size(), tx.size() - tx_offset);
        std::copy_n(tx.data() + tx_offset, length, buffer.begin());
        tx_offset += length;
        return InResult::data(length);
    }

    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override {
        if (address != out_ep_) {
            return;
        }
        ++out_calls;
        rx.insert(rx.end(), data.begin(), data.end());
    }

    [[nodiscard]] bool can_receive(std::uint8_t address, std::size_t) const override {
        return address == out_ep_;
    }

    bool start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source) override {
        ++direct_in_calls;
        if (!direct_in_enabled || address != in_ep_ || max_length == 0 || tx_offset >= tx.size()) {
            return false;
        }
        if (empty_direct_in) {
            // 契约边角：返回 true 但内存长度 0，传输层必须按 NOT_CONSUMED 回退
            source.complete = &DirectIoTestHandler::complete_in;
            source.context = this;
            return true;
        }
        const auto length = std::min(max_length, tx.size() - tx_offset);
        source.memory = {tx.data() + tx_offset, length};
        source.length = length;
        source.complete = &DirectIoTestHandler::complete_in;
        source.context = this;
        return true;
    }

    bool start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) override {
        ++direct_out_calls;
        if (!direct_out_enabled || address != out_ep_ || length == 0) {
            return false;
        }
        const auto capacity = direct_out_capacity == 0
                                      ? length
                                      : std::min<std::size_t>(direct_out_capacity, length);
        out_direct.resize(capacity);
        sink.memory = out_direct;
        sink.capacity = capacity;
        sink.complete = &DirectIoTestHandler::complete_out;
        sink.context = this;
        return true;
    }

    static void complete_in(void *context, std::size_t actual, std::uint32_t status) noexcept {
        auto *self = static_cast<DirectIoTestHandler *>(context);
        ++self->completed_in;
        self->last_in_status = status;
        if (status == DIRECT_IO_NOT_CONSUMED) {
            // 设备类状态不变，随后普通 on_in 仍从原偏移发
            return;
        }
        if (status == 0) {
            self->tx_offset += actual;
        }
        else {
            self->tx_offset = self->tx.size();
        }
    }

    static void complete_out(void *context, std::size_t actual, std::uint32_t status) noexcept {
        auto *self = static_cast<DirectIoTestHandler *>(context);
        ++self->completed_out;
        self->last_out_status = status;
        if (status == DIRECT_IO_NOT_CONSUMED || status != 0) {
            // 数据没有写进设备类缓冲，状态不变
            return;
        }
        self->rx.insert(self->rx.end(), self->out_direct.begin(),
                        self->out_direct.begin() + static_cast<std::ptrdiff_t>(actual));
    }

    void reset() {
        tx.clear();
        tx_offset = 0;
        rx.clear();
        direct_in_calls = 0;
        direct_out_calls = 0;
        in_calls = 0;
        out_calls = 0;
        completed_in = 0;
        completed_out = 0;
        last_in_status = 0;
        last_out_status = 0;
        direct_in_enabled = true;
        direct_out_enabled = true;
        empty_direct_in = false;
        direct_out_capacity = 0;
    }

    /// 传输层在端点就绪后重新询问 IN（模拟 notify_in_ready）
    void wake_in() {
        notify_in_ready(in_ep_);
    }

    /// 传输层重新挂 OUT 请求（模拟 notify_out_ready）
    void wake_out() {
        notify_out_ready(out_ep_);
    }

    [[nodiscard]] const std::vector<std::uint8_t> &direct_out_memory() const {
        return out_direct;
    }

    bool direct_in_enabled = true;
    bool direct_out_enabled = true;
    bool empty_direct_in = false;
    std::size_t direct_out_capacity = 0;

    std::vector<std::uint8_t> tx;
    std::size_t tx_offset = 0;
    std::vector<std::uint8_t> rx;

    int direct_in_calls = 0;
    int direct_out_calls = 0;
    int in_calls = 0;
    int out_calls = 0;
    int completed_in = 0;
    int completed_out = 0;
    std::uint32_t last_in_status = 0;
    std::uint32_t last_out_status = 0;

private:
    std::uint8_t in_ep_ = 0;
    std::uint8_t out_ep_ = 0;
    std::vector<std::uint8_t> out_direct;
};

UsbDevice make_direct_device() {
    return *UsbDevice::make("1-4", 0x1234, 0x5693, {make_direct_interface()});
}

struct DirectIoFixture {
    explicit DirectIoFixture(bool direct_memory, DcdOptions options = {}) :
        ops(make_ops(direct_memory)), backend(core, ops, options) {
        handler = std::make_shared<DirectIoTestHandler>(device.interfaces[0]);
        core.bind_interface(0, handler);
        EXPECT_FALSE(core.setup_interface_handlers());
        ec = backend.start();
        EXPECT_FALSE(ec);
        ops.backend = &backend;
        send_configuration();
    }

    ~DirectIoFixture() {
        backend.stop();
    }

    static MockDcd make_ops(bool direct_memory) {
        MockDcd result;
        result.direct_memory = direct_memory;
        return result;
    }

    void send_configuration() {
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

    bool send_out(const std::vector<std::uint8_t> &payload) {
        ops.last_out_address = direct_out_ep;
        const bool ok = ops.deliver_out_for(direct_out_ep, payload);
        backend.poll();
        return ok;
    }

    UsbDevice device = make_direct_device();
    std::shared_ptr<DirectIoTestHandler> handler;
    DeviceHandler core{device};
    MockDcd ops;
    dcd::DcdBackend backend;
    error_code ec;
};

// ==================== IN 方向 ====================

TEST(DcdDirectIo, InUsesHandlerMemoryAndCompletesOnce) {
    DirectIoFixture f(true);
    f.handler->tx = {0x10, 0x20, 0x30};
    f.handler->wake_in();
    f.backend.poll();

    const auto index = find_last_xfer(f.ops, direct_in_ep, 3, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, f.handler->tx);
    EXPECT_EQ(f.ops.xfers[index].buffer, f.handler->tx.data());
    EXPECT_EQ(f.handler->in_calls, 1); // 配置阶段空队列一次
    EXPECT_EQ(f.handler->direct_in_calls, 2); // 配置阶段空队列一次 + 唤醒一次

    f.backend.post_xfer_complete(direct_in_ep, 3, 0);
    f.backend.poll();
    EXPECT_EQ(f.handler->completed_in, 1);
    EXPECT_EQ(f.handler->last_in_status, 0u);
    EXPECT_EQ(f.handler->tx_offset, 3u);

    // 数据发完后走普通 on_in 得到 NoData，不再挂新请求
    EXPECT_EQ(f.handler->in_calls, 2); // 配置阶段空队列一次 + 发完一次
    EXPECT_EQ(count_xfers(f.ops, direct_in_ep), 1u);
}

TEST(DcdDirectIo, InFallsBackWhenCapabilityOff) {
    DirectIoFixture f(false);
    f.handler->tx = {0xAA, 0xBB};
    f.handler->wake_in();
    f.backend.poll();

    EXPECT_EQ(f.handler->direct_in_calls, 0);
    EXPECT_EQ(f.handler->in_calls, 2); // 配置阶段 + 唤醒后的普通路径
    const auto index = find_last_xfer(f.ops, direct_in_ep, 2, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, (std::vector<std::uint8_t>{0xAA, 0xBB}));
}

TEST(DcdDirectIo, InFallsBackWhenHandlerDeclines) {
    DirectIoFixture f(true);
    f.handler->direct_in_enabled = false;
    f.handler->tx = {1, 2, 3, 4};
    f.handler->wake_in();
    f.backend.poll();

    // 传输层询问过直连但设备类拒绝：必须原样走 on_in
    EXPECT_EQ(f.handler->direct_in_calls, 2); // 配置阶段 + 唤醒
    EXPECT_EQ(f.handler->in_calls, 2);        // 配置阶段 + 拒绝直连后的普通路径
    EXPECT_EQ(f.handler->completed_in, 0);
    const auto index = find_last_xfer(f.ops, direct_in_ep, 4, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, f.handler->tx);
}

TEST(DcdDirectIo, InNotConsumedKeepsStateAndBufferedPathSends) {
    DirectIoFixture f(true);
    f.handler->empty_direct_in = true;
    f.handler->tx = {0x51, 0x52, 0x53};
    f.handler->wake_in();
    f.backend.poll();

    // 启动成功但内存为空：传输层按 NOT_CONSUMED 退回，设备类状态不变
    EXPECT_EQ(f.handler->completed_in, 1);
    EXPECT_EQ(f.handler->last_in_status, DIRECT_IO_NOT_CONSUMED);
    EXPECT_EQ(f.handler->in_calls, 2); // 配置阶段空队列 + NOT_CONSUMED 回退
    const auto index = find_last_xfer(f.ops, direct_in_ep, 3, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, f.handler->tx);
}

TEST(DcdDirectIo, InTransfersMultipleChunksAndKeepsStream) {
    DirectIoFixture f(true, DcdOptions{.in_request_length = direct_max_packet});
    f.handler->tx.resize(200);
    for (std::size_t i = 0; i < f.handler->tx.size(); ++i) {
        f.handler->tx[i] = static_cast<std::uint8_t>(i);
    }
    f.handler->wake_in();
    f.backend.poll();

    auto index = find_last_xfer(f.ops, direct_in_ep, 64, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].buffer, f.handler->tx.data());

    std::vector<std::uint8_t> streamed;
    std::size_t expected_offset = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const auto length = std::min<std::size_t>(direct_max_packet, f.handler->tx.size() - expected_offset);
        index = find_last_xfer(f.ops, direct_in_ep, static_cast<std::int32_t>(length),
                               static_cast<int>(XferKind::Data));
        ASSERT_NE(index, std::string::npos);
        streamed.insert(streamed.end(), f.ops.xfers[index].data.begin(), f.ops.xfers[index].data.end());
        expected_offset += length;
        f.backend.post_xfer_complete(direct_in_ep, static_cast<std::uint16_t>(length), 0);
        f.backend.poll();
    }
    EXPECT_EQ(streamed, f.handler->tx);
    EXPECT_EQ(f.handler->completed_in, 4);
    EXPECT_EQ(f.handler->in_calls, 2); // 配置阶段空队列 + 发完
}

TEST(DcdDirectIo, InHardwareErrorCompletesOnceAndHalts) {
    DirectIoFixture f(true);
    f.handler->tx = {0x61, 0x62};
    f.handler->wake_in();
    f.backend.poll();

    ASSERT_NE(find_last_xfer(f.ops, direct_in_ep, 2, static_cast<int>(XferKind::Data)),
              std::string::npos);
    f.backend.post_xfer_complete(direct_in_ep, 0, -EPIPE);
    f.backend.poll();

    // 硬件已经用 EPIPE 完成：后端只记住 halt，不再重挂也不额外 STALL
    EXPECT_EQ(f.handler->completed_in, 1);
    EXPECT_EQ(f.handler->last_in_status, static_cast<std::uint32_t>(-EPIPE));
    EXPECT_TRUE(f.ops.halts.empty());
    EXPECT_EQ(count_xfers(f.ops, direct_in_ep), 1u);
    EXPECT_FALSE(f.backend.stop_requested());
}

TEST(DcdDirectIo, InOtherErrorCompletesOnceAndRequestsStop) {
    DirectIoFixture f(true);
    f.handler->tx = {0x63, 0x64};
    f.handler->wake_in();
    f.backend.poll();

    f.backend.post_xfer_complete(direct_in_ep, 0, -5);
    f.backend.poll();

    EXPECT_EQ(f.handler->completed_in, 1);
    EXPECT_EQ(f.handler->last_in_status, static_cast<std::uint32_t>(-5));
    EXPECT_TRUE(f.backend.stop_requested());
    EXPECT_TRUE(f.ops.halts.empty());
}

TEST(DcdDirectIo, InAbortOnStopCompletesOnce) {
    DirectIoFixture f(true);
    f.handler->tx = {0x71, 0x72, 0x73};
    f.handler->wake_in();
    f.backend.poll();
    ASSERT_EQ(f.handler->completed_in, 0);

    f.backend.stop();
    EXPECT_EQ(f.handler->completed_in, 1);
    EXPECT_EQ(f.handler->last_in_status, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));

    // 析构或再次 stop 都不能再 complete
    f.backend.stop();
    EXPECT_EQ(f.handler->completed_in, 1);
}

TEST(DcdDirectIo, InAbortOnBusResetCompletesOnce) {
    DirectIoFixture f(true);
    f.handler->tx = {0x74, 0x75};
    f.handler->wake_in();
    f.backend.poll();
    ASSERT_EQ(f.handler->completed_in, 0);

    f.backend.post_bus_reset(UsbSpeed::Full);
    f.backend.poll();
    EXPECT_EQ(f.handler->completed_in, 1);
    EXPECT_EQ(f.handler->last_in_status, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));

    f.backend.stop();
    EXPECT_EQ(f.handler->completed_in, 1);
}

// ==================== OUT 方向 ====================

TEST(DcdDirectIo, OutUsesHandlerMemoryAndCompletesOnce) {
    DirectIoFixture f(true);

    const auto index = find_last_xfer(f.ops, direct_out_ep, direct_max_packet,
                                      static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].buffer, f.handler->direct_out_memory().data());
    EXPECT_EQ(f.handler->out_calls, 0);

    const std::vector<std::uint8_t> payload = {0x81, 0x82, 0x83};
    ASSERT_TRUE(f.send_out(payload));
    EXPECT_EQ(f.handler->completed_out, 1);
    EXPECT_EQ(f.handler->last_out_status, 0u);
    EXPECT_EQ(f.handler->rx, payload);
    EXPECT_EQ(f.handler->out_calls, 0);

    // 完成后重新挂 OUT：仍走直连
    EXPECT_NE(find_last_xfer(f.ops, direct_out_ep, direct_max_packet,
                             static_cast<int>(XferKind::Data)),
              std::string::npos);
}

TEST(DcdDirectIo, OutFallsBackWhenCapabilityOff) {
    DirectIoFixture f(false);

    EXPECT_EQ(f.handler->direct_out_calls, 0);
    ASSERT_NE(find_last_xfer(f.ops, direct_out_ep, direct_max_packet,
                             static_cast<int>(XferKind::Data)),
              std::string::npos);

    const std::vector<std::uint8_t> payload = {1, 2, 3, 4};
    ASSERT_TRUE(f.send_out(payload));
    EXPECT_EQ(f.handler->out_calls, 1);
    EXPECT_EQ(f.handler->rx, payload);
}

TEST(DcdDirectIo, OutFallsBackWhenCapacityIsShorter) {
    DirectIoFixture f(true);
    // 复位丢掉首次直连 OUT，再让设备类只提供半个请求的长度后重新配置
    f.backend.post_bus_reset(UsbSpeed::Full);
    f.backend.poll();
    f.handler->direct_out_capacity = 32;
    f.ops.xfers.clear();
    f.send_configuration();

    EXPECT_GE(f.handler->completed_out, 1);
    EXPECT_EQ(f.handler->last_out_status, DIRECT_IO_NOT_CONSUMED);
    ASSERT_NE(find_last_xfer(f.ops, direct_out_ep, direct_max_packet,
                             static_cast<int>(XferKind::Data)),
              std::string::npos);

    const std::vector<std::uint8_t> payload = {5, 6, 7};
    ASSERT_TRUE(f.send_out(payload));
    EXPECT_EQ(f.handler->out_calls, 1);
    EXPECT_EQ(f.handler->rx, payload);
}

TEST(DcdDirectIo, OutHardwareErrorCompletesOnceAndHalts) {
    DirectIoFixture f(true);

    f.ops.last_out_address = direct_out_ep;
    ASSERT_TRUE(f.ops.deliver_out_for(direct_out_ep, {}, -EPIPE));
    f.backend.poll();

    EXPECT_EQ(f.handler->completed_out, 1);
    EXPECT_EQ(f.handler->last_out_status, static_cast<std::uint32_t>(-EPIPE));
    EXPECT_TRUE(f.ops.halts.empty());
    EXPECT_FALSE(f.backend.stop_requested());
}

TEST(DcdDirectIo, OutOtherErrorCompletesOnceAndRequestsStop) {
    DirectIoFixture f(true);

    f.ops.last_out_address = direct_out_ep;
    ASSERT_TRUE(f.ops.deliver_out_for(direct_out_ep, {}, -5));
    f.backend.poll();

    EXPECT_EQ(f.handler->completed_out, 1);
    EXPECT_EQ(f.handler->last_out_status, static_cast<std::uint32_t>(-5));
    EXPECT_TRUE(f.backend.stop_requested());
    EXPECT_TRUE(f.ops.halts.empty());
}

TEST(DcdDirectIo, OutAbortOnBusResetCompletesOnce) {
    DirectIoFixture f(true);

    f.backend.post_bus_reset(UsbSpeed::Full);
    f.backend.poll();
    EXPECT_EQ(f.handler->completed_out, 1);
    EXPECT_EQ(f.handler->last_out_status, static_cast<std::uint32_t>(UrbStatusType::StatusESHUTDOWN));

    f.backend.stop();
    EXPECT_EQ(f.handler->completed_out, 1);
}

// ==================== 等时端点不直连 ====================

/**
 * @brief 等时测试 handler：只记录是否被询问直连
 */
class IsoDirectProbeHandler final : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    IsoInResult on_iso_in(std::uint8_t, std::span<std::uint8_t>, const IsoFrameInfo &) override {
        ++iso_calls;
        return {0, 0};
    }

    bool start_direct_in(std::uint8_t, std::size_t, DirectIoSource &) override {
        ++direct_in_calls;
        return false;
    }

    int iso_calls = 0;
    int direct_in_calls = 0;
};

TEST(DcdDirectIo, IsochronousNeverUsesDirectIo) {
    std::vector<std::vector<UsbEndpoint>> alts = {{
            UsbEndpoint{.address = direct_in_ep,
                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                        .max_packet_size = 64,
                        .interval = 1},
    }};
    auto device = UsbDevice::make("1-5", 0x1234, 0x5694,
                                  {UsbInterface{.interface_class = 0xFF,
                                                .interface_subclass = 0,
                                                .interface_protocol = 0,
                                                .interface_number = 0,
                                                .endpoints = std::move(alts)}});
    auto handler = std::make_shared<IsoDirectProbeHandler>(device->interfaces[0]);
    DeviceHandler core(*device);
    core.bind_interface(0, handler);
    ASSERT_FALSE(core.setup_interface_handlers());

    MockDcd ops;
    ops.direct_memory = true;
    dcd::DcdBackend backend(core, ops);
    ops.backend = &backend;
    error_code ec = backend.start();
    ASSERT_FALSE(ec);

    const auto bytes = SetupPacket{.request_type = 0x00,
                                   .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                                   .value = 1,
                                   .index = 0,
                                   .length = 0}
                               .to_bytes();
    backend.post_setup(bytes.data());
    backend.poll();

    // 等时端点启用后按帧走 read_iso_in，不能碰直连
    EXPECT_EQ(handler->direct_in_calls, 0);
    EXPECT_GE(handler->iso_calls, 1);
    EXPECT_NE(find_last_xfer(ops, direct_in_ep), std::string::npos);
    backend.stop();
}

} // namespace

// ==================== ECM/RNDIS 真实设备类 + DCD 端到端 ====================

namespace {

UsbDevice make_ecm_device() {
    auto created = UsbDevice::make(
            "1-6", 0x1234, 0x5678,
            {EcmCommunicationInterfaceHandler::make_interface(0x83),
             EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64)},
            1, 1, 0x02, {}, UsbSpeed::Full, {0, 1, 0}, 0x00, 0x00, 1, 1);
    created->assign_interface_numbers();
    return *created;
}

struct EcmDcdFixture {
    EcmDcdFixture() : ops(make_direct_ops()), backend(core, ops) {
        communication.set_interface_number(0);
        data.set_interface_number(1);
        communication.set_data_handler(&data);
        core.bind_interface(0, test_support::non_owning(communication));
        core.bind_interface(1, test_support::non_owning(data));
        EXPECT_FALSE(core.setup_interface_handlers());
        ec = backend.start();
        EXPECT_FALSE(ec);
        ops.backend = &backend;
        post_setup(0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);
        // ECM 数据面只在 alt 1 打开
        post_setup(0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 1);
    }

    ~EcmDcdFixture() {
        backend.stop();
    }

    static MockDcd make_direct_ops() {
        MockDcd result;
        result.direct_memory = true;
        return result;
    }

    void post_setup(std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                    std::uint16_t index) {
        SetupPacket setup{.request_type = request_type,
                          .request = request,
                          .value = value,
                          .index = index,
                          .length = 0};
        const auto bytes = setup.to_bytes();
        backend.post_setup(bytes.data());
        backend.poll();
    }

    UsbDevice device = make_ecm_device();
    EcmCommunicationInterfaceHandler communication{device.interfaces[0],
                                                   {0x02, 0x12, 0x34, 0x56, 0x78, 0x9A}};
    EcmDataInterfaceHandler data{device.interfaces[1], nullptr};
    DeviceHandler core{device};
    MockDcd ops;
    dcd::DcdBackend backend;
    error_code ec;
};

UsbDevice make_rndis_device() {
    auto created = UsbDevice::make(
            "1-7", 0x1234, 0x5679,
            {RndisCommunicationInterfaceHandler::make_interface(0x83),
             RndisDataInterfaceHandler::make_interface(0x81, 0x01, 64)},
            1, 1, 0x02, {}, UsbSpeed::Full, {0, 1, 0}, 0x00, 0x00, 1, 1);
    created->assign_interface_numbers();
    return *created;
}

struct RndisDcdFixture {
    RndisDcdFixture() : ops(make_direct_ops()), backend(core, ops) {
        communication.set_interface_number(0);
        data.set_interface_number(1);
        communication.set_data_handler(&data);
        core.bind_interface(0, test_support::non_owning(communication));
        core.bind_interface(1, test_support::non_owning(data));
        EXPECT_FALSE(core.setup_interface_handlers());
        ec = backend.start();
        EXPECT_FALSE(ec);
        ops.backend = &backend;
        SetupPacket setup{.request_type = 0x00,
                          .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                          .value = 1,
                          .index = 0,
                          .length = 0};
        const auto bytes = setup.to_bytes();
        backend.post_setup(bytes.data());
        backend.poll();
    }

    ~RndisDcdFixture() {
        backend.stop();
    }

    static MockDcd make_direct_ops() {
        MockDcd result;
        result.direct_memory = true;
        return result;
    }

    UsbDevice device = make_rndis_device();
    RndisCommunicationInterfaceHandler communication{device.interfaces[0],
                                                     {0x02, 0x11, 0x22, 0x33, 0x44, 0x55},
                                                     UsbSpeed::Full};
    RndisDataInterfaceHandler data{device.interfaces[1], nullptr};
    DeviceHandler core{device};
    MockDcd ops;
    dcd::DcdBackend backend;
    error_code ec;
};

std::vector<std::uint8_t> make_host_packet(const std::vector<std::uint8_t> &frame) {
    std::vector<std::uint8_t> message;
    // 主机方向 24 字节头：DataOffset=16 → 数据从 8+16=24 开始
    vector_append_to_le(message, rndis_msg(RndisMessageType::Packet),
                        static_cast<std::uint32_t>(24 + frame.size()), 16u,
                        static_cast<std::uint32_t>(frame.size()), 0u, 0u);
    message.insert(message.end(), frame.begin(), frame.end());
    return message;
}

} // namespace

TEST(DcdDirectIo, EcmDataPlaneThroughDcd) {
    EcmDcdFixture f;
    ASSERT_FALSE(f.ec);

    const std::vector<std::uint8_t> frame(60, 0x3A);
    ASSERT_EQ(f.data.send_frame(frame), frame.size());
    f.backend.poll();

    auto index = find_last_xfer(f.ops, 0x81, static_cast<std::int32_t>(frame.size()),
                                static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, frame);
    // 传输层持有直连源时普通 on_in 不能重复发同一帧
    std::array<std::uint8_t, 128> buffer{};
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);

    f.backend.post_xfer_complete(0x81, static_cast<std::uint16_t>(frame.size()), 0);
    f.backend.poll();
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);

    // OUT：主机发 100 字节帧，按 64+36 两段到端点
    std::vector<std::uint8_t> host_frame(100, 0x4B);
    ASSERT_TRUE(f.ops.deliver_out_for(
            0x01, std::vector<std::uint8_t>(host_frame.begin(), host_frame.begin() + 64)));
    f.backend.poll();
    ASSERT_TRUE(f.ops.deliver_out_for(
            0x01, std::vector<std::uint8_t>(host_frame.begin() + 64, host_frame.end())));
    f.backend.poll();

    auto received = f.data.try_take_frame();
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(std::vector<std::uint8_t>(received->begin(), received->end()), host_frame);
}

TEST(DcdDirectIo, RndisDataPlaneThroughDcd) {
    RndisDcdFixture f;
    ASSERT_FALSE(f.ec);

    const std::vector<std::uint8_t> frame(60, 0x5C);
    ASSERT_EQ(f.data.send_frame(frame), frame.size());
    f.backend.poll();

    auto index = find_last_xfer(f.ops, 0x81, static_cast<std::int32_t>(44 + frame.size()),
                                static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    ASSERT_GE(f.ops.xfers[index].data.size(), 44u);
    EXPECT_EQ(f.ops.xfers[index].data[0],
              static_cast<std::uint8_t>(rndis_msg(RndisMessageType::Packet)));
    EXPECT_EQ(f.ops.xfers[index].data[44], 0x5C);
    f.backend.post_xfer_complete(0x81, static_cast<std::uint16_t>(44 + frame.size()), 0);
    f.backend.poll();

    const auto message = make_host_packet(frame);
    ASSERT_GT(message.size(), 64u);
    ASSERT_TRUE(f.ops.deliver_out_for(
            0x01, std::vector<std::uint8_t>(message.begin(), message.begin() + 64)));
    f.backend.poll();
    ASSERT_TRUE(f.ops.deliver_out_for(
            0x01, std::vector<std::uint8_t>(message.begin() + 64, message.end())));
    f.backend.poll();

    auto received = f.data.try_take_frame();
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(std::vector<std::uint8_t>(received->begin(), received->end()), frame);
}

TEST(DcdDirectIo, EcmAltSwitchAbortsDirectInBeforeDisable) {
    EcmDcdFixture f;
    ASSERT_FALSE(f.ec);

    const std::vector<std::uint8_t> first(60, 0x6D);
    ASSERT_EQ(f.data.send_frame(first), first.size());
    f.backend.poll();
    ASSERT_NE(find_last_xfer(f.ops, 0x81, 60, static_cast<int>(XferKind::Data)),
              std::string::npos);
    std::array<std::uint8_t, 128> buffer{};
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);

    // alt 1 → alt 0 关闭数据端点：在途直连必须被中止并释放，旧帧丢弃
    f.post_setup(0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 0, 1);
    EXPECT_EQ(f.data.on_in(0x81, buffer).status, InStatus::NoData);
    f.ops.xfers.clear();

    // 切回 alt 1 后新帧仍能正常直连发送
    f.post_setup(0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 1);
    const std::vector<std::uint8_t> next(40, 0x6E);
    ASSERT_EQ(f.data.send_frame(next), next.size());
    f.backend.poll();
    const auto index = find_last_xfer(f.ops, 0x81, 40, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, next);
}
