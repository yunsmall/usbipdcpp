#include "usbipdcpp/transport/usbip/DeviceWire.h"

#include <algorithm>
#include <cstring>

using namespace usbipdcpp;
using namespace usbipdcpp::usbip;

array_data_type<usb_device_header_wire_size> usbipdcpp::usbip::device_header_to_wire(const UsbDevice &device) {
    array_data_type<256> path_buffer = {0};
    auto path_str = device.path.string();
    std::memcpy(path_buffer.data(), path_str.c_str(), std::min(path_str.size(), std::size(path_buffer) - 1));

    array_data_type<32> busid_buffer = {0};
    std::memcpy(busid_buffer.data(), device.busid.c_str(), std::min(device.busid.size(), std::size(busid_buffer) - 1));

    return to_network_array(path_buffer, busid_buffer, device.bus_num, device.dev_num, device.speed,
                            device.vendor_id, device.product_id, static_cast<std::uint16_t>(device.device_bcd),
                            device.device_class, device.device_subclass, device.device_protocol,
                            device.configuration_value, device.num_configurations,
                            static_cast<std::uint8_t>(device.interfaces.size()));
}

data_type usbipdcpp::usbip::device_to_wire_with_interfaces(const UsbDevice &device) {
    auto result = to_network_data(device_header_to_wire(device));
    for (const auto &interface: device.interfaces) {
        auto bytes = interface_to_wire(interface);
        result.insert(result.end(), bytes.begin(), bytes.end());
    }
    return result;
}

void usbipdcpp::usbip::device_from_socket(UsbDevice &device, asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 与 device_header_to_wire 对称（固定 312 字节）：path/busid 是 NUL 结尾的
    // 原始字节字符串，其余为网络序整数，最后 1 字节是接口计数。接口体不在此
    // 读取：import 响应的设备部分不含接口体（服务端只发头部），devlist 响应
    // 由 OpRepDevlist::from_socket 按此计数另行读取
    array_data_type<256> path_buffer{};
    array_data_type<32> busid_buffer{};
    std::uint16_t device_bcd_raw = 0;
    std::uint8_t interface_count = 0;
    unsigned_integral_and_array_read_from_socket(sock, ec, path_buffer, busid_buffer, device.bus_num,
                                                 device.dev_num, device.speed, device.vendor_id, device.product_id,
                                                 device_bcd_raw, device.device_class, device.device_subclass,
                                                 device.device_protocol, device.configuration_value,
                                                 device.num_configurations, interface_count);
    if (ec) {
        return;
    }
    device.device_bcd = Version(device_bcd_raw);
    // NUL 结尾字符串：截断到第一个 \0
    device.path = std::string(reinterpret_cast<const char *>(path_buffer.data()),
                              strnlen(reinterpret_cast<const char *>(path_buffer.data()), path_buffer.size()));
    device.busid = std::string(reinterpret_cast<const char *>(busid_buffer.data()),
                               strnlen(reinterpret_cast<const char *>(busid_buffer.data()), busid_buffer.size()));
    device.interfaces.resize(interface_count);
}

array_data_type<4> usbipdcpp::usbip::interface_to_wire(const UsbInterface &interface) {
    // 协议中 OP_REP_DEVLIST 的接口结构就是 4 字节（类/子类/协议/padding），
    // 不含端点描述符：内核 usbip_common.h 的 struct usbip_usb_interface 只有
    // 这四个字段，usbipd 的 send_reply_devlist 也只发送该结构。端点在导入后
    // 由客户端通过控制传输（GET_DESCRIPTOR）自行获取，与设备列表无关
    array_data_type<4> result{};
    result[0] = interface.interface_class;
    result[1] = interface.interface_subclass;
    result[2] = interface.interface_protocol;
    return result;
}

void usbipdcpp::usbip::interface_from_socket(UsbInterface &interface, asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec) {
    // 4 字节：类/子类/协议 + 1 字节 padding，与 interface_to_wire 对称
    unsigned_integral_and_array_read_from_socket<1>(sock, ec, interface.interface_class,
                                                    interface.interface_subclass, interface.interface_protocol);
}
