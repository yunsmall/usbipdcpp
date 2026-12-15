#pragma once

#include <limits>
#include <optional>
#include <shared_mutex>
#include <system_error>
#include <unordered_map>

#include <spdlog/spdlog.h>

namespace usbipdcpp {
class StringPool {
public:
    /**
     * @brief 尝试分配一个字符串索引；池满返回 nullopt（不抛异常）
     *
     * 设备初始化路径用这个接口，把 STRING_POOL_FULL 通过 error_code
     * 上报，避免在 MCU 等禁用异常的构建里抛异常。
     */
    [[nodiscard]] std::optional<std::uint8_t> try_new_string(const std::wstring &str) {
        std::lock_guard lock(string_pool_mutex);
        return insert_new_locked(str);
    }

    /**
     * @brief 同 try_new_string，但内容相同的字符串复用同一个索引
     *
     * 接口名登记用：UVC 的 VC/VS 默认同名时自然共用同一个 iInterface 索引；
     * 池满返回 nullopt。
     */
    [[nodiscard]] std::optional<std::uint8_t> try_intern_string(const std::wstring &str) {
        std::lock_guard lock(string_pool_mutex);
        for (const auto &[index, value]: string_pool) {
            if (value == str) {
                return index;
            }
        }
        return insert_new_locked(str);
    }

    /**
     * @brief 分配一个字符串索引（池满抛异常）
     * @param str 要登记的字符串
     * @return 1..255 的字符串索引
     * @throw std::system_error 池满（no_buffer_space）
     * @note 设备初始化路径请用 try_new_string，把池满作为 error_code 上报
     */
    [[nodiscard]] std::uint8_t new_string(const std::wstring &str) {
        auto index = try_new_string(str);
        if (!index) {
            SPDLOG_CRITICAL("字符串池用完了");
            throw std::system_error(std::make_error_code(std::errc::no_buffer_space));
        }
        return *index;
    }

    std::optional<std::wstring> get_string(std::uint8_t index) const {
        std::shared_lock lock(string_pool_mutex);
        auto it = string_pool.find(index);
        if (it == string_pool.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    /**
     * @brief 在锁内只读访问字符串，避免枚举路径拷贝 wstring
     *
     * GET_DESCRIPTOR(String) 是主机连上后的运行时路径；get_string 返回
     * optional<wstring> 会复制一份字符串并分配堆。需要逐字节写描述符时
     * 用本函数，在共享锁内直接把内容交给回调。
     * @tparam F 回调类型，参数为 const std::wstring&
     * @param index 字符串索引
     * @param f 回调
     * @return 索引存在并调用回调返回 true
     */
    template<typename F>
    bool with_string(std::uint8_t index, F &&f) const {
        std::shared_lock lock(string_pool_mutex);
        auto it = string_pool.find(index);
        if (it == string_pool.end()) {
            return false;
        }
        f(it->second);
        return true;
    }

    void change_string(std::uint8_t index, const std::wstring &new_str) {
        std::lock_guard lock(string_pool_mutex);
        if (!string_pool.contains(index)) {
            SPDLOG_CRITICAL("字符串索引 {} 无效", index);
            throw std::system_error(std::make_error_code(std::errc::invalid_argument));
        }
        string_pool[index] = new_str;
    }

    void remove_string(std::uint8_t index) {
        std::lock_guard lock(string_pool_mutex);
        string_pool.erase(index);
    }

private:
    /** @brief 在已持锁状态下分配一个空闲索引并写入字符串；池满返回 nullopt */
    [[nodiscard]] std::optional<std::uint8_t> insert_new_locked(const std::wstring &str) {
        // 1..255 全部可分配（0 是保留的 Language ID 索引）；
        // 循环变量用 uint16_t：uint8_t 在 255 处自增会回绕成 0，条件将永不满足
        for (std::uint16_t index = 1; index <= std::numeric_limits<std::uint8_t>::max(); ++index) {
            if (!string_pool.contains(static_cast<std::uint8_t>(index))) {
                string_pool[static_cast<std::uint8_t>(index)] = str;
                return static_cast<std::uint8_t>(index);
            }
        }
        return std::nullopt;
    }

    std::unordered_map<std::uint8_t, std::wstring> string_pool;
    /// get_string 是 const（逻辑只读），锁需要 mutable
    mutable std::shared_mutex string_pool_mutex;
};
}
