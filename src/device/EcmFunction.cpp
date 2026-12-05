#include "usbipdcpp/device/EcmFunction.h"

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"

namespace usbipdcpp::device {

EcmFunction::EcmFunction(NetworkBackend *backend, std::array<std::uint8_t, 6> mac_address,
                         EcmEndpointConfig config) :
    backend(backend), mac_address(mac_address), config(config) {
}

std::vector<UsbInterface> EcmFunction::make_interfaces(UsbSpeed speed) const {
    (void) speed;
    return {
            EcmCommunicationInterfaceHandler::make_interface(config.interrupt_in),
            EcmDataInterfaceHandler::make_interface(config.data_in, config.data_out),
    };
}

std::optional<IadDesc> EcmFunction::interface_association() const {
    // 对齐内核 f_ecm.c 的 ecm_iad_descriptor：COMM/ETHERNET，覆盖 2 个接口
    return IadDesc::make(2, static_cast<std::uint8_t>(ClassCode::CDC),
                         0x06 /* USB_CDC_SUBCLASS_ETHERNET */);
}

std::optional<DeviceClassInfo> EcmFunction::device_class() const {
    // 对齐 examples/mock_ecm：单功能 CDC 设备在设备级声明 COMM 类
    return DeviceClassInfo{static_cast<std::uint8_t>(ClassCode::CDC), 0, 0};
}

std::error_code EcmFunction::bind_interfaces(VirtualDeviceHandler &device_handler,
                                             std::span<UsbInterface *> interfaces, UsbSpeed speed) {
    (void) speed;
    auto communication = create_communication_handler(*interfaces[0]);
    if (!communication) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto data = create_data_handler(*interfaces[1]);
    if (!data) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    device_handler.bind_interface(*interfaces[0], communication);
    device_handler.bind_interface(*interfaces[1], data);
    // 通信接口的 Union 描述符引用数据接口号，装配时由 comm 向 data 取
    communication->set_data_handler(data.get());
    return {};
}

std::shared_ptr<EcmCommunicationInterfaceHandler>
EcmFunction::create_communication_handler(UsbInterface &interface) {
    return std::make_shared<EcmCommunicationInterfaceHandler>(interface, mac_address);
}

std::shared_ptr<EcmDataInterfaceHandler> EcmFunction::create_data_handler(UsbInterface &interface) {
    return std::make_shared<EcmDataInterfaceHandler>(interface, backend);
}

std::unique_ptr<VirtualFunction> make_ecm_function(NetworkBackend *backend,
                                                   std::array<std::uint8_t, 6> mac_address,
                                                   EcmEndpointConfig config) {
    return std::make_unique<EcmFunction>(backend, mac_address, config);
}

} // namespace usbipdcpp::device
