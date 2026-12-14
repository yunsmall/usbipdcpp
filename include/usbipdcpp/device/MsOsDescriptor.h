#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/EndpointTypes.h"
#include "usbipdcpp/device/MsOsConstants.h"
#include "usbipdcpp/device/OsDescriptorProvider.h"

namespace usbipdcpp::device {

/**
 * @brief Microsoft OS 1.0 描述符
 *
 * Windows 对 RNDIS 等设备依赖 MS OS 描述符加载内置驱动：字符串索引 0xEE
 * 的签名串 + bMS_VendorCode 厂商请求返回 Compatible ID。没有它，RNDIS 会
 * 被 usbser 误绑成串口。
 */
class MsOsDescriptor {
public:
    /**
     * @brief 构造 MS OS 1.0 描述符
     * @param compatible_id 8 字节内的 ASCII 兼容 ID（如 "RNDIS"；空表示不启用）
     * @param sub_compatible_id 8 字节内的 ASCII 子兼容 ID（如 "5162001"）
     * @param vendor_code 0xEE 签名串里的 bMS_VendorCode
     */
    MsOsDescriptor(std::string compatible_id, std::string sub_compatible_id = {},
                   std::uint8_t vendor_code = MS_OS_DEFAULT_VENDOR_CODE) :
        compatible_id_(std::move(compatible_id)), sub_compatible_id_(std::move(sub_compatible_id)),
        vendor_code_(vendor_code) {
    }

    /**
     * @brief 是否启用 MS OS 描述符响应
     * @return Compatible ID 非空返回 true
     */
    [[nodiscard]] bool enabled() const noexcept {
        return !compatible_id_.empty();
    }

    /**
     * @brief 0xEE 签名串里的厂商请求号
     * @return bMS_VendorCode
     */
    [[nodiscard]] std::uint8_t vendor_code() const noexcept {
        return vendor_code_;
    }

    /**
     * @brief 字符串索引 0xEE 的签名串
     * @param index 字符串索引
     * @param out 输出缓冲
     * @return 完整描述符长度（out 不够时只写前缀）；0 表示不是 MS OS 字符串
     */
    [[nodiscard]] std::size_t special_string(std::uint8_t index, std::span<std::uint8_t> out) const {
        // 只对字符串索引 0xEE 提供 MS OS 签名串（Windows 枚举设备时的标准
        // 探测流程）；签名 "MSFT100" 是 UTF-16LE，末尾跟 bMS_VendorCode，
        // 主机之后用该厂商请求号来取 Compatible ID
        if (index != MS_OS_STRING_INDEX || !enabled()) {
            return 0;
        }
        MsOsStringDesc string{};
        string.b_length = static_cast<std::uint8_t>(sizeof(MsOsStringDesc));
        string.b_descriptor_type = static_cast<std::uint8_t>(DescriptorType::String);
        std::memcpy(string.qw_signature.data(), MS_OS_SIGNATURE_UTF16LE.data(), MS_OS_SIGNATURE_UTF16LE.size());
        string.b_ms_vendor_code = vendor_code_;
        string.b_pad = 0;
        const auto length = std::min(out.size(), sizeof(string));
        if (length != 0) {
            std::memcpy(out.data(), &string, length);
        }
        return sizeof(string);
    }

    /**
     * @brief 处理 Compatible ID 厂商请求
     * @param setup 控制请求
     * @param in_buffer IN 数据缓冲
     * @param result 输出控制结果
     * @return true 表示已处理（result 有效）
     */
    [[nodiscard]] bool control(const SetupPacket &setup, std::span<std::uint8_t> in_buffer,
                               ControlResult &result) const {
        constexpr std::uint8_t compat_request_type =
                static_cast<std::uint8_t>(RequestType::Vendor) |
                static_cast<std::uint8_t>(RequestRecipient::Device) | 0x80u;
        // MS OS 1.0 Compatible ID 请求：Vendor|Device|IN(0xC0) + bMS_VendorCode +
        // wIndex=0x0004 + wValue 低字节 0（对齐内核 composite.c 的 os_desc
        // 分发：w_value & 0xff == 0 是 Compatible ID，1 是 Extended Properties）
        if (!enabled() || setup.request_type != compat_request_type || setup.request != vendor_code_ ||
            setup.index != MS_OS_COMPAT_ID_WINDEX || (setup.value & 0xFF) != 0) {
            return false;
        }
        // 响应 40 字节 = 16 字节头 + 24 字节功能节（对齐 composite.c
        // fill_ext_compat：dwLength=40、bcdVersion=0x0100、bCount=1、
        // 功能节 reserved1=0x01、接口号 0）。Windows 按此节的
        // CompatibleID 加载对应内置驱动（RNDIS → rndismp）
        MsOsCompatIdHeader header{40, 0x0100, MS_OS_COMPAT_ID_WINDEX, 1, {0, 0, 0, 0, 0, 0, 0}};
        MsOsCompatIdSection section{};
        section.b_first_interface = 0;
        section.reserved1 = 0x01;
        // SubCompatibleID：Windows 的驱动匹配可能依赖它（如 rndismp 按
        // MS_SUBCOMP_5162001 匹配，见 rndiscmp.inf），空值导致匹配失败
        std::memcpy(section.compatible_id.data(), compatible_id_.data(),
                    std::min<std::size_t>(compatible_id_.size(), sizeof(section.compatible_id)));
        std::memcpy(section.sub_compatible_id.data(), sub_compatible_id_.data(),
                    std::min<std::size_t>(sub_compatible_id_.size(), sizeof(section.sub_compatible_id)));
        std::uint8_t descriptor[sizeof(header) + sizeof(section)];
        std::memcpy(descriptor, &header, sizeof(header));
        std::memcpy(descriptor + sizeof(header), &section, sizeof(section));
        const auto length = std::min(in_buffer.size(), sizeof(descriptor));
        if (length != 0) {
            std::memcpy(in_buffer.data(), descriptor, length);
        }
        result = ControlResult::data_in(length);
        return true;
    }

private:
    std::string compatible_id_;
    std::string sub_compatible_id_;
    std::uint8_t vendor_code_ = MS_OS_DEFAULT_VENDOR_CODE;
};

/**
 * @brief MS OS 描述符提供者
 *
 * 把 MsOsDescriptor 接到通用的 OsDescriptorProvider 接口上；DeviceHandler 不再
 * 特判 Microsoft 的字符串索引和厂商请求。
 */
class USBIPDCPP_DEVICE_API MsOsDescriptorProvider final : public OsDescriptorProvider {
public:
    explicit MsOsDescriptorProvider(MsOsDescriptor descriptor) : descriptor_(std::move(descriptor)) {
    }

    [[nodiscard]] bool claims_special_string(std::uint8_t index) const override {
        return descriptor_.enabled() && index == MS_OS_STRING_INDEX;
    }

    [[nodiscard]] std::size_t special_string(std::uint8_t index,
                                             std::span<std::uint8_t> out) const override {
        return descriptor_.special_string(index, out);
    }

    [[nodiscard]] bool claims_control(const SetupPacket &setup) const override {
        constexpr std::uint8_t compat_request_type =
                static_cast<std::uint8_t>(RequestType::Vendor) |
                static_cast<std::uint8_t>(RequestRecipient::Device) | 0x80u;
        return descriptor_.enabled() && setup.request_type == compat_request_type &&
               setup.request == descriptor_.vendor_code() && setup.index == MS_OS_COMPAT_ID_WINDEX &&
               (setup.value & 0xFF) == 0;
    }

    [[nodiscard]] bool control(const SetupPacket &setup, std::span<std::uint8_t> in_buffer,
                               ControlResult &result) const override {
        return descriptor_.control(setup, in_buffer, result);
    }

    [[nodiscard]] const MsOsDescriptor &descriptor() const noexcept {
        return descriptor_;
    }

private:
    MsOsDescriptor descriptor_;
};

} // namespace usbipdcpp::device
