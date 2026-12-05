#pragma once

#include <cstdint>
#include <vector>

#include <asio/ip/tcp.hpp>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/transport/network.h"

namespace usbipdcpp::usbip {

/**
 * @brief OP_REP_DEVLIST / OP_REP_IMPORT 设备头部的固定长度（312 字节）
 *
 * 头部最后 1 字节是接口计数；每个接口体 4 字节，紧跟在头部之后，不计入此长度
 */
inline constexpr std::size_t usb_device_header_wire_size = calculate_total_size_with_array<
        array_data_type<256>,
        array_data_type<32>,
        decltype(UsbDevice::bus_num),
        decltype(UsbDevice::dev_num),
        decltype(UsbDevice::speed),
        decltype(UsbDevice::vendor_id),
        decltype(UsbDevice::product_id),
        std::uint16_t,
        decltype(UsbDevice::device_class),
        decltype(UsbDevice::device_subclass),
        decltype(UsbDevice::device_protocol),
        decltype(UsbDevice::configuration_value),
        decltype(UsbDevice::num_configurations),
        std::uint8_t>();

/**
 * @brief 把设备头部序列化为 USB/IP 线格式（312 字节，不含接口体）
 * @param device 设备
 * @return 网络序的固定头部
 */
array_data_type<usb_device_header_wire_size> device_header_to_wire(const UsbDevice &device);

/**
 * @brief 序列化设备头部 + 全部接口体（OP_REP_DEVLIST 的单设备格式）
 * @param device 设备
 * @return 线格式字节
 */
data_type device_to_wire_with_interfaces(const UsbDevice &device);

/**
 * @brief 从 socket 读取设备头部，并按头部里的接口计数为 interfaces 分配空间
 *
 * 只读头部，接口体由调用方按 device.interfaces.size() 逐个
 * interface_from_socket 读取
 * @param device 目标设备
 * @param sock 数据来源
 * @param ec 读取错误（失败时不修改设备的有效内容）
 */
void device_from_socket(UsbDevice &device, asio::ip::tcp::socket &sock, error_code &ec);

/**
 * @brief 接口体序列化（4 字节：类/子类/协议 + 1 字节 padding）
 * @param interface 接口
 * @return 线格式字节
 */
array_data_type<4> interface_to_wire(const UsbInterface &interface);

/**
 * @brief 从 socket 读取接口体（4 字节，与 interface_to_wire 对称）
 * @param interface 目标接口
 * @param sock 数据来源
 * @param ec 读取错误
 */
void interface_from_socket(UsbInterface &interface, asio::ip::tcp::socket &sock, error_code &ec);

} // namespace usbipdcpp
