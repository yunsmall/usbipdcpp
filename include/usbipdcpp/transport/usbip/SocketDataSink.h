#pragma once

#include <cstdint>
#include <span>
#include <system_error>

#include <asio.hpp>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/utils/SmallVector.h"

namespace usbipdcpp::usbip {

/**
 * @brief USB/IP 的 socket 数据出口
 *
 * 数据段按 append 顺序收集，等时描述符在 flush 时统一编码并追加到数据之后
 * （USB/IP 线序要求所有包数据在前、描述符在后），最后一次性 writev。
 */
class USBIPDCPP_USBIP_API SocketDataSink : public TransferDataSink {
public:
    /**
     * @brief 构造
     * @param sock 目标 socket，生命周期由调用方保证覆盖到 flush 结束
     */
    explicit SocketDataSink(asio::ip::tcp::socket &sock);

    void append(std::span<const std::byte> data, std::error_code &ec) override;
    void append_iso_descriptor(const IsoPacketDescriptor &descriptor, std::error_code &ec) override;
    void flush(std::error_code &ec) override;
    [[nodiscard]] DirectTransferIo direct_io() noexcept override;

private:
    asio::ip::tcp::socket &sock_;
    SmallVector<asio::const_buffer, 130> buffers_;
    // 描述符的 16 字节线格式副本：flush 时才挂进 buffers_，此时地址已稳定
    SmallVector<array_data_type<16>, 16> descriptor_bytes_;
};

} // namespace usbipdcpp
