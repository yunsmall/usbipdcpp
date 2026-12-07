// OUT 完整消息通道：队列、取走时应答最后一笔、上限、断连与取消。

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "test_utils.h"

#include "usbipdcpp/device/OutMessageChannel.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {
constexpr std::uint8_t EP_OUT = 0x02;
}

TEST(TestOutMessageChannel, PushTakeRepliesLastTransfer) {
    CaptureResponder stub;
    OutMessageChannel channel;
    channel.on_new_connection(&stub);

    EXPECT_EQ(channel.push(EP_OUT, 7, 64, data_type{1, 2, 3}), OutMessageChannel::PushResult::Queued);
    EXPECT_EQ(channel.size(), 1u);

    auto message = channel.try_take();
    ASSERT_TRUE(message.has_value());
    EXPECT_EQ(message->ep, EP_OUT);
    EXPECT_EQ(message->data, (data_type{1, 2, 3}));

    // 应答的是最后一笔主机传输的 seqnum/长度，不是完整消息的长度
    ASSERT_EQ(stub.submits.size(), 1u);
    EXPECT_EQ(stub.submits[0].id, 7u);
    EXPECT_EQ(stub.submits[0].status, 0u);
    EXPECT_EQ(stub.submits[0].actual_length, 64u);
    EXPECT_EQ(channel.size(), 0u);
}

TEST(TestOutMessageChannel, BlockingTakeWakesOnPush) {
    CaptureResponder stub;
    OutMessageChannel channel;
    channel.on_new_connection(&stub);

    std::optional<OutMessageChannel::Message> taken;
    std::thread reader([&]() { taken = channel.take(2000); });

    // 给 reader 一点时间进入等待，再 push；即使 push 先发生也不会丢（队列）
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(channel.push(EP_OUT, 1, 8, data_type{9}), OutMessageChannel::PushResult::Queued);
    reader.join();

    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->data, (data_type{9}));
    ASSERT_EQ(stub.submits.size(), 1u);
    EXPECT_EQ(stub.submits[0].id, 1u);
    EXPECT_EQ(stub.submits[0].actual_length, 8u);
}

TEST(TestOutMessageChannel, TakeTimeoutReturnsEmpty) {
    CaptureResponder stub;
    OutMessageChannel channel;
    channel.on_new_connection(&stub);

    EXPECT_FALSE(channel.take(10).has_value());
}

TEST(TestOutMessageChannel, MaxPendingReturnsFull) {
    CaptureResponder stub;
    OutMessageChannel channel;
    channel.on_new_connection(&stub);
    channel.set_max_pending_messages(1);

    EXPECT_EQ(channel.push(EP_OUT, 1, 8, data_type{1}), OutMessageChannel::PushResult::Queued);
    EXPECT_EQ(channel.push(EP_OUT, 2, 8, data_type{2}), OutMessageChannel::PushResult::Full);

    auto message = channel.try_take();
    ASSERT_TRUE(message.has_value());
    EXPECT_EQ(message->data, (data_type{1}));

    // 腾出空位后恢复入队
    EXPECT_EQ(channel.push(EP_OUT, 2, 8, data_type{2}), OutMessageChannel::PushResult::Queued);
    ASSERT_TRUE(channel.try_take().has_value());
    ASSERT_EQ(stub.submits.size(), 2u);
    EXPECT_EQ(stub.submits[1].id, 2u);
}

TEST(TestOutMessageChannel, DisconnectedAndReconnected) {
    CaptureResponder stub;
    OutMessageChannel channel;

    // 初始断连：不接收、不应答
    EXPECT_EQ(channel.push(EP_OUT, 1, 8, data_type{1}), OutMessageChannel::PushResult::Disconnected);

    channel.on_new_connection(&stub);
    EXPECT_EQ(channel.push(EP_OUT, 2, 8, data_type{2}), OutMessageChannel::PushResult::Queued);

    channel.on_disconnection();
    EXPECT_EQ(channel.size(), 0u);
    EXPECT_EQ(channel.push(EP_OUT, 3, 8, data_type{3}), OutMessageChannel::PushResult::Disconnected);
    EXPECT_FALSE(channel.try_take().has_value());
    EXPECT_TRUE(stub.submits.empty());

    channel.on_new_connection(&stub);
    EXPECT_EQ(channel.push(EP_OUT, 4, 8, data_type{4}), OutMessageChannel::PushResult::Queued);
    ASSERT_TRUE(channel.try_take().has_value());
    ASSERT_EQ(stub.submits.size(), 1u);
    EXPECT_EQ(stub.submits[0].id, 4u);
}

TEST(TestOutMessageChannel, DisconnectWakesBlockedTake) {
    CaptureResponder stub;
    OutMessageChannel channel;
    channel.on_new_connection(&stub);

    std::optional<OutMessageChannel::Message> taken;
    std::thread reader([&]() { taken = channel.take(2000); });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    channel.on_disconnection();
    reader.join();

    EXPECT_FALSE(taken.has_value());
    EXPECT_TRUE(stub.submits.empty());
}

TEST(TestOutMessageChannel, CancelPendingByAckSeqnum) {
    CaptureResponder stub;
    OutMessageChannel channel;
    channel.on_new_connection(&stub);

    EXPECT_EQ(channel.push(EP_OUT, 9, 64, data_type{1}), OutMessageChannel::PushResult::Queued);
    EXPECT_TRUE(channel.cancel_pending(9));
    EXPECT_FALSE(channel.cancel_pending(9));
    EXPECT_EQ(channel.size(), 0u);
    EXPECT_FALSE(channel.try_take().has_value());
    EXPECT_TRUE(stub.submits.empty());
}

TEST(TestOutMessageChannel, FifoOrderAndReplies) {
    CaptureResponder stub;
    OutMessageChannel channel;
    channel.on_new_connection(&stub);

    EXPECT_EQ(channel.push(EP_OUT, 1, 64, data_type{1}), OutMessageChannel::PushResult::Queued);
    EXPECT_EQ(channel.push(EP_OUT, 2, 32, data_type{2}), OutMessageChannel::PushResult::Queued);
    EXPECT_EQ(channel.push(EP_OUT, 3, 0, data_type{3}), OutMessageChannel::PushResult::Queued);

    for (std::uint32_t i = 1; i <= 3; ++i) {
        auto message = channel.try_take();
        ASSERT_TRUE(message.has_value());
        EXPECT_EQ(message->data, data_type{static_cast<std::uint8_t>(i)});
    }
    ASSERT_EQ(stub.submits.size(), 3u);
    EXPECT_EQ(stub.submits[0].id, 1u);
    EXPECT_EQ(stub.submits[0].actual_length, 64u);
    EXPECT_EQ(stub.submits[1].id, 2u);
    EXPECT_EQ(stub.submits[1].actual_length, 32u);
    EXPECT_EQ(stub.submits[2].id, 3u);
    EXPECT_EQ(stub.submits[2].actual_length, 0u);
}
