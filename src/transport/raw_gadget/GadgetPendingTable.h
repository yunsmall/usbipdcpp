#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/utils/EndpointTable.h"

namespace usbipdcpp {
class UsbDevice;
}

namespace usbipdcpp::raw_gadget::detail {

/**
 * @brief raw-gadget 每端点一笔在途传输的固定完成槽位表
 *
 * 每个端点地址一个槽位（EndpointArray 直接索引），字段由 pending_mutex_
 * 保护，cv 常驻复用。worker/控制线程登记后会阻塞等待完成或 abort。
 */
class GadgetPendingTable {
public:
    /// 一条等待完成的传输（合成 IN 请求、EP0 控制请求或 OUT 请求）
    struct PendingCompletion {
        std::condition_variable cv;
        std::uint32_t id = 0;
        std::uint8_t endpoint = 0;
        bool active = false;
        bool done = false;
        bool aborted = false;
        TransferCompletion completion;
    };

    /**
     * @brief 登记一笔在途传输
     * @param id 传输 id
     * @param endpoint 端点地址
     * @param stopping 会话停止标志
     * @param runtime_stop 端点停止标志（控制线程传 nullptr）
     * @return 槽位指针；会话/端点正在停止或端点已有在途请求返回 nullptr
     */
    PendingCompletion *register_pending(std::uint32_t id, std::uint8_t endpoint,
                                        const std::atomic<bool> &stopping,
                                        const std::atomic<bool> *runtime_stop);

    void remove_pending(PendingCompletion &pending);

    /**
     * @brief 等待传输完成
     * @return false 表示被 abort（停止流程）
     */
    bool wait_completion(PendingCompletion &pending, TransferCompletion &completion);

    /**
     * @brief 中止指定端点的在途传输并同步取消设备侧请求
     * @param endpoints 目标端点；空表示全部
     * @param device 当前设备（用于 cancel_transfer）
     */
    void abort_pending(const std::vector<std::uint8_t> &endpoints, UsbDevice *device);

    /// 设备 handler 提交完成时按 id 找到等待槽位
    void on_completion(TransferCompletion &&completion);

private:
    std::mutex pending_mutex_;
    EndpointArray<PendingCompletion> pending_slots_;
};

} // namespace usbipdcpp::raw_gadget::detail
