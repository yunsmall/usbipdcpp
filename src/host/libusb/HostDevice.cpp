#include "usbipdcpp/host/libusb/HostDevice.h"

#include <format>
#include <memory>
#include <vector>

#include <spdlog/spdlog.h>

#include "usbipdcpp/host/libusb/LibusbDeviceHandler.h"
#include "usbipdcpp/host/libusb/tools.h"

namespace usbipdcpp::libusb {

namespace {

/**
 * @brief 把 libusb 配置描述符转换成 UsbInterface 列表
 *
 * 直接取 altsetting[0] 不需要检查 num_altsetting：libusb 的
 * parse_configuration 在 parse_interface 返回 0（接口没有可解析的
 * interface descriptor）时会把 bNumInterfaces 截断到 i 并退出
 * （libusb/descriptor.c），所以 [0, bNumInterfaces) 内每个接口都至少有
 * 一个 altsetting。
 */
std::vector<UsbInterface> build_usb_interfaces(const libusb_config_descriptor *config) {
    std::vector<UsbInterface> interfaces;
    for (auto intf_i = 0; intf_i < config->bNumInterfaces; intf_i++) {
        auto &intf = config->interface[intf_i];
        SPDLOG_DEBUG("第{}个interface有{}个altsetting", intf_i, intf.num_altsetting);

        std::vector<std::vector<UsbEndpoint>> endpoints;
        endpoints.reserve(intf.num_altsetting);
        for (auto alt_i = 0; alt_i < intf.num_altsetting; alt_i++) {
            auto &intf_desc = intf.altsetting[alt_i];
            std::vector<UsbEndpoint> alt_endpoints;
            alt_endpoints.reserve(intf_desc.bNumEndpoints);
            for (auto ep_i = 0; ep_i < intf_desc.bNumEndpoints; ep_i++) {
                alt_endpoints.emplace_back(intf_desc.endpoint[ep_i].bEndpointAddress,
                                           intf_desc.endpoint[ep_i].bmAttributes & 0x03,
                                           intf_desc.endpoint[ep_i].wMaxPacketSize, intf_desc.endpoint[ep_i].bInterval);
            }
            endpoints.push_back(std::move(alt_endpoints));
        }
        interfaces.emplace_back(UsbInterface{.interface_class = intf.altsetting[0].bInterfaceClass,
                                             .interface_subclass = intf.altsetting[0].bInterfaceSubClass,
                                             .interface_protocol = intf.altsetting[0].bInterfaceProtocol,
                                             .interface_number = intf.altsetting[0].bInterfaceNumber,
                                             .endpoints = std::move(endpoints)});
    }
    return interfaces;
}

std::shared_ptr<UsbDevice> build_device(const libusb_device_descriptor &desc,
                                        const libusb_config_descriptor &active_config,
                                        std::vector<UsbInterface> interfaces, std::string path,
                                        std::string busid, std::uint32_t bus_num, std::uint32_t dev_num,
                                        std::uint32_t speed) {
    return std::make_shared<UsbDevice>(UsbDevice{
            .path = std::move(path),
            .busid = std::move(busid),
            .bus_num = bus_num,
            .dev_num = dev_num,
            .speed = speed,
            .vendor_id = desc.idVendor,
            .product_id = desc.idProduct,
            .device_bcd = desc.bcdDevice,
            .device_class = desc.bDeviceClass,
            .device_subclass = desc.bDeviceSubClass,
            .device_protocol = desc.bDeviceProtocol,
            .configuration_value = active_config.bConfigurationValue,
            .num_configurations = desc.bNumConfigurations,
            .interfaces = std::move(interfaces),
            .ep0_in = UsbEndpoint::get_ep0_in(desc.bMaxPacketSize0),
            .ep0_out = UsbEndpoint::get_ep0_out(desc.bMaxPacketSize0),
    });
}

} // namespace

std::shared_ptr<UsbDevice> make_host_device(libusb_device *dev, const HostDeviceOptions &options,
                                            HostDeviceError &err) {
    err = HostDeviceError::None;
    if (dev == nullptr) {
        err = HostDeviceError::InvalidDevice;
        return nullptr;
    }

    // 从本函数起接管设备引用：所有失败路径由 guard 释放，成功交给 handler 后 release
    std::unique_ptr<libusb_device, decltype(&libusb_unref_device)> dev_guard(dev, &libusb_unref_device);

    libusb_device_descriptor device_descriptor{};
    int desc_err = libusb_get_device_descriptor(dev, &device_descriptor);
    if (desc_err) {
        SPDLOG_WARN("无法获取设备描述符：{}", libusb_strerror(desc_err));
        err = HostDeviceError::DescriptorFailed;
        return nullptr;
    }

    if (options.skip_hub && device_descriptor.bDeviceClass == LIBUSB_CLASS_HUB) {
        SPDLOG_DEBUG("跳过 hub 设备: busid={}", get_device_busid(dev));
        err = HostDeviceError::HubFiltered;
        return nullptr;
    }

    // 过滤器放在描述符之后、打开设备/claim 接口之前：此时只做过只读查询，
    // 跳过不留任何残留状态
    if (options.filter && options.filter(dev, device_descriptor)) {
        SPDLOG_DEBUG("设备被 device_bind_filter 跳过: busid={}", get_device_busid(dev));
        err = HostDeviceError::Filtered;
        return nullptr;
    }

    libusb_config_descriptor *active_config_desc = nullptr;
    int config_err = libusb_get_active_config_descriptor(dev, &active_config_desc);
    if (config_err) {
        SPDLOG_WARN("无法获取设备当前的配置描述符：{}", libusb_strerror(config_err));
        err = HostDeviceError::ConfigFailed;
        return nullptr;
    }
    // 后面构建接口列表、创建 handler 都可能抛异常（含 bad_alloc），
    // 用 guard 保证配置描述符在所有路径释放
    std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)> config_guard(
            active_config_desc, &libusb_free_config_descriptor);

    SPDLOG_DEBUG("该设备有{}个interface", active_config_desc->bNumInterfaces);
    auto interfaces = build_usb_interfaces(active_config_desc);
    auto bus_num = libusb_get_bus_number(dev);
    auto dev_addr = libusb_get_device_address(dev);
    // devnum 与参考项目 usbipd-libusb 一致填端口号
    // （usbip_host_driver.c: udev->devnum = libusb_get_port_number(dev)）。
    // 该字段仅用于 usbip list 展示，导入匹配走 busid，不影响功能；
    // 内核 usbipd 的 devnum 是设备地址（sysfs devnum 属性），两者
    // 语义不同但均不被客户端依赖
    auto dev_num = libusb_get_port_number(dev);
    auto speed = static_cast<std::uint32_t>(libusb_speed_to_usb_speed(libusb_get_device_speed(dev)));

    auto current_device = build_device(
            device_descriptor, *active_config_desc, std::move(interfaces),
            std::format("/sys/bus/{}/{}/{}", bus_num, dev_addr, dev_num), get_device_busid(dev), bus_num, dev_num,
            speed);

    // handler 持有设备引用所有权（析构时 unref）
    current_device->with_handler<LibusbDeviceHandler>(dev, options.handler_config);
    dev_guard.release();
    return current_device;
}

std::shared_ptr<UsbDevice> make_host_device_from_fd(intptr_t fd, const LibusbDeviceHandlerConfig &config,
                                                    HostDeviceError &err) {
    err = HostDeviceError::None;
    if (fd < 0) {
        err = HostDeviceError::InvalidDevice;
        return nullptr;
    }

    // 临时 wrap fd 获取设备信息，然后关闭；fd 的所有权仍在调用方
    libusb_device_handle *temp_handle = nullptr;
    int wrap_err = libusb_wrap_sys_device(nullptr, fd, &temp_handle);
    if (wrap_err) {
        SPDLOG_ERROR("libusb_wrap_sys_device 失败: {}", libusb_strerror(wrap_err));
        err = HostDeviceError::OpenFailed;
        return nullptr;
    }
    std::unique_ptr<libusb_device_handle, decltype(&libusb_close)> handle_guard(temp_handle, &libusb_close);

    libusb_device *device_for_info = libusb_get_device(temp_handle);
    if (!device_for_info) {
        SPDLOG_ERROR("libusb_get_device returns nullptr");
        err = HostDeviceError::InvalidDevice;
        return nullptr;
    }

    libusb_device_descriptor device_descriptor{};
    int desc_err = libusb_get_device_descriptor(device_for_info, &device_descriptor);
    if (desc_err) {
        SPDLOG_WARN("无法获取设备描述符：{}", libusb_strerror(desc_err));
        err = HostDeviceError::DescriptorFailed;
        return nullptr;
    }

    libusb_config_descriptor *active_config_desc = nullptr;
    int config_err = libusb_get_active_config_descriptor(device_for_info, &active_config_desc);
    if (config_err) {
        SPDLOG_WARN("无法获取设备当前的配置描述符：{}", libusb_strerror(config_err));
        err = HostDeviceError::ConfigFailed;
        return nullptr;
    }
    std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)> config_guard(
            active_config_desc, &libusb_free_config_descriptor);

    SPDLOG_DEBUG("该设备有{}个interface", active_config_desc->bNumInterfaces);
    auto interfaces = build_usb_interfaces(active_config_desc);
    auto bus_num = libusb_get_bus_number(device_for_info);
    auto dev_addr = libusb_get_device_address(device_for_info);
    // devnum 填端口号（同普通模式，见 make_host_device 的注释）
    auto dev_num = libusb_get_port_number(device_for_info);
    auto speed = static_cast<std::uint32_t>(libusb_speed_to_usb_speed(libusb_get_device_speed(device_for_info)));

    auto current_device = build_device(
            device_descriptor, *active_config_desc, std::move(interfaces),
            std::format("/sys/bus/{}/{}/{}", bus_num, dev_addr, dev_num), get_device_busid(device_for_info), bus_num,
            dev_num, speed);

    // Android 模式：传入 fd（每次连接时重新 wrap）
    current_device->with_handler<LibusbDeviceHandler>(fd, config);
    return current_device;
}

libusb_device *find_by_busid(const std::string &busid) {
    libusb_device **devs = nullptr;
    int dev_nums = libusb_get_device_list(nullptr, &devs);
    if (dev_nums < 0) {
        // 失败时 devs 未赋值，不能执行 free（free 未初始化指针是未定义行为）
        SPDLOG_ERROR("libusb_get_device_list 失败: {}", libusb_strerror(dev_nums));
        return nullptr;
    }
    for (auto dev_i = 0; dev_i < dev_nums; dev_i++) {
        if (get_device_busid(devs[dev_i]) == busid) {
            auto ret_dev = libusb_ref_device(devs[dev_i]);
            libusb_free_device_list(devs, 1);
            return ret_dev;
        }
    }
    libusb_free_device_list(devs, 1);
    return nullptr;
}

std::pair<std::string, std::string> get_device_names(libusb_device *device) {
    libusb_device_handle *handle = nullptr;
    libusb_device_descriptor desc{};
    int ret = libusb_get_device_descriptor(device, &desc);
    if (ret < 0) {
        return {"Unknown", "Unknown"};
    }

    char manufacturer[256] = {0};
    char product[256] = {0};

    if (libusb_open(device, &handle) == 0) {
        if (desc.iManufacturer) {
            libusb_get_string_descriptor_ascii(handle, desc.iManufacturer,
                                               reinterpret_cast<unsigned char *>(manufacturer), sizeof(manufacturer));
        }
        if (desc.iProduct) {
            libusb_get_string_descriptor_ascii(handle, desc.iProduct, reinterpret_cast<unsigned char *>(product),
                                               sizeof(product));
        }
        libusb_close(handle);
    }

    return {(manufacturer[0] ? manufacturer : "Unknown Manufacturer"), (product[0] ? product : "Unknown Product")};
}

} // namespace usbipdcpp::libusb
