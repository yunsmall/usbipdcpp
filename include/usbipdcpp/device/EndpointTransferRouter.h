#pragma once

#include <cstdint>
#include <system_error>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/utils/EndpointTable.h"

namespace usbipdcpp::device {

/**
 * @brief 按端点路由的传输算子
 *
 * URB 传输层拿到的是“设备级算子”，但每个端点可能需要不同的数据路径：
 * 存储端点要零拷贝算子，控制端点用通用缓冲算子。本类按端点地址返回
 * leaf 算子，调用方随后直接在 leaf 上分配和读写。
 *
 * 未注册的端点（含 EP0）统一走内部的 GenericTransferOperator。
 */
class USBIPDCPP_CORE_API EndpointTransferRouter final : public TransferOperator {
public:
    /**
     * @brief 注册端点对应的 leaf 算子
     * @param ep 端点地址（含方向位，如 0x81）
     * @param op 端点算子，生命周期必须覆盖路由器和所有在途传输
     * @return 成功返回空；端点已绑定到另一个算子时返回 ENDPOINT_CONFLICT
     */
    [[nodiscard]] std::error_code register_endpoint_operator(std::uint8_t ep, TransferOperator *op);

    TransferOperator *get_operator_for_ep(std::uint8_t ep) override;

    void *alloc_transfer_handle(const TransferRequest &request,
                                std::span<std::byte> storage = {}) override;
    void free_transfer_handle(void *handle) override;

    [[nodiscard]] std::size_t get_actual_length(void *handle) override;
    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    bool set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

private:
    GenericTransferOperator generic_op_;
    EndpointArray<TransferOperator *> endpoint_operators_;
};

} // namespace usbipdcpp::device
