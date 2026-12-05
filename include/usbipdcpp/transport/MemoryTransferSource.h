#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>

#include "usbipdcpp/core/transfer/TransferSource.h"

namespace usbipdcpp {

/**
 * @brief 基于内存缓冲的 TransferSource
 *
 * 不持有数据：payload 与等时描述符由调用方保证在 receive_urb 调用期间有效。
 * 适用于进程内传输（loopback）、usbredir/raw-gadget 等已经把整条请求读进
 * 内存的适配器。读取是纯指针推进，没有分配和拷贝。
 */
class MemoryTransferSource final : public TransferSource {
public:
    /**
     * @param payload 本次请求的 payload（IN 方向为空）
     * @param iso_descriptors 等时包描述符，按协议顺序
     */
    explicit MemoryTransferSource(std::span<const std::byte> payload = {},
                                  std::span<const IsoPacketDescriptor> iso_descriptors = {}) :
        payload_(payload), iso_descriptors_(iso_descriptors) {
    }

    [[nodiscard]] std::size_t remaining() const noexcept override {
        return payload_.size() - payload_pos_;
    }

    [[nodiscard]] int iso_packets_remaining() const noexcept override {
        return static_cast<int>(iso_descriptors_.size() - iso_pos_);
    }

    std::size_t read(std::span<std::byte> dst, std::error_code &ec) override {
        (void) ec;
        auto n = std::min(dst.size(), remaining());
        if (n != 0) {
            std::memcpy(dst.data(), payload_.data() + payload_pos_, n);
            payload_pos_ += n;
        }
        return n;
    }

    std::size_t read_some(std::span<std::byte> dst, std::error_code &ec) override {
        return read(dst, ec);
    }

    void read_iso_descriptors(std::span<IsoPacketDescriptor> out, std::error_code &ec) override {
        (void) ec;
        auto n = std::min(out.size(), iso_descriptors_.size() - iso_pos_);
        if (n != 0) {
            std::copy_n(iso_descriptors_.begin() + static_cast<std::ptrdiff_t>(iso_pos_), n, out.begin());
            iso_pos_ += n;
        }
    }

    void skip_remaining(std::error_code &ec) override {
        (void) ec;
        payload_pos_ = payload_.size();
    }

private:
    std::span<const std::byte> payload_;
    std::span<const IsoPacketDescriptor> iso_descriptors_;
    std::size_t payload_pos_ = 0;
    std::size_t iso_pos_ = 0;
};

} // namespace usbipdcpp
