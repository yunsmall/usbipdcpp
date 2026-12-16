// 传输无关的物理设备工厂参数校验：非法输入必须返回错误码，
// 不能解引用空指针，也不能把负 fd 交给 libusb_wrap_sys_device。

#include <gtest/gtest.h>

#include <libusb.h>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/host/libusb/HostDevice.h"
#include "usbipdcpp/host/libusb/LibusbUrbExecutor.h"

using namespace usbipdcpp::libusb;

TEST(TestHostDeviceFactory, NullDeviceIsRejected) {
    HostDeviceError err = HostDeviceError::None;
    auto device = make_host_device(nullptr, {}, err);
    EXPECT_EQ(device, nullptr);
    EXPECT_EQ(err, HostDeviceError::InvalidDevice);
}

TEST(TestHostDeviceFactory, NegativeFdIsRejected) {
    HostDeviceError err = HostDeviceError::None;
    auto device = make_host_device_from_fd(-1, {}, err);
    EXPECT_EQ(device, nullptr);
    EXPECT_EQ(err, HostDeviceError::InvalidDevice);
}

TEST(TestHostDeviceFactory, FindUnknownBusidReturnsNull) {
    // 没有 libusb 运行环境（如未装驱动）时枚举会失败，同样应该安全返回空
    if (libusb_init(nullptr) != 0) {
        GTEST_SKIP() << "libusb_init 失败，跳过（需要可用的 libusb 运行环境）";
    }
    EXPECT_EQ(find_by_busid("9999-999"), nullptr);
    libusb_exit(nullptr);
}

TEST(TestLibusbExecutorLifecycle, FdModeRecordsFdAndDisposeIsIdempotent) {
    usbipdcpp::UsbDevice device{};
    LibusbUrbExecutor executor(device, static_cast<intptr_t>(42));

    EXPECT_EQ(executor.wrapped_fd(), 42);
    executor.dispose_host_resources();
    executor.dispose_host_resources();
    // 外部传入的 fd 归调用方所有，dispose 不能把它改掉
    EXPECT_EQ(executor.wrapped_fd(), 42);
}

TEST(TestLibusbExecutorLifecycle, NormalModeWrappedFdIsNegativeOne) {
    usbipdcpp::UsbDevice device{};
    LibusbUrbExecutor executor(device, static_cast<libusb_device *>(nullptr));

    EXPECT_EQ(executor.wrapped_fd(), -1);
    executor.dispose_host_resources();
    executor.dispose_host_resources();
}
