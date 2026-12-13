#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/devices/UvcHandler.h"
#include "usbipdcpp/device/video_sources/VideoSource.h"

namespace usbipdcpp::device {

/**
 * @brief UVC 摄像头的端点参数（默认值对齐 examples/mock_uvc 的高速配置）
 */
struct UvcEndpointConfig {
    std::uint8_t vc_interrupt_in = 0x87;
    std::uint16_t vc_interrupt_max_packet = 16;
    std::uint8_t vc_interrupt_interval = 8;
    std::uint8_t vs_in = 0x81;
    std::uint16_t vs_max_packet = 512;
    std::uint8_t vs_interval = 1;
};

/**
 * @brief UVC 摄像头功能（VideoControl + VideoStreaming）
 *
 * 接口模板、VC/VS handler 创建与互连、IAD 都由本类完成。视频源在 bind
 * 时移交 VS handler，因此功能对象只能装配一次。
 *
 * UVC 等时 URB 立即响应，不启用设备级传输调度器：虚拟设备不模拟总线
 * 等时事务节奏，帧时钟已管住帧率；启用调度器会被 125µs×包节流卡死带宽，
 * 大帧画面慢放。UNLINK 走桥自己的 cancel。
 */
class USBIPDCPP_DEVICE_API UvcCameraFunction : public VirtualFunction {
public:
    explicit UvcCameraFunction(std::unique_ptr<VideoSource> source, UvcEndpointConfig config = {});

    UvcCameraFunction(const UvcCameraFunction &) = delete;
    UvcCameraFunction &operator=(const UvcCameraFunction &) = delete;
    UvcCameraFunction(UvcCameraFunction &&) = default;
    UvcCameraFunction &operator=(UvcCameraFunction &&) = default;

    [[nodiscard]] std::size_t interface_count() const override {
        return 2;
    }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override;

    [[nodiscard]] std::optional<IadDesc> interface_association() const override;

    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override;

    [[nodiscard]] const char *name() const override {
        return "UVC Camera";
    }

    std::error_code bind_interfaces(DeviceHandler &device_handler, std::span<UsbInterface *> interfaces,
                                    UsbSpeed speed) override;

protected:
    [[nodiscard]] virtual std::shared_ptr<UvcVideoControlHandler>
    create_control_handler(UsbInterface &interface);

    [[nodiscard]] virtual std::shared_ptr<UvcVideoStreamingHandler>
    create_streaming_handler(UsbInterface &interface);

private:
    std::unique_ptr<VideoSource> source;
    UvcEndpointConfig config;
};

/**
 * @brief 创建 UVC 摄像头功能（工厂函数）
 * @param source 视频帧源（生命周期移交给功能）
 * @param config 端点参数
 * @return 功能对象
 */
USBIPDCPP_DEVICE_API std::unique_ptr<VirtualFunction>
make_uvc_camera_function(std::unique_ptr<VideoSource> source, UvcEndpointConfig config = {});

} // namespace usbipdcpp::device
