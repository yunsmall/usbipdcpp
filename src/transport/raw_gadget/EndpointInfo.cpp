#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include "Internal.h"

namespace usbipdcpp::raw_gadget {

using detail::errno_code;
using detail::fill_name;
using detail::raw_gadget_device_path;
using detail::to_kernel_speed;

bool EndpointInfo::supports(EndpointAttributes type, bool in, std::uint16_t max_packet) const {
    if (in ? !caps.in : !caps.out) {
        return false;
    }
    switch (type) {
        case EndpointAttributes::Control:
            if (!caps.control) {
                return false;
            }
            break;
        case EndpointAttributes::Isochronous:
            if (!caps.isochronous) {
                return false;
            }
            break;
        case EndpointAttributes::Bulk:
            if (!caps.bulk) {
                return false;
            }
            break;
        case EndpointAttributes::Interrupt:
            if (!caps.interrupt) {
                return false;
            }
            break;
    }
    return max_packet <= max_packet_limit;
}

std::vector<EndpointInfo> endpoint_infos_from_raw(const usb_raw_eps_info &info, int count) {
    std::vector<EndpointInfo> result;
    const int n = std::min(count, static_cast<int>(USB_RAW_EPS_NUM_MAX));
    result.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const auto &raw = info.eps[i];
        // EP0 由控制通道固定使用，不参与端点分配
        if (raw.addr == 0 && raw.caps.type_control) {
            continue;
        }
        EndpointInfo endpoint;
        // 内核的 name 是定长字段，不保证结尾 0
        const auto *name = reinterpret_cast<const char *>(raw.name);
        endpoint.name.assign(name, ::strnlen(name, USB_RAW_EP_NAME_MAX));
        endpoint.address_is_assignable = (raw.addr == USB_RAW_EP_ADDR_ANY);
        endpoint.number = endpoint.address_is_assignable ? 0 : static_cast<std::uint8_t>(raw.addr & 0x7F);
        endpoint.caps.control = raw.caps.type_control != 0;
        endpoint.caps.isochronous = raw.caps.type_iso != 0;
        endpoint.caps.bulk = raw.caps.type_bulk != 0;
        endpoint.caps.interrupt = raw.caps.type_int != 0;
        endpoint.caps.in = raw.caps.dir_in != 0;
        endpoint.caps.out = raw.caps.dir_out != 0;
        endpoint.max_packet_limit = raw.limits.maxpacket_limit;
        endpoint.max_streams = raw.limits.max_streams;
        result.push_back(std::move(endpoint));
    }
    return result;
}

std::vector<EndpointInfo> query_endpoints(const UdcOptions &options, UsbSpeed speed, error_code &ec) {
    ec.clear();

    const int fd = ::open(raw_gadget_device_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ec = errno_code();
        SPDLOG_ERROR("打开 {} 失败：{}", raw_gadget_device_path, std::strerror(errno));
        return {};
    }
    // 所有返回路径统一关闭：关闭 fd 会让内核解绑这次临时注册的 gadget
    struct FdCloser {
        int fd;
        ~FdCloser() {
            ::close(fd);
        }
    } closer{fd};

    usb_raw_init init{};
    if (!fill_name(init.driver_name, options.driver_name) || !fill_name(init.device_name, options.udc_name)) {
        ec = make_error_code(ErrorType::INVALID_ARG);
        SPDLOG_ERROR("UDC 名字过长：driver={} device={}", options.driver_name, options.udc_name);
        return {};
    }
    const auto kernel_speed = to_kernel_speed(speed);
    if (!kernel_speed) {
        ec = make_error_code(ErrorType::INVALID_ARG);
        SPDLOG_ERROR("raw-gadget 不支持速度 {}", static_cast<int>(speed));
        return {};
    }
    init.speed = *kernel_speed;
    if (::ioctl(fd, USB_RAW_IOCTL_INIT, &init) < 0) {
        ec = errno_code();
        SPDLOG_ERROR("USB_RAW_IOCTL_INIT 失败：{}", std::strerror(errno));
        return {};
    }
    if (::ioctl(fd, USB_RAW_IOCTL_RUN, 0) < 0) {
        ec = errno_code();
        SPDLOG_ERROR("USB_RAW_IOCTL_RUN 失败（UDC {} 不存在或被占用）：{}", options.udc_name,
                     std::strerror(errno));
        return {};
    }

    usb_raw_eps_info info{};
    const int count = ::ioctl(fd, USB_RAW_IOCTL_EPS_INFO, &info);
    if (count < 0) {
        ec = errno_code();
        SPDLOG_ERROR("USB_RAW_IOCTL_EPS_INFO 失败：{}", std::strerror(errno));
        return {};
    }
    return endpoint_infos_from_raw(info, count);
}

EndpointPool::EndpointPool(std::vector<EndpointInfo> endpoints) {
    entries_.reserve(endpoints.size());
    for (auto &endpoint: endpoints) {
        // 固定编号端点的编号先全部占住：可任意编号的端点不能抢走别人
        // 固有的编号（否则后分配固定端点时会误判为不可用）
        if (!endpoint.address_is_assignable) {
            used_numbers_ |= static_cast<std::uint16_t>(1u << endpoint.number);
        }
        entries_.push_back({std::move(endpoint), false});
    }
}

std::optional<std::uint8_t> EndpointPool::allocate(EndpointAttributes type, bool in,
                                                   std::uint16_t max_packet) {
    const auto direction_bit = static_cast<std::uint8_t>(in ? 0x80 : 0x00);
    // 固定编号优先：UDC 已经规定了这个端点是什么，按原编号使用
    int assignable = -1;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        auto &entry = entries_[i];
        if (entry.used || !entry.info.supports(type, in, max_packet)) {
            continue;
        }
        if (!entry.info.address_is_assignable) {
            entry.used = true;
            return static_cast<std::uint8_t>(direction_bit | entry.info.number);
        }
        if (assignable < 0) {
            assignable = static_cast<int>(i);
        }
    }
    if (assignable < 0) {
        return std::nullopt;
    }
    // 可任意编号的端点：挑一个没被其他端点用掉的号（1..15，EP0 固定 0）
    for (std::uint8_t number = 1; number < 16; ++number) {
        const auto bit = static_cast<std::uint16_t>(1u << number);
        if ((used_numbers_ & bit) != 0) {
            continue;
        }
        entries_[static_cast<std::size_t>(assignable)].used = true;
        used_numbers_ |= bit;
        return static_cast<std::uint8_t>(direction_bit | number);
    }
    return std::nullopt;
}

} // namespace usbipdcpp::raw_gadget
