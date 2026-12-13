// UVC 摄像头在 DCD 传输层上的集成测试：硬件节拍下开流后立即产出第一帧，
// 当前帧传完后按帧间隔回空包等待。

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/functions/UvcCameraFunction.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

void post_setup(dcd::DcdBackend &backend, const SetupPacket &setup) {
    const auto bytes = setup.to_bytes();
    backend.post_setup(bytes.data());
    backend.poll();
}

} // namespace

TEST(TestDcdUvc, CameraIsoInUsesHardwarePacing) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5681)
                         .set_speed(UsbSpeed::High)
                         .add(make_uvc_camera_function(std::make_unique<ColorBarSource>(320, 240, 15)))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(build.device->handler);
    ASSERT_NE(bridge, nullptr);
    auto core = std::dynamic_pointer_cast<DeviceHandler>(bridge->device_handler());
    ASSERT_NE(core, nullptr);

    MockDcd ops;
    dcd::DcdBackend backend(*core, ops);
    ops.backend = &backend;
    error_code ec;
    backend.start(ec);
    ASSERT_FALSE(ec);

    post_setup(backend, SetupPacket{
                                .request_type = 0x00,
                                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                                .value = 1,
                                .index = 0,
                                .length = 0,
                        });

    // VS_COMMIT_CONTROL：空 payload 走短包容错，沿用默认探测参数完成提交
    post_setup(backend, SetupPacket{
                                .request_type = 0x21,
                                .request = 0x01, // SET_CUR
                                .value = static_cast<std::uint16_t>(VS_COMMIT_CONTROL << 8),
                                .index = 1,
                                .length = 0,
                        });
    post_setup(backend, SetupPacket{
                                .request_type = 0x01,
                                .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
                                .value = 1,
                                .index = 1,
                                .length = 0,
                        });

    // 端点使能早于 on_alt_setting：开流后的第一笔 IN 可能先回空包，完成它
    // 之后才是第一帧
    bool saw_data = false;
    for (int i = 0; i < 4; ++i) {
        const auto index = find_last_xfer(ops, 0x81);
        ASSERT_NE(index, std::string::npos);
        if (ops.xfers[index].length != 0) {
            saw_data = true;
            EXPECT_EQ(ops.xfers[index].kind, XferKind::Data);
            break;
        }
        backend.post_xfer_complete(0x81, 0, 0);
        backend.poll();
    }
    ASSERT_TRUE(saw_data);

    // 连续完成帧传输，直到当前帧传完、帧间隔未到：UVC 会挂 0 字节空包等待
    bool saw_empty = false;
    for (int i = 0; i < 2000 && !saw_empty; ++i) {
        const auto index = find_last_xfer(ops, 0x81);
        ASSERT_NE(index, std::string::npos);
        const auto length = ops.xfers[index].length;
        if (length == 0) {
            saw_empty = true;
            // 等时端点没有 ZLP 概念：0 字节就是本帧的零长度数据包
            EXPECT_EQ(ops.xfers[index].kind, XferKind::Data);
            break;
        }
        backend.post_xfer_complete(0x81, length, 0);
        backend.poll();
    }

    EXPECT_TRUE(saw_empty);
    EXPECT_FALSE(backend.stop_requested());
    backend.stop();
}
