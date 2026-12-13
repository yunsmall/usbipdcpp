//  设备经真实 USB/IP 线协议（本机 TCP，不需要 vhci/root）的端到端测试。
//
// 覆盖两条关键路径：
// - 键盘：import → 控制传输枚举 → 中断 IN 报告
// - MSC：BOT 写盘/读盘，读数据阶段走 sendfile/TransmitFile 直接发送

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/storage_backends/RawImageBackend.h"
#include "usbipdcpp/device/storage_backends/StorageBackend.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/devices/MscTransferOperator.h"
#include "usbipdcpp/transport/network.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/transport/usbip/protocol.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;
using namespace usbipdcpp::test;

namespace {

/**
 * @brief 一个已 import 设备的原始 USB/IP 客户端连接
 */
struct WireClient {
    Server server;
    asio::io_context io;
    asio::ip::tcp::socket client{io};
    std::uint32_t next_id = 1;

    explicit WireClient(const std::shared_ptr<UsbDevice> &device) {
        EXPECT_NE(device, nullptr);
        if (device == nullptr) {
            return;
        }
        server.add_device(device);
        const std::uint16_t port = start_server();
        EXPECT_NE(port, 0);
        if (port != 0) {
            connect_with_retry(port);
            const auto status = usbipdcpp::test::import_device(client, "1-1");
            EXPECT_EQ(status, 0u);
        }
    }

    ~WireClient() {
        client.close();
        server.stop();
    }

    std::uint16_t start_server() {
        asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), 0};
        if (server.start(endpoint)) {
            return 0;
        }
        return server.endpoint().port();
    }

    void connect_with_retry(std::uint16_t port) {
        for (int attempt = 0; attempt < 100; ++attempt) {
            std::error_code ec;
            client.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port), ec);
            if (!ec) {
                return;
            }
            client.close();
            client = asio::ip::tcp::socket(io);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        FAIL() << "connect failed";
    }

    UsbIpResponse::UsbIpRetSubmit submit(UsbIpCommand::UsbIpCmdSubmit command, data_type *payload = nullptr) {
        error_code ec;
        command.to_socket(client, ec);
        EXPECT_FALSE(ec);
        // 回包类型（command）在 from_socket 之外单独读：from_socket 的约定是
        // command 由调用方判断，设备体从 seqnum 开始
        const auto response_command = read_u32(client, ec);
        EXPECT_FALSE(ec);
        EXPECT_EQ(response_command, USBIP_RET_SUBMIT);
        UsbIpResponse::UsbIpRetSubmit response;
        response.from_socket(client, ec);
        EXPECT_FALSE(ec);
        if (payload != nullptr && response.actual_length > 0) {
            payload->resize(response.actual_length);
            asio::read(client, asio::buffer(payload->data(), payload->size()), ec);
            EXPECT_FALSE(ec);
        }
        return response;
    }

    void set_configuration() {
        UsbIpCommand::UsbIpCmdSubmit set_config = make_cmd_submit(
                next_id++, 0, UsbIpDirection::Out, 0,
                SetupPacket{.request_type = 0x00,
                            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                            .value = 1,
                            .index = 0,
                            .length = 0});
        const auto response = submit(std::move(set_config));
        EXPECT_EQ(response.status, 0u);
    }
};

data_type cbw_bytes(std::uint32_t tag, std::uint32_t data_length, bool data_in,
                    std::uint8_t opcode, std::uint32_t lba, std::uint16_t blocks) {
    CBW cbw{};
    cbw.dCBWSignature = CBW_SIGNATURE;
    cbw.dCBWTag = tag;
    cbw.dCBWDataTransferLength = data_length;
    cbw.bmCBWFlags = data_in ? 0x80 : 0x00;
    cbw.bCBWLUN = 0;
    cbw.bCBWCBLength = 16;
    cbw.CBWCB[0] = opcode;
    // READ(10)/WRITE(10) 的 LBA 与块数是大端
    cbw.CBWCB[2] = static_cast<std::uint8_t>(lba >> 24);
    cbw.CBWCB[3] = static_cast<std::uint8_t>(lba >> 16);
    cbw.CBWCB[4] = static_cast<std::uint8_t>(lba >> 8);
    cbw.CBWCB[5] = static_cast<std::uint8_t>(lba);
    cbw.CBWCB[7] = static_cast<std::uint8_t>(blocks >> 8);
    cbw.CBWCB[8] = static_cast<std::uint8_t>(blocks);
    const auto *raw = reinterpret_cast<const std::uint8_t *>(&cbw);
    return {raw, raw + sizeof(cbw)};
}

data_type make_block_pattern(std::size_t size, std::uint8_t seed) {
    data_type data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>(seed + i * 7 + (i >> 8));
    }
    return data;
}

/**
 * @brief 临时镜像文件清理
 *
 * 声明在 backend 之前，析构时 backend 已释放（Windows 上 mmap 未释放前
 * 文件被占用，remove 会失败）。
 */
struct TempFileGuard {
    std::filesystem::path path;
    ~TempFileGuard() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

/**
 * @brief 统计零拷贝调用次数的 RawImageBackend 包装
 *
 * 用来验证 MSC 的 IN 数据阶段确实走了传输层的 sendfile/TransmitFile，
 * 而不是退化成普通 write。
 */
class CountingRawImageBackend final : public usbipdcpp::device::StorageBackend {
public:
    CountingRawImageBackend(const std::string &path, std::uint64_t initial_blocks) :
        inner_(path, initial_blocks) {
    }

    std::size_t read(std::uint64_t lba, std::uint16_t count, void *buffer) override {
        return inner_.read(lba, count, buffer);
    }
    std::size_t write(std::uint64_t lba, std::uint16_t count, const void *data) override {
        return inner_.write(lba, count, data);
    }
    void punch_hole(std::uint64_t lba, std::uint64_t count) override {
        inner_.punch_hole(lba, count);
    }
    void *get_direct_buffer(std::uint64_t lba) override {
        return inner_.get_direct_buffer(lba);
    }
    bool send_direct(std::uint64_t lba, std::size_t offset, std::size_t length, intptr_t sock_fd,
                     std::error_code &ec) override {
        ++send_direct_calls;
        return inner_.send_direct(lba, offset, length, sock_fd, ec);
    }
    bool recv_direct(std::uint64_t lba, std::size_t offset, std::size_t length, intptr_t sock_fd,
                     std::error_code &ec) override {
        ++recv_direct_calls;
        const bool ok = inner_.recv_direct(lba, offset, length, sock_fd, ec);
        if (ok) {
            ++recv_direct_ok_calls;
        }
        return ok;
    }
    [[nodiscard]] std::uint64_t block_count() const override {
        return inner_.block_count();
    }
    [[nodiscard]] std::uint32_t block_size() const override {
        return inner_.block_size();
    }
    [[nodiscard]] bool is_valid() const override {
        return inner_.is_valid();
    }

    std::atomic<int> send_direct_calls{0};
    std::atomic<int> recv_direct_calls{0};
    std::atomic<int> recv_direct_ok_calls{0};

private:
    usbipdcpp::device::RawImageBackend inner_;
};

} // namespace

TEST(UsbIpNetwork, KeyboardEnumerateAndTransferThroughWireProtocol) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5679, {KeyboardHandler::make_interface(0x81)});
    auto device_handler = device->with_device_handler<DeviceHandler>();
    auto keyboard = device_handler->bind_interface<KeyboardHandler>(0);
    ASSERT_NE(keyboard, nullptr);
    ASSERT_FALSE(device_handler->setup_interface_handlers());
    WireClient wire(device);

    // 设备描述符
    data_type descriptor;
    auto response = wire.submit(make_cmd_submit(
                                        wire.next_id++, 0, UsbIpDirection::In, 18,
                                        SetupPacket{.request_type = 0x80,
                                                    .request = static_cast<std::uint8_t>(
                                                            StandardRequest::GetDescriptor),
                                                    .value = 0x0100,
                                                    .index = 0,
                                                    .length = 18}),
                                &descriptor);
    EXPECT_EQ(response.status, 0u);
    ASSERT_EQ(descriptor.size(), 18u);
    EXPECT_EQ(descriptor[1], static_cast<std::uint8_t>(DescriptorType::Device));

    wire.set_configuration();

    // 按键后 IN 请求拿到 HID 报告
    keyboard->press_key(0x04);
    data_type report;
    response = wire.submit(make_cmd_submit(wire.next_id++, 0x01, UsbIpDirection::In, 16), &report);
    EXPECT_EQ(response.status, 0u);
    ASSERT_EQ(report.size(), 9u);
    EXPECT_EQ(report[0], KeyboardHandler::REPORT_ID_KEYBOARD);
    EXPECT_EQ(report[3], 0x04);
}

TEST(UsbIpNetwork, MscWriteReadThroughDirectIo) {
    constexpr std::uint8_t in_ep = 0x81;
    constexpr std::uint8_t out_ep = 0x01;
    constexpr std::size_t block_size = 512;

    // 走 RawImageBackend：get_direct_buffer 提供 mmap，send_direct 用
    // TransmitFile/splice 直接从镜像发到 socket
    TempFileGuard guard{std::filesystem::temp_directory_path() /
                        ("usbipdcpp_msc_wire_" +
                         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin")};
    auto backend = std::make_unique<CountingRawImageBackend>(guard.path.string(), 8);
    ASSERT_TRUE(backend->is_valid());
    auto *counting_backend = backend.get();

    auto device = UsbDevice::make("1-1", 0x1234, 0x5680,
                                  {MscBulkOnlyHandler::make_interface(in_ep, out_ep)});
    auto device_handler = device->with_device_handler<DeviceHandler>();
    auto handler = device_handler->bind_interface<MscBulkOnlyHandler>(0, std::move(backend));
    ASSERT_NE(handler, nullptr);
    ASSERT_FALSE(device_handler->setup_interface_handlers());
    MscTransferOperator msc_operator(handler.get());
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device->handler);
    ASSERT_NE(bridge, nullptr);
    ASSERT_FALSE(bridge->register_endpoint_operator(in_ep, &msc_operator));
    ASSERT_FALSE(bridge->register_endpoint_operator(out_ep, &msc_operator));

    {
        WireClient wire(device);
        wire.set_configuration();

        const auto data_pattern = make_block_pattern(block_size, 0x3C);

        // CBW 的 seqnum 与 dCBWTag 用同一个值（真实主机也这样）
        auto submit_cbw = [&](std::uint32_t tag, bool data_in, std::uint8_t opcode) {
            return wire.submit(make_cmd_submit(tag, 1, UsbIpDirection::Out, sizeof(CBW), {},
                                               cbw_bytes(tag, block_size, data_in, opcode, 0, 1)));
        };

        // WRITE(10)：CBW → 512 字节数据 OUT → CSW
        auto response = submit_cbw(wire.next_id++, false, usbipdcpp::device::ScsiCmd::Write10);
        EXPECT_EQ(response.status, 0u);
        EXPECT_EQ(response.actual_length, sizeof(CBW));

        response = wire.submit(make_cmd_submit(wire.next_id++, 1, UsbIpDirection::Out, block_size,
                                               {}, data_pattern));
        EXPECT_EQ(response.status, 0u);
        EXPECT_EQ(response.actual_length, block_size);
        // WRITE 数据必须直接落到镜像映射内存（Linux splice / Windows recv 到映射页），
        // 不能经过中间 vector 再写入文件
        EXPECT_GT(counting_backend->recv_direct_ok_calls.load(), 0);

        data_type csw;
        response = wire.submit(make_cmd_submit(wire.next_id++, 1, UsbIpDirection::In, sizeof(CSW)), &csw);
        EXPECT_EQ(response.status, 0u);
        ASSERT_EQ(csw.size(), sizeof(CSW));
        usbipdcpp::device::CSW parsed{};
        std::memcpy(&parsed, csw.data(), sizeof(parsed));
        EXPECT_EQ(parsed.dCSWSignature, usbipdcpp::device::CSW_SIGNATURE);
        EXPECT_EQ(parsed.bCSWStatus, 0);

        // READ(10)：CBW → 512 字节数据 IN（direct I/O）→ CSW
        response = submit_cbw(wire.next_id++, true, usbipdcpp::device::ScsiCmd::Read10);
        EXPECT_EQ(response.status, 0u);
        EXPECT_EQ(response.actual_length, sizeof(CBW));

        data_type read_back;
        response = wire.submit(make_cmd_submit(wire.next_id++, 1, UsbIpDirection::In, block_size), &read_back);
        EXPECT_EQ(response.status, 0u);
        ASSERT_EQ(read_back.size(), block_size);
        EXPECT_EQ(read_back, data_pattern);
        // READ 数据阶段必须由传输层直接发送镜像内容（sendfile/splice）
        EXPECT_GT(counting_backend->send_direct_calls.load(), 0);

        response = wire.submit(make_cmd_submit(wire.next_id++, 1, UsbIpDirection::In, sizeof(CSW)), &csw);
        EXPECT_EQ(response.status, 0u);
        ASSERT_EQ(csw.size(), sizeof(CSW));
        std::memcpy(&parsed, csw.data(), sizeof(parsed));
        EXPECT_EQ(parsed.dCSWSignature, usbipdcpp::device::CSW_SIGNATURE);
        EXPECT_EQ(parsed.bCSWStatus, 0);
    }
}
