#pragma once

// 测试里接口 handler 通常作为栈对象存在，设备级 handler 只借用不接管。
// 用带空删除器的 shared_ptr 表达借用，避免测试被迫改成堆分配。

#include <memory>

#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device::test_support {

inline std::shared_ptr<VirtualInterfaceHandler> non_owning(VirtualInterfaceHandler &handler) {
    return std::shared_ptr<VirtualInterfaceHandler>(&handler, [](VirtualInterfaceHandler *) {});
}

inline std::shared_ptr<DeviceHandler> non_owning(DeviceHandler &handler) {
    return std::shared_ptr<DeviceHandler>(&handler, [](DeviceHandler *) {});
}

} // namespace usbipdcpp::device::test_support
