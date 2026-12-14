#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <exception>
#include <type_traits>

#include "usbipdcpp/core/type.h"

namespace usbipdcpp {

/**
 * @brief 环形序号比较（RFC 1982，TCP 序号同款）：a 是否比 b 新
 *
 * uint32_t 的 seqnum 在长时间运行下会回绕（如内核 vhci 的全局递增
 * seqnum），回绕后简单的 < 比较会取错顺序；本函数在比较距离 < 2^31
 * 内判定可靠（参与比较的挂起请求数不可能达到这个量级）
 */
inline bool seqnum_newer(std::uint32_t a, std::uint32_t b) {
    return static_cast<std::int32_t>(a - b) > 0;
}

inline void if_has_value_than_rethrow(std::exception_ptr e) {
    if (e)
        std::rethrow_exception(e);
}

/**
 * @brief 判断当前平台是否为小端（编译期已知时 consteval，否则运行时探测）
 */
constexpr bool is_little_endian() {
    if consteval {
        return std::endian::native == std::endian::little;
    }
    else {
        std::uint16_t tmp = 0x1234u;
        return *reinterpret_cast<std::uint8_t *>(&tmp) != 0x12u;
    }
}

/**
 * @brief host -> USB 线格式（小端）。
 * USB 描述符与音频/视频载荷中的多字节字段均为小端，与网络字节序相反。
 * std::endian::native 为编译期常量，if constexpr 直接消掉无关分支。
 * 小端平台上原样返回，大端平台上字节交换，保证序列化结果与平台无关。
 */
template<std::unsigned_integral T>
constexpr T htole(T num) {
    if constexpr (std::endian::native == std::endian::little) {
        return num;
    }
    else {
        return std::byteswap(num);
    }
}

/**
 * @brief 容器的容量上限（固定容量容器提供静态 capacity_limit，动态容器无上限）
 */
template<typename Container>
constexpr std::size_t container_capacity_limit() {
    if constexpr (requires { Container::capacity_limit(); }) {
        return Container::capacity_limit();
    }
    else {
        return static_cast<std::size_t>(-1);
    }
}

/**
 * @brief 调整容器长度，随后由调用方整段覆盖
 *
 * 固定容量容器提供 resize_uninitialized() 时跳过新增元素的零初始化；
 * 动态容器没有该接口，退回 resize。用于从主机/后端整段取数据的路径，
 * 避免先零初始化几 KB 再被 memcpy 覆盖。
 * @param container 要调整的容器
 * @param size 新的有效长度
 */
template<typename Container>
void resize_for_overwrite(Container &container, std::size_t size) {
    if constexpr (requires { container.resize_uninitialized(size); }) {
        container.resize_uninitialized(size);
    }
    else {
        container.resize(size);
    }
}

/**
 * @brief 按 USB 线格式（小端）把字段依次追加到任意字节容器
 * 只能处理 unsigned_integral 类型和 supported_data_type 类型：
 * 整数类型调用 htole 后按 sizeof 追加，range 类型直接内存复制。
 * 先预计算总大小并一次 resize，再按 offset 写入，避免反复扩容。
 * 固定容量容器装不下时返回 false 且内容不变。
 * 用于描述符/RNDIS 控制消息构建，与 network.h 的 vector_append_to_net（大端）相对。
 *
 * 参数按值接收：描述符是 packed 结构，字段地址不保证对齐，按 const&
 * 传递会绑定到未对齐引用（ARM 上直接 fault，UBSan 报 reference binding
 * to misaligned address）。按值传递让编译器按 packed 语义做安全加载。
 * 调用发生在描述符构建期，标量/短字符串的复制开销可以忽略。
 *
 * @tparam Container 目标容器
 * @tparam Args 传入数据的类型
 * @param vec 目标容器
 * @param args 要追加的字段
 * @return true 表示全部写入；false 表示容量不足
 */
template<typename Container, typename... Args>
    requires((std::unsigned_integral<std::remove_cvref_t<Args>> || supported_data_type<std::remove_cvref_t<Args>>) &&
             ...)
bool append_le(Container &vec, Args... args) {
    // 描述符写入器直接按“已写/需要写”计数，不持有可扩容缓冲；它提供
    // append_bytes()，由写入器决定能落盘多少、并记录完整长度
    if constexpr (requires { vec.append_bytes(static_cast<const void *>(nullptr), std::size_t{0}); }) {
        auto process = [&](const auto &arg) {
            using RawType = std::remove_cvref_t<decltype(arg)>;
            if constexpr (supported_data_type<RawType>) {
                vec.append_bytes(arg.data(), std::size(arg));
            }
            else {
                const RawType le_value = htole(arg);
                vec.append_bytes(&le_value, sizeof(RawType));
            }
        };
        (process(args), ...);
        return true;
    }
    else {
        // 预计算总大小
        std::size_t total_size = 0;
        auto calc_size = [&](const auto &arg) {
            using RawType = std::remove_cvref_t<decltype(arg)>;
            if constexpr (supported_data_type<RawType>) {
                total_size += std::size(arg);
            }
            else {
                total_size += sizeof(RawType);
            }
        };
        (calc_size(args), ...);

        // 固定容量容器先检查，避免 resize 静默截断
        if (total_size > container_capacity_limit<Container>() - vec.size()) {
            return false;
        }

        // 一次扩容到位
        std::size_t offset = vec.size();
        vec.resize(vec.size() + total_size);

        // 按 offset 依次写入
        auto process = [&](const auto &arg) {
            using RawType = std::remove_cvref_t<decltype(arg)>;
            if constexpr (supported_data_type<RawType>) {
                std::memcpy(vec.data() + offset, arg.data(), std::size(arg));
                offset += std::size(arg);
            }
            else {
                const RawType le_value = htole(arg);
                std::memcpy(vec.data() + offset, &le_value, sizeof(RawType));
                offset += sizeof(RawType);
            }
        };
        (process(args), ...);
        return true;
    }
}

/// 兼容旧调用点：任意容器上的小端追加
template<typename Container, typename... Args>
    requires((std::unsigned_integral<std::remove_cvref_t<Args>> || supported_data_type<std::remove_cvref_t<Args>>) &&
             ...)
void vector_append_to_le(Container &vec, Args... args) {
    (void) append_le(vec, args...);
}
}
