#pragma once

// 功能层：一个 USB 功能 = 一组协同工作的接口。
// 负责生成接口模板、创建/绑定接口 handler、功能内互连和 IAD；
// builder 负责编号和 setup 顺序。

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/UsbClassConstants.h"

namespace usbipdcpp::device {

class DeviceHandler;

/**
 * @brief 设备级类信息（bDeviceClass / bDeviceSubClass / bDeviceProtocol）
 */
struct DeviceClassInfo {
    std::uint8_t class_code = 0;
    std::uint8_t subclass = 0;
    std::uint8_t protocol = 0;

    bool operator==(const DeviceClassInfo &other) const {
        return class_code == other.class_code && subclass == other.subclass &&
               protocol == other.protocol;
    }
};

/// 功能对设备级 handler 的硬性能力要求
enum class DeviceFeature {
    MsOsDescriptors,
};

/// 所有已定义的设备级能力；builder 按这张表逐项校验 requires_feature。
/// 新增能力时在这里登记，避免校验逻辑漏掉新枚举值
inline constexpr auto all_device_features = std::to_array({DeviceFeature::MsOsDescriptors});

/**
 * @brief 一个 USB 功能（一组协同工作的接口）
 */
class USBIPDCPP_DEVICE_API VirtualFunction {
public:
    virtual ~VirtualFunction() = default;

    /**
     * @brief 本功能包含的接口数
     * @return 接口数
     */
    [[nodiscard]] virtual std::size_t interface_count() const = 0;

    /**
     * @brief 生成本功能的接口描述符模板
     * @param speed 设备总线速度
     * @return 接口描述列表
     */
    [[nodiscard]] virtual std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const = 0;

    /**
     * @brief 本功能要求的设备级类信息
     * @return 类信息；nullopt 表示不指定
     */
    [[nodiscard]] virtual std::optional<DeviceClassInfo> device_class() const {
        return std::nullopt;
    }

    /**
     * @brief 是否要求设备级 handler 支持某项能力
     * @param feature 能力
     * @return true 表示必需
     */
    [[nodiscard]] virtual bool requires_feature(DeviceFeature feature) const {
        (void) feature;
        return false;
    }

    /**
     * @brief 本功能的 IAD
     * @return IAD；单接口功能返回 nullopt
     */
    [[nodiscard]] virtual std::optional<IadDesc> interface_association() const {
        return std::nullopt;
    }

    /**
     * @brief 配置设备级 handler（MS OS 等）
     * @param handler 设备级 handler
     * @return 成功返回空
     */
    virtual std::error_code configure_device_handler(DeviceHandler &handler) {
        (void) handler;
        return {};
    }

    /**
     * @brief 创建并绑定本功能的接口 handler，建立功能内互连
     * @param device_handler 设备级 handler
     * @param interfaces 本功能的接口指针
     * @param speed 设备总线速度
     * @return 成功返回空
     */
    virtual std::error_code bind_interfaces(DeviceHandler &device_handler,
                                            std::span<UsbInterface *> interfaces, UsbSpeed speed) = 0;

    /**
     * @brief 功能名（日志用）
     * @return 名称
     */
    [[nodiscard]] virtual const char *name() const = 0;
};

/**
 * @brief 确保设备有虚拟设备级处理器
 *
 * 设备还没有传输处理器时创建一个 DeviceHandler 并接上 URB 桥；
 * 已有处理器时要求它是本桥接的设备模型，libusb 等其它 `UrbExecutor` 不适用。
 * @param device 目标设备
 * @return 虚拟设备处理器；已有处理器类型不符时返回空指针
 */
USBIPDCPP_DEVICE_API std::shared_ptr<DeviceHandler> ensure_virtual_device_handler(UsbDevice &device);

/**
 * @brief 把功能装配到已有设备上（低级 API）
 *
 * 按 first_interface_number 定位功能接口，完成 configure、bind 和 IAD
 * 登记。不调用 setup_interface_handlers：它必须等设备上所有功能都绑定完
 * 再调用一次（重复调用虽幂等，但会做无谓的字符串/端点重注册）。
 *
 * 失败时设备可能已被部分修改（例如前几个接口已绑定 handler），调用方
 * 不应继续导出一台半装配的设备。
 * @param device 目标设备
 * @param function 功能
 * @param first_interface_number 功能首个接口的 interface_number
 * @return 成功返回默认构造；错误见各步骤的错误码
 */
USBIPDCPP_DEVICE_API std::error_code attach_function(UsbDevice &device, VirtualFunction &function,
                                                        std::uint8_t first_interface_number);

} // namespace usbipdcpp::device
