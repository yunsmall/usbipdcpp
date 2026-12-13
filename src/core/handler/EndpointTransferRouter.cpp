#include "usbipdcpp/device/EndpointTransferRouter.h"

#include "usbipdcpp/core/error.h"

namespace usbipdcpp::device {

std::error_code EndpointTransferRouter::register_endpoint_operator(std::uint8_t ep, TransferOperator *op) {
    auto *slot = endpoint_operators_.at(ep);
    if (slot == nullptr) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    if (*slot != nullptr && *slot != op) {
        return make_error_code(ErrorType::ENDPOINT_CONFLICT);
    }
    *slot = op;
    return {};
}

TransferOperator *EndpointTransferRouter::get_operator_for_ep(std::uint8_t ep) {
    auto *slot = endpoint_operators_.at(ep);
    return (slot != nullptr && *slot != nullptr) ? *slot : &generic_op_;
}

void *EndpointTransferRouter::alloc_transfer_handle(const TransferRequest &request,
                                                    std::span<std::byte> storage) {
    return get_operator_for_ep(request.endpoint)->alloc_transfer_handle(request, storage);
}

void EndpointTransferRouter::free_transfer_handle(void *handle) {
    // TransferHandle 在 alloc 时绑定 leaf 算子，正常路径不会走到路由器
    (void) handle;
}

std::size_t EndpointTransferRouter::get_actual_length(void *handle) {
    return generic_op_.get_actual_length(handle);
}

bool EndpointTransferRouter::transfer_is_in(void *handle) {
    return generic_op_.transfer_is_in(handle);
}

IsoPacketDescriptor EndpointTransferRouter::get_iso_descriptor(void *handle, int index) {
    return generic_op_.get_iso_descriptor(handle, index);
}

bool EndpointTransferRouter::set_iso_descriptor(void *handle, int index,
                                                const IsoPacketDescriptor &desc) {
    return generic_op_.set_iso_descriptor(handle, index, desc);
}

} // namespace usbipdcpp::device
