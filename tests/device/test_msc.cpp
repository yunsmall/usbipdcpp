//  MSC Bulk-Only Transport 测试：CBW/CSW、读写、UNMAP、WRITE SAME、
// 直接 I/O 与状态机复位。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/storage_backends/StorageBackend.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/devices/MscTransferOperator.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

namespace {

class MemoryBackend final : public StorageBackend {
public:
    explicit MemoryBackend(std::size_t bytes, bool direct) : storage_(bytes), direct_(direct) {
    }

    std::size_t read(std::uint64_t lba, std::uint16_t count, void *buffer) override {
        const auto offset = static_cast<std::size_t>(lba) * block_size();
        const auto length = static_cast<std::size_t>(count) * block_size();
        if (offset > storage_.size() || length > storage_.size() - offset) {
            return 0;
        }
        std::memcpy(buffer, storage_.data() + offset, length);
        return length;
    }

    std::size_t write(std::uint64_t lba, std::uint16_t count, const void *data) override {
        const auto offset = static_cast<std::size_t>(lba) * block_size();
        const auto length = static_cast<std::size_t>(count) * block_size();
        if (offset > storage_.size() || length > storage_.size() - offset) {
            return 0;
        }
        std::memcpy(storage_.data() + offset, data, length);
        return length;
    }

    void punch_hole(std::uint64_t lba, std::uint64_t count) override {
        ++punch_calls;
        const auto offset = static_cast<std::size_t>(lba) * block_size();
        const auto length = static_cast<std::size_t>(count) * block_size();
        if (offset <= storage_.size() && length <= storage_.size() - offset) {
            std::fill(storage_.begin() + static_cast<std::ptrdiff_t>(offset),
                      storage_.begin() + static_cast<std::ptrdiff_t>(offset + length), 0);
        }
    }

    void *get_direct_buffer(std::uint64_t lba) override {
        if (!direct_) {
            return nullptr;
        }
        return storage_.data() + static_cast<std::size_t>(lba) * block_size();
    }

    bool recv_direct(std::uint64_t lba, std::size_t offset, std::size_t length, intptr_t,
                     std::error_code &ec) override {
        if (!direct_recv_) {
            return false;
        }
        const auto file_offset = static_cast<std::size_t>(lba) * block_size() + offset;
        if (file_offset > storage_.size() || length > storage_.size() - file_offset ||
            socket_data_.size() < length) {
            ec = std::make_error_code(std::errc::io_error);
            return false;
        }
        // 模拟后端把 socket 数据直接落进映射内存
        std::memcpy(storage_.data() + file_offset, socket_data_.data(), length);
        return true;
    }

    [[nodiscard]] std::uint64_t block_count() const override {
        return storage_.size() / block_size();
    }

    [[nodiscard]] std::uint32_t block_size() const override {
        return 512;
    }

    bool send_direct(std::uint64_t lba, std::size_t offset, std::size_t length, intptr_t,
                     std::error_code &ec) override {
        if (!direct_send_) {
            return false;
        }
        const auto file_offset = static_cast<std::size_t>(lba) * block_size() + offset;
        if (file_offset > storage_.size() || length > storage_.size() - file_offset) {
            ec = std::make_error_code(std::errc::io_error);
            return false;
        }
        sent_data_.assign(storage_.begin() + static_cast<std::ptrdiff_t>(file_offset),
                          storage_.begin() + static_cast<std::ptrdiff_t>(file_offset + length));
        return true;
    }

    std::vector<std::uint8_t> storage_;
    std::vector<std::uint8_t> socket_data_;
    std::vector<std::uint8_t> sent_data_;
    bool direct_ = false;
    bool direct_recv_ = false;
    bool direct_send_ = false;
    std::uint32_t punch_calls = 0;
};

UsbDevice make_device() {
    auto device =
            UsbDevice::make("1-1", 0x1234, 0x5678, {MscBulkOnlyHandler::make_interface(0x81, 0x01)});
    return *device;
}

/// 记录 direct OUT complete 调用，用来验证回退路径恰好回调一次 NOT_CONSUMED
class TrackingMscHandler final : public MscBulkOnlyHandler {
public:
    using MscBulkOnlyHandler::MscBulkOnlyHandler;

    bool start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) override {
        if (!MscBulkOnlyHandler::start_direct_out(address, length, sink)) {
            return false;
        }
        original_complete = sink.complete;
        original_context = sink.context;
        sink.complete = &TrackingMscHandler::track_complete;
        sink.context = this;
        return true;
    }

    int complete_calls = 0;
    std::uint32_t last_status = 0;

private:
    static void track_complete(void *context, std::size_t actual, std::uint32_t status) noexcept {
        auto *self = static_cast<TrackingMscHandler *>(context);
        ++self->complete_calls;
        self->last_status = status;
        if (self->original_complete != nullptr) {
            self->original_complete(self->original_context, actual, status);
        }
    }

    void (*original_complete)(void *, std::size_t, std::uint32_t) noexcept = nullptr;
    void *original_context = nullptr;
};

struct MscFixture {
    static constexpr std::uint8_t in_ep = 0x81;
    static constexpr std::uint8_t out_ep = 0x01;

    UsbDevice device = make_device();
    std::unique_ptr<MemoryBackend> backend_owner;
    MemoryBackend *backend = nullptr;
    TrackingMscHandler handler;
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers;
    DeviceHandler core{device};

    explicit MscFixture(bool direct, bool read_only = false, std::uint64_t blocks = 16,
                        MscConfig config = {}) :
        backend_owner(std::make_unique<MemoryBackend>(blocks * 512, direct)),
        backend(backend_owner.get()),
        handler(device.interfaces.front(), std::move(backend_owner), config, read_only),
        handlers{test_support::non_owning(handler)}, core(device) {
        core.bind_interface(0, handlers[0]);
        EXPECT_FALSE(core.setup_interface_handlers());
        SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }

    static void send_cbw_on(DeviceHandler &core, std::uint8_t cmd, std::uint32_t data_length,
                            bool data_in, std::span<const std::uint8_t> cdb = {},
                            std::uint32_t tag = 0x12345678) {
        ASSERT_TRUE(core.can_receive(out_ep, 0));
        CBW cbw{};
        cbw.dCBWSignature = CBW_SIGNATURE;
        cbw.dCBWTag = tag;
        cbw.dCBWDataTransferLength = data_length;
        cbw.bmCBWFlags = data_in ? 0x80 : 0x00;
        cbw.bCBWCBLength = 16;
        cbw.CBWCB[0] = cmd;
        if (!cdb.empty()) {
            std::memcpy(cbw.CBWCB, cdb.data(), std::min(cdb.size(), sizeof(cbw.CBWCB)));
        }
        core.write_out(out_ep, {reinterpret_cast<const std::uint8_t *>(&cbw), sizeof(cbw)});
    }

    void send_cbw(std::uint8_t cmd, std::uint32_t data_length, bool data_in,
                  std::span<const std::uint8_t> cdb = {}) {
        send_cbw_on(core, cmd, data_length, data_in, cdb);
    }

    void send_cbw_bytes(std::span<const std::uint8_t> bytes) {
        ASSERT_TRUE(core.can_receive(out_ep, 0));
        core.write_out(out_ep, bytes);
    }

    std::vector<std::uint8_t> read_in(std::size_t total) {
        std::vector<std::uint8_t> result;
        std::array<std::uint8_t, 1024> chunk{};
        while (result.size() < total) {
            const auto request = std::min(chunk.size(), total - result.size());
            const auto r = core.read_in(in_ep, std::span<std::uint8_t>(chunk.data(), request));
            if (r.status != InStatus::Data || r.length == 0) {
                break;
            }
            result.insert(result.end(), chunk.begin(),
                          chunk.begin() + static_cast<std::ptrdiff_t>(r.length));
        }
        return result;
    }

    CSW read_csw() {
        CSW csw{};
        const auto r = core.read_in(in_ep, {reinterpret_cast<std::uint8_t *>(&csw), sizeof(csw)});
        EXPECT_EQ(r.status, InStatus::Data);
        EXPECT_EQ(r.length, sizeof(csw));
        return csw;
    }

    void write_out(std::span<const std::uint8_t> data) {
        ASSERT_TRUE(core.can_receive(out_ep, 0));
        core.write_out(out_ep, data);
    }
};

std::array<std::uint8_t, 16> rw10_cdb(std::uint8_t opcode, std::uint32_t lba, std::uint16_t count) {
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = opcode;
    put_be32(cdb.data() + 2, lba);
    put_be16(cdb.data() + 7, count);
    return cdb;
}

/// 模拟主机 CLEAR_FEATURE(ENDPOINT_HALT)
void clear_endpoint_halt(DeviceHandler &core, std::uint8_t endpoint) {
    const SetupPacket clear_halt{
            .request_type = 0x02, // Standard | Endpoint | Host-to-device
            .request = 0x01,      // CLEAR_FEATURE
            .value = 0,           // ENDPOINT_HALT
            .index = endpoint,
            .length = 0,
    };
    EXPECT_EQ(core.control(clear_halt, {}, {}).action, ControlAction::Handled);
}

/// 模拟主机 Reset Recovery 的第一步：Bulk-Only Mass Storage Reset
void bulk_only_reset(DeviceHandler &core) {
    const SetupPacket reset{
            .request_type = 0x21,
            .request = 0xFF,
            .value = 0,
            .index = 0,
            .length = 0,
    };
    EXPECT_EQ(core.control(reset, {}, {}).action, ControlAction::Handled);
}

} // namespace

TEST(MscBulkOnly, ConfiguresBulkEndpoints) {
    MscFixture f(false);
    ASSERT_EQ(f.core.active_endpoints().size(), 2u);
    EXPECT_EQ(f.core.active_endpoints()[0].endpoint.address, MscFixture::in_ep);
    EXPECT_EQ(f.core.active_endpoints()[1].endpoint.address, MscFixture::out_ep);
}

TEST(MscBulkOnly, GetMaxLun) {
    MscFixture f(false);
    std::array<std::uint8_t, 1> buffer{};
    const SetupPacket setup{
            .request_type = 0xA1, // IN | Class | Interface
            .request = 0xFE,
            .value = 0,
            .index = 0,
            .length = 1,
    };
    const auto result = f.core.control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 1u);
    EXPECT_EQ(buffer[0], 0);
}

TEST(MscBulkOnly, TestUnitReady) {
    MscFixture f(false);
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    const auto csw = f.read_csw();
    EXPECT_EQ(csw.dCSWSignature, CSW_SIGNATURE);
    EXPECT_EQ(csw.dCSWTag, 0x12345678u);
    EXPECT_EQ(csw.bCSWStatus, 0);
    EXPECT_EQ(csw.dCSWDataResidue, 0u);
}

TEST(MscBulkOnly, ReadCapacity10) {
    MscFixture f(false, false, 100);
    f.send_cbw(ScsiCmd::ReadCapacity10, 8, true);
    const auto data = f.read_in(8);
    ASSERT_EQ(data.size(), 8u);
    EXPECT_EQ(get_be32(data.data()), 99u);
    EXPECT_EQ(get_be32(data.data() + 4), 512u);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, Read10Staging) {
    MscFixture f(false);
    for (std::size_t i = 0; i < 1024; ++i) {
        f.backend->storage_[2 * 512 + i] = static_cast<std::uint8_t>(i);
    }

    const auto cdb = rw10_cdb(ScsiCmd::Read10, 2, 2);
    f.send_cbw(ScsiCmd::Read10, 1024, true, cdb);

    const auto data = f.read_in(1024);
    ASSERT_EQ(data.size(), 1024u);
    EXPECT_EQ(data[0], 0);
    EXPECT_EQ(data[1], 1);
    EXPECT_EQ(data[511], 255);
    EXPECT_EQ(data[512], 0);
    EXPECT_EQ(data[513], 1);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, Read10DirectIo) {
    MscFixture f(true);
    for (std::size_t i = 0; i < 1024; ++i) {
        f.backend->storage_[3 * 512 + i] = static_cast<std::uint8_t>(0xA0 + (i % 16));
    }

    const auto cdb = rw10_cdb(ScsiCmd::Read10, 3, 2);
    f.send_cbw(ScsiCmd::Read10, 1024, true, cdb);

    DirectIoSource source;
    ASSERT_TRUE(f.core.start_direct_in(MscFixture::in_ep, 1024, source));
    EXPECT_EQ(source.length, 1024u);
    ASSERT_FALSE(source.memory.empty());
    EXPECT_EQ(source.memory[0], 0xA0);
    EXPECT_EQ(source.memory[1], 0xA1);
    // 直接 I/O 的内容就是后端映射内存，无需拷贝
    EXPECT_EQ(source.memory.data(), f.backend->storage_.data() + 3 * 512);
    source.complete(source.context, 1024, 0);

    // 数据阶段已结束，下一次 IN 是 CSW
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, Write10Staging) {
    MscFixture f(false);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 5, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);

    std::array<std::uint8_t, 512> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i ^ 0x5A);
    }
    f.write_out(payload);

    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
    EXPECT_EQ(std::vector<std::uint8_t>(f.backend->storage_.begin() + 5 * 512,
                                        f.backend->storage_.begin() + 6 * 512),
              std::vector<std::uint8_t>(payload.begin(), payload.end()));
}

TEST(MscBulkOnly, OutTransferLengthHintTracksDataStage) {
    MscFixture f(false);
    EXPECT_EQ(f.core.next_out_transfer_length(MscFixture::out_ep), 0U);

    const auto cdb = rw10_cdb(ScsiCmd::Write10, 0, 4);
    f.send_cbw(ScsiCmd::Write10, 4 * 512, false, cdb);
    EXPECT_EQ(f.core.next_out_transfer_length(MscFixture::out_ep), 4U * 512U);

    const std::vector<std::uint8_t> block(512, 0xA5);
    f.write_out(block);
    EXPECT_EQ(f.core.next_out_transfer_length(MscFixture::out_ep), 3U * 512U);

    // 数据阶段结束后不再给提示，传输层回到按包处理
    f.write_out(std::vector<std::uint8_t>(3 * 512, 0x5A));
    EXPECT_EQ(f.core.next_out_transfer_length(MscFixture::out_ep), 0U);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, Write10OverStagingBudget) {
    MscFixture f(false);
    // 9 块 = 4608 字节；零堆暂存预算默认 4096，CBW 解析阶段就要失败
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 0, 9);
    f.send_cbw(ScsiCmd::Write10, 9 * 512, false, cdb);

    if constexpr (config::device_runtime_no_heap) {
        // BOT 1.0 §5.3.2：数据阶段开始前失败时提前 STALL Bulk-Out
        EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::out_ep));
        EXPECT_FALSE(f.core.can_receive(MscFixture::out_ep, 512));
    }
    else {
        // 普通构建按需扩容，整笔 WRITE 正常完成
        std::vector<std::uint8_t> payload(9 * 512, 0x3C);
        f.write_out(payload);
        EXPECT_EQ(f.read_csw().bCSWStatus, 0);
        EXPECT_EQ(f.backend->storage_[0], 0x3C);
    }
}

TEST(MscBulkOnly, Write10DirectIo) {
    MscFixture f(true);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 6, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);

    DirectIoSink sink;
    ASSERT_TRUE(f.core.start_direct_out(MscFixture::out_ep, 512, sink));
    EXPECT_EQ(sink.capacity, 512u);
    ASSERT_FALSE(sink.memory.empty());
    std::fill(sink.memory.begin(), sink.memory.end(), 0xCD);
    // 传输层把数据直接写进了后端映射内存
    EXPECT_EQ(f.backend->storage_[6 * 512], 0xCD);
    sink.complete(sink.context, 512, 0);

    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, DirectOutUnsupportedPlatformCallsNotConsumed) {
    MscFixture f(true);
    f.backend->direct_recv_ = false;
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 0, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);

    MscTransferOperator op(&f.handler);
    TransferRequest request{};
    request.endpoint = MscFixture::out_ep;
    request.transfer_buffer_length = 512;
    TransferHandle handle(op.alloc_transfer_handle(request), &op);
    DirectTransferIo io{.handle = 1};
    std::error_code ec;
    EXPECT_FALSE(op.receive_direct(handle.get(), io, 512, ec));
    EXPECT_FALSE(ec);
    EXPECT_EQ(f.handler.complete_calls, 1);
    EXPECT_EQ(f.handler.last_status, DIRECT_IO_NOT_CONSUMED);

    // 状态未推进：随后仍能正常走直连或普通路径
    DirectIoSink sink;
    EXPECT_TRUE(f.core.start_direct_out(MscFixture::out_ep, 512, sink));
    EXPECT_EQ(sink.capacity, 512u);
}

TEST(MscBulkOnly, DirectOutCapacityMismatchCallsNotConsumed) {
    MscFixture f(true);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 0, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);

    MscTransferOperator op(&f.handler);
    TransferRequest request{};
    request.endpoint = MscFixture::out_ep;
    request.transfer_buffer_length = 1024;
    TransferHandle handle(op.alloc_transfer_handle(request), &op);
    DirectTransferIo io{.handle = 1};
    std::error_code ec;
    // 设备类只肯收 512，请求 1024 时操作器必须回 NOT_CONSUMED 再回退
    EXPECT_FALSE(op.receive_direct(handle.get(), io, 1024, ec));
    EXPECT_FALSE(ec);
    EXPECT_EQ(f.handler.complete_calls, 1);
    EXPECT_EQ(f.handler.last_status, DIRECT_IO_NOT_CONSUMED);
    DirectIoSink sink;
    EXPECT_TRUE(f.core.start_direct_out(MscFixture::out_ep, 512, sink));
}

TEST(MscBulkOnly, DirectInCompleteRunsOnTransferRelease) {
    MscFixture f(true);
    const auto cdb = rw10_cdb(ScsiCmd::Read10, 0, 1);
    f.send_cbw(ScsiCmd::Read10, 512, true, cdb);

    MscTransferOperator op(&f.handler);
    TransferRequest request{};
    request.endpoint = MscFixture::in_ep;
    request.transfer_buffer_length = 512;
    void *raw = op.alloc_transfer_handle(request, {});
    ASSERT_NE(raw, nullptr);
    TransferHandle handle(raw, &op);
    std::array<std::uint8_t, 512> memory{};
    ASSERT_TRUE(op.bind_direct_in(raw, std::span<const std::uint8_t>(memory.data(), memory.size()), 0, 512));

    struct State {
        int calls = 0;
        std::size_t actual = 0;
        std::uint32_t status = 1;
    } state;
    op.set_direct_in_complete(
            raw, 512,
            [](void *context, std::size_t actual, std::uint32_t status) noexcept {
                auto *s = static_cast<State *>(context);
                ++s->calls;
                s->actual = actual;
                s->status = status;
            },
            &state);
    // 直连回调延迟到 transfer 释放（数据发送/处理完成）时才触发
    EXPECT_EQ(state.calls, 0);
    handle.reset();
    EXPECT_EQ(state.calls, 1);
    EXPECT_EQ(state.actual, 512u);
    EXPECT_EQ(state.status, 0u);
}

TEST(MscBulkOnly, ChunkedCbwIsAccumulated) {
    MscFixture f(false);
    CBW cbw{};
    cbw.dCBWSignature = CBW_SIGNATURE;
    cbw.dCBWTag = 0xABCDEF01;
    cbw.CBWCB[0] = ScsiCmd::TestUnitReady;

    const auto bytes = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&cbw),
                                                     sizeof(cbw));
    f.send_cbw_bytes(bytes.first(10));
    // 不足 31 字节时不能提前解析
    auto result = f.core.read_in(MscFixture::in_ep, std::span<std::uint8_t>());
    EXPECT_EQ(result.status, InStatus::NoData);
    f.send_cbw_bytes(bytes.subspan(10));

    const auto csw = f.read_csw();
    EXPECT_EQ(csw.dCSWTag, 0xABCDEF01u);
    EXPECT_EQ(csw.bCSWStatus, 0);
}

TEST(MscBulkOnly, UnmapPunchesHole) {
    MscFixture f(false);
    f.backend->storage_[1 * 512] = 0x11;

    std::array<std::uint8_t, 24> parameters{};
    put_be16(parameters.data(), 22); // 参数列表长度（不含 8 字节头）
    put_be16(parameters.data() + 2, 0);
    put_be64(parameters.data() + 8, 1);
    put_be32(parameters.data() + 16, 2);

    f.send_cbw(ScsiCmd::Unmap, parameters.size(), false);
    f.write_out(parameters);

    const auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 0);
    EXPECT_EQ(f.backend->punch_calls, 1u);
    EXPECT_EQ(f.backend->storage_[1 * 512], 0);
}

TEST(MscBulkOnly, WriteSameFillsRange) {
    MscFixture f(false);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::WriteSame10;
    put_be32(cdb.data() + 2, 2);
    put_be16(cdb.data() + 7, 3);

    f.send_cbw(ScsiCmd::WriteSame10, 512, false, cdb);
    std::array<std::uint8_t, 512> pattern{};
    pattern.fill(0xAB);
    f.write_out(pattern);

    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
    for (std::size_t block = 2; block < 5; ++block) {
        EXPECT_EQ(f.backend->storage_[block * 512], 0xAB);
        EXPECT_EQ(f.backend->storage_[block * 512 + 511], 0xAB);
    }
    EXPECT_EQ(f.backend->storage_[5 * 512], 0);
}

TEST(MscBulkOnly, OutOfRangeReadReportsSense) {
    MscFixture f(false, false, 16);
    const auto cdb = rw10_cdb(ScsiCmd::Read10, 100, 1);
    f.send_cbw(ScsiCmd::Read10, 512, true, cdb);
    // BOT 1.0 §6.7.2：数据阶段未开始就失败，可提前 STALL Bulk-In；主机
    // ClearFeature 后读取 CSW
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::in_ep));
    std::array<std::uint8_t, 512> buffer{};
    EXPECT_EQ(f.core.read_in(MscFixture::in_ep, buffer).status, InStatus::NoData);
    clear_endpoint_halt(f.core, MscFixture::in_ep);
    auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 1);
    EXPECT_EQ(csw.dCSWDataResidue, 512u);

    // REQUEST SENSE 返回上一条命令的失败原因
    std::array<std::uint8_t, 16> sense_cdb{};
    sense_cdb[0] = ScsiCmd::RequestSense;
    f.send_cbw(ScsiCmd::RequestSense, 18, true, sense_cdb);
    const auto sense = f.read_in(18);
    ASSERT_EQ(sense.size(), 18u);
    EXPECT_EQ(sense[0], 0x70);
    EXPECT_EQ(sense[2], static_cast<std::uint8_t>(ScsiSenseKey::IllegalRequest));
    EXPECT_EQ(sense[12], static_cast<std::uint8_t>(ScsiAsc::LogicalBlockAddressOutOfRange));
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, BulkOnlyResetClearsState) {
    MscFixture f(false);
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    // 不读 CSW，状态机停在 Status

    const SetupPacket reset{
            .request_type = 0x21, // OUT | Class | Interface
            .request = 0xFF,
            .value = 0,
            .index = 0,
            .length = 0,
    };
    ASSERT_EQ(f.core.control(reset, {}, {}).action, ControlAction::Handled);

    // 复位后没有待发的 CSW
    std::array<std::uint8_t, 13> buffer{};
    EXPECT_EQ(f.core.read_in(MscFixture::in_ep, buffer).status, InStatus::NoData);

    // 新命令能正常执行
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, InvalidCbwStallsUntilResetRecovery) {
    MscFixture f(false);
    CBW cbw{};
    cbw.dCBWSignature = 0xDEADBEEF;
    cbw.dCBWTag = 7;
    f.send_cbw_bytes({reinterpret_cast<const std::uint8_t *>(&cbw), sizeof(cbw)});

    // BOT 1.0 §6.6.1：无效 CBW → STALL Bulk-In 和 Bulk-Out，不返回 CSW，
    // 状态保持到主机执行 Reset Recovery
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::in_ep));
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::out_ep));
    EXPECT_FALSE(f.core.can_receive(MscFixture::out_ep, 0));
    std::array<std::uint8_t, 13> buffer{};
    EXPECT_EQ(f.core.read_in(MscFixture::in_ep, buffer).status, InStatus::NoData);

    // Reset Recovery 之前清 halt 必须被拒绝（DeviceHandler 清掉后设备类立即重新置上）
    clear_endpoint_halt(f.core, MscFixture::in_ep);
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::in_ep));

    // Reset Recovery：Bulk-Only Reset + ClearFeature HALT（两条 bulk 端点）
    bulk_only_reset(f.core);
    clear_endpoint_halt(f.core, MscFixture::in_ep);
    clear_endpoint_halt(f.core, MscFixture::out_ep);
    EXPECT_FALSE(f.core.is_endpoint_halted(MscFixture::in_ep));
    EXPECT_FALSE(f.core.is_endpoint_halted(MscFixture::out_ep));

    // 恢复后新命令正常
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, ReadOnlyRejectsWrite) {
    MscFixture f(false, true);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 1, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);
    // BOT 1.0 §6.7.3 case (9)：拒绝写命令时提前 STALL Bulk-Out，主机
    // ClearFeature 后读取 CSW
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::out_ep));
    EXPECT_FALSE(f.core.can_receive(MscFixture::out_ep, 0));
    clear_endpoint_halt(f.core, MscFixture::out_ep);
    auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 1);
    EXPECT_EQ(csw.dCSWDataResidue, 512u);

    std::array<std::uint8_t, 16> sense_cdb{};
    sense_cdb[0] = ScsiCmd::RequestSense;
    f.send_cbw(ScsiCmd::RequestSense, 18, true, sense_cdb);
    const auto sense = f.read_in(18);
    ASSERT_EQ(sense.size(), 18u);
    EXPECT_EQ(sense[2], static_cast<std::uint8_t>(ScsiSenseKey::DataProtect));
    EXPECT_EQ(sense[12], static_cast<std::uint8_t>(ScsiAsc::WriteProtected));
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

// ==================== SCSI 命令细节 ====================

TEST(MscBulkOnly, InquiryStandardReturnsIdentifiers) {
    MscFixture f(false, false, 8,
                 MscConfig{.vendor = "TestVend", .product = "TestProduct1234", .revision = "1.2",
                           .serial = "SN001"});
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Inquiry;
    cdb[4] = 36;
    f.send_cbw(ScsiCmd::Inquiry, 36, true, cdb);
    const auto data = f.read_in(36);
    ASSERT_EQ(data.size(), 36u);
    EXPECT_EQ(data[0], 0x00); // 直接访问块设备
    EXPECT_EQ(data[1], 0x80); // 可移动介质
    EXPECT_EQ(data[2], 0x07); // SPC-5
    EXPECT_EQ(data[3], 0x02); // HiSup=0、响应格式 2
    EXPECT_EQ(data[4], 31);   // 附加长度
    EXPECT_EQ(std::string(data.begin() + 8, data.begin() + 16), "TestVend");
    EXPECT_EQ(std::string(data.begin() + 16, data.begin() + 32), "TestProduct1234 ");
    EXPECT_EQ(std::string(data.begin() + 32, data.begin() + 36), "1.2 ");
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, InquiryVpdSupportedPages) {
    MscFixture f(false);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Inquiry;
    cdb[1] = 0x01; // EVPD
    cdb[2] = 0x00;
    cdb[4] = 9;
    f.send_cbw(ScsiCmd::Inquiry, 9, true, cdb);
    const auto data = f.read_in(9);
    ASSERT_EQ(data.size(), 9u);
    EXPECT_EQ(data[1], 0x00);
    EXPECT_EQ(data[3], 5);
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 4, data.end())),
              (std::vector<std::uint8_t>{0x00, 0x80, 0xB0, 0xB1, 0xB2}));
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, InquiryVpdUnitSerialNumber) {
    MscFixture f(false, false, 8, MscConfig{.serial = "SN001"});
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Inquiry;
    cdb[1] = 0x01;
    cdb[2] = 0x80;
    cdb[4] = 9;
    f.send_cbw(ScsiCmd::Inquiry, 9, true, cdb);
    const auto data = f.read_in(9);
    ASSERT_EQ(data.size(), 9u);
    EXPECT_EQ(data[1], 0x80);
    // PAGE LENGTH 在 byte 2-3 大端（内核 scsi_get_vpd_page 按 be16 读取）
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 2, data.begin() + 4)),
              (std::vector<std::uint8_t>{0x00, 0x05}));
    EXPECT_EQ(std::string(data.begin() + 4, data.end()), "SN001");
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, InquiryVpdBlockLimits) {
    MscFixture f(false);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Inquiry;
    cdb[1] = 0x01;
    cdb[2] = 0xB0;
    cdb[4] = 64;
    f.send_cbw(ScsiCmd::Inquiry, 64, true, cdb);
    const auto data = f.read_in(64);
    ASSERT_EQ(data.size(), 64u);
    EXPECT_EQ(data[1], 0xB0);
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 2, data.begin() + 4)),
              (std::vector<std::uint8_t>{0x00, 0x3C})); // 页长度 60
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 20, data.begin() + 24)),
              (std::vector<std::uint8_t>{0x00, 0x01, 0x00, 0x00}));
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 24, data.begin() + 28)),
              (std::vector<std::uint8_t>{0x00, 0x00, 0x00, 0x40}));
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 28, data.begin() + 32)),
              (std::vector<std::uint8_t>{0x00, 0x00, 0x00, 0x08}));
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 32, data.begin() + 36)),
              (std::vector<std::uint8_t>{0x80, 0x00, 0x00, 0x08}));
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 36, data.begin() + 44)),
              (std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0, 0xFF, 0xFF}));
    EXPECT_EQ(data[5], 0x00);
    for (std::size_t i = 44; i < 64; ++i) {
        EXPECT_EQ(data[i], 0x00) << "byte " << i;
    }
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, InquiryVpdBlockDeviceCharacteristics) {
    MscFixture f(false);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Inquiry;
    cdb[1] = 0x01;
    cdb[2] = 0xB1;
    cdb[4] = 64;
    f.send_cbw(ScsiCmd::Inquiry, 64, true, cdb);
    const auto data = f.read_in(64);
    ASSERT_EQ(data.size(), 64u);
    EXPECT_EQ(data[1], 0xB1);
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 2, data.begin() + 4)),
              (std::vector<std::uint8_t>{0x00, 0x3C}));
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 4, data.begin() + 6)),
              (std::vector<std::uint8_t>{0x00, 0x01})); // 非旋转介质
    for (std::size_t i = 6; i < 64; ++i) {
        EXPECT_EQ(data[i], 0x00) << "byte " << i;
    }
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, InquiryVpdLogicalBlockProvisioning) {
    MscFixture f(false);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Inquiry;
    cdb[1] = 0x01;
    cdb[2] = 0xB2;
    cdb[4] = 8;
    f.send_cbw(ScsiCmd::Inquiry, 8, true, cdb);
    const auto data = f.read_in(8);
    ASSERT_EQ(data.size(), 8u);
    EXPECT_EQ(data[1], 0xB2);
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 2, data.begin() + 4)),
              (std::vector<std::uint8_t>{0x00, 0x04}));
    EXPECT_EQ(data[4], 0x00);
    EXPECT_EQ(data[5], LBP_FLAG_LBPU | LBP_FLAG_LBPWS | LBP_FLAG_LBPWS10 | LBP_FLAG_LBPRZ_ZERO);
    EXPECT_EQ(data[6], PROVISIONING_TYPE_THIN);
    EXPECT_EQ(data[7], 0x00);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, ReadCapacity16ReportsLbpmeAndLbprz) {
    MscFixture f(false, false, 8);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::ReadCapacity16;
    f.send_cbw(ScsiCmd::ReadCapacity16, 32, true, cdb);
    const auto data = f.read_in(32);
    ASSERT_EQ(data.size(), 32u);
    EXPECT_EQ(get_be64(data.data()), 7u); // last LBA
    EXPECT_EQ(get_be32(data.data() + 8), 512u);
    EXPECT_EQ(data[14], static_cast<std::uint8_t>(RC16_LBPME | RC16_LBPRZ));
    EXPECT_EQ(data[15], 0x00);
    EXPECT_EQ(data[12], 0x00);
    EXPECT_EQ(data[13], 0x00);
    for (std::size_t i = 16; i < 32; ++i) {
        EXPECT_EQ(data[i], 0x00) << "byte " << i;
    }
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, ReadFormatCapacitiesUsesShiftedFormatType) {
    MscFixture f(false, false, 8);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::ReadFormatCapacities;
    f.send_cbw(ScsiCmd::ReadFormatCapacities, 12, true, cdb);
    const auto data = f.read_in(12);
    ASSERT_EQ(data.size(), 12u);
    EXPECT_EQ(data[3], 0x08); // 容量列表长度
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 4, data.begin() + 8)),
              (std::vector<std::uint8_t>{0, 0, 0, 8}));
    EXPECT_EQ(data[8], static_cast<std::uint8_t>(ScsiFormatType::FormattedMedia) << 2);
    EXPECT_EQ((std::vector<std::uint8_t>(data.begin() + 9, data.begin() + 12)),
              (std::vector<std::uint8_t>{0, 2, 0}));
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

namespace {

/// 没有后端时的最小设备（验证 READ CAPACITY 不能解引用空指针）
struct NoBackendMscFixture {
    UsbDevice device = make_device();
    MscBulkOnlyHandler handler{device.interfaces.front(), nullptr};
    DeviceHandler core{device};

    NoBackendMscFixture() {
        core.bind_interface(0, test_support::non_owning(handler));
        EXPECT_FALSE(core.setup_interface_handlers());
        const SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }
};

} // namespace

TEST(MscBulkOnly, ReadCapacityWithoutBackendReportsOneBlock) {
    NoBackendMscFixture f;
    MscFixture::send_cbw_on(f.core, ScsiCmd::ReadCapacity10, 8, true, {}, 0);
    std::array<std::uint8_t, 8> buffer{};
    ASSERT_EQ(f.core.read_in(MscFixture::in_ep, buffer).status, InStatus::Data);
    EXPECT_EQ(get_be32(buffer.data()), 0u);
    EXPECT_EQ(get_be32(buffer.data() + 4), 512u);
}

TEST(MscBulkOnly, ReadCapacity16WithoutBackendReportsOneBlock) {
    NoBackendMscFixture f;
    MscFixture::send_cbw_on(f.core, ScsiCmd::ReadCapacity16, 32, true, {}, 0);
    std::array<std::uint8_t, 32> buffer{};
    ASSERT_EQ(f.core.read_in(MscFixture::in_ep, buffer).status, InStatus::Data);
    EXPECT_EQ(get_be64(buffer.data()), 0u);
    EXPECT_EQ(get_be32(buffer.data() + 8), 512u);
}

TEST(MscBulkOnly, UnsupportedCommandFails) {
    MscFixture f(false);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = 0x7F;
    f.send_cbw(0x7F, 1024, true, cdb);
    // 未实现命令：BOT 1.0 §6.7.2，提前 STALL Bulk-In，清 halt 后读 CSW
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::in_ep));
    clear_endpoint_halt(f.core, MscFixture::in_ep);
    const auto csw = f.read_csw();
    EXPECT_EQ(csw.dCSWTag, 0x12345678u);
    EXPECT_EQ(csw.bCSWStatus, 1);
    EXPECT_EQ(csw.dCSWDataResidue, 1024u);
}

TEST(MscBulkOnly, ReadWriteLbaPlusCountOverflowRejected) {
    MscFixture f(false, false, 1024);
    const auto read_cdb = rw10_cdb(ScsiCmd::Read10, 0xFFFFFFFFu, 1);
    f.send_cbw(ScsiCmd::Read10, 512, true, read_cdb);
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::in_ep));
    clear_endpoint_halt(f.core, MscFixture::in_ep);
    auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 1);
    EXPECT_EQ(csw.dCSWDataResidue, 512u);

    const auto write_cdb = rw10_cdb(ScsiCmd::Write10, 0xFFFFFFFFu, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, write_cdb);
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::out_ep));
    clear_endpoint_halt(f.core, MscFixture::out_ep);
    csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 1);
    EXPECT_EQ(csw.dCSWDataResidue, 512u);
}

TEST(MscBulkOnly, UnmapOutOfRangeFailsWithoutPunching) {
    MscFixture f(false, false, 8);
    std::array<std::uint8_t, 24> parameters{};
    put_be16(parameters.data(), 22);
    put_be64(parameters.data() + 8, 100); // 超出 8 块容量
    put_be32(parameters.data() + 16, 1);
    f.send_cbw(ScsiCmd::Unmap, parameters.size(), false);
    f.write_out(parameters);
    EXPECT_EQ(f.read_csw().bCSWStatus, 1);
    EXPECT_EQ(f.backend->punch_calls, 0u);
}

TEST(MscBulkOnly, WriteSameResidueDoesNotLeakToNextCommand) {
    MscFixture f(false, false, 8);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = 0x93; // WRITE SAME(16)
    cdb[9] = 1;
    cdb[13] = 1;
    f.send_cbw(0x93, 1024, false, cdb);
    std::array<std::uint8_t, 512> pattern{};
    pattern.fill(0x5A);
    f.write_out(pattern);
    // 声明 1024 但只处理 1 块：BOT 1.0 §6.7.3 case (11) 提前 STALL Bulk-Out
    EXPECT_TRUE(f.core.is_endpoint_halted(MscFixture::out_ep));
    clear_endpoint_halt(f.core, MscFixture::out_ep);
    auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 0);
    EXPECT_EQ(csw.dCSWDataResidue, 512u);

    // 下一条无数据阶段命令的残留必须从 0 开始
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 0);
    EXPECT_EQ(csw.dCSWDataResidue, 0u);
}

TEST(MscBulkOnly, Read10AcrossMultipleInRequests) {
    MscFixture f(false);
    for (std::size_t i = 0; i < 1024; ++i) {
        f.backend->storage_[i] = static_cast<std::uint8_t>(i);
    }
    const auto cdb = rw10_cdb(ScsiCmd::Read10, 0, 2);
    f.send_cbw(ScsiCmd::Read10, 1024, true, cdb);

    std::array<std::uint8_t, 512> first{};
    std::array<std::uint8_t, 512> second{};
    ASSERT_EQ(f.core.read_in(MscFixture::in_ep, first).status, InStatus::Data);
    ASSERT_EQ(f.core.read_in(MscFixture::in_ep, second).status, InStatus::Data);
    EXPECT_EQ(first[0], 0);
    EXPECT_EQ(first[511], 0xFF);
    EXPECT_EQ(second[0], 0);
    EXPECT_EQ(second[511], 0xFF);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, ZeroLengthOutZlpDoesNotPolluteBotState) {
    MscFixture f(false);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 0, 8);
    f.send_cbw(ScsiCmd::Write10, 4096, false, cdb);
    std::array<std::uint8_t, 4096> payload{};
    payload.fill(0x3C);
    f.write_out(payload);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);

    // 独立 ZLP 不能当成下一条 CBW 的 0 字节
    f.write_out({});
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, SetConfigurationResetsBotState) {
    MscFixture f(false);
    // READ10 进入 DataIn，不取数据
    const auto cdb = rw10_cdb(ScsiCmd::Read10, 0, 1);
    f.send_cbw(ScsiCmd::Read10, 512, true, cdb);

    const SetupPacket set_config{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    ASSERT_EQ(f.core.control(set_config, {}, {}).action, ControlAction::Handled);
    std::array<std::uint8_t, 13> buffer{};
    EXPECT_EQ(f.core.read_in(MscFixture::in_ep, buffer).status, InStatus::NoData);

    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, SetInterfaceRejectsNonZeroAlt) {
    MscFixture f(false);
    const SetupPacket set_alt1{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    EXPECT_EQ(f.core.control(set_alt1, {}, {}).action, ControlAction::Stall);
    const SetupPacket set_alt0{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
            .value = 0,
            .index = 0,
            .length = 0,
    };
    EXPECT_EQ(f.core.control(set_alt0, {}, {}).action, ControlAction::Handled);
}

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

struct BridgeMscFixture {
    static constexpr std::uint8_t in_ep = 0x81;
    static constexpr std::uint8_t out_ep = 0x01;

    UsbDevice device = make_device();
    std::unique_ptr<MemoryBackend> backend_owner;
    MemoryBackend *backend = nullptr;
    MscBulkOnlyHandler handler;
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> handlers;
    DeviceHandler core{device};
    CollectingResponder responder;
    VirtualDeviceUrbBridge bridge;

    explicit BridgeMscFixture(bool direct) :
        backend_owner(std::make_unique<MemoryBackend>(16 * 512, direct)), backend(backend_owner.get()),
        handler(device.interfaces.front(), std::move(backend_owner)),
        handlers{test_support::non_owning(handler)}, core(device),
        bridge(device, test_support::non_owning(core)) {
        core.bind_interface(0, handlers[0]);
        EXPECT_FALSE(core.setup_interface_handlers());
        error_code ec = bridge.start(responder, IsoPacing::Software);
        EXPECT_FALSE(ec);
        SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
        responder.take();
    }

    void submit_urb(std::uint32_t id, std::uint8_t address, std::span<const std::uint8_t> data,
                    std::uint32_t length) {
        TransferRequest request{
                .id = id,
                .endpoint = address,
                .transfer_flags = 0,
                .transfer_buffer_length = length,
        };
        auto *leaf = bridge.operator_for_endpoint(address);
        void *raw = leaf->alloc_transfer_handle(request);
        ASSERT_NE(raw, nullptr);
        TransferHandle transfer(raw, leaf);
        if (!data.empty()) {
            auto buffer = leaf->transfer_buffer(raw);
            ASSERT_GE(buffer.size(), data.size());
            std::memcpy(buffer.data(), data.data(), data.size());
            leaf->set_actual_length(raw, data.size());
            leaf->payload_received(raw, data.size());
        }
        const UsbEndpoint endpoint{
                .address = address,
                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                .max_packet_size = 512,
                .interval = 0,
        };
        const error_code ec = bridge.receive_urb(request, std::move(transfer), endpoint);
        EXPECT_FALSE(ec);
    }

    void submit_cbw(std::uint32_t id, std::uint8_t cmd, std::uint32_t data_length, bool data_in,
                    std::span<const std::uint8_t> cdb = {}) {
        CBW cbw{};
        cbw.dCBWSignature = CBW_SIGNATURE;
        cbw.dCBWTag = id;
        cbw.dCBWDataTransferLength = data_length;
        cbw.bmCBWFlags = data_in ? 0x80 : 0x00;
        cbw.bCBWCBLength = 16;
        cbw.CBWCB[0] = cmd;
        if (!cdb.empty()) {
            std::memcpy(cbw.CBWCB, cdb.data(), std::min(cdb.size(), sizeof(cbw.CBWCB)));
        }
        submit_urb(id, out_ep, {reinterpret_cast<const std::uint8_t *>(&cbw), sizeof(cbw)}, sizeof(cbw));
    }

    /// 模拟传输层在 receive_urb 之前走 receive_direct（socket → 后端映射内存）
    void submit_out_direct(std::uint32_t id, std::uint32_t length) {
        TransferRequest request{
                .id = id,
                .endpoint = out_ep,
                .transfer_flags = 0,
                .transfer_buffer_length = length,
        };
        auto *leaf = bridge.operator_for_endpoint(out_ep);
        void *raw = leaf->alloc_transfer_handle(request);
        ASSERT_NE(raw, nullptr);
        TransferHandle transfer(raw, leaf);
        std::error_code ec;
        ASSERT_TRUE(leaf->receive_direct(raw, DirectTransferIo{.handle = 1}, length, ec));
        ASSERT_FALSE(ec);
        EXPECT_TRUE(leaf->direct_out_received(raw));

        const UsbEndpoint endpoint{
                .address = out_ep,
                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                .max_packet_size = 512,
                .interval = 0,
        };
        const error_code urb_ec = bridge.receive_urb(request, std::move(transfer), endpoint);
        EXPECT_FALSE(urb_ec);
    }
};

std::vector<std::uint8_t> completion_data(TransferCompletion &completion) {
    if (!completion.transfer) {
        return {};
    }
    auto *op = completion.transfer.get_operator();
    const auto buffer = op->transfer_buffer(completion.transfer.get());
    const auto length = std::min<std::size_t>(completion.actual_length, buffer.size());
    std::vector<std::uint8_t> data(length);
    std::copy_n(reinterpret_cast<const std::uint8_t *>(buffer.data()), length, data.begin());
    return data;
}

} // namespace

TEST(MscBulkOnly, BridgeReadBindsDirectMmapSource) {
    BridgeMscFixture f(true);
    f.backend->direct_send_ = true;
    for (std::size_t i = 0; i < 1024; ++i) {
        f.backend->storage_[3 * 512 + i] = static_cast<std::uint8_t>(i);
    }

    const auto cdb = rw10_cdb(ScsiCmd::Read10, 3, 2);
    f.submit_cbw(1, ScsiCmd::Read10, 1024, true, cdb);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 1u);

    f.submit_urb(2, BridgeMscFixture::in_ep, {}, 1024);
    completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 2u);
    EXPECT_EQ(completions[0].actual_length, 1024u);
    ASSERT_TRUE(completions[0].transfer);
    auto *op = completions[0].transfer.get_operator();
    const auto buffer = op->transfer_buffer(completions[0].transfer.get());
    // 桥直接绑定了后端映射内存，没有经过普通 payload 缓冲
    EXPECT_EQ(buffer.data(), reinterpret_cast<std::byte *>(f.backend->storage_.data() + 3 * 512));
    EXPECT_EQ(op->get_actual_length(completions[0].transfer.get()), 1024u);

    // 传输层的 send_direct 直接从 mmap 发（Linux splice / Windows TransmitFile）
    std::error_code direct_ec;
    ASSERT_TRUE(op->send_direct(completions[0].transfer.get(), DirectTransferIo{.handle = 1}, 1024, direct_ec));
    EXPECT_FALSE(direct_ec);
    ASSERT_EQ(f.backend->sent_data_.size(), 1024u);
    EXPECT_EQ(f.backend->sent_data_[0], 0);
    EXPECT_EQ(f.backend->sent_data_[511], 255);
    // 响应发出后释放 transfer，直连 complete 才触发（真实传输层此时才会收下一笔）
    completions.clear();

    // 数据阶段结束后桥再取 CSW
    f.submit_urb(3, BridgeMscFixture::in_ep, {}, 13);
    completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 13u);
    const auto csw_data = completion_data(completions[0]);
    ASSERT_EQ(csw_data.size(), 13u);
    EXPECT_EQ(csw_data[12], 0); // bCSWStatus
}

TEST(MscBulkOnly, BridgeFallsBackToEndpointIn) {
    BridgeMscFixture f(false);
    f.submit_cbw(1, ScsiCmd::Inquiry, 36, true);
    f.responder.take();

    f.submit_urb(2, BridgeMscFixture::in_ep, {}, 36);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].actual_length, 36u);
    const auto data = completion_data(completions[0]);
    ASSERT_EQ(data.size(), 36u);
    EXPECT_EQ(data[0], 0x00);
    EXPECT_EQ(data[1], 0x80);
}

TEST(MscBulkOnly, BridgeWriteThroughEndpointOut) {
    BridgeMscFixture f(false);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 4, 1);
    f.submit_cbw(1, ScsiCmd::Write10, 512, false, cdb);
    EXPECT_EQ(f.responder.take().size(), 1u);

    std::array<std::uint8_t, 512> payload{};
    payload.fill(0x5A);
    f.submit_urb(2, BridgeMscFixture::out_ep, payload, 512);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 2u);

    f.submit_urb(3, BridgeMscFixture::in_ep, {}, 13);
    completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    const auto csw_data = completion_data(completions[0]);
    ASSERT_EQ(csw_data.size(), 13u);
    EXPECT_EQ(csw_data[12], 0);
    EXPECT_EQ(f.backend->storage_[4 * 512], 0x5A);
}

TEST(MscBulkOnly, BridgeWriteUsesDirectReceive) {
    BridgeMscFixture f(true);
    f.backend->direct_recv_ = true;
    f.backend->socket_data_.assign(512, 0x3C);

    const auto cdb = rw10_cdb(ScsiCmd::Write10, 7, 1);
    f.submit_cbw(1, ScsiCmd::Write10, 512, false, cdb);
    EXPECT_EQ(f.responder.take().size(), 1u);

    f.submit_out_direct(2, 512);
    auto completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].id, 2u);
    EXPECT_EQ(completions[0].actual_length, 512u);
    // 数据在 receive_direct 里直接写进了后端映射内存，桥不应再调 on_out
    EXPECT_EQ(f.backend->storage_[7 * 512], 0x3C);
    EXPECT_EQ(f.backend->storage_[8 * 512 - 1], 0x3C);

    f.submit_urb(3, BridgeMscFixture::in_ep, {}, 13);
    completions = f.responder.take();
    ASSERT_EQ(completions.size(), 1u);
    const auto csw_data = completion_data(completions[0]);
    ASSERT_EQ(csw_data.size(), 13u);
    EXPECT_EQ(csw_data[12], 0);
}

// ==================== 后端短读/短写 ====================

namespace {

/// 模拟镜像截断/I/O 错误：读或写返回 0
class ShortBackend final : public StorageBackend {
public:
    explicit ShortBackend(bool short_read, bool short_write) :
        short_read_(short_read), short_write_(short_write) {
    }

    std::size_t read(std::uint64_t, std::uint16_t, void *) override {
        return short_read_ ? 0 : 512;
    }

    std::size_t write(std::uint64_t, std::uint16_t, const void *) override {
        return short_write_ ? 0 : 512;
    }

    [[nodiscard]] std::uint64_t block_count() const override {
        return 8;
    }

    [[nodiscard]] std::uint32_t block_size() const override {
        return 512;
    }

private:
    bool short_read_;
    bool short_write_;
};

struct CustomBackendFixture {
    static constexpr std::uint8_t in_ep = 0x81;
    static constexpr std::uint8_t out_ep = 0x01;

    UsbDevice device = make_device();
    MscBulkOnlyHandler handler;
    DeviceHandler core{device};

    explicit CustomBackendFixture(std::unique_ptr<StorageBackend> backend) :
        handler(device.interfaces.front(), std::move(backend)) {
        core.bind_interface(0, test_support::non_owning(handler));
        EXPECT_FALSE(core.setup_interface_handlers());
        const SetupPacket set_config{
                .request_type = 0x00,
                .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                .value = 1,
                .index = 0,
                .length = 0,
        };
        EXPECT_EQ(core.control(set_config, {}, {}).action, ControlAction::Handled);
    }

    void send_cbw(std::uint8_t cmd, std::uint32_t data_length, bool data_in,
                  std::span<const std::uint8_t> cdb = {}) {
        MscFixture::send_cbw_on(core, cmd, data_length, data_in, cdb);
    }

    CSW read_csw() {
        CSW csw{};
        const auto result = core.read_in(in_ep, {reinterpret_cast<std::uint8_t *>(&csw), sizeof(csw)});
        EXPECT_EQ(result.status, InStatus::Data);
        EXPECT_EQ(result.length, sizeof(csw));
        return csw;
    }

    void write_out(std::span<const std::uint8_t> data) {
        ASSERT_TRUE(core.can_receive(out_ep, 0));
        core.write_out(out_ep, data);
    }
};

} // namespace

TEST(MscBulkOnly, Read10ShortReadFailsCsw) {
    // 后端短读：命令失败，residue = 数据阶段应传未传的字节数；BOT 1.0
    // §6.7.2 允许提前 STALL Bulk-In，清 halt 后读取 CSW
    CustomBackendFixture f(std::make_unique<ShortBackend>(true, false));
    const auto cdb = rw10_cdb(ScsiCmd::Read10, 0, 2);
    f.send_cbw(ScsiCmd::Read10, 1024, true, cdb);
    ASSERT_TRUE(f.core.is_endpoint_halted(MscFixture::in_ep));
    clear_endpoint_halt(f.core, MscFixture::in_ep);
    const auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 1);
    EXPECT_EQ(csw.dCSWDataResidue, 1024u);
}

TEST(MscBulkOnly, Write10ShortWriteFailsCsw) {
    // 后端短写：数据阶段已完成，但必须回 CHECK CONDITION
    CustomBackendFixture f(std::make_unique<ShortBackend>(false, true));
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 0, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);
    std::array<std::uint8_t, 512> payload{};
    payload.fill(0x5A);
    f.write_out(payload);
    const auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 1);
    EXPECT_EQ(csw.dCSWDataResidue, 512u);
}

// ==================== BOT 状态机细节 ====================

TEST(MscBulkOnly, RequestSenseIdleReturnsNoSense) {
    // 没有失败命令时 REQUEST SENSE 返回固定格式 NO SENSE（0x70 + 附加长度 10）
    MscFixture f(false);
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);

    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::RequestSense;
    cdb[7] = 18;
    f.send_cbw(ScsiCmd::RequestSense, 18, true, cdb);
    const auto sense = f.read_in(18);
    ASSERT_EQ(sense.size(), 18u);
    EXPECT_EQ(sense[0], 0x70);
    EXPECT_EQ(sense[2], 0);
    EXPECT_EQ(sense[7], 10);
    EXPECT_EQ(sense[12], 0);
    EXPECT_EQ(sense[13], 0);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, ReadCapacityZeroBlockBackendDoesNotWrapLastLba) {
    // 空镜像 block_count()==0：last_lba 必须是 0，不能回绕成 0xFFFFFFFF
    MscFixture f(false, false, 0);
    f.send_cbw(ScsiCmd::ReadCapacity10, 8, true);
    const auto data = f.read_in(8);
    ASSERT_EQ(data.size(), 8u);
    EXPECT_EQ(get_be32(data.data()), 0u);
    EXPECT_EQ(get_be32(data.data() + 4), 512u);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, Write10AcrossMultipleOutRequests) {
    // 数据阶段分多笔 OUT：累积到 CBW 声明长度才写盘并回 CSW
    MscFixture f(false, false, 8);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 0, 2);
    f.send_cbw(ScsiCmd::Write10, 1024, false, cdb);

    std::array<std::uint8_t, 512> first{};
    std::array<std::uint8_t, 512> second{};
    first.fill(0x11);
    second.fill(0x22);
    f.write_out(first);
    // 第一笔后还在 DataOut，不能提前回 CSW
    std::array<std::uint8_t, 13> probe{};
    EXPECT_EQ(f.core.read_in(MscFixture::in_ep, probe).status, InStatus::NoData);

    f.write_out(second);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
    EXPECT_EQ((std::vector<std::uint8_t>(f.backend->storage_.begin(),
                                         f.backend->storage_.begin() + 512)),
              std::vector<std::uint8_t>(first.begin(), first.end()));
    EXPECT_EQ((std::vector<std::uint8_t>(f.backend->storage_.begin() + 512,
                                         f.backend->storage_.begin() + 1024)),
              std::vector<std::uint8_t>(second.begin(), second.end()));
}

TEST(MscBulkOnly, InRequestBeforeCbwReturnsNoData) {
    // 没有 CBW 时 IN 请求不能提前返回数据，也不能被当成 0 字节 CBW
    MscFixture f(false);
    std::array<std::uint8_t, 64> buffer{};
    EXPECT_EQ(f.core.read_in(MscFixture::in_ep, buffer).status, InStatus::NoData);
    EXPECT_TRUE(f.core.can_receive(MscFixture::out_ep, 0));

    // 后续命令不受影响
    f.send_cbw(ScsiCmd::TestUnitReady, 0, false);
    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
}

TEST(MscBulkOnly, UnmapWithoutBackendFailsCsw) {
    // 没装配后端时 UNMAP 在 CBW 阶段失败；BOT 1.0 §6.7.3 case (9) 允许
    // 提前 STALL Bulk-Out，主机清 halt 后读取 Command Failed CSW
    NoBackendMscFixture f;
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Unmap;
    MscFixture::send_cbw_on(f.core, ScsiCmd::Unmap, 40, false, cdb, 0);
    ASSERT_TRUE(f.core.is_endpoint_halted(MscFixture::out_ep));
    EXPECT_FALSE(f.core.can_receive(MscFixture::out_ep, 0));
    clear_endpoint_halt(f.core, MscFixture::out_ep);

    std::array<std::uint8_t, 13> csw{};
    const auto result = f.core.read_in(MscFixture::in_ep, csw);
    ASSERT_EQ(result.status, InStatus::Data);
    CSW parsed{};
    std::memcpy(&parsed, csw.data(), sizeof(parsed));
    EXPECT_EQ(parsed.bCSWStatus, 1);
    EXPECT_EQ(parsed.dCSWDataResidue, 40u);
}

TEST(MscBulkOnly, RequestSenseClearsAfterRead) {
    // 失败命令 → REQUEST SENSE 取走 ILLEGAL REQUEST / INVALID OPCODE；
    // 再查询必须回到 NO SENSE（sense 是一次性的）
    MscFixture f(false);
    std::array<std::uint8_t, 16> bad{};
    bad[0] = 0x7F;
    f.send_cbw(0x7F, 0, false, bad);
    EXPECT_EQ(f.read_csw().bCSWStatus, 1);

    auto request_sense = [&] {
        std::array<std::uint8_t, 16> cdb{};
        cdb[0] = ScsiCmd::RequestSense;
        cdb[7] = 18;
        f.send_cbw(ScsiCmd::RequestSense, 18, true, cdb);
        auto sense = f.read_in(18);
        EXPECT_EQ(f.read_csw().bCSWStatus, 0);
        return sense;
    };

    auto sense = request_sense();
    ASSERT_EQ(sense.size(), 18u);
    EXPECT_EQ(sense[2], static_cast<std::uint8_t>(ScsiSenseKey::IllegalRequest));
    EXPECT_EQ(sense[12], static_cast<std::uint8_t>(ScsiAsc::InvalidCommandOperationCode));

    sense = request_sense();
    ASSERT_EQ(sense.size(), 18u);
    EXPECT_EQ(sense[2], 0);
    EXPECT_EQ(sense[12], 0);
}

TEST(MscBulkOnly, DirectOutClampsToRemainingData) {
    // 主机声明的 OUT 长度超过 CBW 的数据阶段：直接 I/O 只暴露剩余容量，
    // 传输层不会拿到越过后端映射范围的指针
    MscFixture f(true, false, 9);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 7, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);

    DirectIoSink sink;
    ASSERT_TRUE(f.core.start_direct_out(MscFixture::out_ep, 1024, sink));
    EXPECT_EQ(sink.capacity, 512u);
    ASSERT_FALSE(sink.memory.empty());
    EXPECT_EQ(sink.memory.data(), f.backend->storage_.data() + 7 * 512);
    std::fill(sink.memory.begin(), sink.memory.end(), 0x5A);
    sink.complete(sink.context, 512, 0);

    EXPECT_EQ(f.read_csw().bCSWStatus, 0);
    EXPECT_EQ(f.backend->storage_[7 * 512], 0x5A);
    // 目标块之后的内容没有被越界写
    EXPECT_EQ(f.backend->storage_[8 * 512], 0);
}

TEST(MscBulkOnly, WriteCommandWithPreArmedInServesCswAfterData) {
    // WRITE10：数据阶段没收完之前 IN 请求只能拿 NoData；数据到齐后才回 CSW
    MscFixture f(false, false, 8);
    const auto cdb = rw10_cdb(ScsiCmd::Write10, 1, 1);
    f.send_cbw(ScsiCmd::Write10, 512, false, cdb);

    std::array<std::uint8_t, 13> csw{};
    EXPECT_EQ(f.core.read_in(MscFixture::in_ep, csw).status, InStatus::NoData);

    std::array<std::uint8_t, 512> payload{};
    payload.fill(0x9C);
    f.write_out(payload);

    const auto result = f.core.read_in(MscFixture::in_ep, csw);
    ASSERT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(csw[12], 0); // bCSWStatus = success
}

TEST(MscBulkOnly, ReadFormatCapacitiesPadsWholeUrbInOneCallback) {
    // Windows USBSTOR 枚举时会发 READ FORMAT CAPACITIES，dCBWDataTransferLength=252，
    // 设备只有 12 字节响应。填充必须在本次端点回调里跟着有效数据一起返回：
    // 先返回 12 字节短包会让主机提前结束数据阶段去读 CSW，设备却还在等下一次
    // IN 补零，双方卡死。
    MscFixture f(true);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::ReadFormatCapacities;
    f.send_cbw(ScsiCmd::ReadFormatCapacities, 252, true, cdb);

    std::array<std::uint8_t, 252> buffer{};
    const auto result = f.core.read_in(f.in_ep, buffer);
    ASSERT_EQ(result.status, InStatus::Data);
    ASSERT_EQ(result.length, 252u);
    EXPECT_EQ(buffer[3], 8u); // 容量列表长度
    for (std::size_t i = sizeof(ReadFormatCapacitiesData); i < buffer.size(); ++i) {
        EXPECT_EQ(buffer[i], 0u) << "pad byte " << i;
    }

    const auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 0);
    EXPECT_EQ(csw.dCSWDataResidue, 240u); // 252 - 12
}

TEST(MscBulkOnly, ShortSuccessfulReplyIsPaddedToDeclaredLength) {
    // BOT 1.0 §6.7.2 case (5) Hi > Di：主机分配长度大于设备响应时，用 0
    // 填充到 dCBWDataTransferLength，residue 只计入有效数据
    MscFixture f(false);
    std::array<std::uint8_t, 16> cdb{};
    cdb[0] = ScsiCmd::Inquiry;
    cdb[4] = 64;
    f.send_cbw(ScsiCmd::Inquiry, 64, true, cdb);

    const auto data = f.read_in(64);
    ASSERT_EQ(data.size(), 64u);
    EXPECT_EQ(data[0], 0x00); // 有效 INQUIRY 数据
    EXPECT_EQ(data[4], 31);   // additional length
    for (std::size_t i = 36; i < data.size(); ++i) {
        EXPECT_EQ(data[i], 0) << "pad byte " << i;
    }
    const auto csw = f.read_csw();
    EXPECT_EQ(csw.bCSWStatus, 0);
    EXPECT_EQ(csw.dCSWDataResidue, 28u); // 64 - 36
}
