// HID 键盘在 DCD 传输层上的集成测试：键盘 handler 直接写 transfer 内部缓冲，
// DCD 必须按 handler 写好的数据发出中断 IN 报告。

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "dcd_test_utils.h"
#include "dcd_virtual_device_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

/**
 * @brief 构造 DCD 上使用的 HID 键盘（Full speed，interrupt IN 0x81）
 * @param out_keyboard 返回绑定后的键盘 handler
 * @return 设备对象
 */
std::shared_ptr<UsbDevice> make_dcd_keyboard_device(KeyboardHandler **out_keyboard) {
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
                    .interface_subclass = 0x01,
                    .interface_protocol = 0x01,
                    .endpoints = {{
                            UsbEndpoint{.address = 0x81, .attributes = 0x03, .max_packet_size = 16, .interval = 10},
                    }},
            },
    };
    auto device = std::make_shared<UsbDevice>(UsbDevice{
            .path = "/test/dcd_keyboard",
            .busid = "1-1",
            .bus_num = 1,
            .dev_num = 1,
            .speed = static_cast<std::uint32_t>(UsbSpeed::Full),
            .vendor_id = 0x1234,
            .product_id = 0x5678,
            .device_bcd = 0x0100,
            .device_class = 0x00,
            .device_subclass = 0x00,
            .device_protocol = 0x00,
            .configuration_value = 1,
            .num_configurations = 1,
            .interfaces = interfaces,
            .ep0_in = UsbEndpoint::get_ep0_in(UsbSpeed::Full),
            .ep0_out = UsbEndpoint::get_ep0_out(UsbSpeed::Full),
    });
    auto handler = device->with_handler<SimpleVirtualDeviceHandler>();
    auto keyboard = handler->bind_interface<KeyboardHandler>(0);
    (void) handler->setup_interface_handlers();
    *out_keyboard = keyboard.get();
    return device;
}

} // namespace

TEST(TestDcdHid, KeyboardInUsesHandlerOwnedData) {
    KeyboardHandler *keyboard = nullptr;
    auto device = make_dcd_keyboard_device(&keyboard);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    configure(gadget);
    keyboard->press_key(0x04); // KEY_A

    // 键盘的发送线程异步产出报告；DCD 把数据挂到已预挂的中断 IN 上需要
    // 轮询推进，给线程调度留出时间
    std::size_t report_index = std::string::npos;
    for (int i = 0; i < 500 && report_index == std::string::npos; ++i) {
        gadget.poll();
        const auto it = std::find_if(ops.xfers.begin(), ops.xfers.end(),
                                     [](const MockDcd::Xfer &xfer) {
                                         return xfer.address == 0x81 && xfer.length >= 4 &&
                                                xfer.data[0] == KeyboardHandler::REPORT_ID_KEYBOARD &&
                                                xfer.data[3] == 0x04;
                                     });
        if (it != ops.xfers.end()) {
            report_index = static_cast<std::size_t>(it - ops.xfers.begin());
        }
        else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // HID handler 直接写 GenericTransfer::data；DCD 必须从 transfer 内部缓冲
    // 取数据，否则会发出端点缓冲里的旧内容
    ASSERT_NE(report_index, std::string::npos);
    const auto &report = ops.xfers[report_index].data;
    EXPECT_EQ(report[0], KeyboardHandler::REPORT_ID_KEYBOARD);
    EXPECT_EQ(report[1], 0x00);
    EXPECT_EQ(report[3], 0x04);
    gadget.stop();
}
