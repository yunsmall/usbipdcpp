#include "usbredir_client.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace usbredir_test {

namespace {

std::vector<std::uint8_t> copy_data(const std::uint8_t *data, int len) {
    if (!data || len <= 0) {
        return {};
    }
    return {data, data + len};
}

} // namespace

Client::Client() = default;

Client::~Client() {
    close();
}

bool Client::connect(const std::string &host, std::uint16_t port, std::string *error) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *result = nullptr;
    const auto port_text = std::to_string(port);
    const int gai = getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result);
    if (gai != 0) {
        if (error) {
            *error = gai_strerror(gai);
        }
        return false;
    }

    for (auto *it = result; it != nullptr; it = it->ai_next) {
        const int fd = ::socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (::connect(fd, it->ai_addr, it->ai_addrlen) == 0) {
            fd_ = fd;
            break;
        }
        ::close(fd);
    }
    freeaddrinfo(result);
    if (fd_ < 0) {
        if (error) {
            *error = std::strerror(errno);
        }
        return false;
    }

    // 事件线程用 poll 驱动解析器，socket 必须非阻塞
    const int flags = fcntl(fd_, F_GETFL);
    if (flags >= 0) {
        fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }

    parser_ = usbredirparser_create();
    if (!parser_) {
        if (error) {
            *error = "usbredirparser_create failed";
        }
        return false;
    }
    parser_->priv = this;
    parser_->log_func = log_cb;
    parser_->read_func = read_cb;
    parser_->write_func = write_cb;
    parser_->alloc_lock_func = alloc_lock_cb;
    parser_->lock_func = lock_cb;
    parser_->unlock_func = unlock_cb;
    parser_->free_lock_func = free_lock_cb;
    parser_->hello_func = hello_cb;
    parser_->device_connect_func = device_connect_cb;
    parser_->device_disconnect_func = device_disconnect_cb;
    parser_->interface_info_func = interface_info_cb;
    parser_->ep_info_func = ep_info_cb;
    parser_->configuration_status_func = configuration_status_cb;
    parser_->alt_setting_status_func = alt_setting_status_cb;
    parser_->interrupt_receiving_status_func = interrupt_receiving_status_cb;
    parser_->iso_stream_status_func = iso_stream_status_cb;
    parser_->control_packet_func = control_packet_cb;
    parser_->bulk_packet_func = bulk_packet_cb;
    parser_->iso_packet_func = iso_packet_cb;
    parser_->interrupt_packet_func = interrupt_packet_cb;

    std::uint32_t caps[USB_REDIR_CAPS_SIZE] = {0};
    usbredirparser_caps_set_cap(caps, usb_redir_cap_ep_info_max_packet_size);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_64bits_ids);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_connect_device_version);
    usbredirparser_init(parser_, "usbredir-test-client", caps, USB_REDIR_CAPS_SIZE, 0);

    running_.store(true, std::memory_order_release);
    event_thread_ = std::thread([this] { event_loop(); });
    return true;
}

void Client::close() {
    const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    if (was_running && fd_ >= 0) {
        ::shutdown(fd_, SHUT_RDWR);
    }
    if (event_thread_.joinable()) {
        event_thread_.join();
    }
    if (parser_) {
        usbredirparser_destroy(parser_);
        parser_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool Client::wait_device_info(int timeout_ms) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [this] { return (got_device_info_ && got_ep_info_) || disconnected_; }) &&
           got_device_info_ && got_ep_info_;
}

bool Client::wait_disconnected(int timeout_ms) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return disconnected_; });
}

std::optional<Response> Client::control(std::uint8_t endpoint, std::uint8_t request,
                                        std::uint8_t requesttype, std::uint16_t value,
                                        std::uint16_t index, std::uint16_t length,
                                        std::span<const std::uint8_t> out_data, int timeout_ms) {
    const auto id = next_id();
    usb_redir_control_packet_header header{};
    header.endpoint = endpoint;
    header.request = request;
    header.requesttype = requesttype;
    header.value = value;
    header.index = index;
    header.length = length;
    header.status = 0;
    std::vector<std::uint8_t> data(out_data.begin(), out_data.end());
    usbredirparser_send_control_packet(parser_, id, &header, data.empty() ? nullptr : data.data(),
                                       static_cast<int>(data.size()));
    return wait_response(id, timeout_ms);
}

std::optional<Response> Client::bulk_out(std::uint8_t endpoint,
                                         std::span<const std::uint8_t> data, int timeout_ms) {
    const auto id = next_id();
    usb_redir_bulk_packet_header header{};
    header.endpoint = endpoint;
    header.length = static_cast<std::uint16_t>(data.size() & 0xFFFF);
    header.length_high = static_cast<std::uint16_t>(data.size() >> 16);
    std::vector<std::uint8_t> payload(data.begin(), data.end());
    usbredirparser_send_bulk_packet(parser_, id, &header, payload.empty() ? nullptr : payload.data(),
                                    static_cast<int>(payload.size()));
    return wait_response(id, timeout_ms);
}

std::optional<Response> Client::bulk_in(std::uint8_t endpoint, std::uint16_t length,
                                        int timeout_ms) {
    const auto id = next_id();
    usb_redir_bulk_packet_header header{};
    header.endpoint = endpoint;
    header.length = length;
    header.length_high = 0;
    usbredirparser_send_bulk_packet(parser_, id, &header, nullptr, 0);
    return wait_response(id, timeout_ms);
}

std::optional<Response> Client::start_iso_stream(std::uint8_t endpoint,
                                                 std::uint8_t pkts_per_urb,
                                                 std::uint8_t no_urbs, int timeout_ms) {
    const auto id = next_id();
    usb_redir_start_iso_stream_header header{};
    header.endpoint = endpoint;
    header.pkts_per_urb = pkts_per_urb;
    header.no_urbs = no_urbs;
    usbredirparser_send_start_iso_stream(parser_, id, &header);
    return wait_response(id, timeout_ms);
}

std::optional<Response> Client::stop_iso_stream(std::uint8_t endpoint, int timeout_ms) {
    const auto id = next_id();
    usb_redir_stop_iso_stream_header header{};
    header.endpoint = endpoint;
    usbredirparser_send_stop_iso_stream(parser_, id, &header);
    return wait_response(id, timeout_ms);
}

void Client::send_iso_out(std::uint8_t endpoint, std::span<const std::uint8_t> data) {
    usb_redir_iso_packet_header header{};
    header.endpoint = endpoint;
    header.status = usb_redir_success;
    header.length = static_cast<std::uint16_t>(data.size() & 0xFFFF);
    usbredirparser_send_iso_packet(parser_, 0, &header,
                                   data.empty() ? nullptr
                                                : const_cast<std::uint8_t *>(data.data()),
                                   static_cast<int>(data.size()));
}

std::optional<Response> Client::pop_iso_packet(std::uint8_t endpoint, int timeout_ms) {
    std::unique_lock lock(mutex_);
    const auto ready = [this, endpoint] {
        if (disconnected_) {
            return true;
        }
        return std::any_of(iso_packets_.begin(), iso_packets_.end(),
                           [endpoint](const auto &entry) { return entry.first == endpoint; });
    };
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready)) {
        return std::nullopt;
    }
    for (auto it = iso_packets_.begin(); it != iso_packets_.end(); ++it) {
        if (it->first == endpoint) {
            auto packet = std::move(it->second);
            iso_packets_.erase(it);
            return packet;
        }
    }
    return std::nullopt;
}

std::optional<std::pair<std::uint8_t, std::uint8_t>> Client::pop_iso_status(int timeout_ms) {
    std::unique_lock lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                      [this] { return disconnected_ || !iso_status_events_.empty(); })) {
        return std::nullopt;
    }
    if (iso_status_events_.empty()) {
        return std::nullopt;
    }
    auto event = iso_status_events_.front();
    iso_status_events_.pop_front();
    return event;
}

std::optional<Response> Client::set_configuration(std::uint8_t configuration, int timeout_ms) {
    const auto id = next_id();
    usb_redir_set_configuration_header header{};
    header.configuration = configuration;
    usbredirparser_send_set_configuration(parser_, id, &header);
    return wait_response(id, timeout_ms);
}

std::optional<Response> Client::get_configuration(int timeout_ms) {
    const auto id = next_id();
    usbredirparser_send_get_configuration(parser_, id);
    return wait_response(id, timeout_ms);
}

std::optional<Response> Client::set_alt_setting(std::uint8_t interface, std::uint8_t alt,
                                                int timeout_ms) {
    const auto id = next_id();
    usb_redir_set_alt_setting_header header{};
    header.interface = interface;
    header.alt = alt;
    usbredirparser_send_set_alt_setting(parser_, id, &header);
    return wait_response(id, timeout_ms);
}

std::optional<Response> Client::get_alt_setting(std::uint8_t interface, int timeout_ms) {
    const auto id = next_id();
    usb_redir_get_alt_setting_header header{};
    header.interface = interface;
    usbredirparser_send_get_alt_setting(parser_, id, &header);
    return wait_response(id, timeout_ms);
}

bool Client::start_interrupt_receiving(std::uint8_t endpoint, int timeout_ms) {
    const auto id = next_id();
    usb_redir_start_interrupt_receiving_header header{};
    header.endpoint = endpoint;
    usbredirparser_send_start_interrupt_receiving(parser_, id, &header);
    const auto response = wait_response(id, timeout_ms);
    if (!response || response->status != usb_redir_success) {
        return false;
    }
    std::lock_guard lock(mutex_);
    streaming_endpoints_.insert(endpoint);
    return true;
}

bool Client::stop_interrupt_receiving(std::uint8_t endpoint, int timeout_ms) {
    const auto id = next_id();
    usb_redir_stop_interrupt_receiving_header header{};
    header.endpoint = endpoint;
    usbredirparser_send_stop_interrupt_receiving(parser_, id, &header);
    const auto response = wait_response(id, timeout_ms);
    {
        std::lock_guard lock(mutex_);
        streaming_endpoints_.erase(endpoint);
    }
    return response && response->status == usb_redir_success;
}

std::optional<std::vector<std::uint8_t>> Client::pop_interrupt(std::uint8_t endpoint,
                                                               int timeout_ms) {
    std::unique_lock lock(mutex_);
    const auto ready = [this, endpoint] {
        if (disconnected_) {
            return true;
        }
        for (const auto &entry: interrupts_) {
            if (entry.first == endpoint) {
                return true;
            }
        }
        return false;
    };
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready)) {
        return std::nullopt;
    }
    for (auto it = interrupts_.begin(); it != interrupts_.end(); ++it) {
        if (it->first == endpoint) {
            auto data = std::move(it->second);
            interrupts_.erase(it);
            return data;
        }
    }
    return std::nullopt;
}

void Client::cancel(std::uint64_t id) {
    usbredirparser_send_cancel_data_packet(parser_, id);
}

void Client::reset() {
    usbredirparser_send_reset(parser_);
}

// ========== 回调 ==========

void Client::log_cb(void *, int, const char *) {
}

int Client::read_cb(void *priv, std::uint8_t *data, int count) {
    auto *self = static_cast<Client *>(priv);
    const ssize_t n = ::recv(self->fd_, data, static_cast<std::size_t>(count), 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
    if (n == 0) {
        return -1;
    }
    return static_cast<int>(n);
}

int Client::write_cb(void *priv, std::uint8_t *data, int count) {
    auto *self = static_cast<Client *>(priv);
    const ssize_t n = ::send(self->fd_, data, static_cast<std::size_t>(count), MSG_NOSIGNAL);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
    return static_cast<int>(n);
}

void *Client::alloc_lock_cb() {
    return new std::mutex();
}

void Client::lock_cb(void *lock) {
    static_cast<std::mutex *>(lock)->lock();
}

void Client::unlock_cb(void *lock) {
    static_cast<std::mutex *>(lock)->unlock();
}

void Client::free_lock_cb(void *lock) {
    delete static_cast<std::mutex *>(lock);
}

void Client::hello_cb(void *, usb_redir_hello_header *) {
}

void Client::device_connect_cb(void *priv, usb_redir_device_connect_header *header) {
    auto *self = static_cast<Client *>(priv);
    {
        std::lock_guard lock(self->mutex_);
        self->device_info_.speed = header->speed;
        self->device_info_.device_class = header->device_class;
        self->device_info_.device_subclass = header->device_subclass;
        self->device_info_.device_protocol = header->device_protocol;
        self->device_info_.vendor_id = header->vendor_id;
        self->device_info_.product_id = header->product_id;
        self->device_info_.device_version_bcd = header->device_version_bcd;
        self->got_device_info_ = true;
    }
    self->cv_.notify_all();
}

void Client::interface_info_cb(void *, usb_redir_interface_info_header *) {
}

void Client::ep_info_cb(void *priv, usb_redir_ep_info_header *header) {
    auto *self = static_cast<Client *>(priv);
    {
        std::lock_guard lock(self->mutex_);
        for (std::size_t i = 0; i < self->endpoints_.size(); ++i) {
            self->endpoints_[i].type = header->type[i];
            self->endpoints_[i].interval = header->interval[i];
            self->endpoints_[i].interface = header->interface[i];
            self->endpoints_[i].max_packet_size = header->max_packet_size[i];
        }
        self->got_ep_info_ = true;
    }
    self->cv_.notify_all();
}

void Client::configuration_status_cb(void *priv, std::uint64_t id,
                                     usb_redir_configuration_status_header *header) {
    auto *self = static_cast<Client *>(priv);
    self->store_response(id, Response{header->status, {header->configuration}, 1});
}

void Client::alt_setting_status_cb(void *priv, std::uint64_t id,
                                   usb_redir_alt_setting_status_header *header) {
    auto *self = static_cast<Client *>(priv);
    self->store_response(id, Response{header->status, {header->interface, header->alt}, 2});
}

void Client::interrupt_receiving_status_cb(void *priv, std::uint64_t id,
                                           usb_redir_interrupt_receiving_status_header *header) {
    auto *self = static_cast<Client *>(priv);
    self->store_response(id, Response{header->status, {header->endpoint}, 1});
}

void Client::control_packet_cb(void *priv, std::uint64_t id,
                               usb_redir_control_packet_header *header, std::uint8_t *data,
                               int data_len) {
    auto *self = static_cast<Client *>(priv);
    auto payload = copy_data(data, data_len);
    self->store_response(id, Response{header->status, std::move(payload), header->length});
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
}

void Client::bulk_packet_cb(void *priv, std::uint64_t id, usb_redir_bulk_packet_header *header,
                            std::uint8_t *data, int data_len) {
    auto *self = static_cast<Client *>(priv);
    auto payload = copy_data(data, data_len);
    const std::uint32_t length =
            (static_cast<std::uint32_t>(header->length_high) << 16) | header->length;
    self->store_response(id, Response{header->status, std::move(payload), length});
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
}

void Client::iso_stream_status_cb(void *priv, std::uint64_t id,
                                  usb_redir_iso_stream_status_header *header) {
    auto *self = static_cast<Client *>(priv);
    {
        std::lock_guard lock(self->mutex_);
        self->iso_status_events_.emplace_back(header->endpoint, header->status);
        // id 0 是设备主动上报的异步错误，没有对应的请求，不必留应答
        if (id != 0) {
            self->responses_[id].push_back(Response{header->status, {header->endpoint}, 1});
        }
    }
    self->cv_.notify_all();
}

void Client::iso_packet_cb(void *priv, std::uint64_t id, usb_redir_iso_packet_header *header,
                           std::uint8_t *data, int data_len) {
    auto *self = static_cast<Client *>(priv);
    auto payload = copy_data(data, data_len);
    {
        std::lock_guard lock(self->mutex_);
        self->iso_packets_.emplace_back(
                header->endpoint, Response{header->status, std::move(payload), header->length});
    }
    self->cv_.notify_all();
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
}

void Client::interrupt_packet_cb(void *priv, std::uint64_t id,
                                 usb_redir_interrupt_packet_header *header, std::uint8_t *data,
                                 int data_len) {
    auto *self = static_cast<Client *>(priv);
    auto payload = copy_data(data, data_len);
    {
        std::lock_guard lock(self->mutex_);
        if (self->streaming_endpoints_.count(header->endpoint)) {
            self->interrupts_.emplace_back(header->endpoint, std::move(payload));
        }
        else {
            self->responses_[id].push_back(
                    Response{header->status, std::move(payload), header->length});
        }
    }
    self->cv_.notify_all();
    if (data) {
        usbredirparser_free_packet_data(self->parser_, data);
    }
}

void Client::device_disconnect_cb(void *priv) {
    auto *self = static_cast<Client *>(priv);
    {
        std::lock_guard lock(self->mutex_);
        self->disconnected_ = true;
    }
    self->cv_.notify_all();
}

// ========== 事件循环 ==========

void Client::event_loop() {
    while (running_.load(std::memory_order_acquire)) {
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, 10);
        if (rc < 0 && errno != EINTR) {
            break;
        }
        if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
            const int ret = usbredirparser_do_read(parser_);
            if (ret == usbredirparser_read_parse_error) {
                continue;
            }
            if (ret < 0) {
                break;
            }
        }
        if (usbredirparser_has_data_to_write(parser_) > 0 &&
            usbredirparser_do_write(parser_) < 0) {
            break;
        }
    }
    running_.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mutex_);
        disconnected_ = true;
    }
    cv_.notify_all();
}

std::uint64_t Client::next_id() {
    std::lock_guard lock(mutex_);
    return next_id_++;
}

void Client::store_response(std::uint64_t id, Response response) {
    {
        std::lock_guard lock(mutex_);
        responses_[id].push_back(std::move(response));
    }
    cv_.notify_all();
}

std::optional<Response> Client::wait_response(std::uint64_t id, int timeout_ms) {
    std::unique_lock lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this, id] {
            const auto it = responses_.find(id);
            return (it != responses_.end() && !it->second.empty()) || disconnected_;
        })) {
        return std::nullopt;
    }
    const auto it = responses_.find(id);
    if (it == responses_.end() || it->second.empty()) {
        return std::nullopt;
    }
    auto response = std::move(it->second.front());
    it->second.pop_front();
    if (it->second.empty()) {
        responses_.erase(it);
    }
    return response;
}

} // namespace usbredir_test
