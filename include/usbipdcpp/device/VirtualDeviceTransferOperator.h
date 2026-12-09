#pragma once

#include <cstdint>
#include <system_error>
#include <unordered_map>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"

namespace usbipdcpp::device {

/**
 * @brief 虚拟设备层传输操作器，按端点路由到接口级 TransferOperator
 *
 * 维护端点→操作器的注册表（ep_operators_），alloc_transfer_handle 按
 * request.endpoint（含方向位）路由。路由后 caller 将 leaf op 存入
 * TransferHandle，后续 I/O 操作直接调 leaf op，不再经过本类的 map 查找，
 * 因此无需 handle→operator 映射和锁。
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
        auto [it, inserted] = ep_operators_.try_emplace(ep, op);
        if (!inserted && it->second != op) {
            return make_error_code(ErrorType::ENDPOINT_CONFLICT);
        }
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
    GenericTransferOperator generic_op_;
    std::unordered_map<std::uint8_t, TransferOperator *> ep_operators_;
};

} // namespace usbipdcpp::device
