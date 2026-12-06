#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <asio/ip/tcp.hpp>
#include <usbredirfilter.h>
#include <usbredirparser.h>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferSource.h"

namespace usbipdcpp::usbredir::detail {

/**
 * @brief 一条 usbredir TCP 连接上的协议会话（设备侧）
 *
 * run() 在调用线程上跑读循环，直到连接断开或 stop()；写由单独的线程从
 * parser 队列取数据发出。所有 usbredirparser_send_* 调用都可以来自设备
 * 线程（completion），parser 内部用自己的锁保护写队列。
 */
class Session final : public TransferResponder {
public:
    Session(asio::ip::tcp::socket socket, std::shared_ptr<UsbDevice> device);
    ~Session() override;

    /// 阻塞运行到连接结束；返回后不再提交完成
    void run();

    /// 线程安全地停止会话（关闭 socket、唤醒读写线程）
    void stop();

    /**
     * @brief 物理设备已拔出：向主机发送 device_disconnect，由写线程刷出后关闭会话
     *
     * 对端声明了 device_disconnect_ack 能力时，写线程会等 ack（带超时）；
     * QEMU 当前不声明该能力，发完即关。重复调用只发一次。
     */
    void request_device_disconnect();

    // ========== TransferResponder ==========
    void submit(TransferCompletion &&completion) override;
    void stop_transfer() override;

private:
    struct TransferContext;
    struct InterruptStream;

    // ========== usbredirparser 回调 ==========
    static void log_cb(void *priv, int level, const char *msg);
    static int read_cb(void *priv, std::uint8_t *data, int count);
    static int write_cb(void *priv, std::uint8_t *data, int count);
    static void *alloc_lock_cb(void);
    static void lock_cb(void *lock);
    static void unlock_cb(void *lock);
    static void free_lock_cb(void *lock);

    static void hello_cb(void *priv, usb_redir_hello_header *hello);
    static void device_connect_cb(void *priv, usb_redir_device_connect_header *header);
    static void device_disconnect_cb(void *priv);
    static void reset_cb(void *priv);
    static void interface_info_cb(void *priv, usb_redir_interface_info_header *header);
    static void ep_info_cb(void *priv, usb_redir_ep_info_header *header);
    static void set_configuration_cb(void *priv, std::uint64_t id,
                                     usb_redir_set_configuration_header *header);
    static void get_configuration_cb(void *priv, std::uint64_t id);
    static void set_alt_setting_cb(void *priv, std::uint64_t id,
                                   usb_redir_set_alt_setting_header *header);
    static void get_alt_setting_cb(void *priv, std::uint64_t id,
                                   usb_redir_get_alt_setting_header *header);
    static void start_interrupt_receiving_cb(void *priv, std::uint64_t id,
                                             usb_redir_start_interrupt_receiving_header *header);
    static void stop_interrupt_receiving_cb(void *priv, std::uint64_t id,
                                            usb_redir_stop_interrupt_receiving_header *header);
    static void cancel_data_packet_cb(void *priv, std::uint64_t id);
    static void filter_reject_cb(void *priv);
    static void filter_filter_cb(void *priv, usbredirfilter_rule *rules, int rules_count);
    static void device_disconnect_ack_cb(void *priv);
    static void control_packet_cb(void *priv, std::uint64_t id,
                                  usb_redir_control_packet_header *header, std::uint8_t *data,
                                  int data_len);
    static void bulk_packet_cb(void *priv, std::uint64_t id, usb_redir_bulk_packet_header *header,
                               std::uint8_t *data, int data_len);
    static void iso_packet_cb(void *priv, std::uint64_t id, usb_redir_iso_packet_header *header,
                              std::uint8_t *data, int data_len);
    static void interrupt_packet_cb(void *priv, std::uint64_t id,
                                    usb_redir_interrupt_packet_header *header, std::uint8_t *data,
                                    int data_len);
    static void buffered_bulk_packet_cb(void *priv, std::uint64_t id,
                                        usb_redir_buffered_bulk_packet_header *header,
                                        std::uint8_t *data, int data_len);

    // ========== 协议动作 ==========
    void reader_loop();
    void writer_loop();
    void wake_writer();
    void send_device_info();
    void send_interface_info();
    void send_ep_info();

    std::uint32_t alloc_transfer_id();
    bool register_context(const std::shared_ptr<TransferContext> &context);
    std::shared_ptr<TransferContext> take_context(std::uint32_t transfer_id);
    void submit_control(std::uint64_t redir_id, const usb_redir_control_packet_header &header,
                        const std::uint8_t *data, int data_len);
    void submit_bulk(std::uint64_t redir_id, const usb_redir_bulk_packet_header &header,
                     const std::uint8_t *data, int data_len);
    void submit_interrupt(std::uint64_t redir_id, const usb_redir_interrupt_packet_header &header,
                          const std::uint8_t *data, int data_len);
    bool submit_transfer(const std::shared_ptr<TransferContext> &context, TransferRequest &request,
                         TransferSource &source, const UsbEndpoint &endpoint);
    void submit_synthesized(const std::shared_ptr<TransferContext> &context, const SetupPacket &setup,
                            std::uint32_t length);
    void send_control_response(const TransferContext &context, std::uint8_t status,
                               std::uint32_t actual_length, data_type &payload);
    void send_bulk_response(const TransferContext &context, std::uint8_t status,
                            std::uint32_t actual_length, data_type &payload);
    void send_interrupt_response(const TransferContext &context, std::uint8_t status,
                                 std::uint32_t actual_length, data_type &payload);
    void send_configuration_response(const TransferContext &context, std::uint8_t status,
                                     std::uint8_t configuration);
    void send_alt_setting_response(const TransferContext &context, std::uint8_t status,
                                   std::uint8_t alt);
    void send_error_response(const TransferContext &context, std::uint8_t status);

    void start_interrupt_stream(std::uint64_t id, std::uint8_t endpoint);
    void stop_interrupt_stream(std::uint8_t endpoint, bool send_status, std::uint64_t id);
    void stop_all_streams();
    void stream_worker(const std::shared_ptr<InterruptStream> &stream);
    void stream_finished(const std::shared_ptr<InterruptStream> &stream);
    void cancel_stream_contexts(const std::shared_ptr<InterruptStream> &stream);
    void cancel_all_contexts();

    static std::uint8_t to_redir_status(std::uint32_t urb_status);

    asio::ip::tcp::socket socket_;
    /// asio socket 不是线程安全的：stop()（任意线程）与 run() 收尾的
    /// shutdown/close 必须串行
    std::mutex socket_mutex_;
    std::shared_ptr<UsbDevice> device_;
    usbredirparser *parser_ = nullptr;

    std::atomic<bool> running_{true};
    std::atomic<bool> connected_{false};
    std::atomic<bool> write_pending_{false};

    /// 保护 parser_ 的销毁与"发送 device_disconnect"的并发
    std::mutex parser_mutex_;
    std::atomic<bool> disconnect_requested_{false};
    std::atomic<bool> disconnect_ack_received_{false};
    std::mutex disconnect_mutex_;
    std::condition_variable disconnect_cv_;

    std::thread writer_thread_;
    std::mutex write_mutex_;
    std::condition_variable write_cv_;

    /// 设备 handler 假设 URB 按顺序到达；读线程与中断流 worker 都要串行提交
    std::mutex submit_mutex_;

    std::mutex context_mutex_;
    std::unordered_map<std::uint32_t, std::shared_ptr<TransferContext>> contexts_;
    /// redir id → 内部 transfer id（cancel_data_packet 按 redir id 找）
    std::unordered_map<std::uint64_t, std::uint32_t> redir_ids_;
    std::uint32_t next_transfer_id_ = 1;

    std::mutex streams_mutex_;
    std::unordered_map<std::uint8_t, std::shared_ptr<InterruptStream>> streams_;
};

} // namespace usbipdcpp::usbredir::detail
