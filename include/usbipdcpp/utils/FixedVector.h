#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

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

    FixedVector(const FixedVector &other) {
        for (const auto &value: other) {
            emplace_back(value);
        }
    }

    FixedVector &operator=(const FixedVector &other) {
        if (this == &other) {
            return *this;
        }
        clear();
        for (const auto &value: other) {
            emplace_back(value);
        }
        return *this;
    }

    FixedVector(FixedVector &&other) noexcept(std::is_nothrow_move_constructible_v<T>) {
        for (auto &value: other) {
            emplace_back(std::move(value));
        }
        other.clear();
    }

    FixedVector &operator=(FixedVector &&other) noexcept(std::is_nothrow_move_assignable_v<T>) {
        if (this == &other) {
            return *this;
        }
        clear();
        for (auto &value: other) {
            emplace_back(std::move(value));
        }
        other.clear();
        return *this;
    }

    ~FixedVector() {
        clear();
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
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
     * @brief 用区间内容替换全部元素
     * @param first 输入区间起点
     * @param last 输入区间终点
     * @return 元素数不超过容量时替换并返回 true；超过时返回 false 且内容不变
     * @note 约束与 std::vector::assign 一致：要求输入迭代器，且解引用结果可构造 T
     */
    template<std::input_iterator InputIt>
        requires std::constructible_from<T, std::iter_reference_t<InputIt>>
    bool try_assign(InputIt first, InputIt last) {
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

} // namespace usbipdcpp
