#pragma once

#include <functional>
#include <memory>

#include <asio/ip/tcp.hpp>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/host/libusb/HostDevice.h"

namespace usbipdcpp::usbredir {

/**
 * @brief 把本机物理 USB 设备通过 usbredir 导出的完整服务器
 *
 * 内部组合了 make_host_device、一条 libusb 事件线程和 usbredir::Server：
 * - 事件循环负责派发 libusb 传输完成（LibusbDeviceHandler 自身不带循环）
 * - 有 hotplug 时自动监听拔出，调用 notify_device_removed 并通知应用
 * - 没有 hotplug（Android/termux）时，拔出在下一次传输失败时被发现
 *
 * 典型用法：
 * @code
 * libusb_init(nullptr);
 * usbipdcpp::usbredir::LibusbServer server;
 * server.set_device_removed_callback([] { ... });
 * libusb::HostDeviceError err;
 * if (!server.set_device_by_busid("1-2", err)) { ... }
 * if (auto ec = server.start({asio::ip::tcp::v4(), 4000}); ec) { ... }
 * // ...
 * server.stop();
 * libusb_exit(nullptr);
 * @endcode
 *
 * @attention 调用前必须先 libusb_init；stop() 必须在 libusb_exit() 之前。
 *            构造/start/stop/析构需在同一线程串行调用。
 */
class USBIPDCPP_USBREDIR_LIBUSB_API LibusbServer {
public:
    using DeviceRemovedCallback = std::function<void()>;

    LibusbServer();
    ~LibusbServer();

    LibusbServer(const LibusbServer &) = delete;
    LibusbServer &operator=(const LibusbServer &) = delete;
    LibusbServer(LibusbServer &&) = delete;
    LibusbServer &operator=(LibusbServer &&) = delete;

    /**
     * @brief 按本机 busid 选择要导出的设备（在 start 之前调用）
     * @param busid 端口路径，如 "1-2.3"；与 UsbDevice::busid 相同
     * @param err 失败原因；busid 不存在时也返回 InvalidDevice
     * @return 成功设置时 true
     */
    bool set_device_by_busid(const std::string &busid, libusb::HostDeviceError &err);

    /**
     * @brief Android / termux-usb 的 fd 版本（在 start 之前调用）
     * @param fd termux-usb 传入的设备 fd；所有权仍归调用方，且必须比服务器活得久
     * @param err 失败原因
     * @return 成功设置时 true
     */
    bool set_device_by_fd(intptr_t fd, libusb::HostDeviceError &err);

    /**
     * @brief 设备被物理移除时的应用回调
     * @param callback 在内部已标记 handler、停止当前会话后调用
     *
     * 回调在 libusb 事件线程或会话线程执行，不要阻塞，也不要在回调里调用
     * stop()（会等待事件线程退出）；只做标记或转交给自己的线程。
     */
    void set_device_removed_callback(DeviceRemovedCallback callback);

    /**
     * @brief 开始监听（不阻塞，重复调用幂等）
     * @param endpoint 监听地址；端口为 0 时由系统分配
     * @return 未设置设备或绑定/监听失败时返回错误
     */
    usbipdcpp::error_code start(const asio::ip::tcp::endpoint &endpoint);

    /**
     * @brief 停止监听并断开当前客户端（幂等）
     *
     * 先停 usbredir 会话（其收尾依赖 libusb 事件循环），再停内部事件循环。
     */
    void stop();

    [[nodiscard]] bool is_running() const;

    /// 实际监听端点（端口为 0 启动后用它查系统分配的端口）
    [[nodiscard]] asio::ip::tcp::endpoint endpoint() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace usbipdcpp::usbredir
