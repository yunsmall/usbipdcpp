// MSC（U 盘）在 DCD 传输层上的集成测试：预挂 IN 的挂起语义、BOT 数据/CSW
// 衔接、WRITE(10) 数据阶段长度提示、控制面与 Reset Recovery。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dcd_test_utils.h"
#include "dcd_virtual_device_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/MemoryBackend.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

constexpr std::uint16_t msc_block_size = 512;

data_type make_msc_cbw(std::uint32_t tag, std::uint8_t flags, const std::array<std::uint8_t, 16> &cdb,
                       std::uint32_t transfer_len) {
    CBW cbw{};
    cbw.dCBWSignature = CBW_SIGNATURE;
    cbw.dCBWTag = tag;
    cbw.dCBWDataTransferLength = transfer_len;
    cbw.bmCBWFlags = flags;
    cbw.bCBWLUN = 0;
    cbw.bCBWCBLength = 16;
    std::memcpy(cbw.CBWCB, cdb.data(), 16);
    data_type bytes(sizeof(CBW));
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

bool has_halt(const MockDcd &ops, std::uint8_t address, bool halt) {
    return std::any_of(ops.halts.begin(), ops.halts.end(),
                       [address, halt](const std::pair<std::uint8_t, bool> &entry) {
                           return entry.first == address && entry.second == halt;
                       });
}

/**
 * @brief 构造 DCD 上使用的 MSC 设备（High speed，bulk IN 0x81 / OUT 0x02）
 * @param out_backend 返回存储后端，供测试预置数据
 * @return 设备对象
 */
std::shared_ptr<UsbDevice> make_dcd_msc_device(MemoryBackend **out_backend) {
    std::vector<UsbInterface> interfaces = {MscBulkOnlyHandler::make_interface(0x81, 0x02)};
    auto device = UsbDevice::make("/test/dcd_msc", 0x1234, 0x5691, std::move(interfaces), 1, 1, 0,
                                  "/usbipdcpp/dcd_msc", UsbSpeed::High, 0x0100);
    device->assign_interface_numbers();
    auto backend = std::make_unique<MemoryBackend>(8);
    *out_backend = backend.get();
    auto handler = device->with_handler<SimpleVirtualDeviceHandler>();
    handler->bind_interface<MscBulkOnlyHandler>(0, std::move(backend));
    (void) handler->setup_interface_handlers();
    return device;
}

} // namespace

TEST(TestDcdMsc, PreArmedInIsHeldAndBotFlowWorks) {
    MemoryBackend *backend = nullptr;
    auto device = make_dcd_msc_device(&backend);
    data_type pattern(2 * msc_block_size);
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::uint8_t>(i * 7 + 3);
    }
    std::memcpy(backend->get_direct_buffer(2), pattern.data(), pattern.size());

    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    configure(gadget);

    // SET_CONFIGURATION 后 DCD 会预挂 IN；MSC 没有数据，必须挂起（硬件 NAK），
    // 不能 STALL、也不能产生任何 CSW
    EXPECT_EQ(count_xfers(ops, 0x81), 0u);
    EXPECT_TRUE(ops.halts.empty());

    // CBW READ10：挂起的 IN 被服务成数据
    ASSERT_TRUE(ops.deliver_out(make_msc_cbw(0x1111, 0x80, read10_cdb(2, 2), pattern.size())));
    gadget.poll();

    auto index = find_last_xfer(ops, 0x81, static_cast<std::int32_t>(pattern.size()),
                                static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(ops.xfers[index].data, pattern);
    // BOT 数据后面紧跟 CSW：这里不能补 ZLP，否则会被下一笔 CSW URB 收到
    EXPECT_EQ(count_xfers(ops, 0x81, 0), 0u);
    EXPECT_TRUE(ops.halts.empty());

    // 数据完成 → CSW
    gadget.post_xfer_complete(0x81, static_cast<std::uint16_t>(pattern.size()), 0);
    gadget.poll();

    index = find_last_xfer(ops, 0x81, static_cast<std::int32_t>(sizeof(CSW)), static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWSignature, CSW_SIGNATURE);
    EXPECT_EQ(csw.dCSWTag, 0x1111u);
    EXPECT_EQ(csw.bCSWStatus, 0u);
    EXPECT_EQ(count_xfers(ops, 0x81, 0), 0u);

    // CSW 完成 → 回到 Idle，下一笔 IN 继续挂起等待 CBW
    gadget.post_xfer_complete(0x81, static_cast<std::uint16_t>(sizeof(CSW)), 0);
    gadget.poll();
    EXPECT_EQ(count_xfers(ops, 0x81), 2u);
    EXPECT_TRUE(ops.halts.empty());

    gadget.stop();
}

TEST(TestDcdMsc, WriteOutRequestUsesDataPhaseHint) {
    // WRITE(10) 的数据阶段长度来自 CBW：MSC 通过 completion 提示 DCD，
    // 下一笔 OUT 请求直接按整段数据阶段挂，不必按包拆成多次 ep_xfer
    MemoryBackend *backend = nullptr;
    auto device = make_dcd_msc_device(&backend);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    configure(gadget);

    // 还没有 CBW：默认一包（High speed 512）
    auto index = find_last_xfer(ops, 0x02, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(ops.xfers[index].length, 512u);

    constexpr std::uint16_t blocks = 2;
    const auto total = static_cast<std::uint32_t>(blocks) * msc_block_size;
    ASSERT_TRUE(ops.deliver_out_for(0x02, make_msc_cbw(0x2222, 0x00, write10_cdb(0, blocks), total)));
    gadget.poll();

    // CBW 完成后下一笔 OUT 请求 = 数据阶段总长
    index = find_last_xfer(ops, 0x02, -1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(ops.xfers[index].length, total);

    // 数据收完 → CSW
    data_type payload(total, 0x5A);
    ASSERT_TRUE(ops.deliver_out_for(0x02, payload));
    gadget.poll();

    index = find_last_xfer(ops, 0x81, static_cast<std::int32_t>(sizeof(CSW)), static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x2222u);
    EXPECT_EQ(csw.bCSWStatus, 0u);
    EXPECT_TRUE(ops.halts.empty());

    gadget.stop();
}

TEST(TestDcdMsc, ControlPlaneAndResetRecovery) {
    MemoryBackend *backend = nullptr;
    auto device = make_dcd_msc_device(&backend);
    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    configure(gadget);

    // GET_MAX_LUN：单 LUN 返回 1 字节 0
    post_standard_setup(gadget, 0xA1, 0xFE, 0, 0, 1);
    auto index = find_last_xfer(ops, 0x80, 1, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(ops.xfers[index].data, data_type{0});
    gadget.post_xfer_complete(0x80, 1, 0);
    gadget.poll();

    // EP0 的 ClearFeature/GetStatus 必须成功，不能 STALL
    post_standard_setup(gadget, 0x02, 0x01, 0, 0, 0);
    EXPECT_TRUE(ops.halts.empty());
    post_standard_setup(gadget, 0x82, 0x00, 0, 0, 2);
    index = find_last_xfer(ops, 0x80, 2, static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(ops.xfers[index].data, (data_type{0, 0}));
    gadget.post_xfer_complete(0x80, 2, 0);
    gadget.poll();

    // BOT Reset：当前有一笔预挂 IN（Idle 状态），必须被中止；DCD 会 halt IN
    post_standard_setup(gadget, 0x21, 0xFF, 0, 0, 0);
    EXPECT_TRUE(has_halt(ops, 0x81, true));

    // Reset Recovery：ClearFeature HALT Bulk-In / Bulk-Out
    post_standard_setup(gadget, 0x02, 0x01, 0, 0x81, 0);
    post_standard_setup(gadget, 0x02, 0x01, 0, 0x02, 0);
    EXPECT_TRUE(has_halt(ops, 0x81, false));
    EXPECT_TRUE(has_halt(ops, 0x02, false));

    // 恢复后新命令仍能完成，CSW tag 必须属于新 CBW
    ASSERT_TRUE(ops.deliver_out_for(0x02, make_msc_cbw(0x4444, 0x00, {}, 0)));
    gadget.poll();
    index = find_last_xfer(ops, 0x81, static_cast<std::int32_t>(sizeof(CSW)), static_cast<int>(XferKind::Data));
    ASSERT_NE(index, std::string::npos);
    CSW csw{};
    std::memcpy(&csw, ops.xfers[index].data.data(), sizeof(CSW));
    EXPECT_EQ(csw.dCSWTag, 0x4444u);
    EXPECT_EQ(csw.bCSWStatus, 0u);

    gadget.stop();
}
