// ECM 数据接口数据面测试：bulk OUT 收帧（backend 消费 / 挂起取帧）、
// bulk IN 发帧（消息模式一帧一请求）。控制面（描述符、CDC 请求）不在本文件

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

#include "test_utils.h"

#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/device/EcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/network_backends/NetworkBackend.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

// 记录收到的帧的测试后端
struct StubBackend : NetworkBackend {
    void send_frame(const std::uint8_t *data, std::size_t size) override {
        frames.emplace_back(data, data + size);
    }
    std::vector<data_type> frames;
};

// 不消费主机帧的子类：OUT 挂起走 take_frame（无 backend 且 on_frame_received
// 返回 false 时通道挂起）
class HangingEcmHandler : public EcmDataInterfaceHandler {
public:
    using EcmDataInterfaceHandler::EcmDataInterfaceHandler;
    bool on_frame_received(data_type &&frame) override {
        return false;
    }
};

// 最小可用的 ECM 数据接口（CDC Data 类）+ handler
struct EcmTestEnv {
    // 传输分配器：必须声明在 stub 之前（成员逆序析构，op 后死）——
    // submits 里的 RetSubmit 持 TransferHandle，析构时要用 op 释放
    GenericTransferOperator op;
    StubBackend backend;
    UsbInterface intf{.interface_class = 0x0A, .interface_subclass = 0x00, .interface_protocol = 0x00};
    EcmDataInterfaceHandler handler{intf, &backend};
    CaptureResponder stub;
    usbipdcpp::error_code ec;

    EcmTestEnv() : handler(intf, &backend) {
        handler.on_new_connection(stub, ec);
    }
};

constexpr std::uint8_t EP_IN = 0x81;
constexpr std::uint8_t EP_OUT = 0x02;

} // namespace

TEST(TestEcmDataHandler, OutFrameDeliveredToBackendAndAcked) {
    // 有 backend：主机 OUT 帧直接交给网络侧消费并立即应答
    EcmTestEnv env;

    const data_type frame = {0xAA, 0xBB, 0x00, 0x01, 0x02, 0x03, 0x00, 0x11, 0x22, 0x33,
                             0x44, 0x55, 0x08, 0x00, 0x01, 0x02, 0x03, 0x04};
    env.handler.handle_bulk_transfer(1, UsbEndpoint{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64},
                                     0, frame.size(), make_transfer(env.op, UsbIpDirection::Out, frame.size(), {}, frame),
                                     env.ec);
    ASSERT_FALSE(env.ec);

    ASSERT_EQ(env.backend.frames.size(), 1u);
    EXPECT_EQ(env.backend.frames[0], frame);

    ASSERT_EQ(env.stub.submits.size(), 1u);
    EXPECT_EQ(env.stub.submits[0].id, 1u);
    EXPECT_EQ(env.stub.submits[0].status, 0u);
    EXPECT_EQ(env.stub.submits[0].actual_length, frame.size());
}

TEST(TestEcmDataHandler, OutFrameHangsUntilTakeFrame) {
    // 无消费方（子类 on_frame_received 返回 false）：OUT 挂起（NAK 背压），
    // 业务线程 take_frame 取走时应答
    GenericTransferOperator op; // 先于 stub 声明（TransferHandle 析构要用它）
    UsbInterface intf{.interface_class = 0x0A, .interface_subclass = 0x00, .interface_protocol = 0x00};
    HangingEcmHandler handler(intf, nullptr);
    CaptureResponder stub;
    usbipdcpp::error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    const data_type frame = {'h', 'i', 0, 1, 2, 3};

    std::optional<OutMessageChannel::Message> taken;
    std::thread reader([&]() { taken = handler.take_frame(2000); });
    handler.handle_bulk_transfer(1, UsbEndpoint{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64},
                                 0, frame.size(), make_transfer(op, UsbIpDirection::Out, frame.size(), {}, frame),
                                 ec);
    ASSERT_FALSE(ec);
    reader.join();

    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->ep, EP_OUT);
    EXPECT_EQ(taken->data, frame);

    ASSERT_EQ(stub.submits.size(), 1u);
    EXPECT_EQ(stub.submits[0].id, 1u);
    EXPECT_EQ(stub.submits[0].status, 0u);
    EXPECT_EQ(stub.submits[0].actual_length, frame.size());
}

TEST(TestEcmDataHandler, InRequestServesSentFrame) {
    // send_frame 推一帧 → 主机 bulk IN 请求取走（消息模式：一个 URB 恰好一帧）
    EcmTestEnv env;

    const data_type frame = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05};
    EXPECT_EQ(env.handler.send_frame(frame), frame.size());

    env.handler.handle_bulk_transfer(2, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, frame.size(), make_transfer(env.op, UsbIpDirection::In, frame.size()),
                                     env.ec);
    ASSERT_FALSE(env.ec);

    ASSERT_EQ(env.stub.submits.size(), 1u);
    EXPECT_EQ(env.stub.submits[0].id, 2u);
    EXPECT_EQ(env.stub.submits[0].status, 0u);
    EXPECT_EQ(env.stub.submits[0].actual_length, frame.size());
    EXPECT_EQ(ret_submit_data(env.stub.submits[0]), frame);
}

TEST(TestEcmDataHandler, InRequestHangsThenSendFrameServesIt) {
    // 主机 IN 请求先挂起（无帧），send_frame 推入时直接应答
    EcmTestEnv env;

    env.handler.handle_bulk_transfer(3, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, 8, make_transfer(env.op, UsbIpDirection::In, 8),
                                     env.ec);
    ASSERT_FALSE(env.ec);
    EXPECT_TRUE(env.stub.submits.empty()); // 挂起未应答

    const data_type frame = {9, 8, 7, 6};
    env.handler.send_frame(frame);
    ASSERT_EQ(env.stub.submits.size(), 1u);
    EXPECT_EQ(env.stub.submits[0].id, 3u);
    EXPECT_EQ(env.stub.submits[0].actual_length, frame.size()); // 帧比请求短：短包结束
    EXPECT_EQ(ret_submit_data(env.stub.submits[0]), frame);
}

TEST(TestEcmDataHandler, UnlinkPendingInRequest) {
    // 挂起的 IN 请求被 UNLINK 取消：回 RET_UNLINK(-ECONNRESET)，且不再发
    // RET_SUBMIT（请求已从队列移除）
    EcmTestEnv env;

    env.handler.handle_bulk_transfer(1, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, 8, make_transfer(env.op, UsbIpDirection::In, 8),
                                     env.ec);
    ASSERT_FALSE(env.ec);
    EXPECT_TRUE(env.stub.submits.empty());

    EXPECT_TRUE(env.handler.cancel_pending_urb(1));
    // 同步取消不再产生完成；取消应答由传输适配器负责
    EXPECT_TRUE(env.stub.submits.empty());
}

TEST(TestEcmDataHandler, UnlinkPendingOutRequest) {
    // 挂起的 OUT 请求（无消费方）被 UNLINK 取消：回 RET_UNLINK(-ECONNRESET)
    GenericTransferOperator op; // 先于 stub 声明（TransferHandle 析构要用它）
    UsbInterface intf{.interface_class = 0x0A, .interface_subclass = 0x00, .interface_protocol = 0x00};
    HangingEcmHandler handler(intf, nullptr);
    CaptureResponder stub;
    usbipdcpp::error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    const data_type frame = {1, 2, 3};
    handler.handle_bulk_transfer(1, UsbEndpoint{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64},
                                 0, frame.size(), make_transfer(op, UsbIpDirection::Out, frame.size(), {}, frame),
                                 ec);
    ASSERT_FALSE(ec);
    EXPECT_TRUE(stub.submits.empty()); // 挂起未应答

    EXPECT_TRUE(handler.cancel_pending_urb(1));
    // 同步取消不再产生完成；取消应答由传输适配器负责
    EXPECT_TRUE(stub.submits.empty());
}

TEST(TestEcmDataHandler, TxBufferDropsOldestOverLimit) {
    // 发帧缓冲超上限丢最旧（网络数据可丢，TCP 重传兜底）：上限 2 时发 3 帧，
    // 第 1 帧被丢，主机 IN 请求只能取到后两帧
    EcmTestEnv env;
    env.handler.set_tx_max_pending(2);

    env.handler.send_frame(data_type{1, 1, 1});
    env.handler.send_frame(data_type{2, 2, 2});
    env.handler.send_frame(data_type{3, 3, 3}); // 挤掉第 1 帧

    env.handler.handle_bulk_transfer(1, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, 8, make_transfer(env.op, UsbIpDirection::In, 8),
                                     env.ec);
    env.handler.handle_bulk_transfer(2, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, 8, make_transfer(env.op, UsbIpDirection::In, 8),
                                     env.ec);
    ASSERT_FALSE(env.ec);

    ASSERT_EQ(env.stub.submits.size(), 2u);
    EXPECT_EQ(ret_submit_data(env.stub.submits[0]), (data_type{2, 2, 2}));
    EXPECT_EQ(ret_submit_data(env.stub.submits[1]), (data_type{3, 3, 3}));

    // 第三个 IN 请求挂起（缓冲已空）
    env.handler.handle_bulk_transfer(3, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, 8, make_transfer(env.op, UsbIpDirection::In, 8),
                                     env.ec);
    EXPECT_EQ(env.stub.submits.size(), 2u);
}

TEST(TestEcmDataHandler, FrameLongerThanInRequestTruncated) {
    // 帧比主机 IN 请求长：消息模式按请求长度截断应答（整条消息被消费，
    // 剩余部分丢弃——主机 usbnet 请求一般 ≥ MTU，短请求属异常主机）
    EcmTestEnv env;

    env.handler.send_frame(data_type{1, 2, 3, 4, 5, 6});
    env.handler.handle_bulk_transfer(1, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, 4, make_transfer(env.op, UsbIpDirection::In, 4),
                                     env.ec);
    ASSERT_FALSE(env.ec);

    ASSERT_EQ(env.stub.submits.size(), 1u);
    EXPECT_EQ(env.stub.submits[0].actual_length, 4u);
    EXPECT_EQ(ret_submit_data(env.stub.submits[0]), (data_type{1, 2, 3, 4}));
}

TEST(TestEcmDataHandler, SendFrameAfterDisconnectDropsData) {
    // 断连后 send_frame 返回 0（头文件契约：断连返回 0），数据被通道丢弃
    //（断连拒绝入队）；重连后从干净缓冲开始，无残留
    EcmTestEnv env;
    std::error_code disc_ec;
    env.handler.on_disconnection(disc_ec);

    EXPECT_EQ(env.handler.send_frame(data_type{1, 2, 3}), 0u);
    EXPECT_TRUE(env.stub.submits.empty());

    // 重连后 IN 请求挂起（缓冲为空，无残留数据）
    std::error_code conn_ec;
    env.handler.on_new_connection(env.stub, conn_ec);
    env.handler.handle_bulk_transfer(1, UsbEndpoint{.address = EP_IN, .attributes = 0x02, .max_packet_size = 64},
                                     0, 8, make_transfer(env.op, UsbIpDirection::In, 8),
                                     env.ec);
    ASSERT_FALSE(env.ec);
    EXPECT_TRUE(env.stub.submits.empty()); // 挂起未应答
}

namespace {

/// 可从"网络侧"主动发帧的测试后端（send_to_host 是 protected，派生类暴露）
struct ProbeBackend : NetworkBackend {
    void send_frame(const std::uint8_t *, std::size_t) override {}
    void push_from_network(const std::uint8_t *data, std::size_t size) {
        send_to_host(data, size);
    }
};

} // namespace

TEST(TestEcmDataHandler, DestructorClearsBackendCallback) {
    // backend 生命周期可能比 handler 长：handler 析构必须清除回调，否则
    // 后端再发帧会调用捕获已销毁 this 的 std::function（use-after-free）
    ProbeBackend backend;
    UsbInterface intf{.interface_class = 0x0A, .interface_subclass = 0x00, .interface_protocol = 0x00};
    {
        EcmDataInterfaceHandler handler(intf, &backend);
        const std::uint8_t frame[] = {1, 2, 3};
        backend.push_from_network(frame, sizeof(frame));
        EXPECT_EQ(backend.tx_frames(), 1u);
    }
    const std::uint8_t frame[] = {4, 5, 6};
    backend.push_from_network(frame, sizeof(frame));
    EXPECT_EQ(backend.tx_frames(), 1u); // 回调已清除，不再调用 handler
}

TEST(TestEcmDataHandler, SetSendToHostConcurrentWithSendIsSafe) {
    // 后端收帧线程可能正在执行回调，handler 同时析构/重建回调：注入与调用
    // 必须互斥（TSan 下跑本用例能抓到裸 std::function 的竞争）
    ProbeBackend backend;
    std::atomic<int> calls{0};
    auto make_cb = [&calls] {
        return [&calls](const std::uint8_t *, std::size_t) { calls.fetch_add(1); };
    };
    backend.set_send_to_host(make_cb());

    std::atomic<bool> stop{false};
    std::thread sender([&] {
        const std::uint8_t frame[] = {1, 2, 3};
        while (!stop.load()) {
            backend.push_from_network(frame, sizeof(frame));
        }
    });

    for (int i = 0; i < 2000; i++) {
        backend.set_send_to_host({});
        backend.set_send_to_host(make_cb());
    }

    stop = true;
    sender.join();
    backend.set_send_to_host({});
    const auto before = calls.load();
    const std::uint8_t frame[] = {4};
    backend.push_from_network(frame, sizeof(frame));
    EXPECT_EQ(calls.load(), before); // 清空后不再回调
}

// ==================== 跨传输重组（DCD/raw-gadget 单包交付） ====================

namespace {

data_type make_ecm_frame(std::size_t size) {
    data_type frame(size);
    for (std::size_t i = 0; i < size; ++i) {
        frame[i] = static_cast<std::uint8_t>(i * 13 + 7);
    }
    return frame;
}

void send_ecm_chunk(EcmTestEnv &env, std::uint32_t seqnum, const data_type &chunk, std::uint32_t flags = 0) {
    env.handler.handle_bulk_transfer(seqnum,
                                     UsbEndpoint{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64}, flags,
                                     chunk.size(),
                                     make_transfer(env.op, UsbIpDirection::Out, chunk.size(), {}, chunk), env.ec);
    ASSERT_FALSE(env.ec);
}

// 0x40 = TransferFlag::URB_ZERO_PACKET：USB/IP 主机用 ZLP 结束整包长度的 URB
constexpr std::uint32_t URB_ZERO_PACKET_FLAG = 0x40;

} // namespace

TEST(TestEcmDataHandler, OutFrameSplitAcrossPacketsDeliveredAsOne) {
    EcmTestEnv env;
    const auto frame = make_ecm_frame(150);

    send_ecm_chunk(env, 1, data_type(frame.begin(), frame.begin() + 64));
    EXPECT_TRUE(env.backend.frames.empty());
    send_ecm_chunk(env, 2, data_type(frame.begin() + 64, frame.begin() + 128));
    EXPECT_TRUE(env.backend.frames.empty());
    send_ecm_chunk(env, 3, data_type(frame.begin() + 128, frame.end()));

    ASSERT_EQ(env.backend.frames.size(), 1u);
    EXPECT_EQ(env.backend.frames[0], frame);
    // 中间包立即应答；最后一包用本包长度应答（不是整帧长度）
    ASSERT_EQ(env.stub.submits.size(), 3u);
    EXPECT_EQ(env.stub.submits[0].id, 1u);
    EXPECT_EQ(env.stub.submits[0].actual_length, 64u);
    EXPECT_EQ(env.stub.submits[1].id, 2u);
    EXPECT_EQ(env.stub.submits[1].actual_length, 64u);
    EXPECT_EQ(env.stub.submits[2].id, 3u);
    EXPECT_EQ(env.stub.submits[2].actual_length, 22u);
}

TEST(TestEcmDataHandler, OutExactMultipleEndedByZlp) {
    EcmTestEnv env;
    const auto frame = make_ecm_frame(128);

    send_ecm_chunk(env, 1, data_type(frame.begin(), frame.begin() + 64));
    send_ecm_chunk(env, 2, data_type(frame.begin() + 64, frame.end()));
    EXPECT_TRUE(env.backend.frames.empty());

    // ZLP：0 长度传输结束一帧
    send_ecm_chunk(env, 3, {});

    ASSERT_EQ(env.backend.frames.size(), 1u);
    EXPECT_EQ(env.backend.frames[0], frame);
    ASSERT_EQ(env.stub.submits.size(), 3u);
    EXPECT_EQ(env.stub.submits[2].id, 3u);
    EXPECT_EQ(env.stub.submits[2].actual_length, 0u);
}

TEST(TestEcmDataHandler, OutExactMultipleWithZeroPacketFlagDeliveredImmediately) {
    // USB/IP 交付整 URB：长度是 MPS 整数倍，但主机设置了 URB_ZERO_PACKET
    EcmTestEnv env;
    const auto frame = make_ecm_frame(64);

    send_ecm_chunk(env, 1, frame, URB_ZERO_PACKET_FLAG);

    ASSERT_EQ(env.backend.frames.size(), 1u);
    EXPECT_EQ(env.backend.frames[0], frame);
    ASSERT_EQ(env.stub.submits.size(), 1u);
    EXPECT_EQ(env.stub.submits[0].id, 1u);
    EXPECT_EQ(env.stub.submits[0].actual_length, 64u);
}

TEST(TestEcmDataHandler, OutWholeUrbFrameDelivered) {
    // USB/IP 整 URB：长度不是 MPS 整数倍，最后一包必然是短包
    EcmTestEnv env;
    const auto frame = make_ecm_frame(150);

    send_ecm_chunk(env, 1, frame);

    ASSERT_EQ(env.backend.frames.size(), 1u);
    EXPECT_EQ(env.backend.frames[0], frame);
}

TEST(TestEcmDataHandler, OutSplitFrameHangsUntilTakeFrame) {
    GenericTransferOperator op;
    UsbInterface intf{.interface_class = 0x0A, .interface_subclass = 0x00, .interface_protocol = 0x00};
    HangingEcmHandler handler(intf, nullptr);
    CaptureResponder stub;
    usbipdcpp::error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    const auto frame = make_ecm_frame(150);
    const UsbEndpoint ep{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64};
    auto send = [&](std::uint32_t seqnum, const data_type &chunk) {
        handler.handle_bulk_transfer(seqnum, ep, 0, chunk.size(),
                                     make_transfer(op, UsbIpDirection::Out, chunk.size(), {}, chunk), ec);
        ASSERT_FALSE(ec);
    };

    send(1, data_type(frame.begin(), frame.begin() + 64));
    send(2, data_type(frame.begin() + 64, frame.begin() + 128));
    EXPECT_EQ(stub.submits.size(), 2u); // 中间包已应答

    send(3, data_type(frame.begin() + 128, frame.end()));
    EXPECT_EQ(stub.submits.size(), 2u); // 最后一包挂起，等消费方

    auto taken = handler.try_take_frame();
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->ep, EP_OUT);
    EXPECT_EQ(taken->data, frame);

    ASSERT_EQ(stub.submits.size(), 3u);
    EXPECT_EQ(stub.submits[2].id, 3u);
    EXPECT_EQ(stub.submits[2].actual_length, 22u); // 应答最后一笔的实际长度
    // 挂起帧由通道在取走时统一应答，不带下一笔长度提示（后续传输的应答
    // 会重新带上）；这里锁定当前契约，避免通道悄悄改变应答内容
    EXPECT_EQ(stub.submits[2].next_out_transfer_length, 0u);
}

TEST(TestEcmDataHandler, OutAckCarriesLargeRequestHint) {
    // 以太网帧由短包/ZLP 结束，设备侧可以在应答里要求传输层下一笔按大缓冲
    // 预挂（DCD/raw-gadget 默认一包一笔，否则整帧被拆成 MPS 次完成事件）
    EcmTestEnv env;
    const auto frame = make_ecm_frame(150);
    const UsbEndpoint ep{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64};

    auto send = [&](std::uint32_t seqnum, const data_type &chunk) {
        env.handler.handle_bulk_transfer(seqnum, ep, 0, chunk.size(),
                                         make_transfer(env.op, UsbIpDirection::Out, chunk.size(), {}, chunk),
                                         env.ec);
        ASSERT_FALSE(env.ec);
    };

    send(1, data_type(frame.begin(), frame.begin() + 64)); // 中间包
    ASSERT_EQ(env.stub.submits.size(), 1u);
    EXPECT_EQ(env.stub.submits[0].next_out_transfer_length, 4096u);

    send(2, data_type(frame.begin() + 64, frame.end())); // 短包收尾，交给后端
    ASSERT_EQ(env.backend.frames.size(), 1u);
    ASSERT_EQ(env.stub.submits.size(), 2u);
    EXPECT_EQ(env.stub.submits[1].next_out_transfer_length, 4096u);
}

TEST(TestEcmDataHandler, OutEmptyZlpWithoutFrameIsAckedAndIgnored) {
    EcmTestEnv env;
    send_ecm_chunk(env, 1, {});

    EXPECT_TRUE(env.backend.frames.empty());
    ASSERT_EQ(env.stub.submits.size(), 1u);
    EXPECT_EQ(env.stub.submits[0].id, 1u);
    EXPECT_EQ(env.stub.submits[0].actual_length, 0u);
    // 空 ZLP 也是帧边界，后续照常按大缓冲预取
    EXPECT_EQ(env.stub.submits[0].next_out_transfer_length, 4096u);
}

TEST(TestEcmDataHandler, OutPartialFrameDroppedOnDisconnection) {
    EcmTestEnv env;
    const auto first = make_ecm_frame(64);
    send_ecm_chunk(env, 1, first); // 半帧，留在重组缓冲
    EXPECT_TRUE(env.backend.frames.empty());

    usbipdcpp::error_code disc_ec;
    env.handler.on_disconnection(disc_ec);
    ASSERT_FALSE(disc_ec);

    CaptureResponder stub2;
    env.handler.on_new_connection(stub2, env.ec);
    ASSERT_FALSE(env.ec);

    const auto second = make_ecm_frame(10);
    send_ecm_chunk(env, 2, second);

    // 新帧不能带上上一会话的半帧
    ASSERT_EQ(env.backend.frames.size(), 1u);
    EXPECT_EQ(env.backend.frames[0], second);
}

TEST(TestEcmDataHandler, OutRxMaxPendingFullRepliesEpipe) {
    GenericTransferOperator op;
    UsbInterface intf{.interface_class = 0x0A, .interface_subclass = 0x00, .interface_protocol = 0x00};
    HangingEcmHandler handler(intf, nullptr);
    CaptureResponder stub;
    usbipdcpp::error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);
    handler.set_rx_max_pending(1);

    const UsbEndpoint ep{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64};
    auto send = [&](std::uint32_t seqnum, const data_type &frame) {
        handler.handle_bulk_transfer(seqnum, ep, 0, frame.size(),
                                     make_transfer(op, UsbIpDirection::Out, frame.size(), {}, frame), ec);
        ASSERT_FALSE(ec);
    };

    send(1, make_ecm_frame(10)); // 入队，未应答
    EXPECT_TRUE(stub.submits.empty());

    send(2, make_ecm_frame(20)); // 队列满：EPIPE
    ASSERT_EQ(stub.submits.size(), 1u);
    EXPECT_EQ(stub.submits[0].id, 2u);
    EXPECT_EQ(stub.submits[0].status, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE));
    EXPECT_EQ(stub.submits[0].next_out_transfer_length, 0u); // 失败时不预取
}

TEST(TestEcmDataHandler, OutCancelPendingFinalChunk) {
    GenericTransferOperator op;
    UsbInterface intf{.interface_class = 0x0A, .interface_subclass = 0x00, .interface_protocol = 0x00};
    HangingEcmHandler handler(intf, nullptr);
    CaptureResponder stub;
    usbipdcpp::error_code ec;
    handler.on_new_connection(stub, ec);
    ASSERT_FALSE(ec);

    const UsbEndpoint ep{.address = EP_OUT, .attributes = 0x02, .max_packet_size = 64};
    auto send = [&](std::uint32_t seqnum, const data_type &chunk) {
        handler.handle_bulk_transfer(seqnum, ep, 0, chunk.size(),
                                     make_transfer(op, UsbIpDirection::Out, chunk.size(), {}, chunk), ec);
        ASSERT_FALSE(ec);
    };

    send(1, make_ecm_frame(64)); // 中间包，已应答
    send(2, make_ecm_frame(10)); // 最后一包，挂起
    EXPECT_EQ(stub.submits.size(), 1u);

    EXPECT_TRUE(handler.cancel_pending_urb(2));
    EXPECT_FALSE(handler.try_take_frame().has_value());
    EXPECT_EQ(stub.submits.size(), 1u); // 取消不应答，由设备级统一提交
}
