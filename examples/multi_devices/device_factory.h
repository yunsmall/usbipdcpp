#pragma once

#include <memory>
#include <string>
#include <vector>

#include "usbipdcpp/core/Device.h"

/**
 * @brief 设备工厂类，用于创建虚拟 USB 设备（设备栈）
 *
 * 返回的 UsbDevice 自带 URB 桥和设备级 handler，可直接交给服务器。
 */
class DeviceFactory {
public:
    /**
     * @brief 创建一个简单的虚拟 HID 设备
     * @param index 设备索引 (1-10)
     * @return 虚拟设备；失败返回 nullptr
     */
    static std::shared_ptr<usbipdcpp::UsbDevice> create_simple_device(int index);

    /**
     * @brief 创建多个虚拟设备
     * @param count 设备数量
     * @return 设备列表
     */
    static std::vector<std::shared_ptr<usbipdcpp::UsbDevice>> create_devices(int count);

private:
    static std::string generate_busid(int index);
    static std::string generate_path(int index);
    static std::uint16_t generate_vendor_id(int index);
    static std::uint16_t generate_product_id(int index);
};
