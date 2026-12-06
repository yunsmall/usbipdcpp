#pragma once

#include <asio.hpp>
#include <functional>
#include <libusb-1.0/libusb.h>

#include "usbipdcpp/host/libusb/LibusbDeviceHandlerConfig.h"
#include "usbipdcpp/transport/usbip/Server.h"

namespace usbipdcpp::usbip {

/**
 * @brief Result of device bind/unbind operations.
 */
enum class DeviceOperationResult {
    Success, ///< Operation completed successfully
    DeviceNotFound, ///< Device was not found in the device list
    DeviceInUse, ///< Device is currently in use and cannot be modified
    DeviceAlreadyBound, ///< Device with same busid is already bound
    DeviceOpenFailed, ///< Failed to open the device
    GetDescriptorFailed, ///< Failed to get device descriptor
    GetConfigFailed, ///< Failed to get configuration descriptor
    ClaimInterfaceFailed, ///< Failed to claim interface
    HubFiltered, ///< Hub device skipped by filter
    DeviceFiltered ///< Device skipped by the user-provided device_bind_filter
};

/**
 * @brief LibusbServer 行为配置
 */
struct LibusbServerConfig {
    bool skip_hub = true; ///< 跳过 hub 设备（bDeviceClass == 0x09）
    bool auto_bind_hotplug = false; ///< 热插拔时自动绑定新设备

    /// 创建 LibusbDeviceHandler 时传入的行为配置。默认严格策略：任何
    /// libusb_submit_transfer 失败都断开会话（与内核 stub 的悲观处理一致）；
    /// Android 等设备在 ISO 提交偶发 IO 时可改为 DisconnectOnDeviceGone
    libusb::LibusbDeviceHandlerConfig device_handler_config;

    /**
     * @brief 设备绑定过滤器：返回 true 表示不导出该设备（跳过绑定）
     *
     * 在取到设备描述符之后、打开设备之前调用（此时只有 libusb 的只读查询，
     * 跳过不留任何残留状态）；bind_existing_devices 与热插拔自动绑定都经由
     * bind_host_device 生效。skip_hub 先判、本过滤器后判，两者叠加而非互斥
     * ——需要按 VID/PID、设备类等自定义排除规则时用它，不必改 skip_hub。
     *
     * @param dev libusb 设备（只读，回调内不要 unref）
     * @param desc 已取到的设备描述符
     */
    std::function<bool(libusb_device *dev, const libusb_device_descriptor &desc)> device_bind_filter;
};

/**
 * @brief 基于 libusb 的 USB/IP 服务器
 *
 * @attention 线程安全摘要：
 *   - 构造 / start / stop / ~LibusbServer：生命周期方法，必须在同一线程串行调用
 *   - bind / unbind / try_remove_dead_device / notify_device_removed：内部加锁，任意线程安全
 *   - print_device / list_host_devices：内部加锁，任意线程安全
 *   - get_device_names / find_by_busid：静态方法，操作独立的 libusb 设备列表，任意线程安全
 *   - get_server：始终安全（仅返回引用），但对返回对象的调用需遵循 Server 自身的线程约束
 *   - set_hotplug_enabled / is_hotplug_enabled：必须在 start() 之前调用/读取
 */
class USBIPDCPP_USBIP_LIBUSB_API LibusbServer {
public:
    explicit LibusbServer(const LibusbServerConfig &config = {});
    LibusbServer(const LibusbServer &) = delete;
    LibusbServer(LibusbServer &&) = delete;
    LibusbServer &operator=(const LibusbServer &) = delete;
    LibusbServer &operator=(LibusbServer &&) = delete;

    /**
     * @brief Bind a physical USB device to make it available for export (普通模式).
     *
     * This function retrieves device information and adds it to the available devices list.
     * The device is not opened until a client connects (lazy binding).
     * On success the Server emits on_device_added for the device (see ServerObserver).
     *
     * @param dev The libusb device to bind. Must not be nullptr.
     *            The function takes ownership of the device reference (released on failure).
     * @return DeviceOperationResult::Success on success;
     *         DeviceAlreadyBound if that busid is already in the available list;
     *         DeviceInUse if that busid is currently used by a session;
     *         GetDescriptorFailed / GetConfigFailed on device checks;
     *         HubFiltered / DeviceFiltered when skip_hub or device_bind_filter
     *         says to skip this device.
     *
     * @thread_safety 内部加锁，任意线程安全。
     */
    DeviceOperationResult bind_host_device(libusb_device *dev);

    /**
     * @brief Bind a physical USB device with a system file descriptor (Android 模式).
     *
     * This is for Android where the device is accessed via a file descriptor obtained
     * from UsbManager.openDevice(). The fd is wrapped via libusb_wrap_sys_device()
     * on each client connection, supporting reconnection after disconnection.
     * On success the Server emits on_device_added for the device (see ServerObserver).
     *
     * @param fd A valid file descriptor opened on the device node.
     *           The fd must remain valid until the device is unbound or the server is stopped.
     * @return DeviceOperationResult::Success on success;
     *         DeviceAlreadyBound if that busid is already in the available list;
     *         DeviceInUse if that busid is currently used by a session;
     *         GetDescriptorFailed / GetConfigFailed on device checks.
     *
     * @thread_safety 内部加锁，任意线程安全。
     */
    DeviceOperationResult bind_host_device_with_wrapped_fd(intptr_t fd);

    /**
     * @brief Unbind a previously bound physical USB device.
     *
     * Releases all interfaces, reattaches kernel drivers, closes the device handle,
     * and removes the device from the available devices list. The device reference
     * will be released. Removing from the list makes the Server emit
     * on_device_released(busid, DeviceRemoved) (see ServerObserver).
     *
     * @param device The libusb device to unbind. The function takes ownership of this reference.
     *        Must not be nullptr; passing nullptr returns DeviceNotFound.
     * @return DeviceOperationResult::Success on success,
     *         DeviceOperationResult::DeviceNotFound if not in available devices,
     *         DeviceOperationResult::DeviceInUse if currently in use.
     *
     * @thread_safety 内部加锁，任意线程安全。
     */
    DeviceOperationResult unbind_host_device(libusb_device *device);

    /**
     * @brief Unbind a previously bound device by its file descriptor (Android 模式).
     *
     * Finds and removes the device that was bound with the specified fd.
     * On success the Server emits on_device_released(busid, DeviceRemoved) (see ServerObserver).
     *
     * @param fd The file descriptor used when binding the device. Negative fd is invalid
     *        and returns DeviceNotFound.
     * @return DeviceOperationResult::Success on success,
     *         DeviceOperationResult::DeviceNotFound if not in available devices,
     *         DeviceOperationResult::DeviceInUse if currently in use.
     *
     * @thread_safety 内部加锁，任意线程安全。
     */
    DeviceOperationResult unbind_host_device_by_fd(intptr_t fd);

    /**
     * @brief Remove a dead device from the device lists.
     *
     * This function should not be called with a busid that is still in use.
     * A device found in the available list is removed unconditionally (whatever
     * handler type it carries — leaving it behind would make the Server keep
     * believing it is usable); if it is not in that list but currently in use,
     * the session is stopped instead and the device is dropped later by the
     * session teardown. Removing from the available list makes the Server emit
     * on_device_released(busid, DeviceRemoved) (see ServerObserver).
     *
     * @param busid The bus ID of the device to remove.
     * @return DeviceOperationResult::Success if found and removed,
     *         DeviceOperationResult::DeviceNotFound if not found.
     *
     * @thread_safety 内部加锁，任意线程安全。
     */
    DeviceOperationResult try_remove_dead_device(const std::string &busid);

    /**
     * @brief Notify that a device has been physically removed (Android 模式).
     *
     * This should be called when the system detects a USB device has been detached.
     * If the device is currently in use, it will trigger disconnection and stop the session.
     * Removing from the available list makes the Server emit
     * on_device_released(busid, DeviceRemoved) (see ServerObserver).
     *
     * @param busid The bus ID of the removed device.
     * @return DeviceOperationResult::Success if found and handled,
     *         DeviceOperationResult::DeviceNotFound if not found.
     *
     * @thread_safety 内部加锁，任意线程安全。
     */
    DeviceOperationResult notify_device_removed(const std::string &busid);

    /**
     * @brief Start the server listening on the specified endpoint.
     *
     * Also starts the hotplug monitor if enabled and supported.
     *
     * @param ep The TCP endpoint to listen on.
     * @return The error code if the server fails to start (e.g. port already
     *         in use), no error otherwise. Does not throw.
     *
     * @thread_safety 不可并发调用。已在运行时直接返回成功（幂等）；
     *                停止后需先调用 stop() 才能再次 start。
     */
    usbipdcpp::error_code start(const asio::ip::tcp::endpoint &ep);

    /**
     * @brief Stop the server.
     *
     * Stops the hotplug monitor, closes all device handles, releases interfaces,
     * and reattaches kernel drivers.
     *
     * @thread_safety 不可并发调用。必须在 start() 之后、析构之前调用。
     */
    void stop();

    ~LibusbServer();

    /**
     * @brief Print detailed information about a USB device to stdout.
     *
     * Displays device name, bus ID, VID/PID, USB version, device class, and speed.
     * Also shows whether the device is exported, available, or unbound.
     *
     * @param dev The libusb device to print information about.
     * @param skip_name Skip device name lookup (avoids calling get_device_names which may
     *                  block on libusb_open). When true, VID:PID is printed instead.
     *
     * @thread_safety 内部加锁读取设备状态，任意线程安全。
     */
    void print_device(libusb_device *dev, bool skip_name = false);

    /**
     * @brief List all USB devices connected to the host.
     *
     * Prints detailed information about each device to stdout.
     *
     * @thread_safety 使用 libusb 全局设备列表（libusb_get_device_list），任意线程安全。
     */
    void list_host_devices();

    /**
     * @brief 扫描并绑定所有当前连接的设备。
     *
     * 根据 config.skip_hub 自动跳过 hub 设备。
     * 已绑定或在用的设备也会跳过。可在任意线程调用。
     */
    void bind_existing_devices();

    /**
     * @brief Get the underlying Server instance.
     *
     * 与虚拟设备共用同一监听端口：物理设备经 bind_* 进入 server 的
     * available_devices，虚拟设备用 `get_server().add_device(虚拟 UsbDevice)`
     * 加进同一个 Server 即可——Server 对设备后端无感知（UsbDevice 统一承载
     * LibusbDeviceHandler / VirtualDeviceHandler）。
     *
     * @warning 混用时注意 busid 唯一性：客户端按 busid attach，重复 busid
     *          会命中不确定的设备。虚拟设备默认 busid 常为 "1-1"，与真实
     *          设备的总线号（如 "1-1"）可能撞车，混用前给虚拟设备另行指定
     *          不冲突的 busid。
     *
     * @return Reference to the internal Server object.
     *
     * @thread_safety 始终安全（仅返回引用）。对返回对象的操作需遵循 Server 的线程约束。
     */
    Server &get_server() {
        return server;
    }

    /**
     * @brief Get the manufacturer and product names of a USB device.
     *
     * @warning This function calls libusb_open() which is blocking I/O. Avoid calling it
     *          from the libusb event thread (e.g. hotplug callback) or performance-critical
     *          paths. On platforms with a shared USB/Ethernet bus (e.g. Raspberry Pi 3B),
     *          concurrent libusb_open calls may cause network drops.
     *
     * @param device The libusb device to get names from.
     * @return A pair containing {manufacturer, product} names. Returns "Unknown Manufacturer"
     *         or "Unknown Product" if the corresponding string descriptor is not available.
     *
     * @thread_safety 静态方法，打开独立的 libusb handle，任意线程安全。
     */
    static std::pair<std::string, std::string> get_device_names(libusb_device *device);

    /**
     * @brief Find a libusb device by its bus ID.
     *
     * @param busid The bus ID to search for (e.g., "1-2.3").
     * @return A libusb_device pointer if found, nullptr otherwise. The caller must call
     *         libusb_unref_device() when done with the device.
     *
     * @thread_safety 静态方法，使用 libusb 全局设备列表，任意线程安全。
     */
    static libusb_device *find_by_busid(const std::string &busid);

    /**
     * @brief Set whether hotplug monitoring is enabled.
     *
     * Hotplug monitoring is enabled by default. On Android without root privileges,
     * hotplug is not supported and should be disabled before starting the server.
     *
     * @param enabled true to enable hotplug monitoring, false to disable.
     *
     * @thread_safety 必须在 start() 之前调用。
     */
    void set_hotplug_enabled(bool enabled) {
        hotplug_enabled_by_user_ = enabled;
    }

    /**
     * @brief Check if hotplug monitoring is enabled.
     *
     * @return true if hotplug monitoring is enabled, false otherwise.
     *
     * @thread_safety 读取原子变量，任意线程安全。但应在 start() 之后才有效。
     */
    bool is_hotplug_enabled() const {
        return hotplug_enabled_by_user_;
    }

protected:
    Server server;

    std::atomic<bool> should_exit_libusb_event_thread = false;

    // 不可在这个线程发送网络包
    std::thread libusb_event_thread;

    // 热插拔相关
    libusb_hotplug_callback_handle hotplug_handle_ = 0;
    bool hotplug_enabled_ = false;
    bool hotplug_enabled_by_user_ = true; // 用户设置的开关，默认启用

    LibusbServerConfig config;

    void start_hotplug_monitor();
    void stop_hotplug_monitor();

    void handle_device_arrived(libusb_device *device);
    void handle_device_left(const std::string &busid);

    static int LIBUSB_CALL hotplug_callback(libusb_context *ctx, libusb_device *device, libusb_hotplug_event event,
                                            void *user_data);
};
} // namespace usbipdcpp
