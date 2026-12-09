#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <thread>
#include <vector>

#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/CompletionData.h"
#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/utils/RingBuffer.h"
#include "usbipdcpp/device/InChannel.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

/// 记录应答：IN 数据通过真实的 TransferOperator 读出，与各传输适配器一致
class CollectingResponder final : public TransferResponder {
public:
    struct Sent {
        std::uint32_t seqnum;
        std::uint32_t length;
        data_type data;
    };

    std::vector<Sent> sent;

    void submit(TransferCompletion &&completion) override {
        data_type payload;
        if (completion.transfer) {
            std::error_code ec;
            read_completion_data(completion, payload, ec);
        }
        sent.push_back({completion.id, static_cast<std::uint32_t>(payload.size()), std::move(payload)});
    }

    void stop_transfer() override {
    }
};

/// 真实 InMessageChannel + 应答观察：测试直接打真实实现，不再复制通道逻辑
class MessageChannelUnderTest : public InMessageChannel {
public:
    MessageChannelUnderTest() {
        on_new_connection(&responder);
    }

    CollectingResponder responder;
    /// 应答记录（引用 responder 的容器，测试直接读）
    std::vector<CollectingResponder::Sent> &sent = responder.sent;
};

/// 真实 InByteStreamChannel + 应答观察
class ByteStreamChannelUnderTest : public InByteStreamChannel {
public:
    ByteStreamChannelUnderTest() {
        on_new_connection(&responder);
    }

    CollectingResponder responder;
    std::vector<CollectingResponder::Sent> &sent = responder.sent;
};

// 构造一个传输句柄（op 为进程级单例：队列中残留请求的 handle 可能在测试结束、
// channel 析构时才销毁，静态 op 保证它始终有效，不依赖局部变量生命周期）
struct TransferMaker {
    static inline GenericTransferOperator op;  // 无状态，多线程并发 free 安全
    TransferHandle make() {
        return TransferHandle(new GenericTransfer{}, &op);
    }
};

} // namespace

TEST(TestInChannel, RequestPendsThenPushAnswers) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 无数据：请求挂起
    channel.on_in_request(0x81, 10, 8, maker.make());
    EXPECT_TRUE(channel.sent.empty());

    // 数据到达：匹配挂起请求并应答
    channel.push(data_type{1, 2, 3, 4, 5});
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 10u);
    EXPECT_EQ(channel.sent[0].length, 5u);
    EXPECT_EQ(channel.sent[0].data, (data_type{1, 2, 3, 4, 5}));
}

TEST(TestInChannel, BufferedDataServedImmediately) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    channel.push(data_type{0xAA, 0xBB});
    channel.on_in_request(0x81, 20, 8, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 20u);
    EXPECT_EQ(channel.sent[0].data, (data_type{0xAA, 0xBB}));
}

TEST(TestInChannel, MessageTruncatedToRequestLength) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    channel.push(data_type{1, 2, 3, 4, 5});
    channel.on_in_request(0x81, 30, 3, maker.make()); // 请求只要 3 字节

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].length, 3u);
    EXPECT_EQ(channel.sent[0].data, (data_type{1, 2, 3}));
    EXPECT_EQ(channel.size(), 0u); // 整条消费，剩余丢弃（消息语义）
}

TEST(TestInChannel, SameEndpointFifoOrder) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 同端点两个请求先后挂起，数据逐条到达：先到的请求先应答
    channel.on_in_request(0x81, 1, 8, maker.make());
    channel.on_in_request(0x81, 2, 8, maker.make());
    channel.push(data_type{0x01});
    channel.push(data_type{0x02});

    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    EXPECT_EQ(channel.sent[1].seqnum, 2u);
}

TEST(TestInChannel, PendingRequestBlocksLaterBufferedRequest) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 同端点已有挂起请求时，即使缓冲有数据新请求也必须排队（FIFO）
    channel.on_in_request(0x81, 1, 8, maker.make());
    channel.push(data_type{0x01});       // 应答请求 1
    channel.push(data_type{0x02});       // 无挂起请求了，入缓冲
    channel.on_in_request(0x81, 2, 8, maker.make()); // 缓冲有数据 → 立即应答

    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    EXPECT_EQ(channel.sent[1].seqnum, 2u);
    EXPECT_EQ(channel.sent[1].data, (data_type{0x02}));
}

TEST(TestInChannel, MaxPendingDropsOldest) {
    MessageChannelUnderTest channel;
    channel.set_max_pending_messages(2);
    TransferMaker maker;

    // 无请求时推入 3 条：第 1 条被丢（保持最新消息语义）
    channel.push(data_type{0x01});
    channel.push(data_type{0x02});
    channel.push(data_type{0x03});

    channel.on_in_request(0x81, 40, 8, maker.make());
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].data, (data_type{0x02}));
}

TEST(TestInChannel, PullProducesDataOnRequest) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;
    int pull_calls = 0;

    // pull 模型：请求到达且无缓冲数据时，回调现场生成数据
    channel.set_pull_callback([&pull_calls](std::uint32_t) {
        ++pull_calls;
        return data_type{0x42};
    });
    channel.on_in_request(0x81, 50, 8, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 50u);
    EXPECT_EQ(channel.sent[0].data, (data_type{0x42}));
    EXPECT_EQ(channel.sent[0].length, 1u);
    EXPECT_EQ(pull_calls, 1);
}

TEST(TestInChannel, PullDataTruncatedToRequestLength) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;

    // pull 生成 10 字节，请求只要 4：本次发 4，剩余 6 留在字节流缓冲
    channel.set_pull_callback([](std::uint32_t) { return data_type{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}; });
    channel.on_in_request(0x81, 51, 4, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].length, 4u);
    EXPECT_EQ(channel.sent[0].data, (data_type{1, 2, 3, 4}));
    EXPECT_EQ(channel.size(), 6u);
}

TEST(TestInChannel, PullNotCalledWhenSameEndpointHasPending) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;
    int pull_calls = 0;

    // pull 返回空（无数据可现场生成）
    channel.set_pull_callback([&pull_calls](std::uint32_t) {
        ++pull_calls;
        return data_type{};
    });

    // 请求 A：pull 被调但无数据 → 请求挂起
    channel.on_in_request(0x81, 1, 8, maker.make());
    EXPECT_EQ(pull_calls, 1);
    // 同端点请求 B 到达：同端点已有挂起，不应再调 pull
    channel.on_in_request(0x81, 2, 8, maker.make());
    EXPECT_EQ(pull_calls, 1);
    // 不同端点请求 C：可以调 pull
    channel.on_in_request(0x82, 3, 8, maker.make());
    EXPECT_EQ(pull_calls, 2);
    // A 仍是挂起状态（pull 空数据未消费请求）
    EXPECT_TRUE(channel.sent.empty());
}

TEST(TestInChannel, ByteStreamPullPrefersCurrentRequest) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;

    // pull 生成 10 字节，请求只要 4：本次请求发满 4，剩余 6 留在缓冲
    channel.set_pull_callback([](std::uint32_t) { return data_type{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}; });
    channel.on_in_request(0x81, 70, 4, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 70u);
    EXPECT_EQ(channel.sent[0].length, 4u);
    EXPECT_EQ(channel.size(), 6u);

    // 后续请求消费剩余部分
    channel.on_in_request(0x81, 71, 8, maker.make());
    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[1].length, 6u);
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, ByteStreamPullAllSentWhenFits) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;

    // pull 数据 ≤ 请求长度：全部发走，缓冲不残留
    channel.set_pull_callback([](std::uint32_t) { return data_type{1, 2, 3}; });
    channel.on_in_request(0x81, 72, 8, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].length, 3u);
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, ByteStreamChannelLifecycle) {
    // 真实字节流通道：实例化 + 连接生命周期 + 写读，不触发 session 使用
    // （完整挂起-应答路径由端到端测试覆盖）
    InByteStreamChannel channel;

    channel.set_capacity(1024);
    EXPECT_EQ(channel.capacity(), 1024u);
    EXPECT_EQ(channel.size(), 0u);

    // 初始断连：write_nb 直接拒绝
    const std::uint8_t data[] = {1, 2, 3};
    EXPECT_EQ(channel.write_nb(data, 3), 0u);

    // 连接后可写，查询正确
    channel.on_new_connection();
    EXPECT_EQ(channel.write_nb(data, 3), 3u);
    EXPECT_EQ(channel.size(), 3u);
    EXPECT_EQ(channel.available(), 1021u);

    // 断连清空缓冲
    channel.on_disconnection();
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, EmptyMessagePushed) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 空消息：应答 0 字节（与主机请求语义一致，请求被消费）
    channel.push(data_type{});
    channel.on_in_request(0x81, 60, 8, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 60u);
    EXPECT_EQ(channel.sent[0].length, 0u);
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, MultipleEndpointsIndependentFifo) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 0x81 两个请求、0x82 一个请求：同端点各自 FIFO
    channel.on_in_request(0x81, 1, 8, maker.make());
    channel.on_in_request(0x82, 2, 8, maker.make());
    channel.on_in_request(0x81, 3, 8, maker.make());
    channel.push(data_type{0x01});
    channel.push(data_type{0x02});
    channel.push(data_type{0x03});

    ASSERT_EQ(channel.sent.size(), 3u);
    // 0x81 的两个请求必须按 1 → 3 顺序（可能被 0x82 的请求穿插，但互相不乱序）
    std::vector<std::uint32_t> order;
    for (auto &s: channel.sent) {
        if (s.seqnum == 1 || s.seqnum == 3) {
            order.push_back(s.seqnum);
        }
    }
    ASSERT_EQ(order.size(), 2u);
    EXPECT_EQ(order[0], 1u);
    EXPECT_EQ(order[1], 3u);
    // 0x82 的请求也被应答
    bool ep82_served = false;
    for (auto &s: channel.sent) {
        ep82_served |= (s.seqnum == 2);
    }
    EXPECT_TRUE(ep82_served);
}

TEST(TestInChannel, ManyPendingRequestsServedInOrder) {
    if (config::in_requests_per_endpoint != 0 && config::in_requests_per_endpoint < 10) {
        GTEST_SKIP() << "固定请求槽位小于本用例的 10 个挂起请求";
    }
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 10 个请求全部挂起，再逐条 push：必须按入队顺序全部应答
    for (std::uint32_t i = 1; i <= 10; i++) {
        channel.on_in_request(0x81, i, 8, maker.make());
    }
    for (int i = 1; i <= 10; i++) {
        channel.push(data_type{static_cast<std::uint8_t>(i)});
    }

    ASSERT_EQ(channel.sent.size(), 10u);
    for (std::uint32_t i = 0; i < 10; i++) {
        EXPECT_EQ(channel.sent[i].seqnum, i + 1);
        EXPECT_EQ(channel.sent[i].data, (data_type{static_cast<std::uint8_t>(i + 1)}));
    }
}

TEST(TestInChannel, ByteStreamShardingAcrossRequests) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;

    // 写入 100 字节，请求 64 → 答 64 剩 36；再请求 → 答 36（分片语义）
    data_type payload(100, 0xAB);
    channel.write(payload.data(), payload.size());
    channel.on_in_request(0x81, 1, 64, maker.make());
    channel.on_in_request(0x81, 2, 64, maker.make());

    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    EXPECT_EQ(channel.sent[0].length, 64u);
    EXPECT_EQ(channel.sent[1].seqnum, 2u);
    EXPECT_EQ(channel.sent[1].length, 36u);
}

TEST(TestInChannel, LengthZeroRequestDoesNotConsumeStreamData) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;

    // 字节流模式：length=0 的请求应答 0 字节，缓冲数据保留给后续请求
    data_type payload(10, 0xAB);
    channel.write(payload.data(), payload.size());
    channel.on_in_request(0x81, 1, 0, maker.make());
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].length, 0u);
    EXPECT_NE(channel.size(), 0u); // 缓冲数据未被消费

    channel.on_in_request(0x81, 2, 64, maker.make());
    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[1].length, 10u);
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, LengthZeroRequestConsumesOneMessage) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 消息模式：length=0 的请求应答 0 字节，但仍消费一条消息（消息语义）
    channel.push(data_type{1, 2, 3, 4, 5});
    channel.on_in_request(0x81, 1, 0, maker.make());
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].length, 0u);
    EXPECT_EQ(channel.size(), 0u); // 消息被消费

    channel.push(data_type{0x07});
    channel.on_in_request(0x81, 2, 8, maker.make());
    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[1].data, (data_type{0x07}));
}

TEST(TestInChannel, RequestsOutnumberMessages) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    // 3 个请求挂起，只来 1 条消息：应答 1 个，其余继续挂起
    channel.on_in_request(0x81, 1, 8, maker.make());
    channel.on_in_request(0x81, 2, 8, maker.make());
    channel.on_in_request(0x81, 3, 8, maker.make());
    channel.push(data_type{0x01});

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    // 剩余请求可被后续数据应答
    channel.push(data_type{0x02});
    channel.push(data_type{0x03});
    ASSERT_EQ(channel.sent.size(), 3u);
    EXPECT_EQ(channel.sent[1].seqnum, 2u);
    EXPECT_EQ(channel.sent[2].seqnum, 3u);
}

TEST(TestInChannel, PullNotCalledWhenBufferHasData) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;
    int pull_calls = 0;

    // 缓冲有数据时请求直接应答，不调 pull（pull 只在缓冲空时兜底）
    channel.set_pull_callback([&pull_calls](std::uint32_t) {
        ++pull_calls;
        return data_type{0x42};
    });
    const std::uint8_t byte = 0x01;
    ASSERT_EQ(channel.write_nb(&byte, 1), 1u);
    channel.on_in_request(0x81, 1, 8, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].data, (data_type{0x01}));
    EXPECT_EQ(pull_calls, 0);
}

TEST(TestInChannel, DoubleDisconnectionIdempotent) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    channel.on_in_request(0x81, 1, 8, maker.make());
    channel.on_disconnection();
    channel.on_disconnection(); // 重复断连幂等，不崩溃不清错东西

    EXPECT_FALSE(channel.cancel_pending(1));
    EXPECT_EQ(channel.size(), 0u);
    channel.on_new_connection();
    channel.on_in_request(0x81, 2, 8, maker.make());
    channel.push(data_type{0x01});
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 2u);
}

TEST(TestInChannel, ByteStreamHangingRequestServedByWrite) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;

    // 请求先挂起，数据后到：write 匹配挂起请求
    channel.on_in_request(0x81, 1, 64, maker.make());
    data_type payload(10, 0xCD);
    channel.write(payload.data(), payload.size());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    EXPECT_EQ(channel.sent[0].length, 10u);
}

TEST(TestInChannel, CancelPendingRequest) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    channel.on_in_request(0x81, 60, 8, maker.make());
    channel.on_in_request(0x82, 61, 8, maker.make());

    EXPECT_TRUE(channel.cancel_pending(60));
    EXPECT_FALSE(channel.cancel_pending(60)); // 已取消
    EXPECT_FALSE(channel.cancel_pending(999));

    // 剩一个请求仍可被应答
    channel.push(data_type{0x01});
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 61u);
}

TEST(TestInChannel, DisconnectionClearsEverything) {
    MessageChannelUnderTest channel;
    TransferMaker maker;

    channel.on_in_request(0x81, 70, 8, maker.make());
    channel.push(data_type{0x01});
    ASSERT_EQ(channel.sent.size(), 1u);

    channel.on_disconnection();
    // 队列与缓冲清空
    EXPECT_FALSE(channel.cancel_pending(70));
    EXPECT_EQ(channel.size(), 0u);
    // 断连后 push 不再匹配（无挂起请求，数据入缓冲但不发送）
    channel.push(data_type{0x02});
    EXPECT_EQ(channel.sent.size(), 1u);

    // 重新连接：缓冲清空，恢复可用（请求挂起后可正常应答）
    channel.on_new_connection();
    EXPECT_EQ(channel.size(), 0u);
    channel.on_in_request(0x81, 71, 8, maker.make());
    channel.push(data_type{0x03});
    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[1].seqnum, 71u);
    EXPECT_EQ(channel.sent[1].data, (data_type{0x03}));
}

// ===== 并发场景：请求侧（receiver 线程）与数据侧（业务线程）竞争 =====

TEST(TestInChannel, ConcurrentPushAndRequestsNoLostRequests) {
    constexpr int kRequests = 500;

    // maker 必须先于 channel 声明（后析构）：队列里可能残留挂起的 transfer，
    // channel 析构时还要用它释放；op 无状态且 delete 线程安全，可跨线程共享
    TransferMaker maker;
    MessageChannelUnderTest channel;

    // 请求线程：连续发 IN 请求（模拟 session receiver 线程）
    std::thread requester([&]() {
        for (int i = 0; i < kRequests; i++) {
            channel.on_in_request(0x81, static_cast<std::uint32_t>(i), 8, maker.make());
        }
    });
    // 数据线程：连续推入消息（模拟业务线程）
    std::thread pusher([&]() {
        for (int i = 0; i < kRequests; i++) {
            channel.push(data_type{static_cast<std::uint8_t>(i)});
        }
    });
    requester.join();
    pusher.join();

    // 线程退出先后不定：请求线程可能晚于数据线程结束，最后一批请求可能挂起
    // 等数据。为挂起的请求补数据，验证「数据持续供给时请求不丢、不重复」
    std::vector<int> counts(kRequests, 0);
    for (auto &s: channel.sent) {
        ASSERT_LT(s.seqnum, kRequests);
        counts[s.seqnum]++;
    }
    for (int i = 0; i < kRequests; i++) {
        if (counts[i] == 0) {
            channel.push(data_type{static_cast<std::uint8_t>(i)});
            counts[i] = 1;
        }
    }

    // 每个请求恰好应答一次（组件不得丢请求、不得重复应答）
    ASSERT_EQ(channel.sent.size(), kRequests);
    for (int i = 0; i < kRequests; i++) {
        EXPECT_EQ(counts[i], 1) << "seqnum " << i;
    }
}

TEST(TestInChannel, ConcurrentByteStreamWriteAndRequests) {
    constexpr int kRequests = 200;
    constexpr std::size_t kBytesPerWrite = 10;

    // maker 必须先于 channel 声明（后析构），理由同 ConcurrentPushAndRequestsNoLostRequests
    TransferMaker maker;
    ByteStreamChannelUnderTest channel;

    std::thread requester([&]() {
        for (int i = 0; i < kRequests; i++) {
            channel.on_in_request(0x81, static_cast<std::uint32_t>(i), 64, maker.make());
        }
    });
    std::thread writer([&]() {
        for (int i = 0; i < kRequests; i++) {
            data_type payload(kBytesPerWrite, static_cast<std::uint8_t>(i));
            channel.write(payload.data(), payload.size());
        }
    });
    requester.join();
    writer.join();

    // 线程退出先后不定：尾部请求可能挂起等数据。补写数据后验证：
    // 请求不丢、字节流总量守恒（写入 2000 字节全部被消费，缓冲清空）
    std::vector<int> counts(kRequests, 0);
    std::size_t total_sent = 0;
    for (auto &s: channel.sent) {
        ASSERT_LT(s.seqnum, kRequests);
        counts[s.seqnum]++;
        total_sent += s.length;
    }
    // 补充写入后每个请求恰好应答一次
    std::size_t topped_up = 0;
    for (int i = 0; i < kRequests; i++) {
        if (counts[i] == 0) {
            data_type payload(kBytesPerWrite, static_cast<std::uint8_t>(i));
            channel.write(payload.data(), payload.size());
            counts[i] = 1;
            topped_up++;
        }
    }
    ASSERT_EQ(channel.sent.size(), kRequests);
    for (int i = 0; i < kRequests; i++) {
        EXPECT_EQ(counts[i], 1) << "seqnum " << i;
    }
    // 数据守恒：sent 总字节 + 缓冲剩余 == 总写入（原始 + 补写）。
    // 注意补写的数据可能部分滞留缓冲（补写时队列已空），不能断言缓冲清空
    std::size_t total_sent_after = 0;
    for (auto &s: channel.sent) {
        total_sent_after += s.length;
    }
    std::size_t total_written = kRequests * kBytesPerWrite + topped_up * kBytesPerWrite;
    EXPECT_EQ(total_sent_after + channel.size(), total_written);
}

TEST(TestInChannel, ConcurrentDisconnectAndPushNoCrash) {
    MessageChannelUnderTest channel;

    std::atomic<bool> running{true};
    std::thread pusher([&]() {
        while (running) {
            channel.push(data_type{0x01});
        }
    });
    std::thread disconnecter([&]() {
        for (int i = 0; i < 200; i++) {
            channel.on_disconnection();
            channel.on_new_connection();
        }
    });
    disconnecter.join();
    running = false;
    pusher.join();
    // 不崩溃即可；断连后请求不会被应答（数据只进缓冲）
    EXPECT_LE(channel.sent.size(), 1u);
}

TEST(TestInChannel, ConcurrentRequestsAndDisconnect) {
    // maker 必须先于 channel 声明（后析构），理由同 ConcurrentPushAndRequestsNoLostRequests
    TransferMaker maker;
    MessageChannelUnderTest channel;

    std::atomic<bool> running{true};
    std::thread requester([&]() {
        std::uint32_t i = 0;
        while (running) {
            channel.on_in_request(0x81, i++, 8, maker.make());
        }
    });
    std::thread disconnecter([&]() {
        for (int i = 0; i < 200; i++) {
            channel.on_disconnection();
            channel.on_new_connection();
        }
    });
    disconnecter.join();
    running = false;
    requester.join();
    // 不崩溃即可
}

// ===== 真实 InByteStreamChannel 的阻塞写路径（write 两阶段：等空间 → 写 → 应答） =====
// 这些测试不触发 try_send_one（不产生应答），因此不需要真实 Session：
// "阻塞写被宿主 IN 请求取走唤醒" 依赖 session->submit_ret_submit，由端到端
// （Pipe → InByteStreamChannel）测试覆盖。

TEST(TestInChannel, RealByteStreamBlockingWriteSucceedsWhenSpaceAvailable) {
    InByteStreamChannel channel;
    channel.set_capacity(16);
    channel.on_new_connection();

    // 缓冲空：阻塞写直接填满不阻塞
    std::uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    auto n = channel.write(payload, 8);
    EXPECT_EQ(n, 8u);
    EXPECT_EQ(channel.size(), 8u);
    EXPECT_EQ(channel.available(), 8u);
}

TEST(TestInChannel, RealByteStreamBlockingWriteUnblockedByDisconnect) {
    InByteStreamChannel channel;
    channel.set_capacity(16);
    channel.on_new_connection();

    std::uint8_t payload[32] = {};
    // 先占 8 字节：write(32) 前 8 字节能进缓冲，剩余 24 阻塞等空间
    EXPECT_EQ(channel.write_nb(payload, 8), 8u);

    std::uint32_t written = 0xFFFFFFFF;
    std::thread writer([&]() {
        written = channel.write(payload, 32);
    });
    // 等写者进入等待（已写 8、剩 24 阻塞）
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // 断连：space_cv 唤醒阻塞写者，返回已写入量（8），不再继续
    channel.on_disconnection();
    writer.join();
    EXPECT_EQ(written, 8u);
}

TEST(TestInChannel, RealByteStreamBlockingWriteTimesOut) {
    InByteStreamChannel channel;
    channel.set_capacity(16);
    channel.on_new_connection();

    std::uint8_t payload[32] = {};
    // 占满 16 字节，无宿主取走：阻塞超时返回 0
    EXPECT_EQ(channel.write_nb(payload, 16), 16u);
    EXPECT_EQ(channel.available(), 0u);

    auto t0 = std::chrono::steady_clock::now();
    auto n = channel.write(payload, 32, 30);
    auto waited = std::chrono::steady_clock::now() - t0;
    EXPECT_EQ(n, 0u);
    // 确实阻塞了约 30ms（而非立即返回）
    EXPECT_GE(waited, std::chrono::milliseconds(20));
    EXPECT_EQ(channel.size(), 16u);  // 已占数据未被写者改动
}

TEST(TestInChannel, PendingLimitEvictsOldestWithEmptyReply) {
    MessageChannelUnderTest channel;
    TransferMaker maker;
    channel.set_max_pending_requests(2);

    // 3 个请求全部无数据挂起：第 3 个到达时第 1 个被挤出，应答空完成（0 字节）
    channel.on_in_request(0x81, 1, 8, maker.make());
    channel.on_in_request(0x81, 2, 8, maker.make());
    channel.on_in_request(0x81, 3, 8, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    EXPECT_EQ(channel.sent[0].length, 0u);

    // 数据到达：应答剩余的请求 2、3（FIFO 顺序）
    channel.push(data_type{0xAA, 0xBB});
    channel.push(data_type{0xCC, 0xDD});
    ASSERT_EQ(channel.sent.size(), 3u);
    EXPECT_EQ(channel.sent[1].seqnum, 2u);
    EXPECT_EQ(channel.sent[2].seqnum, 3u);
    EXPECT_EQ(channel.sent[1].data, (data_type{0xAA, 0xBB}));
    EXPECT_EQ(channel.sent[2].data, (data_type{0xCC, 0xDD}));
}

TEST(TestInChannel, PushRejectsWhenFullIfNotDropping) {
    MessageChannelUnderTest channel;
    TransferMaker maker;
    channel.set_max_pending_messages(1);

    EXPECT_TRUE(channel.push(data_type{0x01}));          // 有空位，入队成功
    // 满了且要求不丢旧：返回 false，缓冲不变
    EXPECT_FALSE(channel.push(data_type{0x02}, false));
    ASSERT_EQ(channel.size(), 1u);

    // 取走的内容仍是旧消息
    channel.on_in_request(0x81, 1, 8, maker.make());
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].data, (data_type{0x01}));
    EXPECT_EQ(channel.size(), 0u);

    // 丢最旧模式：入队成功，旧消息被挤出
    EXPECT_TRUE(channel.push(data_type{0x03}));
    ASSERT_EQ(channel.size(), 1u);
    channel.on_in_request(0x81, 2, 8, maker.make());
    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[1].data, (data_type{0x03}));
}

TEST(TestInChannel, PushBlockingWaitsForSpace) {
    MessageChannelUnderTest channel;
    TransferMaker maker;
    channel.set_max_pending_messages(1);
    channel.push(data_type{0x01}); // 占满唯一空位

    bool pushed = false;
    std::thread writer([&]() { pushed = channel.push_blocking({0x02}); });

    // 等写者进入阻塞（缓冲仍满），主机请求取走消息腾出空位
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    channel.on_in_request(0x81, 9, 8, maker.make()); // 缓冲有数据 → 立即应答取走

    writer.join();
    EXPECT_TRUE(pushed);
    ASSERT_EQ(channel.size(), 1u);
    // 写入的第二条消息在缓冲里，取走校验
    channel.on_in_request(0x81, 10, 8, maker.make());
    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[1].data, (data_type{0x02}));
}

TEST(TestInChannel, PushBlockingInterruptedByDisconnection) {
    // 缓冲满时阻塞推入，断连必须打断等待并返回 false（space_cv 唤醒 + disconnected 检查）
    MessageChannelUnderTest channel;
    channel.set_max_pending_messages(1);
    channel.push(data_type{0x01}); // 占满唯一空位

    bool pushed = true;
    std::thread writer([&]() { pushed = channel.push_blocking({0x02}); });

    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // 确保已阻塞
    channel.on_disconnection();
    writer.join();
    EXPECT_FALSE(pushed);
}

TEST(TestInChannel, ShardPendingLimitEvictsOldestWithEmptyReply) {
    ByteStreamChannelUnderTest channel;
    TransferMaker maker;
    channel.set_max_pending_requests(2);

    channel.on_in_request(0x81, 1, 8, maker.make());
    channel.on_in_request(0x81, 2, 8, maker.make());
    channel.on_in_request(0x81, 3, 8, maker.make());

    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    EXPECT_EQ(channel.sent[0].length, 0u);

    const data_type bytes = {1, 2, 3, 4};
    channel.write(bytes.data(), bytes.size());
    ASSERT_EQ(channel.sent.size(), 2u);
    EXPECT_EQ(channel.sent[1].seqnum, 2u);
    EXPECT_EQ(channel.sent[1].length, 4u);
}

TEST(TestInChannel, ConcurrentPushAndRequestsMatchAll) {
    // 多线程同时推数据 + 多线程同时发请求：每个请求最终都被应答，应答数据
    // 与对应 push 的消息一致（双锁保证无丢失无错配，TSan 下验证无竞态）
    if (config::in_requests_per_endpoint != 0 && config::in_requests_per_endpoint < 80) {
        GTEST_SKIP() << "固定请求槽位小于本用例的 80 个并发请求";
    }
    MessageChannelUnderTest channel;
    TransferMaker maker;

    constexpr int PUSHERS = 4;
    constexpr int REQUESTERS = 4;
    constexpr int PER_THREAD = 20;

    // 先挂 16 个请求（每个 64 字节）：设备侧 16 条消息逐条应答
    std::atomic<int> next_seq{1};
    std::vector<std::thread> requesters;
    for (int t = 0; t < REQUESTERS; t++) {
        requesters.emplace_back([&]() {
            for (int i = 0; i < PER_THREAD; i++) {
                channel.on_in_request(0x81, static_cast<std::uint32_t>(next_seq.fetch_add(1)), 64, maker.make());
            }
        });
    }
    // 同时 16 条消息逐个推入（每条内容带序号标签）；t 必须按值捕获
    //（[&] 引用捕获会与主线程循环递增竞态，TSan 实测命中；i 是 lambda 内局部）
    std::vector<std::thread> pushers;
    for (int t = 0; t < PUSHERS; t++) {
        pushers.emplace_back([&, t]() {
            for (int i = 0; i < PER_THREAD; i++) {
                channel.push(data_type{static_cast<std::uint8_t>(t), static_cast<std::uint8_t>(i)});
            }
        });
    }
    for (auto &th: requesters) {
        th.join();
    }
    for (auto &th: pushers) {
        th.join();
    }

    // 80 条消息全部被应答（每请求一条；消息按请求长度截断，长度 ≤ 2 字节）
    ASSERT_EQ(channel.sent.size(), REQUESTERS * PER_THREAD);
    // 每条应答的 seqnum 覆盖 1..80（无丢失无重复）
    std::vector<int> seqs;
    for (auto &s: channel.sent) {
        seqs.push_back(static_cast<int>(s.seqnum));
    }
    std::sort(seqs.begin(), seqs.end());
    for (int i = 0; i < REQUESTERS * PER_THREAD; i++) {
        EXPECT_EQ(seqs[static_cast<std::size_t>(i)], i + 1);
    }
    EXPECT_EQ(channel.size(), 0u); // 全部消费完，无残留
}

TEST(TestInChannel, ConcurrentPushBlockingWriters) {
    // 上限 1：4 个写者并发阻塞推入，宿主逐个取走腾空位；全部入队成功且顺序
    // 与应答顺序一致（TSan 下验证等待/唤醒无竞态）
    MessageChannelUnderTest channel;
    TransferMaker maker;
    channel.set_max_pending_messages(1);

    constexpr int WRITERS = 4;
    std::atomic<bool> ok{true};
    std::vector<std::thread> writers;
    for (int t = 0; t < WRITERS; t++) {
        writers.emplace_back([&, t]() {
            if (!channel.push_blocking(data_type{static_cast<std::uint8_t>(t)})) {
                ok.store(false);
            }
        });
    }
    // 宿主逐个取走（4 条消息需 4 个请求）
    for (int i = 0; i < WRITERS; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        channel.on_in_request(0x81, static_cast<std::uint32_t>(i + 1), 8, maker.make());
    }
    for (auto &th: writers) {
        th.join();
    }

    EXPECT_TRUE(ok.load());
    ASSERT_EQ(channel.sent.size(), WRITERS);
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, ConcurrentPendingLimitKeepsQueueBounded) {
    // 上限 2：多线程并发发请求，队列始终 ≤2，被挤出的请求全部以空完成（0 字节）
    // 应答（TSan 下验证挤最旧与入队的并发安全）
    MessageChannelUnderTest channel;
    TransferMaker maker;
    channel.set_max_pending_requests(2);

    constexpr int THREADS = 4;
    constexpr int PER_THREAD = 25;
    std::atomic<int> next_seq{1};
    std::vector<std::thread> requesters;
    for (int t = 0; t < THREADS; t++) {
        requesters.emplace_back([&]() {
            for (int i = 0; i < PER_THREAD; i++) {
                channel.on_in_request(0x81, static_cast<std::uint32_t>(next_seq.fetch_add(1)), 8, maker.make());
            }
        });
    }
    for (auto &th: requesters) {
        th.join();
    }

    // 100 个请求：98 个被挤出（答 0 长度），2 个仍在挂起
    ASSERT_EQ(channel.sent.size(), THREADS * PER_THREAD - 2);
    for (auto &s: channel.sent) {
        EXPECT_EQ(s.length, 0u);
    }
    // 挂起队列恰为最后两个 seqnum
    channel.push(data_type{0x01, 0x02});
    channel.push(data_type{0x03, 0x04});
    ASSERT_EQ(channel.sent.size(), THREADS * PER_THREAD);
    EXPECT_EQ(channel.sent[THREADS * PER_THREAD - 2].length, 2u);
    EXPECT_EQ(channel.sent[THREADS * PER_THREAD - 1].length, 2u);
}

TEST(TestInChannel, ConcurrentPushAndDisconnection) {
    // push 与断连并发：push 要么在断连前入队成功（随后被断连清空），要么
    // 断连检查返回 false——不残留、不崩（TSan 验证）
    MessageChannelUnderTest channel;

    std::atomic<bool> started{false};
    std::atomic<bool> stop{false};
    std::thread pusher([&]() {
        int ok = 0;
        for (int i = 0; i < 500; i++) {
            if (channel.push(data_type{static_cast<std::uint8_t>(i)})) {
                ok++;
                if (!started.load()) {
                    started.store(true);
                }
            }
        }
        stop.store(true);
    });
    // 等 pusher 开始入队后断连（与 push 并发竞争）
    while (!started.load() && !stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    channel.on_disconnection();
    pusher.join();

    // 断连后无残留（断连前入队的被清空，断连后的 push 返回 false 不入队）
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, ConcurrentUnlinkAndRequests) {
    // cancel_pending（主机 UNLINK）与 on_in_request 并发：被取消的请求从队列
    // 移除（不再应答），未被取消的继续挂起等数据——不重复应答、不崩（TSan 验证）
    MessageChannelUnderTest channel;
    TransferMaker maker;

    std::atomic<int> next_seq{1};
    std::atomic<bool> stop{false};
    std::thread requester([&]() {
        while (!stop.load()) {
            channel.on_in_request(0x81, static_cast<std::uint32_t>(next_seq.fetch_add(1)), 8, maker.make());
        }
    });
    int cancelled = 0;
    for (int i = 0; i < 200; i++) {
        if (channel.cancel_pending(static_cast<std::uint32_t>(i + 1))) {
            cancelled++;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop.store(true);
    requester.join();

    // 取消的请求数不超过已发出的请求数；数据到达后剩余请求被应答
    EXPECT_LE(cancelled, next_seq.load() - 1);
    channel.push(data_type{0x01});
    EXPECT_FALSE(channel.sent.empty());
    // 每个应答 seqnum 唯一（无重复应答）
    std::vector<int> seqs;
    for (auto &s: channel.sent) {
        seqs.push_back(static_cast<int>(s.seqnum));
    }
    std::sort(seqs.begin(), seqs.end());
    EXPECT_EQ(std::adjacent_find(seqs.begin(), seqs.end()), seqs.end());
}

TEST(TestInChannel, ConcurrentRequestAndDisconnection) {
    // 请求入队与断连并发：断连清队列时不丢/不崩，请求后到的不残留
    // （requests_mutex 保护，TSan 下验证无竞态）
    MessageChannelUnderTest channel;
    TransferMaker maker;

    std::atomic<bool> stop{false};
    std::thread requester([&]() {
        std::uint32_t seq = 1;
        while (!stop.load()) {
            channel.on_in_request(0x81, seq++, 8, maker.make());
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    channel.on_disconnection();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    channel.on_disconnection();
    stop.store(true);
    requester.join();

    // 断连后队列与缓冲都被清空；再 push 返回 false（断连后不接收），无残留。
    // 固定槽位模式下队列满时会以空完成应答被挤出的请求，sent 可能非空
    EXPECT_FALSE(channel.push(data_type{0x01}));
    if (config::in_requests_per_endpoint == 0) {
        EXPECT_TRUE(channel.sent.empty());
    }
    EXPECT_EQ(channel.size(), 0u);
}

// ==================== 端点请求队列 ====================

TEST(TestInChannel, RequestQueuePerEndpointFifo) {
    EndpointRequestQueue queue;
    ASSERT_TRUE(queue.enqueue(0x81, {1, 8, {}}));
    ASSERT_TRUE(queue.enqueue(0x81, {2, 8, {}}));
    ASSERT_TRUE(queue.enqueue(0x82, {3, 8, {}}));

    EXPECT_EQ(queue.size(0x81), 2u);
    EXPECT_EQ(queue.size(0x82), 1u);
    EXPECT_EQ(queue.size(0x83), 0u);
    EXPECT_FALSE(queue.empty(0x81));
    EXPECT_TRUE(queue.empty(0x83));

    auto first = queue.dequeue(0x81);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->seqnum, 1);
    auto second = queue.dequeue(0x81);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->seqnum, 2);
    EXPECT_FALSE(queue.dequeue(0x81).has_value());
}

TEST(TestInChannel, RequestQueueDequeueAnyIsGlobalFifo) {
    EndpointRequestQueue queue;
    ASSERT_TRUE(queue.enqueue(0x81, {1, 8, {}}));
    ASSERT_TRUE(queue.enqueue(0x82, {2, 8, {}}));

    auto first = queue.dequeue_any();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->first, 0x81);
    EXPECT_EQ(first->second.seqnum, 1);

    auto second = queue.dequeue_any();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->first, 0x82);
    EXPECT_EQ(second->second.seqnum, 2);

    EXPECT_FALSE(queue.dequeue_any().has_value());
}

TEST(TestInChannel, RequestQueuePeekDoesNotRemove) {
    EndpointRequestQueue queue;
    EXPECT_EQ(queue.peek(0x81), nullptr);

    ASSERT_TRUE(queue.enqueue(0x81, {7, 16, {}}));
    auto *request = queue.peek(0x81);
    ASSERT_NE(request, nullptr);
    EXPECT_EQ(request->seqnum, 7);
    EXPECT_EQ(request->length, 16u);
    EXPECT_EQ(queue.size(0x81), 1u);
}

TEST(TestInChannel, RequestQueueCancelBySeqnum) {
    EndpointRequestQueue queue;
    ASSERT_TRUE(queue.enqueue(0x81, {1, 8, {}}));
    ASSERT_TRUE(queue.enqueue(0x82, {2, 8, {}}));

    EXPECT_FALSE(queue.cancel_by_seqnum(99));
    EXPECT_TRUE(queue.cancel_by_seqnum(1));
    EXPECT_TRUE(queue.empty(0x81));
    EXPECT_FALSE(queue.empty(0x82));
    // 重复取消返回 false
    EXPECT_FALSE(queue.cancel_by_seqnum(1));
}

TEST(TestInChannel, RequestQueueClear) {
    EndpointRequestQueue queue;
    ASSERT_TRUE(queue.enqueue(0x81, {1, 8, {}}));
    ASSERT_TRUE(queue.enqueue(0x82, {2, 8, {}}));
    queue.clear();
    EXPECT_TRUE(queue.empty(0x81));
    EXPECT_TRUE(queue.empty(0x82));
    EXPECT_FALSE(queue.dequeue_any().has_value());
}

TEST(TestInChannel, RequestQueueCapacityFollowsBuildConfig) {
    EndpointRequestQueue queue;
    if (config::in_requests_per_endpoint == 0) {
        // 动态存储：没有固定上限
        EXPECT_FALSE(queue.full());
        for (std::uint32_t i = 0; i < 100; ++i) {
            EXPECT_TRUE(queue.enqueue(0x81, {i, 8, {}}));
        }
    }
    else {
        // 内嵌存储总量 = 每端点深度 × 端点上限
        for (std::size_t i = 0; i < in_requests_capacity; ++i) {
            EXPECT_TRUE(queue.enqueue(0x81, {static_cast<std::uint32_t>(i), 8, {}}));
        }
        EXPECT_TRUE(queue.full());
        EXPECT_FALSE(queue.enqueue(0x81, {999, 8, {}}));
        // 出队一个后恢复可入队
        ASSERT_TRUE(queue.dequeue(0x81).has_value());
        EXPECT_FALSE(queue.full());
        EXPECT_TRUE(queue.enqueue(0x81, {999, 8, {}}));
    }
}

// ==================== 真实 InMessageChannel / InByteStreamChannel ====================

TEST(TestInChannel, FixedPendingSlotsArePerEndpoint) {
    if (config::in_requests_per_endpoint == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_IN_REQUESTS_PER_ENDPOINT > 0）";
    }
    MessageChannelUnderTest channel;
    TransferMaker maker;
    const std::size_t depth = config::in_requests_per_endpoint;

    // 填满端点 A 的每端点深度
    for (std::size_t i = 0; i < depth; ++i) {
        channel.on_in_request(0x81, static_cast<std::uint32_t>(i + 1), 8, maker.make());
    }
    // 端点 B 的请求不受 A 的容量影响
    channel.on_in_request(0x82, 1000, 8, maker.make());
    EXPECT_TRUE(channel.sent.empty());

    // A 超过自身深度：只挤 A 最旧的一条，B 的请求必须原样保留
    channel.on_in_request(0x81, 9000, 8, maker.make());
    ASSERT_EQ(channel.sent.size(), 1u);
    EXPECT_EQ(channel.sent[0].seqnum, 1u);
    EXPECT_EQ(channel.sent[0].length, 0u);

    // 推够数据：A 剩下 depth 条 + B 一条全部被服务
    for (std::size_t i = 0; i <= depth; ++i) {
        channel.push(data_type{static_cast<std::uint8_t>(i)});
    }
    ASSERT_EQ(channel.sent.size(), depth + 2);
    bool b_served_with_data = false;
    for (const auto &response: channel.sent) {
        if (response.seqnum == 1000) {
            b_served_with_data = response.length > 0;
        }
    }
    EXPECT_TRUE(b_served_with_data);
}

TEST(TestInChannel, RealMessageChannelDirectSendWhenRequestPending) {
    InMessageChannel channel;
    CollectingResponder responder;
    channel.on_new_connection(&responder);
    TransferMaker maker;

    channel.on_in_request(0x81, 11, 8, maker.make());
    const std::uint8_t report[] = {1, 2, 3};
    ASSERT_TRUE(channel.push(std::span<const std::uint8_t>(report)));

    ASSERT_EQ(responder.sent.size(), 1u);
    EXPECT_EQ(responder.sent[0].seqnum, 11u);
    EXPECT_EQ(responder.sent[0].data, data_type({1, 2, 3}));
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, RealMessageChannelBuffersWithoutRequestThenServes) {
    InMessageChannel channel;
    CollectingResponder responder;
    channel.on_new_connection(&responder);
    TransferMaker maker;

    const std::uint8_t report[] = {4, 5};
    ASSERT_TRUE(channel.push(std::span<const std::uint8_t>(report)));
    ASSERT_EQ(channel.size(), 1u);

    channel.on_in_request(0x81, 12, 8, maker.make());
    ASSERT_EQ(responder.sent.size(), 1u);
    EXPECT_EQ(responder.sent[0].data, data_type({4, 5}));
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, RealMessageChannelFixedSlotsLimit) {
    if (config::in_message_slots == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_IN_MESSAGE_SLOTS > 0）";
    }
    InMessageChannel channel;
    CollectingResponder responder;
    channel.on_new_connection(&responder);

    const data_type message(config::in_message_bytes, 0x11);
    for (std::size_t i = 0; i < config::in_message_slots; ++i) {
        EXPECT_TRUE(channel.push(message, false));
    }
    EXPECT_EQ(channel.size(), config::in_message_slots);
    // 固定槽位已满且不丢旧：拒绝
    EXPECT_FALSE(channel.push(message, false));
    // 丢旧：仍可入队，总数保持槽位数
    EXPECT_TRUE(channel.push(message, true));
    EXPECT_EQ(channel.size(), config::in_message_slots);
}

TEST(TestInChannel, RealMessageChannelFixedSlotRejectsOversize) {
    if (config::in_message_slots == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_IN_MESSAGE_SLOTS > 0）";
    }
    InMessageChannel channel;
    CollectingResponder responder;
    channel.on_new_connection(&responder);

    const data_type oversize(config::in_message_bytes + 1, 0x22);
    EXPECT_FALSE(channel.push(oversize, true));
    EXPECT_EQ(channel.size(), 0u);

    // 有挂起请求时走 span 直接应答路径，不受槽位字节数限制（按请求长度截断）
    TransferMaker maker;
    channel.on_in_request(0x81, 21, 8, maker.make());
    EXPECT_TRUE(channel.push(std::span<const std::uint8_t>(oversize.data(), oversize.size())));
    ASSERT_EQ(responder.sent.size(), 1u);
    EXPECT_EQ(responder.sent[0].data.size(), 8u);
}

TEST(TestInChannel, RealMessageChannelPushBlockingTimesOutWhenFixedSlotsFull) {
    if (config::in_message_slots == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_IN_MESSAGE_SLOTS > 0）";
    }
    InMessageChannel channel;
    CollectingResponder responder;
    channel.on_new_connection(&responder);

    const data_type message(config::in_message_bytes, 0x33);
    for (std::size_t i = 0; i < config::in_message_slots; ++i) {
        ASSERT_TRUE(channel.push(message, false));
    }
    EXPECT_FALSE(channel.push_blocking(message, 10));
    EXPECT_EQ(channel.size(), config::in_message_slots);
}

TEST(TestInChannel, RealByteStreamChannelServesPendingRequest) {
    InByteStreamChannel channel;
    CollectingResponder responder;
    channel.on_new_connection(&responder);
    TransferMaker maker;

    channel.on_in_request(0x82, 31, 16, maker.make());
    const std::uint8_t bytes[] = {9, 8, 7, 6, 5};
    EXPECT_EQ(channel.write_nb(bytes, sizeof(bytes)), sizeof(bytes));

    ASSERT_EQ(responder.sent.size(), 1u);
    EXPECT_EQ(responder.sent[0].data, data_type({9, 8, 7, 6, 5}));
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestInChannel, RealByteStreamScratchClampsShortRead) {
    InByteStreamChannel channel;
    CollectingResponder responder;
    channel.on_new_connection(&responder);
    TransferMaker maker;

    const std::size_t written = 32;
    std::vector<std::uint8_t> bytes(written, 0x44);
    ASSERT_EQ(channel.write_nb(bytes.data(), bytes.size()), written);

    channel.on_in_request(0x82, 32, static_cast<std::uint32_t>(written), maker.make());
    ASSERT_EQ(responder.sent.size(), 1u);
    const std::size_t expected = config::in_stream_scratch_bytes == 0
                                         ? written
                                         : std::min(written, config::in_stream_scratch_bytes);
    EXPECT_EQ(responder.sent[0].data.size(), expected);
    // 未发出的字节留在缓冲里，不丢数据
    EXPECT_EQ(channel.size(), written - expected);
}

TEST(TestInChannel, RealByteStreamDisconnectedWriteReturnsZero) {
    InByteStreamChannel channel;
    const std::uint8_t bytes[] = {1, 2, 3};
    EXPECT_EQ(channel.write_nb(bytes, sizeof(bytes)), 0u);
}
