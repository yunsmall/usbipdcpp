#include "usbipdcpp/core/transfer/CompletionData.h"

#include <cstring>
#include <span>

#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp {

namespace {

/// 把完成里的 payload/等时描述符收进内存
class VectorDataSink final : public TransferDataSink {
public:
    VectorDataSink(data_type &payload, std::vector<IsoPacketDescriptor> *iso_descriptors) :
        payload_(payload), iso_descriptors_(iso_descriptors) {
    }

    void append(std::span<const std::byte> data, std::error_code &ec) override {
        // 空包（等时零长包）也会走到这里：不清空判断的话空 vector 的
        // data() 是 nullptr，memcpy 的指针参数为 null 属于 UB
        if (ec || data.empty()) {
            return;
        }
        auto old_size = payload_.size();
        payload_.resize(old_size + data.size());
        std::memcpy(payload_.data() + old_size, data.data(), data.size());
        bytes_ += data.size();
    }

    void append_iso_descriptor(const IsoPacketDescriptor &descriptor, std::error_code &ec) override {
        if (ec) {
            return;
        }
        if (iso_descriptors_) {
            iso_descriptors_->push_back(descriptor);
        }
    }

    void flush(std::error_code &ec) override {
        (void) ec;
    }

    [[nodiscard]] std::size_t bytes() const noexcept {
        return bytes_;
    }

private:
    data_type &payload_;
    std::vector<IsoPacketDescriptor> *iso_descriptors_;
    std::size_t bytes_ = 0;
};

} // namespace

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
    VectorDataSink sink(out, iso_descriptors);
    op->write_transfer_data(completion.transfer.get(), sink, completion.actual_length, ec);
    return sink.bytes();
}

} // namespace usbipdcpp
