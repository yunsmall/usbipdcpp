#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <vector>

#include "usbipdcpp/utils/RingBuffer.h"

using namespace usbipdcpp;

namespace {

/// RingBuffer 不持有内存，测试里由这个辅助对象提供存储
struct TestRing {
    explicit TestRing(std::size_t capacity) : storage(capacity), rb(std::span<std::uint8_t>(storage)) {
    }

    void rebind(std::size_t capacity) {
        storage.assign(capacity, 0);
        rb.rebind(std::span<std::uint8_t>(storage));
    }

    std::vector<std::uint8_t> storage;
    RingBuffer rb;
};

} // namespace

TEST(RingBuffer, WriteRead) {
    TestRing ring(8);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 5> data = {1, 2, 3, 4, 5};

    EXPECT_EQ(rb.write(data.data(), data.size()), 5u);
    EXPECT_EQ(rb.size(), 5u);
    EXPECT_EQ(rb.available(), 3u);
    EXPECT_FALSE(rb.empty());
    EXPECT_FALSE(rb.full());

    std::array<std::uint8_t, 8> out{};
    EXPECT_EQ(rb.read(out.data(), 5), 5u);
    EXPECT_TRUE(std::equal(out.begin(), out.begin() + 5, data.begin()));
    EXPECT_TRUE(rb.empty());
    EXPECT_EQ(rb.size(), 0u);
}

TEST(RingBuffer, WrapAround) {
    TestRing ring(4);
    auto &rb = ring.rb;
    std::array<std::uint8_t, 4> out{};

    // 写满
    const std::array<std::uint8_t, 4> d1 = {1, 2, 3, 4};
    EXPECT_EQ(rb.write(d1.data(), 4), 4u);
    EXPECT_TRUE(rb.full());
    // 满时再写返回 0
    EXPECT_EQ(rb.write(d1.data(), 1), 0u);

    // 读走 2 个，再写 2 个，tail 绕回
    EXPECT_EQ(rb.read(out.data(), 2), 2u);
    const std::array<std::uint8_t, 2> d2 = {5, 6};
    EXPECT_EQ(rb.write(d2.data(), 2), 2u);

    EXPECT_EQ(rb.read(out.data(), 4), 4u);
    const std::array<std::uint8_t, 4> expect = {3, 4, 5, 6};
    EXPECT_TRUE(std::equal(out.begin(), out.end(), expect.begin()));
}

TEST(RingBuffer, MatchesDequeUnderRandomOperations) {
    std::uint32_t seed = 0x12345678;
    auto next = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return seed;
    };

    for (std::size_t capacity: {1u, 2u, 3u, 4u, 7u, 8u, 16u}) {
        TestRing ring(capacity);
        std::deque<std::uint8_t> model;
        for (int iteration = 0; iteration < 2000; ++iteration) {
            const auto op = next() % 4;
            const auto length = next() % (capacity + 4);
            std::vector<std::uint8_t> data(length);
            for (auto &value: data) {
                value = static_cast<std::uint8_t>(next());
            }
            if (op == 0) {
                const auto expected = std::min(length, capacity - model.size());
                EXPECT_EQ(ring.rb.write(data.data(), data.size()), expected);
                model.insert(model.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(expected));
            }
            else if (op == 1) {
                std::vector<std::uint8_t> out(length);
                const auto expected = std::min(length, model.size());
                ASSERT_EQ(ring.rb.read(out.data(), out.size()), expected);
                ASSERT_TRUE(std::equal(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(expected),
                                       model.begin()));
                model.erase(model.begin(), model.begin() + static_cast<std::ptrdiff_t>(expected));
            }
            else if (op == 2) {
                const auto expected = std::min(length, capacity - model.size());
                EXPECT_EQ(ring.rb.prepend(data.data(), data.size()), expected);
                model.insert(model.begin(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(expected));
            }
            else {
                std::vector<std::uint8_t> out(length);
                const auto expected = std::min(length, model.size());
                ASSERT_EQ(ring.rb.peek(out.data(), out.size()), expected);
                ASSERT_TRUE(std::equal(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(expected),
                                       model.begin()));
            }
            EXPECT_EQ(ring.rb.size(), model.size());
            std::vector<std::uint8_t> all(model.begin(), model.end());
            std::vector<std::uint8_t> peeked(all.size());
            ASSERT_EQ(ring.rb.peek(peeked.data(), peeked.size()), all.size());
            ASSERT_TRUE(std::equal(peeked.begin(), peeked.end(), all.begin()));
        }
    }
}

TEST(RingBuffer, ZeroCapacity) {
    TestRing ring(0);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 1> data = {1};
    EXPECT_EQ(rb.write(data.data(), 1), 0u);
    EXPECT_EQ(rb.size(), 0u);
    EXPECT_TRUE(rb.empty());
    EXPECT_TRUE(rb.full()); // 0 容量恒满
}

TEST(RingBuffer, PartialWrite) {
    TestRing ring(4);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 8> data = {1, 2, 3, 4, 5, 6, 7, 8};
    // 容量 4，只写入前 4 个
    EXPECT_EQ(rb.write(data.data(), data.size()), 4u);
    EXPECT_TRUE(rb.full());

    std::array<std::uint8_t, 8> out{};
    EXPECT_EQ(rb.read(out.data(), 8), 4u);
    EXPECT_EQ(out[0], 1);
    EXPECT_EQ(out[3], 4);
}

TEST(RingBuffer, PeekDoesNotConsume) {
    TestRing ring(4);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 2> data = {9, 8};
    rb.write(data.data(), 2);

    std::array<std::uint8_t, 2> peeked{};
    EXPECT_EQ(rb.peek(peeked.data(), 2), 2u);
    EXPECT_EQ(rb.size(), 2u); // 未消费
    EXPECT_EQ(peeked[0], 9);
    EXPECT_EQ(peeked[1], 8);

    // peek 超过现有数据只返回已有部分
    std::array<std::uint8_t, 8> big{};
    EXPECT_EQ(rb.peek(big.data(), 8), 2u);
}

TEST(RingBuffer, Clear) {
    TestRing ring(4);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 3> data = {1, 2, 3};
    rb.write(data.data(), 3);
    rb.clear();
    EXPECT_TRUE(rb.empty());
    EXPECT_EQ(rb.size(), 0u);
    EXPECT_EQ(rb.available(), 4u);

    // 清空后可正常复用
    EXPECT_EQ(rb.write(data.data(), 3), 3u);
    EXPECT_EQ(rb.size(), 3u);
}

TEST(RingBuffer, PrependKeepsNewDataFirst) {
    TestRing ring(8);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 2> old_data = {7, 8};
    rb.write(old_data.data(), old_data.size());

    const std::array<std::uint8_t, 2> fresh = {1, 2};
    EXPECT_EQ(rb.prepend(fresh.data(), fresh.size()), 2u);
    EXPECT_EQ(rb.size(), 4u);

    std::array<std::uint8_t, 4> out{};
    EXPECT_EQ(rb.read(out.data(), 4), 4u);
    const std::array<std::uint8_t, 4> expect = {1, 2, 7, 8};
    EXPECT_TRUE(std::equal(out.begin(), out.end(), expect.begin()));
}

TEST(RingBuffer, PrependTruncatesWhenFull) {
    TestRing ring(4);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 3> old_data = {5, 6, 7};
    rb.write(old_data.data(), old_data.size());

    // 只剩 1 字节，保留新数据的头部
    const std::array<std::uint8_t, 2> fresh = {1, 2};
    EXPECT_EQ(rb.prepend(fresh.data(), fresh.size()), 1u);
    EXPECT_EQ(rb.size(), 4u);

    std::array<std::uint8_t, 4> out{};
    EXPECT_EQ(rb.read(out.data(), 4), 4u);
    const std::array<std::uint8_t, 4> expect = {1, 5, 6, 7};
    EXPECT_TRUE(std::equal(out.begin(), out.end(), expect.begin()));
}

TEST(RingBuffer, RebindWithExistingDataKeepsOrder) {
    TestRing ring(4);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 3> data = {7, 8, 9};
    ASSERT_EQ(rb.write(data.data(), data.size()), 3u);

    // 模拟动态扩容：新存储的前 3 字节已经是按序数据
    std::vector<std::uint8_t> grown(8, 0);
    std::copy(data.begin(), data.end(), grown.begin());
    ring.storage = grown;
    rb.rebind(std::span<std::uint8_t>(ring.storage), data.size());

    EXPECT_EQ(rb.capacity(), 8u);
    EXPECT_EQ(rb.size(), 3u);
    std::array<std::uint8_t, 8> out{};
    EXPECT_EQ(rb.read(out.data(), 8), 3u);
    EXPECT_EQ(out[0], 7);
    EXPECT_EQ(out[1], 8);
    EXPECT_EQ(out[2], 9);
    EXPECT_TRUE(rb.empty());
}

TEST(RingBuffer, RebindWithExistingDataClampsToCapacity) {
    TestRing ring(4);
    auto &rb = ring.rb;
    std::array<std::uint8_t, 4> storage = {1, 2, 3, 4};
    // initial_size 大于容量时按容量截断
    rb.rebind(std::span<std::uint8_t>(storage), 100);
    EXPECT_EQ(rb.size(), 4u);

    // initial_size 为 0 = 空缓冲
    rb.rebind(std::span<std::uint8_t>(storage), 0);
    EXPECT_EQ(rb.size(), 0u);
}

TEST(RingBuffer, EmptyStorageIsInert) {
    RingBuffer rb{std::span<std::uint8_t>()};
    const std::array<std::uint8_t, 2> data = {1, 2};
    EXPECT_EQ(rb.write(data.data(), 2), 0u);
    EXPECT_EQ(rb.prepend(data.data(), 2), 0u);
    std::array<std::uint8_t, 2> out{};
    EXPECT_EQ(rb.read(out.data(), 2), 0u);
    EXPECT_EQ(rb.peek(out.data(), 2), 0u);
    EXPECT_TRUE(rb.empty());
    EXPECT_TRUE(rb.full());
}

TEST(RingBuffer, RebindClearsAndChangesCapacity) {
    TestRing ring(4);
    auto &rb = ring.rb;
    const std::array<std::uint8_t, 4> data = {1, 2, 3, 4};
    rb.write(data.data(), 4);

    // 换一块更大的存储：旧数据丢弃（rebind 只在初始化/断连时调用）
    ring.rebind(8);
    EXPECT_EQ(rb.capacity(), 8u);
    EXPECT_EQ(rb.size(), 0u);
    EXPECT_EQ(rb.write(data.data(), 4), 4u);
    std::array<std::uint8_t, 8> out{};
    EXPECT_EQ(rb.read(out.data(), 8), 4u);
    EXPECT_EQ(out[0], 1);
    EXPECT_EQ(out[3], 4);

    // 缩到 0：不再接收数据
    ring.rebind(0);
    EXPECT_EQ(rb.capacity(), 0u);
    EXPECT_TRUE(rb.empty());
    EXPECT_EQ(rb.write(data.data(), 4), 0u);
}
