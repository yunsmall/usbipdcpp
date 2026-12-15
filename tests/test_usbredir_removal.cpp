// usbredir 设备移除通知：notify_device_removed 必须
// 1) 标记设备 handler 已移除；2) 停止当前会话；3) 通知应用；4) 重复调用只生效一次。

#include <gtest/gtest.h>

#include <atomic>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/handler/UrbExecutor.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/transport/usbredir/Server.h"

using namespace usbipdcpp;

namespace {

class CountingResponder final : public TransferResponder {
public:
    void submit(TransferCompletion &&) override {
    }
    void stop_transfer() override {
        ++stop_calls;
    }

    std::atomic<int> stop_calls{0};
};

class RemovableTestHandler final : public UrbExecutor {
public:
    using UrbExecutor::UrbExecutor;

    usbipdcpp::error_code receive_urb(const TransferRequest &, TransferHandle, UsbEndpoint) override {
        return {};
    }

    CancelResult cancel_transfer(std::uint32_t, std::uint32_t) override {
        return CancelResult::NotFound;
    }

    void notify_device_removed() override {
        removed.store(true, std::memory_order_release);
        UrbExecutor::notify_device_removed();
    }

    bool is_device_removed() const override {
        return removed.load(std::memory_order_acquire);
    }

    std::atomic<bool> removed{false};
};

std::shared_ptr<UsbDevice> make_test_device() {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {UsbInterface{}}, 1, 1, 0, {}, UsbSpeed::High);
    device->with_handler<RemovableTestHandler>();
    return device;
}

} // namespace

TEST(TestUsbredirRemoval, NotifyMarksHandlerStopsSessionAndNotifiesAppOnce) {
    auto device = make_test_device();
    auto *handler = dynamic_cast<RemovableTestHandler *>(device->handler.get());
    ASSERT_NE(handler, nullptr);

    CountingResponder responder;
    ASSERT_FALSE(handler->start(responder, IsoPacing::Software));

    usbredir::Server server;
    server.set_device(device);
    std::atomic<int> notified{0};
    server.set_device_removed_callback([&] { ++notified; });

    server.notify_device_removed();
    EXPECT_TRUE(handler->is_device_removed());
    EXPECT_EQ(responder.stop_calls.load(), 1);
    EXPECT_EQ(notified.load(), 1);

    // hotplug 与传输错误路径可能重复通知，只应生效一次
    server.notify_device_removed();
    EXPECT_EQ(responder.stop_calls.load(), 1);
    EXPECT_EQ(notified.load(), 1);
}

TEST(TestUsbredirRemoval, NotifyWithoutDeviceIsNoop) {
    usbredir::Server server;
    std::atomic<int> notified{0};
    server.set_device_removed_callback([&] { ++notified; });
    server.notify_device_removed();
    EXPECT_EQ(notified.load(), 0);
}

TEST(TestUsbredirRemoval, NotifyWithoutHandlerIsNoop) {
    auto device = UsbDevice::make("1-2", 0x1234, 0x5678, {UsbInterface{}}, 1, 2);
    usbredir::Server server;
    server.set_device(device);
    std::atomic<int> notified{0};
    server.set_device_removed_callback([&] { ++notified; });
    server.notify_device_removed();
    EXPECT_EQ(notified.load(), 0);
}

TEST(TestUsbredirRemoval, SettingNewDeviceResetsRemovedState) {
    usbredir::Server server;
    std::atomic<int> notified{0};
    server.set_device_removed_callback([&] { ++notified; });

    server.set_device(make_test_device());
    server.notify_device_removed();
    EXPECT_EQ(notified.load(), 1);

    // set_device 允许在 start 前重新设置设备：移除状态必须复位
    server.set_device(make_test_device());
    server.notify_device_removed();
    EXPECT_EQ(notified.load(), 2);
}
