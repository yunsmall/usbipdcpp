#include "usbipdcpp/core/transfer/CompletionData.h"

#include <algorithm>
#include <cstring>
#include <span>

#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp {

std::size_t read_completion_data(TransferCompletion &completion, data_type &out,
                                 std::vector<IsoPacketDescriptor> *iso_descriptors,
                                 std::error_code &ec) {
    if (!completion.transfer) {
        return 0;
    }
    auto *op = completion.transfer.get_operator();
    if (!op) {
        return 0;
    }
    const auto buffer = op->transfer_buffer(completion.transfer.get());
    std::size_t appended = 0;
    auto append = [&](std::span<const std::byte> data) {
        if (data.empty()) {
            return;
        }
        const auto old_size = out.size();
        out.resize(old_size + data.size());
        std::memcpy(out.data() + old_size, data.data(), data.size());
        appended += data.size();
    };

    if (completion.number_of_packets > 0) {
        for (std::uint32_t i = 0; i < completion.number_of_packets; ++i) {
            const auto iso = op->get_iso_descriptor(completion.transfer.get(), static_cast<int>(i));
            if (iso_descriptors) {
                iso_descriptors->push_back(iso);
            }
            if (iso.offset > buffer.size() || iso.actual_length > buffer.size() - iso.offset) {
                continue;
            }
            append(buffer.subspan(iso.offset, iso.actual_length));
        }
    }
    else {
        const auto length = std::min<std::size_t>(completion.actual_length, buffer.size());
        append(buffer.first(length));
    }
    if (!buffer.empty() && completion.actual_length > buffer.size()) {
        ec = std::make_error_code(std::errc::no_buffer_space);
    }
    return appended;
}

} // namespace usbipdcpp
