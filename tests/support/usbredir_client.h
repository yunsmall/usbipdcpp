#pragma once

// 测试用的 usbredir 主机侧客户端（guest 角色）。
// 用系统 usbredirparser 实现最小可用的对端：握手、控制/批量/中断包、
// 配置/alt setting、中断 IN 流。仅测试使用，不安装、不导出。

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <usbredirparser.h>

namespace usbredir_test {

/// 协议通告的设备信息（device_connect）
struct DeviceInfo {
    std::uint8_t speed = 0;
    std::uint8_t device_class = 0;
    std::uint8_t device_subclass = 0;
    std::uint8_t device_protocol = 0;
    std::uint16_t vendor_id = 0;
    std::uint16_t product_id = 0;
    std::uint16_t device_version_bcd = 0;
};

/// 协议通告的端点信息（ep_info 的一个槽位）
struct EndpointInfo {
    std::uint8_t type = 0;
    std::uint8_t interval = 0;
    std::uint8_t interface = 0;
    std::uint16_t max_packet_size = 0;
};

/// 一个请求-应答包的结果
struct Response {
    std::uint8_t status = 0;
    std::vector<std::uint8_t> data;
    std::uint32_t length = 0;
};

/// usbredir 主机侧测试客户端
class Client {
public:
    Client();
    ~Client();

    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    /// 连接服务器并启动事件线程
    bool connect(const std::string &host, std::uint16_t port, std::string *error);

    /// 关闭连接（析构也会调用）
    void close();

    /// 等设备信息（device_connect 与 ep_info 都到齐）
    bool wait_device_info(int timeout_ms = 5000);

    /// 等主机侧收到 device_disconnect（设备被物理移除）
    bool wait_disconnected(int timeout_ms = 3000);

    [[nodiscard]] const DeviceInfo &device_info() const {
        return device_info_;
    }

    [[nodiscard]] const std::array<EndpointInfo, 32> &endpoints() const {
        return endpoints_;
    }

    /// 控制传输；OUT 时 out_data 是数据阶段，IN 时长度用 length
    std::optional<Response> control(std::uint8_t endpoint, std::uint8_t request,
                                    std::uint8_t requesttype, std::uint16_t value,
                                    std::uint16_t index, std::uint16_t length,
                                    std::span<const std::uint8_t> out_data = {},
                                    int timeout_ms = 3000);

    std::optional<Response> bulk_out(std::uint8_t endpoint, std::span<const std::uint8_t> data,
                                     int timeout_ms = 3000);
    std::optional<Response> bulk_in(std::uint8_t endpoint, std::uint16_t length,
                                    int timeout_ms = 3000);

    /// 启动等时流；返回设备回的 iso_stream_status（失败时 status 非 success）
    std::optional<Response> start_iso_stream(std::uint8_t endpoint,
                                             std::uint8_t pkts_per_urb,
                                             std::uint8_t no_urbs,
                                             int timeout_ms = 3000);
    // 停止要等 worker 退出；2 核 CI runner 上可能超过 3s，给足余量
    std::optional<Response> stop_iso_stream(std::uint8_t endpoint, int timeout_ms = 10000);
    /// 发一个 OUT 等时包（等时流模型下主机不期待逐包应答）
    void send_iso_out(std::uint8_t endpoint, std::span<const std::uint8_t> data);
    /// 从流队列取一个设备推上来的 IN 等时包
    std::optional<Response> pop_iso_packet(std::uint8_t endpoint, int timeout_ms = 3000);
    /// 取一条流状态事件（设备主动上报的端点级错误）
    std::optional<std::pair<std::uint8_t, std::uint8_t>> pop_iso_status(int timeout_ms = 3000);

    std::optional<Response> set_configuration(std::uint8_t configuration, int timeout_ms = 3000);
    std::optional<Response> get_configuration(int timeout_ms = 3000);
    std::optional<Response> set_alt_setting(std::uint8_t interface, std::uint8_t alt,
                                            int timeout_ms = 3000);
    std::optional<Response> get_alt_setting(std::uint8_t interface, int timeout_ms = 3000);

    /// 开始中断 IN 流；之后的 interrupt_packet 进入按端点的队列
    bool start_interrupt_receiving(std::uint8_t endpoint, int timeout_ms = 3000);
    bool stop_interrupt_receiving(std::uint8_t endpoint, int timeout_ms = 3000);

    /// 从流队列取一个中断包（没有则等 timeout_ms）
    std::optional<std::vector<std::uint8_t>> pop_interrupt(std::uint8_t endpoint, int timeout_ms);

    /// 取消一个在途请求（按发送时用的 id）
    void cancel(std::uint64_t id);

    /// 发送总线复位（设备应停止所有流并回到未配置状态）
    void reset();

private:
    static void log_cb(void *priv, int level, const char *msg);
    static int read_cb(void *priv, std::uint8_t *data, int count);
    static int write_cb(void *priv, std::uint8_t *data, int count);
    static void *alloc_lock_cb();
    static void lock_cb(void *lock);
    static void unlock_cb(void *lock);
    static void free_lock_cb(void *lock);
    static void hello_cb(void *priv, usb_redir_hello_header *hello);
    static void device_connect_cb(void *priv, usb_redir_device_connect_header *header);
    static void interface_info_cb(void *priv, usb_redir_interface_info_header *header);
    static void ep_info_cb(void *priv, usb_redir_ep_info_header *header);
    static void configuration_status_cb(void *priv, std::uint64_t id,
                                        usb_redir_configuration_status_header *header);
    static void alt_setting_status_cb(void *priv, std::uint64_t id,
                                      usb_redir_alt_setting_status_header *header);
    static void interrupt_receiving_status_cb(void *priv, std::uint64_t id,
                                              usb_redir_interrupt_receiving_status_header *header);
    static void iso_stream_status_cb(void *priv, std::uint64_t id,
                                     usb_redir_iso_stream_status_header *header);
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
    static void device_disconnect_cb(void *priv);

    void event_loop();
    std::uint64_t next_id();
    void store_response(std::uint64_t id, Response response);
    std::optional<Response> wait_response(std::uint64_t id, int timeout_ms);

    int fd_ = -1;
    usbredirparser *parser_ = nullptr;
    std::atomic<bool> running_{false};
    std::thread event_thread_;

    std::mutex mutex_;
    std::condition_variable cv_;
    /// 一个 id 可能有多个回复（等时 URB 拆包共用 id），按到达顺序排队
    std::map<std::uint64_t, std::deque<Response>> responses_;
    std::deque<std::pair<std::uint8_t, std::vector<std::uint8_t>>> interrupts_;
    std::deque<std::pair<std::uint8_t, Response>> iso_packets_;
    std::deque<std::pair<std::uint8_t, std::uint8_t>> iso_status_events_;
    std::set<std::uint8_t> streaming_endpoints_;
    DeviceInfo device_info_;
    std::array<EndpointInfo, 32> endpoints_{};
    bool got_device_info_ = false;
    bool got_ep_info_ = false;
    bool disconnected_ = false;
    std::uint64_t next_id_ = 1;
};

} // namespace usbredir_test
