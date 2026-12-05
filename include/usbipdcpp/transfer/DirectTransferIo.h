#pragma once

#include <cstddef>
#include <cstdint>

namespace usbipdcpp {

/**
 * @brief 传输层直接 I/O 能力描述（可选能力）
 *
 * 只有部分传输能提供（如 USB/IP 的 socket）。字节源/数据出口用
 * `direct_io()` 返回本结构：handle 为 -1 表示不支持，调用方回退到普通
 * read/write；支持时调用方可以直接在 handle 上做 sendfile/splice。
 *
 * 这里用 POD 而不是继承/ dynamic_cast：能力查询只需要一次虚函数，没有
 * RTTI 依赖（嵌入式构建常关闭 RTTI），也不会给字节流基类加语义。
 */
struct DirectTransferIo {
    /// 底层句柄（如 socket fd）；-1 表示不支持
    std::intptr_t handle = -1;
    /// mark_consumed 的上下文（实现通常传 this）
    void *context = nullptr;
    /// 标记已从 handle 直接消费 n 字节（数据出口不需要，留空）
    void (*mark_consumed)(void *context, std::size_t n) noexcept = nullptr;
};

} // namespace usbipdcpp
