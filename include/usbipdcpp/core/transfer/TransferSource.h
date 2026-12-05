#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/transfer/DirectTransferIo.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp {

/**
 * @brief 一次 URB 请求的字节源（传输无关）
 *
 * 把“这条请求的 payload 和等时描述符”与具体链路解耦：调用方按自己的节奏
 * 读取（可以一次读满，也可以分块读给设备），框架只保证边界正确。
 *
 * 线上/包内顺序固定为：payload（OUT 方向 transfer_buffer_length 字节，
 * IN 方向 0）然后是 number_of_packets 个等时描述符。payload 必须全部读完之后
 * 才能读描述符；提前读描述符会把 payload 当成描述符解析。
 *
 * 生命周期只在 AbstDeviceHandler::receive_urb 调用期间有效。返回前由传输
 * 适配器调 drain() 兜底：未读完的字节会被丢弃，保证下一条请求从正确位置
 * 开始。
 */
class USBIPDCPP_CORE_API TransferSource {
public:
    virtual ~TransferSource() = default;

    /// payload 剩余字节数（不含等时描述符）
    [[nodiscard]] virtual std::size_t remaining() const noexcept = 0;

    /// 还没读的等时描述符数量
    [[nodiscard]] virtual int iso_packets_remaining() const noexcept = 0;

    /**
     * @brief 读取至多 dst.size() 字节 payload（阻塞到读满该长度或读失败）
     * @param dst 目标缓冲
     * @param ec 错误码
     * @return 实际读取的字节数。dst.size() 大于 remaining() 时只读到
     *         remaining()，这不是错误；remaining() 为 0 时返回 0。读失败
     *         返回 0 并置 ec，remaining() 不变
     */
    virtual std::size_t read(std::span<std::byte> dst, std::error_code &ec) = 0;

    /**
     * @brief 读取一部分 payload（可能少于 dst.size()）
     * @param dst 目标缓冲
     * @param ec 错误码
     * @return 实际读取的字节数；读失败返回 0 并置 ec，已读部分的 remaining()
     *         已同步扣减
     */
    virtual std::size_t read_some(std::span<std::byte> dst, std::error_code &ec) = 0;

    /**
     * @brief 读取等时包描述符
     * @param out 输出缓冲，最多读 out.size() 个
     * @param ec 错误码
     * @note 必须在 payload 全部读完后调用。构造时传入的 num_iso_packets
     *       由调用者保证非负（传输适配器已按协议校验）
     */
    virtual void read_iso_descriptors(std::span<IsoPacketDescriptor> out, std::error_code &ec) = 0;

    /**
     * @brief 丢弃剩余 payload（失败/取消时保持流对齐）
     * @param ec 错误码；读失败时剩余量不变
     */
    virtual void skip_remaining(std::error_code &ec) = 0;

    /**
     * @brief 查询直接 I/O 能力（可选）
     *
     * 默认不支持（handle = -1）。只有能暴露底层句柄的传输（如 socket）
     * 才覆写；存储后端据此决定是否走 sendfile/splice，普通字节源不需要
     * 关心这个函数。
     * @return 能力描述；handle < 0 表示不支持
     */
    [[nodiscard]] virtual DirectTransferIo direct_io() noexcept {
        return {};
    }

    /**
     * @brief 丢弃未读 payload，并读掉未读的等时描述符
     * @param ec 错误码
     * @note 传输适配器在 receive_urb 返回后调用，保证下一条请求的边界正确
     */
    void drain(std::error_code &ec);
};

} // namespace usbipdcpp
