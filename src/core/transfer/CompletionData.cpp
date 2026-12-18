#include "usbipdcpp/core/transfer/CompletionData.h"

#include <algorithm>
#include <span>

#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp {

std::span<const std::uint8_t> completion_buffer_view(TransferCompletion &completion) {
    if (!completion.transfer) {
        return {};
    }
    auto *op = completion.transfer.get_operator();
    if (!op) {
        return {};
    }
    const auto buffer = op->transfer_buffer(completion.transfer.get());
    return {reinterpret_cast<const std::uint8_t *>(buffer.data()), buffer.size()};
}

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
        // 用 insert 而不是 resize + memcpy：resize 会先把新增元素值初始化为 0，
        // 紧接着又被拷贝覆盖；insert 在容量足够时直接搬移数据
        const auto *begin = reinterpret_cast<const std::uint8_t *>(data.data());
        out.insert(out.end(), begin, begin + data.size());
        appended += data.size();
    };

    if (completion.number_of_packets > 0) {
        for (std::uint32_t i = 0; i < completion.number_of_packets; ++i) {
            const auto iso = op->get_iso_descriptor(completion.transfer.get(), static_cast<int>(i));
            if (iso_descriptors) {
                iso_descriptors->push_back(iso);
            }
            // 描述符可能来自不可信主机：越界的包只跳过数据，不丢整笔完成，
            // 调用方仍能拿到描述符并按自己的策略上报该包失败
            if (iso.offset > buffer.size() || iso.actual_length > buffer.size() - iso.offset) {
                continue;
            }
            append(buffer.subspan(iso.offset, iso.actual_length));
        }
    }
    else {
        // 非等时传输的实际长度可能小于分配长度（短包），只取有效前缀
        const auto length = std::min<std::size_t>(completion.actual_length, buffer.size());
        append(buffer.first(length));
    }
    if (!buffer.empty() && completion.actual_length > buffer.size()) {
        ec = std::make_error_code(std::errc::no_buffer_space);
    }
    return appended;
}

} // namespace usbipdcpp
