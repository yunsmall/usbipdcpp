#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/Export.h"
#include "usbipdcpp/device/UsbClassConstants.h"

namespace usbipdcpp::device {

class VirtualDeviceHandler;

/**
 * @brief 设备级类信息（bDeviceClass / bDeviceSubClass / bDeviceProtocol）
 *
 * 单接口设备通常为 0（类定义在接口上）；IAD 复合设备常用
 * EF/02/01（Misc/Common Class/IAD），RNDIS 专用 EF/04/01。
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

/**
 * @brief 功能对设备级 handler 的硬性能力要求
 *
 * 能力是“设备 handler 是否实现某项功能”，而不是要求某个具体子类：
 * 多个功能可以共享同一个 handler，由各自的 configure_device_handler
 * 往 handler 里写自己的配置。
 */
enum class DeviceFeature {
    /// MS OS 1.0 描述符（Windows 侧 Compatible ID 匹配，如 RNDIS）
    MsOsDescriptors,
};

/**
 * @brief 一个 USB 功能（一组协同工作的接口）
 *
 * 功能是虚拟设备装配的基本单位：它负责生成自己的接口描述符模板、
 * 创建接口 handler、建立功能内 handler 互连、声明 IAD 和设备级要求。
 * 单接口功能也走同一套接口（interface_count() 返回 1）。
 *
 * 装配流程由 attach_function / VirtualDeviceBuilder 统一驱动，功能实现
 * 不需要关心接口编号、字符串登记、setup 顺序：
 * 1. 按 device 的速度调用 make_interfaces；
 * 2. 按功能顺序连续分配 interface_number；
 * 3. 创建设备级 handler 并调用 configure_device_handler；
 * 4. 按接口号定位本功能的接口，调用 bind_interfaces；
 * 5. 全部功能绑定完成后统一 setup_interface_handlers；
 * 6. 生成配置描述符时按 interface_association 登记的位置输出 IAD。
 */
class USBIPDCPP_API VirtualFunction {
public:
    virtual ~VirtualFunction() = default;

    /// 本功能包含的接口数（必须与 make_interfaces 返回的数量一致）
    [[nodiscard]] virtual std::size_t interface_count() const = 0;

    /**
     * @brief 生成本功能的接口描述符模板（未绑定 handler）
     *
     * 每次调用返回新的模板；端点包长、bInterval 等按设备速度计算。
     * 不能在模板里绑定 handler：接口入 device->interfaces 后地址才稳定。
     * @param speed 设备总线速度
     * @return 按接口顺序排列的接口模板
     */
    [[nodiscard]] virtual std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const = 0;

    /**
     * @brief 本功能要求的设备级类信息
     *
     * 只有确实必须指定时才返回（RNDIS 的 EF/04/01）；普通功能返回 nullopt，
     * 由 builder 的显式设置或默认值决定。多个功能返回不同非空值时
     * builder 报 DEVICE_CLASS_CONFLICT，提示调用方显式覆盖。
     */
    [[nodiscard]] virtual std::optional<DeviceClassInfo> device_class() const {
        return std::nullopt;
    }

    /**
     * @brief 是否要求设备级 handler 支持某项能力
     * @param feature 能力
     * @return true 表示必须支持；builder 在绑定前校验，不支持时报
     *         DEVICE_FEATURE_UNSUPPORTED
     */
    [[nodiscard]] virtual bool requires_feature(DeviceFeature feature) const {
        (void) feature;
        return false;
    }

    /**
     * @brief 本功能的 IAD（接口关联描述符）
     *
     * bFirstInterface 和 iFunction 不需要填：前者在生成配置描述符时按
     * 实际接口号回填，后者为 0 时自动取功能首个接口的 iInterface。
     * @return IAD；单接口或不需要 IAD 的功能返回 nullopt
     */
    [[nodiscard]] virtual std::optional<IadDesc> interface_association() const {
        return std::nullopt;
    }

    /**
     * @brief 配置设备级 handler（调度器、MS OS Compatible ID 等）
     *
     * 在 bind_interfaces 之前调用，此时设备级 handler 已创建。
     * @param handler 设备级 handler
     * @return 配置失败的错误码；成功返回默认构造
     */
    virtual std::error_code configure_device_handler(VirtualDeviceHandler &handler) {
        (void) handler;
        return {};
    }

    /**
     * @brief 创建并绑定本功能的接口 handler，建立功能内互连
     *
     * 接口已由调用方按 interface_number 定位、地址稳定，且数量等于
     * interface_count()。实现方通过 device_handler.bind_interface 绑定，
     * 并调用 handler 之间的 set_xxx_handler。
     * @param device_handler 本功能接入的设备级 handler（接口处理器绑定到它）
     * @param interfaces 按接口顺序排列的指针
     * @param speed 设备总线速度（handler 构造可能需要，如 RNDIS 链路速率）
     * @return 绑定失败的错误码；成功返回默认构造
     */
    virtual std::error_code bind_interfaces(VirtualDeviceHandler &device_handler,
                                            std::span<UsbInterface *> interfaces, UsbSpeed speed) = 0;

    /// 功能名（错误日志和诊断用）
    [[nodiscard]] virtual const char *name() const = 0;
};

/**
 * @brief 确保设备有虚拟设备级 handler
 *
 * 已有 handler 时要求它是 VirtualDeviceHandler（libusb 等其它后端不适用）；
 * 为空时创建 MSOSSimpleVirtualDeviceHandler（Simple 的超集，未配置 MS OS
 * 时行为与 Simple 一致，这样内部功能可以共享同一个 handler）。
 * @param device 目标设备
 * @return 虚拟设备 handler；已有 handler 类型不符时返回空指针
 */
USBIPDCPP_API std::shared_ptr<VirtualDeviceHandler> ensure_virtual_device_handler(UsbDevice &device);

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
USBIPDCPP_API std::error_code attach_function(UsbDevice &device, VirtualFunction &function,
                                              std::uint8_t first_interface_number);

} // namespace usbipdcpp::device
