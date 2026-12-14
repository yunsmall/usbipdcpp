#pragma once

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/storage_backends/MemoryBackend.h"
#include "usbipdcpp/device/storage_backends/RawImageBackend.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"

namespace mock_msc {

/// 设备构建参数：USB/IP 与 raw-gadget 共用同一套设备模型，只有端点地址和
/// 速度来自传输后端（raw-gadget 的端点需要从 UDC 查询后分配）
struct DeviceOptions {
    std::string busid;
    std::string image_path;
    /// 非 0 时使用纯内存后端（块数，512 字节/块），忽略 image_path
    std::uint64_t memory_blocks = 0;
    usbipdcpp::UsbSpeed speed = usbipdcpp::UsbSpeed::High;
    std::uint8_t in_ep = 0x81;
    std::uint8_t out_ep = 0x02;
};

/// 设备装配结果。MSC 的零拷贝操作器由 handler 自己持有，调用方只需要
/// 保留 handler 和 UsbDevice 的引用
struct Device {
    std::shared_ptr<usbipdcpp::device::MscBulkOnlyHandler> handler;
    std::shared_ptr<usbipdcpp::UsbDevice> usb_device;
};

inline Device make_device(const DeviceOptions &options) {
    Device result;
    auto usb_device = usbipdcpp::UsbDevice::make(
            options.busid, 0x1234, 0x5681,
            {usbipdcpp::device::MscBulkOnlyHandler::make_interface(options.in_ep, options.out_ep)},
            1, 1, 0, "/usbipdcpp/mock_msc", options.speed);
    auto device_handler = usb_device->with_device_handler<usbipdcpp::device::DeviceHandler>();
    std::unique_ptr<usbipdcpp::device::StorageBackend> backend;
    if (options.memory_blocks != 0) {
        backend = std::make_unique<usbipdcpp::device::MemoryBackend>(options.memory_blocks, 512);
    }
    else {
        backend = std::make_unique<usbipdcpp::device::RawImageBackend>(options.image_path, 4096);
    }
    result.handler = device_handler->bind_interface<usbipdcpp::device::MscBulkOnlyHandler>(
            0, std::move(backend));
    if (!result.handler || device_handler->setup_interface_handlers()) {
        std::cerr << "failed to create virtual MSC device" << std::endl;
        return {};
    }
    result.usb_device = std::move(usb_device);
    return result;
}

} // namespace mock_msc
