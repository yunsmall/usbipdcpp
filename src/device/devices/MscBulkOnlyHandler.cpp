// MSC BOT 状态机每包都打 DEBUG（state 迁移/收发），全量打印太吵，
// 默认裁到 INFO；排查 MSC 数据面问题时临时改成 SPDLOG_LEVEL_DEBUG
#ifdef SPDLOG_ACTIVE_LEVEL
    #undef SPDLOG_ACTIVE_LEVEL
#endif
#define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_INFO

#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"

#include <algorithm>
#include <cstring>
#include <spdlog/spdlog.h>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "usbipdcpp/device/storage_backends/StorageTransferOperator.h"
using namespace usbipdcpp::device;

using namespace usbipdcpp;

namespace {
/// sense key/ASC 是规范枚举，传给 set_sense 前统一转成字节
constexpr std::uint8_t to_byte(ScsiSenseKey key) {
    return static_cast<std::uint8_t>(key);
}
constexpr std::uint8_t to_byte(ScsiAsc asc) {
    return static_cast<std::uint8_t>(asc);
}

std::string wstr_to_ascii(const std::wstring &ws, const std::string &fallback) {
    std::string result;
    for (wchar_t c: ws) {
        if (c > 0 && c < 128)
            result += static_cast<char>(c);
    }
    return result.empty() ? fallback : result;
}
} // namespace

MscBulkOnlyHandler::MscBulkOnlyHandler(UsbInterface &handle_interface,
                                       std::unique_ptr<StorageBackend> backend, MscConfig config, bool read_only) :
    VirtualInterfaceHandler(handle_interface, std::make_unique<StorageTransferOperator>(this)),
    backend_(std::move(backend)), read_only_(read_only), config_(std::move(config)) {
}

std::error_code MscBulkOnlyHandler::on_setup_interface_handlers() {
    if (config_.vendor.empty())
        config_.vendor = wstr_to_ascii(device_handler->get_string_manufacturer(), "USBIPDC ");
    if (config_.product.empty())
        config_.product = wstr_to_ascii(device_handler->get_string_product(), "USB Flash Drive ");
    if (config_.serial.empty())
        config_.serial = wstr_to_ascii(device_handler->get_string_serial(), "USBIPDCPSN");
    if (config_.revision.empty())
        config_.revision = "1.00";

    // 容量 > 2^32-1 块（2TB @ 512B）时 READ/WRITE/READ CAPACITY (10) 的 32 位 LBA
    // 无法寻址。本项目只提供 10 字节 CDB 的读写，超限只能报错提示用户缩容
    if (backend_ && backend_->block_count() > 0xFFFFFFFFull) {
        SPDLOG_ERROR("存储容量 {} 块（{} 字节）超过 2TB，10 字节 CDB 无法寻址，请缩小镜像",
                     backend_->block_count(), backend_->block_count() * backend_->block_size());
    }
    if (backend_ && !backend_->is_valid()) {
        // 后端构造时就失败了（镜像打不开/映射失败）：设备仍会出现在设备列表里，
        // 但所有读写都会回 CHECK CONDITION
        SPDLOG_ERROR("存储后端不可用（镜像文件打开或映射失败），MSC 设备无法读写数据");
    }
    return {};
}

void MscBulkOnlyHandler::on_new_connection(TransferResponder &current_session, error_code &ec) {
    VirtualInterfaceHandler::on_new_connection(current_session, ec);
    std::lock_guard lock(mutex_);
    reset_bot_state();
}

void MscBulkOnlyHandler::on_disconnection(error_code &ec) {
    {
        std::lock_guard lock(mutex_);
        reset_bot_state(); // 挂起的 IN URB 在 reset 里释放，不向已断开的会话应答
    }
    VirtualInterfaceHandler::on_disconnection(ec);
}

void MscBulkOnlyHandler::request_set_interface(std::uint16_t alternate_setting, std::uint32_t *p_status) {
    VirtualInterfaceHandler::request_set_interface(alternate_setting, p_status);
    if (*p_status == 0) {
        std::lock_guard lock(mutex_);
        reset_bot_state();
    }
}

void MscBulkOnlyHandler::reset_bot_state() {
    // 调用者必须持有 mutex_（on_new_connection / on_disconnection / Reset 命令）
    state_ = BotState::Idle;
    current_cbw_ = {};
    staging_data_.clear();
    staging_offset_ = 0;
    data_residue_ = 0;
    command_failed_ = false;
    data_out_unmap_ = false;
    data_out_write_same_ = false;
    unmap_data_length_ = 0;
    read_mmap_base_ = nullptr;
    read_total_size_ = 0;
    write_mmap_base_ = nullptr;
    write_accumulated_ = 0;
    pending_in_.clear();
}

bool MscBulkOnlyHandler::cancel_pending_urb(std::uint32_t transfer_id) {
    std::lock_guard lock(mutex_);
    return pending_in_.cancel_by_seqnum(transfer_id);
}

void MscBulkOnlyHandler::handle_non_standard_request_type_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                                      std::uint32_t transfer_flags,
                                                                      std::uint32_t transfer_buffer_length,
                                                                      const SetupPacket &setup_packet,
                                                                      TransferHandle transfer, std::error_code &ec) {
    std::lock_guard lock(mutex_);
    (void) ep;
    (void) transfer_flags;
    (void) ec;
    constexpr std::uint8_t get_max_lun = 0xFE;
    constexpr std::uint8_t bulk_only_reset = 0xFF;

    switch (setup_packet.request) {
        case get_max_lun: {
            // BOT 1.0 §3.2：单 LUN 设备返回 0（STALL 也允许，但 Windows
            // 的后续恢复流程会踩到 EP0 请求，返回 0 更稳）
            auto *trx = GenericTransfer::from_handle(transfer.get());
            const auto length = std::min<std::uint32_t>(transfer_buffer_length, 1);
            trx->data.assign(length, 0);
            trx->actual_length = length;
            responder->submit(TransferCompletion::with_transfer(
                    seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusOK),
                    static_cast<std::uint32_t>(trx->actual_length), std::move(transfer)));
            return;
        }

        case bulk_only_reset: {
            // BOT 1.0 §3.1：保留 bulk 端点的 toggle/STALL，只让协议状态机
            // 回到 Idle。上一笔命令挂起的 IN URB 属于旧状态，必须结束掉，
            // 不能留给下一条命令误当 CSW；主机 Reset Recovery 会清 HALT
            while (auto pending = pending_in_.dequeue_any()) {
                send_stall(pending->second.seqnum);
            }
            reset_bot_state();
            responder->submit(
                    TransferCompletion::with_status(seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusOK),
                                                    transfer_buffer_length));
            return;
        }

        default:
            responder->submit(TransferCompletion::stalled(seqnum, 0));
            return;
    }
}

/** 为 OUT 传输提供目标缓冲区，由 StorageTransferOperator::alloc_transfer_handle 调用。
 *  Idle: CBW 走 fallback_data（返回 nullptr）
 *  DataOut: 写数据直入 mmap 或累积到 staging
 *  其他状态为协议异常，记录警告 */
void *MscBulkOnlyHandler::prepare_out_buffer(std::size_t length, StorageIoTransfer *trx) {
    std::lock_guard lock(mutex_);
    SPDLOG_DEBUG("MSC::prepare_out len={} state={}", length, static_cast<int>(state_));
    switch (state_) {
        case BotState::Idle:
            SPDLOG_DEBUG("MSC::prepare_out CBW→nullptr");
            return nullptr; // CBW 走 fallback_data

        case BotState::DataOut:
            if (write_mmap_base_) {
                const auto expected = static_cast<std::size_t>(write_count_) * backend_->block_size();
                if (write_accumulated_ > expected || length > expected - write_accumulated_) {
                    // 主机声明的数据阶段比 CBW 的 dCBWDataTransferLength 还长：
                    // 直读进 mmap 会越过映射/后端缓冲范围（越界写）。改读入
                    // fallback_data 丢弃，命令以 CHECK CONDITION 收尾；length
                    // 字节仍必须从 socket 读走，否则后续协议错位
                    SPDLOG_ERROR("MSC::prepare_out WRITE 数据阶段超长：len={} 已收={} 期望={}", length,
                                 write_accumulated_, expected);
                    write_mmap_base_ = nullptr;
                    write_accumulated_ = 0;
                    command_failed_ = true;
                        set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::InvalidFieldInCdb),
                                  SCSI_ASCQ_NONE);
                    state_ = BotState::Status;
                    trx->direct_io = false;
                    return nullptr;
                }
                // 零拷贝 WRITE：socket 用 splice 直写入文件，仅回退时用 mmap 指针
                trx->direct_io = true;
                trx->file_lba = write_lba_;
                trx->file_offset = write_accumulated_;
                SPDLOG_DEBUG("MSC::prepare_out WRITE mmap lba={} offset={}", write_lba_, write_accumulated_);
                return static_cast<char *>(write_mmap_base_) + write_accumulated_;
            }
            // 非 mmap WRITE / UNMAP：socket 直读到 staging 尾部
            {
                auto old_size = staging_data_.size();
                staging_data_.resize(old_size + length);
                SPDLOG_DEBUG("MSC::prepare_out WRITE staging old={} new={}", old_size, old_size + length);
                return staging_data_.data() + old_size;
            }

        default:
            SPDLOG_WARN("MSC::prepare_out unexpected state={}", static_cast<int>(state_));
            return nullptr;
    }
}

/** BOT 协议状态机：CBW 解析 → DataIn/DataOut → CSW。
 *  OUT 数据经 prepare_out_buffer → receive_direct（或 payload_received）→ on_out_data_received 进入本函数。
 *  staging_data_ 清空延迟到下一个 CBW（Idle 分支），防止上一个 IN 传输的 sender 线程还在读 */
void MscBulkOnlyHandler::on_out_data_received(StorageIoTransfer *trx, std::size_t length) {
    std::lock_guard lock(mutex_);
    SPDLOG_DEBUG("MSC::on_out_data_recv len={} state={}", length, static_cast<int>(state_));
    switch (state_) {
        case BotState::Idle: {
            // 上一个命令的 sender 线程已全部发完（否则 host 不会发新的 CBW），安全清空旧 staging
            staging_data_.clear();
            read_mmap_base_ = nullptr;
            read_total_size_ = 0;
            write_mmap_base_ = nullptr;
            write_accumulated_ = 0;
            // 每条新命令从零残留开始：WRITE SAME 会在 CBW 解析时按需设置，
            // 不重置会让后面无数据阶段的命令（TestUnitReady 等）把上一条
            // 命令的残留值带进 CSW（BOT 要求 dCSWDataResidue 为应传未传字节）
            data_residue_ = 0;

            // CBW 在 fallback_data 中
            if (trx->fallback_data.size() < sizeof(CBW)) {
                SPDLOG_ERROR("CBW 太短: {} 字节", trx->fallback_data.size());
                command_failed_ = true;
                state_ = BotState::Status;
                serve_pending_in();
                return;
            }
            std::memcpy(&current_cbw_, trx->fallback_data.data(), sizeof(CBW));

            if (current_cbw_.dCBWSignature != CBW_SIGNATURE) {
                SPDLOG_ERROR("无效 CBW 签名: 0x{:08X}", current_cbw_.dCBWSignature);
                command_failed_ = true;
                state_ = BotState::Status;
                serve_pending_in();
                return;
            }

            std::uint8_t cmd = current_cbw_.CBWCB[0];
            bool is_data_in = (current_cbw_.bmCBWFlags & 0x80) != 0;
            auto transfer_len = current_cbw_.dCBWDataTransferLength;

            // 新的 SCSI 命令开始，清除上一条命令的 sense；REQUEST SENSE 例外，
            // 它必须读到上一条失败命令留下的原因（SPC-5 sense 数据生命周期）
            if (cmd != ScsiCmd::RequestSense) {
                set_sense(to_byte(ScsiSenseKey::NoSense), to_byte(ScsiAsc::NoAdditionalSense), SCSI_ASCQ_NONE);
            }

            SPDLOG_DEBUG("CBW cmd=0x{:02X} dir={} len={}", cmd, is_data_in ? "IN" : "OUT", transfer_len);

            switch (cmd) {
                case ScsiCmd::TestUnitReady:
                    command_failed_ = !(backend_ != nullptr);
                    if (command_failed_) {
                        // SPC-5：无介质时 TEST UNIT READY 回 NOT READY / MEDIUM NOT PRESENT
                        set_sense(to_byte(ScsiSenseKey::NotReady), to_byte(ScsiAsc::MediumNotPresent), SCSI_ASCQ_NONE);
                    }
                    state_ = BotState::Status;
                    break;

                case ScsiCmd::RequestSense: {
                    // REQUEST SENSE：固定格式，返回最近一次失败命令的 sense
                    SenseData sense{};
                    sense.valid_response_code = 0x70;
                    sense.sense_key = sense_key_;
                    sense.asc = sense_asc_;
                    sense.ascq = sense_ascq_;
                    sense.additional_length = 10;
                    // sense 一旦被取走就清除，避免同一错误重复报告
                    set_sense(to_byte(ScsiSenseKey::NoSense), to_byte(ScsiAsc::NoAdditionalSense), SCSI_ASCQ_NONE);
                    auto len = std::min(transfer_len, std::uint32_t(sizeof(SenseData)));
                    staging_offset_ = 0;
                    staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&sense),
                                         reinterpret_cast<const std::uint8_t *>(&sense) + len);
                    state_ = BotState::DataIn;
                    break;
                }
                case ScsiCmd::Inquiry: {
                    // INQUIRY (标准 or VPD)
                    bool evpd = (current_cbw_.CBWCB[1] & 0x01) != 0;
                    std::uint8_t page = current_cbw_.CBWCB[2];
                    SPDLOG_DEBUG("INQUIRY evpd={} page=0x{:02X} len={}", evpd, page, transfer_len);
                    if (!evpd) {
                        // 标准 INQUIRY：vendor(8) + product(16) + revision(4) 来自 config_
                        auto pad = [](const std::string &s, std::size_t n) {
                            std::string r = s;
                            r.resize(n, ' '); // 不足补空格，超出截断
                            return r;
                        };
                        InquiryData inquiry{};
                        inquiry.rmb = 0x80; // 可移动介质
                        inquiry.version = 0x07; // SPC-5（VERSION 字段 07h）
                        // byte 3：bit4 = HiSup（层次 LUN 寻址），bit3-0 = 响应数据格式。
                        // 本设备只有 LUN 0、用平坦寻址，HiSup=0；格式 2 是 SPC-5 定义
                        inquiry.hisup_format = 0x02;
                        inquiry.additional_length = sizeof(InquiryData) - 5;
                        inquiry.cmdque = 0x02; // CmdQue=1（byte 7 bit1）
                        std::memcpy(inquiry.vendor_id, pad(config_.vendor, 8).c_str(), 8);
                        std::memcpy(inquiry.product_id, pad(config_.product, 16).c_str(), 16);
                        std::memcpy(inquiry.product_revision, pad(config_.revision, 4).c_str(), 4);
                        auto len = std::min(transfer_len, std::uint32_t(sizeof(InquiryData)));
                        staging_offset_ = 0;
                        staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&inquiry),
                                             reinterpret_cast<const std::uint8_t *>(&inquiry) + len);
                    }
                    else if (page == static_cast<std::uint8_t>(VpdPageCode::SupportedPages)) {
                        // Supported VPD Pages：0x00 0x80 0xB0 0xB1 0xB2
                        VpdSupportedPages vpd{};
                        put_be16(vpd.page_length, sizeof(vpd.pages));
                        vpd.pages[0] = static_cast<std::uint8_t>(VpdPageCode::SupportedPages);
                        vpd.pages[1] = static_cast<std::uint8_t>(VpdPageCode::UnitSerialNumber);
                        vpd.pages[2] = static_cast<std::uint8_t>(VpdPageCode::BlockLimits);
                        vpd.pages[3] = static_cast<std::uint8_t>(VpdPageCode::BlockDeviceCharacteristics);
                        vpd.pages[4] = static_cast<std::uint8_t>(VpdPageCode::LogicalBlockProvisioning);
                        auto len = std::min(transfer_len, std::uint32_t(sizeof(VpdSupportedPages)));
                        staging_offset_ = 0;
                        staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&vpd),
                                             reinterpret_cast<const std::uint8_t *>(&vpd) + len);
                    }
                    else if (page == static_cast<std::uint8_t>(VpdPageCode::UnitSerialNumber)) {
                        // Unit Serial Number，来自 config_.serial
                        VpdUnitSerialNumber vpd{};
                        vpd.page_code = static_cast<std::uint8_t>(VpdPageCode::UnitSerialNumber);
                        auto sn_len = std::min<std::size_t>(config_.serial.size(), sizeof(vpd.serial));
                        put_be16(vpd.page_length, static_cast<std::uint16_t>(sn_len));
                        std::memcpy(vpd.serial, config_.serial.data(), sn_len);
                        auto len = std::min(transfer_len, std::uint32_t(4 + sn_len));
                        staging_offset_ = 0;
                        staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&vpd),
                                             reinterpret_cast<const std::uint8_t *>(&vpd) + len);
                    }
                    else if (page == static_cast<std::uint8_t>(VpdPageCode::BlockLimits)) {
                        // Block Limits（SBC-4 §5.4.5 Table 450）：宣告 UNMAP 与
                        // WRITE SAME 能力，主机 sd 层据此启用 discard / zeroout 路径
                        VpdBlockLimits vpd{};
                        vpd.page_code = static_cast<std::uint8_t>(VpdPageCode::BlockLimits);
                        put_be16(vpd.page_length, sizeof(VpdBlockLimits) - 4);
                        put_be32(vpd.max_unmap_lba_count, MSC_MAX_UNMAP_LBA_COUNT);
                        put_be32(vpd.max_unmap_block_desc_count, MSC_MAX_UNMAP_BLOCK_DESCRIPTORS);
                        put_be32(vpd.opt_unmap_granularity, MSC_OPTIMAL_UNMAP_GRANULARITY);
                        put_be32(vpd.unmap_granularity_alignment, MSC_UNMAP_ALIGNMENT_UGAVALID);
                        put_be64(vpd.max_write_same_length, MSC_MAX_WRITE_SAME_LENGTH);
                        auto len = std::min(transfer_len, std::uint32_t(sizeof(VpdBlockLimits)));
                        staging_offset_ = 0;
                        staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&vpd),
                                             reinterpret_cast<const std::uint8_t *>(&vpd) + len);
                    }
                    else if (page == static_cast<std::uint8_t>(VpdPageCode::BlockDeviceCharacteristics)) {
                        // Block Device Characteristics（SBC-4 §5.4.3 Table 439）：
                        // non-rotating（Table 440），其余特性不报告
                        VpdBlockDeviceCharacteristics vpd{};
                        vpd.page_code = static_cast<std::uint8_t>(VpdPageCode::BlockDeviceCharacteristics);
                        put_be16(vpd.page_length, sizeof(VpdBlockDeviceCharacteristics) - 4);
                        put_be16(vpd.medium_rotation_rate, MSC_MEDIUM_ROTATION_NON_ROTATING);
                        auto len = std::min(transfer_len, std::uint32_t(sizeof(VpdBlockDeviceCharacteristics)));
                        staging_offset_ = 0;
                        staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&vpd),
                                             reinterpret_cast<const std::uint8_t *>(&vpd) + len);
                    }
                    else if (page == static_cast<std::uint8_t>(VpdPageCode::LogicalBlockProvisioning)) {
                        // Logical Block Provisioning（SBC-4 §5.4.13 Table 467）：
                        // LBPU/LBPWS/LBPWS10 声明 UNMAP 和带 UNMAP 的 WRITE SAME
                        // 都支持；LBPRZ=1（punch_hole 后读回 0）；
                        // PROVISIONING TYPE=2h（thin provisioned）
                        VpdLogicalBlockProvisioning vpd{};
                        vpd.page_code = static_cast<std::uint8_t>(VpdPageCode::LogicalBlockProvisioning);
                        put_be16(vpd.page_length, sizeof(VpdLogicalBlockProvisioning) - 4);
                        vpd.lbp_flags = LBP_FLAG_LBPU | LBP_FLAG_LBPWS | LBP_FLAG_LBPWS10 | LBP_FLAG_LBPRZ_ZERO;
                        vpd.min_percentage_provisioning_type = PROVISIONING_TYPE_THIN;
                        auto len = std::min(transfer_len, std::uint32_t(sizeof(VpdLogicalBlockProvisioning)));
                        staging_offset_ = 0;
                        staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&vpd),
                                             reinterpret_cast<const std::uint8_t *>(&vpd) + len);
                    }
                    else {
                        // 不支持的 VPD page — 回空
                        staging_offset_ = 0;
                        staging_data_.clear();
                    }
                    state_ = BotState::DataIn;
                    break;
                }
                case ScsiCmd::ModeSense6: {
                    // MODE SENSE (6)：4 字节模式头，无块描述符/页面
                    ModeSense6Data mode{};
                    mode.mode_data_length = sizeof(ModeSense6Data) - 1;
                    if (read_only_)
                        mode.wp = 0x80;
                    auto len = std::min(transfer_len, std::uint32_t(sizeof(ModeSense6Data)));
                    staging_offset_ = 0;
                    staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&mode),
                                         reinterpret_cast<const std::uint8_t *>(&mode) + len);
                    state_ = BotState::DataIn;
                    break;
                }
                case ScsiCmd::PreventAllowMediumRemoval:
                    state_ = BotState::Status;
                    break;

                case ScsiCmd::ReadFormatCapacities: {
                    // READ FORMAT CAPACITIES（Windows 客户端会发）
                    ReadFormatCapacitiesData buf{};
                    auto blocks = backend_ ? backend_->block_count() : 0;
                    std::uint32_t bs = backend_ ? backend_->block_size() : 512;
                    buf.list_length = 8; // 一个 8 字节描述符
                    put_be32(buf.capacity, static_cast<std::uint32_t>(blocks));
                    // Format Type 在 byte 8 的 bit7-2（2 = 已格式化介质），
                    // 不能直接把 0x02 写进整字节，否则主机会解析成类型 0
                    buf.format_type = static_cast<std::uint8_t>(
                            static_cast<std::uint8_t>(ScsiFormatType::FormattedMedia) << 2);
                    put_be24(buf.block_size, bs);
                    auto len = std::min(transfer_len, std::uint32_t(sizeof(ReadFormatCapacitiesData)));
                    staging_offset_ = 0;
                    staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&buf),
                                         reinterpret_cast<const std::uint8_t *>(&buf) + len);
                    state_ = BotState::DataIn;
                    break;
                }

                case ScsiCmd::ReadCapacity16: {
                    // READ CAPACITY (16)
                    SPDLOG_DEBUG("READ CAPACITY (16)");
                    // backend_ 为空（设备配置错误）时不能解引用；块数为 0 时
                    // 也不能让 block_count()-1 回绕成 2^64-1（主机会据此建出
                    // 超大卷），这两种情况都按"1 个块"报告
                    const auto blocks = backend_ ? backend_->block_count() : 0;
                    ReadCapacity16Data buf{};
                    put_be64(buf.last_lba, blocks > 0 ? blocks - 1 : 0);
                    put_be32(buf.block_size, backend_ ? backend_->block_size() : 512);
                    // SBC-4 §3.23.2 Table 122：参数数据固定 32 字节。
                    // byte 14 bit7 = LBPME：置 1 主机才会去读 0xB2/0xB0 并启用
                    // discard；bit6 = LBPRZ：punch_hole 后读回全 0
                    buf.lbpme_lbprz_lowest_aligned[0] = RC16_LBPME | RC16_LBPRZ;
                    auto len = std::min(transfer_len, std::uint32_t(sizeof(ReadCapacity16Data)));
                    staging_offset_ = 0;
                    staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&buf),
                                         reinterpret_cast<const std::uint8_t *>(&buf) + len);
                    state_ = BotState::DataIn;
                    break;
                }
                case ScsiCmd::ReadCapacity10: {
                    // READ CAPACITY (10)
                    const auto blocks = backend_ ? backend_->block_count() : 0;
                    ReadCapacity10Data buf{};
                    put_be32(buf.last_lba,
                             static_cast<std::uint32_t>(blocks > 0 ? blocks - 1 : 0));
                    put_be32(buf.block_size, backend_ ? backend_->block_size() : 512);
                    auto len = std::min(transfer_len, std::uint32_t(sizeof(ReadCapacity10Data)));
                    staging_offset_ = 0;
                    staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&buf),
                                         reinterpret_cast<const std::uint8_t *>(&buf) + len);
                    state_ = BotState::DataIn;
                    break;
                }
                case ScsiCmd::Read10:
                case ScsiCmd::Write10: {
                    const auto *cdb = reinterpret_cast<const ReadWrite10Cdb *>(current_cbw_.CBWCB);
                    auto lba = get_be32(cdb->lba);
                    auto count = get_be16(cdb->block_count);
                    if (count == 0)
                        count = 256;

                    // 64 位比较：lba 接近 0xFFFFFFFF 时 uint32_t 的 lba+count 会
                    // 回绕，越界 CDB 可绕过检查直接读写后端缓冲区
                    if (static_cast<std::uint64_t>(lba) + count > (backend_ ? backend_->block_count() : 0)) {
                        SPDLOG_WARN("SCSI cmd 0x{:02X} LBA={} count={} 超出范围", cmd, lba, count);
                        command_failed_ = true;
                        set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::LogicalBlockAddressOutOfRange),
                                  SCSI_ASCQ_NONE);
                        state_ = BotState::Status;
                        break;
                    }

                    if (cmd == ScsiCmd::Read10) {
                        // READ：优先 mmap 直发（sendfile 路径），否则回退 staging
                        staging_offset_ = 0;
                        read_lba_ = lba;
                        read_mmap_base_ = backend_->get_direct_buffer(lba);
                        if (read_mmap_base_) {
                            read_total_size_ = static_cast<std::size_t>(count) * backend_->block_size();
                            staging_data_.clear();
                        }
                        else {
                            staging_data_.resize(read_total_size_ =
                                                         static_cast<std::size_t>(count) * backend_->block_size());
                            auto read_bytes = backend_->read(lba, count, staging_data_.data());
                            // 后端可能短读（镜像被截断、I/O 错误）：必须回
                            // CHECK CONDITION，不能把补零/残留数据当成功发给主机
                            if (read_bytes < read_total_size_) {
                                SPDLOG_ERROR("READ10 LBA={} count={} 短读：期望{}字节，实际{}字节", lba, count,
                                             read_total_size_, read_bytes);
                                staging_data_.clear();
                                command_failed_ = true;
                                set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::UnrecoveredReadError),
                                          SCSI_ASCQ_NONE);
                                state_ = BotState::Status;
                                break;
                            }
                        }
                        state_ = BotState::DataIn;
                    }
                    else if (read_only_) {
                        command_failed_ = true;
                        set_sense(to_byte(ScsiSenseKey::DataProtect), to_byte(ScsiAsc::WriteProtected), SCSI_ASCQ_NONE);
                        state_ = BotState::Status;
                    }
                    else {
                        // WRITE：优先 mmap 直写（socket 直读入 mmap），否则回退 staging
                        write_lba_ = lba;
                        write_count_ = count;
                        write_accumulated_ = 0;
                        write_mmap_base_ = backend_->get_direct_buffer(lba);
                        if (!write_mmap_base_) {
                            staging_data_.clear();
                            staging_data_.reserve(static_cast<std::size_t>(count) * backend_->block_size());
                        }
                        state_ = BotState::DataOut;
                    }
                    break;
                }
                case ScsiCmd::StartStopUnit:
                case ScsiCmd::Verify10:
                    state_ = BotState::Status;
                    break;
                case ScsiCmd::SynchronizeCache: {
                    // SYNCHRONIZE CACHE：虚拟设备没有写缓存，数据早已落盘，
                    // 直接成功（对齐内核 do_synchronize_cache）
                    state_ = BotState::Status;
                    break;
                }
                case ScsiCmd::ModeSense10: {
                    // MODE SENSE (10)：8 字节模式头，无块描述符/页面。
                    // WP 位位置与 6 字节版不同（对齐内核 do_mode_sense）
                    ModeSense10Data mode{};
                    put_be16(mode.mode_data_length, sizeof(ModeSense10Data) - 2);
                    if (read_only_)
                        mode.wp = 0x80;
                    auto len = std::min(transfer_len, std::uint32_t(sizeof(ModeSense10Data)));
                    staging_offset_ = 0;
                    staging_data_.assign(reinterpret_cast<const std::uint8_t *>(&mode),
                                         reinterpret_cast<const std::uint8_t *>(&mode) + len);
                    state_ = BotState::DataIn;
                    break;
                }
                case ScsiCmd::WriteSame10:
                case ScsiCmd::WriteSame16: {
                    // WRITE SAME：CDB[1] 位布局（SBC-4 §3.73 Table 236 / §3.74 Table 237）：
                    //   bit7-5 = WRPROTECT、bit4 = ANCHOR、bit3 = UNMAP，bit2-0 保留
                    // UNMAP=1：无数据阶段，直接 punch_hole（trim）
                    // UNMAP=0：DATA-OUT 收 1 个逻辑块，用该数据填充整个 LBA 范围
                    // 块数 0 = 到介质末尾（与 READ/WRITE 10 的 0=256 块语义不同）
                    bool unmap = (current_cbw_.CBWCB[1] & 0x08) != 0;
                    std::uint64_t lba;
                    std::uint64_t cnt;
                    if (cmd == ScsiCmd::WriteSame10) {
                        const auto *cdb = reinterpret_cast<const WriteSame10Cdb *>(current_cbw_.CBWCB);
                        lba = get_be32(cdb->lba);
                        cnt = get_be16(cdb->block_count);
                    }
                    else {
                        const auto *cdb = reinterpret_cast<const WriteSame16Cdb *>(current_cbw_.CBWCB);
                        lba = get_be64(cdb->lba);
                        cnt = get_be32(cdb->block_count);
                    }
                    auto blocks = backend_ ? backend_->block_count() : 0;
                    if (lba >= blocks) {
                        SPDLOG_WARN("WRITE SAME LBA={} 超出范围", lba);
                        command_failed_ = true;
                        set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::LogicalBlockAddressOutOfRange),
                                  SCSI_ASCQ_NONE);
                        state_ = BotState::Status;
                        break;
                    }
                    if (cnt == 0)
                        cnt = blocks - lba; // 0 = 直到介质末尾
                    if (read_only_ || cnt > blocks - lba) {
                        SPDLOG_WARN("WRITE SAME LBA={} cnt={} 超出范围或只读", lba, cnt);
                        command_failed_ = true;
                        set_sense(to_byte(read_only_ ? ScsiSenseKey::DataProtect : ScsiSenseKey::IllegalRequest),
                                  to_byte(read_only_ ? ScsiAsc::WriteProtected : ScsiAsc::LogicalBlockAddressOutOfRange),
                                  SCSI_ASCQ_NONE);
                        state_ = BotState::Status;
                        break;
                    }
                    SPDLOG_DEBUG("WRITE SAME cmd=0x{:02X} unmap={} lba={} cnt={}", cmd, unmap, lba, cnt);
                    if (unmap) {
                        backend_->punch_hole(lba, cnt);
                        state_ = BotState::Status;
                    }
                    else {
                        write_same_lba_ = lba;
                        write_same_count_ = cnt;
                        data_out_write_same_ = true;
                        staging_offset_ = 0;
                        staging_data_.clear();
                        // 主机应传 1 个逻辑块，多余字节视为协议偏差丢弃
                        data_residue_ = transfer_len > backend_->block_size() ? transfer_len - backend_->block_size() : 0;
                        state_ = BotState::DataOut;
                    }
                    break;
                }
                case ScsiCmd::AtaPassThrough:
                    command_failed_ = true;
                    set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::InvalidCommandOperationCode),
                              SCSI_ASCQ_NONE);
                    state_ = BotState::Status;
                    break;
                case ScsiCmd::Unmap: {
                    // UNMAP，数据长度以 CBW.dCBWDataTransferLength 为准（某些内核 CDB 参数长度为 0）
                    auto data_len = current_cbw_.dCBWDataTransferLength;
                    SPDLOG_DEBUG("UNMAP CBW tag=0x{:08X} dataLen={}", current_cbw_.dCBWTag, data_len);
                    if (read_only_ || !backend_) {
                        command_failed_ = true;
                        set_sense(to_byte(read_only_ ? ScsiSenseKey::DataProtect : ScsiSenseKey::NotReady),
                                  to_byte(read_only_ ? ScsiAsc::WriteProtected : ScsiAsc::MediumNotPresent),
                                  SCSI_ASCQ_NONE);
                        state_ = BotState::Status;
                        break;
                    }
                    if (data_len == 0) {
                        state_ = BotState::Status;
                        break;
                    }
                    unmap_data_length_ = data_len;
                    data_out_unmap_ = true;
                    staging_offset_ = 0;
                    staging_data_.clear();
                    state_ = BotState::DataOut;
                    break;
                }
                default:
                    SPDLOG_WARN("不支持的 SCSI 命令: 0x{:02X}", cmd);
                    command_failed_ = true;
                    set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::InvalidCommandOperationCode),
                              SCSI_ASCQ_NONE);
                    state_ = BotState::Status;
                    break;
            }
            break;
        }

        case BotState::DataOut: {
            if (data_out_unmap_) {
                if (staging_data_.size() >= unmap_data_length_) {
                    auto &d = staging_data_;
                    // SBC-4 UNMAP 参数表：前 8 字节是列表头，其后每个块描述符
                    // 16 字节。先整体校验再执行——LBA 或块数超出介质范围时必须
                    // 回 CHECK CONDITION，不能把越界范围交给 punch_hole（后端会
                    // 直接 memset/fallocate，越界即写坏内存或镜像）
                    auto blocks = backend_->block_count();
                    bool out_of_range = false;
                    for (std::size_t i = 8; i + 16 <= d.size(); i += 16) {
                        const auto *desc = reinterpret_cast<const UnmapBlockDescriptor *>(&d[i]);
                        auto lba = get_be64(desc->lba);
                        auto cnt = get_be32(desc->block_count);
                        if (lba > blocks || cnt > blocks - lba) {
                            SPDLOG_WARN("UNMAP LBA={} cnt={} 超出介质范围（共{}块）", lba, cnt, blocks);
                            out_of_range = true;
                            break;
                        }
                    }
                    if (!out_of_range) {
                        for (std::size_t i = 8; i + 16 <= d.size(); i += 16) {
                            const auto *desc = reinterpret_cast<const UnmapBlockDescriptor *>(&d[i]);
                            auto lba = get_be64(desc->lba);
                            auto cnt = get_be32(desc->block_count);
                            SPDLOG_DEBUG("UNMAP punch lba={} cnt={}", lba, cnt);
                            backend_->punch_hole(lba, cnt);
                        }
                    }
                    else {
                        command_failed_ = true;
                        set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::LogicalBlockAddressOutOfRange),
                                  SCSI_ASCQ_NONE);
                    }
                    staging_data_.clear();
                    data_out_unmap_ = false;
                    data_residue_ = 0;
                    state_ = BotState::Status;
                }
            }
            else if (data_out_write_same_) {
                // WRITE SAME 填充：收满 1 个逻辑块后逐块写入整个范围。
                // 填充数据只有 1 块，而 write() 的 data 缓冲需完整 count 块，
                // 故每次只写 1 块（不可批量，否则越界读）
                auto bs = backend_->block_size();
                if (staging_data_.size() >= bs) {
                    auto lba = write_same_lba_;
                    auto cnt = write_same_count_;
                    while (cnt > 0) {
                        auto written = backend_->write(lba, 1, staging_data_.data());
                        // 短写必须回 CHECK CONDITION（同 READ/WRITE 的短读写处理）
                        if (written < bs) {
                            SPDLOG_ERROR("WRITE SAME LBA={} 短写：期望{}字节，实际{}字节", lba, bs, written);
                            command_failed_ = true;
                            set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::WriteError), SCSI_ASCQ_NONE);
                            break;
                        }
                        lba += 1;
                        cnt -= 1;
                    }
                    staging_data_.clear();
                    data_out_write_same_ = false;
                    state_ = BotState::Status;
                }
            }
            else if (write_mmap_base_) {
                // 零拷贝 WRITE：数据已直读入 mmap，叠加偏移
                write_accumulated_ += length;
                if (write_accumulated_ >= static_cast<std::size_t>(write_count_) * backend_->block_size()) {
                    write_mmap_base_ = nullptr;
                    write_accumulated_ = 0;
                    data_residue_ = 0;
                    state_ = BotState::Status;
                }
            }
            else {
                // 非 mmap WRITE 回退：累积 staging 后写盘
                // （同样用 64 位比较，防 write_lba_+write_count_ 回绕绕过范围检查）
                if (static_cast<std::uint64_t>(write_lba_) + write_count_ <= backend_->block_count()) {
                    if (staging_data_.size() >= static_cast<std::size_t>(write_count_) * backend_->block_size()) {
                        const auto expected = static_cast<std::size_t>(write_count_) * backend_->block_size();
                        auto written = backend_->write(write_lba_, write_count_, staging_data_.data());
                        // 短写（磁盘满、I/O 错误）必须回 CHECK CONDITION，
                        // 否则主机以为数据已落盘
                        if (written < expected) {
                            SPDLOG_ERROR("WRITE10 LBA={} count={} 短写：期望{}字节，实际{}字节", write_lba_,
                                         write_count_, expected, written);
                            command_failed_ = true;
                            set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::WriteError), SCSI_ASCQ_NONE);
                        }
                        staging_data_.clear();
                        data_residue_ = 0;
                        state_ = BotState::Status;
                    }
                }
            }
            break;
        }

        default:
            break;
    }

    // CBW/数据收完后状态可能已变成 DataIn/Status：把预挂的 IN URB 接上
    serve_pending_in();
}

std::uint32_t MscBulkOnlyHandler::remaining_out_data() const {
    // 调用者必须持有 mutex_
    if (state_ != BotState::DataOut || !backend_) {
        return 0;
    }
    const auto bs = backend_->block_size();
    if (bs == 0) {
        return 0;
    }
    if (data_out_unmap_) {
        return staging_data_.size() < unmap_data_length_
                       ? unmap_data_length_ - static_cast<std::uint32_t>(staging_data_.size())
                       : 0;
    }
    if (data_out_write_same_) {
        // WRITE SAME 只收 1 个逻辑块的填充数据
        return staging_data_.size() < bs ? static_cast<std::uint32_t>(bs - staging_data_.size()) : 0;
    }
    const auto total = static_cast<std::size_t>(write_count_) * bs;
    const auto received = write_mmap_base_ ? write_accumulated_ : staging_data_.size();
    return received < total ? static_cast<std::uint32_t>(total - received) : 0;
}

void MscBulkOnlyHandler::handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                                              std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                              std::error_code &ec) {
    std::lock_guard lock(mutex_);
    SPDLOG_DEBUG("BULK {} ep={:02x} len={} state={}", ep.is_in() ? "IN" : "OUT", ep.address, transfer_buffer_length,
                 static_cast<int>(state_));

    if (ep.is_in()) {
        // 没有数据可发时挂起 URB（真实总线上由控制器 NAK）。不能回 STALL：
        // DCD 在 SET_CONFIGURATION 后会预挂 IN，STALL 会被主机当成端点 halt，
        // BOT 的主机侧只会在 CBW 之后才来取数据
        if (state_ == BotState::Idle || state_ == BotState::DataOut) {
            pending_in_.enqueue(ep.address, EndpointRequestQueue::Request{
                                                    .seqnum = seqnum,
                                                    .length = transfer_buffer_length,
                                                    .transfer = std::move(transfer),
                                            });
            return;
        }
        serve_in(seqnum, transfer_buffer_length, std::move(transfer));
        serve_pending_in();
    }
    else {
        SPDLOG_DEBUG("MSC::hb OUT drop handle={:p}", static_cast<const void *>(transfer.get()));
        auto completion = TransferCompletion::with_status(
                seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusOK), transfer_buffer_length);
        // 告诉传输层下一笔 OUT 应该挂多长（DCD 用它恢复大传输吞吐）；
        // USB/IP 等按主机 URB 长度处理的传输忽略这个值
        completion.next_out_transfer_length = remaining_out_data();
        responder->submit(std::move(completion));
    }
}

void MscBulkOnlyHandler::serve_in(std::uint32_t seqnum, std::uint32_t transfer_buffer_length,
                                  TransferHandle transfer) {
    // 调用者必须持有 mutex_
    switch (state_) {
        case BotState::DataIn: {
            auto total = read_mmap_base_ ? read_total_size_ : staging_data_.size();
            auto remaining = total - staging_offset_;
            auto len = std::min(static_cast<std::size_t>(transfer_buffer_length), remaining);
            if (len > 0) {
                auto *trx = StorageIoTransfer::from_handle(transfer.get());
                if (read_mmap_base_) {
                    // 零拷贝发送：external_buf 直指 mmap，file_lba/file_offset 供 send_direct
                    trx->direct_io = true;
                    trx->external_buf = static_cast<char *>(read_mmap_base_) + staging_offset_;
                    trx->file_lba = read_lba_;
                    trx->file_offset = staging_offset_;
                    SPDLOG_DEBUG("MSC::hb IN mmap handle={:p} lba={} offset={} len={}",
                                 static_cast<const void *>(transfer.get()), read_lba_, staging_offset_, len);
                }
                else {
                    // staging 数据归 handler 所有：断连/重连的 on_disconnection、
                    // on_new_connection 会清空它，而 RET_SUBMIT 入队后由 sender
                    // 线程异步读取。指向 staging 会让 sender 读到已释放内存，
                    // 拷贝到 transfer 自有缓冲，生命周期跟随 transfer
                    trx->fallback_data.assign(staging_data_.begin() + static_cast<std::ptrdiff_t>(staging_offset_),
                                              staging_data_.begin() +
                                                      static_cast<std::ptrdiff_t>(staging_offset_ + len));
                    trx->external_buf = trx->fallback_data.data();
                    SPDLOG_DEBUG("MSC::hb IN staging handle={:p} offset={} len={}",
                                 static_cast<const void *>(transfer.get()), staging_offset_, len);
                }
                trx->actual_length = len;
                staging_offset_ += len;
                responder->submit(TransferCompletion::with_transfer(
                        seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusOK),
                        static_cast<std::uint32_t>(len), std::move(transfer)));
            }
            else {
                responder->submit(TransferCompletion::with_status(
                        seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusOK), 0));
            }
            // 全部发完 → Status，不清 staging/mmap（sender 还在排队发送）
            if (staging_offset_ >= total) {
                // BOT 1.0 §6.2：真正的 dCSWDataResidue 是
                // dCBWDataTransferLength - 实际传输字节数。主机请求的长度
                // 可能大于设备实际返回的数据（如 VPD 页按 255 分配）
                auto requested = current_cbw_.dCBWDataTransferLength;
                data_residue_ = requested > total ? requested - static_cast<std::uint32_t>(total) : 0;
                staging_offset_ = 0;
                state_ = BotState::Status;
            }
            break;
        }

        case BotState::Status: {
            CSW csw{};
            csw.dCSWSignature = CSW_SIGNATURE;
            csw.dCSWTag = current_cbw_.dCBWTag;
            if (command_failed_) {
                // 对齐内核 fsg：失败时 residue = 应传未传字节数。本项目失败
                // 均发生在数据阶段前（实际传了 0 字节），故 = dCBWDataTransferLength
                csw.dCSWDataResidue = current_cbw_.dCBWDataTransferLength;
                csw.bCSWStatus = 1;
                command_failed_ = false;
            }
            else {
                csw.dCSWDataResidue = data_residue_;
            }

            auto *trx = StorageIoTransfer::from_handle(transfer.get());
            SPDLOG_DEBUG("MSC::hb Status handle={:p} CSW_tag=0x{:08X} status={}",
                         static_cast<const void *>(transfer.get()), csw.dCSWTag, csw.bCSWStatus);
            trx->fallback_data.resize(sizeof(CSW));
            std::memcpy(trx->fallback_data.data(), &csw, sizeof(CSW));
            trx->external_buf = trx->fallback_data.data();
            trx->actual_length = sizeof(CSW);
            responder->submit(TransferCompletion::with_transfer(
                    seqnum, static_cast<std::uint32_t>(UrbStatusType::StatusOK), sizeof(CSW), std::move(transfer)));
            // CSW 入队后切回 Idle，旧 staging 延迟到下一个 CBW 的 Idle 分支清空，
            // 保证 sender 线程有足够时间消费完外部指针（avoid use-after-free）
            state_ = BotState::Idle;
            break;
        }

        default:
            send_stall(seqnum);
            break;
    }
}

void MscBulkOnlyHandler::serve_pending_in() {
    // 调用者必须持有 mutex_
    while (state_ == BotState::DataIn || state_ == BotState::Status) {
        auto pending = pending_in_.dequeue_any();
        if (!pending) {
            break;
        }
        serve_in(pending->second.seqnum, pending->second.length, std::move(pending->second.transfer));
    }
}

void MscBulkOnlyHandler::send_stall(std::uint32_t seqnum) {
    responder->submit(TransferCompletion::stalled(seqnum, 0));
}
