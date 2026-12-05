#pragma once

#include <cstddef>

namespace usbipdcpp {

/**
 * @brief libusb_submit_transfer 失败时的断连策略
 *
 * 内核 stub 对提交失败采用悲观策略：任何 usb_submit_urb 失败都
 * usbip_event_add(SDEV_EVENT_ERROR_SUBMIT) 丢弃连接（stub_rx.c）。
 * 但 Android 等平台上 ISO 提交可能因带宽/资源问题返回 LIBUSB_ERROR_IO，
 * 设备实际仍在，此时可以只让本次 URB 失败并继续会话。
 */
enum class LibusbSubmitErrorPolicy {
    /// 任何提交失败都断开会话，与内核 stub 行为一致
    DisconnectOnAnyError,
    /// 仅 LIBUSB_ERROR_NO_DEVICE（及异步回调的 LIBUSB_TRANSFER_NO_DEVICE）
    /// 视为设备移除；其他失败只让本次 URB 以 EPIPE 结束，会话继续
    DisconnectOnDeviceGone,
};

/**
 * @brief LibusbDeviceHandler 的行为配置
 *
 * 创建 handler 时按值拷贝，运行期间不可变。
 */
struct LibusbDeviceHandlerConfig {
    /// libusb_submit_transfer 失败时的断连策略
    LibusbSubmitErrorPolicy submit_error_policy = LibusbSubmitErrorPolicy::DisconnectOnAnyError;

    /**
     * @brief bulk OUT 分块大小（字节；0 = 不分块，默认）
     *
     * **为什么要有分块**（两个独立动机）：
     *
     * 1. 内存受限：不分块时服务器要为整个 URB 的
     *    `transfer_buffer_length`（USB/IP 协议上限 16MB）准备一整块连续
     *    缓冲，对单片机、嵌入式网关这类设备很不友好；设备侧也可能只接受
     *    有限长度的请求。分块把单个 URB 拆成多个较短的传输，每块独立占用
     *    一个可复用的槽位缓冲，不需要整笔连续大缓冲。
     * 2. 流水线重叠：读一块就提交一块，socket 接收与设备消费并行；读完
     *    整笔 payload 后 receiver 立即返回解析后续命令，不被设备完成
     *    卡住（依赖先处理后续 IN/控制才能完成 OUT 的设备也能工作，如
     *    J-Link）。网络存在 RTT、或设备消费慢于网络到达时，这种重叠能
     *    缩短单笔 URB 的完成时间；本地回环、块大小 ≥16KB 时实测量与整笔
     *    提交持平，1KB 小块因每笔 URB 拆出上千条 libusb 传输而明显变慢
     *    （见 `benchmarks/libusb_bulk_out/README.md`）。
     *
     * **行为**：读一块提交一块，最后一个块在 libusb 回调里完成时统一发
     * 一条 RET_SUBMIT，客户端仍然只看到一笔传输；设备侧看到多个独立的
     * URB。URB 在途时收到 UNLINK 会取消所有在途块。
     *
     * **注意**：这会改变设备可见的传输边界，固件若假设“一次传输就是
     * 一个完整消息”可能不接受，必须由使用者确认设备支持后再开启。块大小
     * 不是端点 wMaxPacketSize 的整数倍时自动向下取整到整数倍（不够一个
     * 包时按一个包），避免分块边界产生短包、被固件误当成传输结尾；取不到
     * 有效 wMaxPacketSize 时无法对齐，按配置值使用。每个 URB 的最后一块
     * 允许短于块大小（URB 尾部）。仅作用于 bulk OUT；bulk IN/控制/中断/
     * 等时仍然整块提交。
     */
    std::size_t bulk_out_chunk_size = 0;
};

} // namespace usbipdcpp
