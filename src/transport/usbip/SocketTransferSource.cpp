#include "usbipdcpp/transport/usbip/SocketTransferSource.h"

#include <algorithm>
#include <array>

#include "usbipdcpp/transport/usbip/protocol.h"

namespace usbipdcpp::usbip {

SocketTransferSource::SocketTransferSource(asio::ip::tcp::socket &sock, std::size_t payload_length,
                                           int num_iso_packets) :
    sock_(sock), payload_remaining_(payload_length), num_iso_packets_(num_iso_packets) {
}

std::size_t SocketTransferSource::read(std::span<std::byte> dst, std::error_code &ec) {
    auto n = std::min(dst.size(), payload_remaining_);
    if (n == 0) {
        return 0;
    }
    asio::read(sock_, asio::buffer(dst.data(), n), ec);
    if (ec) {
        return 0;
    }
    payload_remaining_ -= n;
    return n;
}

std::size_t SocketTransferSource::read_some(std::span<std::byte> dst, std::error_code &ec) {
    auto n = std::min(dst.size(), payload_remaining_);
    if (n == 0) {
        return 0;
    }
    auto got = sock_.read_some(asio::buffer(dst.data(), n), ec);
    if (ec) {
        return 0;
    }
    payload_remaining_ -= got;
    return got;
}

void SocketTransferSource::read_iso_descriptors(std::span<IsoPacketDescriptor> out, std::error_code &ec) {
    auto count = std::min(out.size(), static_cast<std::size_t>(num_iso_packets_ - iso_read_));
    for (std::size_t i = 0; i < count; ++i) {
        UsbIpIsoPacketDescriptor wire{};
        wire.from_socket(sock_, ec);
        if (ec) {
            return;
        }
        out[i] = IsoPacketDescriptor{
                .offset = wire.offset,
                .length = wire.length,
                .actual_length = wire.actual_length,
                .status = wire.status,
        };
        ++iso_read_;
    }
}

void SocketTransferSource::skip_remaining(std::error_code &ec) {
    std::array<std::byte, 4096> scratch{};
    while (payload_remaining_ > 0) {
        auto n = std::min(scratch.size(), payload_remaining_);
        asio::read(sock_, asio::buffer(scratch.data(), n), ec);
        if (ec) {
            return;
        }
        payload_remaining_ -= n;
    }
}

namespace {
/**
 * @brief DirectTransferIo::mark_consumed 的转发函数
 * @param context SocketTransferSource 实例
 * @param n 已直接消费的字节数
 */
void mark_consumed_thunk(void *context, std::size_t n) noexcept {
    static_cast<SocketTransferSource *>(context)->mark_consumed(n);
}
} // namespace

DirectTransferIo SocketTransferSource::direct_io() noexcept {
    return DirectTransferIo{
            .handle = static_cast<std::intptr_t>(sock_.native_handle()),
            .context = this,
            .mark_consumed = &mark_consumed_thunk,
    };
}

void SocketTransferSource::mark_consumed(std::size_t n) noexcept {
    payload_remaining_ -= std::min(n, payload_remaining_);
}

} // namespace usbipdcpp
