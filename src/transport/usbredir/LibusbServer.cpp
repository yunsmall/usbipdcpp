#include "usbipdcpp/transport/usbredir/LibusbServer.h"

#include <atomic>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

#include <libusb-1.0/libusb.h>
#include <spdlog/spdlog.h>

#include "usbipdcpp/host/libusb/HostDevice.h"
#include "usbipdcpp/host/libusb/tools.h"
#include "usbipdcpp/transport/usbredir/Server.h"

namespace usbipdcpp::usbredir {

class LibusbServer::Impl {
public:
    ~Impl() {
        stop();
    }

    bool set_device_by_busid(const std::string &busid, libusb::HostDeviceError &err) {
        err = libusb::HostDeviceError::None;
        if (server.is_running()) {
            SPDLOG_ERROR("usbredir: 服务器运行中不能更换设备");
            return false;
        }
        auto *native = libusb::find_by_busid(busid);
        if (!native) {
            SPDLOG_WARN("usbredir: 未找到 busid 为 {} 的设备", busid);
            err = libusb::HostDeviceError::InvalidDevice;
            return false;
        }
        auto created = libusb::make_host_device(native, {}, err);
        if (!created) {
            return false;
        }
        device = std::move(created);
        return true;
    }

    bool set_device_by_fd(intptr_t fd, libusb::HostDeviceError &err) {
        if (server.is_running()) {
            SPDLOG_ERROR("usbredir: 服务器运行中不能更换设备");
            err = libusb::HostDeviceError::InvalidDevice;
            return false;
        }
        auto created = libusb::make_host_device_from_fd(fd, {}, err);
        if (!created) {
            return false;
        }
        device = std::move(created);
        return true;
    }

    void set_device_removed_callback(DeviceRemovedCallback callback) {
        removed_callback = std::move(callback);
        server.set_device_removed_callback(removed_callback);
    }

    usbipdcpp::error_code start(const asio::ip::tcp::endpoint &endpoint) {
        if (server.is_running()) {
            return {};
        }
        if (!device) {
            return make_error_code(ErrorType::INVALID_ARG);
        }

        server.set_device(device);
        server.set_device_removed_callback(removed_callback);

        // LibusbDeviceHandler 只提交传输，完成回调由这条事件线程派发
        if (!start_event_loop()) {
            return std::make_error_code(std::errc::resource_unavailable_try_again);
        }

        auto ec = server.start(endpoint);
        if (ec) {
            stop_event_loop();
        }
        return ec;
    }

    void stop() {
        // 先停服务器：会话收尾要等 libusb 事件线程派发完在途回调
        server.stop();
        stop_event_loop();
    }

    [[nodiscard]] bool is_running() const {
        return server.is_running();
    }

    [[nodiscard]] asio::ip::tcp::endpoint endpoint() const {
        return server.endpoint();
    }

private:
    bool start_event_loop() {
        if (event_running.load(std::memory_order_acquire)) {
            return true;
        }
        // 上一轮可能因 libusb 错误退出，线程还 joinable
        if (event_thread.joinable()) {
            event_thread.join();
        }
        if (hotplug_registered) {
            libusb_hotplug_deregister_callback(nullptr, hotplug_handle);
            hotplug_registered = false;
        }

        if (libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG)) {
            int ret = libusb_hotplug_register_callback(
                    nullptr, LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT, LIBUSB_HOTPLUG_NO_FLAGS, LIBUSB_HOTPLUG_MATCH_ANY,
                    LIBUSB_HOTPLUG_MATCH_ANY, LIBUSB_HOTPLUG_MATCH_ANY, hotplug_callback, this, &hotplug_handle);
            if (ret == 0) {
                hotplug_registered = true;
            }
            else {
                SPDLOG_WARN("usbredir: 注册 hotplug 回调失败: {}", libusb_strerror(ret));
            }
        }
        else {
            SPDLOG_INFO("usbredir: 当前平台不支持 hotplug，拔出只能靠传输错误发现");
        }

        event_running.store(true, std::memory_order_release);
        try {
            event_thread = std::thread([this] { run_event_loop(); });
        } catch (const std::exception &e) {
            event_running.store(false, std::memory_order_release);
            if (hotplug_registered) {
                libusb_hotplug_deregister_callback(nullptr, hotplug_handle);
                hotplug_registered = false;
            }
            SPDLOG_ERROR("usbredir: libusb 事件线程创建失败: {}", e.what());
            return false;
        }
        return true;
    }

    void stop_event_loop() {
        event_running.store(false, std::memory_order_release);
        if (event_thread.joinable()) {
            event_thread.join();
        }
        // join 之后本线程不再有回调在执行，再注销句柄
        if (hotplug_registered) {
            libusb_hotplug_deregister_callback(nullptr, hotplug_handle);
            hotplug_registered = false;
        }
    }

    void run_event_loop() {
        while (event_running.load(std::memory_order_acquire)) {
            // 超时轮询而不是阻塞：stop() 不用 libusb_interrupt_event_handler，
            // 避免打断同进程里 LibusbServer 等其它事件循环
            timeval timeout{};
            timeout.tv_usec = 100 * 1000;
            int ret = libusb_handle_events_timeout_completed(nullptr, &timeout, nullptr);
            if (ret == LIBUSB_ERROR_INTERRUPTED) {
                continue;
            }
            if (ret < 0) {
                SPDLOG_ERROR("usbredir: libusb 事件循环错误: {}", libusb_strerror(ret));
                break;
            }
        }
        event_running.store(false, std::memory_order_release);
    }

    static int LIBUSB_CALL hotplug_callback(libusb_context *ctx, libusb_device *native, libusb_hotplug_event event,
                                            void *user_data) {
        auto *self = static_cast<Impl *>(user_data);
        if (event != LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT || !self->event_running.load(std::memory_order_acquire)) {
            return 0;
        }
        // 只关心当前导出的那一台设备
        if (self->device && libusb::get_device_busid(native) == self->device->busid) {
            self->server.notify_device_removed();
        }
        return 0;
    }

    std::shared_ptr<UsbDevice> device;
    DeviceRemovedCallback removed_callback;
    Server server;

    std::atomic<bool> event_running{false};
    std::thread event_thread;
    libusb_hotplug_callback_handle hotplug_handle{};
    bool hotplug_registered = false;
};

LibusbServer::LibusbServer() : impl(std::make_unique<Impl>()) {
}

LibusbServer::~LibusbServer() = default;

bool LibusbServer::set_device_by_busid(const std::string &busid, libusb::HostDeviceError &err) {
    return impl->set_device_by_busid(busid, err);
}

bool LibusbServer::set_device_by_fd(intptr_t fd, libusb::HostDeviceError &err) {
    return impl->set_device_by_fd(fd, err);
}

void LibusbServer::set_device_removed_callback(DeviceRemovedCallback callback) {
    impl->set_device_removed_callback(std::move(callback));
}

usbipdcpp::error_code LibusbServer::start(const asio::ip::tcp::endpoint &endpoint) {
    return impl->start(endpoint);
}

void LibusbServer::stop() {
    impl->stop();
}

bool LibusbServer::is_running() const {
    return impl->is_running();
}

asio::ip::tcp::endpoint LibusbServer::endpoint() const {
    return impl->endpoint();
}

} // namespace usbipdcpp::usbredir
