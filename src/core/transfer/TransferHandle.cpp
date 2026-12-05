#include "usbipdcpp/core/transfer/TransferHandle.h"

#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp {

TransferHandle::TransferHandle(void *handle, TransferOperator *op) : handle_(handle), op_(op) {
}

TransferHandle::TransferHandle(TransferHandle &&other) noexcept : handle_(other.handle_), op_(other.op_) {
    other.handle_ = nullptr;
    other.op_ = nullptr;
}

TransferHandle &TransferHandle::operator=(TransferHandle &&other) noexcept {
    if (this != &other) {
        reset();
        handle_ = other.handle_;
        op_ = other.op_;
        other.handle_ = nullptr;
        other.op_ = nullptr;
    }
    return *this;
}

TransferHandle::~TransferHandle() {
    reset();
}

void TransferHandle::reset() {
    if (handle_ && op_) {
        op_->free_transfer_handle(handle_);
    }
    handle_ = nullptr;
    op_ = nullptr;
}

void *TransferHandle::release() {
    void *tmp = handle_;
    handle_ = nullptr;
    op_ = nullptr;
    return tmp;
}

} // namespace usbipdcpp
