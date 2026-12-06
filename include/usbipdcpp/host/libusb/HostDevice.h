#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include <libusb-1.0/libusb.h>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/host/libusb/LibusbDeviceHandlerConfig.h"

namespace usbipdcpp::libusb {

/**
 * @brief 把本机物理设备包装成 UsbDevice 时的选项
 *
 * 与传输无关：包装结果可以交给 USB/IP、usbredir、raw-gadget 或 loopback
 * 任意一种传输导出。过滤规则只在创建阶段使用。
 */
struct USBIPDCPP_LIBUSB_API HostDeviceOptions {
    /// 跳过 hub 设备（bDeviceClass == 0x09）
    bool skip_hub = true;
    /// 自定义过滤器：返回 true 表示跳过该设备
    std::function<bool(libusb_device *, const libusb_device_descriptor &)> filter;
    /// LibusbDeviceHandler 的行为配置
    LibusbDeviceHandlerConfig handler_config;
};

/// make_host_device 的失败原因
enum class HostDeviceError {
    None,
    NotFound,         ///< 按 busid 查找时设备不存在（make_host_device 不会返回）
    InvalidDevice,    ///< 空设备指针或非法 fd
    OpenFailed,       ///< libusb_wrap_sys_device 失败（fd 模式）
    DescriptorFailed, ///< 读取设备描述符失败
    ConfigFailed,     ///< 读取当前配置描述符失败
    HubFiltered,      ///< skip_hub 过滤
    Filtered          ///< 用户过滤器跳过
};

/**
 * @brief 把物理设备包装成 UsbDevice + LibusbDeviceHandler
 *
 * 读取设备描述符和当前配置，构建完整的 UsbDevice 模型（接口、端点、EP0、
 * 速度、VID/PID 等），并挂上 LibusbDeviceHandler。返回的设备可以直接交给
 * 任意传输：
 * - `usbip::Server::add_device`
 * - `usbredir::Server::set_device`
 * - `raw_gadget::Gadget`
 * - `loopback::Connection`
 *
 * @note LibusbDeviceHandler 只提交传输，完成回调必须由 libusb 事件循环派发。
 *       USB/IP 的 LibusbServer 自带一条事件线程；其他传输要么使用
 *       usbredir::LibusbServer（内部处理），要么调用方自己跑
 *       libusb_handle_events，否则传输永远不会完成。
 *
 * @param dev libusb 设备。无论成功失败，本函数都会接管并释放这个引用
 *            （调用方不要再次 unref）
 * @param options 过滤与 handler 配置
 * @param err 失败原因；成功时为 None
 * @return 包装好的设备；失败返回 nullptr
 */
USBIPDCPP_LIBUSB_API std::shared_ptr<UsbDevice> make_host_device(
        libusb_device *dev, const HostDeviceOptions &options, HostDeviceError &err);

/**
 * @brief Android termux-usb 的 fd 版本
 *
 * 通过 libusb_wrap_sys_device 临时读取设备信息；之后每次客户端连接时由
 * LibusbDeviceHandler 重新 wrap。fd 的所有权仍归调用方，且必须比设备活得久。
 *
 * @param fd 已打开的设备 fd
 * @param config handler 行为配置
 * @param err 失败原因；成功时为 None
 * @return 包装好的设备；失败返回 nullptr
 */
USBIPDCPP_LIBUSB_API std::shared_ptr<UsbDevice> make_host_device_from_fd(
        intptr_t fd, const LibusbDeviceHandlerConfig &config, HostDeviceError &err);

/**
 * @brief 按 busid（如 "1-2.3"）查找本机设备
 * @return 找到时返回持有引用的设备，调用方需要 libusb_unref_device（或交给
 *         make_host_device 接管）；找不到返回 nullptr
 */
USBIPDCPP_LIBUSB_API libusb_device *find_by_busid(const std::string &busid);

/**
 * @brief 读取设备的厂商名和产品名（失败返回 "Unknown ..."）
 * @warning 内部会 libusb_open（阻塞 I/O），不要在 libusb 事件线程里调用
 */
USBIPDCPP_LIBUSB_API std::pair<std::string, std::string> get_device_names(libusb_device *device);

} // namespace usbipdcpp::libusb
