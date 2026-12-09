#pragma once

#include <cstddef>

/**
 * @brief 构建期容量上限（固定容量容器使用）
 *
 * 这些值决定 FixedVector 的内嵌数组大小，必须按设备实际情况配置：
 * - PC / 服务器默认取兼容值；
 * - MCU 上通过 CMake cache 变量覆盖（-DUSBIPDCPP_MAX_ENDPOINTS=4 ...），
 *   或者直接在编译命令里定义同名宏；
 * - 下游用户引入库时只需要设置这些构建参数，不需要修改库源码。
 *
 * 超过上限的**主机输入**必须在协议层被拒绝或丢弃，不能让它进入固定容器；
 * 内部路径超过上限属于容量证明错误，FixedVector 会在 debug 下断言。
 */

#ifndef USBIPDCPP_MAX_ENDPOINTS
#define USBIPDCPP_MAX_ENDPOINTS 32
#endif

#ifndef USBIPDCPP_MAX_RNDIS_FRAMES
#define USBIPDCPP_MAX_RNDIS_FRAMES 16
#endif

#ifndef USBIPDCPP_MAX_IADS
#define USBIPDCPP_MAX_IADS 8
#endif

// 运行期零堆分配的预分配上限（0 = 不启用，保持按需分配的桌面/服务器行为）
// 启用后这些容量在初始化阶段一次性分配，运行期 resize/assign 不再分配；
// 超过上限的请求属于配置错误，由调用方拒绝（传输句柄分配失败/设备停止）

#ifndef USBIPDCPP_TRANSFER_DATA_BYTES
#define USBIPDCPP_TRANSFER_DATA_BYTES 0
#endif

#ifndef USBIPDCPP_MAX_CACHED_TRANSFER_BYTES
#define USBIPDCPP_MAX_CACHED_TRANSFER_BYTES (64 * 1024)
#endif

#ifndef USBIPDCPP_TRANSFER_MAX_ISO_PACKETS
#define USBIPDCPP_TRANSFER_MAX_ISO_PACKETS 0
#endif

#ifndef USBIPDCPP_TRANSFER_POOL_HEAP_FALLBACK
#define USBIPDCPP_TRANSFER_POOL_HEAP_FALLBACK 1
#endif

#ifndef USBIPDCPP_DCD_BUFFER_BYTES
#define USBIPDCPP_DCD_BUFFER_BYTES 0
#endif

#ifndef USBIPDCPP_IN_PENDING_REQUESTS
#define USBIPDCPP_IN_PENDING_REQUESTS 0
#endif

#ifndef USBIPDCPP_IN_MESSAGE_SLOTS
#define USBIPDCPP_IN_MESSAGE_SLOTS 0
#endif

#ifndef USBIPDCPP_IN_MESSAGE_BYTES
#define USBIPDCPP_IN_MESSAGE_BYTES 0
#endif

#ifndef USBIPDCPP_IN_STREAM_SCRATCH_BYTES
#define USBIPDCPP_IN_STREAM_SCRATCH_BYTES 0
#endif

namespace usbipdcpp::config {

inline constexpr std::size_t max_endpoints = USBIPDCPP_MAX_ENDPOINTS;
inline constexpr std::size_t max_rndis_frames = USBIPDCPP_MAX_RNDIS_FRAMES;
inline constexpr std::size_t max_iads = USBIPDCPP_MAX_IADS;
inline constexpr std::size_t transfer_data_bytes = USBIPDCPP_TRANSFER_DATA_BYTES;
inline constexpr std::size_t max_cached_transfer_bytes = USBIPDCPP_MAX_CACHED_TRANSFER_BYTES;
inline constexpr std::size_t max_iso_packets = USBIPDCPP_TRANSFER_MAX_ISO_PACKETS;
inline constexpr bool transfer_pool_heap_fallback = USBIPDCPP_TRANSFER_POOL_HEAP_FALLBACK != 0;
inline constexpr std::size_t dcd_buffer_bytes = USBIPDCPP_DCD_BUFFER_BYTES;
inline constexpr std::size_t in_pending_requests = USBIPDCPP_IN_PENDING_REQUESTS;
inline constexpr std::size_t in_message_slots = USBIPDCPP_IN_MESSAGE_SLOTS;
inline constexpr std::size_t in_message_bytes = USBIPDCPP_IN_MESSAGE_BYTES;
inline constexpr std::size_t in_stream_scratch_bytes = USBIPDCPP_IN_STREAM_SCRATCH_BYTES;

static_assert(max_endpoints > 0, "USBIPDCPP_MAX_ENDPOINTS must be greater than 0");
static_assert(max_rndis_frames > 0, "USBIPDCPP_MAX_RNDIS_FRAMES must be greater than 0");
static_assert(max_iads > 0, "USBIPDCPP_MAX_IADS must be greater than 0");
static_assert(in_message_slots == 0 || in_message_bytes > 0,
              "USBIPDCPP_IN_MESSAGE_BYTES must be greater than 0 when USBIPDCPP_IN_MESSAGE_SLOTS is enabled");

} // namespace usbipdcpp::config
