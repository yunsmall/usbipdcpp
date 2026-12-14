// MSC（U 盘）在 DCD 传输层上的集成测试：BOT 数据/CSW 衔接、控制面与
// Bulk-Only Reset 后的恢复。

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/storage_backends/MemoryBackend.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

constexpr std::uint8_t out_ep = 0x02;
constexpr std::uint8_t in_ep = 0x81;

std::vector<std::uint8_t> make_msc_cbw(std::uint32_t tag, std::uint8_t flags,
                                       const std::array<std::uint8_t, 16> &cdb,
                                       std::uint32_t transfer_len) {
    CBW cbw{};
    cbw.dCBWSignature = CBW_SIGNATURE;
    cbw.dCBWTag = tag;
    cbw.dCBWDataTransferLength = transfer_len;
    cbw.bmCBWFlags = flags;
    cbw.bCBWLUN = 0;
    cbw.bCBWCBLength = 16;
    std::memcpy(cbw.CBWCB, cdb.data(), 16);
    std::vector<std::uint8_t> bytes(sizeof(CBW));
    std::memcpy(bytes.data(), &cbw, sizeof(CBW));
    return bytes;
}

std::array<std::uint8_t, 16> read10_cdb(std::uint32_t lba, std::uint16_t blocks) {
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = 0x28; // READ(10)
    cdb[2] = static_cast<std::uint8_t>((lba >> 24) & 0xFF);
    cdb[3] = static_cast<std::uint8_t>((lba >> 16) & 0xFF);
    cdb[4] = static_cast<std::uint8_t>((lba >> 8) & 0xFF);
    cdb[5] = static_cast<std::uint8_t>(lba & 0xFF);
    cdb[7] = static_cast<std::uint8_t>((blocks >> 8) & 0xFF);
    cdb[8] = static_cast<std::uint8_t>(blocks & 0xFF);
    return cdb;
}

std::array<std::uint8_t, 16> write10_cdb(std::uint32_t lba, std::uint16_t blocks) {
    auto cdb = read10_cdb(lba, blocks);
    cdb[0] = 0x2A; // WRITE(10)
    return cdb;
}

struct DcdMscFixture {
    explicit DcdMscFixture(bool direct_memory = false, DcdOptions options = {}) :
        backend(core, ops, options) {
        ops.direct_memory = direct_memory;
        auto storage_owner = std::make_unique<MemoryBackend>(8);
        storage = storage_owner.get();
        handler = std::make_shared<MscBulkOnlyHandler>(device.interfaces[0], std::move(storage_owner));
        core.bind_interface(0, handler);
        EXPECT_FALSE(core.setup_interface_handlers());
        error_code ec;
        backend.start(ec);
        EXPECT_FALSE(ec);
        ops.backend = &backend;
        post_setup(SetupPacket{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        });
        ops.xfers.clear();
    }

    ~DcdMscFixture() {
        backend.stop();
    }

    void post_setup(const SetupPacket &setup) {
        const auto bytes = setup.to_bytes();
        backend.post_setup(bytes.data());
        backend.poll();
    }

    bool send_out(const std::vector<std::uint8_t> &data) {
        ops.last_out_address = out_ep;
        const bool ok = ops.deliver_out_for(out_ep, data);
        backend.poll();
        return ok;
    }

    UsbDevice device = *UsbDevice::make("1-1", 0x1234, 0x5691, {MscBulkOnlyHandler::make_interface(in_ep, out_ep)});
    MemoryBackend *storage = nullptr;
    std::shared_ptr<MscBulkOnlyHandler> handler;
    DeviceHandler core{device};
    MockDcd ops;
    dcd::DcdBackend backend;
};

} // namespace

TEST(TestDcdMsc, PreArmedInIsHeldAndBotFlowWorks) {
    DcdMscFixture f;
    std::vector<std::uint8_t> pattern(2 * 512);
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::uint8_t>(i * 7 + 3);
    }
    std::memcpy(f.storage->get_direct_buffer(2), pattern.data(), pattern.size());

    // Idle 时预挂 IN 没有数据：不产生任何硬件传输，也不能 STALL
    EXPECT_EQ(count_xfers(f.ops, in_ep), 0u);
    EXPECT_TRUE(f.ops.halts.empty());

    ASSERT_TRUE(f.send_out(make_msc_cbw(0x1111, 0x80, read10_cdb(2, 2), pattern.size())));

    auto index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(pattern.size()),
                                static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, pattern);
    // BOT 数据后面紧跟 CSW：不能补 ZLP
    EXPECT_EQ(count_xfers(f.ops, in_ep, 0), 0u);

    f.backend.post_xfer_complete(in_ep, static_cast<std::uint16_t>(pattern.size()), 0);
    f.backend.poll();

    index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(sizeof(CSW)),
                           static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, f.ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWSignature, CSW_SIGNATURE);
    EXPECT_EQ(csw.dCSWTag, 0x1111u);
    EXPECT_EQ(csw.bCSWStatus, 0u);

    f.backend.post_xfer_complete(in_ep, static_cast<std::uint16_t>(sizeof(CSW)), 0);
    f.backend.poll();
    EXPECT_EQ(count_xfers(f.ops, in_ep), 2u);
    // CSW 之后回到 Idle：DCD 必须重新挂起 Bulk-OUT，否则下一条 CBW
    // 永远收不到（DataIn/Status 期间 can_receive 为 false）
    EXPECT_EQ(count_xfers(f.ops, out_ep), 1u);
    EXPECT_TRUE(f.ops.halts.empty());
}

TEST(TestDcdMsc, WriteDataStageThenCsw) {
    DcdMscFixture f;
    constexpr std::uint16_t blocks = 2;
    const auto total = static_cast<std::uint32_t>(blocks) * 512;
    ASSERT_TRUE(f.send_out(make_msc_cbw(0x2222, 0x00, write10_cdb(0, blocks), total)));

    std::vector<std::uint8_t> payload(total, 0x5A);
    const std::size_t request_length = f.ops.xfers.back().length;
    ASSERT_GE(request_length, 1u);
    for (std::size_t offset = 0; offset < payload.size(); offset += request_length) {
        const auto chunk = std::min<std::size_t>(request_length, payload.size() - offset);
        std::vector<std::uint8_t> part(payload.begin() + static_cast<std::ptrdiff_t>(offset),
                                       payload.begin() + static_cast<std::ptrdiff_t>(offset + chunk));
        ASSERT_TRUE(f.send_out(part));
    }

    const auto index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(sizeof(CSW)),
                                      static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, f.ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x2222u);
    EXPECT_EQ(csw.bCSWStatus, 0u);
    EXPECT_TRUE(f.ops.halts.empty());
}

TEST(TestDcdMsc, DirectReadUsesBackendMemory) {
    DcdMscFixture f(true);
    std::vector<std::uint8_t> pattern(2 * 512);
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::uint8_t>(i * 11 + 5);
    }
    auto *direct = static_cast<std::uint8_t *>(f.storage->get_direct_buffer(2));
    std::memcpy(direct, pattern.data(), pattern.size());

    ASSERT_TRUE(f.send_out(make_msc_cbw(0x5555, 0x80, read10_cdb(2, 2), pattern.size())));

    auto index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(pattern.size()),
                                static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    // 数据直接来自存储后端的映射内存，不是端点缓冲
    EXPECT_EQ(f.ops.xfers[index].buffer, direct);
    EXPECT_EQ(f.ops.xfers[index].data, pattern);

    f.backend.post_xfer_complete(in_ep, static_cast<std::uint16_t>(pattern.size()), 0);
    f.backend.poll();

    index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(sizeof(CSW)),
                           static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, f.ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x5555u);
    EXPECT_EQ(csw.bCSWStatus, 0u);

    f.backend.post_xfer_complete(in_ep, static_cast<std::uint16_t>(sizeof(CSW)), 0);
    f.backend.poll();
    EXPECT_TRUE(f.ops.halts.empty());
}

TEST(TestDcdMsc, DirectReadChunksAcrossRequests) {
    DcdMscFixture f(true, DcdOptions{.in_request_length = 512});
    std::vector<std::uint8_t> pattern(2 * 512);
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::uint8_t>(i * 3 + 1);
    }
    auto *direct = static_cast<std::uint8_t *>(f.storage->get_direct_buffer(0));
    std::memcpy(direct, pattern.data(), pattern.size());

    ASSERT_TRUE(f.send_out(make_msc_cbw(0x6666, 0x80, read10_cdb(0, 2), pattern.size())));

    for (std::size_t chunk = 0; chunk < 2; ++chunk) {
        const auto index = find_last_xfer(f.ops, in_ep, 512, static_cast<int>(XferKind::Data));
        ASSERT_NE(index, std::string::npos);
        EXPECT_EQ(f.ops.xfers[index].buffer, direct + chunk * 512);
        EXPECT_EQ(std::vector<std::uint8_t>(f.ops.xfers[index].data.begin(),
                                            f.ops.xfers[index].data.begin() + 512),
                  std::vector<std::uint8_t>(pattern.begin() + static_cast<std::ptrdiff_t>(chunk * 512),
                                            pattern.begin() + static_cast<std::ptrdiff_t>((chunk + 1) * 512)));
        f.backend.post_xfer_complete(in_ep, 512, 0);
        f.backend.poll();
    }

    const auto index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(sizeof(CSW)),
                                      static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, f.ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x6666u);
    EXPECT_EQ(csw.bCSWStatus, 0u);
    EXPECT_TRUE(f.ops.halts.empty());
}

TEST(TestDcdMsc, DirectWriteUsesBackendMemory) {
    DcdMscFixture f(true);
    constexpr std::uint16_t blocks = 2;
    const auto total = static_cast<std::uint32_t>(blocks) * 512;
    ASSERT_TRUE(f.send_out(make_msc_cbw(0x7777, 0x00, write10_cdb(0, blocks), total)));

    auto *direct = static_cast<std::uint8_t *>(f.storage->get_direct_buffer(0));
    ASSERT_FALSE(f.ops.xfers.empty());
    EXPECT_EQ(f.ops.xfers.back().buffer, direct);
    const auto request_length = f.ops.xfers.back().length;
    ASSERT_NE(request_length, 0);

    std::vector<std::uint8_t> payload(total);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i * 5 + 7);
    }
    for (std::size_t offset = 0; offset < payload.size(); offset += request_length) {
        const auto chunk = std::min<std::size_t>(request_length, payload.size() - offset);
        std::vector<std::uint8_t> part(payload.begin() + static_cast<std::ptrdiff_t>(offset),
                                       payload.begin() + static_cast<std::ptrdiff_t>(offset + chunk));
        ASSERT_TRUE(f.send_out(part));
    }

    EXPECT_EQ(std::memcmp(direct, payload.data(), payload.size()), 0);
    const auto index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(sizeof(CSW)),
                                      static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, f.ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x7777u);
    EXPECT_EQ(csw.bCSWStatus, 0u);
    EXPECT_TRUE(f.ops.halts.empty());
}

TEST(TestDcdMsc, DirectWriteFallsBackWhenRequestExceedsRemaining) {
    // 请求 600 字节但本命令只剩 512：直连容量不足，必须回退端点缓冲
    DcdMscFixture f(true, DcdOptions{.max_out_request_length = 600});
    ASSERT_TRUE(f.send_out(make_msc_cbw(0x8888, 0x00, write10_cdb(0, 1), 512)));

    ASSERT_FALSE(f.ops.xfers.empty());
    EXPECT_EQ(f.ops.xfers.back().length, 600);
    EXPECT_NE(f.ops.xfers.back().buffer, static_cast<const std::uint8_t *>(f.storage->get_direct_buffer(0)));

    std::vector<std::uint8_t> payload(512, 0x3C);
    ASSERT_TRUE(f.send_out(payload));
    EXPECT_EQ(std::memcmp(f.storage->get_direct_buffer(0), payload.data(), payload.size()), 0);

    const auto index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(sizeof(CSW)),
                                      static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, f.ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x8888u);
    EXPECT_EQ(csw.bCSWStatus, 0u);
}

TEST(TestDcdMsc, ControlPlaneAndResetRecovery) {
    DcdMscFixture f;

    // GET_MAX_LUN：单 LUN 返回 1 字节 0
    f.post_setup(SetupPacket{
            .request_type = 0xA1,
            .request = 0xFE,
            .value = 0,
            .index = 0,
            .length = 1,
    });
    auto index = find_last_xfer(f.ops, 0x80, 1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, (std::vector<std::uint8_t>{0}));
    f.backend.post_xfer_complete(0x80, 1, 0);
    f.backend.poll();

    // EP0 的 ClearFeature/GetStatus 必须成功，不能 STALL
    f.post_setup(SetupPacket{
            .request_type = 0x02,
            .request = 0x01,
            .value = 0,
            .index = 0,
            .length = 0,
    });
    EXPECT_TRUE(f.ops.halts.empty());
    f.post_setup(SetupPacket{
            .request_type = 0x82,
            .request = 0x00,
            .value = 0,
            .index = 0,
            .length = 2,
    });
    index = find_last_xfer(f.ops, 0x80, 2, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(f.ops.xfers[index].data, (std::vector<std::uint8_t>{0, 0}));
    f.backend.post_xfer_complete(0x80, 2, 0);
    f.backend.poll();

    // BOT Reset：协议状态机回 Idle；端点 toggle/STALL 保留
    f.post_setup(SetupPacket{
            .request_type = 0x21,
            .request = 0xFF,
            .value = 0,
            .index = 0,
            .length = 0,
    });

    // 恢复后新命令仍能完成，CSW tag 属于新 CBW
    std::array<std::uint8_t, 16> tur{};
    ASSERT_TRUE(f.send_out(make_msc_cbw(0x4444, 0x00, tur, 0)));
    index = find_last_xfer(f.ops, in_ep, static_cast<std::int32_t>(sizeof(CSW)),
                           static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, f.ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x4444u);
    EXPECT_EQ(csw.bCSWStatus, 0u);
}
