#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/devices/CdcAcmVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief CDC ACM 功能的端点地址（默认值对齐 examples/mock_cdc_acm）
 */
struct CdcAcmEndpointConfig {
    std::uint8_t interrupt_in = 0x83;
    std::uint8_t data_in = 0x81;
    std::uint8_t data_out = 0x02;
};

/**
 * @brief CDC ACM 串口功能（通信接口 + 数据接口）
 *
 * 接口模板、handler 创建、互相关联和 IAD 都由本类完成；用户只需要把功能
 * 交给 VirtualDeviceBuilder，或通过 CdcAcmDeviceHelper 装到已有设备上。
 * 需要自定义 handler 时派生并重写 create_*_handler。
 */
class USBIPDCPP_DEVICE_API CdcAcmFunction : public VirtualFunction {
public:
    explicit CdcAcmFunction(CdcAcmEndpointConfig config = {});

    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override;

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override;

    [[nodiscard]] const char *name() const override {
        return "CDC ACM";
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed speed) override;

protected:
    /**
     * @brief 通信接口 handler 工厂
     * @param interface 已创建的通信接口
     * @return handler；子类可返回带自定义行为的派生 handler
     */
    [[nodiscard]] virtual std::shared_ptr<CdcAcmCommunicationInterfaceHandler>
    create_communication_handler(UsbInterface &interface);

    /**
     * @brief 数据接口 handler 工厂
     * @param interface 已创建的数据接口
     * @return handler；子类可返回带自定义行为的派生 handler
     */
    [[nodiscard]] virtual std::shared_ptr<CdcAcmDataInterfaceHandler> create_data_handler(UsbInterface &interface);

private:
    CdcAcmEndpointConfig config;
};

/**
 * @brief 创建 CDC ACM 功能（工厂函数，便于直接 add 到 builder）
 * @param config 端点参数
 * @return 功能对象
 */
USBIPDCPP_DEVICE_API std::unique_ptr<VirtualFunction>
make_cdc_acm_function(CdcAcmEndpointConfig config = {});

} // namespace usbipdcpp::device
