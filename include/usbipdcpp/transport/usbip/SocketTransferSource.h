#pragma once

#include <cstdint>
#include <span>
#include <system_error>

#include <asio.hpp>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/transfer/TransferSource.h"

namespace usbipdcpp::usbip {

/**
 * @brief 基于 asio socket 的 TransferSource（USB/IP 服务端默认实现）
 *
 * payload 直接按需从 socket 读取；等时描述符按 USB/IP 线格式解析后转换成
 * 传输无关的 IsoPacketDescriptor。native_handle() 返回 socket 句柄，供存储
 * 后端做 splice 零拷贝。
 */
class USBIPDCPP_USBIP_API SocketTransferSource : public TransferSource {
public:
    /**
     * @param sock 已连接的 socket
     * @param payload_length 本次命令声明的 payload 长度
     * @param num_iso_packets 等时包描述符数量，调用者保证非负
     */
    SocketTransferSource(asio::ip::tcp::socket &sock, std::size_t payload_length, int num_iso_packets);

    [[nodiscard]] std::size_t remaining() const noexcept override {
        return payload_remaining_;
    }
    [[nodiscard]] int iso_packets_remaining() const noexcept override {
        return num_iso_packets_ - iso_read_;
    }

    std::size_t read(std::span<std::byte> dst, std::error_code &ec) override;
    std::size_t read_some(std::span<std::byte> dst, std::error_code &ec) override;
    void read_iso_descriptors(std::span<IsoPacketDescriptor> out, std::error_code &ec) override;
    void skip_remaining(std::error_code &ec) override;
    [[nodiscard]] DirectTransferIo direct_io() noexcept override;

    /**
     * @brief 标记已从 socket 直接消费 n 字节 payload（splice 路径用）
     * @param n 已消费字节数
     */
    void mark_consumed(std::size_t n) noexcept;

private:
    asio::ip::tcp::socket &sock_;
    std::size_t payload_remaining_;
    int num_iso_packets_;
    int iso_read_ = 0;
};

} // namespace usbipdcpp
