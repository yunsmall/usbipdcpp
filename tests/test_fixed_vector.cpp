#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "usbipdcpp/utils/FixedVector.h"

using namespace usbipdcpp;

namespace {

/// 统计存活实例数，验证 clear/erase/resize 是否析构元素
struct Counted {
    static inline int alive = 0;

    int value = 0;

    Counted() {
        ++alive;
    }
    explicit Counted(int v) : value(v) {
        ++alive;
    }
    Counted(const Counted &other) : value(other.value) {
        ++alive;
    }
    Counted(Counted &&other) noexcept : value(other.value) {
        ++alive;
    }
    Counted &operator=(const Counted &) = default;
    Counted &operator=(Counted &&) noexcept = default;
    ~Counted() {
        --alive;
    }

    static void reset() {
        alive = 0;
    }
};

} // namespace

TEST(FixedVector, EmptyAndCapacity) {
    FixedVector<std::uint8_t, 4> vector;
    EXPECT_TRUE(vector.empty());
    EXPECT_FALSE(vector.full());
    EXPECT_EQ(vector.size(), 0u);
    EXPECT_EQ(vector.capacity(), 4u);
    EXPECT_EQ((FixedVector<std::uint8_t, 4>::capacity_limit()), 4u);
    EXPECT_EQ(vector.data(), vector.begin());
    EXPECT_EQ(vector.begin(), vector.end());
}

TEST(FixedVector, PushUntilFull) {
    FixedVector<int, 3> vector;
    EXPECT_TRUE(vector.try_push_back(1));
    EXPECT_TRUE(vector.try_push_back(2));
    EXPECT_TRUE(vector.try_emplace_back(3));
    EXPECT_TRUE(vector.full());
    EXPECT_EQ(vector.size(), 3u);

    // 满了：try_* 返回 false，内容不变
    EXPECT_FALSE(vector.try_push_back(4));
    EXPECT_FALSE(vector.try_emplace_back(5));
    EXPECT_EQ(vector.size(), 3u);
    EXPECT_EQ(vector[0], 1);
    EXPECT_EQ(vector[1], 2);
    EXPECT_EQ(vector[2], 3);
    EXPECT_EQ(vector.front(), 1);
    EXPECT_EQ(vector.back(), 3);
}

TEST(FixedVector, CountConstructorValueInitializes) {
    FixedVector<int, 4> vector(3);
    ASSERT_EQ(vector.size(), 3u);
    EXPECT_EQ(vector[0], 0);
    EXPECT_EQ(vector[1], 0);
    EXPECT_EQ(vector[2], 0);
    vector.push_back(7);
    EXPECT_TRUE(vector.full());
}

TEST(FixedVector, ClearAndPopDestroyElements) {
    Counted::reset();
    {
        FixedVector<Counted, 4> vector;
        vector.try_emplace_back(1);
        vector.try_emplace_back(2);
        vector.try_emplace_back(3);
        EXPECT_EQ(Counted::alive, 3);
        vector.pop_back();
        EXPECT_EQ(Counted::alive, 2);
        vector.clear();
        EXPECT_EQ(Counted::alive, 0);
        vector.try_emplace_back(4);
        EXPECT_EQ(Counted::alive, 1);
    }
    EXPECT_EQ(Counted::alive, 0);
}

TEST(FixedVector, EraseSingleAndRange) {
    FixedVector<int, 6> vector;
    for (int i = 0; i < 5; ++i) {
        vector.push_back(i);
    }
    auto next = vector.erase(vector.begin() + 1);
    EXPECT_EQ(*next, 2);
    EXPECT_EQ(vector.size(), 4u);
    EXPECT_EQ(vector[0], 0);
    EXPECT_EQ(vector[1], 2);
    EXPECT_EQ(vector[2], 3);
    EXPECT_EQ(vector[3], 4);

    next = vector.erase(vector.begin() + 1, vector.begin() + 3);
    EXPECT_EQ(*next, 4);
    EXPECT_EQ(vector.size(), 2u);
    EXPECT_EQ(vector[0], 0);
    EXPECT_EQ(vector[1], 4);
}

TEST(FixedVector, ResizeGrowAndShrink) {
    Counted::reset();
    FixedVector<Counted, 4> vector(2);
    EXPECT_EQ(Counted::alive, 2);
    vector.resize(4);
    EXPECT_EQ(Counted::alive, 4);
    EXPECT_TRUE(vector.full());
    vector.resize(1);
    EXPECT_EQ(Counted::alive, 1);
    vector.resize(0);
    EXPECT_EQ(Counted::alive, 0);
    EXPECT_TRUE(vector.empty());
}

TEST(FixedVector, ResizeUninitializedGrowsShrinkAndRejectsOverflow) {
    FixedVector<std::uint8_t, 4> vector;
    vector.resize_uninitialized(3);
    ASSERT_EQ(vector.size(), 3u);
    // 只调整长度，随后的整段覆盖由调用方负责
    vector[0] = 1;
    vector[1] = 2;
    vector[2] = 3;
    EXPECT_EQ(vector.data()[2], 3);

    vector.resize_uninitialized(1);
    EXPECT_EQ(vector.size(), 1u);
    EXPECT_EQ(vector[0], 1);

    // 超容量属于调用方不变量错误：Debug 断言、Release abort，不能静默截断
    EXPECT_DEATH(vector.resize_uninitialized(100), "");
}

TEST(FixedVector, CopyAndMove) {
    FixedVector<std::string, 4> source;
    source.push_back("a");
    source.push_back("b");

    FixedVector<std::string, 4> copied(source);
    ASSERT_EQ(copied.size(), 2u);
    EXPECT_EQ(copied[0], "a");
    EXPECT_EQ(copied[1], "b");

    FixedVector<std::string, 4> moved(std::move(source));
    ASSERT_EQ(moved.size(), 2u);
    EXPECT_EQ(moved[0], "a");
    EXPECT_EQ(moved[1], "b");
    EXPECT_TRUE(source.empty());
}

TEST(FixedVector, MoveOnlyElements) {
    FixedVector<std::unique_ptr<int>, 2> vector;
    EXPECT_TRUE(vector.try_emplace_back(std::make_unique<int>(5)));
    EXPECT_TRUE(vector.try_emplace_back(std::make_unique<int>(6)));
    EXPECT_FALSE(vector.try_emplace_back(std::make_unique<int>(7)));
    EXPECT_EQ(*vector[0], 5);
    EXPECT_EQ(*vector[1], 6);
}

TEST(FixedVector, ContiguousStorageAndSpan) {
    FixedVector<int, 4> vector;
    vector.push_back(10);
    vector.push_back(20);
    std::span<int> span = vector.span();
    ASSERT_EQ(span.size(), 2u);
    span[1] = 21;
    EXPECT_EQ(vector[1], 21);
    EXPECT_EQ(&vector[0] + 1, &vector[1]);
}

TEST(FixedVector, InitializerList) {
    FixedVector<int, 4> vector{1, 2, 3};
    ASSERT_EQ(vector.size(), 3u);
    EXPECT_EQ(vector[2], 3);
    FixedVector<int, 2> truncated{1, 2, 3};
    EXPECT_EQ(truncated.size(), 2u);
}

TEST(FixedVector, NoHeapStorageInObject) {
    // 元素直接内嵌在对象里：对象大小至少覆盖 N 个元素
    EXPECT_GE(sizeof(FixedVector<std::uint32_t, 8>), sizeof(std::uint32_t) * 8);
}

TEST(FixedVector, MoveAssignment) {
    FixedVector<std::string, 4> source;
    source.push_back("a");
    source.push_back("b");

    FixedVector<std::string, 4> target;
    target.push_back("old");
    target = std::move(source);
    ASSERT_EQ(target.size(), 2u);
    EXPECT_EQ(target[0], "a");
    EXPECT_EQ(target[1], "b");
    EXPECT_TRUE(source.empty());
}

TEST(FixedVector, SelfAssignment) {
    FixedVector<std::string, 4> vector;
    vector.push_back("a");
    vector.push_back("b");

    vector = vector;
    ASSERT_EQ(vector.size(), 2u);
    EXPECT_EQ(vector[0], "a");

    vector = std::move(vector);
    ASSERT_EQ(vector.size(), 2u);
    EXPECT_EQ(vector[0], "a");
    EXPECT_EQ(vector[1], "b");
}

TEST(FixedVector, EraseEdgeCases) {
    FixedVector<int, 4> vector;
    for (int i = 0; i < 4; ++i) {
        vector.push_back(i);
    }

    // 空区间：不改变内容
    auto it = vector.erase(vector.begin(), vector.begin());
    EXPECT_EQ(it, vector.begin());
    EXPECT_EQ(vector.size(), 4u);

    // 删除首元素
    vector.erase(vector.begin());
    EXPECT_EQ(vector.size(), 3u);
    EXPECT_EQ(vector[0], 1);

    // 删除尾元素
    vector.erase(vector.end() - 1);
    EXPECT_EQ(vector.size(), 2u);
    EXPECT_EQ(vector.back(), 2);

    // 全部删除
    vector.erase(vector.begin(), vector.end());
    EXPECT_TRUE(vector.empty());
}

TEST(FixedVector, ResizeKeepsValuesAndReachesCapacity) {
    FixedVector<int, 4> vector;
    vector.push_back(7);
    vector.push_back(8);
    vector.resize(2);
    EXPECT_EQ(vector[0], 7);
    EXPECT_EQ(vector[1], 8);

    vector.resize(4);
    EXPECT_TRUE(vector.full());
    EXPECT_EQ(vector[0], 7);
    EXPECT_EQ(vector[1], 8);
    EXPECT_EQ(vector[2], 0);
    EXPECT_EQ(vector[3], 0);

    vector.resize(4); // 同大小：不重建、不清值
    EXPECT_EQ(vector[0], 7);
}

TEST(FixedVector, PushBackSelfReference) {
    FixedVector<std::string, 4> vector;
    vector.push_back("value");
    vector.push_back(vector[0]);
    ASSERT_EQ(vector.size(), 2u);
    EXPECT_EQ(vector[1], "value");
}

struct alignas(64) OverAligned {
    int value = 0;
};

TEST(FixedVector, OverAlignedElements) {
    FixedVector<OverAligned, 3> vector(3);
    ASSERT_EQ(vector.size(), 3u);
    const auto address = reinterpret_cast<std::uintptr_t>(vector.data());
    EXPECT_EQ(address % alignof(OverAligned), 0u);
    vector[1].value = 42;
    EXPECT_EQ(vector[1].value, 42);
}

TEST(FixedVector, ConstAccess) {
    FixedVector<int, 3> vector;
    vector.push_back(1);
    vector.push_back(2);
    const auto &const_vector = vector;
    EXPECT_EQ(const_vector.front(), 1);
    EXPECT_EQ(const_vector.back(), 2);
    EXPECT_EQ(const_vector[0], 1);
    EXPECT_EQ(const_vector.span().size(), 2u);
}

// ==================== try_assign ====================

namespace {

struct MoveOnlyValue {
    int value = 0;

    MoveOnlyValue() = default;
    explicit MoveOnlyValue(int v) : value(v) {
    }
    MoveOnlyValue(MoveOnlyValue &&) = default;
    MoveOnlyValue &operator=(MoveOnlyValue &&) = default;
    MoveOnlyValue(const MoveOnlyValue &) = delete;
    MoveOnlyValue &operator=(const MoveOnlyValue &) = delete;
};

} // namespace

TEST(FixedVector, TryAssignWithinCapacityReplacesContents) {
    FixedVector<int, 5> vector;
    vector.push_back(9);

    const int source[] = {1, 2, 3};
    ASSERT_TRUE(vector.try_assign(std::begin(source), std::end(source)));
    ASSERT_EQ(vector.size(), 3u);
    EXPECT_EQ(vector[0], 1);
    EXPECT_EQ(vector[1], 2);
    EXPECT_EQ(vector[2], 3);
}

TEST(FixedVector, TryAssignExactlyCapacity) {
    FixedVector<int, 4> vector;
    const std::vector<int> source{1, 2, 3, 4};
    ASSERT_TRUE(vector.try_assign(source.begin(), source.end()));
    EXPECT_EQ(vector.size(), 4u);
    EXPECT_EQ(vector.back(), 4);
}

TEST(FixedVector, TryAssignOverCapacityLeavesContentsUntouched) {
    FixedVector<int, 3> vector;
    vector.push_back(7);
    vector.push_back(8);

    const std::vector<int> source{1, 2, 3, 4};
    EXPECT_FALSE(vector.try_assign(source.begin(), source.end()));
    ASSERT_EQ(vector.size(), 2u);
    EXPECT_EQ(vector[0], 7);
    EXPECT_EQ(vector[1], 8);
}

TEST(FixedVector, TryAssignEmptyRangeClears) {
    FixedVector<int, 3> vector;
    vector.push_back(1);
    vector.push_back(2);

    const std::vector<int> empty;
    ASSERT_TRUE(vector.try_assign(empty.begin(), empty.end()));
    EXPECT_TRUE(vector.empty());
}

TEST(FixedVector, TryAssignSelfRange) {
    FixedVector<int, 4> vector;
    vector.push_back(1);
    vector.push_back(2);
    vector.push_back(3);

    // 区间指向自己的存储：必须先把源数据搬到临时对象再替换
    ASSERT_TRUE(vector.try_assign(vector.begin(), vector.end()));
    ASSERT_EQ(vector.size(), 3u);
    EXPECT_EQ(vector[0], 1);
    EXPECT_EQ(vector[1], 2);
    EXPECT_EQ(vector[2], 3);
}

TEST(FixedVector, TryAssignMoveIterators) {
    FixedVector<MoveOnlyValue, 3> vector;
    std::vector<MoveOnlyValue> source;
    source.emplace_back(4);
    source.emplace_back(5);

    ASSERT_TRUE(vector.try_assign(std::make_move_iterator(source.begin()),
                                  std::make_move_iterator(source.end())));
    ASSERT_EQ(vector.size(), 2u);
    EXPECT_EQ(vector[0].value, 4);
    EXPECT_EQ(vector[1].value, 5);
}

TEST(FixedVector, TryAssignDestructorBalance) {
    Counted::reset();
    {
        FixedVector<Counted, 4> vector;
        vector.emplace_back(1);
        vector.emplace_back(2);
        ASSERT_EQ(Counted::alive, 2);

        std::vector<Counted> source;
        source.emplace_back(3);
        source.emplace_back(4);
        source.emplace_back(5);
        ASSERT_TRUE(vector.try_assign(source.begin(), source.end()));
        // 原来 2 个已析构；临时对象已析构；当前存活 = 向量里的 3 个 + source 里的 3 个
        EXPECT_EQ(Counted::alive, 6);
        EXPECT_EQ(vector.size(), 3u);
    }
    EXPECT_EQ(Counted::alive, 0);
}
