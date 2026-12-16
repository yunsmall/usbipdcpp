#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <endian.h>

#include <spdlog/spdlog.h>

// 内核 ch9 宏会破坏 SetupPacket 同名静态常量，必须先包含设备控制头
#include "../device_core/DeviceControl.h"
#include "Internal.h"
#include "GadgetIo.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"

namespace usbipdcpp::raw_gadget::detail {

namespace {

using detail::errno_code;
using detail::fill_name;
using detail::raw_gadget_device_path;

void disable_cancellation() {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
}

/**
 * @brief 在阻塞 ioctl 前后切换到"可被异步取消"的状态
 *
 * raw-gadget 的 ioctl 内部 wait_for_completion_interruptible，但 glibc 的
 * ioctl 包装不是取消点，默认的延迟取消只会留下挂起标志、阻塞的 ioctl 不会
 * 返回（信号处理带 SA_RESTART，等待会被重启）。异步取消类型下信号一到达
 * 就立即 forced unwind，这是停掉永久阻塞在 EP_READ/EP_WRITE/EVENT_FETCH
 * 上的线程的唯一手段（raw-gadget 没有 dequeue 接口，EP_DISABLE 又要求
 * 没有在途请求）。
 *
 * 只在 ioctl 调用这一小段启用：调用点不持有任何锁，forced unwind 穿过
 * 线程栈时只是销毁局部对象。
 */
void begin_interruptible_ioctl() {
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, nullptr);
    pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, nullptr);
    // 取消请求可能在取消被禁用期间已经送达（挂起标志已置位）
    pthread_testcancel();
}

void end_interruptible_ioctl() {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
    pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, nullptr);
}

/// ioctl 缓冲首部的 usb_raw_ep_io（柔性数组成员 data[] 紧跟其后）
usb_raw_ep_io *io_header(std::vector<std::uint8_t> &storage) {
    return reinterpret_cast<usb_raw_ep_io *>(storage.data());
}

} // namespace

std::uint8_t *io_data(std::vector<std::uint8_t> &storage) {
    return io_header(storage)->data;
}

GadgetIo::~GadgetIo() {
    close_device();
}

int GadgetIo::open_device() {
    fd_ = ::open(raw_gadget_device_path, O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
        return -errno;
    }
    return fd_;
}

int GadgetIo::init_device(const GadgetOptions &options, std::uint8_t kernel_speed) {
    usb_raw_init init{};
    if (!fill_name(init.driver_name, options.udc.driver_name) ||
        !fill_name(init.device_name, options.udc.udc_name)) {
        // 名字长度本地校验失败与 ioctl 返回的 EINVAL 必须区分：后者可能是
        // UDC 不存在、被占用或其他内核拒绝，不能笼统报成“名字过长”
        return -ENAMETOOLONG;
    }
    init.speed = kernel_speed;
    if (::ioctl(fd_, USB_RAW_IOCTL_INIT, &init) < 0) {
        return -errno;
    }
    if (::ioctl(fd_, USB_RAW_IOCTL_RUN, 0) < 0) {
        return -errno;
    }
    return 0;
}

int GadgetIo::query_endpoints(usb_raw_eps_info &info) {
    const int count = ::ioctl(fd_, USB_RAW_IOCTL_EPS_INFO, &info);
    if (count < 0) {
        return -errno;
    }
    return count;
}

int GadgetIo::fetch_event(EventBuffer &buffer) {
    buffer.length = sizeof(buffer.data);
    begin_interruptible_ioctl();
    const int ret = ::ioctl(fd_, USB_RAW_IOCTL_EVENT_FETCH, &buffer);
    const int ioctl_error = errno;
    end_interruptible_ioctl();
    errno = ioctl_error;
    if (ret < 0) {
        return -ioctl_error;
    }
    // 内核按 min(length, 事件长度) 复制；buffer.length 已由 ioctl 写回
    return 0;
}

int GadgetIo::ep0_io(bool write, std::uint8_t *data, std::uint32_t length) {
    ep0_storage_.resize(sizeof(usb_raw_ep_io) + length);
    auto *io = io_header(ep0_storage_);
    io->ep = 0;
    io->flags = 0;
    io->length = length;
    if (write && length != 0) {
        std::memcpy(io->data, data, length);
    }

    begin_interruptible_ioctl();
    const int ret = ::ioctl(fd_, write ? USB_RAW_IOCTL_EP0_WRITE : USB_RAW_IOCTL_EP0_READ, io);
    const int ioctl_error = errno;
    end_interruptible_ioctl();
    errno = ioctl_error;
    if (ret < 0) {
        return -ioctl_error;
    }
    if (!write && ret > 0) {
        std::memcpy(data, io->data, std::min<std::size_t>(static_cast<std::size_t>(ret), length));
    }
    return ret;
}

int GadgetIo::ep_io(bool write, int handle, std::vector<std::uint8_t> &storage, std::uint32_t length,
                    bool zero) {
    auto *io = io_header(storage);
    io->ep = static_cast<std::uint16_t>(handle);
    io->flags = zero ? USB_RAW_IO_FLAGS_ZERO : 0;
    io->length = length;

    begin_interruptible_ioctl();
    const int ret = ::ioctl(fd_, write ? USB_RAW_IOCTL_EP_WRITE : USB_RAW_IOCTL_EP_READ, io);
    const int ioctl_error = errno;
    end_interruptible_ioctl();
    errno = ioctl_error;
    if (ret < 0) {
        return -ioctl_error;
    }
    return ret;
}

int GadgetIo::ep0_stall() {
    if (fd_ < 0) {
        return -EBADF;
    }
    if (::ioctl(fd_, USB_RAW_IOCTL_EP0_STALL, 0) < 0) {
        // 已经提交过请求或没有待处理请求时内核回 EBUSY，不视为致命
        const int error = errno;
        SPDLOG_DEBUG("EP0 STALL 失败：{}", std::strerror(error));
        return -error;
    }
    return 0;
}

int GadgetIo::enable_endpoint(const UsbEndpoint &endpoint) {
    usb_endpoint_descriptor desc{};
    desc.bLength = USB_DT_ENDPOINT_SIZE;
    desc.bDescriptorType = USB_DT_ENDPOINT;
    desc.bEndpointAddress = endpoint.address;
    desc.bmAttributes = endpoint.attributes;
    desc.wMaxPacketSize = htole16(endpoint.max_packet_size);
    desc.bInterval = endpoint.interval;

    const int handle = ::ioctl(fd_, USB_RAW_IOCTL_EP_ENABLE, &desc);
    if (handle < 0) {
        return -errno;
    }
    return handle;
}

int GadgetIo::disable_endpoint(int handle) {
    if (::ioctl(fd_, USB_RAW_IOCTL_EP_DISABLE, handle) < 0) {
        return -errno;
    }
    return 0;
}

int GadgetIo::set_halt(int handle) {
    if (::ioctl(fd_, USB_RAW_IOCTL_EP_SET_HALT, handle) < 0) {
        return -errno;
    }
    return 0;
}

int GadgetIo::clear_halt(int handle) {
    if (::ioctl(fd_, USB_RAW_IOCTL_EP_CLEAR_HALT, handle) < 0) {
        return -errno;
    }
    return 0;
}

int GadgetIo::configure() {
    if (::ioctl(fd_, USB_RAW_IOCTL_CONFIGURE, 0) < 0) {
        return -errno;
    }
    return 0;
}

int GadgetIo::vbus_draw(std::uint32_t milliamps) {
    if (::ioctl(fd_, USB_RAW_IOCTL_VBUS_DRAW, milliamps) < 0) {
        return -errno;
    }
    return 0;
}

void GadgetIo::close_device() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

} // namespace usbipdcpp::raw_gadget::detail
