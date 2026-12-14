#pragma once

#include <cstddef>

#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/utils/ObjectPool.h"

struct libusb_transfer;

namespace usbipdcpp::libusb {

namespace detail {
    // 导出：StaticObjectPool 由本类实例化，模板会直接调用这两个管理器的
    // 静态函数；共享库构建隐藏符号时，不导出会链接失败
    struct USBIPDCPP_LIBUSB_API LibusbTransferLM {
        static libusb_transfer *create();
        static void destroy(libusb_transfer *p);
    };
    struct USBIPDCPP_LIBUSB_API LibusbTransferReset {
        static void reset(libusb_transfer &t);
    };
} // namespace detail

/**
 * @brief libusb 主机侧的传输操作器，handle 为 libusb_transfer*
 */
class USBIPDCPP_LIBUSB_API LibusbTransferOperator : public TransferOperator {
public:
    void *alloc_transfer_handle(const TransferRequest &request,
                                std::span<std::byte> storage = {}) override;
    /**
     * @brief 归还 alloc_transfer_handle 分配的传输
     * @param handle alloc_transfer_handle 的返回值
     */
    void free_transfer_handle(void *handle) override;

    std::size_t get_actual_length(void *handle) override;

    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    bool set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

    [[nodiscard]] std::span<std::byte> transfer_buffer(void *handle) override;
    [[nodiscard]] std::size_t payload_offset(void *handle, std::size_t length) const override;

private:
    // 非同步传输对象池（num_iso_packets == 0），同步传输直接走 libusb_alloc_transfer。
    // libusb_transfer 必须由 libusb_alloc_transfer 分配，不能用内嵌静态池
    ManagedObjectPool<libusb_transfer, 64, true, detail::LibusbTransferLM, detail::LibusbTransferReset> transfer_pool_;
};

} // namespace usbipdcpp::libusb
