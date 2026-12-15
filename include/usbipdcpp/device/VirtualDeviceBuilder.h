#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualFunction.h"

namespace usbipdcpp::device {

/**
 * @brief 虚拟设备构建结果
 *
 * 成功时 error 为空、device 非空；失败时 device 为空、error 为具体原因。
 * 用简单的结构而不是 std::expected，照顾没有完整 C++23 标准库的嵌入式
 * 工具链（ESP32 等）。
 */
struct VirtualDeviceBuildResult {
    std::shared_ptr<UsbDevice> device;
    std::error_code error;

    [[nodiscard]] explicit operator bool() const noexcept {
        return !error;
    }
};

/**
 * @brief 虚拟设备构建器 — 用功能（VirtualFunction）声明设备，自动处理装配细节
 *
 * 按功能顺序拼接接口并连续编号、仲裁设备级类信息、创建/校验
 * 设备级处理器、逐个功能绑定、统一调用一次 setup_interface_handlers，并校验
 * 端点地址冲突。调用方不再接触 interface_number、bind_interface、
 * setup 顺序和 IAD 登记。
 *
 * 单接口功能和多接口功能走同一入口；需要特殊处理器或厂商私有逻辑时，
 * 用 with_device_handler 注入设备级处理器，或直接使用 make_interface +
 * attach_function 的低级 API。
 */
class USBIPDCPP_DEVICE_API VirtualDeviceBuilder {
public:
    /**
     * @param busid 设备 busid（如 "1-1"）
     * @param vendor_id 厂商 ID
     * @param product_id 产品 ID
     */
    VirtualDeviceBuilder(std::string busid, std::uint16_t vendor_id, std::uint16_t product_id);

    VirtualDeviceBuilder(const VirtualDeviceBuilder &) = delete;
    VirtualDeviceBuilder &operator=(const VirtualDeviceBuilder &) = delete;
    VirtualDeviceBuilder(VirtualDeviceBuilder &&) = default;
    VirtualDeviceBuilder &operator=(VirtualDeviceBuilder &&) = default;

    VirtualDeviceBuilder &set_bus_num(std::uint32_t bus_num);
    VirtualDeviceBuilder &set_dev_num(std::uint32_t dev_num);
    VirtualDeviceBuilder &set_path(std::filesystem::path path);
    VirtualDeviceBuilder &set_speed(UsbSpeed speed);
    VirtualDeviceBuilder &set_device_bcd(Version device_bcd);
    VirtualDeviceBuilder &set_configuration_value(std::uint8_t configuration_value);
    VirtualDeviceBuilder &set_num_configurations(std::uint8_t num_configurations);

    /**
     * @brief 显式指定设备级类信息，优先于各功能声明的值
     *
     * 多功能复合设备（尤其 Windows 需要 IAD 归并的场景）通常要显式设成
     * EF/02/01；RNDIS 功能会自己声明 EF/04/01。
     */
    VirtualDeviceBuilder &set_device_class(std::uint8_t class_code, std::uint8_t subclass = 0,
                                           std::uint8_t protocol = 0);

    /**
     * @brief 覆盖指定接口的 iInterface 接口名
     *
     * 按最终 bInterfaceNumber（从 0 连续编号的接口号）匹配；空串表示没有
     * 接口名。必须在 build() 前调用，接口号不存在时 build() 返回 INVALID_ARG。
     * @param interface_number bInterfaceNumber
     * @param name 接口名字符串
     * @return 本 builder（链式调用）
     */
    VirtualDeviceBuilder &set_interface_string(std::uint8_t interface_number, std::wstring name);

    /**
     * @brief 添加功能
     * @param function 功能对象
     * @return 本 builder（链式调用）
     * @note 按添加顺序决定接口顺序
     */
    VirtualDeviceBuilder &add(std::unique_ptr<VirtualFunction> function);

    /// 添加功能（就地构造）
    template<typename T, typename... Args>
    VirtualDeviceBuilder &add(Args &&...args) {
        return add(std::make_unique<T>(std::forward<Args>(args)...));
    }

    /**
     * @brief 注入自定义设备级处理器
     *
     * 默认使用 DeviceHandler。自定义类型必须派生自
     * DeviceHandler；功能要求的能力（如 MS OS 描述符）不支持时 build
     * 返回 DEVICE_FEATURE_UNSUPPORTED。
     * @tparam T 处理器类型
     * @tparam Args 传给处理器构造函数的参数（第一个参数固定是 UsbDevice&）
     */
    template<typename T, typename... Args>
    VirtualDeviceBuilder &with_device_handler(Args &&...args) {
        static_assert(std::is_base_of_v<DeviceHandler, T>,
                      "device handler must derive from DeviceHandler");
        device_handler_factory =
                [state = std::make_tuple(std::forward<Args>(args)...)](UsbDevice &device)
                mutable -> std::shared_ptr<DeviceHandler> {
            return std::apply(
                    [&device](auto &...stored) -> std::shared_ptr<DeviceHandler> {
                        return std::make_shared<T>(device, std::move(stored)...);
                    },
                    state);
        };
        return *this;
    }

    /**
     * @brief 构建设备
     *
     * 失败时不会返回半装配的设备。build 可重复调用，但功能对象内部的
     * 资源（如音视频源）会在第一次 bind 时被移交给 handler，重复 build
     * 只能用于诊断失败原因，不能得到第二台可用设备。
     */
    [[nodiscard]] VirtualDeviceBuildResult build();

private:
    std::string busid;
    std::uint16_t vendor_id;
    std::uint16_t product_id;
    std::uint32_t bus_num = 1;
    std::uint32_t dev_num = 1;
    std::filesystem::path path;
    UsbSpeed speed = UsbSpeed::Full;
    // 与 UsbDevice::make 的默认值保持一致，避免迁移后设备描述符版本变化
    Version device_bcd{0, 1, 0};
    std::uint8_t configuration_value = 1;
    std::uint8_t num_configurations = 1;
    bool device_class_explicit = false;
    DeviceClassInfo device_class;

    std::vector<std::unique_ptr<VirtualFunction>> functions;
    std::vector<std::pair<std::uint8_t, std::wstring>> interface_strings;
    std::function<std::shared_ptr<DeviceHandler>(UsbDevice &)> device_handler_factory;
};

} // namespace usbipdcpp::device
