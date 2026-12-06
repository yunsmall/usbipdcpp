#include "usbipdcpp/transport/usbredir/Server.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <spdlog/spdlog.h>

#include "usbipdcpp/core/handler/DeviceHandler.h"

#include "Session.h"

namespace usbipdcpp::usbredir {

class Server::Impl {
public:
    Impl() = default;

    ~Impl() {
        stop();
    }

    void set_device(std::shared_ptr<UsbDevice> device) {
        std::lock_guard lock(mutex_);
        device_ = std::move(device);
        device_removed_.store(false, std::memory_order_release);
    }

    void set_device_removed_callback(DeviceRemovedCallback callback) {
        std::lock_guard lock(mutex_);
        removed_callback_ = std::move(callback);
    }

    void notify_device_removed() {
        std::shared_ptr<UsbDevice> device;
        std::shared_ptr<detail::Session> session;
        DeviceRemovedCallback callback;
        {
            std::lock_guard lock(mutex_);
            device = device_;
            session = session_;
            callback = removed_callback_;
        }
        if (!device || !device->handler) {
            return;
        }
        // hotplug 和传输错误路径可能同时发现同一台设备，只处理一次
        if (device_removed_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        // 标准设备侧行为（usbredirhost）：先向主机发 device_disconnect，
        // 由写线程刷出（对端支持 ack 才等）后再关闭会话。这里先请求，再停
        // handler，避免 stop_transfer 抢在 disconnect 包写出之前关 socket
        if (session) {
            session->request_device_disconnect();
        }
        device->handler->on_device_removed();
        device->handler->trigger_session_stop();

        if (callback) {
            // 回调通常是用户在事件线程里做通知，不能让异常穿出去
            try {
                callback();
            } catch (const std::exception &e) {
                SPDLOG_ERROR("usbredir: 设备移除回调异常: {}", e.what());
            } catch (...) {
                SPDLOG_ERROR("usbredir: 设备移除回调异常（未知类型）");
            }
        }
    }

    usbipdcpp::error_code start(const asio::ip::tcp::endpoint &endpoint) {
        std::lock_guard lock(mutex_);
        if (running_.load(std::memory_order_acquire)) {
            return {};
        }
        if (!device_) {
            return make_error_code(ErrorType::INVALID_ARG);
        }

        asio::error_code ec;
        io_.restart();
        acceptor_ = std::make_unique<asio::ip::tcp::acceptor>(io_);
        acceptor_->open(endpoint.protocol(), ec);
        if (ec) {
            return ec;
        }
        acceptor_->set_option(asio::ip::tcp::acceptor::reuse_address(true), ec);
        if (ec) {
            return ec;
        }
        acceptor_->bind(endpoint, ec);
        if (ec) {
            return ec;
        }
        acceptor_->listen(asio::socket_base::max_listen_connections, ec);
        if (ec) {
            return ec;
        }
        endpoint_ = acceptor_->local_endpoint(ec);
        if (ec) {
            return ec;
        }

        running_.store(true, std::memory_order_release);
        arm_accept();
        accept_thread_ = std::thread([this] { io_.run(); });
        SPDLOG_INFO("usbredir: 监听 {}:{}", endpoint_.address().to_string(), endpoint_.port());
        return {};
    }

    void stop() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        {
            std::lock_guard lock(mutex_);
            if (acceptor_) {
                asio::error_code ec;
                acceptor_->close(ec);
            }
        }
        io_.stop();
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }

        std::shared_ptr<detail::Session> session;
        {
            std::lock_guard lock(mutex_);
            session = session_;
        }
        if (session) {
            session->stop();
        }
        if (session_thread_.joinable()) {
            session_thread_.join();
        }
        {
            std::lock_guard lock(mutex_);
            acceptor_.reset();
            session_.reset();
        }
        SPDLOG_INFO("usbredir: 服务器已停止");
    }

    [[nodiscard]] bool is_running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] asio::ip::tcp::endpoint endpoint() const {
        std::lock_guard lock(mutex_);
        return endpoint_;
    }

private:
    void arm_accept() {
        acceptor_->async_accept([this](const asio::error_code &ec,
                                       asio::ip::tcp::socket socket) { on_accept(ec, std::move(socket)); });
    }

    void on_accept(const asio::error_code &ec, asio::ip::tcp::socket socket) {
        if (ec) {
            if (running_.load(std::memory_order_acquire)) {
                SPDLOG_ERROR("usbredir: accept 失败：{}", ec.message());
                arm_accept();
            }
            return;
        }
        if (!running_.load(std::memory_order_acquire)) {
            asio::error_code close_ec;
            socket.close(close_ec);
            return;
        }

        bool busy = false;
        {
            std::lock_guard lock(mutex_);
            if (session_thread_.joinable()) {
                if (!session_finished_.load(std::memory_order_acquire)) {
                    busy = true;
                }
                else {
                    // 上一个会话线程已退出（它在退出前把标志置位并释放了锁）
                    session_thread_.join();
                }
            }
            if (!busy) {
                session_ = std::make_shared<detail::Session>(std::move(socket), device_);
                session_finished_.store(false, std::memory_order_release);
                auto session = session_;
                session_thread_ = std::thread([this, session] {
                    session->run();
                    session_finished_.store(true, std::memory_order_release);
                    // 没有 hotplug 的平台靠传输错误发现 NO_DEVICE：会话收尾时
                    // 再走一次统一通知（hotplug 已通知过时会被去重）
                    if (device_ && device_->handler && device_->handler->is_device_removed()) {
                        notify_device_removed();
                    }
                });
            }
        }

        if (busy) {
            // usbredir 是点对点协议，同一时刻只服务一个客户端
            SPDLOG_WARN("usbredir: 已有客户端连接，拒绝新连接");
            asio::error_code close_ec;
            socket.close(close_ec);
        }
        arm_accept();
    }

    mutable std::mutex mutex_;
    std::shared_ptr<UsbDevice> device_;
    DeviceRemovedCallback removed_callback_;
    std::atomic<bool> device_removed_{false};
    asio::io_context io_;
    std::unique_ptr<asio::ip::tcp::acceptor> acceptor_;
    std::thread accept_thread_;
    std::thread session_thread_;
    std::shared_ptr<detail::Session> session_;
    std::atomic<bool> session_finished_{false};
    std::atomic<bool> running_{false};
    asio::ip::tcp::endpoint endpoint_{};
};

Server::Server() : impl_(std::make_unique<Impl>()) {
}

Server::~Server() = default;

void Server::set_device(std::shared_ptr<UsbDevice> device) {
    impl_->set_device(std::move(device));
}

void Server::set_device_removed_callback(DeviceRemovedCallback callback) {
    impl_->set_device_removed_callback(std::move(callback));
}

void Server::notify_device_removed() {
    impl_->notify_device_removed();
}

usbipdcpp::error_code Server::start(const asio::ip::tcp::endpoint &endpoint) {
    return impl_->start(endpoint);
}

void Server::stop() {
    impl_->stop();
}

bool Server::is_running() const noexcept {
    return impl_->is_running();
}

asio::ip::tcp::endpoint Server::endpoint() const {
    return impl_->endpoint();
}

} // namespace usbipdcpp::usbredir
