// 回环传输示例：进程内直接向设备提交 URB，不经过网络、不需要 root。
// 演示两条路径：EP0 控制请求（GET_DESCRIPTOR）和中断 IN 数据（键盘 A 键报告）。
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <span>
#include <unordered_map>

#include "usbipdcpp/core/transfer/CompletionData.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/transport/loopback/Connection.h"

using namespace usbipdcpp;

namespace {

void print_hex(const char *title, const data_type &data) {
    std::printf("%s (%zu bytes):", title, data.size());
    for (auto byte: data) {
        std::printf(" %02x", byte);
    }
    std::printf("\n");
}

} // namespace

int main() {
    // 虚拟键盘：一个中断 IN 端点（0x81）
    auto keyboard = UsbDevice::make("1-1", 0x1234, 0x5679,
                                    {device::KeyboardHandler::make_interface(0x81)},
                                    1, 1, 0, "/usbipdcpp/loopback_keyboard", UsbSpeed::Full, 0xABCD);
    auto device_handler = keyboard->with_handler<device::SimpleVirtualDeviceHandler>();
    auto kb_handler = device_handler->bind_interface<device::KeyboardHandler>(0);
    if (auto ec = device_handler->setup_interface_handlers(); ec) {
        std::fprintf(stderr, "setup_interface_handlers failed: %s\n", ec.message().c_str());
        return 1;
    }

    loopback::Connection connection(keyboard);

    // 完成消息可能在设备后台线程到达，也可能在 submit_urb 内部同步到达
    std::mutex completion_mutex;
    std::condition_variable completion_cv;
    std::unordered_map<std::uint32_t, TransferCompletion> completions;
    connection.set_completion_handler([&](TransferCompletion &&completion) {
        {
            std::lock_guard lock(completion_mutex);
            completions.emplace(completion.id, std::move(completion));
        }
        completion_cv.notify_all();
    });

    error_code ec;
    connection.start(ec);
    if (ec) {
        std::fprintf(stderr, "connection start failed: %s\n", ec.message().c_str());
        return 1;
    }

    std::uint32_t next_id = 1;
    auto submit_and_wait = [&](const TransferRequest &request) -> TransferCompletion {
        if (auto submit_ec = connection.submit_urb(request, std::span<const std::byte>{}); submit_ec) {
            std::fprintf(stderr, "submit id %u failed: %s\n", request.id, submit_ec.message().c_str());
            return {};
        }
        std::unique_lock lock(completion_mutex);
        completion_cv.wait(lock, [&] { return completions.contains(request.id); });
        auto completion = std::move(completions.at(request.id));
        completions.erase(request.id);
        return completion;
    };

    // 1. 控制传输：GET_DESCRIPTOR(Device)，18 字节
    TransferRequest get_device_descriptor{};
    get_device_descriptor.id = next_id++;
    get_device_descriptor.endpoint = 0x80;
    get_device_descriptor.transfer_buffer_length = 18;
    get_device_descriptor.setup = SetupPacket{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = 0x0100, // Device 描述符
            .index = 0,
            .length = 18,
    };
    auto completion = submit_and_wait(get_device_descriptor);
    data_type descriptor;
    error_code read_ec;
    if (read_completion_data(completion, descriptor, read_ec)) {
        print_hex("device descriptor", descriptor);
    }

    // 2. 中断 IN：按下 A，主机提交 16 字节 IN 请求，读回 HID 报告
    kb_handler->press_key(0x04); // HID Usage 'a'
    TransferRequest in_request{};
    in_request.id = next_id++;
    in_request.endpoint = 0x81;
    in_request.transfer_buffer_length = 16;
    completion = submit_and_wait(in_request);
    data_type report;
    if (read_completion_data(completion, report, read_ec)) {
        print_hex("key A pressed report", report);
    }

    // 3. 释放 A
    kb_handler->release_key(0x04);
    in_request.id = next_id++;
    completion = submit_and_wait(in_request);
    report.clear();
    if (read_completion_data(completion, report, read_ec)) {
        print_hex("key A released report", report);
    }

    connection.stop();
    std::printf("done\n");
    return 0;
}
