#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "usbipdcpp/utils/FixedVector.h"

namespace usbipdcpp {

/**
 * @brief 判断端点地址是否合法
 *
 * USB 端点地址只有 bit0-3（端点号）和 bit7（方向）有效，bit4-6 保留为 0。
 * 合法值是 0x00-0x0F 与 0x80-0x8F。
 * @param address 端点地址（含方向位）
 * @return 合法返回 true
 */
[[nodiscard]] constexpr bool valid_endpoint_address(std::uint8_t address) noexcept {
    return (address & 0x70) == 0;
}

/**
 * @brief 把端点地址压缩成 0..31 的槽位下标
 *
 * 低 4 位是端点号，方向位映射到 bit4。调用前必须保证地址合法
 * （见 valid_endpoint_address）；非法地址会得到越界下标。
 * @param address 合法的端点地址
 * @return 0..31 的槽位下标
 */
[[nodiscard]] constexpr std::size_t endpoint_slot(std::uint8_t address) noexcept {
    return static_cast<std::size_t>(address & 0x0F) + ((address & 0x80) != 0 ? 16 : 0);
}

/**
 * @brief 按端点地址索引的定长表
 *
 * 用 32 个内嵌槽位代替 unordered_map：端点数量有 USB 规范硬上限（32），
 * 查找只做一次地址校验和数组下标，没有哈希、没有节点分配，适合 URB 热路径
 * 和 MCU。T 需要可默认构造、可赋值（指针、shared_ptr、bool 等都满足）。
 * @tparam T 槽位元素类型
 */
template<typename T>
class EndpointArray {
public:
    static constexpr std::size_t capacity = 32;

    /**
     * @brief 取地址对应的槽位
     * @param address 端点地址（含方向位）
     * @return 合法地址返回槽位指针；非法地址返回 nullptr
     */
    [[nodiscard]] T *at(std::uint8_t address) noexcept {
        if (!valid_endpoint_address(address)) {
            return nullptr;
        }
        return &slots_[endpoint_slot(address)];
    }

    [[nodiscard]] const T *at(std::uint8_t address) const noexcept {
        if (!valid_endpoint_address(address)) {
            return nullptr;
        }
        return &slots_[endpoint_slot(address)];
    }

    /**
     * @brief 不做校验的槽位访问
     *
     * 只用于调用方已经验证过地址的路径，避免热路径重复分支。
     */
    [[nodiscard]] T &operator[](std::uint8_t address) noexcept {
        return slots_[endpoint_slot(address)];
    }

    [[nodiscard]] const T &operator[](std::uint8_t address) const noexcept {
        return slots_[endpoint_slot(address)];
    }

    /**
     * @brief 写入槽位
     * @return 地址非法返回 false
     */
    bool set(std::uint8_t address, T value) {
        auto *slot = at(address);
        if (slot == nullptr) {
            return false;
        }
        *slot = std::move(value);
        return true;
    }

    /// 清空所有槽位（回到默认值）
    void reset() {
        slots_.fill(T{});
    }

    /// 遍历用：直接访问 32 个槽位（空槽是 T{}）
    [[nodiscard]] std::array<T, capacity> &slots() noexcept {
        return slots_;
    }

    [[nodiscard]] const std::array<T, capacity> &slots() const noexcept {
        return slots_;
    }

private:
    std::array<T, capacity> slots_{};
};

/**
 * @brief 稀疏端点表：地址 -> 0..31 的索引，状态存在紧凑槽位里
 *
 * 适合 EndpointState 这类“本身较大、同时启用的端点通常很少”的对象：
 * 只为真正启用的端点构造 T，容量上限仍是 32，运行期不分配堆内存。
 * 迭代时用 entries()，Entry 里带 address 和 value。
 * @tparam T 端点状态类型
 * @tparam Capacity 最大同时存在的端点数（通常 config::max_endpoints）
 */
template<typename T, std::size_t Capacity>
class SparseEndpointMap {
public:
    struct Entry {
        std::uint8_t address = 0;
        T value{};
    };

    [[nodiscard]] T *find(std::uint8_t address) noexcept {
        const auto index = slot_index(address);
        return index == 0 ? nullptr : &entries_[index - 1].value;
    }

    [[nodiscard]] const T *find(std::uint8_t address) const noexcept {
        const auto index = slot_index(address);
        return index == 0 ? nullptr : &entries_[index - 1].value;
    }

    /**
     * @brief 取或创建地址对应的状态
     * @return 地址非法或容量已满返回 nullptr
     */
    T *emplace(std::uint8_t address) {
        if (auto *existing = find(address); existing != nullptr) {
            return existing;
        }
        if (!valid_endpoint_address(address) || entries_.full()) {
            return nullptr;
        }
        entries_.emplace_back(Entry{address, T{}});
        index_[endpoint_slot(address)] = static_cast<std::uint8_t>(entries_.size());
        return &entries_.back().value;
    }

    /**
     * @brief 删除地址对应的状态
     * @return 地址不存在返回 false
     */
    bool erase(std::uint8_t address) {
        if (!valid_endpoint_address(address)) {
            return false;
        }
        const auto slot = endpoint_slot(address);
        const auto index = index_[slot];
        if (index == 0) {
            return false;
        }
        entries_.erase(entries_.begin() + (index - 1));
        index_[slot] = 0;
        // erase 会把后面的 Entry 前移，它们记录的槽位也要整体重建
        rebuild_index();
        return true;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return entries_.size();
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity;
    }

    [[nodiscard]] bool full() const noexcept {
        return entries_.full();
    }

    [[nodiscard]] bool empty() const noexcept {
        return entries_.empty();
    }

    void clear() noexcept {
        entries_.clear();
        index_.fill(0);
    }

    [[nodiscard]] FixedVector<Entry, Capacity> &entries() noexcept {
        return entries_;
    }

    [[nodiscard]] const FixedVector<Entry, Capacity> &entries() const noexcept {
        return entries_;
    }

private:
    void rebuild_index() noexcept {
        index_.fill(0);
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            index_[endpoint_slot(entries_[i].address)] = static_cast<std::uint8_t>(i + 1);
        }
    }

    [[nodiscard]] std::uint8_t slot_index(std::uint8_t address) const noexcept {
        if (!valid_endpoint_address(address)) {
            return 0;
        }
        return index_[endpoint_slot(address)];
    }

    std::array<std::uint8_t, EndpointArray<T>::capacity> index_{};
    FixedVector<Entry, Capacity> entries_;
};

} // namespace usbipdcpp
