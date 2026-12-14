#pragma once

#include <cstddef>

/**
 * @brief 构建期容量与设备模型运行期零堆预算
 *
 * 契约：**只约束设备模型路径（`DcdBackend` 与 raw-gadget 传输路径共用的 DeviceHandler 与各设备
 * 类）在初始化/连接建立完成后的主机流量处理阶段不分配堆内存**。初始化、
 * 装配、线程创建允许分配；USB/IP、usbredir、loopback 等传输层与软件等时
 * 节拍不在本契约内。
 *
 * 所有预算项统一语义：0 = 不设上限/按需分配，非 0 = 预算值。
 *
 * 配置优先级（CMake 构建由 CMake 解析成最终数字后下发宏）：
 *   1. 显式单项：-DUSBIPDCPP_XXX=数字
 *   2. 配置档：-DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON（未显式覆盖的预算项取 MCU 默认值）
 *   3. 默认：0（无上限）
 *
 * 非 CMake 构建（如 ESP-IDF 直接定义宏）时，本文件用同一套规则解析：
 * 只定义 USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=1 即可获得 MCU 默认值，单项宏可覆盖。
 *
 * `USBIPDCPP_MAX_ENDPOINTS` 是 USB 规范硬上限（数据端点最多 32），
 * 不是人为预算；其余 `USBIPDCPP_MAX_RNDIS_FRAMES` 为 0 时表示动态。
 */

#ifndef USBIPDCPP_DEVICE_RUNTIME_NO_HEAP
#define USBIPDCPP_DEVICE_RUNTIME_NO_HEAP 0
#endif

/// 单项未显式定义时按配置档取默认值
#define USBIPDCPP_BUDGET_DEFAULT(mcu_default, unlimited_default) \
    (USBIPDCPP_DEVICE_RUNTIME_NO_HEAP ? (mcu_default) : (unlimited_default))

#ifndef USBIPDCPP_MAX_ENDPOINTS
#define USBIPDCPP_MAX_ENDPOINTS 32
#endif

#ifndef USBIPDCPP_MAX_RNDIS_FRAMES
#define USBIPDCPP_MAX_RNDIS_FRAMES 0
#endif

#ifndef USBIPDCPP_MAX_CACHED_TRANSFER_BYTES
#define USBIPDCPP_MAX_CACHED_TRANSFER_BYTES (64 * 1024)
#endif

#ifndef USBIPDCPP_TRANSFER_PAYLOAD_BYTES
#define USBIPDCPP_TRANSFER_PAYLOAD_BYTES USBIPDCPP_BUDGET_DEFAULT(4096, 0)
#endif

#ifndef USBIPDCPP_TRANSFER_ISO_PACKETS
#define USBIPDCPP_TRANSFER_ISO_PACKETS USBIPDCPP_BUDGET_DEFAULT(8, 0)
#endif

#ifndef USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP
#define USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP USBIPDCPP_BUDGET_DEFAULT(0, 1)
#endif

#ifndef USBIPDCPP_DCD_ENDPOINT_BYTES
#define USBIPDCPP_DCD_ENDPOINT_BYTES USBIPDCPP_BUDGET_DEFAULT(4096, 0)
#endif

#ifndef USBIPDCPP_DCD_CONTROL_BYTES
#define USBIPDCPP_DCD_CONTROL_BYTES USBIPDCPP_BUDGET_DEFAULT(4096, 0)
#endif

#ifndef USBIPDCPP_IN_REQUESTS_PER_ENDPOINT
#define USBIPDCPP_IN_REQUESTS_PER_ENDPOINT USBIPDCPP_BUDGET_DEFAULT(8, 0)
#endif

#ifndef USBIPDCPP_IN_MESSAGE_SLOTS
#define USBIPDCPP_IN_MESSAGE_SLOTS USBIPDCPP_BUDGET_DEFAULT(8, 0)
#endif

#ifndef USBIPDCPP_IN_MESSAGE_BYTES
#define USBIPDCPP_IN_MESSAGE_BYTES USBIPDCPP_BUDGET_DEFAULT(1024, 0)
#endif

#ifndef USBIPDCPP_IN_STREAM_SCRATCH_BYTES
#define USBIPDCPP_IN_STREAM_SCRATCH_BYTES USBIPDCPP_BUDGET_DEFAULT(256, 0)
#endif

#ifndef USBIPDCPP_OUT_MESSAGE_SLOTS
#define USBIPDCPP_OUT_MESSAGE_SLOTS USBIPDCPP_BUDGET_DEFAULT(8, 0)
#endif

// 单个 OUT 消息槽必须容纳一笔完整的设备模型传输：零堆档下单笔传输本身
// 受 USBIPDCPP_TRANSFER_PAYLOAD_BYTES 限制，超过它的 URB 分配不到传输对象
#ifdef USBIPDCPP_OUT_MESSAGE_BYTES
// 显式覆盖
#else
#define USBIPDCPP_OUT_MESSAGE_BYTES USBIPDCPP_BUDGET_DEFAULT(USBIPDCPP_TRANSFER_PAYLOAD_BYTES, 0)
#endif

// 字节流 OUT 端点的环形缓冲同样按单笔最大传输配置，保证整笔放得下
#ifdef USBIPDCPP_OUT_STREAM_BYTES
// 显式覆盖
#else
#define USBIPDCPP_OUT_STREAM_BYTES USBIPDCPP_BUDGET_DEFAULT(USBIPDCPP_TRANSFER_PAYLOAD_BYTES, 0)
#endif

namespace usbipdcpp::config {

inline constexpr bool device_runtime_no_heap = USBIPDCPP_DEVICE_RUNTIME_NO_HEAP != 0;
inline constexpr std::size_t max_endpoints = USBIPDCPP_MAX_ENDPOINTS;
inline constexpr std::size_t max_cached_transfer_bytes = USBIPDCPP_MAX_CACHED_TRANSFER_BYTES;
inline constexpr std::size_t max_rndis_frames = USBIPDCPP_MAX_RNDIS_FRAMES;

inline constexpr std::size_t transfer_payload_bytes = USBIPDCPP_TRANSFER_PAYLOAD_BYTES;
inline constexpr std::size_t transfer_iso_packets = USBIPDCPP_TRANSFER_ISO_PACKETS;
inline constexpr bool transfer_pool_allow_heap = USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP != 0;
inline constexpr std::size_t dcd_endpoint_bytes = USBIPDCPP_DCD_ENDPOINT_BYTES;
inline constexpr std::size_t dcd_control_bytes = USBIPDCPP_DCD_CONTROL_BYTES;
inline constexpr std::size_t in_requests_per_endpoint = USBIPDCPP_IN_REQUESTS_PER_ENDPOINT;
inline constexpr std::size_t in_message_slots = USBIPDCPP_IN_MESSAGE_SLOTS;
inline constexpr std::size_t in_message_bytes = USBIPDCPP_IN_MESSAGE_BYTES;
inline constexpr std::size_t in_stream_scratch_bytes = USBIPDCPP_IN_STREAM_SCRATCH_BYTES;
inline constexpr std::size_t out_message_slots = USBIPDCPP_OUT_MESSAGE_SLOTS;
inline constexpr std::size_t out_message_bytes = USBIPDCPP_OUT_MESSAGE_BYTES;
inline constexpr std::size_t out_stream_bytes = USBIPDCPP_OUT_STREAM_BYTES;

/// RNDIS 聚合帧的内联容量：显式覆盖优先；否则零堆档按传输预算推导
/// （RNDIS 头最小 44 字节，单笔传输最多聚合这么多帧）；都不是则 0 = 动态
inline constexpr std::size_t rndis_inline_frames =
        max_rndis_frames > 0
                ? max_rndis_frames
                : (transfer_payload_bytes == 0 ? 0 : transfer_payload_bytes / 44 + 1);

static_assert(max_endpoints >= 1 && max_endpoints <= 32,
              "USBIPDCPP_MAX_ENDPOINTS must be in 1..32 (USB specification limit)");
static_assert(in_message_slots == 0 || in_message_bytes > 0,
              "USBIPDCPP_IN_MESSAGE_BYTES must be greater than 0 when USBIPDCPP_IN_MESSAGE_SLOTS is enabled");
static_assert(out_message_slots == 0 || out_message_bytes > 0,
              "USBIPDCPP_OUT_MESSAGE_BYTES must be greater than 0 when USBIPDCPP_OUT_MESSAGE_SLOTS is enabled");
static_assert(!device_runtime_no_heap || transfer_payload_bytes > 0,
              "device-runtime-no-heap profile requires USBIPDCPP_TRANSFER_PAYLOAD_BYTES > 0");
static_assert(!device_runtime_no_heap || in_message_slots > 0,
              "device-runtime-no-heap profile requires USBIPDCPP_IN_MESSAGE_SLOTS > 0");
static_assert(!device_runtime_no_heap || in_stream_scratch_bytes > 0,
              "device-runtime-no-heap profile requires USBIPDCPP_IN_STREAM_SCRATCH_BYTES > 0");
static_assert(!device_runtime_no_heap || out_message_slots > 0,
              "device-runtime-no-heap profile requires USBIPDCPP_OUT_MESSAGE_SLOTS > 0");
static_assert(!device_runtime_no_heap || out_message_bytes > 0,
              "device-runtime-no-heap profile requires USBIPDCPP_OUT_MESSAGE_BYTES > 0");
static_assert(!device_runtime_no_heap || out_stream_bytes > 0,
              "device-runtime-no-heap profile requires USBIPDCPP_OUT_STREAM_BYTES > 0");

} // namespace usbipdcpp::config
