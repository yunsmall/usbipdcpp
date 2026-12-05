#pragma once

#include <cstdint>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/transfer/TransferTypes.h"
#include "usbipdcpp/utils/LatencyTracker.h"

namespace usbipdcpp {

/**
 * @brief 传输应答接口：设备侧（DeviceHandler/InterfaceHandler/通道/调度器）
 * 提交传输结果与传输停止控制的唯一出口
 *
 * 设备侧只持本接口指针，不依赖任何具体传输（USB/IP、usbredir、raw-gadget、
 * 回环）。各传输实现提供自己的 TransferResponder：
 * - USB/IP 的 SessionResponder 把 TransferCompletion 转换成 RET_SUBMIT /
 *   RET_UNLINK 后入队发送；
 * - usbredir 的实现把完成转换成 usbredir 数据包；
 * - 回环实现直接把完成交给调用方的回调。
 *
 * 提交是异步的：实现可以入队、可以在任意线程被调用；设备侧在
 * on_disconnection 返回后不得再提交。
 */
class USBIPDCPP_API TransferResponder {
public:
    virtual ~TransferResponder() = default;

    /// 提交一条完成（异步，实现方入队/发出）
    virtual void submit(TransferCompletion &&completion) = 0;

    /// 只入队不唤醒（连续入队多条再统一 flush 的场景）
    virtual void enqueue(TransferCompletion &&completion) = 0;

    /// 唤醒发送端（与 enqueue 配合，最后一次入队后调用）
    virtual void flush() = 0;

    /// 提交一条取消应答（对应 USB/IP 的 RET_UNLINK）
    virtual void submit_unlink(std::uint32_t unlink_cmd_id, std::uint32_t status) = 0;

    /// 只入队取消应答，不唤醒
    virtual void enqueue_unlink(std::uint32_t unlink_cmd_id, std::uint32_t status) = 0;

    /// 中断当前传输（设备拔出/服务器停止时由 trigger_session_stop 调用）
    virtual void stop_transfer() = 0;

    /**
     * @brief 延迟统计对象。埋点宏（LATENCY_TRACK 等）以本指针解引用后传入。
     * 默认返回 nullptr（编译期未开统计或实现方不关心时无需 override）；
     * 编译期未开统计（USBIPDCPP_TRACK_PACKAGE/FORCE_TRACK_PACKAGE 均未定义）时
     * 埋点宏不展开，不会解引用空指针
     */
    virtual LatencyTracker *latency_tracker() {
        return nullptr;
    }
};

} // namespace usbipdcpp
