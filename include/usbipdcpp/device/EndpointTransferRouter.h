#pragma once

#include <cstdint>
#include <system_error>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/utils/EndpointTable.h"

namespace usbipdcpp::device {

class VirtualDeviceUrbBridge;

/**
 * @brief 按端点路由的传输操作器
 *
 * URB 传输层拿到的是“设备级操作器”，但每个端点可能需要不同的数据路径：
 * 存储端点要零拷贝操作器，控制端点用通用缓冲操作器。本类按端点地址返回
 * leaf 操作器，调用方随后直接在 leaf 上分配和读写。
 *
 * 端点操作器由设备 handler 自己提供、DeviceHandler 在装配阶段通过内部钩子
 * 注册；路由表不对外开放，避免传输层或调用方覆盖设备类的数据面假设。
 * 未注册的端点（含 EP0）统一走内部的 GenericTransferOperator。
 */
class USBIPDCPP_CORE_API EndpointTransferRouter final : public TransferOperator {
public:
    TransferOperator *get_operator_for_ep(std::uint8_t ep) override;

    void *alloc_transfer_handle(const TransferRequest &request,
                                std::span<std::byte> storage = {}) override;
    void free_transfer_handle(void *handle) override;

    [[nodiscard]] std::size_t get_actual_length(void *handle) override;
    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    bool set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

private:
    friend class VirtualDeviceUrbBridge;

    /**
     * @brief 绑定端点对应的 leaf 操作器（只由传输桥在装配阶段调用）
     * @param ep 端点地址（含方向位，如 0x81）
     * @param op 端点操作器，生命周期必须覆盖路由器和所有在途传输
     * @return 成功返回空；端点已绑定到另一个操作器时返回 ENDPOINT_CONFLICT
     */
    [[nodiscard]] std::error_code bind_endpoint_operator(std::uint8_t ep, TransferOperator *op);

    GenericTransferOperator generic_op_;
    EndpointArray<TransferOperator *> endpoint_operators_;
};

} // namespace usbipdcpp::device
