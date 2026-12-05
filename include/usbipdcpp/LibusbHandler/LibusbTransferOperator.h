#pragma once

#include "usbipdcpp/DeviceHandler/TransferOperator.h"
#include "usbipdcpp/utils/ObjectPool.h"

struct libusb_transfer;

namespace usbipdcpp {

namespace detail {
    // 导出：StaticObjectPool<...> 由使用方（包括测试）实例化，模板会直接调用
    // 这两个管理器的静态函数；共享库构建隐藏符号时，不导出会链接失败
    struct USBIPDCPP_API LibusbTransferLM {
        static libusb_transfer *create();
        static void destroy(libusb_transfer *p);
    };
    struct USBIPDCPP_API LibusbTransferReset {
        static void reset(libusb_transfer &t);
    };
} // namespace detail

/**
 * @brief libusb 后端的传输操作器，handle 为 libusb_transfer*
 */
class USBIPDCPP_API LibusbTransferOperator : public TransferOperator {
public:
    void *alloc_transfer_handle(std::size_t buffer_length, int num_iso_packets, const UsbIpHeaderBasic &header,
                                const SetupPacket &setup_packet) override;
    void free_transfer_handle(void *handle) override;

    std::size_t get_actual_length(void *handle) override;

    bool transfer_is_in(void *handle) override;

    UsbIpIsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    void set_iso_descriptor(void *handle, int index, const UsbIpIsoPacketDescriptor &desc) override;

    void send_transfer_data(void *handle, asio::ip::tcp::socket &sock, std::size_t length,
                            std::error_code &ec) override;
    void recv_transfer_data(void *handle, TransferSource &source, std::error_code &ec) override;

    /**
     * @brief 借用一个非等时 libusb_transfer（不分配 buffer）
     *
     * 分块路径自己池化块缓冲，只需要复用 transfer 对象；调用方 fill 时
     * 必须把 trx->buffer 指向自己的缓冲，归还时用 free_transfer。池空时
     * 回退到 libusb_alloc_transfer。
     * @return transfer，内存不足返回 nullptr
     */
    libusb_transfer *alloc_transfer();

    /**
     * @brief 归还 alloc_transfer 借出的 transfer
     *
     * 只把 transfer 对象还回池中，不释放 trx->buffer（buffer 属于调用方的
     * 分块槽位）。调用前必须保证该 transfer 已完成回调、不在在途队列里。
     * @param trx 要归还的 transfer，可为 nullptr
     */
    void free_transfer(libusb_transfer *trx);

private:
    // 非同步传输对象池（num_iso_packets == 0），同步传输直接走 libusb_alloc_transfer
    StaticObjectPool<libusb_transfer, 64, true, detail::LibusbTransferLM, detail::LibusbTransferReset> transfer_pool_;
};

} // namespace usbipdcpp
