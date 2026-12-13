//  键盘通过 URB 桥的集成测试：模拟 USB/IP 的 CMD_SUBMIT → 端点回调 → 完成。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <vector>

#include "test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

class CollectingResponder final : public TransferResponder {
public:
    void submit(TransferCompletion &&completion) override {
        std::lock_guard lock(mutex_);
        completions_.push_back(std::move(completion));
    }

    void stop_transfer() override {
    }

    std::vector<TransferCompletion> take() {
        std::lock_guard lock(mutex_);
        return std::move(completions_);
    }

private:
    std::mutex mutex_;
    std::vector<TransferCompletion> completions_;
};

struct KeyboardUrbFixture {
    UsbDevice device = *UsbDevice::make("1-1", 0x1234, 0x5678,
                                        {KeyboardHandler::make_interface(0x81)});
    KeyboardHandler keyboard{device.interfaces[0]};
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers{test_support::non_owning(keyboard)};
    DeviceHandler core{device};
    CollectingResponder responder;
    VirtualDeviceUrbBridge bridge{device, test_support::non_owning(core)};

    UsbEndpoint in_ep{.address = 0x81,
                      .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                      .max_packet_size = 16,
                      .interval = 10};
    UsbEndpoint ep0_in{.address = 0x80,
                       .attributes = static_cast<std::uint8_t>(EndpointAttributes::Control),
                       .max_packet_size = 64,
                       .interval = 0};

    KeyboardUrbFixture() {
        core.bind_interface(0, handlers[0]);
        EXPECT_FALSE(core.setup_interface_handlers());
        error_code ec;
        bridge.start(responder, IsoPacing::Software, ec);
        EXPECT_FALSE(ec);
        SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }

    void submit(std::uint32_t seqnum, std::uint8_t ep_num, std::uint32_t direction,
                std::uint32_t length, const SetupPacket &setup = {}, const data_type &out = {}) {
        error_code ec;
        const auto endpoint = direction == UsbIpDirection::In
                                      ? (ep_num == 0 ? ep0_in : in_ep)
                                      : UsbEndpoint{.address = ep_num,
                                                    .attributes = static_cast<std::uint8_t>(
                                                            EndpointAttributes::Control),
                                                    .max_packet_size = 64,
                                                    .interval = 0};
        deliver_urb(&bridge, make_cmd_submit(seqnum, ep_num, direction, length, setup, out), endpoint, ec);
        EXPECT_FALSE(ec);
    }
};

std::vector<std::uint8_t> completion_data(TransferCompletion &completion) {
    if (!completion.transfer) {
        return {};
    }
    auto *op = completion.transfer.get_operator();
    if (op == nullptr) {
        return {};
    }
    const auto buffer = op->transfer_buffer(completion.transfer.get());
    const auto length = std::min<std::size_t>(completion.actual_length, buffer.size());
    std::vector<std::uint8_t> data(length);
    std::copy_n(reinterpret_cast<const std::uint8_t *>(buffer.data()), length, data.begin());
    return data;
}

} // namespace

TEST(KeyboardUrb, KeyPressCompletesPendingInUrb) {
    KeyboardUrbFixture f;
    f.submit(1, 0x01, UsbIpDirection::In, 16);
    EXPECT_TRUE(f.responder.take().empty());

    f.keyboard.press_key(0x04);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 1u);
    EXPECT_EQ(completions[0].actual_length, 9u);
    auto data = completion_data(completions[0]);
    ASSERT_EQ(data.size(), 9u);
    EXPECT_EQ(data[0], KeyboardHandler::REPORT_ID_KEYBOARD);
    EXPECT_EQ(data[3], 0x04);
}

TEST(KeyboardUrb, TwoParkedUrbsCompleteInOrder) {
    KeyboardUrbFixture f;
    f.submit(1, 0x01, UsbIpDirection::In, 16);
    f.submit(2, 0x01, UsbIpDirection::In, 16);
    EXPECT_TRUE(f.responder.take().empty());

    f.keyboard.press_key(0x04);
    auto first = f.responder.take();
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0].id, 1u);
    EXPECT_EQ(completion_data(first[0])[3], 0x04);

    f.keyboard.release_all();
    auto second = f.responder.take();
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second[0].id, 2u);
    auto data = completion_data(second[0]);
    EXPECT_EQ(data[3], 0);
}

TEST(KeyboardUrb, ControlGetDescriptorDevice) {
    KeyboardUrbFixture f;
    SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::Device) << 8),
            .index = 0,
            .length = 64,
    };
    f.submit(10, 0x00, UsbIpDirection::In, 64, setup);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 18u);
    auto data = completion_data(completions[0]);
    ASSERT_EQ(data.size(), 18u);
    EXPECT_EQ(data[1], static_cast<std::uint8_t>(DescriptorType::Device));
}

TEST(KeyboardUrb, BootProtocolControlAffectsReportSize) {
    KeyboardUrbFixture f;
    const SetupPacket set_protocol{
            .request_type = 0x21,
            .request = 0x0B,
            .value = 0, // boot
            .index = 0,
            .length = 0,
    };
    f.submit(11, 0x00, UsbIpDirection::Out, 0, set_protocol);
    EXPECT_EQ(f.responder.take().size(), 1u);

    f.submit(12, 0x01, UsbIpDirection::In, 16);
    f.keyboard.press_key(0x04);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 8u);
    EXPECT_EQ(completion_data(completions[0])[2], 0x04);
}

TEST(KeyboardUrb, CancelParkedUrb) {
    KeyboardUrbFixture f;
    f.submit(13, 0x01, UsbIpDirection::In, 16);
    EXPECT_EQ(f.bridge.cancel_transfer(13, 0), CancelResult::Cancelled);
    f.keyboard.press_key(0x04);
    EXPECT_TRUE(f.responder.take().empty());
}
