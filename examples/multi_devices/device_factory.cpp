#include "device_factory.h"
#include "simple_device.h"

#include <array>
#include <format>
#include <iostream>

#include <spdlog/spdlog.h>

#include "usbipdcpp/device/DeviceHandler.h"

using namespace usbipdcpp::device;

std::shared_ptr<usbipdcpp::UsbDevice> DeviceFactory::create_simple_device(int index) {
    auto device = usbipdcpp::UsbDevice::make(generate_busid(index), generate_vendor_id(index),
                                             generate_product_id(index),
                                             {SimpleHidInterfaceHandler::make_interface(0x81)},
                                             static_cast<std::uint32_t>(1),
                                             static_cast<std::uint32_t>(index), 0, generate_path(index));
    auto device_handler = device->with_device_handler<DeviceHandler>();
    if (!device_handler->bind_interface<SimpleHidInterfaceHandler>(0) ||
        device_handler->setup_interface_handlers()) {
        std::cerr << "create virtual device failed" << std::endl;
        return nullptr;
    }

    SPDLOG_INFO("Created device {}: VID={:04x} PID={:04x} busid={}", index, generate_vendor_id(index),
                generate_product_id(index), generate_busid(index));
    return device;
}

std::vector<std::shared_ptr<usbipdcpp::UsbDevice>> DeviceFactory::create_devices(int count) {
    std::vector<std::shared_ptr<usbipdcpp::UsbDevice>> devices;
    devices.reserve(static_cast<std::size_t>(count));

    for (int i = 1; i <= count; ++i) {
        if (auto device = create_simple_device(i)) {
            devices.push_back(std::move(device));
        }
    }

    SPDLOG_INFO("Created {} virtual devices", devices.size());
    return devices;
}

std::string DeviceFactory::generate_busid(int index) {
    return std::format("1-{}", index);
}

std::string DeviceFactory::generate_path(int index) {
    return std::format("/usbipdcpp/simple_device_{}", index);
}

std::uint16_t DeviceFactory::generate_vendor_id(int index) {
    return static_cast<std::uint16_t>(0x1234 + index - 1);
}

std::uint16_t DeviceFactory::generate_product_id(int index) {
    return static_cast<std::uint16_t>(0x5678 + index - 1);
}
