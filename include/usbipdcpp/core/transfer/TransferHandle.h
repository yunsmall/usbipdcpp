#pragma once

#include <cstddef>

#include "usbipdcpp/Export.h"

namespace usbipdcpp {

class TransferOperator;

/**
 * @brief RAII 包装类，管理 transfer_handle 的生命周期
 *
 * 持有 handle 指针及其所属 TransferOperator，析构时自动调用
 * op_->free_transfer_handle(handle_) 释放资源。可移动不可拷贝。
 *
 * 使用规则：
 * - 构造时接管所有权：TransferHandle handle(ptr, op);
 * - 析构时自动释放，无需手动管理
 * - 可以通过 std::move() 转移所有权给另一个 TransferHandle
 * - 调用 release() 会放弃所有权，调用者必须手动释放
 *
 * 典型用法：
 * @code
 *   void* ptr = op->alloc_transfer_handle(request);
 *   TransferHandle handle(ptr, op);  // 接管所有权
 *   // 数据读写通过 op->transfer_buffer() / set_transfer_data / get_transfer_data
 *   // 函数结束时 handle 析构，自动调用 op->free_transfer_handle(ptr)
 * @endcode
 */
class USBIPDCPP_CORE_API TransferHandle {
    void *handle_ = nullptr;
    TransferOperator *op_ = nullptr;

public:
    TransferHandle() = default;

    /**
     * @brief 构造并接管所有权
     * @param handle 由 op->alloc_transfer_handle() 返回的指针
     * @param op     创建此 handle 的 TransferOperator，用于释放及后续 I/O
     */
    TransferHandle(void *handle, TransferOperator *op);

    // 禁止拷贝（所有权唯一）
    TransferHandle(const TransferHandle &) = delete;
    TransferHandle &operator=(const TransferHandle &) = delete;

    /**
     * @brief 移动构造，转移所有权
     * @param other 源对象，移动后变为空状态
     */
    TransferHandle(TransferHandle &&other) noexcept;
    TransferHandle &operator=(TransferHandle &&other) noexcept;

    /**
     * @brief 析构时自动释放 handle
     *
     * 如果 handle_ 和 op_ 都非空，调用 op_->free_transfer_handle(handle_)
     */
    ~TransferHandle();

    /**
     * @brief 释放当前持有的 handle 并置空
     *
     * 调用 op_->free_transfer_handle(handle_)，然后将 handle_ 和 op_ 置空。
     * 对空对象调用此函数是安全的（无操作）。
     */
    void reset();

    /**
     * @brief 获取原始指针（不转移所有权）
     * @return 原始指针，可能为 nullptr
     *
     * 注意：返回的指针生命周期由 TransferHandle 管理，不要在外部释放。
     */
    [[nodiscard]] void *get() const {
        return handle_;
    }

    /**
     * @brief 获取创建此 handle 的 TransferOperator
     * @return TransferOperator 指针，用于 write / recv 等 I/O 操作
     *
     * handler 在 alloc 时把最终的 leaf operator（如 StorageTransferOperator）
     * 一起交给 TransferHandle，后续 I/O 直接通过此 op 调用，不再经过
     * VirtualDeviceTransferOperator 的 map 查找。
     */
    [[nodiscard]] TransferOperator *get_operator() const {
        return op_;
    }

    /**
     * @brief 检查是否持有有效 handle
     * @return true 表示持有有效 handle
     */
    explicit operator bool() const {
        return handle_ != nullptr;
    }

    /**
     * @brief 释放所有权，返回原始指针
     * @return 原始指针，调用者必须手动释放
     *
     * 警告：调用此函数后，TransferHandle 不再管理该 handle，
     * 调用者必须确保调用 op->free_transfer_handle() 释放资源，
     * 否则会导致内存泄漏！
     */
    void *release();
};

} // namespace usbipdcpp
