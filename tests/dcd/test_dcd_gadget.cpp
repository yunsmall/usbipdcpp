#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/handler/DeviceHandler.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/device/PipeDeviceHandler.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"
#include "usbipdcpp/utils/BuildConfig.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

std::shared_ptr<UsbDevice> make_pipe_device(bool with_handler = true, PipeDeviceHandler **out_pipe = nullptr,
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
        auto pipe = device->with_handler<PipeDeviceHandler>();
        (void) pipe->setup_interface_handlers();
        if (out_pipe) {
            *out_pipe = pipe.get();
        }
    }
    return device;
}

constexpr std::uint16_t iso_packet_size = 8;

/**
 * @brief 等时设备的测试 handler
 *
 * 记录收到的请求与等时描述符；IN 方向按 in_response 同步完成一帧，OUT
 * 方向收到即完成。用来验证 DcdGadget 交给设备模型的等时请求形状。
 */
class IsoTestHandler final : public AbstDeviceHandler {
public:
    using AbstDeviceHandler::AbstDeviceHandler;

    struct Submission {
        TransferRequest request;
        data_type payload;
        std::vector<IsoPacketDescriptor> iso_descriptors;
    };

    void receive_urb(const TransferRequest &request, TransferHandle transfer, UsbEndpoint,
                     error_code &ec) override {
        Submission submission;
        submission.request = request;

        auto *op = transfer.get_operator();
        auto *trx = GenericTransfer::from_handle(transfer.get());
        const auto view = trx->payload_span();
        submission.payload.assign(view.begin(), view.end());

        submission.iso_descriptors.resize(static_cast<std::size_t>(request.iso_packet_count()));
        for (std::size_t i = 0; i < submission.iso_descriptors.size(); ++i) {
            submission.iso_descriptors[i] = op->get_iso_descriptor(transfer.get(), static_cast<int>(i));
        }

        submissions.push_back(submission);

        if (!request.is_in()) {
            responder->submit(TransferCompletion::ok(
                    request.id, static_cast<std::uint32_t>(submission.payload.size())));
            return;
        }

        std::size_t length = std::min<std::size_t>(in_response.size(), request.transfer_buffer_length);
        if (!submission.iso_descriptors.empty()) {
            length = std::min<std::size_t>(length, submission.iso_descriptors[0].length);
        }
        op->set_transfer_data(transfer.get(), in_response, length);
        if (!submission.iso_descriptors.empty()) {
            auto descriptor = submission.iso_descriptors[0];
            descriptor.actual_length = static_cast<std::uint32_t>(length);
            descriptor.status = 0;
            op->set_iso_descriptor(transfer.get(), 0, descriptor);
        }
        responder->submit(TransferCompletion::with_transfer(
                request.id, 0, static_cast<std::uint32_t>(length),
                static_cast<std::uint32_t>(request.iso_packet_count()), std::move(transfer)));
    }

    CancelResult cancel_transfer(std::uint32_t, std::uint32_t) override {
        return CancelResult::NotFound;
    }

    data_type in_response;
    std::vector<Submission> submissions;
};

std::shared_ptr<UsbDevice> make_iso_device(IsoTestHandler **out_handler) {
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
    auto handler = device->with_handler<IsoTestHandler>();
    *out_handler = handler.get();
    return device;
}

/**
 * @brief 单端点 Bulk IN 设备：记录设备模型收到的请求（验证 DCD 合成的 IN 长度）
 * @param out_handler 返回绑定的接口 handler
 * @return 设备对象
 */
std::shared_ptr<UsbDevice> make_bulk_in_device(IsoTestHandler **out_handler) {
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
    auto handler = device->with_handler<IsoTestHandler>();
    *out_handler = handler.get();
    return device;
}

struct IsoDcdFixture {
    IsoDcdFixture() {
        device = make_iso_device(&handler);
        gadget = std::make_unique<DcdGadget>(device, ops);
        ops.gadget = gadget.get();
        gadget->start(ec);
    }

    ~IsoDcdFixture() {
        gadget->stop();
    }

    void poll() {
        gadget->poll();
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
        gadget->post_setup(bytes.data());
        poll();
    }

    const IsoTestHandler::Submission *find_submission(std::uint8_t endpoint) const {
        for (const auto &submission: handler->submissions) {
            if (submission.request.endpoint == endpoint) {
                return &submission;
            }
        }
        return nullptr;
    }

    std::size_t count_submissions(std::uint8_t endpoint) const {
        return static_cast<std::size_t>(std::count_if(
                handler->submissions.begin(), handler->submissions.end(),
                [endpoint](const IsoTestHandler::Submission &submission) {
                    return submission.request.endpoint == endpoint;
                }));
    }

    std::shared_ptr<UsbDevice> device;
    IsoTestHandler *handler = nullptr;
    MockDcd ops;
    std::unique_ptr<DcdGadget> gadget;
    usbipdcpp::error_code ec;
};

struct DcdFixture {
    explicit DcdFixture(bool with_handler = true, bool two_alts = false,
                        DcdCapabilities caps = {}, DcdGadgetOptions options = {}) {
        device = make_pipe_device(with_handler, &pipe, two_alts);
        ops.caps = caps;
        gadget = std::make_unique<DcdGadget>(device, ops, options);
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

    /**
     * @brief 完成最近一次 OUT 传输（EP0 数据阶段或数据端点）
     * @param payload 主机写出的数据
     */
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

/**
 * @brief 验证传输层提供的 transfer 已带数据的测试 handler
 */
class PayloadStorageProbeHandler final : public AbstDeviceHandler {
public:
    using AbstDeviceHandler::AbstDeviceHandler;

    CancelResult cancel_transfer(std::uint32_t, std::uint32_t) override {
        return CancelResult::NotFound;
    }

    void receive_urb(const TransferRequest &request, TransferHandle transfer, UsbEndpoint,
                     error_code &ec) override {
        auto *op = transfer.get_operator();
        if (request.is_in()) {
            ++in_submissions;
            if (defer_in) {
                deferred_request = request;
                deferred_transfer = std::move(transfer);
                return;
            }
            if (write_data_directly) {
                auto *trx = GenericTransfer::from_handle(transfer.get());
                trx->data.assign(in_pattern.begin(), in_pattern.end());
                trx->actual_length = trx->data.size();
                responder->submit(TransferCompletion::with_transfer(
                        request.id, 0, static_cast<std::uint32_t>(trx->actual_length),
                        std::move(transfer)));
                return;
            }
            op->set_transfer_data(
                    transfer.get(), std::span<const std::uint8_t>(in_pattern),
                    request.transfer_buffer_length);
            const auto actual = static_cast<std::uint32_t>(op->get_actual_length(transfer.get()));
            responder->submit(TransferCompletion::with_transfer(
                    request.id, 0, actual, std::move(transfer)));
        }
        else {
            auto *trx = GenericTransfer::from_handle(transfer.get());
            const auto payload = trx->payload_span();
            out_data.assign(payload.begin(), payload.end());
            responder->submit(TransferCompletion::ok(
                    request.id, static_cast<std::uint32_t>(out_data.size())));
        }
    }

    /**
     * @brief 完成被 defer_in 拦住的那笔 IN；之后恢复立即完成
     */
    void finish_deferred() {
        if (!deferred_transfer) {
            return;
        }
        auto transfer = std::move(*deferred_transfer);
        deferred_transfer.reset();
        const auto request = *deferred_request;
        deferred_request.reset();
        auto *op = transfer.get_operator();
        op->set_transfer_data(transfer.get(), std::span<const std::uint8_t>(in_pattern),
                              request.transfer_buffer_length);
        const auto actual = static_cast<std::uint32_t>(op->get_actual_length(transfer.get()));
        responder->submit(TransferCompletion::with_transfer(
                request.id, 0, actual, std::move(transfer)));
    }

    std::vector<std::uint8_t> in_pattern = {0xDE, 0xAD, 0xBE, 0xEF};
    std::vector<std::uint8_t> out_data;
    bool defer_in = false;
    bool write_data_directly = false;
    std::uint64_t in_submissions = 0;
    std::optional<TransferRequest> deferred_request;
    std::optional<TransferHandle> deferred_transfer;
};

std::shared_ptr<UsbDevice> make_payload_probe_device(PayloadStorageProbeHandler **out_handler,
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
    auto handler = device->with_handler<PayloadStorageProbeHandler>();
    *out_handler = handler.get();
    return device;
}

struct PayloadProbeFixture {
    explicit PayloadProbeFixture(std::uint8_t attributes = 0x02) {
        device = make_payload_probe_device(&handler, attributes);
        gadget = std::make_unique<DcdGadget>(device, ops);
        ops.gadget = gadget.get();
        gadget->start(ec);
    }

    ~PayloadProbeFixture() {
        gadget->stop();
    }

    void poll() {
        gadget->poll();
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
        gadget->post_setup(bytes.data());
        poll();
    }

    std::shared_ptr<UsbDevice> device;
    PayloadStorageProbeHandler *handler = nullptr;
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

/**
 * @brief 只验证 OUT 请求长度提示：收到一笔 OUT 后用固定 hint 应答
 */
class HintOutInterface : public VirtualInterfaceHandler {
public:
    HintOutInterface(UsbInterface &intf, std::uint32_t hint) :
        VirtualInterfaceHandler(intf), hint_(hint) {
    }

    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t, std::uint32_t length,
                              TransferHandle transfer, std::error_code &ec) override {
        (void) transfer;
        (void) ec;
        auto completion = TransferCompletion::ok(seqnum, length);
        completion.next_out_transfer_length = hint_;
        responder->submit(std::move(completion));
    }

private:
    std::uint32_t hint_;
};

/**
 * @brief 只在第一笔 OUT 完成里带提示，之后不带：验证提示只作用于紧接的下一笔
 */
class HintOnceOutInterface : public VirtualInterfaceHandler {
public:
    HintOnceOutInterface(UsbInterface &intf, std::uint32_t hint) :
        VirtualInterfaceHandler(intf), hint_(hint) {
    }

    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t, std::uint32_t length,
                              TransferHandle transfer, std::error_code &ec) override {
        (void) transfer;
        (void) ec;
        auto completion = TransferCompletion::ok(seqnum, length);
        if (!sent_) {
            completion.next_out_transfer_length = hint_;
            sent_ = true;
        }
        responder->submit(std::move(completion));
    }

private:
    std::uint32_t hint_;
    bool sent_ = false;
};

/**
 * @brief 第一笔 OUT 带提示正常完成，之后的 OUT 回 EPIPE：验证错误完成会清掉提示
 */
class HintThenEpipeOutInterface : public VirtualInterfaceHandler {
public:
    HintThenEpipeOutInterface(UsbInterface &intf, std::uint32_t hint) :
        VirtualInterfaceHandler(intf), hint_(hint) {
    }

    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t, std::uint32_t length,
                              TransferHandle transfer, std::error_code &ec) override {
        (void) transfer;
        (void) ec;
        if (!sent_hint_) {
            auto completion = TransferCompletion::ok(seqnum, length);
            completion.next_out_transfer_length = hint_;
            sent_hint_ = true;
            responder->submit(std::move(completion));
            return;
        }
        responder->submit(TransferCompletion::with_status(
                seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE), 0));
    }

private:
    std::uint32_t hint_;
    bool sent_hint_ = false;
};

/**
 * @brief 等时 OUT：每帧完成后用固定 hint 应答，验证等时端点不接受长度提示
 */
class HintIsoOutInterface : public VirtualInterfaceHandler {
public:
    HintIsoOutInterface(UsbInterface &intf, std::uint32_t hint) :
        VirtualInterfaceHandler(intf), hint_(hint) {
    }

    void handle_isochronous_transfer(std::uint32_t seqnum, const UsbEndpoint &, std::uint32_t,
                                     std::uint32_t length, TransferHandle transfer, int, std::error_code &ec) override {
        (void) transfer;
        (void) ec;
        auto completion = TransferCompletion::ok(seqnum, length);
        completion.next_out_transfer_length = hint_;
        responder->submit(std::move(completion));
    }

private:
    std::uint32_t hint_;
};

/**
 * @brief 单接口、alt1 才有一个等时 OUT 端点的设备
 * @param hint OUT 完成时附带的长度提示
 * @return 设备对象
 */
std::shared_ptr<UsbDevice> make_iso_hint_device(std::uint32_t hint) {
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
    auto handler = device->with_handler<SimpleVirtualDeviceHandler>();
    handler->bind_interface<HintIsoOutInterface>(0, hint);
    (void) handler->setup_interface_handlers();
    return device;
}

std::uint16_t last_out_request_length(const MockDcd &ops) {
    const auto index = find_last_xfer(ops, 0x02, -1, static_cast<int>(XferKind::Data));
    return index == std::string::npos ? 0 : ops.xfers[index].length;
}

/**
 * @brief 单接口、一个 bulk OUT 端点的设备
 * @tparam Handler 接口 handler 类型，构造签名为 (UsbInterface&, std::uint32_t)
 * @param hint OUT 完成时附带的长度提示
 * @return 设备对象
 */
template <typename Handler>
std::shared_ptr<UsbDevice> make_hint_style_device(std::uint32_t hint) {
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
    auto handler = device->with_handler<SimpleVirtualDeviceHandler>();
    handler->bind_interface<Handler>(0, hint);
    (void) handler->setup_interface_handlers();
    return device;
}

void send_standard_setup(DcdGadget &gadget, std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                         std::uint16_t index, std::uint16_t length = 0) {
    SetupPacket setup{
            .request_type = request_type,
            .request = request,
            .value = value,
            .index = index,
            .length = length,
    };
    const auto bytes = setup.to_bytes();
    gadget.post_setup(bytes.data());
    gadget.poll();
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
    const auto out_index = find_last_xfer(fixture.ops, 0x02, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(out_index, std::string::npos);
    // 默认 OUT 请求一包（pipe 全速 MPS=64）：不依赖主机补 ZLP
    EXPECT_EQ(fixture.ops.xfers[out_index].length, 64u);
    EXPECT_EQ(count_xfers(fixture.ops, 0x81), 0u);
    EXPECT_TRUE(fixture.ops.halts.empty());
}

TEST(TestDcdGadget, OutRequestUsesHandlerHintWithFallback) {
    // 预算模式会把提示夹到预算；本用例验证的是非预算下的对齐/回退规则，
    // 夹紧语义由 DcdBufferBudgetClampsMaxOutLength 覆盖
    if (config::dcd_endpoint_bytes != 0) {
        GTEST_SKIP() << "预算模式改写长度提示，本用例只验证非预算行为";
    }
    // 设备模型在 OUT 完成里给出的下一笔长度提示：合法的按提示挂请求，
    // 非法/缺失回退到默认的一包
    auto run = [](std::uint32_t hint, std::uint16_t expected, DcdGadgetOptions options = {}) {
        auto device = make_hint_style_device<HintOutInterface>(hint);
        MockDcd ops;
        DcdGadget gadget(device, ops, options);
        ops.gadget = &gadget;
        usbipdcpp::error_code ec;
        gadget.start(ec);
        ASSERT_FALSE(ec);

        SetupPacket configure{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        const auto setup = configure.to_bytes();
        gadget.post_setup(setup.data());
        gadget.poll();

        // 还没有任何提示：第一笔按一包（MPS=64）
        ASSERT_EQ(last_out_request_length(ops), 64u);

        // 完成一笔 OUT，handler 带回 hint；DCD 用它挂下一笔
        ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x5A)));
        gadget.poll();
        EXPECT_EQ(last_out_request_length(ops), expected);

        gadget.stop();
    };

    run(128, 128);       // 合法的包长整数倍
    run(0xFFC0, 0xFFC0); // 单笔上限内、包长整数倍
    run(0, 64);          // 无提示
    run(100, 64);        // 不是包长整数倍
    run(0x20000, 65472); // 超过 16 位上限：截到 0xFFFF 后按 64 对齐

    // max_out_request_length：超过配置上限的提示按上限对齐（不是整个丢弃），
    // 0 表示完全忽略提示
    run(0xFFC0, 1024, DcdGadgetOptions{.max_out_request_length = 1024});
    run(2000, 960, DcdGadgetOptions{.max_out_request_length = 1000});
    run(0x20000, 65472, DcdGadgetOptions{.max_out_request_length = 0xFFFFFFFF});
    run(128, 64, DcdGadgetOptions{.max_out_request_length = 0});
}

TEST(TestDcdGadget, OutHintIsConsumedByOneRequest) {
    // 提示只描述紧接的下一笔：用完就清掉，后续 OUT 回到默认一包
    auto device = make_hint_style_device<HintOnceOutInterface>(128);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    send_standard_setup(gadget, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);

    ASSERT_EQ(last_out_request_length(ops), 64u);
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x11)));
    gadget.poll();
    ASSERT_EQ(last_out_request_length(ops), 128u);

    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(128, 0x22)));
    gadget.poll();
    EXPECT_EQ(last_out_request_length(ops), 64u);

    gadget.stop();
}

TEST(TestDcdGadget, OutHintClearedOnErrorCompletion) {
    // 带错误的完成（设备忙/EPIPE）不能把旧提示留到下一笔
    auto device = make_hint_style_device<HintThenEpipeOutInterface>(128);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    send_standard_setup(gadget, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);

    ASSERT_EQ(last_out_request_length(ops), 64u);
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x11)));
    gadget.poll();
    ASSERT_EQ(last_out_request_length(ops), 128u);

    // 第二笔 EPIPE：端点 halt，提示清零
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x22),
                                    static_cast<std::int32_t>(UrbStatusType::StatusEPIPE)));
    gadget.poll();
    EXPECT_TRUE(contains_halt(ops, 0x02));

    // 清 halt 后端点在重新挂请求时不能沿用出错前的 128
    send_standard_setup(gadget, 0x02, static_cast<std::uint8_t>(StandardRequest::ClearFeature), 0, 0x02);
    EXPECT_EQ(last_out_request_length(ops), 64u);

    gadget.stop();
}

TEST(TestDcdGadget, IsoOutIgnoresLengthHint) {
    // 等时端点固定一帧一包，设备模型给的提示不参与请求长度计算
    auto device = make_iso_hint_device(192);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    send_standard_setup(gadget, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);
    // 切到 alt1 才打开 ISO OUT 端点
    send_standard_setup(gadget, 0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0);

    ASSERT_EQ(last_out_request_length(ops), 64u);
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x33)));
    gadget.poll();
    EXPECT_EQ(last_out_request_length(ops), 64u);

    gadget.stop();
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

TEST(TestDcdGadget, CustomEventQueueCapacityIsHonored) {
    DcdFixture fixture(true, false, {}, DcdGadgetOptions{.event_queue_capacity = 4});
    ASSERT_FALSE(fixture.ec);

    // 容量 4、留一个空位：第 4 个事件必然溢出
    for (int i = 0; i < 4; ++i) {
        fixture.gadget->post_suspend();
    }
    EXPECT_TRUE(fixture.gadget->overflowed());

    fixture.poll();
    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, IsrNotifyRunsEvenWhenQueueOverflows) {
    std::atomic<int> notified{0};
    DcdGadgetOptions options{};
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
        fixture.gadget->post_suspend();
    }
    EXPECT_EQ(notified.load(std::memory_order_relaxed), 3);
    EXPECT_TRUE(fixture.gadget->overflowed());

    fixture.poll();
    EXPECT_TRUE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, PollReportsProgressAndPendingWork) {
    DcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    EXPECT_FALSE(fixture.gadget->has_pending_work());

    fixture.gadget->post_suspend();
    EXPECT_TRUE(fixture.gadget->has_pending_work());
    EXPECT_TRUE(fixture.gadget->poll());
    EXPECT_FALSE(fixture.gadget->has_pending_work());
    EXPECT_FALSE(fixture.gadget->poll());
}

TEST(TestDcdGadget, TaskNotifyRunsOnModelCompletion) {
    std::atomic<int> notified{0};
    DcdGadgetOptions options{};
    options.notify_task = [](void *context) noexcept {
        static_cast<std::atomic<int> *>(context)->fetch_add(1, std::memory_order_relaxed);
    };
    options.notify_context = &notified;

    DcdFixture fixture(true, false, {}, options);
    ASSERT_FALSE(fixture.ec);

    // SET_CONFIGURATION 的设备模型完成消息会让任务侧收到通知，任务才知道
    // 要再调一次 poll() 消费完成消息
    fixture.configure();
    EXPECT_GT(notified.load(std::memory_order_relaxed), 0);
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

TEST(TestDcdGadget, IsoInSubmitsOnePacketPerFrame) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_response = {1, 2, 3, 4};

    fixture.configure();

    // 等时 IN 每帧一个包：请求长度、包数、间隔都按端点描述符
    const auto *submission = fixture.find_submission(0x81);
    ASSERT_NE(submission, nullptr);
    EXPECT_EQ(submission->request.number_of_packets, 1u);
    EXPECT_EQ(submission->request.interval, 1u);
    EXPECT_EQ(submission->request.transfer_buffer_length, iso_packet_size);
    EXPECT_EQ(submission->request.transfer_flags, static_cast<std::uint32_t>(TransferFlag::URB_ISO_ASAP));
    ASSERT_EQ(submission->iso_descriptors.size(), 1u);
    EXPECT_EQ(submission->iso_descriptors[0].offset, 0u);
    EXPECT_EQ(submission->iso_descriptors[0].length, iso_packet_size);

    // 模型回了 4 字节，硬件只发这 4 字节，不能补齐也不能补 ZLP
    const auto index = find_last_xfer(fixture.ops, 0x81);
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].length, 4);
    EXPECT_EQ(fixture.ops.xfers[index].kind, XferKind::Data);
    EXPECT_EQ(fixture.ops.xfers[index].data, (std::vector<std::uint8_t>{1, 2, 3, 4}));
    EXPECT_EQ(count_xfers(fixture.ops, 0x81, 0), 0u);

    EXPECT_TRUE(fixture.ops.halts.empty());
    EXPECT_FALSE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, IsoInUsesTransferInternalBuffer) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_response = {1, 2, 3, 4};
    fixture.configure();

    // ISO handler 直接操作 transfer 内部缓冲和等时描述符
    const auto index = find_last_xfer(fixture.ops, 0x81);
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, (std::vector<std::uint8_t>{1, 2, 3, 4}));
}

TEST(TestDcdGadget, IsoInFullPacketDoesNotAppendZlp) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_response = {1, 2, 3, 4, 5, 6, 7, 8};

    fixture.configure();

    EXPECT_EQ(count_xfers(fixture.ops, 0x81, iso_packet_size), 1u);
    EXPECT_EQ(count_xfers(fixture.ops, 0x81, 0), 0u);

    // 这一帧完成后继续排下一帧；满包也不触发补零
    fixture.gadget->post_xfer_complete(0x81, iso_packet_size, 0);
    fixture.poll();

    EXPECT_EQ(count_xfers(fixture.ops, 0x81, 0), 0u);
    EXPECT_EQ(fixture.count_submissions(0x81), 2u);
}

TEST(TestDcdGadget, IsoOutSubmitsShortFrameWithDescriptor) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();
    ASSERT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), 1u);

    ASSERT_TRUE(fixture.ops.deliver_out({1, 2, 3}));
    fixture.poll();

    const auto *submission = fixture.find_submission(0x02);
    ASSERT_NE(submission, nullptr);
    EXPECT_EQ(submission->request.number_of_packets, 1u);
    EXPECT_EQ(submission->request.interval, 1u);
    EXPECT_EQ(submission->request.transfer_buffer_length, 3u);
    ASSERT_EQ(submission->iso_descriptors.size(), 1u);
    EXPECT_EQ(submission->iso_descriptors[0].length, iso_packet_size);
    EXPECT_EQ(submission->iso_descriptors[0].actual_length, 3u);
    EXPECT_EQ(submission->payload, (std::vector<std::uint8_t>{1, 2, 3}));

    // 模型收下这一帧后立刻再挂一帧
    EXPECT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), 2u);
    EXPECT_FALSE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, IsoOutEmptyPacketIsValidFrame) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    ASSERT_TRUE(fixture.ops.deliver_out({}));
    fixture.poll();

    const auto *submission = fixture.find_submission(0x02);
    ASSERT_NE(submission, nullptr);
    EXPECT_EQ(submission->request.number_of_packets, 1u);
    EXPECT_EQ(submission->request.transfer_buffer_length, 0u);
    ASSERT_EQ(submission->iso_descriptors.size(), 1u);
    EXPECT_EQ(submission->iso_descriptors[0].actual_length, 0u);
    EXPECT_TRUE(submission->payload.empty());
    EXPECT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), 2u);
}

TEST(TestDcdGadget, IsoHardwareErrorDropsFrameAndContinues) {
    IsoDcdFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto in_before = fixture.count_submissions(0x81);
    const auto out_before = count_xfers(fixture.ops, 0x02, iso_packet_size);

    fixture.gadget->post_xfer_complete(0x81, 0, static_cast<std::int32_t>(UrbStatusType::StatusEEOVERFLOW));
    fixture.gadget->post_xfer_complete(0x02, 0, static_cast<std::int32_t>(UrbStatusType::StatusEEOVERFLOW));
    fixture.poll();

    // 等时丢一帧不能升级成结束会话或 STALL 端点
    EXPECT_FALSE(fixture.gadget->stop_requested());
    EXPECT_TRUE(fixture.ops.halts.empty());
    EXPECT_EQ(fixture.count_submissions(0x81), in_before + 1);
    EXPECT_EQ(count_xfers(fixture.ops, 0x02, iso_packet_size), out_before + 1);
}

TEST(TestDcdGadget, IsoInEmptyFrameIsSentAsZeroLengthData) {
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
    EXPECT_FALSE(fixture.gadget->stop_requested());
}

TEST(TestDcdGadget, IsoEndpointOpenFailureStopsSession) {
    IsoTestHandler *handler = nullptr;
    auto device = make_iso_device(&handler);
    MockDcd ops;
    ops.open_ok = false;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    const auto bytes = setup.to_bytes();
    gadget.post_setup(bytes.data());
    gadget.poll();

    EXPECT_TRUE(gadget.stop_requested());
    EXPECT_TRUE(contains(ops.opened, 0x81) || contains(ops.opened, 0x02));
}

// ==================== 预算模式（USBIPDCPP_DCD_ENDPOINT_BYTES / DCD_CONTROL_BYTES） ====================

namespace {

/**
 * @brief 发送 SET_CONFIGURATION(1) 并 poll 一次
 * @param gadget DCD 设备
 */
void send_set_configuration(DcdGadget &gadget) {
    SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    const auto bytes = setup.to_bytes();
    gadget.post_setup(bytes.data());
    gadget.poll();
}

bool ep0_halted(const MockDcd &ops) {
    return std::any_of(ops.halts.begin(), ops.halts.end(), [](const auto &entry) {
        return entry.first == 0x00 && entry.second;
    });
}

} // namespace

TEST(TestDcdGadget, DcdBufferBudgetClampsInRequestLength) {
    if (config::dcd_endpoint_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_ENDPOINT_BYTES > 0）";
    }
    IsoTestHandler *handler = nullptr;
    auto device = make_bulk_in_device(&handler);
    MockDcd ops;
    DcdGadgetOptions options{};
    options.in_request_length = static_cast<std::uint32_t>(config::dcd_endpoint_bytes + 64);
    DcdGadget gadget(device, ops, options);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    send_set_configuration(gadget);
    // 预算是硬上限：IN 请求长度夹到预算，不是配置错误
    EXPECT_FALSE(gadget.stop_requested());
    const IsoTestHandler::Submission *submission = nullptr;
    for (const auto &candidate: handler->submissions) {
        if (candidate.request.endpoint == 0x81) {
            submission = &candidate;
            break;
        }
    }
    ASSERT_NE(submission, nullptr);
    EXPECT_EQ(submission->request.transfer_buffer_length, config::dcd_endpoint_bytes);
    gadget.stop();
}

TEST(TestDcdGadget, DcdBufferBudgetClampsMaxOutLength) {
    if (config::dcd_endpoint_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_ENDPOINT_BYTES > 0）";
    }
    // 设备模型给出超过预算的 OUT 提示：按预算夹紧（再按 MPS 对齐），不越界
    auto device = make_hint_style_device<HintOutInterface>(
            static_cast<std::uint32_t>(config::dcd_endpoint_bytes + 64));
    MockDcd ops;
    DcdGadgetOptions options{};
    options.max_out_request_length = static_cast<std::uint32_t>(config::dcd_endpoint_bytes + 64);
    DcdGadget gadget(device, ops, options);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    SetupPacket configure{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    const auto setup = configure.to_bytes();
    gadget.post_setup(setup.data());
    gadget.poll();
    ASSERT_EQ(last_out_request_length(ops), 64u);

    // 完成一笔 OUT，handler 带回超预算的 hint；DCD 夹到预算后挂下一笔
    ASSERT_TRUE(ops.deliver_out_for(0x02, std::vector<std::uint8_t>(64, 0x5A)));
    gadget.poll();
    EXPECT_FALSE(gadget.stop_requested());
    EXPECT_EQ(last_out_request_length(ops), config::dcd_endpoint_bytes);
    gadget.stop();
}

TEST(TestDcdGadget, DcdBufferBudgetRejectsPacketLargerThanBudget) {
    if (config::dcd_endpoint_bytes == 0 || config::dcd_endpoint_bytes >= 0xFFC0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_ENDPOINT_BYTES > 0 且远小于 16 位）";
    }
    // 单包 MPS 本身就超过预算：连一包都装不下，属于配置错误
    auto device = make_pipe_device(true, nullptr, false,
                                   static_cast<std::uint16_t>(config::dcd_endpoint_bytes + 64));
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    send_set_configuration(gadget);
    EXPECT_TRUE(gadget.stop_requested());
}

TEST(TestDcdGadget, DcdBufferBudgetAcceptsMatchingConfiguration) {
    if (config::dcd_endpoint_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_ENDPOINT_BYTES > 0）";
    }
    auto device = make_pipe_device();
    MockDcd ops;
    DcdGadgetOptions options{};
    options.in_request_length = static_cast<std::uint32_t>(config::dcd_endpoint_bytes);
    options.max_out_request_length = static_cast<std::uint32_t>(config::dcd_endpoint_bytes);
    DcdGadget gadget(device, ops, options);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    send_set_configuration(gadget);
    EXPECT_FALSE(gadget.stop_requested());
    EXPECT_FALSE(ops.opened.empty());
    gadget.stop();
}

TEST(TestDcdGadget, DcdBufferBudgetStallsOversizedControlOut) {
    if (config::dcd_control_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DCD_CONTROL_BYTES > 0）";
    }
    if (config::dcd_control_bytes >= 0xFFFF) {
        GTEST_SKIP() << "预算已覆盖 16 位 wLength 上限，没有超限长度可取";
    }
    auto device = make_pipe_device();
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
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
    gadget.post_setup(bytes.data());
    gadget.poll();

    EXPECT_TRUE(ep0_halted(ops));
    gadget.stop();
}

TEST(TestDcdGadget, InSendsDeviceDataFromTransferBuffer) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(TestDcdGadget, InShortResponseSendsOnlyActualLength) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    // 模型只回了 4 字节：DCD 只发实际长度，不把 64 字节请求缓冲整块发出去
    EXPECT_EQ(fixture.ops.xfers[index].length, 4);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(TestDcdGadget, InHandlerWritingInternalDataWorks) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->write_data_directly = true;
    fixture.configure();

    // HID/CDC/RNDIS 等现有 handler 直接写 GenericTransfer::data；DCD 必须
    // 从 transfer 内部缓冲取数据，不能改成只认外部端点缓冲
    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(TestDcdGadget, InCompletesMultipleRequests) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    // 手动完成两轮硬件 IN，让 DCD 连续重挂
    for (int i = 0; i < 2; ++i) {
        const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
        ASSERT_NE(index, std::string::npos);
        fixture.ops.gadget->post_xfer_complete(0x81, fixture.ops.xfers[index].length, 0);
        fixture.poll();
    }
    EXPECT_GE(fixture.handler->in_submissions, 3u);
}

TEST(TestDcdGadget, DeferredInCompletionSendsData) {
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

TEST(TestDcdGadget, InZeroLengthResponseProducesZlp) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.handler->in_pattern.clear();
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Zlp));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].length, 0);
    EXPECT_TRUE(fixture.ops.xfers[index].data.empty());
}

TEST(TestDcdGadget, InterruptInSendsDeviceData) {
    PayloadProbeFixture fixture(static_cast<std::uint8_t>(EndpointAttributes::Interrupt));
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const auto index = find_last_xfer(fixture.ops, 0x81, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(fixture.ops.xfers[index].data, fixture.handler->in_pattern);
}

TEST(TestDcdGadget, OutDataReachesDeviceHandler) {
    PayloadProbeFixture fixture;
    ASSERT_FALSE(fixture.ec);
    fixture.configure();

    const std::vector<std::uint8_t> payload = {0x10, 0x20, 0x30};
    ASSERT_TRUE(fixture.ops.deliver_out(payload));
    fixture.poll();
    EXPECT_EQ(fixture.handler->out_data, payload);
}
