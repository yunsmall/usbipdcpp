#pragma once

#include <cstdint>

#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/utils/utils.h"

namespace usbipdcpp::device {

// ==================== USB 类特定控制请求码 ====================
// 视频/音频等各设备类通用（UVC 1.5 §4.2 / UAC 1.0 §5.2.3）
constexpr std::uint8_t RC_UNDEFINED = 0x00;
constexpr std::uint8_t SET_CUR = 0x01;
constexpr std::uint8_t SET_CUR_ALL = 0x11;
constexpr std::uint8_t GET_CUR = 0x81;
constexpr std::uint8_t GET_MIN = 0x82;
constexpr std::uint8_t GET_MAX = 0x83;
constexpr std::uint8_t GET_RES = 0x84;
constexpr std::uint8_t GET_LEN = 0x85; // Video 类命名；Audio 规范中称 GET_MEM
constexpr std::uint8_t GET_INFO = 0x86;
constexpr std::uint8_t GET_DEF = 0x87;

// ==================== USB 类特定描述符类型 ====================
constexpr std::uint8_t CS_INTERFACE = 0x24;
constexpr std::uint8_t CS_ENDPOINT = 0x25;

// ==================== 标准 USB 描述符结构体 ====================
// USB 2.0 规范固定长度描述符。字段布局由规范硬性规定，
// 用 packed 结构体表示并用 static_assert 校验 sizeof 防止字段增删偏离规范。
// append_to 按字段序列化（多字节字段自动转小端），与平台字节序无关。

#pragma pack(push, 1)
/// 设备描述符（USB 2.0 Table 9-8，固定 18 字节）
struct DeviceDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint16_t bcdUSB;
    std::uint8_t bDeviceClass;
    std::uint8_t bDeviceSubClass;
    std::uint8_t bDeviceProtocol;
    std::uint8_t bMaxPacketSize0;
    std::uint16_t idVendor;
    std::uint16_t idProduct;
    std::uint16_t bcdDevice;
    std::uint8_t iManufacturer;
    std::uint8_t iProduct;
    std::uint8_t iSerialNumber;
    std::uint8_t bNumConfigurations;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, bcdUSB, bDeviceClass, bDeviceSubClass, bDeviceProtocol,
                            bMaxPacketSize0, idVendor, idProduct, bcdDevice, iManufacturer, iProduct, iSerialNumber,
                            bNumConfigurations);
    }
};
static_assert(sizeof(DeviceDesc) == 18, "设备描述符固定 18 字节");

/// 配置描述符（USB 2.0 Table 9-10，固定 9 字节）
struct ConfigHeaderDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint16_t wTotalLength;
    std::uint8_t bNumInterfaces;
    std::uint8_t bConfigurationValue;
    std::uint8_t iConfiguration;
    std::uint8_t bmAttributes;
    std::uint8_t bMaxPower;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, wTotalLength, bNumInterfaces, bConfigurationValue,
                            iConfiguration, bmAttributes, bMaxPower);
    }
};
static_assert(sizeof(ConfigHeaderDesc) == 9, "配置描述符固定 9 字节");

/// 接口关联描述符 IAD（USB 2.0 ECN，固定 8 字节）
struct IadDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint8_t bFirstInterface;
    std::uint8_t bInterfaceCount;
    std::uint8_t bFunctionClass;
    std::uint8_t bFunctionSubClass;
    std::uint8_t bFunctionProtocol;
    std::uint8_t iFunction;

    /// 便捷构造：bLength/bDescriptorType/bFirstInterface 自动填（bFirstInterface
    /// 由配置描述符生成逻辑按功能首个接口的 interface_number 回填，声明时不必
    /// 关心接口号；IAD 通过 DeviceHandler::add_interface_association 登记）
    static IadDesc make(std::uint8_t b_interface_count, std::uint8_t b_function_class,
                        std::uint8_t b_function_subclass, std::uint8_t b_function_protocol = 0,
                        std::uint8_t i_function = 0) {
        return IadDesc{0x08, static_cast<std::uint8_t>(DescriptorType::InterfaceAssociation),
                       0, // bFirstInterface：生成时回填
                       b_interface_count, b_function_class, b_function_subclass, b_function_protocol, i_function};
    }

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, bFirstInterface, bInterfaceCount, bFunctionClass,
                            bFunctionSubClass, bFunctionProtocol, iFunction);
    }
};
static_assert(sizeof(IadDesc) == 8, "IAD 描述符固定 8 字节");

/// 接口描述符（USB 2.0 Table 9-12，固定 9 字节）
struct InterfaceDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint8_t bInterfaceNumber;
    std::uint8_t bAlternateSetting;
    std::uint8_t bNumEndpoints;
    std::uint8_t bInterfaceClass;
    std::uint8_t bInterfaceSubClass;
    std::uint8_t bInterfaceProtocol;
    std::uint8_t iInterface;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting, bNumEndpoints,
                            bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface);
    }
};
static_assert(sizeof(InterfaceDesc) == 9, "接口描述符固定 9 字节");

/// 端点描述符（USB 2.0 Table 9-13，固定 7 字节）
/// 注意：audio10.pdf Table 4-20 要求音频 ISO 端点 9 字节（bRefresh/bSynchAddress），
/// 但 usbip-win2 基于 UDE 框架，Udecx.sys 按 7 字节解析端点描述符，9 字节会导致
/// 后续描述符错位、Windows 枚举失败，必须保持 7 字节（勿扩展）
struct EndpointDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint8_t bEndpointAddress;
    std::uint8_t bmAttributes;
    std::uint16_t wMaxPacketSize;
    std::uint8_t bInterval;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, bEndpointAddress, bmAttributes, wMaxPacketSize, bInterval);
    }
};
static_assert(sizeof(EndpointDesc) == 7, "端点描述符固定 7 字节");

/// SuperSpeed Endpoint Companion 描述符（USB 3.0 §9.6.7 Table 9-20，固定 6 字节）。
/// 紧跟在所属端点描述符之后、类特定端点描述符之前，仅 SuperSpeed 配置使用
struct SsEndpointCompanionDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint8_t bMaxBurst;
    std::uint8_t bmAttributes; // bit1-0 = Mult（仅等时端点），其余保留
    std::uint16_t wBytesPerInterval;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, bMaxBurst, bmAttributes, wBytesPerInterval);
    }
};
static_assert(sizeof(SsEndpointCompanionDesc) == 6, "SuperSpeed 端点伴随描述符固定 6 字节");

/// BOS 描述符头（USB 3.0 §9.6.2 Table 9-9，固定 5 字节）
struct BosHeaderDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint16_t wTotalLength;
    std::uint8_t bNumCapabilities;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, wTotalLength, bNumCapabilities);
    }
};
static_assert(sizeof(BosHeaderDesc) == 5, "BOS 头固定 5 字节");

/// USB 2.0 Extension 设备能力描述符（固定 7 字节）
struct BosUsb20ExtCapDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint8_t bDevCapabilityType;
    std::uint32_t bmAttributes;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, bDevCapabilityType, bmAttributes);
    }
};
static_assert(sizeof(BosUsb20ExtCapDesc) == 7, "USB 2.0 Extension 能力描述符固定 7 字节");

/// SuperSpeed 设备能力描述符（USB 3.0 Table 9-13，固定 10 字节）
/// 仅 SuperSpeed 设备的 BOS 需要；USB 2.x 设备不得返回
struct BosSsCapDesc {
    std::uint8_t bLength;
    std::uint8_t bDescriptorType;
    std::uint8_t bDevCapabilityType;
    std::uint8_t bmAttributes;
    std::uint16_t wSpeedsSupported;
    std::uint8_t bFunctionalitySupport;
    std::uint8_t bU1DevExitLat;
    std::uint16_t wU2DevExitLat;

    template<typename Container>
    void append_to(Container &d) const {
        vector_append_to_le(d, bLength, bDescriptorType, bDevCapabilityType, bmAttributes, wSpeedsSupported,
                            bFunctionalitySupport, bU1DevExitLat, wU2DevExitLat);
    }
};
static_assert(sizeof(BosSsCapDesc) == 10, "SuperSpeed 能力描述符固定 10 字节");
#pragma pack(pop)

} // namespace usbipdcpp::device
