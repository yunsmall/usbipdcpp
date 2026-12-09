#pragma once

#include <iostream>
#include <memory>
#include <string>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/RawImageBackend.h"

namespace mock_msc {

/// 设备构建参数：USB/IP 与 raw-gadget 共用同一套设备模型，只有端点地址和
/// 速度来自传输后端（raw-gadget 的端点需要从 UDC 查询后分配）
struct DeviceOptions {
    std::string busid;
    std::string image_path;
    usbipdcpp::UsbSpeed speed = usbipdcpp::UsbSpeed::High;
    std::uint8_t in_ep = 0x81;
    std::uint8_t out_ep = 0x02;
};

inline std::shared_ptr<usbipdcpp::UsbDevice> make_device(const DeviceOptions &options) {
    auto backend = std::unique_ptr<usbipdcpp::device::StorageBackend>(
            std::make_unique<usbipdcpp::device::RawImageBackend>(options.image_path, 4096));
    auto device = usbipdcpp::UsbDevice::make(
            options.busid, 0x1234, 0x5681,
            {usbipdcpp::device::MscBulkOnlyHandler::make_interface(options.in_ep, options.out_ep)},
            1, 1, 0, "/usbipdcpp/mock_msc", options.speed);
    auto device_handler = device->with_handler<usbipdcpp::device::SimpleVirtualDeviceHandler>();
    device_handler->bind_interface<usbipdcpp::device::MscBulkOnlyHandler>(0, std::move(backend));
    if (auto ec = device_handler->setup_interface_handlers(); ec) {
        std::cerr << "setup_interface_handlers failed: " << ec.message() << std::endl;
        return nullptr;
    }
    return device;
}

} // namespace mock_msc
