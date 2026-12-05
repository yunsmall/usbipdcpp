#include "usbipdcpp/device/RndisFunction.h"

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/MsOsDescriptorHost.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"

namespace usbipdcpp::device {

RndisFunction::RndisFunction(NetworkBackend *backend, std::array<std::uint8_t, 6> mac_address,
                             RndisEndpointConfig config) :
    backend(backend), mac_address(mac_address), config(config) {
}

std::vector<UsbInterface> RndisFunction::make_interfaces(UsbSpeed speed) const {
    (void) speed;
    return {
            RndisCommunicationInterfaceHandler::make_interface(config.interrupt_in),
            RndisDataInterfaceHandler::make_interface(config.data_in, config.data_out),
    };
}

std::optional<IadDesc> RndisFunction::interface_association() const {
    // 对齐内核 f_rndis.c 的 rndis_iad_descriptor：COMM/ETHERNET，覆盖 2 个接口
    return IadDesc::make(2, static_cast<std::uint8_t>(ClassCode::CDC),
                         0x06 /* USB_CDC_SUBCLASS_ETHERNET */);
}

std::optional<DeviceClassInfo> RndisFunction::device_class() const {
    // Windows 的 rndismp 驱动按 USB\Class_EF&SubClass_04&Prot_01 直接匹配；
    // 声明成单功能 CDC(0x02) 会被 usbser 绑成串口
    return DeviceClassInfo{static_cast<std::uint8_t>(ClassCode::Misc), 0x04, 0x01};
}

bool RndisFunction::requires_feature(DeviceFeature feature) const {
    return feature == DeviceFeature::MsOsDescriptors;
}

std::error_code RndisFunction::configure_device_handler(VirtualDeviceHandler &handler) {
    auto *ms_os = dynamic_cast<MsOsDescriptorHost *>(&handler);
    if (ms_os == nullptr) {
        return make_error_code(ErrorType::DEVICE_FEATURE_UNSUPPORTED);
    }
    // SubCompatibleID 为空时 rndismp 匹配失败、设备退回 usbser（见
    // RndisMsOsDeviceHandler 注释）；这两个值必须与真实安卓 RNDIS 设备一致
    ms_os->set_ms_os_compatible_id("RNDIS");
    ms_os->set_ms_os_sub_compatible_id("5162001");
    return {};
}

std::error_code RndisFunction::bind_interfaces(VirtualDeviceHandler &device_handler,
                                               std::span<UsbInterface *> interfaces, UsbSpeed speed) {
    auto communication = create_communication_handler(*interfaces[0], speed);
    if (!communication) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto data = create_data_handler(*interfaces[1], communication.get());
    if (!data) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    device_handler.bind_interface(*interfaces[0], communication);
    device_handler.bind_interface(*interfaces[1], data);
    // 通信接口的 CallManagement/Union 描述符引用数据接口号
    communication->set_data_handler(data.get());
    return {};
}

std::shared_ptr<RndisCommunicationInterfaceHandler>
RndisFunction::create_communication_handler(UsbInterface &interface, UsbSpeed speed) {
    return std::make_shared<RndisCommunicationInterfaceHandler>(interface, mac_address, speed);
}

std::shared_ptr<RndisDataInterfaceHandler>
RndisFunction::create_data_handler(UsbInterface &interface,
                                   RndisCommunicationInterfaceHandler *communication) {
    return std::make_shared<RndisDataInterfaceHandler>(interface, backend, communication);
}

std::unique_ptr<VirtualFunction> make_rndis_function(NetworkBackend *backend,
                                                     std::array<std::uint8_t, 6> mac_address,
                                                     RndisEndpointConfig config) {
    return std::make_unique<RndisFunction>(backend, mac_address, config);
}

} // namespace usbipdcpp::device
