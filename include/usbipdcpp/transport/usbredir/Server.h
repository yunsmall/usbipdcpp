#pragma once

#include <functional>
#include <memory>

#include <asio/ip/tcp.hpp>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/error.h"

namespace usbipdcpp::usbredir {

/**
 * @brief usbredir 服务器（SPICE / QEMU usb-redir 的设备侧）
 *
 * 把一台虚拟设备通过 usbredir 协议导出到 TCP 连接。一次只服务一个客户端，
 * 客户端断开后可以重新连接。协议实现基于系统的 usbredirparser 库，只使用
 * 设备侧需要的部分：发送设备/接口/端点信息，处理主机的控制、批量、中断
 * 请求并把完成结果发回。
 *
 * 生命周期与线程：
 * - start() 不阻塞，内部 accept 线程等待连接；每个连接一个会话线程
 * - set_device() 必须在 start() 之前调用；设备在服务器存活期间保持有效
 * - 客户端连接建立时调用设备 handler 的 on_new_connection，断开时调用
 *   on_disconnection；同一时刻只允许一个连接
 * - stop() 可重复调用；会优雅停止当前会话并等待线程退出
 *
 * 不支持的协议特性：等时（ISO）传输、bulk streams、buffered bulk receiving、
 * 设备过滤（filter_reject/filter_filter 会被忽略）。收到等时/缓冲批量包时
 * 回错误状态。
 */
class USBIPDCPP_USBREDIR_API Server final {
public:
    using DeviceRemovedCallback = std::function<void()>;

    Server();
    ~Server();

    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;
    Server(Server &&) = delete;
    Server &operator=(Server &&) = delete;

    /**
     * @brief 设置要导出的设备（只能一个）
     * @param device 设备；handler 必须已设置。必须在 start 之前调用
     */
    void set_device(std::shared_ptr<UsbDevice> device);

    /**
     * @brief 设置设备被物理移除时的应用回调
     * @param callback 在 notify_device_removed() 完成 handler 标记和会话停止后调用
     *
     * 回调在本线程执行（通常是 libusb 事件线程或会话线程），不要阻塞；
     * 需要在回调里停服务器时，只做标记/转交，不要直接调用 stop()。
     * 必须在 start/notify_device_removed 之前设置。
     */
    void set_device_removed_callback(DeviceRemovedCallback callback);

    /**
     * @brief 通知服务器设备已物理移除
     *
     * 标记设备 handler（on_device_removed）、停止当前会话
     * （trigger_session_stop），然后调用应用回调。重复调用只生效一次。
     *
     * 设备可能通过两种方式被发现：传输层自带的 hotplug 监听（如
     * usbredir::LibusbServer），或传输错误路径（LibusbDeviceHandler 检测到
     * NO_DEVICE 后由会话收尾触发）。
     *
     * @thread_safety 内部加锁，可在任意线程调用；应用回调在调用线程执行
     */
    void notify_device_removed();

    /**
     * @brief 开始监听（不阻塞）
     * @param endpoint 监听地址；端口为 0 时由系统分配，之后用 endpoint() 查询
     * @return 绑定/监听失败时返回错误
     */
    usbipdcpp::error_code start(const asio::ip::tcp::endpoint &endpoint);

    /// 停止监听并断开当前客户端（幂等）
    void stop();

    [[nodiscard]] bool is_running() const noexcept;

    /// 实际监听端点（端口为 0 启动后用它查系统分配的端口）
    [[nodiscard]] asio::ip::tcp::endpoint endpoint() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace usbipdcpp::usbredir
