#pragma once

#include <cstddef>
#include <cstdint>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/transfer/TransferHandle.h"

namespace usbipdcpp {

/**
 * @brief URB 完成状态码
 *
 * 与 USB/IP 线格式的状态值一致：0 表示成功，其余为 Linux errno 的负值。
 * 设备栈内部统一使用这一约定；其他传输层（如 usbredir）在传输层边界处
 * 转换成各自的枚举，设备代码不依赖具体传输。
 */
enum class UrbStatusType {
    StatusOK = -0,
    StatusECONNRESET = -104,
    StatusEPIPE = -32,
    StatusESHUTDOWN = -108,
    StatusENODEV = -19,
    StatusENOENT = -2,
    StatusETIMEDOUT = -110,
    StatusEEOVERFLOW = -75
};

/**
 * @brief 取消一笔待处理传输的结果（传输无关）
 */
enum class CancelResult {
    /// 没有该 id 的待处理传输（已完成或不存在）
    NotFound,
    /// 已同步取消，不会再产生完成消息
    Cancelled,
    /// 取消请求已提交，稍后会以完成消息返回（完成里带回 cancel_token）
    CancelPending
};

/**
 * @brief 等时包描述符（传输无关表示）
 *
 * 字段语义：offset 是包数据在本次请求缓冲中的槽位起始位置，length 是槽位
 * 大小，actual_length 是有效字节数，status 是 UrbStatusType。各传输层在
 * 自己的线格式与这一表示之间转换。
 */
struct IsoPacketDescriptor {
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
    std::uint32_t actual_length = 0;
    std::uint32_t status = 0;

    bool operator==(const IsoPacketDescriptor &other) const = default;
};

/**
 * @brief 一次 URB 级请求（设备栈的输入）
 *
 * 对应 USB/IP CMD_SUBMIT 的语义部分，但不含任何线格式字段（devid/busid 等）。
 * 传输层负责把各自的协议请求转换成它。
 */
struct TransferRequest {
    /// 会话内唯一的传输标识（USB/IP 里就是 seqnum），完成时原样带回
    std::uint32_t id = 0;
    /// 端点地址，含方向位，与 UsbEndpoint::address 一致
    std::uint8_t endpoint = 0;
    /// URB 标志（SHORT_NOT_OK / ZERO_PACKET 等）
    std::uint32_t transfer_flags = 0;
    /// 本次传输的缓冲长度（OUT 为 payload 长度，IN 为主机提供的接收长度）
    std::uint32_t transfer_buffer_length = 0;
    std::uint32_t start_frame = 0;
    /// 等时包数量；0 或 0xFFFFFFFF 表示非等时传输
    std::uint32_t number_of_packets = 0;
    /// 传输层是否提供了逐包 ISO 描述符（submit_urb 的 iso_descriptors）
    ///
    /// USB/IP、usbredir 会给出每包的 offset/length（长度为 0 是合法包）；
    /// raw-gadget 等只给出 URB 长度的传输层不提供，桥按端点最大包长均分缓冲。
    /// 不能用 length==0 判断“没提供”，否则合法的零长度包会被顶替成整包。
    bool iso_descriptors_provided = false;
    std::uint32_t interval = 0;
    /// 控制传输的 setup 包；非控制传输内容无意义
    SetupPacket setup{};

    /// 等时包数量（把协议的 0/0xFFFFFFFF 归一化为 0）
    [[nodiscard]] int iso_packet_count() const noexcept {
        return (number_of_packets != 0 && number_of_packets != 0xFFFFFFFF)
                       ? static_cast<int>(number_of_packets)
                       : 0;
    }

    /// 是否为 IN 方向（设备 → 主机）
    [[nodiscard]] bool is_in() const noexcept {
        return (endpoint & 0x80) != 0;
    }

    /// 是否为控制端点（EP0，含方向位）
    [[nodiscard]] bool is_control() const noexcept {
        return (endpoint & 0x7F) == 0;
    }
};

/**
 * @brief 一次 URB 级完成（设备栈的输出）
 *
 * IN 方向的数据由 transfer 持有（TransferOperator 的私有缓冲），传输层
 * 通过 operator 的 transfer_buffer() 直接读取；OUT 方向或无数据阶段的完成
 * 不需要 transfer。
 */
struct USBIPDCPP_CORE_API TransferCompletion {
    /// 对应 TransferRequest::id
    std::uint32_t id = 0;
    /// UrbStatusType：0 成功，其余为负 errno
    std::uint32_t status = 0;
    std::uint32_t actual_length = 0;
    std::uint32_t start_frame = 0;
    /// 等时描述符个数（非等时为 0）
    std::uint32_t number_of_packets = 0;
    /// 等时传输中失败的包数
    std::uint32_t error_count = 0;
    /// 取消令牌：0 = 正常完成；非 0 = 这笔传输被 cancel_transfer 取消，
    /// 值是取消方传入的令牌（USB/IP 传输层用 CMD_UNLINK 的 seqnum）
    std::uint32_t cancel_token = 0;
    /**
     * IN 传输结束时是否允许`DcdOps` 控制器驱动在整包长度后补一个零长度包。
     *
     * 这是设备类按自己的协议决定的（对应 USB gadget 的 usb_request.zero）：
     * 流式/消息式端点在数据恰好是 wMaxPacketSize 整数倍时需要 ZLP 让主机
     * 结束当前 URB；BOT 的数据后面紧跟 CSW，补零会污染下一笔传输，MSC 必须
     * 保持 false。USB/IP、usbredir 等线协议没有这个概念，忽略本字段。
     */
    bool zero_packet = false;
    /**
     * 设备模型对下一笔 OUT 传输期望的总字节数；0 = 不提供提示。
     *
     * URB 传输层（USB/IP 等）与 raw-gadget 据此预挂下一笔 OUT 请求：按端点
     * max_packet_size 向下对齐，并夹到传输层自己的单笔上限后使用。
     * 提示小于一包、超过上限或为 0 时由传输层决定默认值（通常一包）；
     * 非整包或超限不会让传输出错，只是少预取。USB/IP、usbredir 本来就
     * 知道主机 URB 长度，忽略本字段。
     */
    std::uint32_t next_out_transfer_length = 0;
    /// IN 数据载体；OUT 或无数据阶段时为空
    TransferHandle transfer;

    /**
     * @brief 成功完成，无数据阶段
     * @param id 传输标识
     * @param actual_length 实际传输字节数
     */
    static TransferCompletion ok(std::uint32_t id, std::uint32_t actual_length = 0);

    /**
     * @brief 带状态完成，无数据阶段
     * @param id 传输标识
     * @param status UrbStatusType
     * @param actual_length 实际传输字节数
     */
    static TransferCompletion with_status(std::uint32_t id, std::uint32_t status,
                                          std::uint32_t actual_length = 0);

    /**
     * @brief 端点 STALL（EPIPE）完成，无数据阶段
     * @param id 传输标识
     * @param actual_length 实际传输字节数
     */
    static TransferCompletion stalled(std::uint32_t id, std::uint32_t actual_length = 0);

    /**
     * @brief 成功完成并携带 IN 数据
     * @param id 传输标识
     * @param actual_length 有效字节数
     * @param transfer 数据载体（转移所有权）
     */
    static TransferCompletion ok_with_transfer(std::uint32_t id, std::uint32_t actual_length,
                                               TransferHandle transfer);

    /**
     * @brief 带状态完成并携带数据载体（非等时）
     * @param id 传输标识
     * @param status UrbStatusType
     * @param actual_length 实际传输字节数
     * @param transfer 数据载体（转移所有权）
     */
    static TransferCompletion with_transfer(std::uint32_t id, std::uint32_t status,
                                            std::uint32_t actual_length, TransferHandle transfer);

    /**
     * @brief 完整字段的完成（等时传输用）
     * @param id 传输标识
     * @param status UrbStatusType
     * @param actual_length 实际传输字节数
     * @param number_of_packets 等时包数量
     * @param transfer 数据载体（转移所有权）
     */
    static TransferCompletion with_transfer(std::uint32_t id, std::uint32_t status,
                                            std::uint32_t actual_length, std::uint32_t number_of_packets,
                                            TransferHandle transfer);
};

} // namespace usbipdcpp
