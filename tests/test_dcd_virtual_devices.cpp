// 具体虚拟设备（UAC/UVC）在 DCD 传输层上的集成测试：验证硬件节拍下
// 设备类直接按帧产出/消费数据，不启动软件调度器；与 test_dcd_gadget 的
// 传输层契约测试分开，避免把设备类知识混进 DCD 后端测试。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "dcd_test_utils.h"

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/UacConstants.h"
#include "usbipdcpp/device/UacFunction.h"
#include "usbipdcpp/device/UvcCameraFunction.h"
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/MemoryBackend.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"

using namespace usbipdcpp;
using namespace usbipdcpp::dcd;
using namespace usbipdcpp::device;
using namespace usbipdcpp::test;

namespace {

/// 只接收完成、不关心内容的会话桩
class StubResponder final : public TransferResponder {
public:
    void submit(TransferCompletion &&) override {
    }

    void stop_transfer() override {
    }
};

/// 记录写入内容的音频汇：只支持单声道 16 位 48000
struct RecordingSink final : public AudioSink {
    std::vector<AudioFormatInfo> supported_formats() const override {
        return {{1, 16, 48000}};
    }

    AudioFormatInfo current_format() const override {
        return format;
    }

    bool set_format(std::uint16_t channels, std::uint8_t bits_per_sample, std::uint32_t sample_rate) override {
        if (bits_per_sample != 16 || channels != 1) {
            return false;
        }
        format = {channels, bits_per_sample, sample_rate};
        return true;
    }

    void write_pcm(const std::uint8_t *data, std::size_t size) override {
        pcm.insert(pcm.end(), data, data + size);
    }

    AudioFormatInfo format{1, 16, 48000};
    data_type pcm;
};

void post_standard_setup(DcdGadget &gadget, std::uint8_t request_type, std::uint8_t request,
                         std::uint16_t value, std::uint16_t index, std::uint16_t length = 0) {
    SetupPacket setup{
            .request_type = request_type,
            .request = request,
            .value = value,
            .index = index,
            .length = length,
    };
    const auto bytes = setup.to_bytes();
    gadget.post_setup(bytes.data());
    gadget.poll();
}

void configure(DcdGadget &gadget) {
    post_standard_setup(gadget, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);
}

void select_alt(DcdGadget &gadget, std::uint16_t index, std::uint16_t alt) {
    post_standard_setup(gadget, 0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), alt, index);
}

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

/// 构造 DCD 上使用的 MSC 设备（High speed，bulk IN 0x81 / OUT 0x02）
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

TEST(TestDcdVirtualDevices, UacIsoInUsesHardwarePacingAndSwitchesPerSession) {
    // 与 UAC 麦克风一致：AC 中断 IN + AS alt0 空 / alt1 ISO IN（全速 bInterval=4）
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOCONTROL,
                    .interface_protocol = 0x00,
                    .endpoints = {{UsbEndpoint{
                            .address = 0x82,
                            .attributes = 0x03,
                            .max_packet_size = 2,
                            .interval = 4,
                    }}},
            },
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOSTREAMING,
                    .interface_protocol = 0x00,
                    .endpoints = {{},
                                  {UsbEndpoint{
                                          .address = 0x81,
                                          .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                                        static_cast<std::uint8_t>(IsoSyncType::Async),
                                          .max_packet_size = 512,
                                          .interval = 4,
                                  }}},
            },
    };
    auto device = UsbDevice::make("/test/dcd_uac", 0x1234, 0x5682, std::move(interfaces), 1, 1, 0,
                                  "/usbipdcpp/dcd_uac", UsbSpeed::Full, 0x0100);
    device->assign_interface_numbers();

    UacMicrophoneFunction function(
            std::make_unique<SineWaveSource>(440, std::vector<std::uint32_t>{48000}, 1, 1.0));
    ASSERT_FALSE(attach_function(*device, function, 0));
    auto *device_handler = dynamic_cast<VirtualDeviceHandler *>(device->handler.get());
    ASSERT_NE(device_handler, nullptr);
    (void) device_handler->setup_interface_handlers();

    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);

    // DCD 在建连前声明硬件节拍，UAC 即使声明需要软件节拍也不能启动调度线程
    EXPECT_EQ(device_handler->get_iso_pacer().pacing(), IsoPacing::Hardware);

    configure(gadget);
    // 切到 AS alt1：ISO IN 端点打开后 UAC 立即产出这一帧的数据
    select_alt(gadget, 1, 1);

    // 硬件节拍下不应经过 4ms 的软件延迟：poll 结束时就已挂到硬件。
    // 全速 bInterval=4，48kHz 单声道 16bit → 每帧 384 字节
    const auto index = find_last_xfer(ops, 0x81);
    ASSERT_NE(index, std::string::npos);
    EXPECT_EQ(ops.xfers[index].length, 384);
    EXPECT_EQ(ops.xfers[index].kind, XferKind::Data);

    // 硬件完成一帧后立刻产出下一帧
    gadget.post_xfer_complete(0x81, 384, 0);
    gadget.poll();
    EXPECT_EQ(count_xfers(ops, 0x81), 2u);

    gadget.stop();

    // 同一个设备改挂到软件后端：新会话应切换回软件节拍
    StubResponder stub;
    device_handler->set_iso_pacing(IsoPacing::Software);
    device_handler->on_new_connection(stub, ec);
    ASSERT_FALSE(ec);
    EXPECT_EQ(device_handler->get_iso_pacer().pacing(), IsoPacing::Software);

    device_handler->on_disconnection(ec);
}

TEST(TestDcdVirtualDevices, UacIsoOutUsesHardwarePacing) {
    // 高速扬声器：AC 中断 IN + AS alt1 ISO OUT 0x01，bInterval=4（1ms）
    std::vector<UsbInterface> interfaces = {
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOCONTROL,
                    .interface_protocol = 0x00,
                    .endpoints = {{UsbEndpoint{
                            .address = 0x82,
                            .attributes = 0x03,
                            .max_packet_size = 2,
                            .interval = 4,
                    }}},
            },
            UsbInterface{
                    .interface_class = CC_AUDIO,
                    .interface_subclass = SC_AUDIOSTREAMING,
                    .interface_protocol = 0x00,
                    .endpoints = {{},
                                  {UsbEndpoint{
                                          .address = 0x01,
                                          .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                                        static_cast<std::uint8_t>(IsoSyncType::Adaptive),
                                          .max_packet_size = 192,
                                          .interval = 4,
                                  }}},
            },
    };
    auto device = UsbDevice::make("/test/dcd_uac_out", 0x1234, 0x5683, std::move(interfaces), 1, 1, 0,
                                  "/usbipdcpp/dcd_uac_out", UsbSpeed::High, 0x0100);
    device->assign_interface_numbers();

    auto sink = std::make_unique<RecordingSink>();
    auto *sink_ptr = sink.get();
    UacSpeakerFunction function(std::move(sink));
    ASSERT_FALSE(attach_function(*device, function, 0));
    auto *device_handler = dynamic_cast<VirtualDeviceHandler *>(device->handler.get());
    ASSERT_NE(device_handler, nullptr);
    (void) device_handler->setup_interface_handlers();

    MockDcd ops;
    DcdGadget gadget(device, ops);
    ops.gadget = &gadget;
    usbipdcpp::error_code ec;
    gadget.start(ec);
    ASSERT_FALSE(ec);
    EXPECT_EQ(device_handler->get_iso_pacer().pacing(), IsoPacing::Hardware);

    configure(gadget);
    select_alt(gadget, 1, 1);

    // 每帧一个 192 字节的接收包；主机送来一帧后模型立即消费并再挂下一帧
    ASSERT_EQ(count_xfers(ops, 0x01, 192), 1u);
    std::vector<std::uint8_t> payload(192);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i);
    }
    ASSERT_TRUE(ops.deliver_out(payload));
    gadget.poll();

    EXPECT_EQ(sink_ptr->pcm, payload);
    EXPECT_EQ(count_xfers(ops, 0x01, 192), 2u);
    EXPECT_FALSE(gadget.stop_requested());
}

TEST(TestDcdVirtualDevices, UvcIsoInUsesHardwarePacing) {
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

TEST(TestDcdVirtualDevices, MscPreArmedInIsHeldAndBotFlowWorks) {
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

TEST(TestDcdVirtualDevices, MscWriteOutRequestUsesDataPhaseHint) {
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

TEST(TestDcdVirtualDevices, MscControlPlaneAndResetRecovery) {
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
