//  设备通过 loopback 传输的端到端测试：真实 URB 入口 + URB 桥 + DeviceHandler。

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/transfer/CompletionData.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/transport/loopback/Connection.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

struct LoopbackFixture {
    std::shared_ptr<UsbDevice> device;
    std::shared_ptr<KeyboardHandler> keyboard;
    loopback::Connection connection;
    std::mutex completion_mutex;
    std::condition_variable completion_cv;
    std::unordered_map<std::uint32_t, TransferCompletion> completions;
    std::uint32_t next_id = 1;

    LoopbackFixture() :
        device(UsbDevice::make("1-1", 0x1234, 0x5679, {KeyboardHandler::make_interface(0x81)})),
        keyboard(setup_device()), connection(device) {
        connection.set_completion_handler([this](TransferCompletion &&completion) {
            {
                std::lock_guard lock(completion_mutex);
                completions.emplace(completion.id, std::move(completion));
            }
            completion_cv.notify_all();
        });
        error_code ec;
        connection.start(ec);
        EXPECT_FALSE(ec);

        // 主机枚举的 SET_CONFIGURATION：没有它数据端点不会启用
        TransferRequest set_config{};
        set_config.id = next_id++;
        set_config.endpoint = 0x00;
        set_config.setup = SetupPacket{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        const auto completion = submit(set_config);
        EXPECT_EQ(completion.status, 0u);
    }

    ~LoopbackFixture() {
        connection.stop();
    }

    std::shared_ptr<KeyboardHandler> setup_device() {
        auto core = device->with_device_handler<DeviceHandler>();
        auto kb = core->bind_interface<KeyboardHandler>(0);
        EXPECT_FALSE(core->setup_interface_handlers());
        return kb;
    }

    TransferCompletion submit(const TransferRequest &request, std::span<const std::byte> payload = {}) {
        error_code ec;
        EXPECT_FALSE(connection.submit_urb(request, payload, {}));
        std::unique_lock lock(completion_mutex);
        EXPECT_TRUE(completion_cv.wait_for(lock, std::chrono::seconds(1),
                                           [&] { return completions.contains(request.id); }));
        auto completion = std::move(completions.at(request.id));
        completions.erase(request.id);
        return completion;
    }
};

} // namespace

TEST(VirtualDeviceLoopback, ControlGetDeviceDescriptor) {
    LoopbackFixture f;
    TransferRequest request{};
    request.id = f.next_id++;
    request.endpoint = 0x80;
    request.transfer_buffer_length = 18;
    request.setup = SetupPacket{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = 0x0100,
            .index = 0,
            .length = 18,
    };
    auto completion = f.submit(request);
    EXPECT_EQ(completion.status, 0u);
    data_type descriptor;
    error_code ec;
    ASSERT_TRUE(read_completion_data(completion, descriptor, ec));
    ASSERT_EQ(descriptor.size(), 18u);
    EXPECT_EQ(descriptor[1], static_cast<std::uint8_t>(DescriptorType::Device));
}

TEST(VirtualDeviceLoopback, InterruptInDeliversKeyReport) {
    LoopbackFixture f;
    f.keyboard->press_key(0x04); // HID Usage 'a'

    TransferRequest request{};
    request.id = f.next_id++;
    request.endpoint = 0x81;
    request.transfer_buffer_length = 16;
    auto completion = f.submit(request);
    EXPECT_EQ(completion.status, 0u);
    data_type report;
    error_code ec;
    ASSERT_TRUE(read_completion_data(completion, report, ec));
    ASSERT_EQ(report.size(), 9u);
    EXPECT_EQ(report[0], KeyboardHandler::REPORT_ID_KEYBOARD);
    EXPECT_EQ(report[3], 0x04);
}

namespace {

class IsoEchoHandler final : public VirtualInterfaceHandler {
public:
    explicit IsoEchoHandler(UsbInterface &interface) : VirtualInterfaceHandler(interface) {
    }

    IsoInResult on_iso_in(std::uint8_t, std::span<std::uint8_t> buffer, const IsoFrameInfo &frame) override {
        for (std::size_t i = 0; i < buffer.size(); ++i) {
            buffer[i] = static_cast<std::uint8_t>(frame.packet_index + i);
        }
        return {buffer.size(), 0};
    }
};

} // namespace

TEST(VirtualDeviceLoopback, IsochInThroughSoftwarePacer) {
    auto device = UsbDevice::make(
            "1-1", 0x1234, 0x5680,
            {UsbInterface{
                    .interface_class = 0xFF,
                    .interface_subclass = 0,
                    .interface_protocol = 0,
                    .interface_number = 0,
                    .endpoints = {{
                            UsbEndpoint{.address = 0x81,
                                        .attributes = static_cast<std::uint8_t>(
                                                EndpointAttributes::Isochronous),
                                        .max_packet_size = 64,
                                        .interval = 1},
                    }},
            }},
            1, 1, 0, {}, UsbSpeed::Full);
    IsoEchoHandler handler{device->interfaces[0]};
    auto device_handler = device->with_device_handler<DeviceHandler>();
    device_handler->bind_interface(0, test_support::non_owning(handler));
    ASSERT_FALSE(device_handler->setup_interface_handlers());

    loopback::Connection connection(device);
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<TransferCompletion> completion;
    connection.set_completion_handler([&](TransferCompletion &&c) {
        {
            std::lock_guard lock(mutex);
            completion = std::move(c);
        }
        cv.notify_all();
    });
    error_code ec;
    connection.start(ec);
    ASSERT_FALSE(ec);

    TransferRequest set_config{};
    set_config.id = 1;
    set_config.endpoint = 0x00;
    set_config.setup = SetupPacket{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    ASSERT_FALSE(connection.submit_urb(set_config, {}, {}));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(1), [&] { return completion.has_value(); }));
        completion.reset();
    }

    TransferRequest request{};
    request.id = 2;
    request.endpoint = 0x81;
    request.transfer_buffer_length = 64;
    request.number_of_packets = 1;
    const IsoPacketDescriptor descriptor{
            .offset = 0,
            .length = 64,
            .actual_length = 0,
            .status = 0,
    };
    const std::array<IsoPacketDescriptor, 1> descriptors{descriptor};
    ASSERT_FALSE(connection.submit_urb(request, {}, descriptors));

    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(2), [&] { return completion.has_value(); }));
    EXPECT_EQ(completion->id, 2u);
    EXPECT_EQ(completion->actual_length, 64u);
    EXPECT_EQ(completion->number_of_packets, 1u);
    data_type data;
    error_code read_ec;
    ASSERT_TRUE(read_completion_data(*completion, data, read_ec));
    ASSERT_EQ(data.size(), 64u);
    EXPECT_EQ(data[0], 0);
    EXPECT_EQ(data[1], 1);
    // 停止连接会进桥的 on_disconnection；completion 回调也拿这把锁，持锁调用
    // stop 会形成桥锁 → 用户锁 / 用户锁 → 桥锁的反向顺序
    lock.unlock();
    connection.stop();
}
