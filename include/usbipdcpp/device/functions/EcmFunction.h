#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/devices/EcmVirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief CDC ECM 功能的端点地址（默认值对齐 examples/mock_ecm）
 */
struct EcmEndpointConfig {
    std::uint8_t interrupt_in = 0x83;
    std::uint8_t data_in = 0x81;
    std::uint8_t data_out = 0x02;
};

/**
 * @brief CDC ECM 以太网功能（通信接口 + 数据接口）
 *
 * 网络后端由外部持有，生命周期必须覆盖 handler（与直接使用
 * EcmDataInterfaceHandler 的约定一致）。自定义 handler 时派生并重写
 * create_*_handler。
 */
class USBIPDCPP_DEVICE_API EcmFunction : public VirtualFunction {
public:
    EcmFunction(NetworkBackend *backend, std::array<std::uint8_t, 6> mac_address,
                EcmEndpointConfig config = {});

    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override;

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override;

    [[nodiscard]] const char *name() const override {
        return "CDC ECM";
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed speed) override;

protected:
    [[nodiscard]] virtual std::shared_ptr<EcmCommunicationInterfaceHandler>
    create_communication_handler(UsbInterface &interface);
    [[nodiscard]] virtual std::shared_ptr<EcmDataInterfaceHandler> create_data_handler(UsbInterface &interface);

private:
    NetworkBackend *backend;
    std::array<std::uint8_t, 6> mac_address;
    EcmEndpointConfig config;
};

/**
 * @brief 创建 CDC ECM 功能（工厂函数）
 * @param backend `NetworkBackend`（生命周期由调用方保证）
 * @param mac_address 6 字节 MAC
 * @param config 端点参数
 * @return 功能对象
 */
USBIPDCPP_DEVICE_API std::unique_ptr<VirtualFunction>
make_ecm_function(NetworkBackend *backend, std::array<std::uint8_t, 6> mac_address,
                  EcmEndpointConfig config = {});

} // namespace usbipdcpp::device
