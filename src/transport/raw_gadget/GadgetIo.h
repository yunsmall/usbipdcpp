#pragma once

#include <cstdint>
#include <vector>

struct usb_raw_eps_info;

namespace usbipdcpp {
struct UsbEndpoint;
}

namespace usbipdcpp::raw_gadget {

struct GadgetOptions;

namespace detail {

/// USB_RAW_IOCTL_EVENT_FETCH 的接收缓冲（控制事件携带 8 字节 setup 包）
struct EventBuffer {
    std::uint32_t type = 0;
    std::uint32_t length = 0;
    std::uint8_t data[256]{};
};

/**
 * @brief raw-gadget 文件描述符与阻塞 ioctl 的薄封装
 *
 * 负责 /dev/raw-gadget 的打开/关闭、初始化、事件获取和端点 ioctl；
 * 所有可能阻塞的 ioctl 都切换成 ptrace 异步取消窗口，让 stop() 能可靠
 * 打断阻塞中的 worker 线程。
 */
class GadgetIo {
public:
    GadgetIo() = default;
    ~GadgetIo();

    GadgetIo(const GadgetIo &) = delete;
    GadgetIo &operator=(const GadgetIo &) = delete;

    [[nodiscard]] int fd() const noexcept {
        return fd_;
    }

    /// 打开 /dev/raw-gadget；成功返回 fd，失败返回 -errno
    int open_device();

    /// INIT + RUN；成功返回 0，失败返回 -errno
    int init_device(const GadgetOptions &options, std::uint8_t kernel_speed);

    /// 查询端点能力；成功返回端点个数，失败返回 -errno
    int query_endpoints(usb_raw_eps_info &info);

    /// 获取一个事件；成功返回 0，失败返回 -errno
    int fetch_event(EventBuffer &buffer);

    /// EP0 控制传输；返回实际字节数或 -errno
    int ep0_io(bool write, std::uint8_t *data, std::uint32_t length);

    /// 数据端点传输；返回实际字节数或 -errno
    int ep_io(bool write, int handle, std::vector<std::uint8_t> &storage, std::uint32_t length,
              bool zero);

    /// EP0 STALL；成功返回 0，失败返回 -errno
    int ep0_stall();

    /// 启用端点；成功返回端点 handle，失败返回 -errno
    int enable_endpoint(const UsbEndpoint &endpoint);

    int disable_endpoint(int handle);
    int set_halt(int handle);
    int clear_halt(int handle);
    int configure();
    int vbus_draw(std::uint32_t milliamps);

    void close_device();

private:
    int fd_ = -1;
    /// EP0 ioctl 的复用缓冲（只有事件线程使用）
    std::vector<std::uint8_t> ep0_storage_;
};

/**
 * @brief ioctl 缓冲里的数据区（usb_raw_ep_io 首部之后）
 * @param storage 已按 sizeof(usb_raw_ep_io) + 长度分配好的缓冲
 * @return 数据区指针
 */
std::uint8_t *io_data(std::vector<std::uint8_t> &storage);

} // namespace detail
} // namespace usbipdcpp::raw_gadget
