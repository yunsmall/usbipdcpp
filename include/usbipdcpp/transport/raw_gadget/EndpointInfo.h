#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/type.h"

namespace usbipdcpp::raw_gadget {

/**
 * @brief UDC 端点能力（对应内核 struct usb_ep_caps）
 */
struct EndpointCaps {
    bool control = false;
    bool isochronous = false;
    bool bulk = false;
    bool interrupt = false;
    bool in = false;
    bool out = false;
};

/**
 * @brief 一个 UDC 端点（USB_RAW_IOCTL_EPS_INFO 的宿主表示）
 */
struct USBIPDCPP_RAW_GADGET_API EndpointInfo {
    /// UDC 端点名（如 "ep5in-int"），仅用于诊断
    std::string name;
    /// 端点号（不含方向位）；address_is_assignable 为 true 时无意义
    std::uint8_t number = 0;
    EndpointCaps caps;
    std::uint16_t max_packet_limit = 0;
    std::uint16_t max_streams = 0;
    /// UDC 允许把该端点分配成任意编号（内核 USB_RAW_EP_ADDR_ANY）
    bool address_is_assignable = false;

    /**
     * @brief 该端点能否承载指定端点（类型/方向/包长）
     * @param type 传输类型
     * @param in true = IN（设备→主机）
     * @param max_packet 设备声明的 wMaxPacketSize
     * @return 能满足返回 true
     */
    [[nodiscard]] bool supports(EndpointAttributes type, bool in, std::uint16_t max_packet) const;
};

/// UDC 定位参数，对应 USB_RAW_IOCTL_INIT
struct UdcOptions {
    /// UDC 驱动名，如 "dummy_udc"；内核当前只保存不使用
    std::string driver_name = "dummy_udc";
    /// /sys/class/udc 下的 UDC 名，如 "dummy_udc.0"
    std::string udc_name = "dummy_udc.0";
};

/**
 * @brief 查询本机某个 UDC 的端点能力
 *
 * 临时打开 /dev/raw-gadget、INIT、RUN、查 EPS_INFO，然后关闭（关闭即解绑）。
 * 在创建设备模型之前调用：按返回的端点挑地址（见 EndpointPool），让描述符
 * 里的端点地址与 UDC 实际端点一致。固定编号的 UDC（如 dummy_hcd）必须这么做，
 * 否则 EP_ENABLE 找不到匹配的端点，设备枚举不了。
 * @param options UDC 定位
 * @param speed 临时 INIT 用的速度（只影响这次绑定，不影响查询结果）
 * @param ec 打开/绑定失败的错误码
 * @return 除 EP0 外的 UDC 端点列表
 */
USBIPDCPP_RAW_GADGET_API std::vector<EndpointInfo> query_endpoints(const UdcOptions &options, UsbSpeed speed,
                                                                   error_code &ec);

/**
 * @brief 从 UDC 端点列表里分配设备端点地址
 *
 * 固定编号的端点用原编号；可任意编号的端点从 1..15 里挑一个未占用的编号。
 * 分配结果带方向位，可直接传给各设备构造函数（如
 * KeyboardHandler::make_interface 的 in_ep 参数）。
 *
 * 同一个编号不会被分配给两个端点（IN/OUT 方向也按独立编号处理），
 * 对不支持同号双向端点对的 UDC 也一样安全。
 */
class USBIPDCPP_RAW_GADGET_API EndpointPool {
public:
    explicit EndpointPool(std::vector<EndpointInfo> endpoints);

    /**
     * @brief 分配一个能承载指定需求的端点地址
     * @param type 传输类型
     * @param in true = IN（设备→主机）
     * @param max_packet 设备声明的 wMaxPacketSize
     * @return 带方向位的端点地址；没有可用端点返回 nullopt
     */
    [[nodiscard]] std::optional<std::uint8_t> allocate(EndpointAttributes type, bool in,
                                                       std::uint16_t max_packet);

private:
    struct Entry {
        EndpointInfo info;
        bool used = false;
    };

    std::vector<Entry> entries_;
    /// 已分配的端点号位图（bit 0..15；bit0 恒不用，EP0 单独处理）
    std::uint16_t used_numbers_ = 0;
};

} // namespace usbipdcpp::raw_gadget
