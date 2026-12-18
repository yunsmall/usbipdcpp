// 回环传输的契约测试：不经过 socket/线格式，直接验证 URB 提交、完成回调、
// 取消、端点不存在、停止后拒绝提交，以及 span 载荷的边界。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "usbipdcpp/core/handler/UrbExecutor.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/transport/loopback/Connection.h"

using namespace usbipdcpp;
using namespace usbipdcpp::loopback;

namespace {

struct RecordedSubmission {
    TransferRequest request;
    data_type payload;
    std::vector<IsoPacketDescriptor> iso_descriptors;
};

/// 最小设备 handler：记录提交，按需同步完成、挂起等待取消或返回致命错误
class LoopbackTestHandler : public UrbExecutor {
public:
    using UrbExecutor::UrbExecutor;

    enum class CancelMode {
        Sync,
        Pending,
    };

    std::error_code do_start(TransferResponder &, IsoPacing) override {
        if (fail_start) {
            return make_error_code(ErrorType::INTERNAL_ERROR);
        }
        return {};
    }

    std::error_code do_stop() override {
        disconnected = true;
        return {};
    }

    /// 模拟设备侧请求停止：走真实的 responder 回调路径
    void request_stop() {
        responder->stop_transfer();
    }

    error_code receive_urb(const TransferRequest &request, TransferHandle transfer, UsbEndpoint) override {
        if (fail_receive) {
            return make_error_code(ErrorType::INTERNAL_ERROR);
        }

        auto *op = transfer.get_operator();
        const auto actual = op->get_actual_length(transfer.get());
        const auto buffer = op->transfer_buffer(transfer.get());
        const auto offset = op->payload_offset(transfer.get(), actual);
        const auto length = std::min<std::size_t>(actual, buffer.size() - offset);
        data_type payload(reinterpret_cast<const std::uint8_t *>(buffer.data() + offset),
                          reinterpret_cast<const std::uint8_t *>(buffer.data() + offset) + length);
        const auto payload_size = payload.size();

        std::vector<IsoPacketDescriptor> iso(static_cast<std::size_t>(request.iso_packet_count()));
        for (std::size_t i = 0; i < iso.size(); ++i) {
            iso[i] = op->get_iso_descriptor(transfer.get(), static_cast<int>(i));
        }

        {
            std::lock_guard lock(mutex);
            submissions.push_back(RecordedSubmission{
                    .request = request,
                    .payload = std::move(payload),
                    .iso_descriptors = std::move(iso),
            });
            if (!auto_complete) {
                pending.push_back(request.id);
                return {};
            }
        }

        if (request.is_in()) {
            const auto actual_in = op->set_transfer_data(
                    transfer.get(), in_response, request.transfer_buffer_length);
            if (complete_iso) {
                for (int i = 0; i < request.iso_packet_count(); ++i) {
                    op->set_iso_descriptor(transfer.get(), i,
                                           IsoPacketDescriptor{
                                                   .offset = static_cast<std::uint32_t>(i),
                                                   .length = 2,
                                                   .actual_length = 1,
                                                   .status = 0,
                                           });
                }
                responder->submit(TransferCompletion::with_transfer(
                        request.id, 0, static_cast<std::uint32_t>(actual_in),
                        static_cast<std::uint32_t>(request.iso_packet_count()), std::move(transfer)));
            }
            else {
                responder->submit(TransferCompletion::ok_with_transfer(
                        request.id, static_cast<std::uint32_t>(actual_in), std::move(transfer)));
            }
        }
        else {
            responder->submit(TransferCompletion::ok(request.id, static_cast<std::uint32_t>(payload_size)));
        }
        return {};
    }

    CancelResult cancel_transfer(std::uint32_t transfer_id, std::uint32_t cancel_token) override {
        std::lock_guard lock(mutex);
        auto it = std::find(pending.begin(), pending.end(), transfer_id);
        if (it == pending.end()) {
            return CancelResult::NotFound;
        }
        pending.erase(it);
        if (cancel_mode == CancelMode::Pending) {
            TransferCompletion completion = TransferCompletion::with_status(
                    transfer_id, static_cast<std::uint32_t>(UrbStatusType::StatusECONNRESET));
            completion.cancel_token = cancel_token;
            responder->submit(std::move(completion));
            return CancelResult::CancelPending;
        }
        return CancelResult::Cancelled;
    }

    /// 从测试线程异步完成一笔 IN 请求（模拟设备后台线程）
    void complete_in(std::uint32_t id, const TransferRequest &request) {
        auto *op = transfer_operator();
        void *raw = op->alloc_transfer_handle(request);
        TransferHandle transfer(raw, op);
        responder->submit(TransferCompletion::ok_with_transfer(id, 0, std::move(transfer)));
    }

    std::vector<RecordedSubmission> submissions;
    std::vector<std::uint32_t> pending;
    std::mutex mutex;
    bool auto_complete = true;
    bool fail_start = false;
    bool fail_receive = false;
    bool complete_iso = false;
    CancelMode cancel_mode = CancelMode::Sync;
    std::atomic<bool> disconnected{false};
    data_type in_response;
};

std::shared_ptr<UsbDevice> make_test_device() {
    UsbInterface intf{};
    intf.interface_class = 0xFF;
    intf.endpoints = {{
            UsbEndpoint{.address = 0x81, .attributes = 0x02, .max_packet_size = 64, .interval = 0},
            UsbEndpoint{.address = 0x02, .attributes = 0x02, .max_packet_size = 64, .interval = 0},
    }};
    return UsbDevice::make("1-1", 0x1234, 0x5678, {intf}, 1, 1, 0, {}, UsbSpeed::High);
}

/// 收集完成回调（可能来自测试线程或后台线程）
struct CompletionSink {
    void push(TransferCompletion &&completion) {
        std::lock_guard lock(mutex);
        completions.push_back(std::move(completion));
    }

    std::vector<TransferCompletion> completions;
    std::mutex mutex;
};

void use_sink(Connection &connection, CompletionSink &sink) {
    connection.set_completion_handler([&sink](TransferCompletion &&completion) {
        sink.push(std::move(completion));
    });
}

TransferRequest make_request(std::uint32_t id, std::uint8_t endpoint, std::uint32_t length) {
    TransferRequest request;
    request.id = id;
    request.endpoint = endpoint;
    request.transfer_buffer_length = length;
    return request;
}

} // namespace

TEST(LoopbackConnection, StartStopAndRestart) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec;
    EXPECT_FALSE(connection.is_started());
    ec = connection.start();
    EXPECT_FALSE(ec);
    EXPECT_TRUE(connection.is_started());

    connection.stop();
    EXPECT_FALSE(connection.is_started());

    // 重连：stop 后可以再次 start
    ec = connection.start();
    EXPECT_FALSE(ec);
    EXPECT_TRUE(connection.is_started());
    connection.stop();
}

TEST(LoopbackConnection, OutTransferDeliversPayloadAndCompletion) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    const data_type payload = {1, 2, 3, 4};
    auto request = make_request(7, 0x02, static_cast<std::uint32_t>(payload.size()));
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>(
            reinterpret_cast<const std::byte *>(payload.data()), payload.size())));

    ASSERT_EQ(handler->submissions.size(), 1u);
    EXPECT_EQ(handler->submissions[0].payload, payload);
    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].id, 7u);
    EXPECT_EQ(sink.completions[0].status, 0u);
    EXPECT_EQ(sink.completions[0].actual_length, payload.size());
    connection.stop();
}

TEST(LoopbackConnection, InTransferCompletionCarriesData) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->in_response = {0xAA, 0xBB, 0xCC};
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    auto request = make_request(9, 0x81, 8);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));

    ASSERT_EQ(sink.completions.size(), 1u);
    data_type received;
    std::error_code read_ec;
    EXPECT_EQ(read_completion_data(sink.completions[0], received, read_ec), 3u);
    EXPECT_FALSE(read_ec);
    EXPECT_EQ(received, handler->in_response);
    connection.stop();
}

TEST(LoopbackConnection, UnknownEndpointReportsEnoent) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    auto request = make_request(3, 0x83, 4);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));
    EXPECT_TRUE(handler->submissions.empty());
    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].status, static_cast<std::uint32_t>(UrbStatusType::StatusENOENT));
    connection.stop();
}

TEST(LoopbackConnection, CancelPendingAndUnknown) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->auto_complete = false;
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    auto request = make_request(11, 0x81, 8);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));
    ASSERT_EQ(handler->pending.size(), 1u);

    EXPECT_EQ(connection.cancel(11), CancelResult::Cancelled);
    EXPECT_TRUE(handler->pending.empty());
    EXPECT_TRUE(sink.completions.empty());
    EXPECT_EQ(connection.cancel(999), CancelResult::NotFound);
    connection.stop();
}

TEST(LoopbackConnection, SubmitAfterStopIsRejected) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);
    connection.stop();

    auto request = make_request(1, 0x02, 0);
    auto submit_ec = connection.submit_urb(request, std::span<const std::byte>{});
    EXPECT_EQ(submit_ec, make_error_code(ErrorType::INVALID_ARG));
    EXPECT_TRUE(sink.completions.empty());
}

TEST(LoopbackConnection, StopTransferSetsFlag) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);
    EXPECT_FALSE(connection.stop_requested());

    handler->request_stop();
    EXPECT_TRUE(connection.stop_requested());
    connection.stop();

    // 再次 start 会清除上一次的停止标志
    error_code restart_ec;
    restart_ec = connection.start();
    ASSERT_FALSE(restart_ec);
    EXPECT_FALSE(connection.stop_requested());
    connection.stop();
}

TEST(LoopbackConnection, MultipleSubmitsKeepIds) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);
    for (std::uint32_t id = 1; id <= 3; ++id) {
        auto request = make_request(id, 0x02, 0);
        EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));
    }
    ASSERT_EQ(sink.completions.size(), 3u);
    for (std::uint32_t i = 0; i < 3; ++i) {
        EXPECT_EQ(sink.completions[i].id, i + 1);
    }
    connection.stop();
}

TEST(LoopbackConnection, CompletionFromBackgroundThread) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->auto_complete = false;
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    auto request = make_request(21, 0x81, 0);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));

    std::thread worker([&handler] {
        handler->complete_in(21, handler->submissions[0].request);
    });
    worker.join();

    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].id, 21u);
    connection.stop();
}

TEST(LoopbackConnection, RejectsMissingDeviceOrHandler) {
    Connection null_connection(nullptr);
    error_code ec = null_connection.start();
    EXPECT_EQ(ec, make_error_code(ErrorType::INVALID_ARG));

    auto device = make_test_device();
    Connection missing_handler(device);
    ec.clear();
    ec = missing_handler.start();
    EXPECT_EQ(ec, make_error_code(ErrorType::INVALID_ARG));
    EXPECT_FALSE(missing_handler.is_started());
}

TEST(LoopbackConnection, StartFailurePropagatesAndCanRetry) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->fail_start = true;
    device->handler = handler;
    Connection connection(device);

    error_code ec = connection.start();
    EXPECT_EQ(ec, make_error_code(ErrorType::INTERNAL_ERROR));
    EXPECT_FALSE(connection.is_started());

    handler->fail_start = false;
    ec.clear();
    ec = connection.start();
    EXPECT_FALSE(ec);
    EXPECT_TRUE(connection.is_started());
    connection.stop();
}

TEST(LoopbackConnection, HandlerFatalErrorPropagatesWithoutCompletion) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->fail_receive = true;
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    auto request = make_request(31, 0x02, 0);
    auto submit_ec = connection.submit_urb(request, std::span<const std::byte>{});
    EXPECT_EQ(submit_ec, make_error_code(ErrorType::INTERNAL_ERROR));
    EXPECT_TRUE(handler->submissions.empty());
    EXPECT_TRUE(sink.completions.empty());
    connection.stop();
}

TEST(LoopbackConnection, UnknownEndpointStillCompletes) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    const data_type payload = {1, 2, 3};
    auto request = make_request(32, 0x83, payload.size());
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>(
                                                    reinterpret_cast<const std::byte *>(payload.data()),
                                                    payload.size())));
    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].status, static_cast<std::uint32_t>(UrbStatusType::StatusENOENT));
    connection.stop();
}

TEST(LoopbackConnection, CancelBeforeStartAndAfterStop) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    EXPECT_EQ(connection.cancel(1), CancelResult::NotFound);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);
    connection.stop();
    EXPECT_EQ(connection.cancel(1), CancelResult::NotFound);
}

TEST(LoopbackConnection, CancelPendingDeliversCompletionWithToken) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->auto_complete = false;
    handler->cancel_mode = LoopbackTestHandler::CancelMode::Pending;
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    auto request = make_request(41, 0x81, 8);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));
    EXPECT_EQ(connection.cancel(41, 0x5A5A), CancelResult::CancelPending);
    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].id, 41u);
    EXPECT_EQ(sink.completions[0].cancel_token, 0x5A5Au);
    EXPECT_EQ(sink.completions[0].status, static_cast<std::uint32_t>(UrbStatusType::StatusECONNRESET));
    connection.stop();
}

TEST(LoopbackConnection, ControlTransferCarriesSetupAndData) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->in_response = {0x12, 0x01, 0x00, 0x02};
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    TransferRequest request = make_request(51, 0x80, 4);
    request.setup = SetupPacket{
            .request_type = 0x80,
            .request = 0x06,
            .value = 0x0100,
            .index = 0,
            .length = 4,
    };
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));

    ASSERT_EQ(handler->submissions.size(), 1u);
    EXPECT_EQ(handler->submissions[0].request.setup, request.setup);
    ASSERT_EQ(sink.completions.size(), 1u);
    data_type data;
    std::error_code read_ec;
    EXPECT_EQ(read_completion_data(sink.completions[0], data, read_ec), 4u);
    EXPECT_EQ(data, handler->in_response);
    connection.stop();
}

TEST(LoopbackConnection, ShortOutPayloadUsesActualLength) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    const data_type payload = {0xDE, 0xAD, 0xBE};
    auto request = make_request(52, 0x02, 8); // 声明 8 字节，实际只有 3
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>(
            reinterpret_cast<const std::byte *>(payload.data()), payload.size())));
    ASSERT_EQ(handler->submissions.size(), 1u);
    EXPECT_EQ(handler->submissions[0].payload, payload);
    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].actual_length, 3u);
    connection.stop();
}

TEST(LoopbackConnection, ZeroLengthInStillCarriesTransfer) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    auto request = make_request(53, 0x81, 4);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));
    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].actual_length, 0u);
    EXPECT_TRUE(static_cast<bool>(sink.completions[0].transfer));

    data_type data;
    std::error_code read_ec;
    EXPECT_EQ(read_completion_data(sink.completions[0], data, read_ec), 0u);
    EXPECT_TRUE(data.empty());
    connection.stop();
}

TEST(LoopbackConnection, IsoTransferRoundTripsDescriptors) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->in_response = {0x11, 0x22};
    handler->complete_iso = true;
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);

    const std::vector<IsoPacketDescriptor> iso_in = {
            {.offset = 0, .length = 2, .actual_length = 2, .status = 0},
            {.offset = 2, .length = 2, .actual_length = 2, .status = 0},
    };
    auto request = make_request(54, 0x81, 4);
    request.number_of_packets = 2;
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}, iso_in));
    ASSERT_EQ(handler->submissions.size(), 1u);
    EXPECT_EQ(handler->submissions[0].iso_descriptors, iso_in);

    ASSERT_EQ(sink.completions.size(), 1u);
    EXPECT_EQ(sink.completions[0].number_of_packets, 2u);
    data_type data;
    std::vector<IsoPacketDescriptor> iso_out;
    std::error_code read_ec;
    EXPECT_EQ(read_completion_data(sink.completions[0], data, &iso_out, read_ec), 2u);
    EXPECT_EQ(data, handler->in_response);
    ASSERT_EQ(iso_out.size(), 2u);
    EXPECT_EQ(iso_out[0].offset, 0u);
    EXPECT_EQ(iso_out[1].offset, 1u);
    connection.stop();
}

TEST(LoopbackConnection, NoCompletionHandlerDropsCompletion) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->in_response = {1, 2};
    device->handler = handler;
    Connection connection(device);

    error_code ec = connection.start();
    ASSERT_FALSE(ec);
    auto request = make_request(55, 0x81, 2);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));
    EXPECT_EQ(handler->submissions.size(), 1u);
    connection.stop();
}

TEST(LoopbackConnection, ReadCompletionDataOnEmptyCompletion) {
    TransferCompletion completion;
    data_type data = {0xFF};
    std::error_code ec;
    EXPECT_EQ(read_completion_data(completion, data, ec), 0u);
    EXPECT_EQ(data, data_type{0xFF});
    EXPECT_TRUE(completion_buffer_view(completion).empty());
}

TEST(LoopbackConnection, CompletionBufferViewReferencesTransferBuffer) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    handler->in_response = {1, 2, 3, 4};
    device->handler = handler;
    Connection connection(device);
    CompletionSink sink;
    use_sink(connection, sink);

    ASSERT_FALSE(connection.start());
    auto request = make_request(56, 0x81, 4);
    EXPECT_FALSE(connection.submit_urb(request, std::span<const std::byte>{}));
    ASSERT_EQ(sink.completions.size(), 1u);

    auto &completion = sink.completions[0];
    const auto view = completion_buffer_view(completion);
    ASSERT_TRUE(static_cast<bool>(completion.transfer));
    auto *op = completion.transfer.get_operator();
    ASSERT_NE(op, nullptr);
    const auto buffer = op->transfer_buffer(completion.transfer.get());
    EXPECT_EQ(view.data(), reinterpret_cast<const std::uint8_t *>(buffer.data()));
    EXPECT_EQ(view.size(), buffer.size());
    EXPECT_EQ(std::vector<std::uint8_t>(view.begin(), view.end()), handler->in_response);

    completion.transfer.reset();
    EXPECT_TRUE(completion_buffer_view(completion).empty());
    connection.stop();
}

TEST(LoopbackConnection, DestructorStopsSession) {
    auto device = make_test_device();
    auto handler = std::make_shared<LoopbackTestHandler>(*device);
    device->handler = handler;
    {
        Connection connection(device);
        error_code ec = connection.start();
        ASSERT_FALSE(ec);
    }
    EXPECT_TRUE(handler->disconnected.load());
}
