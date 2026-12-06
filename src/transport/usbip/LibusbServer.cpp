#include "usbipdcpp/transport/usbip/LibusbServer.h"

#include <iostream>
#include <memory>

#include <spdlog/spdlog.h>

#include "usbipdcpp/host/libusb/HostDevice.h"
#include "usbipdcpp/host/libusb/LibusbDeviceHandler.h"
#include "usbipdcpp/host/libusb/tools.h"

using namespace usbipdcpp;
using namespace usbipdcpp::usbip;
using namespace usbipdcpp::libusb;

namespace {
void log_device_state(Server &server) {
    std::lock_guard lock(server.get_devices_mutex());
    auto &available = server.get_available_devices();
    auto &using_devices = server.get_using_devices();

    std::string avail_busids;
    for (auto &d: available) {
        if (!avail_busids.empty())
            avail_busids += ", ";
        avail_busids += d->busid;
    }
    std::string using_busids;
    for (auto &[busid, d]: using_devices) {
        if (!using_busids.empty())
            using_busids += ", ";
        using_busids += busid;
    }

    SPDLOG_INFO("设备状态: 可用 {} 个 [{}] | 使用中 {} 个 [{}]", available.size(), avail_busids, using_devices.size(),
                using_busids);
}

} // namespace

LibusbServer::LibusbServer(const LibusbServerConfig& config) : config(config) {
}

std::pair<std::string, std::string> LibusbServer::get_device_names(libusb_device *device) {
    return usbipdcpp::libusb::get_device_names(device);
}

void LibusbServer::print_device(libusb_device *dev, bool skip_name) {
    libusb_device_descriptor desc{};
    // 获取设备描述符
    auto err = libusb_get_device_descriptor(dev, &desc);
    if (err) {
        SPDLOG_ERROR("无法获取设备描述符：{}", libusb_strerror(err));
        return;
    }
    // 打印设备信息
    std::string device_name;
    if (skip_name) {
        device_name = std::format("{:04x}:{:04x}", desc.idVendor, desc.idProduct);
    } else {
        auto [mfr, product] = get_device_names(dev);
        device_name = std::format("{}-{}", mfr, product);
    }
    auto busid = get_device_busid(dev);
    bool is_used = false;
    bool is_available = false;
    {
        std::shared_lock lock(server.get_devices_mutex());
        auto &server_using_devices = server.get_using_devices();
        auto &server_available_devices = server.get_available_devices();
        if (server_using_devices.contains(busid)) {
            is_used = true;
        }
        for (auto & server_available_device : server_available_devices) {
            if (server_available_device->busid == busid) {
                is_available = true;
            }
        }
    }
    std::cout << std::format("Device name: {} ({})", device_name,
                             is_used ? "exported" : (is_available ? "available" : "unbinded"))
              << std::endl;
    std::cout << std::format("busid: {}", busid) << std::endl;
    std::cout << std::format("  VID: 0x{:2x}", desc.idVendor) << std::endl;
    std::cout << std::format("  PID: 0x{:2x}", desc.idProduct) << std::endl;
    auto version = Version(desc.bcdUSB);
    std::cout << std::format("  USB version: {}.{}.{}", version.major, version.minor, version.patch) << std::endl;
    std::cout << std::format("  Class: 0x{:2x}", static_cast<int>(desc.bDeviceClass)) << std::endl;
    std::cout << "  Speed: ";
    // 解析设备速度
    switch (libusb_get_device_speed(dev)) {
        case LIBUSB_SPEED_LOW:
            std::cout << "1.5 Mbps (Low)";
            break;
        case LIBUSB_SPEED_FULL:
            std::cout << "12 Mbps (Full)";
            break;
        case LIBUSB_SPEED_HIGH:
            std::cout << "480 Mbps (High)";
            break;
        case LIBUSB_SPEED_SUPER:
            std::cout << "5 Gbps (Super)";
            break;
        case LIBUSB_SPEED_SUPER_PLUS:
            std::cout << "10 Gbps (Super+)";
            break;
        default:
            std::cout << "Unknown speed";
    }
    std::cout << std::endl;
}

void LibusbServer::list_host_devices() {
    libusb_device **devs = nullptr;
    auto dev_nums = libusb_get_device_list(nullptr, &devs);
    if (dev_nums < 0) {
        // 失败时 devs 未被赋值（保持 nullptr），不能往下走
        // libusb_free_device_list(devs, 1)（free 未初始化指针是未定义行为）
        SPDLOG_ERROR("libusb_get_device_list 失败: {}", libusb_strerror(static_cast<int>(dev_nums)));
        return;
    }
    for (auto dev_i = 0; dev_i < dev_nums; dev_i++) {
        if (config.skip_hub) {
            libusb_device_descriptor desc{};
            if (libusb_get_device_descriptor(devs[dev_i], &desc) == 0 &&
                desc.bDeviceClass == LIBUSB_CLASS_HUB)
                continue;
        }
        print_device(devs[dev_i]);
        std::cout << std::endl;
    }
    libusb_free_device_list(devs, 1);
}

libusb_device *LibusbServer::find_by_busid(const std::string &busid) {
    return usbipdcpp::libusb::find_by_busid(busid);
}

DeviceOperationResult LibusbServer::bind_host_device(libusb_device *dev) {
    if (dev == nullptr) {
        SPDLOG_ERROR("dev 不能为空");
        return DeviceOperationResult::DeviceNotFound;
    }

    HostDeviceOptions options;
    options.skip_hub = config.skip_hub;
    options.filter = config.device_bind_filter;
    options.handler_config = config.device_handler_config;

    // 工厂接管 dev 引用：成功失败都由它释放，这里不再持有 guard
    HostDeviceError host_err = HostDeviceError::None;
    auto current_device = make_host_device(dev, options, host_err);
    if (!current_device) {
        switch (host_err) {
            case HostDeviceError::HubFiltered:
                SPDLOG_DEBUG("跳过 hub 设备");
                return DeviceOperationResult::HubFiltered;
            case HostDeviceError::Filtered:
                SPDLOG_DEBUG("设备被 device_bind_filter 跳过");
                return DeviceOperationResult::DeviceFiltered;
            case HostDeviceError::DescriptorFailed:
                SPDLOG_WARN("无法获取设备描述符");
                return DeviceOperationResult::GetDescriptorFailed;
            case HostDeviceError::ConfigFailed:
                SPDLOG_WARN("无法获取设备当前的配置描述符");
                return DeviceOperationResult::GetConfigFailed;
            case HostDeviceError::InvalidDevice:
            case HostDeviceError::NotFound: // make_host_device 不产生
            case HostDeviceError::OpenFailed:
            case HostDeviceError::None:
                return DeviceOperationResult::DeviceOpenFailed;
        }
        return DeviceOperationResult::DeviceOpenFailed;
    }

    // busid 查重与添加由 Server::add_device 在同一把锁内原子完成，成功后的
    // on_device_added 也由它自己在锁外发出——后端不直接操作设备容器
    const auto busid = current_device->busid;
    const auto add_status = server.add_device(std::move(current_device));
    if (add_status != AddDeviceStatus::Added) {
        // busid 冲突未添加：设备已在 add_device 内析构，handler 析构时释放
        // libusb 引用
        return add_status == AddDeviceStatus::InUse ? DeviceOperationResult::DeviceInUse
                                                    : DeviceOperationResult::DeviceAlreadyBound;
    }

    SPDLOG_INFO("设备 {} 已添加到可用列表", busid);
    log_device_state(server);
    return DeviceOperationResult::Success;
}

DeviceOperationResult LibusbServer::bind_host_device_with_wrapped_fd(intptr_t fd) {
    if (fd < 0) {
        SPDLOG_ERROR("fd 无效");
        return DeviceOperationResult::DeviceNotFound;
    }

    HostDeviceError host_err = HostDeviceError::None;
    auto current_device = make_host_device_from_fd(fd, config.device_handler_config, host_err);
    if (!current_device) {
        switch (host_err) {
            case HostDeviceError::OpenFailed:
                return DeviceOperationResult::DeviceOpenFailed;
            case HostDeviceError::DescriptorFailed:
                return DeviceOperationResult::GetDescriptorFailed;
            case HostDeviceError::ConfigFailed:
                return DeviceOperationResult::GetConfigFailed;
            case HostDeviceError::InvalidDevice:
            case HostDeviceError::NotFound: // make_host_device_from_fd 不产生
            case HostDeviceError::HubFiltered: // fd 模式不经过过滤，仅作防御
            case HostDeviceError::Filtered:
            case HostDeviceError::None:
                return DeviceOperationResult::DeviceNotFound;
        }
        return DeviceOperationResult::DeviceNotFound;
    }

    // busid 查重与添加由 Server::add_device 在同一把锁内原子完成
    // （见 bind_host_device 的注释）
    const auto busid = current_device->busid;
    const auto add_status = server.add_device(std::move(current_device));
    if (add_status != AddDeviceStatus::Added) {
        // busid 冲突未添加（Android 模式没有设备引用需要释放，fd 由调用方持有）
        return add_status == AddDeviceStatus::InUse ? DeviceOperationResult::DeviceInUse
                                                    : DeviceOperationResult::DeviceAlreadyBound;
    }

    SPDLOG_INFO("设备 {} 已添加到可用列表 (fd={})", busid, fd);
    log_device_state(server);
    return DeviceOperationResult::Success;
}

DeviceOperationResult LibusbServer::unbind_host_device(libusb_device *device) {
    if (device == nullptr) {
        SPDLOG_ERROR("device 不能为空");
        return DeviceOperationResult::DeviceNotFound;
    }
    auto target_busid = get_device_busid(device);

    // 从可用列表摘除：Server::detach_available_device 锁内摘除 + 锁外发
    // on_device_released(DeviceRemoved)（后端主动解绑与物理拔出同一语义）
    if (auto detached = server.detach_available_device(target_busid)) {
        if (auto handler = std::dynamic_pointer_cast<LibusbDeviceHandler>(detached->handler)) {
            // 如果接口已声明，需要释放
            if (handler->interfaces_claimed_) {
                handler->release_and_close_device();
            }
            // 释放设备引用
            if (handler->native_device_) {
                libusb_unref_device(handler->native_device_);
                handler->native_device_ = nullptr;
            }
        }
        libusb_unref_device(device);
        spdlog::info("成功取消绑定");
        log_device_state(server);
        return DeviceOperationResult::Success;
    }

    // 不在可用列表：区分"正在使用"与"找不到"
    auto result = DeviceOperationResult::DeviceNotFound;
    {
        std::shared_lock lock(server.get_devices_mutex());
        if (server.get_using_devices().contains(target_busid)) {
            SPDLOG_WARN("正在使用的设备不支持解绑");
            result = DeviceOperationResult::DeviceInUse;
        }
    }
    if (result == DeviceOperationResult::DeviceNotFound) {
        SPDLOG_WARN("可使用的设备中无目标设备");
    }
    libusb_unref_device(device);
    log_device_state(server);
    return result;
}

DeviceOperationResult LibusbServer::unbind_host_device_by_fd(intptr_t fd) {
    // 负 fd 是无效值；普通模式 handler 的 wrapped_fd_ 也初始化为 -1，
    // 不拦住会把普通模式设备当成 Android 设备摘除
    if (fd < 0) {
        SPDLOG_WARN("fd 无效: {}", fd);
        return DeviceOperationResult::DeviceNotFound;
    }
    // 先查该 fd 对应可用列表里的哪个 busid（detach_available_device 按 busid
    // 操作）。查询与摘除是两次加锁：解绑是低频操作，中间的状态变化无碍
    std::string target_busid;
    {
        std::shared_lock lock(server.get_devices_mutex());
        for (const auto &dev: server.get_available_devices()) {
            if (auto handler = std::dynamic_pointer_cast<LibusbDeviceHandler>(dev->handler)) {
                if (handler->wrapped_fd_ == fd) {
                    target_busid = dev->busid;
                    break;
                }
            }
        }
    }

    // 从可用列表摘除：锁内摘除 + 锁外发 on_device_released(DeviceRemoved)
    if (!target_busid.empty()) {
        if (auto detached = server.detach_available_device(target_busid)) {
            if (auto handler = std::dynamic_pointer_cast<LibusbDeviceHandler>(detached->handler)) {
                // 如果接口已声明，需要释放
                if (handler->interfaces_claimed_) {
                    handler->release_and_close_device();
                }
                // Android 模式没有 native_device_，无需释放
            }
            SPDLOG_INFO("成功取消绑定设备 {} (fd={})", target_busid, fd);
            log_device_state(server);
            return DeviceOperationResult::Success;
        }
    }

    // 没在可用列表里找到：看是否正在使用中
    {
        std::shared_lock lock(server.get_devices_mutex());
        for (const auto &entry: server.get_using_devices()) {
            if (auto handler = std::dynamic_pointer_cast<LibusbDeviceHandler>(entry.second->handler)) {
                if (handler->wrapped_fd_ == fd) {
                    SPDLOG_WARN("设备正在使用中，不支持解绑 (fd={})", fd);
                    return DeviceOperationResult::DeviceInUse;
                }
            }
        }
    }
    SPDLOG_WARN("未找到 fd={} 的设备", fd);
    return DeviceOperationResult::DeviceNotFound;
}

DeviceOperationResult LibusbServer::try_remove_dead_device(const std::string &busid) {
    // 先试可用列表：Server::detach_available_device 锁内摘除 + 锁外发通知。
    // 与旧实现的一处差别：不再"仅当 handler 是 LibusbDeviceHandler 才移除"——
    // 摘除即视为设备消失（残留会让 Server 一直认为它可用）
    if (auto detached = server.detach_available_device(busid)) {
        if (auto libusb_device_handler = std::dynamic_pointer_cast<LibusbDeviceHandler>(detached->handler)) {
            // 设备可能未打开
            if (libusb_device_handler->native_handle) {
                libusb_close(libusb_device_handler->native_handle);
                libusb_device_handler->native_handle = nullptr;
            }
            // 释放设备引用
            if (libusb_device_handler->native_device_) {
                libusb_unref_device(libusb_device_handler->native_device_);
                libusb_device_handler->native_device_ = nullptr;
            }
        }
        spdlog::info("删除可用设备中的{}", busid);
        return DeviceOperationResult::Success;
    }

    // 不在可用列表：若正在使用中则触发断连（通知由会话收尾的 release_device 发）。
    // 取 handler 与通知分两步（理由见 handle_device_left：lock 外调用
    // trigger_session_stop 的 socket 操作）
    std::shared_ptr<AbstDeviceHandler> handler;
    {
        std::lock_guard lock(server.get_devices_mutex());
        auto &server_using_devices = server.get_using_devices();
        if (auto device = server_using_devices.find(busid); device != server_using_devices.end()) {
            handler = device->second->handler;
        }
    }
    if (handler && std::dynamic_pointer_cast<LibusbDeviceHandler>(handler)) {
        // 设备正在使用中：不能直接 close handle / unref device——挂起的
        // libusb 传输回调持有 handler 裸指针，erase 后 handler 引用计数归零
        // 即析构，回调再访问 handler 是 use-after-free；且 session 对设备
        // 拔出毫无感知。与 handle_device_left 的拔出路径一致：置
        // device_removed 并触发会话停止，由 session 收尾（on_disconnection）
        // 完成取消传输、等待回调、释放接口的完整清理，随后设备按
        // is_device_removed() 从 using 列表移除，不会移回可用列表
        handler->on_device_removed();
        SPDLOG_WARN("正在使用的设备被拔出，强制关闭 Session: {}", busid);
        handler->trigger_session_stop();
        return DeviceOperationResult::Success;
    }

    SPDLOG_WARN("无法找到busid为{}的设备", busid);
    return DeviceOperationResult::DeviceNotFound;
}

// 预留 API：当前内部无调用点（热插拔拔出逻辑由 handle_device_left 承担，
// 逻辑与之基本相同），保留供外部使用者按需调用
DeviceOperationResult LibusbServer::notify_device_removed(const std::string &busid) {
    SPDLOG_INFO("设备被拔出: {}", busid);

    // 1. 先试可用列表：Server::detach_available_device 在锁内摘除设备、在锁外
    // 发 on_device_released(DeviceRemoved)
    if (auto detached = server.detach_available_device(busid)) {
        if (auto handler = std::dynamic_pointer_cast<LibusbDeviceHandler>(detached->handler)) {
            if (handler->native_handle) {
                libusb_close(handler->native_handle);
                handler->native_handle = nullptr;
            }
            if (handler->native_device_) {
                libusb_unref_device(handler->native_device_);
                handler->native_device_ = nullptr;
            }
        }
        SPDLOG_INFO("已从已绑定设备列表移除: {}", busid);
        return DeviceOperationResult::Success;
    }

    // 2. 不在可用列表：若正在使用中则触发断连（通知由会话收尾的 release_device 发）。
    // 取 handler 与通知分两步（理由见 handle_device_left）
    std::shared_ptr<AbstDeviceHandler> handler;
    {
        std::lock_guard lock(server.get_devices_mutex());
        auto &using_devices = server.get_using_devices();
        if (auto it = using_devices.find(busid); it != using_devices.end()) {
            handler = it->second->handler;
        }
    }
    if (handler) {
        handler->on_device_removed();
        SPDLOG_WARN("正在使用的设备被拔出，强制关闭 Session: {}", busid);
        handler->trigger_session_stop();
        return DeviceOperationResult::Success;
    }

    SPDLOG_WARN("未找到设备: {}", busid);
    return DeviceOperationResult::DeviceNotFound;
}

void LibusbServer::start_hotplug_monitor() {
    // 已注册时直接返回：重复注册会覆盖 hotplug_handle_，旧句柄再也无法注销。
    // 只认 hotplug_enabled_，stop 时它会被清掉，重启才能重新注册
    if (hotplug_enabled_) {
        return;
    }
    if (!hotplug_enabled_by_user_) {
        SPDLOG_DEBUG("热插拔监控已被用户禁用");
        return;
    }

    if (!libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG)) {
        SPDLOG_WARN("当前 libusb 不支持热插拔");
        return;
    }

    int ret = libusb_hotplug_register_callback(
            nullptr,
            static_cast<libusb_hotplug_event>(LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT),
            LIBUSB_HOTPLUG_NO_FLAGS, LIBUSB_HOTPLUG_MATCH_ANY, LIBUSB_HOTPLUG_MATCH_ANY, LIBUSB_HOTPLUG_MATCH_ANY,
            hotplug_callback, this, &hotplug_handle_);

    if (ret == 0) {
        hotplug_enabled_ = true;
        SPDLOG_INFO("热插拔监控已启动");
    }
    else {
        SPDLOG_ERROR("注册热插拔回调失败: {}", libusb_strerror(ret));
    }
}

void LibusbServer::stop_hotplug_monitor() {
    if (hotplug_enabled_) {
        libusb_hotplug_deregister_callback(nullptr, hotplug_handle_);
        hotplug_enabled_ = false;
        SPDLOG_INFO("热插拔监控已停止");
    }
}

int LIBUSB_CALL LibusbServer::hotplug_callback(libusb_context *ctx, libusb_device *device, libusb_hotplug_event event,
                                               void *user_data) {
    auto *server = static_cast<LibusbServer *>(user_data);

    if (event == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED) {
        server->handle_device_arrived(device);
    }
    else if (event == LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT) {
        auto busid = get_device_busid(device);
        server->handle_device_left(busid);
    }

    return 0;
}

void LibusbServer::handle_device_arrived(libusb_device *device) {
    auto busid = get_device_busid(device);

    // 检查是否已绑定
    {
        std::shared_lock lock(server.get_devices_mutex());
        for (const auto &dev: server.get_available_devices()) {
            if (dev->busid == busid) {
                SPDLOG_DEBUG("设备 {} 已在已绑定列表中", busid);
                return;
            }
        }
        if (server.get_using_devices().contains(busid)) {
            SPDLOG_DEBUG("设备 {} 正在使用中", busid);
            return;
        }
    }

    // 打印设备信息（热插拔回调运行在 libusb 事件线程，必须始终跳过设备名
    // 查询——get_device_names 会 libusb_open，可能阻塞事件线程的事件处理；
    // 显示 VID:PID 已足够。设备名查询只在主线程的 list_host_devices 使用）
    SPDLOG_INFO("检测到新设备插入:");
    print_device(device, true);

    // 自动绑定的 bind_host_device 会调 libusb_get_active_config_descriptor：
    // Linux 主平台（usbfs 后端）该调用是同步 ioctl，不经过 libusb 事件
    // 循环，在热插拔回调中调用安全；darwin（macOS）等同步 I/O 走事件循环
    // 的后端理论上有嵌套事件处理风险，但本项目无该平台的真设备运行场景。
    // 不把绑定投递到工作线程：引入队列/线程/生命周期管理复杂度，嵌入式
    // 平台实现困难，而主平台行为已被验证安全
    if (config.auto_bind_hotplug) {
        SPDLOG_INFO("自动绑定新设备: {}", busid);
        libusb_ref_device(device); // bind_host_device 会接管引用
        auto result = bind_host_device(device);
        if (result == DeviceOperationResult::Success) {
            SPDLOG_INFO("自动绑定成功: {}", busid);
        } else if (result == DeviceOperationResult::HubFiltered) {
            SPDLOG_DEBUG("新设备 {} 为 hub，跳过", busid);
        } else if (result == DeviceOperationResult::DeviceFiltered) {
            SPDLOG_DEBUG("新设备 {} 被 device_bind_filter 跳过", busid);
        } else {
            SPDLOG_WARN("自动绑定失败: {}", busid);
        }
    }
}

void LibusbServer::handle_device_left(const std::string &busid) {
    SPDLOG_INFO("检测到设备拔出: {}", busid);

    // 1. 先试可用列表：Server::detach_available_device 在锁内摘除设备、在锁外
    // 发 on_device_released(DeviceRemoved)——后端不直接操作容器、也不自己发通知
    if (auto detached = server.detach_available_device(busid)) {
        if (auto handler = std::dynamic_pointer_cast<LibusbDeviceHandler>(detached->handler)) {
            // 设备可能未打开
            if (handler->native_handle) {
                libusb_close(handler->native_handle);
                handler->native_handle = nullptr;
            }
            if (handler->native_device_) {
                libusb_unref_device(handler->native_device_);
                handler->native_device_ = nullptr;
            }
        }
        SPDLOG_INFO("已从已绑定设备列表移除: {}", busid);
        // 设备已被摘除，此刻清理它不必持锁（其他线程已拿不到它）
        return;
    }

    // 2. 不在可用列表：若正在使用中则触发断连。这条路径不发通知——设备留在
    // using 列表，由会话收尾时的 release_device 按 is_device_removed() 丢弃
    // 并发 on_device_released(DeviceRemoved)
    //
    // 取 handler 与通知分两步：trigger_session_stop 会触碰 Session 的 socket
    // 锁，不应与设备列表锁嵌套（同 Server 的「回调在锁外发出」约定）；shared_ptr
    // 副本保证锁外调用期间 handler 不会被释放
    std::shared_ptr<AbstDeviceHandler> handler;
    {
        std::lock_guard lock(server.get_devices_mutex());
        auto &using_devices = server.get_using_devices();
        if (auto it = using_devices.find(busid); it != using_devices.end()) {
            handler = it->second->handler;
        }
    }
    if (handler) {
        // 通过 AbstDeviceHandler 接口通知（后端无关）
        handler->on_device_removed();
        // 强制关闭 Session
        SPDLOG_WARN("正在使用的设备被拔出，强制关闭 Session: {}", busid);
        handler->trigger_session_stop();
    }
}

void LibusbServer::bind_existing_devices() {
    libusb_device **devs = nullptr;
    ssize_t dev_nums = libusb_get_device_list(nullptr, &devs);
    if (dev_nums < 0) {
        SPDLOG_ERROR("libusb_get_device_list 失败: {}", libusb_strerror(static_cast<int>(dev_nums)));
        return;
    }
    int bound = 0, skipped = 0;
    for (ssize_t i = 0; i < dev_nums; i++) {
        auto busid = get_device_busid(devs[i]);
        // 跳过已绑定或在用的设备
        {
            std::shared_lock lock(server.get_devices_mutex());
            bool already_known = server.get_using_devices().contains(busid);
            if (!already_known) {
                for (const auto &d : server.get_available_devices()) {
                    if (d->busid == busid) { already_known = true; break; }
                }
            }
            if (already_known) continue;
        }
        libusb_ref_device(devs[i]); // bind_host_device 接管引用
        auto result = bind_host_device(devs[i]);
        switch (result) {
            case DeviceOperationResult::Success: bound++; break;
            case DeviceOperationResult::HubFiltered: skipped++; break;
            case DeviceOperationResult::DeviceFiltered: skipped++; break;
            default: break;
        }
    }
    // 第二个参数传 1：列表本身为每个设备持有一个引用，必须释放。
    // bind 成功的设备另有 libusb_ref_device 的引用由 handler 接管（析构时 unref），互不冲突。
    // 传 0 会导致每个设备泄漏一个引用，libusb_device 永不销毁
    libusb_free_device_list(devs, 1);
    SPDLOG_INFO("扫描绑定完成: {} 个绑定, {} 个被跳过（hub 或 device_bind_filter）", bound, skipped);
}

usbipdcpp::error_code LibusbServer::start(const asio::ip::tcp::endpoint &ep) {
    // 与 Server::start 的幂等语义一致：已在运行直接返回成功。否则下面
    // 对 joinable 的 std::thread 赋值会触发 std::terminate
    if (libusb_event_thread.joinable()) {
        return {};
    }
    start_hotplug_monitor();

    should_exit_libusb_event_thread = false;

    // 线程创建失败（系统资源不足）时 std::thread 构造抛异常，start 承诺
    // 不抛异常（error_code 报告错误），捕获后清理已启动的热插拔监控并返回
    // 错误码（与 Server::start 的线程创建失败处理一致）
    try {
        libusb_event_thread = std::thread([this]() {
            try {
                SPDLOG_INFO("启动一个libusb device handle的libusb事件循环线程");
                while (!should_exit_libusb_event_thread) {
                    auto ret = libusb_handle_events(nullptr);

                    if (ret == LIBUSB_ERROR_INTERRUPTED && should_exit_libusb_event_thread) [[unlikely]] {
                        SPDLOG_INFO("libusb事件循环收到中断信号正常退出");
                        break;
                    }
                    if (ret < 0 && ret != LIBUSB_ERROR_INTERRUPTED) [[unlikely]] {
                        SPDLOG_ERROR("Event handling error: {}\n", libusb_strerror(ret));
                        break;
                    }
                }
                SPDLOG_TRACE("退出libusb事件循环");
            } catch (const std::exception &e) {
                // 事件循环异常（如 libusb 内部状态损坏）后无法恢复：所有
                // 传输回调都依赖本循环派发，循环死了 session 的断连清理
                // （on_disconnection 等 pending 归零）会永久等待，优雅退出
                // 无从谈起。用 std::exit 快速失败是唯一安全选择（替代方案
                // "退出线程"会让所有会话卡死，比崩溃更糟）；退出码留给
                // 宿主进程的监控/看门狗处理
                SPDLOG_ERROR("An unexpected exception occurs in libusb handler thread: {}", e.what());
                std::exit(1);
            }
        });
    } catch (...) {
        stop_hotplug_monitor();
        SPDLOG_ERROR("libusb 事件线程创建失败");
        return std::make_error_code(std::errc::resource_unavailable_try_again);
    }
    // Server::start 不抛异常，错误通过返回值报告（便于无异常环境的嵌入式平台）
    auto ec = server.start(ep);
    if (ec) [[unlikely]] {
        // start 失败（如端口被占）时调用方按失败处理、不再调 stop()，这里必须
        // 回收已启动的资源：注销热插拔监控并停掉 libusb 事件线程（join），
        // 否则线程仍 joinable，LibusbServer 析构（空析构）会触发 std::terminate
        stop_hotplug_monitor();
        should_exit_libusb_event_thread = true;
        libusb_interrupt_event_handler(nullptr);
        if (libusb_event_thread.joinable()) {
            libusb_event_thread.join();
        }
    }
    return ec;
}

void LibusbServer::stop() {
    stop_hotplug_monitor();
    // 顺序有讲究：server.stop()（打断 session → on_disconnection 等待
    // libusb 传输回调）必须在事件线程停止之前——session 的断连清理依赖
    // 事件线程持续处理回调（cancel 后回调在事件线程触发，pending 计数
    // 才能归零），先停事件线程会让 on_disconnection 永久等待。事件线程
    // 在最后 interrupt + join。hotplug deregister 不等待正在执行的回调，
    // 但回调只操作 devices_mutex 保护的列表，与下方清理互斥
    server.stop();
    SPDLOG_INFO("usbip服务器关闭");

    auto release_all_devices = [this] {
        std::lock_guard lock(server.get_devices_mutex());
        auto &server_using_devices = server.get_using_devices();
        auto &server_available_devices = server.get_available_devices();
        for (auto i = server_available_devices.begin(); i != server_available_devices.end(); ++i) {
            if (auto libusb_device_handler = std::dynamic_pointer_cast<LibusbDeviceHandler>((*i)->handler)) {
                if (libusb_device_handler->interfaces_claimed_) {
                    libusb_device_handler->release_and_close_device();
                }
                if (libusb_device_handler->native_device_) {
                    libusb_unref_device(libusb_device_handler->native_device_);
                    libusb_device_handler->native_device_ = nullptr;
                }
            }
        }
        server_available_devices.clear();

        for (auto using_dev_i = server_using_devices.begin(); using_dev_i != server_using_devices.end();
             ++using_dev_i) {
            if (auto libusb_device_handler =
                        std::dynamic_pointer_cast<LibusbDeviceHandler>(using_dev_i->second->handler)) {
                if (libusb_device_handler->interfaces_claimed_) {
                    libusb_device_handler->release_and_close_device();
                }
                if (libusb_device_handler->native_device_) {
                    libusb_unref_device(libusb_device_handler->native_device_);
                    libusb_device_handler->native_device_ = nullptr;
                }
            }
        }
        server_using_devices.clear();
    };
    release_all_devices();

    should_exit_libusb_event_thread = true;
    libusb_interrupt_event_handler(nullptr);
    spdlog::info("等待libusb事件线程结束");
    // 防御：start 失败（内部已 join）或从未 start 时线程不可 join，
    // 直接 join 会 std::terminate
    if (libusb_event_thread.joinable()) {
        libusb_event_thread.join();
    }
    spdlog::info("libusb事件线程结束");

    // deregister 不等待正在执行的热插拔回调：回调可能在第一次清理之后才把
    // 新绑定的设备加进列表，错过上面的释放。事件线程退出后不会再有回调，
    // 再扫一遍把这类设备释放掉，否则 native_handle/设备引用会泄漏到进程退出
    release_all_devices();
}

LibusbServer::~LibusbServer() {
}
