#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#include <asio/ip/tcp.hpp>

namespace usbipdcpp::usbredir::detail {

/**
 * @brief usbredir 会话的 TCP 通道
 *
 * 负责 socket 的串行 shutdown/close、同步读写以及写线程的唤醒队列。
 * asio socket 不是线程安全的：stop()（任意线程）与 run() 收尾的
 * shutdown/close 都在本类内通过同一把锁串行。
 */
class SocketChannel {
public:
    explicit SocketChannel(asio::ip::tcp::socket socket);

    /**
     * @brief 从 socket 读入若干字节（usbredirparser read 回调）
     * @param data 输出缓冲
     * @param count 最大字节数
     * @return 读到的字节数；失败或对端关闭返回 -1
     */
    int read(std::uint8_t *data, int count);

    /**
     * @brief 向 socket 写出全部字节（usbredirparser write 回调）
     * @param data 数据
     * @param count 字节数
     * @return 成功返回 count，失败返回 -1
     */
    int write(std::uint8_t *data, int count);

    /**
     * @brief 关闭双向读写，用于唤醒阻塞的读写线程
     */
    void shutdown();

    /**
     * @brief 关闭 socket（调用方需保证写线程已退出）
     */
    void close();

    /**
     * @brief 启动写线程
     * @param loop 写线程入口
     */
    void start_writer(std::function<void()> loop);

    /**
     * @brief 等待写线程退出
     */
    void join_writer();

    /**
     * @brief 唤醒写线程检查待写数据
     */
    void wake_writer();

    /**
     * @brief 写线程等待被唤醒或会话停止
     *
     * 返回前已清除 write_pending 标记；调用方随后可安全执行 do_write。
     * @param running 会话运行标志；为 false 时返回 false
     * @return true 表示有写请求需要处理
     */
    bool wait_writer_request(const std::atomic<bool> &running);

private:
    asio::ip::tcp::socket socket_;
    std::mutex socket_mutex_;

    std::thread writer_thread_;
    /// 置位必须在 write_mutex_ 内，避免写线程检查谓词后丢失唤醒
    std::mutex write_mutex_;
    std::condition_variable write_cv_;
    std::atomic<bool> write_pending_{false};
};

} // namespace usbipdcpp::usbredir::detail
