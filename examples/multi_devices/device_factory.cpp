#include "device_factory.h"
#include "simple_device.h"

#include <format>
#include <iostream>
#include <spdlog/spdlog.h>

#include "usbipdcpp/device/devices/RelativeMouseHandler.h"

using namespace usbipdcpp::device;

std::shared_ptr<usbipdcpp::UsbDevice> DeviceFactory::create_simple_device(int index) {
    // 接口描述与 RelativeMouseHandler 相同（HID 03/00/00 + 中断 IN 8/10），复用其工厂建接口
    std::vector<usbipdcpp::UsbInterface> interfaces = {
            usbipdcpp::device::RelativeMouseHandler::make_interface(0x81),
    };

    // 创建设备（dev_num 与 path 随 index 定制）
    auto device = usbipdcpp::UsbDevice::make(generate_busid(index), generate_vendor_id(index),
                                             generate_product_id(index), std::move(interfaces),
                                             1, static_cast<std::uint32_t>(index), 0, generate_path(index));

    // 为设备设置处理器，再把示例自己的接口处理器绑定上去（覆盖描述符模板语义）
    auto device_handler = device->with_handler<SimpleDeviceHandler>();
    device_handler->bind_interface<SimpleHidInterfaceHandler>(0);
    if (auto ec = device_handler->setup_interface_handlers(); ec) {
        std::cerr << "setup_interface_handlers failed: " << ec.message() << std::endl;
        return nullptr;
    }

    SPDLOG_INFO("Created device {}: VID={:04x} PID={:04x} busid={}", index, generate_vendor_id(index),
                generate_product_id(index), generate_busid(index));

    return device;
}

std::vector<std::shared_ptr<usbipdcpp::UsbDevice>> DeviceFactory::create_devices(int count) {
    std::vector<std::shared_ptr<usbipdcpp::UsbDevice>> devices;
    devices.reserve(count);

    for (int i = 1; i <= count; ++i) {
        devices.push_back(create_simple_device(i));
    }

    SPDLOG_INFO("Created {} virtual devices", count);
    return devices;
}

std::string DeviceFactory::generate_busid(int index) {
    return std::format("1-{}", index);
}

std::string DeviceFactory::generate_path(int index) {
    return std::format("/usbipdcpp/simple_device_{}", index);
}

std::uint16_t DeviceFactory::generate_vendor_id(int index) {
    // 使用基础VID + index，保证每个设备有不同的VID
    return static_cast<std::uint16_t>(0x1234 + index - 1);
}

std::uint16_t DeviceFactory::generate_product_id(int index) {
    // 使用基础PID + index，保证每个设备有不同的PID
    return static_cast<std::uint16_t>(0x5678 + index - 1);
}
