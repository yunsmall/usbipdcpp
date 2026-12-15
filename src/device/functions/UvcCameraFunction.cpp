#include "usbipdcpp/device/functions/UvcCameraFunction.h"

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/device/DeviceHandler.h"

namespace usbipdcpp::device {

UvcCameraFunction::UvcCameraFunction(std::unique_ptr<VideoSource> source, UvcEndpointConfig config) :
    source(std::move(source)), config(config) {
}

std::vector<UsbInterface> UvcCameraFunction::make_interfaces(UsbSpeed speed) const {
    (void) speed;
    return {
            // VideoControl：协议必须是 PC_PROTOCOL_15（UVC 1.5 Table 3-2），
            // 中断 IN 端点用于状态通知
            UsbInterface{
                    .interface_class = CC_VIDEO,
                    .interface_subclass = SC_VIDEOCONTROL,
                    .interface_protocol = PC_PROTOCOL_15,
                    .endpoints = {{UsbEndpoint{
                            .address = config.vc_interrupt_in,
                            .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                            .max_packet_size = config.vc_interrupt_max_packet,
                            .interval = config.vc_interrupt_interval,
                    }}},
                    .interface_string = L"Usbipdcpp UVC Camera",
            },
            // VideoStreaming：alt 0 零带宽，alt 1 ISO IN 端点。
            // UVC 1.5 §3.10.1.1：同步类型必须为 Asynchronous
            UsbInterface{
                    .interface_class = CC_VIDEO,
                    .interface_subclass = SC_VIDEOSTREAMING,
                    .interface_protocol = PC_PROTOCOL_15,
                    .endpoints = {{},
                                  {UsbEndpoint{
                                          .address = config.vs_in,
                                          .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                                        static_cast<std::uint8_t>(IsoSyncType::Async),
                                          .max_packet_size = config.vs_max_packet,
                                          .interval = config.vs_interval,
                                  }}},
                    .interface_string = L"Usbipdcpp UVC Camera",
            },
    };
}

std::optional<IadDesc> UvcCameraFunction::interface_association() const {
    // UVC 1.5 Table 3-1：Video/Interface Collection，覆盖 VC+VS 两个接口
    return IadDesc::make(2, CC_VIDEO, SC_VIDEO_INTERFACE_COLLECTION);
}

std::optional<DeviceClassInfo> UvcCameraFunction::device_class() const {
    // 对齐 examples/mock_uvc：IAD 复合设备用 Misc/Common Class/IAD
    return DeviceClassInfo{0xEF, 0x02, 0x01};
}

std::error_code UvcCameraFunction::bind_interfaces(DeviceHandler &device_handler,
                                                   std::span<UsbInterface *> interfaces, UsbSpeed speed) {
    (void) speed;
    if (!source) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto control = create_control_handler(*interfaces[0]);
    if (!control) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    auto streaming = create_streaming_handler(*interfaces[1]);
    if (!streaming) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    device_handler.bind_interface(*interfaces[0], control);
    device_handler.bind_interface(*interfaces[1], streaming);
    // VC 要拿 VS 的流状态，VS 的 PROBE/COMMIT 要回到 VC；两个方向都建立
    control->set_vs_handler(streaming.get());
    streaming->set_vc_handler(control.get());
    return {};
}

std::shared_ptr<UvcVideoControlHandler> UvcCameraFunction::create_control_handler(UsbInterface &interface) {
    return std::make_shared<UvcVideoControlHandler>(interface);
}

std::shared_ptr<UvcVideoStreamingHandler>
UvcCameraFunction::create_streaming_handler(UsbInterface &interface) {
    return std::make_shared<UvcVideoStreamingHandler>(interface, std::move(source));
}

std::unique_ptr<VirtualFunction> make_uvc_camera_function(std::unique_ptr<VideoSource> source,
                                                          UvcEndpointConfig config) {
    return std::make_unique<UvcCameraFunction>(std::move(source), config);
}

} // namespace usbipdcpp::device
