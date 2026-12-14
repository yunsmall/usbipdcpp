#pragma once

#include <algorithm>
#include <cstdint>

namespace usbipdcpp {

/**
 * @brief 把设备模型给出的下一笔 OUT 长度提示换算成可预挂的请求长度
 *
 * USB/IP 等 URB 传输层，以及经 `VirtualDeviceUrbBridge` 提交内部请求的
 * raw-gadget，在设备完成后拿到 next_out_transfer_length，
 * 按本函数决定下一笔 OUT 请求挂多长。规则统一在这里，两个传输层只负责
 * 提供自己的单笔上限和“提示不可用”时的默认长度。
 *
 * 提示必须向下对齐到端点包长：UDC 只在请求被填满或收到短包/ZLP 时完成它，
 * 非整包长度的请求可能永远等不到完成。上限用于约束单笔缓冲的内存占用。
 *
 * @param hint 完成里的 next_out_transfer_length，0 = 无提示
 * @param mps 端点 max_packet_size；0 表示端点未启用（无有效包长）
 * @param max_length 本传输支持的单笔请求上限；0 = 不使用提示
 * @return 包长整数倍、不超过 max_length 的长度；0 = 提示不可用
 */
inline std::uint32_t align_out_request_length(std::uint32_t hint, std::uint32_t mps,
                                              std::uint32_t max_length) {
    if (hint == 0 || mps == 0 || max_length == 0) {
        return 0;
    }
    const auto capped = std::min(hint, max_length);
    const auto aligned = capped - capped % mps;
    // 上限或提示本身不足一包：没有可预挂的长度
    return aligned < mps ? 0 : aligned;
}

/**
 * @brief 同 align_out_request_length，提示不可用时退回一个包
 *
 * 适用于没有“默认请求长度”配置的传输层（raw-gadget）：一包请求是唯一
 * 不依赖主机补 ZLP 的安全长度。
 *
 * @param hint 完成里的 next_out_transfer_length，0 = 无提示
 * @param mps 端点 max_packet_size
 * @param max_length 本传输支持的单笔请求上限
 * @return 下一笔请求长度；mps 为 0 时原样返回提示（端点未启用，调用方不应走到）
 */
inline std::uint32_t out_request_length_or_packet(std::uint32_t hint, std::uint32_t mps,
                                                  std::uint32_t max_length) {
    if (mps == 0) {
        return hint;
    }
    const auto aligned = align_out_request_length(hint, mps, max_length);
    return aligned == 0 ? mps : aligned;
}

} // namespace usbipdcpp
