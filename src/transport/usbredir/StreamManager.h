#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <usbredirparser.h>

#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "TransferTable.h"

namespace usbipdcpp {
struct TransferCompletion;
struct TransferRequest;
struct UsbEndpoint;
}

namespace usbipdcpp::usbredir::detail {

class Session;

struct InterruptStream {
    std::uint8_t endpoint = 0;
    std::uint64_t next_redir_id = 0;
    std::atomic<bool> stop{false};
    std::thread worker;
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t outstanding = 0;
};

/**
 * @brief 等时流：主机用 start_iso_stream 一次启动，之后双方按端点节奏连续收发
 *
 * IN 方向库主动提交 URB（pkts_per_urb 个包）并逐包上报；OUT 方向把主机
 * 发来的包攒够一个 URB 再提交。URB 数量上限按主机给的 no_urbs 控制，
 * 否则慢速对端会让写队列无限增长。
 */
struct IsoStream {
    std::uint8_t endpoint = 0;
    std::uint8_t pkts_per_urb = 0;
    std::uint8_t no_urbs = 0;
    std::uint32_t max_packet_size = 0;
    std::uint32_t interval = 0;
    bool is_in = false;

    std::atomic<bool> stop{false};
    std::thread worker;
    std::mutex mutex;
    std::condition_variable cv;
    /// 已提交、尚未完成的 URB 数
    std::size_t outstanding = 0;
    /// IN 包 id：主机按包递增，QEMU 不依赖具体值
    std::uint64_t next_redir_id = 0;

    /// OUT 组包缓冲（受 mutex 保护）
    std::vector<std::uint8_t> out_data;
    std::vector<IsoPacketDescriptor> out_descriptors;
    std::size_t out_packet_count = 0;
    /// 队列满时连续丢弃的包数，对齐参考实现 usbredirhost 的降载策略
    std::size_t drop_packets = 0;

    /// 写队列高/低水位（字节）：超过高水位丢包，回落到低水位恢复
    std::uint64_t drop_high = 0;
    std::uint64_t drop_low = 0;
    bool dropping = false;
};

/**
 * @brief usbredir 中断/等时流的生命周期与 worker 管理
 *
 * 流表的锁、worker 线程和取消扫描都在这里；真正的 URB 提交和应答编解码
 * 仍通过 Session 协调。
 */
class StreamManager {
public:
    StreamManager(Session &session, TransferTable &transfers);
    ~StreamManager();

    StreamManager(const StreamManager &) = delete;
    StreamManager &operator=(const StreamManager &) = delete;

    void start_interrupt_stream(std::uint64_t id, std::uint8_t endpoint);
    void stop_interrupt_stream(std::uint8_t endpoint, bool send_status, std::uint64_t id);
    void stop_all_streams();

    void start_iso_stream(std::uint64_t id, const usb_redir_start_iso_stream_header &header);
    void stop_iso_stream(std::uint8_t endpoint, bool send_status, std::uint64_t id);
    void stop_all_iso_streams();
    void send_iso_stream_status(std::uint64_t id, std::uint8_t endpoint, std::uint8_t status);

    void submit_iso(std::uint64_t redir_id, const usb_redir_iso_packet_header &header,
                    const std::uint8_t *data, int data_len);
    void handle_iso_stream_completion(const TransferContext &context, TransferCompletion &completion);

    void stream_finished(const std::shared_ptr<InterruptStream> &stream);
    void iso_urb_finished(const std::shared_ptr<IsoStream> &stream);
    void finish_context_stream(const std::shared_ptr<TransferContext> &context);

    std::shared_ptr<IsoStream> find_iso_stream(std::uint8_t endpoint);
    void cancel_stream_contexts(const std::shared_ptr<InterruptStream> &stream);
    void cancel_iso_stream_contexts(const std::shared_ptr<IsoStream> &stream);

private:
    void stream_worker(const std::shared_ptr<InterruptStream> &stream);
    void iso_stream_worker(const std::shared_ptr<IsoStream> &stream);
    void send_iso_in_packet(const std::shared_ptr<IsoStream> &stream, std::uint8_t status,
                            const std::uint8_t *data, std::size_t length);

    Session &session_;
    TransferTable &transfers_;
    std::mutex streams_mutex_;
    EndpointArray<std::shared_ptr<InterruptStream>> streams_;
    /// 等时流按端点登记；与中断流共用 streams_mutex_
    EndpointArray<std::shared_ptr<IsoStream>> iso_streams_;
};

} // namespace usbipdcpp::usbredir::detail
