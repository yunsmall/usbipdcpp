// 设备模型统一容器层的边界测试：固定容量（零堆构建）和动态容量（普通构建）
// 在同一份用例里按 config::device_runtime_no_heap 分支验证，两种构建都要跑

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/utils/FixedVector.h"
#include "usbipdcpp/utils/utils.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes make_bytes(std::initializer_list<std::uint8_t> values) {
    return Bytes(values);
}

/// 生命周期探针：验证环形队列 pop/clear 真正析构元素、不重复析构
struct LifetimeProbe {
    static inline int alive = 0;
    int value = 0;

    explicit LifetimeProbe(int v = 0) : value(v) {
        ++alive;
    }
    LifetimeProbe(const LifetimeProbe &other) : value(other.value) {
        ++alive;
    }
    LifetimeProbe(LifetimeProbe &&other) noexcept : value(other.value) {
        ++alive;
    }
    LifetimeProbe &operator=(const LifetimeProbe &) = default;
    LifetimeProbe &operator=(LifetimeProbe &&) noexcept = default;
    ~LifetimeProbe() {
        --alive;
    }
};

} // namespace

// ==================== MessageQueue ====================

TEST(DeviceQueuesMessageQueue, EmptyFrontAndClear) {
    MessageQueue<2, 4> queue;
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.size(), 0u);
    EXPECT_FALSE(queue.full());

    const std::array<std::uint8_t, 2> data{1, 2};
    queue.emplace_back(data.begin(), data.end());
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front().size(), 2u);
    EXPECT_EQ(queue.front()[0], 1);
    const auto &const_queue = queue;
    EXPECT_EQ(const_queue.front().size(), 2u);

    queue.clear();
    EXPECT_TRUE(queue.empty());
}

TEST(DeviceQueuesMessageQueue, EmplaceBackWithFillsSlotInPlace) {
    MessageQueue<2, 8> queue;
    ASSERT_TRUE(queue.emplace_back_with(3, [](std::span<std::uint8_t> out) {
        out[0] = 0x11;
        out[1] = 0x22;
        out[2] = 0x33;
        return true;
    }));
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front().size(), 3u);
    EXPECT_EQ(queue.front()[0], 0x11);
    EXPECT_EQ(queue.front()[2], 0x33);

    // 弹出后缓冲复用；空消息与放弃入队也必须保持队列语义
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
    ASSERT_TRUE(queue.emplace_back_with(0, [](std::span<std::uint8_t>) { return true; }));
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_TRUE(queue.front().empty());
    EXPECT_FALSE(queue.emplace_back_with(2, [](std::span<std::uint8_t>) { return false; }));
    EXPECT_EQ(queue.size(), 1u);
}

TEST(DeviceQueuesMessageQueue, PushDropsOldestWhenFull) {
    MessageQueue<2, 4> queue;
    const std::array<std::uint8_t, 1> one{1};
    const std::array<std::uint8_t, 1> two{2};
    const std::array<std::uint8_t, 1> three{3};

    EXPECT_TRUE(queue.emplace_back(one.begin(), one.end()));
    EXPECT_TRUE(queue.emplace_back(two.begin(), two.end()));
    EXPECT_TRUE(queue.emplace_back(three.begin(), three.end()));
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_TRUE(queue.full());
        ASSERT_EQ(queue.size(), 2u);
        // 固定容量满时丢最旧
        EXPECT_EQ(queue.front()[0], 2);
    }
    else {
        // 动态构建充分发挥堆：默认不设上限，三条都在；手动丢掉最旧后
        // 与固定容量路径落到同一状态，继续验证 pop 语义
        EXPECT_FALSE(queue.full());
        ASSERT_EQ(queue.size(), 3u);
        EXPECT_EQ(queue.front()[0], 1);
        queue.pop_front();
        queue.set_capacity(2);
    }
    ASSERT_EQ(queue.size(), 2u);

    queue.pop_front();
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front()[0], 3);
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
    // 空队列 pop 是安全的
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
}

TEST(DeviceQueuesMessageQueue, OversizeMessageIsRejectedOnlyInFixedBuild) {
    MessageQueue<2, 4> queue;
    const std::array<std::uint8_t, 5> too_large{1, 2, 3, 4, 5};
    const auto inserted = queue.emplace_back(too_large.begin(), too_large.end());
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(inserted);
        EXPECT_TRUE(queue.empty());
    }
    else {
        EXPECT_TRUE(inserted);
        ASSERT_EQ(queue.size(), 1u);
        EXPECT_EQ(queue.front().size(), 5u);
    }
}

TEST(DeviceQueuesMessageQueue, SetCapacityShrinksAndRestores) {
    MessageQueue<3, 4> queue;
    const std::array<std::uint8_t, 1> value{0x5A};
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(queue.emplace_back(value.begin(), value.end()));
    }
    ASSERT_EQ(queue.size(), 3u);

    queue.set_capacity(1);
    EXPECT_EQ(queue.size(), 1u);
    EXPECT_TRUE(queue.full());

    // 0 = 恢复为编译期容量（零堆）或不限制（动态）
    queue.set_capacity(0);
    EXPECT_FALSE(queue.full());
    EXPECT_TRUE(queue.emplace_back(value.begin(), value.end()));
    EXPECT_GE(queue.size(), 2u);
}

// ==================== ByteQueue ====================

TEST(DeviceQueuesByteQueue, AppendReadAndWrap) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 3> first{10, 11, 12};
    const std::array<std::uint8_t, 3> second{13, 14, 15};

    const auto written_first = queue.append(first);
    ASSERT_EQ(written_first, first.size());
    std::array<std::uint8_t, 2> out{};
    EXPECT_EQ(queue.read(out), out.size());
    EXPECT_EQ(out[0], 10);
    EXPECT_EQ(out[1], 11);

    // 环形回绕：剩余 1 字节 + 再写 3 字节
    ASSERT_EQ(queue.append(second), second.size());
    std::array<std::uint8_t, 4> rest{};
    EXPECT_EQ(queue.read(rest), 4u);
    EXPECT_EQ(rest[0], 12);
    EXPECT_EQ(rest[1], 13);
    EXPECT_EQ(rest[2], 14);
    EXPECT_EQ(rest[3], 15);
    EXPECT_TRUE(queue.empty());
}

TEST(DeviceQueuesByteQueue, FixedTruncatesAndDynamicGrows) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 6> data{1, 2, 3, 4, 5, 6};
    const auto written = queue.append(data);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_EQ(written, 4u);
        EXPECT_TRUE(queue.full());
        EXPECT_EQ(queue.available(), 0u);
    }
    else {
        EXPECT_EQ(written, 6u);
        EXPECT_GE(queue.capacity(), 6u);
        EXPECT_EQ(queue.available(), static_cast<std::size_t>(-1));
        EXPECT_FALSE(queue.full());
    }

    std::array<std::uint8_t, 8> out{};
    const auto read = queue.read(out);
    EXPECT_EQ(read, written);
    EXPECT_EQ(out[0], 1);
    EXPECT_TRUE(queue.empty());
}

TEST(DeviceQueuesByteQueue, PrependKeepsNewDataHead) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 2> tail{3, 4};
    const std::array<std::uint8_t, 2> head{1, 2};
    ASSERT_EQ(queue.append(tail), tail.size());
    queue.prepend(head);

    std::array<std::uint8_t, 4> out{};
    const auto read = queue.read(out);
    ASSERT_EQ(read, 4u);
    EXPECT_EQ(out[0], 1);
    EXPECT_EQ(out[1], 2);
    EXPECT_EQ(out[2], 3);
    EXPECT_EQ(out[3], 4);
}

TEST(DeviceQueuesByteQueue, FrontPopAndClear) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 2> data{7, 8};
    ASSERT_EQ(queue.append(data), 2u);
    EXPECT_EQ(queue.front(), 7);
    queue.pop_front();
    EXPECT_EQ(queue.front(), 8);
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
    // 空队列读写是安全的
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
    std::array<std::uint8_t, 2> out{};
    EXPECT_EQ(queue.read(out), 0u);
}

// ==================== ByteAccumulator ====================

TEST(DeviceQueuesByteAccumulator, AppendAndOverflow) {
    ByteAccumulator<4> buffer;
    const std::array<std::uint8_t, 3> first{1, 2, 3};
    ASSERT_TRUE(buffer.append(first));
    EXPECT_EQ(buffer.size(), 3u);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_EQ(buffer.available(), 1u);
    }
    else {
        EXPECT_EQ(buffer.available(), static_cast<std::size_t>(-1));
    }

    const std::array<std::uint8_t, 2> too_much{4, 5};
    const auto appended = buffer.append(too_much);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(appended);
        EXPECT_EQ(buffer.size(), 3u); // 失败不改内容
        EXPECT_EQ(buffer.available(), 1u);
    }
    else {
        EXPECT_TRUE(appended);
        EXPECT_EQ(buffer.size(), 5u);
        EXPECT_EQ(buffer.available(), static_cast<std::size_t>(-1));
    }
}

TEST(DeviceQueuesByteAccumulator, PrefixShrinkResizeAssign) {
    ByteAccumulator<4> buffer;
    const std::array<std::uint8_t, 4> data{1, 2, 3, 4};
    ASSERT_TRUE(buffer.append(data));

    buffer.consume_prefix(1);
    ASSERT_EQ(buffer.size(), 3u);
    EXPECT_EQ(buffer.data()[0], 2);

    buffer.shrink(1);
    ASSERT_EQ(buffer.size(), 2u);
    EXPECT_EQ(buffer.data()[1], 3);

    EXPECT_TRUE(buffer.try_resize(4));
    EXPECT_EQ(buffer.size(), 4u);
    const std::array<std::uint8_t, 5> too_large{1, 2, 3, 4, 5};
    const auto resized = buffer.try_resize(5);
    const auto assigned = buffer.try_assign(too_large);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(resized);
        EXPECT_FALSE(assigned);
        EXPECT_EQ(buffer.size(), 4u);
    }
    else {
        EXPECT_TRUE(resized);
        EXPECT_TRUE(assigned);
        EXPECT_EQ(buffer.size(), 5u);
    }

    buffer.consume_prefix(100);
    EXPECT_TRUE(buffer.empty());
}

TEST(DeviceQueuesByteAccumulator, AppendByteAndCapacityLimit) {
    ByteAccumulator<2> buffer;
    EXPECT_TRUE(buffer.append_byte(0xAA));
    EXPECT_TRUE(buffer.append_byte(0xBB));
    EXPECT_EQ(buffer.size(), 2u);
    const auto third = buffer.append_byte(0xCC);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(third);
        EXPECT_EQ(buffer.capacity_limit(), 2u);
    }
    else {
        EXPECT_TRUE(third);
        EXPECT_EQ(buffer.capacity_limit(), static_cast<std::size_t>(-1));
    }
}

// ==================== FixedRingQueue ====================

TEST(DeviceQueuesFixedRingQueue, FifoOrderAndWrap) {
    FixedRingQueue<int, 3> queue;
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.size(), 0u);

    EXPECT_EQ(*queue.try_emplace_back(1), 1);
    EXPECT_EQ(*queue.try_emplace_back(2), 2);
    EXPECT_EQ(*queue.try_emplace_back(3), 3);
    EXPECT_TRUE(queue.full());
    EXPECT_EQ(queue.front(), 1);

    // 反复出队/入队跨越缓冲区末尾，顺序必须保持
    queue.pop_front();
    EXPECT_EQ(queue.front(), 2);
    EXPECT_EQ(*queue.try_emplace_back(4), 4);
    queue.pop_front();
    EXPECT_EQ(queue.front(), 3);
    EXPECT_EQ(*queue.try_emplace_back(5), 5);
    queue.pop_front();
    EXPECT_EQ(queue.front(), 4);
    EXPECT_EQ(*queue.try_emplace_back(6), 6);

    EXPECT_EQ(queue[0], 4);
    EXPECT_EQ(queue[1], 5);
    EXPECT_EQ(queue[2], 6);
}

TEST(DeviceQueuesFixedRingQueue, FullRejectsAndPopBack) {
    FixedRingQueue<int, 2> queue;
    EXPECT_NE(queue.try_emplace_back(1), nullptr);
    EXPECT_NE(queue.try_emplace_back(2), nullptr);
    EXPECT_EQ(queue.try_emplace_back(3), nullptr);
    EXPECT_EQ(queue.size(), 2u);

    queue.pop_back();
    EXPECT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front(), 1);
    EXPECT_NE(queue.try_emplace_back(3), nullptr);
    // 两个槽位都已占用，再入队返回 nullptr
    EXPECT_EQ(queue.try_emplace_back(4), nullptr);
    EXPECT_EQ(queue.size(), 2u);
}

TEST(DeviceQueuesFixedRingQueue, ClearDestroysAndReusesSlots) {
    FixedRingQueue<std::vector<int>, 2> queue;
    queue.try_emplace_back(std::initializer_list<int>{1, 2, 3});
    queue.try_emplace_back(std::initializer_list<int>{4, 5});
    ASSERT_EQ(queue.size(), 2u);
    EXPECT_EQ(queue.front().size(), 3u);

    queue.clear();
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.size(), 0u);
    // 清空后槽位可复用，且不残留旧内容
    auto *slot = queue.try_emplace_back();
    ASSERT_NE(slot, nullptr);
    EXPECT_TRUE(slot->empty());
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
    // 空队列 pop 是安全的
    queue.pop_front();
    queue.pop_back();
    EXPECT_TRUE(queue.empty());
}

TEST(DeviceQueuesFixedRingQueue, PushBackMove) {
    FixedRingQueue<std::vector<int>, 1> queue;
    std::vector<int> value{7, 8, 9};
    EXPECT_TRUE(queue.try_push_back(std::move(value)));
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front().size(), 3u);
    EXPECT_EQ(queue.back().size(), 3u);
    EXPECT_FALSE(queue.try_push_back(std::vector<int>{1}));
}

TEST(DeviceQueuesFixedRingQueue, ConstAccessAndMultiArgEmplace) {
    FixedRingQueue<std::pair<int, int>, 2> queue;
    auto *first = queue.try_emplace_back(3, 4); // 多参数完美转发构造
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->first, 3);
    EXPECT_EQ(first->second, 4);

    const auto &const_queue = queue;
    EXPECT_EQ(const_queue.front().first, 3);
    EXPECT_EQ(const_queue[0].second, 4);

    EXPECT_NE(queue.try_emplace_back(5, 6), nullptr);
    EXPECT_EQ(queue.try_emplace_back(7, 8), nullptr);
}

TEST(DeviceQueuesFixedRingQueue, DestroysElementsOnPopAndClear) {
    LifetimeProbe::alive = 0;
    {
        FixedRingQueue<LifetimeProbe, 2> queue;
        ASSERT_NE(queue.try_emplace_back(1), nullptr);
        ASSERT_NE(queue.try_emplace_back(2), nullptr);
        EXPECT_EQ(LifetimeProbe::alive, 2);

        queue.pop_front();
        EXPECT_EQ(LifetimeProbe::alive, 1);
        queue.pop_back();
        EXPECT_EQ(LifetimeProbe::alive, 0);

        ASSERT_NE(queue.try_emplace_back(3), nullptr);
        ASSERT_NE(queue.try_emplace_back(4), nullptr);
        queue.clear();
        EXPECT_EQ(LifetimeProbe::alive, 0);
        EXPECT_TRUE(queue.empty());
    }
    // 队列析构后槽位里的元素也必须全部析构
    EXPECT_EQ(LifetimeProbe::alive, 0);
}

TEST(DeviceQueuesFixedRingQueue, PopBackAcrossWrappedTail) {
    FixedRingQueue<int, 3> queue;
    queue.try_emplace_back(1);
    queue.try_emplace_back(2);
    queue.try_emplace_back(3);
    queue.pop_front(); // 队头移到槽 1，count=2

    ASSERT_NE(queue.try_emplace_back(4), nullptr); // 槽 0
    ASSERT_TRUE(queue.full());
    EXPECT_EQ(queue[2], 4);

    queue.pop_back(); // 队尾在槽 0，索引跨越数组末尾
    EXPECT_EQ(queue.size(), 2u);
    EXPECT_EQ(queue.front(), 2);
    ASSERT_NE(queue.try_emplace_back(5), nullptr);
    EXPECT_EQ(queue[2], 5);
}

// ==================== RuntimeQueue 与通用辅助 ====================

TEST(DeviceQueuesMessageQueue, EmptyMessageAndCapacityBounds) {
    MessageQueue<2, 4> queue;
    const std::array<std::uint8_t, 0> empty{};
    EXPECT_TRUE(queue.emplace_back(empty.begin(), empty.end()));
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front().size(), 0u);

    // 超过编译期槽数的运行时上限按槽数截断；动态构建允许更大
    queue.set_capacity(100);
    const auto limit = config::device_runtime_no_heap ? 2u : 100u;
    const std::array<std::uint8_t, 1> value{1};
    for (std::size_t i = 0; i < limit + 2; ++i) {
        EXPECT_TRUE(queue.emplace_back(value.begin(), value.end()));
    }
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_EQ(queue.size(), 2u);
    }
    else {
        // 达到运行时上限后继续 push 会丢最旧，稳定在上限
        EXPECT_EQ(queue.size(), limit);
    }

    // 0 = 恢复编译期容量/不限制
    queue.set_capacity(0);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_TRUE(queue.full()); // 恰好填满 2 个编译期槽位
    }
    else {
        EXPECT_FALSE(queue.full());
    }
}

TEST(DeviceQueuesMessageQueue, PushBackRvalueAndPopOnEmpty) {
    using Message = typename MessageQueue<2, 4>::Message;
    MessageQueue<2, 4> queue;

    Message message;
    message.push_back(9);
    message.push_back(8);
    queue.push_back(std::move(message));
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front()[0], 9);

    // 空队列 pop 必须安全（固定环队列内部有 count 检查）
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
    pop_front_runtime(queue);
    EXPECT_TRUE(queue.empty());

    Message first;
    first.push_back(1);
    Message second;
    second.push_back(2);
    Message third;
    third.push_back(3);
    queue.push_back(std::move(first));
    queue.push_back(std::move(second));
    queue.push_back(std::move(third));
    if constexpr (config::device_runtime_no_heap) {
        // 固定槽位满时丢最旧
        ASSERT_EQ(queue.size(), 2u);
        EXPECT_EQ(queue.front()[0], 2);
        pop_front_runtime(queue);
        EXPECT_EQ(queue.front()[0], 3);
    }
    else {
        // 动态构建默认不设上限
        ASSERT_EQ(queue.size(), 3u);
        EXPECT_EQ(queue.front()[0], 1);
    }

    // 运行时上限小于编译期槽位时，push_back 仍然只保留到上限
    queue.set_capacity(1);
    Message fourth;
    fourth.push_back(4);
    queue.push_back(std::move(fourth));
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue.front()[0], 4);
}

TEST(DeviceQueuesByteQueue, EmptyAndZeroLengthOperations) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 0> empty{};
    EXPECT_EQ(queue.append(empty), 0u);
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.read(std::span<std::uint8_t>()), 0u);

    const std::array<std::uint8_t, 2> data{1, 2};
    ASSERT_EQ(queue.append(data), 2u);
    EXPECT_EQ(queue.read(std::span<std::uint8_t>()), 0u);
    EXPECT_EQ(queue.size(), 2u);
}

TEST(DeviceQueuesByteQueue, PrependOverflowAndSetCapacity) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 3> tail{5, 6, 7};
    ASSERT_EQ(queue.append(tail), tail.size());
    const std::array<std::uint8_t, 3> head{1, 2, 3};
    queue.prepend(head);
    if constexpr (config::device_runtime_no_heap) {
        // 只剩 1 字节，保留 head 的头部
        EXPECT_EQ(queue.size(), 4u);
    }
    else {
        // 动态构建按需扩容，全部保留
        EXPECT_EQ(queue.size(), 6u);
    }
    EXPECT_EQ(queue.front(), 1);

    if constexpr (!config::device_runtime_no_heap) {
        // 动态构建可以收缩/重置容量，收缩会丢弃未读数据
        queue.set_capacity(2);
        EXPECT_EQ(queue.capacity(), 2u);
        EXPECT_EQ(queue.size(), 0u);
        EXPECT_EQ(queue.append(tail), 3u);
        EXPECT_GE(queue.capacity(), 3u);
    }
}

TEST(DeviceQueuesByteQueue, PrependOverflowKeepsHeadBytes) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 3> tail{5, 6, 7};
    const std::array<std::uint8_t, 3> head{1, 2, 3};
    ASSERT_EQ(queue.append(tail), tail.size());
    queue.prepend(head);

    std::array<std::uint8_t, 8> out{};
    const auto read = queue.read(out);
    if constexpr (config::device_runtime_no_heap) {
        // 容量 4、原有 3 字节：前置数据只保留头部 1 字节
        ASSERT_EQ(read, 4u);
        EXPECT_EQ(out[0], 1);
        EXPECT_EQ(out[1], 5);
        EXPECT_EQ(out[2], 6);
        EXPECT_EQ(out[3], 7);
    }
    else {
        ASSERT_EQ(read, 6u);
        EXPECT_EQ(out[0], 1);
        EXPECT_EQ(out[1], 2);
        EXPECT_EQ(out[2], 3);
        EXPECT_EQ(out[3], 5);
        EXPECT_EQ(out[4], 6);
        EXPECT_EQ(out[5], 7);
    }
}

TEST(DeviceQueuesByteQueue, DynamicGrowthKeepsExistingData) {
    ByteQueue<4> queue;
    const std::array<std::uint8_t, 3> first{1, 2, 3};
    const std::array<std::uint8_t, 5> second{4, 5, 6, 7, 8};
    ASSERT_EQ(queue.append(first), first.size());
    const auto written = queue.append(second);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_EQ(written, 1u); // 只剩 1 字节空间
        std::array<std::uint8_t, 4> out{};
        ASSERT_EQ(queue.read(out), 4u);
        EXPECT_EQ(out[0], 1);
        EXPECT_EQ(out[3], 4);
    }
    else {
        EXPECT_EQ(written, second.size());
        std::array<std::uint8_t, 8> out{};
        ASSERT_EQ(queue.read(out), 8u);
        for (std::size_t i = 0; i < out.size(); ++i) {
            EXPECT_EQ(out[i], i + 1);
        }
    }
}

TEST(DeviceQueuesByteQueue, FrontAndPopOnEmpty) {
    ByteQueue<2> queue;
    // 空队列 front 回 0、pop 安全（RingBuffer 对空存储是惰性的）
    EXPECT_EQ(queue.front(), 0);
    queue.pop_front();
    EXPECT_TRUE(queue.empty());
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_EQ(queue.available(), queue.capacity());
        queue.set_capacity(1); // 固定构建忽略容量调整
        EXPECT_EQ(queue.capacity(), 2u);
    }
    else {
        EXPECT_EQ(queue.available(), static_cast<std::size_t>(-1));
    }
}

TEST(DeviceQueuesByteAccumulator, ZeroLengthAndExactBoundaries) {
    ByteAccumulator<3> buffer;
    const std::array<std::uint8_t, 0> empty{};
    EXPECT_TRUE(buffer.append(empty));
    EXPECT_TRUE(buffer.empty());

    const std::array<std::uint8_t, 3> exact{1, 2, 3};
    EXPECT_TRUE(buffer.append(exact));
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_EQ(buffer.available(), 0u);
    }
    else {
        EXPECT_EQ(buffer.available(), static_cast<std::size_t>(-1));
    }
    buffer.consume_prefix(3);
    EXPECT_TRUE(buffer.empty());
    buffer.consume_prefix(1);
    EXPECT_TRUE(buffer.empty());

    EXPECT_TRUE(buffer.append(exact));
    buffer.shrink(3);
    EXPECT_TRUE(buffer.empty());
    buffer.shrink(10);
    EXPECT_TRUE(buffer.empty());

    EXPECT_TRUE(buffer.try_resize(0));
    EXPECT_EQ(buffer.size(), 0u);
    EXPECT_TRUE(buffer.try_resize(3));
    EXPECT_EQ(buffer.size(), 3u);
}

TEST(DeviceQueuesByteAccumulator, ReserveAndZeroLengthOperations) {
    ByteAccumulator<4> buffer;
    buffer.reserve(64); // 固定构建无操作；动态构建只预留容量
    EXPECT_TRUE(buffer.empty());

    const std::array<std::uint8_t, 3> data{1, 2, 3};
    ASSERT_TRUE(buffer.append(data));
    buffer.shrink(0);
    EXPECT_EQ(buffer.size(), 3u);
    buffer.consume_prefix(0);
    EXPECT_EQ(buffer.size(), 3u);
    EXPECT_EQ(buffer.data().data()[0], 1);
    EXPECT_EQ(buffer.data().data()[2], 3);

    if constexpr (!config::device_runtime_no_heap) {
        EXPECT_GE(buffer.capacity(), 64u);
    }
    else {
        EXPECT_EQ(buffer.capacity(), 4u);
    }

    buffer.clear();
    EXPECT_TRUE(buffer.empty());
    EXPECT_EQ(buffer.size(), 0u);
}

TEST(DeviceQueuesRuntimeQueue, PushFrontOnFull) {
    RuntimeQueue<int, 1> queue;
    EXPECT_TRUE(try_push_runtime(queue, 2));
    const auto pushed = push_front_runtime(queue, 1);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(pushed);
        ASSERT_EQ(queue.size(), 1u);
        EXPECT_EQ(queue.front(), 2);
    }
    else {
        EXPECT_TRUE(pushed);
        ASSERT_EQ(queue.size(), 2u);
        EXPECT_EQ(queue[0], 1);
        EXPECT_EQ(queue[1], 2);
    }
}

TEST(DeviceQueuesAppendLe, ExactBoundaryAndMultipleWidths) {
    FixedVector<std::uint8_t, 8> fixed;
    EXPECT_TRUE(append_le(fixed));
    EXPECT_TRUE(append_le(fixed, static_cast<std::uint64_t>(0x0807060504030201ULL)));
    ASSERT_EQ(fixed.size(), 8u);
    EXPECT_EQ(fixed[0], 0x01);
    EXPECT_EQ(fixed[7], 0x08);
    EXPECT_FALSE(append_le(fixed, static_cast<std::uint8_t>(1)));
    EXPECT_EQ(fixed.size(), 8u);

    FixedVector<std::uint8_t, 8> vector_compare;
    for (std::uint8_t i = 1; i <= 8; ++i) {
        vector_compare.push_back(i);
    }
    EXPECT_TRUE((vector_compare == std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8}));
    EXPECT_TRUE((std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8} == vector_compare));
    EXPECT_FALSE((vector_compare == std::vector<std::uint8_t>{1, 2, 3}));
}

TEST(DeviceQueuesRuntimeQueue, PushPopAndFront) {
    RuntimeQueue<int, 2> queue;
    EXPECT_TRUE(try_push_runtime(queue, 1));
    EXPECT_TRUE(try_push_runtime(queue, 2));
    const auto third = try_push_runtime(queue, 3);
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(third);
    }
    else {
        EXPECT_TRUE(third);
    }
    ASSERT_GE(queue.size(), 2u);
    EXPECT_EQ(queue.front(), 1);
    pop_front_runtime(queue);
    EXPECT_EQ(queue.front(), 2);
    queue.clear();
    EXPECT_TRUE(queue.empty());
    pop_front_runtime(queue);
    EXPECT_TRUE(queue.empty());
}

TEST(DeviceQueuesRuntimeQueue, PushFrontKeepsOrder) {
    RuntimeQueue<int, 4> queue;
    EXPECT_TRUE(try_push_runtime(queue, 3));
    EXPECT_TRUE(push_front_runtime(queue, 2));
    EXPECT_TRUE(push_front_runtime(queue, 1));
    ASSERT_EQ(queue.size(), 3u);
    EXPECT_EQ(queue[0], 1);
    EXPECT_EQ(queue[1], 2);
    EXPECT_EQ(queue[2], 3);
}

TEST(DeviceQueuesRuntimeRingQueue, EmplacePushAndPopBack) {
    RuntimeRingQueue<int, 2> queue;
    auto *slot = try_emplace_runtime(queue, 7);
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(*slot, 7);
    EXPECT_TRUE(try_push_runtime(queue, 8));
    if constexpr (config::device_runtime_no_heap) {
        // 固定环队列：两个槽位已满
        EXPECT_FALSE(try_push_runtime(queue, 9));
    }
    else {
        // 动态构建是 std::deque，不设上限
        EXPECT_TRUE(try_push_runtime(queue, 9));
    }

    pop_back_runtime(queue);
    if constexpr (config::device_runtime_no_heap) {
        ASSERT_EQ(queue.size(), 1u);
        EXPECT_EQ(queue.front(), 7);
    }
    else {
        ASSERT_EQ(queue.size(), 2u);
        EXPECT_EQ(queue.front(), 7);
        EXPECT_EQ(queue.back(), 8);
    }

    // 空队列上 pop 必须安全（deque::pop_front/pop_back 对空队列是 UB）
    pop_front_runtime(queue);
    while (!queue.empty()) {
        pop_front_runtime(queue);
    }
    pop_front_runtime(queue);
    pop_back_runtime(queue);
    EXPECT_TRUE(queue.empty());
}

TEST(DeviceQueuesRuntimeQueue, TryAssignBytesRespectsCapacity) {
    RuntimeQueue<std::uint8_t, 2> queue;
    const std::array<std::uint8_t, 2> fits{1, 2};
    EXPECT_TRUE(try_assign_bytes(queue, fits.begin(), fits.end()));
    ASSERT_EQ(queue.size(), 2u);

    const std::array<std::uint8_t, 3> too_large{1, 2, 3};
    const auto assigned = try_assign_bytes(queue, too_large.begin(), too_large.end());
    if constexpr (config::device_runtime_no_heap) {
        EXPECT_FALSE(assigned);
        ASSERT_EQ(queue.size(), 2u);
        EXPECT_EQ(queue[0], 1);
        EXPECT_EQ(queue[1], 2);
    }
    else {
        EXPECT_TRUE(assigned);
        EXPECT_EQ(queue.size(), 3u);
    }
}

TEST(DeviceQueuesAppendLe, FixedAndDynamicContainers) {
    FixedVector<std::uint8_t, 4> fixed;
    EXPECT_TRUE(append_le(fixed, static_cast<std::uint8_t>(0x01), static_cast<std::uint16_t>(0x0203)));
    ASSERT_EQ(fixed.size(), 3u);
    EXPECT_EQ(fixed[0], 0x01);
    EXPECT_EQ(fixed[1], 0x03); // 小端
    EXPECT_EQ(fixed[2], 0x02);
    // 剩余空间只有 1 字节，32 位字段放不下
    EXPECT_FALSE(append_le(fixed, static_cast<std::uint32_t>(0x04050607)));
    EXPECT_EQ(fixed.size(), 3u);

    std::vector<std::uint8_t> dynamic;
    EXPECT_TRUE(append_le(dynamic, static_cast<std::uint32_t>(0x04030201)));
    ASSERT_EQ(dynamic.size(), 4u);
    EXPECT_EQ(dynamic[0], 0x01);
    EXPECT_EQ(dynamic[3], 0x04);
}

TEST(DeviceQueuesByteAccumulator, WritableSpanCommitPublishesWithoutCopy) {
    ByteAccumulator<8> buffer;
    const std::array<std::uint8_t, 2> prefix{0x11, 0x22};
    ASSERT_TRUE(buffer.append(prefix));

    auto writable = buffer.writable_span(3);
    ASSERT_GE(writable.size(), 3u);
    writable[0] = 0xAA;
    writable[1] = 0xBB;
    writable[2] = 0xCC;
    // 提交前不改变有效长度：适配器直连写入的字节还不算已收数据
    EXPECT_EQ(buffer.size(), 2u);
    EXPECT_TRUE(buffer.commit_uninitialized(0));
    ASSERT_TRUE(buffer.commit_uninitialized(3));
    ASSERT_EQ(buffer.size(), 5u);
    EXPECT_EQ(buffer.data()[0], 0x11);
    EXPECT_EQ(buffer.data()[1], 0x22);
    EXPECT_EQ(buffer.data()[2], 0xAA);
    EXPECT_EQ(buffer.data()[3], 0xBB);
    EXPECT_EQ(buffer.data()[4], 0xCC);

    if constexpr (config::device_runtime_no_heap) {
        EXPECT_TRUE(buffer.writable_span(buffer.available() + 1).empty());
        EXPECT_FALSE(buffer.commit_uninitialized(buffer.available() + 1));
    }
    else {
        // 动态构建按需扩容；超过已预留空间仍要拒绝，未提交数据不能变成有效长度
        EXPECT_FALSE(buffer.commit_uninitialized(buffer.capacity() - buffer.size() + 1));
    }
}

TEST(DeviceQueuesByteAccumulator, WritableSpanKeepsPrefixAcrossGrowth) {
    ByteAccumulator<4> buffer;
    const std::array<std::uint8_t, 3> prefix{1, 2, 3};
    ASSERT_TRUE(buffer.append(prefix));

    auto writable = buffer.writable_span(1);
    ASSERT_FALSE(writable.empty());
    writable[0] = 4;
    ASSERT_TRUE(buffer.commit_uninitialized(1));

    ASSERT_EQ(buffer.size(), 4u);
    EXPECT_EQ(buffer.data()[0], 1);
    EXPECT_EQ(buffer.data()[1], 2);
    EXPECT_EQ(buffer.data()[2], 3);
    EXPECT_EQ(buffer.data()[3], 4);
    buffer.consume_prefix(2);
    EXPECT_EQ(buffer.size(), 2u);
    EXPECT_EQ(buffer.data()[0], 3);
    EXPECT_EQ(buffer.data()[1], 4);
}
