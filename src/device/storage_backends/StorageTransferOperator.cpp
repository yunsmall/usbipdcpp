// #define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_DEBUG

#include "usbipdcpp/device/storage_backends/StorageTransferOperator.h"

#include <spdlog/spdlog.h>
#include "usbipdcpp/core/transfer/TransferSource.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/StorageIoTransfer.h"
using namespace usbipdcpp::device;

using namespace usbipdcpp;

StorageTransferOperator::StorageTransferOperator(MscBulkOnlyHandler *handler) : handler_(handler) {
}

void *StorageTransferOperator::alloc_transfer_handle(const TransferRequest &request) {
    auto *trx = pool_.alloc();
    if (!trx)
        trx = new StorageIoTransfer{};
    // 方向记录契约：transfer_is_in 依赖（协议层按方向决定回发长度）
    trx->is_in = request.is_in();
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

void StorageTransferOperator::set_iso_descriptor(void *, int, const IsoPacketDescriptor &) {
}

void StorageTransferOperator::write_transfer_data(void *handle, TransferDataSink &sink, std::size_t length,
                                                  std::error_code &ec) {
    auto *trx = StorageIoTransfer::from_handle(handle);
    auto *backend = handler_->get_backend();

    SPDLOG_DEBUG("STO::send handle={:p} len={} direct_io={} lba={} offset={} ext_buf={:p}",
                 static_cast<const void *>(handle), length, trx->direct_io, trx->file_lba, trx->file_offset,
                 static_cast<const void *>(trx->external_buf));

    // 仅 mmap READ 走零拷贝 sendfile/TransmitFile，CSW 等 fallback 数据不碰文件。
    // 只有传输层提供直接 I/O 能力（如 USB/IP 的 socket）时才能零拷贝；
    // usbredir/回环的 direct_io().handle 为 -1，走下面的普通发送。
    const auto direct = sink.direct_io();
    if (trx->direct_io && backend && direct.handle >= 0 &&
        backend->send_direct(trx->file_lba, trx->file_offset, length, direct.handle, ec)) {
        SPDLOG_DEBUG("STO::send direct OK");
        return;
    }
    // 零拷贝中途失败时可能已送出部分字节（ec 非空）：从头重发整段会让主机收到
    // 重复数据，直接保留错误上报；只有"平台不支持"（ec 为空、未传输）才回退
    if (ec) {
        SPDLOG_DEBUG("STO::send direct failed: {}", ec.message());
        return;
    }

    // 回退：从 external_buf / fallback_data 发送
    void *buf = trx->external_buf ? trx->external_buf : trx->fallback_data.data();
    SPDLOG_DEBUG("STO::send fallback buf={:p}", static_cast<const void *>(buf));
    sink.append({static_cast<const std::byte *>(buf), length}, ec);
    sink.flush(ec);
}

void StorageTransferOperator::recv_transfer_data(void *handle, TransferSource &source, std::error_code &ec) {
    auto *trx = StorageIoTransfer::from_handle(handle);
    // IN 方向没有输入数据：数据由 handler 在处理 URB 时生成、写入
    // write_transfer_data。不能把空 source 当 OUT 交给状态机，否则预挂的
    // IN URB 会被当成 0 字节 CBW 解析，污染 BOT 状态机（DCD 后端会预挂）
    if (trx->is_in) {
        return;
    }
    auto *backend = handler_->get_backend();
    const auto length = source.remaining();

    // 0 长度 OUT 是主机发的 ZLP（URB_ZERO_PACKET，用于结束正好整包对齐的
    // 传输）。BOT 的数据阶段长度由 CBW 决定，不存在 0 字节数据阶段，不能
    // 交给 MSC 状态机解析；该 transfer 仍会由 handle_bulk_transfer 正常 ack
    if (length == 0) {
        return;
    }

    SPDLOG_DEBUG("STO::recv handle={:p} len={} direct_io={} lba={} offset={} ext_buf={:p}",
                 static_cast<const void *>(handle), length, trx->direct_io, trx->file_lba, trx->file_offset,
                 static_cast<const void *>(trx->external_buf));

    // 仅 mmap WRITE 走零拷贝 splice，CBW/staging 数据不碰文件。
    // 传输层没有直接 I/O 能力（usbredir/回环）时走下面普通读取。
    const auto direct = source.direct_io();
    if (trx->direct_io && trx->external_buf && backend && direct.handle >= 0 &&
        backend->recv_direct(trx->file_lba, trx->file_offset, length, direct.handle, ec)) {
        SPDLOG_DEBUG("STO::recv direct OK");
        if (direct.mark_consumed) {
            direct.mark_consumed(direct.context, length);
        }
        handler_->on_out_data_received(trx, length);
        return;
    }
    // 零拷贝中途失败时可能已从 socket 读走部分数据并写入文件（ec 非空）：回退
    // 从头再读整段会把后续字节写到错误偏移，直接保留错误上报；只有"平台不支持"
    // （ec 为空、未读取）才回退
    if (ec) {
        SPDLOG_DEBUG("STO::recv direct failed: {}", ec.message());
        return;
    }

    // 回退：直读到 external_buf 或 fallback_data
    if (trx->external_buf) {
        SPDLOG_DEBUG("STO::recv fallback ext_buf={:p}", static_cast<const void *>(trx->external_buf));
        source.read({static_cast<std::byte *>(trx->external_buf), length}, ec);
    }
    else {
        SPDLOG_DEBUG("STO::recv fallback resize={}", length);
        trx->fallback_data.resize(length);
        source.read(std::as_writable_bytes(std::span(trx->fallback_data)), ec);
    }
    if (!ec) {
        handler_->on_out_data_received(trx, length);
    }
}
