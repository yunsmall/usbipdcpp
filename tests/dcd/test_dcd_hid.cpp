// HID 键盘在 DCD 传输层上的集成测试：端点事件直接进入 DeviceHandler，
// 键盘 handler 的报告由 DCD 从端点缓冲发出。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

struct DcdKeyboardFixture {
    UsbDevice device = *UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)});
    KeyboardHandler keyboard{device.interfaces[0]};
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers{test_support::non_owning(keyboard)};
    DeviceHandler core{device};
    MockDcd ops;
    dcd::DcdBackend backend{core, ops};

    DcdKeyboardFixture() {
        core.bind_interface(0, handlers[0]);
        EXPECT_FALSE(core.setup_interface_handlers());
        error_code ec;
        backend.start(ec);
        EXPECT_FALSE(ec);
        post_setup(SetupPacket{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        });
        ops.xfers.clear();
    }

    ~DcdKeyboardFixture() {
        backend.stop();
    }

    void post_setup(const SetupPacket &setup) {
        const auto bytes = setup.to_bytes();
        backend.post_setup(bytes.data());
        backend.poll();
    }
};

} // namespace

TEST(TestDcdHid, KeyboardInUsesHandlerOwnedData) {
    DcdKeyboardFixture f;
    f.keyboard.press_key(0x04); // KEY_A
    f.backend.poll();

    const auto index = find_last_xfer(f.ops, 0x81);
    ASSERT_NE(index, std::string::npos);
    const auto &report = f.ops.xfers[index].data;
    ASSERT_GE(report.size(), 4u);
    EXPECT_EQ(report[0], KeyboardHandler::REPORT_ID_KEYBOARD);
    EXPECT_EQ(report[1], 0x00);
    EXPECT_EQ(report[3], 0x04);

    // 取走一帧后没有新状态：端点不再挂缓冲（硬件 NAK）
    f.backend.post_xfer_complete(0x81, static_cast<std::uint16_t>(report.size()), 0);
    f.backend.poll();
    EXPECT_EQ(count_xfers(f.ops, 0x81), 1u);
}
