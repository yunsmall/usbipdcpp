#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/devices/RndisVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief RNDIS 功能的端点地址（默认值对齐 examples/mock_rndis）
 */
struct RndisEndpointConfig {
    std::uint8_t interrupt_in = 0x83;
    std::uint8_t data_in = 0x81;
    std::uint8_t data_out = 0x02;
};

/**
 * @brief RNDIS 以太网功能（通信接口 + 数据接口，Windows 免驱）
 *
 * 要求设备级 handler 支持 MS OS 描述符（builder 默认的
 * MSOSSimpleDeviceHandler 满足），并在配置阶段写入 Windows rndismp
 * 匹配所需的 Compatible ID "RNDIS" / "5162001"。
 * 网络后端由外部持有，生命周期必须覆盖 handler。
 */
class USBIPDCPP_DEVICE_API RndisFunction : public VirtualFunction {
public:
    RndisFunction(NetworkBackend *backend, std::array<std::uint8_t, 6> mac_address,
                  RndisEndpointConfig config = {});

    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override;

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override;

    [[nodiscard]] bool requires_feature(DeviceFeature feature) const override;

    [[nodiscard]] const char *name() const override {
        return "RNDIS";
    }

    std::error_code configure_device_handler(DeviceHandler &handler) override;

    std::error_code bind_interfaces(DeviceHandler &device_handler, std::span<UsbInterface *> interfaces,
                                    UsbSpeed speed) override;

protected:
    [[nodiscard]] virtual std::shared_ptr<RndisCommunicationInterfaceHandler>
    create_communication_handler(UsbInterface &interface, UsbSpeed speed);

    [[nodiscard]] virtual std::shared_ptr<RndisDataInterfaceHandler>
    create_data_handler(UsbInterface &interface, RndisCommunicationInterfaceHandler *communication);

private:
    NetworkBackend *backend;
    std::array<std::uint8_t, 6> mac_address;
    RndisEndpointConfig config;
};

/**
 * @brief 创建 RNDIS 功能（工厂函数）
 * @param backend `NetworkBackend`（生命周期由调用方保证）
 * @param mac_address 6 字节 MAC
 * @param config 端点参数
 * @return 功能对象
 */
USBIPDCPP_DEVICE_API std::unique_ptr<VirtualFunction>
make_rndis_function(NetworkBackend *backend, std::array<std::uint8_t, 6> mac_address,
                    RndisEndpointConfig config = {});

} // namespace usbipdcpp::device
