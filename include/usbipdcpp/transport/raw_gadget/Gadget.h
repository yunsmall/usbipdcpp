#pragma once

#include <cstdint>
#include <memory>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"

namespace usbipdcpp::raw_gadget {

/// Gadget 的构造参数
struct GadgetOptions {
    /// UDC 定位（driver_name / udc_name）
    UdcOptions udc{};
    /// 配置后向 UDC 声明的取电电流；与配置描述符的 bMaxPower 保持一致
    std::uint16_t max_power_ma = 500;
    /**
     * @brief 每个 IN 端点 worker 的单笔请求长度（字节）
     *
     * 一次 EP_WRITE 尽量发满这个长度，减少每包一次完成等待和线程唤醒；
     * 0 = 按端点包长。上限受端点可用缓冲和主机 URB 长度约束。
     */
    std::uint32_t in_request_length = 16 * 1024;
    /**
     * @brief 单笔 OUT 请求的长度上限（字节）
     *
     * 设备类给出 next_out_transfer_length 提示时，实际请求长度会向下对齐到
     * 端点包长并 capped 到这个上限；没有提示时仍按一个包处理。
     */
    std::uint32_t max_out_request_length = 64 * 1024;
};

/**
 * @brief 把虚拟设备直接呈现到本机 UDC 上（Linux raw-gadget 传输）
 *
 * 一个 Gadget 就是一台进程内的 USB 设备：start() 打开 /dev/raw-gadget、
 * INIT、RUN，内核把设备枚举到本机总线上；业务代码照常通过接口 handler
 * 推数据。没有网络、没有客户端会话，stop()/析构即拔掉设备。
 *
 * 端点地址由调用方在创建设备时决定，必须先 query_endpoints() 查 UDC 支持
 * 哪些端点（固定编号的 UDC 如 dummy_hcd 只接受自己的编号）。start() 会
 * 校验设备声明的端点，不匹配直接报错，不会偷偷改地址。
 *
 * 线程模型：
 * - start()/stop() 在同一时刻只允许一个线程调用。
 * - 每个已配置的数据端点一个 worker 线程，事件线程处理 EP0 与总线事件。
 * - 设备的 receive_urb 由内部串行化提交，与 USB/IP 的单个收包线程等价。
 *
 * 已知限制（内核 raw-gadget 接口决定）：
 * - 带数据阶段的 OUT 控制请求：数据阶段必须先 EP0_READ 取出来才能交给
 *   设备，而内核在同一调用里完成状态阶段；设备之后返回 STALL 已无法再
 *   通知主机（只记日志）。无数据阶段的 OUT 请求（如 SET_CONFIGURATION）
 *   可以正常 STALL。
 * - 不支持等时端点：raw-gadget 无法表达等时包描述符，start() 遇到 ISO
 *   端点直接报错。dummy_hcd 本身也不提供 ISO 端点。
 * - 不支持 SuperSpeed 的端点伴随描述符（内核文档列为未实现）。
 */
class USBIPDCPP_RAW_GADGET_API Gadget {
public:
    /**
     * @param device 要呈现的设备（handler 必须已设置）
     * @param options UDC 与供电参数
     */
    explicit Gadget(std::shared_ptr<UsbDevice> device, GadgetOptions options = {});
    ~Gadget();

    Gadget(const Gadget &) = delete;
    Gadget &operator=(const Gadget &) = delete;
    Gadget(Gadget &&) = delete;
    Gadget &operator=(Gadget &&) = delete;

    /**
     * @brief 打开 raw-gadget、绑定 UDC、校验端点并开始服务
     *
     * 失败时撤销已建立的状态（解绑会话、关闭 fd），不留半开状态。
     * @param ec 错误码：打开/ioctl 失败为系统错误；端点与 UDC 不匹配为
     *        std::errc::operation_not_supported（含错误日志说明是哪个端点）
     */
    void start(usbipdcpp::error_code &ec);

    /**
     * @brief 停止服务并解绑 UDC（等价拔出设备）
     *
     * 停掉所有 worker 与事件线程、解绑设备会话。可重复调用；stop 后可以
     * 再次 start。
     */
    void stop();

    [[nodiscard]] bool is_started() const noexcept;

    /**
     * @brief 设备侧请求停止传输（设备被移除等）时置位
     *
     * 与回环传输一致：只置标志，由持有者轮询后调用 stop()。
     */
    [[nodiscard]] bool stop_requested() const noexcept;

    /// 正在呈现的设备（只读）
    [[nodiscard]] const UsbDevice &device() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace usbipdcpp::raw_gadget
