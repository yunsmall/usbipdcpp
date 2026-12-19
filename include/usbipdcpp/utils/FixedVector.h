#pragma once

#include <algorithm>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <new>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace usbipdcpp {

/**
 * @brief 固定容量、绝不分配堆内存的连续容器
 *
 * 与 SmallVector 的区别：容量在编译期固定，元素内嵌在对象里，满了不会
 * 迁移到堆。插入接口分两类：
 * - try_push_back / try_emplace_back：满了返回 false，调用方必须在协议层
 *   决定回错误还是丢包（面向不可信主机输入的路径用这组）；
 * - push_back / emplace_back：要求调用方已经证明 size() < capacity()，
 *   满了在 debug 下断言、release 下不插入（内部不变量路径用这组）。
 *
 * 适用于容量有明确上界的热路径：调度器队列、端点/在途表、等时描述符、
 * 通道槽位等。容量上限由 usbipdcpp/utils/BuildConfig.h 的宏配置。
 *
 * @tparam T 元素类型
 * @tparam N 最大元素数量（编译期常量，必须大于 0）
 */
template<typename T, std::size_t N>
class FixedVector {
    static_assert(N > 0, "FixedVector capacity must be greater than 0");

public:
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T &;
    using const_reference = const T &;
    using pointer = T *;
    using const_pointer = const T *;
    using iterator = T *;
    using const_iterator = const T *;

    FixedVector() noexcept = default;

    explicit FixedVector(std::size_t count) {
        resize(count);
    }

    FixedVector(std::initializer_list<T> values) {
        for (const auto &value: values) {
            try_emplace_back(value);
        }
    }

    /// 区间构造：超出容量的部分截断（固定容量语义，不抛异常）
    template<std::input_iterator InputIt>
        requires std::constructible_from<T, std::iter_reference_t<InputIt>>
    FixedVector(InputIt first, InputIt last) {
        for (; first != last && !full(); ++first) {
            emplace_back(*first);
        }
    }

    /// 从任意 range（std::vector/std::array/span 等）隐式构造，超出部分截断
    template<typename Range>
        requires(!std::same_as<std::remove_cvref_t<Range>, FixedVector> &&
                 std::ranges::input_range<Range> &&
                 std::constructible_from<T, std::ranges::range_reference_t<Range>>)
    FixedVector(Range &&range) {
        for (auto &&value: range) {
            if (full()) {
                break;
            }
            emplace_back(std::forward<decltype(value)>(value));
        }
    }

    /// 同 std::vector(count, value)：超出容量截断
    FixedVector(std::size_t count, const T &value) {
        for (std::size_t i = 0; i < count && !full(); ++i) {
            emplace_back(value);
        }
    }

    FixedVector(const FixedVector &other) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            // 零堆数据路径上的消息/传输槽都是可平凡复制的字节，逐元素构造
            // 会把 4KB 帧的搬运压到几十 MB/s
            if (other.size_ > 0) {
                std::memcpy(data(), other.data(), other.size_ * sizeof(T));
            }
            size_ = other.size_;
        }
        else {
            for (const auto &value: other) {
                emplace_back(value);
            }
        }
    }

    FixedVector &operator=(const FixedVector &other) {
        if (this == &other) {
            return *this;
        }
        clear();
        if constexpr (std::is_trivially_copyable_v<T>) {
            if (other.size_ > 0) {
                std::memcpy(data(), other.data(), other.size_ * sizeof(T));
            }
            size_ = other.size_;
        }
        else {
            for (const auto &value: other) {
                emplace_back(value);
            }
        }
        return *this;
    }

    FixedVector(FixedVector &&other) noexcept(std::is_nothrow_move_constructible_v<T>) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            if (other.size_ > 0) {
                std::memcpy(data(), other.data(), other.size_ * sizeof(T));
            }
            size_ = other.size_;
            other.size_ = 0;
        }
        else {
            for (auto &value: other) {
                emplace_back(std::move(value));
            }
            other.clear();
        }
    }

    FixedVector &operator=(FixedVector &&other) noexcept(std::is_nothrow_move_assignable_v<T>) {
        if (this == &other) {
            return *this;
        }
        clear();
        if constexpr (std::is_trivially_copyable_v<T>) {
            if (other.size_ > 0) {
                std::memcpy(data(), other.data(), other.size_ * sizeof(T));
            }
            size_ = other.size_;
            other.size_ = 0;
        }
        else {
            for (auto &value: other) {
                emplace_back(std::move(value));
            }
            other.clear();
        }
        return *this;
    }

    ~FixedVector() {
        clear();
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return N;
    }

    /// 容器可容纳的最大元素数（供通用序列化工具判断是否会溢出）
    [[nodiscard]] static constexpr std::size_t capacity_limit() noexcept {
        return N;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] bool full() const noexcept {
        return size_ == N;
    }

    [[nodiscard]] T *data() noexcept {
        return reinterpret_cast<T *>(storage_);
    }

    [[nodiscard]] const T *data() const noexcept {
        return reinterpret_cast<const T *>(storage_);
    }

    [[nodiscard]] iterator begin() noexcept {
        return data();
    }

    [[nodiscard]] iterator end() noexcept {
        return data() + size_;
    }

    [[nodiscard]] const_iterator begin() const noexcept {
        return data();
    }

    [[nodiscard]] const_iterator end() const noexcept {
        return data() + size_;
    }

    [[nodiscard]] const_iterator cbegin() const noexcept {
        return begin();
    }

    [[nodiscard]] const_iterator cend() const noexcept {
        return end();
    }

    [[nodiscard]] std::span<T> span() noexcept {
        return {data(), size_};
    }

    [[nodiscard]] std::span<const T> span() const noexcept {
        return {data(), size_};
    }

    [[nodiscard]] reference operator[](std::size_t index) noexcept {
        assert(index < size_);
        return data()[index];
    }

    [[nodiscard]] const_reference operator[](std::size_t index) const noexcept {
        assert(index < size_);
        return data()[index];
    }

    [[nodiscard]] reference front() noexcept {
        assert(size_ > 0);
        return data()[0];
    }

    [[nodiscard]] const_reference front() const noexcept {
        assert(size_ > 0);
        return data()[0];
    }

    [[nodiscard]] reference back() noexcept {
        assert(size_ > 0);
        return data()[size_ - 1];
    }

    [[nodiscard]] const_reference back() const noexcept {
        assert(size_ > 0);
        return data()[size_ - 1];
    }

    void clear() noexcept {
        while (size_ > 0) {
            --size_;
            data()[size_].~T();
        }
    }

    void pop_back() noexcept {
        assert(size_ > 0);
        if (size_ == 0) {
            return;
        }
        --size_;
        data()[size_].~T();
    }

    /// 调整元素个数：新增元素值初始化；count 超过容量属于调用方容量证明错误
    void resize(std::size_t count) {
        assert(count <= N);
        if (count > N) {
            count = N;
        }
        while (size_ > count) {
            --size_;
            data()[size_].~T();
        }
        while (size_ < count) {
            new (data() + size_) T();
            ++size_;
        }
    }

    /**
     * @brief 只调整有效长度，不构造新增元素
     *
     * 用于调用方随后会整段覆盖的写入路径（RNDIS 组包等）：resize 对平凡类型
     * 也会逐字节构造零初始化，4KB 帧会先被清零再 memcpy，MCU 上开销明显。
     * 只对可平凡构造/析构的 T 开放，避免跳过非平凡类型的构造。
     * count 超过容量属于调用方容量证明错误：Debug 断言，Release 直接 abort，
     * 不静默截断（否则调用方按缩小后的长度读写会丢数据且难以发现）。
     * @param count 新的有效长度；调用方保证不超过容量
     */
    void resize_uninitialized(std::size_t count) noexcept
        requires std::is_trivially_default_constructible_v<T> && std::is_trivially_destructible_v<T>
    {
        if (count > N) {
            assert(count <= N);
            std::abort();
        }
        size_ = count;
    }

    /**
     * @brief 用区间内容替换全部元素
     * @param first 输入区间起点
     * @param last 输入区间终点
     * @return 元素数不超过容量时替换并返回 true；超过时返回 false 且内容不变
     * @note 约束与 std::vector::assign 一致：要求输入迭代器，且解引用结果可构造 T
     */
    template<std::input_iterator InputIt>
        requires std::constructible_from<T, std::iter_reference_t<InputIt>>
    bool try_assign(InputIt first, InputIt last) {
        // 连续区间 + 可平凡复制：直接 memcpy/memmove（RingBuffer/字节队列的
        // 热路径都是这种，逐元素构造会把吞吐压到几十 MB/s）
        if constexpr (std::contiguous_iterator<InputIt> && std::is_trivially_copyable_v<T>) {
            const auto count = static_cast<std::size_t>(last - first);
            if (count > N) {
                return false;
            }
            const T *source = std::to_address(first);
            const T *begin = data();
            const T *end = data() + size_;
            if (count > 0 && source >= begin && source < end) {
                // 源在自身存储内（自赋值）：允许重叠
                std::memmove(data(), source, count * sizeof(T));
            }
            else if (count > 0) {
                std::memcpy(data(), source, count * sizeof(T));
            }
            size_ = count;
            return true;
        }

        // 先构造临时对象再替换：区间可能指向 *this 自己的存储（自赋值），
        // 先 clear() 会让源数据失效
        FixedVector staging;
        for (; first != last; ++first) {
            if (staging.full()) {
                return false;
            }
            staging.emplace_back(*first);
        }
        clear();
        for (auto &value: staging) {
            emplace_back(std::move(value));
        }
        return true;
    }

    /// 容量已证明时使用；满了在 debug 下断言，release 下不插入
    void push_back(const T &value) {
        assert(!full());
        if (full()) {
            return;
        }
        new (data() + size_) T(value);
        ++size_;
    }

    void push_back(T &&value) {
        assert(!full());
        if (full()) {
            return;
        }
        new (data() + size_) T(std::move(value));
        ++size_;
    }

    template<typename... Args>
    void emplace_back(Args &&...args) {
        assert(!full());
        if (full()) {
            return;
        }
        new (data() + size_) T(std::forward<Args>(args)...);
        ++size_;
    }

    /// 满了返回 false，由调用方决定错误处理
    bool try_push_back(const T &value) {
        if (full()) {
            return false;
        }
        new (data() + size_) T(value);
        ++size_;
        return true;
    }

    bool try_push_back(T &&value) {
        if (full()) {
            return false;
        }
        new (data() + size_) T(std::move(value));
        ++size_;
        return true;
    }

    template<typename... Args>
    bool try_emplace_back(Args &&...args) {
        if (full()) {
            return false;
        }
        new (data() + size_) T(std::forward<Args>(args)...);
        ++size_;
        return true;
    }

    /// 删除指定元素，后续元素前移；返回被删位置的下一个元素
    iterator erase(iterator position) {
        assert(position >= begin() && position < end());
        if (position < begin() || position >= end()) {
            return end();
        }
        auto index = static_cast<std::size_t>(position - begin());
        for (std::size_t i = index; i + 1 < size_; ++i) {
            data()[i] = std::move(data()[i + 1]);
        }
        pop_back();
        return begin() + static_cast<difference_type>(index);
    }

    iterator erase(iterator first, iterator last) {
        assert(first >= begin() && last <= end() && first <= last);
        if (first >= last || first < begin() || last > end()) {
            return first;
        }
        auto first_index = static_cast<std::size_t>(first - begin());
        auto last_index = static_cast<std::size_t>(last - begin());
        const auto removed = last_index - first_index;
        for (std::size_t i = first_index; i + removed < size_; ++i) {
            data()[i] = std::move(data()[i + removed]);
        }
        for (std::size_t i = 0; i < removed; ++i) {
            pop_back();
        }
        return begin() + static_cast<difference_type>(first_index);
    }

private:
    alignas(T) std::byte storage_[sizeof(T) * N];
    std::size_t size_ = 0;
};

/// 与 std::vector 的内容比较（零堆构建的返回类型与普通构建不同，
/// 调用方/测试需要能直接比较同一份期望数据）
template<typename T, std::size_t N, typename U>
    requires std::equality_comparable_with<T, U>
bool operator==(const FixedVector<T, N> &lhs, const std::vector<U> &rhs) {
    return lhs.size() == rhs.size() && std::equal(lhs.begin(), lhs.end(), rhs.begin());
}

template<typename T, std::size_t N, typename U>
    requires std::equality_comparable_with<T, U>
bool operator==(const std::vector<U> &lhs, const FixedVector<T, N> &rhs) {
    return rhs == lhs;
}

} // namespace usbipdcpp
