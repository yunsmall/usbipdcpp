#include "usbipdcpp/transport/usbip/SocketDataSink.h"

#include "usbipdcpp/transport/usbip/protocol.h"

namespace usbipdcpp::usbip {

SocketDataSink::SocketDataSink(asio::ip::tcp::socket &sock) : sock_(sock) {
}

void SocketDataSink::append(std::span<const std::byte> data, std::error_code &ec) {
    if (ec) {
        return;
    }
    buffers_.push_back(asio::buffer(data.data(), data.size()));
}

void SocketDataSink::append_iso_descriptor(const IsoPacketDescriptor &descriptor, std::error_code &ec) {
    if (ec) {
        return;
    }
    UsbIpIsoPacketDescriptor wire{
            .offset = descriptor.offset,
            .length = descriptor.length,
            .actual_length = descriptor.actual_length,
            .status = descriptor.status,
    };
    descriptor_bytes_.push_back(wire.to_bytes());
}

void SocketDataSink::flush(std::error_code &ec) {
    if (ec) {
        return;
    }
    for (auto &bytes: descriptor_bytes_) {
        buffers_.push_back(asio::buffer(bytes));
    }
    if (!buffers_.empty()) {
        asio::write(sock_, buffers_, ec);
    }
}

DirectTransferIo SocketDataSink::direct_io() noexcept {
    return DirectTransferIo{.handle = static_cast<std::intptr_t>(sock_.native_handle())};
}

} // namespace usbipdcpp
