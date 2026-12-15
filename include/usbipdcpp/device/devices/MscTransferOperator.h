#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/utils/ObjectPool.h"

namespace usbipdcpp::device {

class MscBulkOnlyHandler;

/**
 * @brief MSC 零拷贝传输操作器
 *
 * 存储设备的数据面有两段可以直接绕开中间缓冲：
 * - IN：设备类从存储后端拿到 mmap 内存，绑定到 transfer 后由传输层
 *   sendfile/splice 直接写 socket；
 * - OUT：传输层在 socket 上直接收进 mmap（splice）或设备类指定的目标，
 *   不再经过 transfer 缓冲。
 *
 * 本操作器只负责把这两条路径接到 MscBulkOnlyHandler 的端点上；普通 CBW、
 * CSW 和不适用的平台仍走 TransferOperator 的默认缓冲路径。一个操作器只服务
 * 一台 MSC 设备。
 */
class USBIPDCPP_DEVICE_API MscTransferOperator final : public TransferOperator {
public:
    /**
     * @brief 构造操作器
     * @param handler 目标 MSC 设备类，生命周期必须覆盖操作器
     */
    explicit MscTransferOperator(MscBulkOnlyHandler *handler);

    void *alloc_transfer_handle(const TransferRequest &request,
                                std::span<std::byte> storage = {}) override;
    void free_transfer_handle(void *handle) override;

    [[nodiscard]] std::size_t get_actual_length(void *handle) override;
    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    bool set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

    [[nodiscard]] std::span<std::byte> transfer_buffer(void *handle) override;
    void set_actual_length(void *handle, std::size_t length) override;
    void payload_received(void *handle, std::size_t length) override;

    bool receive_direct(void *handle, DirectTransferIo io, std::size_t length,
                        std::error_code &ec) override;
    bool send_direct(void *handle, DirectTransferIo io, std::size_t length,
                     std::error_code &ec) override;
    bool bind_direct_in(void *handle, std::span<const std::uint8_t> memory, std::uint64_t file_offset,
                        std::size_t length) override;
    void set_direct_in_complete(void *handle, std::size_t length,
                                void (*complete)(void *, std::size_t, std::uint32_t) noexcept,
                                void *context) override;
    [[nodiscard]] bool direct_out_received(void *handle) const override;
    /// MSC 的 IN transfer 才能绑定外部源；OUT 走 receive_direct 的 file_offset
    [[nodiscard]] bool supports_direct_memory(void *handle) const override {
        return handle != nullptr && Transfer::from_handle(handle)->is_in;
    }

private:
    /// 一笔 MSC transfer：普通路径用 buffer，直接路径用 external 指向 mmap
    struct Transfer {
        void *external = nullptr;
        std::size_t actual_length = 0;
        std::size_t buffer_length = 0;
        std::uint64_t file_offset = 0;
        std::uint8_t endpoint = 0;
        bool is_in = false;
        bool direct_out = false;
        /// 直连 IN 源在 transfer 释放时才通知设备类（数据由 sender 线程发送）
        void (*direct_in_complete)(void *, std::size_t, std::uint32_t) noexcept = nullptr;
        void *direct_in_complete_context = nullptr;
        std::size_t direct_in_complete_length = 0;
        /// 普通路径的传输缓冲：零堆构建固定为单笔传输预算，普通构建按需增长
        ByteAccumulator<config::transfer_payload_bytes> buffer;

        void reset() {
            external = nullptr;
            actual_length = 0;
            buffer_length = 0;
            file_offset = 0;
            endpoint = 0;
            is_in = false;
            direct_out = false;
            direct_in_complete = nullptr;
            direct_in_complete_context = nullptr;
            direct_in_complete_length = 0;
            buffer.clear();
        }

        static Transfer *from_handle(void *handle) {
            return static_cast<Transfer *>(handle);
        }
    };
    static_assert(FromHandleTransfer<Transfer, Transfer>);

    MscBulkOnlyHandler *handler_;
    /// BOT 同时最多 2-3 笔传输，8 个槽位足够
    /// 接收线程 alloc、发送线程在 transfer 析构时 free，池本身必须线程安全
    StaticObjectPool<Transfer, 8, true> pool_;
};

} // namespace usbipdcpp::device
