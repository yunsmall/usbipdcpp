// #define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_DEBUG

#include "usbipdcpp/device/VirtualDeviceTransferOperator.h"

#include <spdlog/spdlog.h>
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
using namespace usbipdcpp::device;

using namespace usbipdcpp;

TransferOperator *VirtualDeviceTransferOperator::get_operator_for_ep(std::uint8_t ep) {
    auto it = ep_operators_.find(ep);
    return (it != ep_operators_.end()) ? it->second : &generic_op_;
}

void *VirtualDeviceTransferOperator::alloc_transfer_handle(const TransferRequest &request) {
    // request.endpoint 已含方向位，与注册表键（UsbEndpoint::address）一致
    auto *leaf_op = get_operator_for_ep(request.endpoint);
    return leaf_op->alloc_transfer_handle(request);
}

void VirtualDeviceTransferOperator::free_transfer_handle(void *handle) {
    // leaf op 已存入 TransferHandle，正常路径不会走到这里。
    // 如果走了，说明 caller 没有正确使用 TransferHandle::get_operator()。
    SPDLOG_ERROR("VDTO::free_transfer_handle handle={:p} 不应被调用", static_cast<const void *>(handle));
}

std::size_t VirtualDeviceTransferOperator::get_actual_length(void *handle) {
    return generic_op_.get_actual_length(handle);
}

bool VirtualDeviceTransferOperator::transfer_is_in(void *handle) {
    // 防御路径：正常流程 TransferHandle 在 handler alloc 时绑定 leaf op，
    // 完成序列化不会拿到本路由 op
    return generic_op_.transfer_is_in(handle);
}

IsoPacketDescriptor VirtualDeviceTransferOperator::get_iso_descriptor(void *handle, int index) {
    return generic_op_.get_iso_descriptor(handle, index);
}

void VirtualDeviceTransferOperator::set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) {
    generic_op_.set_iso_descriptor(handle, index, desc);
}

void VirtualDeviceTransferOperator::write_transfer_data(void *handle, TransferDataSink &sink, std::size_t length,
                                                        std::error_code &ec) {
    generic_op_.write_transfer_data(handle, sink, length, ec);
}

void VirtualDeviceTransferOperator::recv_transfer_data(void *handle, TransferSource &source, std::error_code &ec) {
    generic_op_.recv_transfer_data(handle, source, ec);
}
