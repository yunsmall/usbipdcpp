#pragma once

// 核心类型与传输契约
#include "usbipdcpp/usbipdcpp_core.h"

// libusb 执行器：把物理设备包装成 UsbDevice，传输无关。
// USB/IP 自带的 LibusbServer 在 usbip_libusb 组件里，需要时单独包含
// "usbipdcpp/transport/usbip/LibusbServer.h" 并链接 usbipdcpp::usbip_libusb。
#include "usbipdcpp/host/libusb/HostDevice.h"
#include "usbipdcpp/host/libusb/LibusbDeviceHandler.h"