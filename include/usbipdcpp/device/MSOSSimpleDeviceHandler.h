#pragma once

#include <optional>
#include <string>

#include "usbipdcpp/device/MsOsConstants.h"
#include "usbipdcpp/device/MsOsDescriptor.h"
#include "usbipdcpp/device/SimpleDeviceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief 支持 Microsoft OS 1.0 描述符的简单设备处理器（兼容旧版配置 API）
 *
 * Windows 对部分设备类（如 RNDIS 网卡）依赖 MS OS 描述符加载内置驱动：
 * 探测字符串索引 0xEE（"MSFT100" 签名串）成功后，再用 bMS_VendorCode 请求
 * Compatible ID 特征描述符，按 Compatible ID 绑定对应驱动——没有它，RNDIS
 * 设备会被 usbser 误绑成串口（实测出现 COM 口而非网卡）。对齐内核 gadget
 * 的 configfs os_desc 支持（composite.c 的 usb_os_string / fill_ext_compat）。
 *
 * 默认不设置 Compatible ID = 不提供 MS OS 描述符（行为同 SimpleDeviceHandler）。
 * 旧版通过 set_ms_os_compatible_id()/set_ms_os_sub_compatible_id()/
 * set_ms_os_vendor_code() 配置，内部用 MsOsDescriptor 表达同样的数据，
 * 本类只做 setter/getter 的转发。
 */
class USBIPDCPP_DEVICE_API MSOSSimpleDeviceHandler : public SimpleDeviceHandler {
public:
    using SimpleDeviceHandler::SimpleDeviceHandler;

    /**
     * @brief 设置 MS OS 1.0 Compatible ID（如 "RNDIS"），启用 MS OS 描述符响应
     * @param compatible_id 8 字节内的 ASCII 兼容 ID（短则补 0）
     */
    void set_ms_os_compatible_id(std::string compatible_id) {
        ms_os_compatible_id_ = std::move(compatible_id);
        apply_ms_os_descriptor();
    }

    /**
     * @brief 设置 MS OS 1.0 SubCompatibleID（如 RNDIS 的 "5162001"）
     *
     * Windows 的 rndismp 驱动按 `USB\MS_COMP_RNDIS&MS_SUBCOMP_5162001` 匹配
     * （rndiscmp.inf）——SubCompatibleID 为空则匹配失败，设备退回 usbser。
     * 真实 RNDIS 设备（安卓手机等）响应里都带 "5162001"，须对齐。
     * @param sub_compatible_id 8 字节内的 ASCII 子兼容 ID（短则补 0）
     */
    void set_ms_os_sub_compatible_id(std::string sub_compatible_id) {
        ms_os_sub_compatible_id_ = std::move(sub_compatible_id);
        apply_ms_os_descriptor();
    }

    /**
     * @brief 当前配置的 Compatible ID
     * @return Compatible ID；空表示未启用 MS OS 描述符
     */
    [[nodiscard]] const std::string &get_ms_os_compatible_id() const {
        return ms_os_compatible_id_;
    }

    /**
     * @brief 当前配置的 SubCompatibleID
     * @return SubCompatibleID
     */
    [[nodiscard]] const std::string &get_ms_os_sub_compatible_id() const {
        return ms_os_sub_compatible_id_;
    }

    /**
     * @brief 设置 MS OS 描述符请求号（0xEE 签名串里的 bMS_VendorCode）
     *
     * 默认 0x01，对齐内核 configfs 惯例。须在连接前设置。
     * @param vendor_code 厂商请求号
     */
    void set_ms_os_vendor_code(std::uint8_t vendor_code) {
        ms_os_vendor_code_ = vendor_code;
        apply_ms_os_descriptor();
    }

    /**
     * @brief 当前 MS OS 描述符请求号
     * @return bMS_VendorCode
     */
    [[nodiscard]] std::uint8_t get_ms_os_vendor_code() const {
        return ms_os_vendor_code_;
    }

private:
    void apply_ms_os_descriptor() {
        set_ms_os_descriptor(
                MsOsDescriptor{ms_os_compatible_id_, ms_os_sub_compatible_id_, ms_os_vendor_code_});
    }

    std::string ms_os_compatible_id_;
    std::string ms_os_sub_compatible_id_;
    std::uint8_t ms_os_vendor_code_ = MS_OS_DEFAULT_VENDOR_CODE;
};

} // namespace usbipdcpp::device
