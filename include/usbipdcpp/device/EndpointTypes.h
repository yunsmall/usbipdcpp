#pragma once

// DeviceHandler 的端点结果类型。
//
// 这些类型是设备类与传输层之间的唯一数据面契约：设备类不接触 URB、
// TransferHandle 或完成队列；传输层根据 InResult 决定 NAK、挂起 URB 还是
// 立即完成。

#include <cstddef>
#include <cstdint>
#include <span>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Endpoint.h"

namespace usbipdcpp::device {

/**
 * @brief IN 端点的三态结果
 *
 * NoData 表示“暂时没有数据”，ZeroLength 表示“明确要发零长度包”。两者不能
 * 合并：USB/IP 对 NoData 挂起 URB，对 ZeroLength 回 RET_SUBMIT(actual=0)；
 * DCD 对 NoData 不挂端点（硬件 NAK），对 ZeroLength 发 ZLP。
 */
enum class InStatus : std::uint8_t {
    /// 暂时没有数据
    NoData,
    /// 明确发送零长度包
    ZeroLength,
    /// 有 length 字节数据
    Data,
};

/**
 * @brief IN 端点一次回调的结果
 */
struct InResult {
    InStatus status = InStatus::NoData;
    /// status == Data 时有效，必须 <= 回调提供的 buffer.size()
    std::size_t length = 0;
    /// 整包长度后是否需要补 ZLP；等时端点忽略
    bool zero_packet = false;

    /**
     * @brief 暂时没有数据
     * @return NoData 结果
     */
    [[nodiscard]] static constexpr InResult no_data() noexcept {
        return {};
    }

    /**
     * @brief 明确发送零长度包
     * @return ZeroLength 结果
     */
    [[nodiscard]] static constexpr InResult zero_length() noexcept {
        return {InStatus::ZeroLength, 0, false};
    }

    /**
     * @brief 有数据可发送
     * @param length 有效字节数
     * @param zero_packet 是否在整包后补 ZLP
     * @return Data 结果
     */
    [[nodiscard]] static constexpr InResult data(std::size_t length, bool zero_packet = false) noexcept {
        return {InStatus::Data, length, zero_packet};
    }
};

/**
 * @brief 等时传输的帧信息
 *
 * USB/IP 传输层按 URB 的包描述符填写；DCD 后端按 SOF/帧中断填写。设备类只
 * 依赖这些字段产出或消费数据，不判断传输类型。
 */
struct IsoFrameInfo {
    /// 帧号；USB/IP 没有真实 SOF 时由传输层按软件节拍填写
    std::uint32_t frame = 0;
    /// 本帧内的包序号
    std::uint32_t packet_index = 0;
    /// 本帧的包总数
    std::uint32_t packets_in_frame = 0;
    /// 包在请求缓冲中的偏移
    std::uint32_t offset = 0;
    /// 包的槽位长度
    std::uint32_t length = 0;
    /// 微帧号（高速/超高速），全速为 0
    std::uint8_t microframe = 0;
};

/**
 * @brief 等时 IN 的结果
 *
 * 等时没有 NoData：每帧必须给出长度，0 是合法的零长度帧。
 */
struct IsoInResult {
    /// 有效字节数，必须 <= 传输层提供的 buffer.size()
    std::size_t length = 0;
    /// 包状态，0 表示成功；其余沿用 UrbStatusType 的约定
    std::uint32_t status = 0;
};

/**
 * @brief 控制传输的结果
 */
enum class ControlAction : std::uint8_t {
    /// 成功，无数据阶段（或 OUT 数据已消费）
    Handled,
    /// 有 IN 数据阶段，length 字节已写入 in_buffer
    DataIn,
    /// 让传输层 STALL 这笔控制传输
    Stall,
    /**
     * @brief 暂时没有 IN 数据，先不要结束这笔控制传输
     *
     * 传输层保持 EP0 挂起（USB/IP 不回 RET_SUBMIT，即设备 NAK）；设备类准备好
     * 后调用 notify_control_ready()，传输层用同一份 setup 和 IN 缓冲重新询问。
     * 只允许 IN 方向的请求返回 Deferred；OUT/无数据阶段的请求的数据已经收到，
     * 必须当场处理完。（USB 2.0 §9.2.6：控制传输的数据阶段由设备通过 NAK
     * 控制节奏。）
     */
    Deferred,
};

/**
 * @brief 控制回调的返回值
 */
struct ControlResult {
    ControlAction action = ControlAction::Handled;
    /// action == DataIn 时有效
    std::size_t length = 0;

    /**
     * @brief 成功，无数据阶段
     * @return Handled 结果
     */
    [[nodiscard]] static constexpr ControlResult handled() noexcept {
        return {};
    }

    /**
     * @brief 返回 IN 数据
     * @param length 写入 in_buffer 的字节数
     * @return DataIn 结果
     */
    [[nodiscard]] static constexpr ControlResult data_in(std::size_t length) noexcept {
        return {ControlAction::DataIn, length};
    }

    /**
     * @brief STALL 控制传输
     * @return Stall 结果
     */
    [[nodiscard]] static constexpr ControlResult stall() noexcept {
        return {ControlAction::Stall, 0};
    }

    /**
     * @brief 暂时没有 IN 数据，等 notify_control_ready() 后再回答
     * @return Deferred 结果
     */
    [[nodiscard]] static constexpr ControlResult deferred() noexcept {
        return {ControlAction::Deferred, 0};
    }
};

/**
 * @brief 传输层无法使用设备类给出的直接 I/O 内存
 *
 * start_direct_* 成功后，传输层可能因为 DMA 可达性/对齐等自身限制无法使用
 * 这块内存；此时必须调用 complete(ctx, 0, DIRECT_IO_NOT_CONSUMED)。设备类
 * 收到该状态必须保持原状态不变，允许传输层随后走普通 on_in/on_out 路径。
 */
inline constexpr std::uint32_t DIRECT_IO_NOT_CONSUMED = 0xFFFFFFFFu;

/**
 * @brief 端点的直接 IN 数据源
 *
 * 设备类通过 start_direct_in() 返回它，让传输层绕过中间 vector 直接发送。
 * memory 与 handle 至少有一个有效；两者都有效时传输层可自行选择更快的一条。
 *
 * 生命周期：从 start_direct_in() 返回到 complete() 被调用期间，source 必须
 * 保持有效；complete() 恰好调用一次，成功、失败、取消都一样。
 */
struct DirectIoSource {
    /// 连续内存源（mmap 文件或固定缓冲）
    std::span<const std::uint8_t> memory;
    /// 平台文件/映射句柄：POSIX 是 fd，Windows 是 HANDLE；-1 表示没有
    std::intptr_t handle = -1;
    /// handle 内的起始偏移
    std::uint64_t offset = 0;
    /// 本次最多可发送的字节数
    std::size_t length = 0;
    /**
     * @brief 传输结束回调
     *
     * 恰好调用一次，由数据面调用方的服务线程调用（USB/IP 等传输层是
     * 会话线程，`DcdBackend` 是 USB 任务），不在中断上下文；回调里不得阻塞。线程可能与
     * start_direct_in() 相同，也可能不同，设备类必须用原子量/锁保护
     * 与业务线程共享的状态。
     * @param context 设备类上下文
     * @param actual 实际发送的字节数
     * @param status 传输状态，0 表示成功
     */
    void (*complete)(void *context, std::size_t actual, std::uint32_t status) noexcept = nullptr;
    void *context = nullptr;
};

/**
 * @brief 端点的直接 OUT 数据目标
 *
 * 与 DirectIoSource 对称：传输层可以把 socket/端点数据直接写进 memory 或
 * handle/offset 指向的位置，完成后调用 complete()。
 */
struct DirectIoSink {
    /// 连续可写内存目标
    std::span<std::uint8_t> memory;
    /// 平台文件/映射句柄：POSIX 是 fd，Windows 是 HANDLE；-1 表示没有
    std::intptr_t handle = -1;
    /// handle 内的起始偏移
    std::uint64_t offset = 0;
    /// 本次最多可接收的字节数
    std::size_t capacity = 0;
    /**
     * @brief 传输结束回调
     *
     * 与 DirectIoSource::complete 相同：恰好一次，在数据面调用方的服务线程调用，
     * 不在中断上下文，回调里不得阻塞。
     * @param context 设备类上下文
     * @param actual 实际接收的字节数
     * @param status 传输状态，0 表示成功
     */
    void (*complete)(void *context, std::size_t actual, std::uint32_t status) noexcept = nullptr;
    void *context = nullptr;
};

} // namespace usbipdcpp::device
