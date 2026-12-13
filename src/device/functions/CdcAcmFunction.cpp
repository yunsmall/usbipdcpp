#include "usbipdcpp/device/functions/CdcAcmFunction.h"

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/device/DeviceHandler.h"

namespace usbipdcpp::device {

CdcAcmFunction::CdcAcmFunction(CdcAcmEndpointConfig config) : config(config) {
}

std::vector<UsbInterface> CdcAcmFunction::make_interfaces(UsbSpeed speed) const {
    std::uint16_t bulk_mps = 64;
    if (speed == UsbSpeed::High) {
        bulk_mps = 512;
    }
    else if (speed == UsbSpeed::Super) {
        bulk_mps = 1024;
    }
    return {
            CdcAcmCommunicationInterfaceHandler::make_interface(config.interrupt_in),
            CdcAcmDataInterfaceHandler::make_interface(config.data_in, config.data_out, bulk_mps),
    };
}

std::optional<IadDesc> CdcAcmFunction::interface_association() const {
    // 对齐内核 f_acm.c 的 acm_iad_descriptor：COMM/ACM/AT_V25TER，覆盖
    // 通信 + 数据两个接口
    return IadDesc::make(2, static_cast<std::uint8_t>(ClassCode::CDC), 0x02, 0x01);
}

std::optional<DeviceClassInfo> CdcAcmFunction::device_class() const {
    // 单功能 CDC 设备把类定义在设备级；复合设备由 builder 显式覆盖
    return DeviceClassInfo{static_cast<std::uint8_t>(ClassCode::CDC), 0, 0};
}

std::error_code CdcAcmFunction::bind_interfaces(DeviceHandler &device_handler,
                                                std::span<UsbInterface *> interfaces, UsbSpeed speed) {
    (void) speed;
    auto communication = create_communication_handler(*interfaces[0]);
    auto data = create_data_handler(*interfaces[1]);
    if (!communication || !data) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    device_handler.bind_interface(*interfaces[0], communication);
    device_handler.bind_interface(*interfaces[1], data);
    // 通信接口的 CallManagement/Union 要引用数据接口号，数据接口的数据面
    // 状态查询也要回到通信接口，两个方向都建立
    communication->set_data_handler(data.get());
    data->set_comm_handler(communication.get());
    return {};
}

std::shared_ptr<CdcAcmCommunicationInterfaceHandler>
CdcAcmFunction::create_communication_handler(UsbInterface &interface) {
    return std::make_shared<CdcAcmCommunicationInterfaceHandler>(interface);
}

std::shared_ptr<CdcAcmDataInterfaceHandler> CdcAcmFunction::create_data_handler(UsbInterface &interface) {
    return std::make_shared<CdcAcmDataInterfaceHandler>(interface);
}

std::unique_ptr<VirtualFunction> make_cdc_acm_function(CdcAcmEndpointConfig config) {
    return std::make_unique<CdcAcmFunction>(config);
}

} // namespace usbipdcpp::device
