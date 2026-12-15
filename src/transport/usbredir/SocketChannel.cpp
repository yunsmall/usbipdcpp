#include "SocketChannel.h"

#include <asio/buffer.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>

namespace usbipdcpp::usbredir::detail {

SocketChannel::SocketChannel(asio::ip::tcp::socket socket) : socket_(std::move(socket)) {
}

int SocketChannel::read(std::uint8_t *data, int count) {
    asio::error_code ec;
    const auto n = socket_.read_some(asio::buffer(data, static_cast<std::size_t>(count)), ec);
    if (ec || n == 0) {
        return -1;
    }
    return static_cast<int>(n);
}

int SocketChannel::write(std::uint8_t *data, int count) {
    asio::error_code ec;
    asio::write(socket_, asio::buffer(data, static_cast<std::size_t>(count)), ec);
    return ec ? -1 : count;
}

void SocketChannel::shutdown() {
    std::lock_guard lock(socket_mutex_);
    asio::error_code ec;
    // 唤醒阻塞在 read_some/write 上的线程；socket 本身由 run() 收尾关闭
    socket_.shutdown(asio::socket_base::shutdown_both, ec);
}

void SocketChannel::close() {
    std::lock_guard lock(socket_mutex_);
    asio::error_code ec;
    socket_.close(ec);
}

void SocketChannel::start_writer(std::function<void()> loop) {
    writer_thread_ = std::thread(std::move(loop));
}

void SocketChannel::join_writer() {
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }
}

void SocketChannel::wake_writer() {
    {
        std::lock_guard lock(write_mutex_);
        write_pending_.store(true, std::memory_order_release);
    }
    write_cv_.notify_one();
}

bool SocketChannel::wait_writer_request(const std::atomic<bool> &running) {
    std::unique_lock lock(write_mutex_);
    write_cv_.wait(lock, [&] {
        return !running.load(std::memory_order_acquire) || write_pending_.load(std::memory_order_acquire);
    });
    if (!running.load(std::memory_order_acquire)) {
        return false;
    }
    write_pending_.store(false, std::memory_order_release);
    return true;
}

} // namespace usbipdcpp::usbredir::detail
