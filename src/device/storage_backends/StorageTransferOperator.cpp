// #define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_DEBUG

#include "usbipdcpp/device/storage_backends/StorageTransferOperator.h"

#include <spdlog/spdlog.h>
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/StorageIoTransfer.h"
using namespace usbipdcpp::device;

using namespace usbipdcpp;

StorageTransferOperator::StorageTransferOperator(MscBulkOnlyHandler *handler) : handler_(handler) {
}

void *StorageTransferOperator::alloc_transfer_handle(const TransferRequest &request,
                                                     std::span<std::byte> storage) {
    // 存储后端直接读写文件/mmap，不使用调用方提供的普通内存
    (void) storage;
    auto *trx = pool_.alloc();
    if (!trx)
        trx = new StorageIoTransfer{};
    // 方向记录契约：transfer_is_in 依赖（协议层按方向决定回发长度）
    trx->is_in = request.is_in();
    trx->buffer_length = request.transfer_buffer_length;
    SPDLOG_DEBUG("STO::alloc handle={:p} dir={} len={}", static_cast<const void *>(trx),
                 trx->is_in ? "IN" : "OUT", request.transfer_buffer_length);
    if (!trx->is_in) {
        trx->external_buf = handler_->prepare_out_buffer(request.transfer_buffer_length, trx);
        SPDLOG_DEBUG("STO::alloc OUT external_buf={:p}", static_cast<const void *>(trx->external_buf));
    }
    return trx;
}

void StorageTransferOperator::free_transfer_handle(void *handle) {
    auto *trx = StorageIoTransfer::from_handle(handle);
    SPDLOG_DEBUG("STO::free handle={:p}", static_cast<const void *>(handle));
    trx->reset();
    if (!pool_.free(trx))
        delete trx;
}

std::size_t StorageTransferOperator::get_actual_length(void *handle) {
    return StorageIoTransfer::from_handle(handle)->actual_length;
}

bool StorageTransferOperator::transfer_is_in(void *handle) {
    return StorageIoTransfer::from_handle(handle)->is_in;
}

IsoPacketDescriptor StorageTransferOperator::get_iso_descriptor(void *, int) {
    // MSC 没有等时传输
    return {};
}

bool StorageTransferOperator::set_iso_descriptor(void *, int, const IsoPacketDescriptor &) {
    return true;
}

std::span<std::byte> StorageTransferOperator::transfer_buffer(void *handle) {
    auto *trx = StorageIoTransfer::from_handle(handle);
    if (trx->is_in) {
        void *buf = trx->external_buf ? trx->external_buf : trx->fallback_data.data();
        if (!buf) {
            return {};
        }
        return {static_cast<std::byte *>(buf), trx->actual_length};
    }
    if (trx->external_buf) {
        return {static_cast<std::byte *>(trx->external_buf), trx->buffer_length};
    }
    trx->fallback_data.resize(trx->buffer_length);
    return {reinterpret_cast<std::byte *>(trx->fallback_data.data()), trx->buffer_length};
}

bool StorageTransferOperator::send_direct(void *handle, DirectTransferIo io, std::size_t length,
                                          std::error_code &ec) {
    auto *trx = StorageIoTransfer::from_handle(handle);
    auto *backend = handler_->get_backend();
    if (!trx->is_in || !trx->direct_io || !backend || io.handle < 0) {
        return false;
    }
    SPDLOG_DEBUG("STO::send handle={:p} len={} lba={} offset={}", static_cast<const void *>(handle), length,
                 trx->file_lba, trx->file_offset);
    if (backend->send_direct(trx->file_lba, trx->file_offset, length, io.handle, ec)) {
        SPDLOG_DEBUG("STO::send direct OK");
        return true;
    }
    // 中途失败时可能已送出部分字节：保留错误，不再回退重发
    if (ec) {
        SPDLOG_DEBUG("STO::send direct failed: {}", ec.message());
        return true;
    }
    return false;
}

bool StorageTransferOperator::receive_direct(void *handle, DirectTransferIo io, std::size_t length,
                                             std::error_code &ec) {
    auto *trx = StorageIoTransfer::from_handle(handle);
    auto *backend = handler_->get_backend();
    if (trx->is_in || !trx->direct_io || !trx->external_buf || !backend || io.handle < 0) {
        return false;
    }
    SPDLOG_DEBUG("STO::recv handle={:p} len={} lba={} offset={}", static_cast<const void *>(handle), length,
                 trx->file_lba, trx->file_offset);
    if (backend->recv_direct(trx->file_lba, trx->file_offset, length, io.handle, ec)) {
        SPDLOG_DEBUG("STO::recv direct OK");
        if (io.mark_consumed) {
            io.mark_consumed(io.context, length);
        }
        handler_->on_out_data_received(trx, length);
        return true;
    }
    // 中途失败时可能已从 socket 读走部分数据：保留错误，不再回退重读
    if (ec) {
        SPDLOG_DEBUG("STO::recv direct failed: {}", ec.message());
        return true;
    }
    return false;
}

void StorageTransferOperator::payload_received(void *handle, std::size_t length) {
    auto *trx = StorageIoTransfer::from_handle(handle);
    if (!trx->is_in) {
        handler_->on_out_data_received(trx, length);
    }
}
