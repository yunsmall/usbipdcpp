#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <usbredirparser.h>

namespace usbipdcpp::usbredir::detail {

struct InterruptStream;
struct IsoStream;

/**
 * @brief 一条 usbredir 数据包对应的在途传输上下文
 */
struct TransferContext {
    enum class Kind {
        Control,
        Bulk,
        Interrupt,
        Iso,
        SetConfiguration,
        GetConfiguration,
        SetAltSetting,
        GetAltSetting,
    };

    Kind kind = Kind::Control;
    std::uint64_t redir_id = 0;
    std::uint32_t transfer_id = 0;
    std::uint8_t endpoint = 0;
    usb_redir_control_packet_header control{};
    usb_redir_bulk_packet_header bulk{};
    usb_redir_interrupt_packet_header interrupt{};
    usb_redir_iso_packet_header iso{};
    std::uint8_t interface = 0;
    std::uint8_t alt = 0;
    std::uint8_t configuration = 0;
    bool is_stream = false;
    /// 复位时合成的 SET_CONFIGURATION(0)：不向主机回状态包
    bool silent = false;
    bool cancelled = false;
    std::shared_ptr<InterruptStream> stream;
    /// 等时流 URB 所属的流；非等时上下文为空
    std::shared_ptr<IsoStream> iso_stream;
};

/**
 * @brief usbredir 会话的在途传输表（transfer_id → 上下文）
 *
 * 上下文取走即从表中删除；取消路径先在锁内标记 cancelled 并收集目标，
 * 锁外再调用设备 handler 取消，避免持表锁进入设备模型。redir_id 反查
 * 走线性扫描：在途数很小、取消是低频操作，不维护容易失步的反向索引。
 */
class TransferTable {
public:
    /**
     * @brief 分配新的 transfer id；0 保留给无效 id，自增回绕时跳过
     * @return 非零 id
     */
    std::uint32_t alloc_id();

    /**
     * @brief 登记一笔在途传输
     * @param context 传输上下文（transfer_id 已填写）
     */
    void insert(const std::shared_ptr<TransferContext> &context);

    /**
     * @brief 按 transfer id 取出并移除上下文
     * @param transfer_id 传输 id
     * @return 上下文；不存在返回空
     */
    std::shared_ptr<TransferContext> take(std::uint32_t transfer_id);

    /**
     * @brief 标记某个 redir id 对应的普通在途包为取消
     *
     * 流内上下文没有主机可见的逐包 redir id，不在此列。
     * @param redir_id 主机取消的 redir id
     * @return 被标记的 transfer id 列表
     */
    std::vector<std::uint32_t> mark_cancelled_by_redir(std::uint64_t redir_id);

    /**
     * @brief 标记属于指定中断流的在途上下文为取消
     * @param stream 中断流
     * @return 被标记的上下文
     */
    std::vector<std::shared_ptr<TransferContext>> mark_cancelled_for_stream(
            const std::shared_ptr<InterruptStream> &stream);

    /**
     * @brief 标记属于指定等时流的在途上下文为取消
     * @param stream 等时流
     * @return 被标记的上下文
     */
    std::vector<std::shared_ptr<TransferContext>> mark_cancelled_for_iso_stream(
            const std::shared_ptr<IsoStream> &stream);

    /**
     * @brief 标记所有未取消的上下文为取消
     * @return 被标记的上下文
     */
    std::vector<std::shared_ptr<TransferContext>> mark_all_cancelled();

private:
    std::mutex mutex_;
    std::unordered_map<std::uint32_t, std::shared_ptr<TransferContext>> contexts_;
    std::atomic<std::uint32_t> next_transfer_id_{1};
};

} // namespace usbipdcpp::usbredir::detail
