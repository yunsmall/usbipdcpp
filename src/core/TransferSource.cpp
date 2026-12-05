#include "usbipdcpp/core/transfer/TransferSource.h"

#include <algorithm>

#include "usbipdcpp/utils/SmallVector.h"

namespace usbipdcpp {

void TransferSource::drain(std::error_code &ec) {
    std::error_code skip_ec;
    if (remaining() != 0) {
        skip_remaining(skip_ec);
        if (skip_ec && !ec) {
            ec = skip_ec;
        }
    }
    auto iso_left = iso_packets_remaining();
    if (iso_left > 0 && !ec) {
        // 描述符数量由协议层限制（<=1024），常见情况用内联存储避免小分配
        SmallVector<IsoPacketDescriptor, 16> scratch(static_cast<std::size_t>(iso_left));
        read_iso_descriptors(std::span(scratch.data(), scratch.size()), ec);
    }
}

} // namespace usbipdcpp
