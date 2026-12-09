#pragma once

#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/utils/ObjectPool.h"
#include "usbipdcpp/device/storage_backends/StorageIoTransfer.h"

namespace usbipdcpp::device {

class MscBulkOnlyHandler;

/**
 * @brief MSC 零拷贝传输操作器
 *
 * IN：send_transfer_data 从 external_buf（mmap）直接发送
 * OUT：recv_transfer_data 直读入 CBW/staging 并解析
 */
class StorageTransferOperator : public TransferOperator {
public:
    explicit StorageTransferOperator(MscBulkOnlyHandler *handler);

    void *alloc_transfer_handle(const TransferRequest &request) override;
    void free_transfer_handle(void *handle) override;

    std::size_t get_actual_length(void *handle) override;

    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    void set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

    void write_transfer_data(void *handle, TransferDataSink &sink, std::size_t length,
                             std::error_code &ec) override;
    void recv_transfer_data(void *handle, TransferSource &source, std::error_code &ec) override;

private:
    MscBulkOnlyHandler *handler_;
    /// BOT 最多 2-3 个传输在途，8 个槽足够；槽内对象内嵌，池构造期也不分配
    StaticObjectPool<StorageIoTransfer, 8> pool_;
};

} // namespace usbipdcpp::device
