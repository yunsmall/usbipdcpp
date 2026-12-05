#pragma once

#include <cstdint>
#include <span>
#include <system_error>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/transfer/DirectTransferIo.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp {

/**
 * @brief 传输完成时的数据出口（传输无关）
 *
 * TransferOperator 在完成 IN 传输时，把包数据和等时描述符追加到本接口，
 * 由具体传输实现决定如何编码与发送：
 * - USB/IP：收集为 asio::const_buffer 序列，flush 时一次 writev；
 * - usbredir：按包生成 usbredir 数据包；
 * - 其他：自定义。
 *
 * 追加的数据段只在 append 调用期间有效（指向 operator 的私有缓冲），
 * 实现不得在 flush 之后继续引用。等时描述符在 flush 时统一编码，以保证
 * "所有包数据在前、描述符在后"的线序。
 */
class USBIPDCPP_CORE_API TransferDataSink {
public:
    virtual ~TransferDataSink() = default;

    /**
     * @brief 追加一段待发送数据
     * @param data 数据段（生命周期仅限本次调用）
     * @param ec 错误码
     */
    virtual void append(std::span<const std::byte> data, std::error_code &ec) = 0;

    /**
     * @brief 追加一个等时包描述符
     * @param descriptor 描述符（实现自行编码）
     * @param ec 错误码
     */
    virtual void append_iso_descriptor(const IsoPacketDescriptor &descriptor, std::error_code &ec) = 0;

    /**
     * @brief 写出已追加的全部内容
     * @param ec 错误码
     */
    virtual void flush(std::error_code &ec) = 0;

    /**
     * @brief 查询直接 I/O 能力（可选）
     *
     * 默认不支持（handle = -1）。只有能暴露底层句柄的传输（如 socket）
     * 才覆写；存储后端据此决定是否走 sendfile/TransmitFile。
     * @return 能力描述；handle < 0 表示不支持
     */
    [[nodiscard]] virtual DirectTransferIo direct_io() noexcept {
        return {};
    }
};

} // namespace usbipdcpp
