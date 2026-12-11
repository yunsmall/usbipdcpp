#pragma once

#include <cstdint>
#include <system_error>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/utils/EndpointTable.h"

namespace usbipdcpp::device {

/**
 * @brief 虚拟设备层传输操作器，按端点路由到接口级 TransferOperator
 *
 * 维护端点→操作器的注册表（ep_operators_），alloc_transfer_handle 按
 * request.endpoint（含方向位）路由。路由后 caller 将 leaf op 存入
 * TransferHandle，后续 I/O 操作直接调 leaf op，不再经过本类的表查找，
 * 因此无需 handle→operator 映射和锁。
 *
 * @warning 本类只做路由：transfer_buffer/payload_offset/set_actual_length/
 *          payload_received/receive_direct/send_direct 都没有转发到 leaf。
 *          调用方必须先 get_operator_for_ep() 拿到 leaf，再在 leaf 上分配和
 *          读写；直接在路由 op 上访问数据会拿到空缓冲或默认空实现。
 */
class USBIPDCPP_API VirtualDeviceTransferOperator : public TransferOperator {
public:
    /**
     * @brief 注册端点→操作器的映射
     * @param ep 端点地址（如 0x02 表示 OUT, 0x81 表示 IN）
     * @param op 接口级 TransferOperator（如 StorageTransferOperator）
     * @return 成功返回空；端点已被另一个操作器占用时返回 ENDPOINT_CONFLICT
     * @note 同一接口的不同 alternate setting 会以相同操作器重复注册同一端点，
     *       这种重复是合法的；只有换成不同操作器才算冲突
     */
    [[nodiscard]] std::error_code register_endpoint_operator(std::uint8_t ep, TransferOperator *op) {
        auto *slot = ep_operators_.at(ep);
        if (slot == nullptr) {
            return make_error_code(ErrorType::INVALID_ARG);
        }
        if (*slot != nullptr && *slot != op) {
            return make_error_code(ErrorType::ENDPOINT_CONFLICT);
        }
        *slot = op;
        return {};
    }

    /**
     * @brief 返回 ep 对应的 leaf TransferOperator
     *
     * from_socket 通过此方法获取 leaf op 后直接在其上操作，
     * 不再需要 handle→operator 映射。
     */
    TransferOperator *get_operator_for_ep(std::uint8_t ep) override;

    // ========== TransferOperator 接口 ==========

    void *alloc_transfer_handle(const TransferRequest &request,
                                std::span<std::byte> storage = {}) override;
    void free_transfer_handle(void *handle) override;

    std::size_t get_actual_length(void *handle) override;

    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    bool set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

private:
    GenericTransferOperator generic_op_;
    EndpointArray<TransferOperator *> ep_operators_;
};

} // namespace usbipdcpp::device
