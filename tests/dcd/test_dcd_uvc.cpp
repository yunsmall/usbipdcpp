// UVC 摄像头在 DCD 传输层上的集成测试：硬件节拍下开流后立即产出第一帧，
// 当前帧传完后按帧间隔回空包等待。

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>

#include "dcd_test_utils.h"
#include "dcd_virtual_device_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/UvcCameraFunction.h"
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

TEST(TestDcdUvc, CameraIsoInUsesHardwarePacing) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5681)
                         .set_speed(UsbSpeed::High)
                         .add(make_uvc_camera_function(std::make_unique<ColorBarSource>(320, 240, 15)))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    auto device = build.device;
    auto *device_handler = dynamic_cast<VirtualDeviceHandler *>(device->handler.get());
    ASSERT_NE(device_handler, nullptr);

    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    EXPECT_EQ(device_handler->get_iso_pacer().pacing(), IsoPacing::Hardware);

    configure(gadget);

    // VS_COMMIT_CONTROL：空 payload 走短包容错，沿用默认探测参数完成提交
    SetupPacket commit{
            .request_type = 0x21, // Class | Interface | host-to-device
            .request = 0x01,      // SET_CUR
            .value = static_cast<std::uint16_t>(VS_COMMIT_CONTROL << 8),
            .index = 1,
            .length = 0,
    };
    auto setup_bytes = commit.to_bytes();
    gadget.post_setup(setup_bytes.data());
    gadget.poll();

    select_alt(gadget, 1, 1);

    // 开流后第一帧立即产出：硬件节拍下不等待软件延迟
    const auto first = find_last_xfer(ops, 0x81);
    ASSERT_NE(first, std::string::npos);
    EXPECT_GT(ops.xfers[first].length, 0);
    EXPECT_EQ(ops.xfers[first].kind, XferKind::Data);

    // 连续完成帧传输，直到当前帧传完、帧间隔未到：UVC 会回 0 字节空包等待
    bool saw_empty = false;
    for (int i = 0; i < 2000 && !saw_empty; ++i) {
        const auto index = find_last_xfer(ops, 0x81);
        ASSERT_NE(index, std::string::npos);
        const auto length = ops.xfers[index].length;
        if (length == 0) {
            saw_empty = true;
            EXPECT_EQ(ops.xfers[index].kind, XferKind::Data);
            break;
        }
        gadget.post_xfer_complete(0x81, length, 0);
        gadget.poll();
    }

    EXPECT_TRUE(saw_empty);
    EXPECT_FALSE(gadget.stop_requested());
}
