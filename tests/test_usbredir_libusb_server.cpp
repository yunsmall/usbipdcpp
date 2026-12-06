// usbredir::LibusbServer 的参数校验与生命周期：
// 没设备不能启动、不存在的 busid/负 fd 必须安全失败、stop 幂等。

#include <gtest/gtest.h>

#include <libusb.h>

#include "usbipdcpp/transport/usbredir/LibusbServer.h"

using namespace usbipdcpp;
using namespace usbipdcpp::libusb;
using namespace usbipdcpp::usbredir;

namespace {
class LibusbInitGuard {
public:
    LibusbInitGuard() : ok(libusb_init(nullptr) == 0) {
    }
    ~LibusbInitGuard() {
        if (ok) {
            libusb_exit(nullptr);
        }
    }
    [[nodiscard]] bool initialized() const {
        return ok;
    }

private:
    bool ok;
};
} // namespace

TEST(TestUsbredirLibusbServer, StartWithoutDeviceFails) {
    LibusbServer server;
    auto ec = server.start({asio::ip::tcp::v4(), 0});
    EXPECT_TRUE(ec);
    EXPECT_FALSE(server.is_running());
}

TEST(TestUsbredirLibusbServer, UnknownBusidIsRejected) {
    LibusbInitGuard guard;
    if (!guard.initialized()) {
        GTEST_SKIP() << "libusb_init 失败，跳过";
    }
    LibusbServer server;
    HostDeviceError err = HostDeviceError::None;
    EXPECT_FALSE(server.set_device_by_busid("9999-999", err));
    EXPECT_EQ(err, HostDeviceError::InvalidDevice);
    EXPECT_FALSE(server.is_running());
}

TEST(TestUsbredirLibusbServer, NegativeFdIsRejected) {
    LibusbServer server;
    HostDeviceError err = HostDeviceError::None;
    EXPECT_FALSE(server.set_device_by_fd(-1, err));
    EXPECT_EQ(err, HostDeviceError::InvalidDevice);
}

TEST(TestUsbredirLibusbServer, StopIsIdempotent) {
    LibusbServer server;
    server.stop();
    server.stop();
    EXPECT_FALSE(server.is_running());
}
