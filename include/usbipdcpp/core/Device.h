#pragma once

#include <array>
#include <filesystem>
#include <variant>
#include <memory>

#include "usbipdcpp/core/Version.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/Export.h"


namespace usbipdcpp {
class Session;

class UrbExecutor;

struct UsbDevice;

namespace device {
class DeviceHandler;
}

namespace detail {
/**
 * @brief 给设备级处理器套上 URB 传输桥
 *
 * 设备模型（DeviceHandler）和 URB 传输契约拆开，UsbDevice::handler
 * 需要的是传输端实现。with_device_handler 对 DeviceHandler 子类调用本函数，
 * 调用点与 with_handler 相同。
 * @param device 设备描述
 * @param core 设备级处理器（桥持有其所有权）
 * @return 可赋给 UsbDevice::handler 的传输处理器
 */
USBIPDCPP_DEVICE_API std::shared_ptr<UrbExecutor>
attach_device_handler(UsbDevice &device, std::shared_ptr<device::DeviceHandler> core);
} // namespace detail

struct USBIPDCPP_CORE_API UsbDevice {
    std::filesystem::path path{};
    std::string busid{};
    std::uint32_t bus_num;
    std::uint32_t dev_num;
    std::uint32_t speed;
    std::uint16_t vendor_id;
    std::uint16_t product_id;
    Version device_bcd{0, 0, 0};
    std::uint8_t device_class;
    std::uint8_t device_subclass;
    std::uint8_t device_protocol;
    std::uint8_t configuration_value;
    std::uint8_t num_configurations;
    std::vector<UsbInterface> interfaces{};


    UsbEndpoint ep0_in;
    UsbEndpoint ep0_out;

    /**
     * @brief 设备处理器
     * 必须在 Server::add_device 调用之前设置，推荐使用 with_handler
     * （传输处理器）或 with_device_handler（设备级处理器）函数。
     * 如果调用时 handler 为空，属于未定义行为。
     */
    std::shared_ptr<UrbExecutor> handler;

    /**
     * @brief 按下标给所有接口的 interface_number 依次赋值（0, 1, 2, ...）
     *
     * 适用于接口从 0 连续编号的虚拟设备（默认场景，多接口 mock 设备创建后
     * 调用一次）。跳号/自定义编号的设备（如 libusb 主机侧按配置描述符填充）
     * 不需要调用
     */
    void assign_interface_numbers() {
        for (std::size_t i = 0; i < interfaces.size(); i++) {
            interfaces[i].interface_number = static_cast<std::uint8_t>(i);
        }
    }

    /**
     * @brief 按 interface_number 连续查找 N 个接口（first, first+1, ..., first+N-1）
     *
     * 复合设备里功能接口可能与其他功能交错（数组下标不连续），按 interface_number
     * 定位才可靠（如 UVC 的 VC/VS 两个相邻接口）。
     * @tparam N 要找的接口数
     * @param first_interface_number 第一个接口的 interface_number
     * @return 找到的接口填指针、缺失的填 nullptr（N 个，按下标对应编号偏移）
     */
    template<std::size_t N>
    std::array<UsbInterface *, N> find_interfaces_by_number(std::uint8_t first_interface_number) {
        std::array<UsbInterface *, N> result{};
        for (auto &intf : interfaces) {
            auto num = intf.interface_number;
            if (num >= first_interface_number && num - first_interface_number < N) {
                result[num - first_interface_number] = &intf;
            }
        }
        return result;
    }

    /**
     * @brief 创建并设置 handler
     * 推荐使用此函数设置 handler。
     * @tparam T handler 类型
     * @tparam args 传递给 handler 构造函数的参数
     * @return 创建的 handler
     */
    template<typename T, typename... Args>
    std::shared_ptr<T> with_handler(Args &&... args) {
        auto new_handler = std::make_shared<T>(*this, std::forward<Args>(args)...);
        handler = std::static_pointer_cast<UrbExecutor>(new_handler);
        return new_handler;
    }

    /**
     * @brief 创建 设备级处理器并把它接到 URB 桥上
     *
     * 用法与 with_handler 相同：返回的处理器用于 bind_interface 和
     * setup_interface_handlers，UsbDevice::handler 由本函数装好传输桥。
     * @tparam T 设备级处理器类型，必须实现 device::DeviceHandler
     * @tparam Args 传给 T 构造函数的参数（第一个参数固定是 UsbDevice&）
     * @return 创建的设备级处理器
     */
    template<typename T, typename... Args>
    std::shared_ptr<T> with_device_handler(Args &&... args) {
        auto core = std::make_shared<T>(*this, std::forward<Args>(args)...);
        handler = detail::attach_device_handler(
                *this, std::static_pointer_cast<device::DeviceHandler>(core));
        return core;
    }

    /**
     * @brief 创建一台基本的虚拟设备：接口列表（通常由各接口 handler 的
     * make_interface 创建的描述符模板；接口 handler 在设备级 handler 创建后
     * 用 bind_interface 绑定）与易变字段当参数，其余字段给默认值；
     * EP0 最大包大小按 speed 自动生成。
     *
     * 参数按改动频率从高到低排列（前面的参数改动时无需填后面的）。
     * 返回后仍可改任意字段，随后用 with_handler / with_device_handler
     * 绑定设备级 handler。
     * @param busid 设备 busid（如 "1-1"），devlist/attach 用它标识
     * @param vendor_id 厂商 ID
     * @param product_id 产品 ID
     * @param interfaces 设备接口列表
     * @param bus_num 总线编号（默认 1）
     * @param dev_num 设备编号（默认 1）
     * @param device_class 设备级类标识（默认 0 = 在接口级定义；IAD 复合设备如
     *        CDC 需设 0x02）
     * @param path 设备路径（devlist 显示用）；默认空 = "/usbipdcpp/<busid>"
     * @param speed 设备速度（默认 Full）
     * @param device_bcd 设备版本号（BCD，默认 1.0）
     * @param device_subclass / device_protocol 设备级子类/协议（默认 0）
     * @param configuration_value / num_configurations 配置序号与配置数（默认 1）
     */
    static std::shared_ptr<UsbDevice> make(std::string busid, std::uint16_t vendor_id, std::uint16_t product_id,
                                           std::vector<UsbInterface> interfaces,
                                           std::uint32_t bus_num = 1, std::uint32_t dev_num = 1,
                                           std::uint8_t device_class = 0,
                                           std::filesystem::path path = {},
                                           UsbSpeed speed = UsbSpeed::Full,
                                           Version device_bcd = Version{0, 1, 0},
                                           std::uint8_t device_subclass = 0, std::uint8_t device_protocol = 0,
                                           std::uint8_t configuration_value = 1, std::uint8_t num_configurations = 1) {
        auto device = std::make_shared<UsbDevice>();
        device->path = path.empty() ? std::filesystem::path("/usbipdcpp/" + busid) : path;
        device->busid = std::move(busid);
        device->bus_num = bus_num;
        device->dev_num = dev_num;
        device->speed = static_cast<std::uint32_t>(speed);
        device->vendor_id = vendor_id;
        device->product_id = product_id;
        device->device_bcd = device_bcd;
        device->device_class = device_class;
        device->device_subclass = device_subclass;
        device->device_protocol = device_protocol;
        device->configuration_value = configuration_value;
        device->num_configurations = num_configurations;
        device->interfaces = std::move(interfaces);
        device->ep0_in = UsbEndpoint::get_ep0_in(speed);
        device->ep0_out = UsbEndpoint::get_ep0_out(speed);
        return device;
    }

    std::optional<std::pair<UsbEndpoint, UsbInterface *>> find_ep(std::uint8_t ep);

    bool operator==(const UsbDevice &other) const {
        return path == other.path &&
               busid == other.busid &&
               bus_num == other.bus_num &&
               dev_num == other.dev_num &&
               speed == other.speed &&
               vendor_id == other.vendor_id &&
               product_id == other.product_id &&
               device_bcd == other.device_bcd &&
               device_class == other.device_class &&
               device_subclass == other.device_subclass &&
               device_protocol == other.device_protocol &&
               configuration_value == other.configuration_value &&
               num_configurations == other.num_configurations &&
               interfaces == other.interfaces &&
               ep0_in == other.ep0_in &&
               ep0_out == other.ep0_out;
    }
};
}
