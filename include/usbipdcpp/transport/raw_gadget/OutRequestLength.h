#pragma once

#include <algorithm>
#include <cstdint>

namespace usbipdcpp::raw_gadget {

/// OUT 请求的长度上限：完成提示超过它时按上限取整，避免为单笔请求分配
/// 不受控的内存（提示来自 MSC 数据阶段总长等，可以被主机报得很大；
/// 超过上限的部分只是多拆几笔，事件数不会回到按包拆的数量级）
inline constexpr std::uint32_t max_out_request_length = 64 * 1024;

/**
 * @brief 由设备模型的完成提示计算下一笔 OUT 请求长度
 *
 * 提示为 0（没有后续数据量信息）时退回一包；有提示时向下对齐到端点包长，
 * 并夹在 [mps, max_out_request_length] 内。对齐后不足一包说明提示本身小于
 * 一个包，按一包收（主机的最后一包是短包，能正常结束请求）。
 *
 * @param hint 完成里的 next_out_transfer_length，0 = 无提示
 * @param mps 端点 max_packet_size，端点启用后不会为 0
 * @return 下一笔 EP_READ 的缓冲长度
 */
inline std::uint32_t next_out_request_length(std::uint32_t hint, std::uint32_t mps) {
    if (mps == 0) {
        // 端点未启用时不应有 OUT worker；这里只避免除零，长度原样返回
        return hint;
    }
    if (hint == 0) {
        return mps;
    }
    const auto capped = std::min(hint, max_out_request_length);
    const auto aligned = capped - capped % mps;
    return aligned < mps ? mps : aligned;
}

} // namespace usbipdcpp::raw_gadget
