#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <string_view>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/device/UsbClassConstants.h"

namespace usbipdcpp::device {

using namespace usbipdcpp::device;

namespace {

/// sense key/ASC 是规范枚举，传给 set_sense 前统一转成字节
constexpr std::uint8_t to_byte(ScsiSenseKey key) noexcept {
    return static_cast<std::uint8_t>(key);
}

constexpr std::uint8_t to_byte(ScsiAsc asc) noexcept {
    return static_cast<std::uint8_t>(asc);
}

/// INQUIRY 字符串按固定宽度写入：不足补空格，超长截断，不构造临时字符串
void copy_padded_ascii(std::span<std::uint8_t> out, std::string_view value) {
    const auto length = std::min(out.size(), value.size());
    if (length > 0) {
        std::memcpy(out.data(), value.data(), length);
    }
    std::memset(out.data() + length, ' ', out.size() - length);
}

} // namespace

MscBulkOnlyHandler::MscBulkOnlyHandler(UsbInterface &handle_interface,
                                       std::unique_ptr<StorageBackend> backend, MscConfig config,
                                       bool read_only) :
    VirtualInterfaceHandler(handle_interface), backend_(std::move(backend)), transfer_operator_(this),
    read_only_(read_only), config_(std::move(config)), in_ep_(interface_endpoint(handle_interface, 0, 0).address),
    out_ep_(interface_endpoint(handle_interface, 0, 1).address) {
    if (config_.vendor.empty()) {
        // 默认设备字符串：USB 存储的 INQUIRY 厂商/型号是设备身份，
        // e2e 和已有工具按这两个值识别本库导出的 U 盘
        config_.vendor = "Usbipdcp";
    }
    if (config_.product.empty()) {
        config_.product = "Usbipdcpp Virtua";
    }
    if (config_.revision.empty()) {
        config_.revision = "1.00";
    }
    if (config_.serial.empty()) {
        config_.serial = "USBIPDCPSN";
    }

    // 容量 > 2^32-1 块（2TB @ 512B）时 READ/WRITE/READ CAPACITY (10) 的 32 位
    // LBA 无法寻址。本项目只提供 10 字节 CDB 的读写，超限只能提示用户缩容
    if (backend_ && backend_->block_count() > 0xFFFFFFFFull) {
        SPDLOG_ERROR("存储容量 {} 块（{} 字节）超过 2TB，10 字节 CDB 无法寻址，请缩小镜像",
                     backend_->block_count(), backend_->block_count() * backend_->block_size());
    }
    if (backend_ && !backend_->is_valid()) {
        // 后端构造时就失败了（镜像打不开/映射失败）：设备仍会出现在设备列表里，
        // 但所有读写都会回 CHECK CONDITION
        SPDLOG_ERROR("存储后端不可用（镜像文件打开或映射失败），MSC 设备无法读写数据");
    }
}

UsbInterface MscBulkOnlyHandler::make_interface(std::uint8_t in_ep, std::uint8_t out_ep,
                                                std::uint16_t max_packet_size) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::MassStorage),
            .interface_subclass = 0x06, // SCSI transparent
            .interface_protocol = 0x50, // Bulk-Only Transport
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = max_packet_size,
                                .interval = 0},
                    UsbEndpoint{.address = out_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = max_packet_size,
                                .interval = 0},
            }},
            .interface_string = L"Usbipdcpp Mass Storage",
    };
}

TransferOperator *MscBulkOnlyHandler::get_transfer_operator() {
    return &transfer_operator_;
}

void MscBulkOnlyHandler::on_connection() {
    std::lock_guard lock(mutex_);
    reset_bot_state();
}

void MscBulkOnlyHandler::on_disconnection() {
    std::lock_guard lock(mutex_);
    reset_bot_state();
}

void MscBulkOnlyHandler::on_configuration(std::uint8_t configuration) {
    (void) configuration;
    std::lock_guard lock(mutex_);
    reset_bot_state();
}

void MscBulkOnlyHandler::on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    (void) alternate_setting;
    if (interface_number != this->interface_number()) {
        return;
    }
    std::lock_guard lock(mutex_);
    reset_bot_state();
}

void MscBulkOnlyHandler::on_endpoint_halt(const EndpointInfo &info, bool halted) {
    if (halted) {
        return;
    }
    // BOT 1.0 §6.6.1：无效 CBW 的 STALL 状态必须保持到 Reset Recovery。
    // 主机在 Bulk-Only Reset 之前发 CLEAR_FEATURE 时，DeviceHandler 会先清 halt，
    // 这里立即重新置上，避免无效 CBW 后的数据被当成新命令解析
    std::lock_guard lock(mutex_);
    if (invalid_cbw_) {
        report_endpoint_stall(info.endpoint.address);
    }
}

void MscBulkOnlyHandler::reset_bot_state() {
    // 连接/断开、SET_CONFIGURATION、SET_INTERFACE、Bulk-Only Reset 都回到
    // 初始状态：丢弃半条 CBW、未完成的数据阶段和 mmap 游标。Bulk-Only Reset
    // 不碰端点的 toggle/STALL（BOT 1.0 §3.1 要求保留）
    state_ = BotState::Idle;
    current_cbw_ = {};
    cbw_received_ = 0;
    staging_data_.clear();
    staging_offset_ = 0;
    data_residue_ = 0;
    command_failed_ = false;
    failure_residue_ = 0;
    invalid_cbw_ = false;
    data_in_pad_remaining_ = 0;
    data_out_unmap_ = false;
    data_out_write_same_ = false;
    unmap_data_length_ = 0;
    read_mmap_base_ = nullptr;
    read_total_size_ = 0;
    write_mmap_base_ = nullptr;
    write_accumulated_ = 0;
    csw_ = {};
}

void MscBulkOnlyHandler::fail_command_locked(std::uint8_t key, std::uint8_t asc, std::uint8_t ascq) {
    command_failed_ = true;
    set_sense(key, asc, ascq);
    const auto transfer_len = current_cbw_.dCBWDataTransferLength;
    failure_residue_ = transfer_len;

    // BOT 1.0 §6.7.2/§6.7.3：数据阶段尚未完成就失败时，设备可以提前
    // STALL 对应方向的 bulk 端点（TinyUSB fail_scsi_op 同样处理），主机
    // 清 halt 后再读取 CSW。这里不接收/填充主机剩余数据，避免大失败的
    // 无效传输。
    if (transfer_len > 0) {
        const auto endpoint = (current_cbw_.bmCBWFlags & 0x80) != 0 ? in_ep_ : out_ep_;
        report_endpoint_stall(endpoint);
    }
    state_ = BotState::Status;
}

bool MscBulkOnlyHandler::can_receive(std::uint8_t address, std::size_t length) const {
    if (address != out_ep_) {
        return false;
    }
    std::lock_guard lock(mutex_);
    // 只有 Idle（等 CBW）和 DataOut（收写数据）能接受 OUT；DataIn/Status 阶段
    // 主机不能发 OUT，传输层此时也不该挂接收，否则会把 CSW 或主机错误数据
    // 当成下一条 CBW 的字节（BOT 1.0 §5.3.2 数据阶段的端点方向）
    if (state_ == BotState::Idle) {
        // CBW 固定 31 字节（BOT 1.0 §5.1），累积数组是定长；超出的字节按
        // 协议偏差截断（consume_out_locked 已处理），不会溢出
        return true;
    }
    if (state_ != BotState::DataOut || write_mmap_base_ != nullptr) {
        return state_ == BotState::DataOut;
    }
    // 普通 staging 路径：这一笔要整段放得下才接收，否则传输层按 USB 2.0
    // §8.5.1 NAK；CBW 解析阶段已保证命令声明的总量不超过预算
    const auto need = std::min(length, out_remaining_locked());
    return staging_data_.available() >= need;
}

std::uint32_t MscBulkOnlyHandler::next_out_transfer_length(std::uint8_t address) const {
    if (address != out_ep_) {
        return 0;
    }
    std::lock_guard lock(mutex_);
    // BOT 数据阶段知道了 dCBWDataTransferLength：把剩余字节全部交给传输层，
    // raw-gadget 可以一次挂完整段，不必按 MPS 拆成几十次 EP_READ
    return static_cast<std::uint32_t>(out_remaining_locked());
}

std::size_t MscBulkOnlyHandler::in_total_size() const noexcept {
    return read_mmap_base_ != nullptr ? read_total_size_ : staging_data_.size();
}

std::size_t MscBulkOnlyHandler::out_remaining_locked() const noexcept {
    if (state_ != BotState::DataOut || backend_ == nullptr) {
        return 0;
    }
    const auto block_size = backend_->block_size();
    if (block_size == 0) {
        return 0;
    }
    if (data_out_unmap_) {
        return staging_data_.size() < unmap_data_length_ ? unmap_data_length_ - staging_data_.size() : 0;
    }
    if (data_out_write_same_) {
        return staging_data_.size() < block_size ? block_size - staging_data_.size() : 0;
    }
    const auto total = static_cast<std::size_t>(write_count_) * block_size;
    const auto received = write_mmap_base_ != nullptr ? write_accumulated_ : staging_data_.size();
    return received < total ? total - received : 0;
}

InResult MscBulkOnlyHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    if (address != in_ep_) {
        return InResult::no_data();
    }

    std::lock_guard lock(mutex_);
    switch (state_) {
        case BotState::DataIn: {
            const auto total = in_total_size();
            if (staging_offset_ < total) {
                if (buffer.empty()) {
                    return InResult::no_data();
                }
                const auto length = std::min(buffer.size(), total - staging_offset_);
                const auto *source = read_mmap_base_ != nullptr
                                             ? static_cast<const std::uint8_t *>(read_mmap_base_) + staging_offset_
                                             : staging_data_.data().data() + staging_offset_;
                std::memcpy(buffer.data(), source, length);
                staging_offset_ += length;
                std::size_t written = length;

                if (staging_offset_ >= total) {
                    // BOT 1.0 §6.2：residue = dCBWDataTransferLength - 实际传输字节数。
                    // 主机声明长度大于设备响应时，§6.7.2 允许用填充数据补齐，
                    // 避免短包（也就避免强制 STALL Bulk-In）
                    const auto requested = current_cbw_.dCBWDataTransferLength;
                    data_residue_ = requested > total ? requested - static_cast<std::uint32_t>(total) : 0;
                    // 有效数据已全部交给主机；清掉 staging/mmap 游标，后续
                    // 只剩填充字节，不能再次从头返回有效数据
                    staging_data_.clear();
                    read_mmap_base_ = nullptr;
                    read_total_size_ = 0;
                    staging_offset_ = 0;
                    if (requested > total) {
                        data_in_pad_remaining_ = requested - static_cast<std::uint32_t>(total);
                        // BOT 1.0 §6.7.2 Case (4)/(5)（Hi > Di）：设备可以发填充
                        // 数据补到 dCBWDataTransferLength；如果实际传输长度小于
                        // 主机声明长度，则必须以短包结束并 STALL Bulk-In。
                        // 本设备选“填满”这条路径。填充不能拆到下一次 IN：
                        // 端点回调一次只返回一个 InResult，先返回有效数据的短包
                        // 就已经构成“实际传输少于 dCBWDataTransferLength”，
                        // 主机会立即转去读 CSW；设备却还在等下一条 IN 补零，
                        // 两边互等（Windows USBSTOR 枚举 READ FORMAT CAPACITIES
                        // 252 字节、设备 12 字节时实测卡死）。所以本次回调里
                        // 必须把当前 buffer 能容纳的填充一起写进去。
                        const auto pad_now = std::min<std::size_t>(
                                data_in_pad_remaining_, buffer.size() - written);
                        std::memset(buffer.data() + written, 0, pad_now);
                        written += pad_now;
                        data_in_pad_remaining_ -= static_cast<std::uint32_t>(pad_now);
                        if (data_in_pad_remaining_ == 0) {
                            state_ = BotState::Status;
                        }
                    }
                    else {
                        state_ = BotState::Status;
                    }
                }
                return InResult::data(written);
            }

            if (data_in_pad_remaining_ > 0) {
                if (buffer.empty()) {
                    return InResult::no_data();
                }
                const auto length =
                        std::min<std::uint32_t>(static_cast<std::uint32_t>(buffer.size()), data_in_pad_remaining_);
                std::memset(buffer.data(), 0, length);
                data_in_pad_remaining_ -= length;
                if (data_in_pad_remaining_ == 0) {
                    state_ = BotState::Status;
                }
                return InResult::data(length);
            }

            // 防御：正常情况下 offset 到 total 时已经切到 Status
            data_residue_ = 0;
            state_ = BotState::Status;
            return InResult::no_data();
        }

        case BotState::Status: {
            // CSW 固定 13 字节（BOT 1.0 §5.2）：签名、原样回传的 Tag、residue、
            // bCSWStatus（0=成功，1=命令失败，2=phase error）。residue 必须是
            // 主机声明长度与实际传输字节数的差额，主机据此判断短包
            csw_.dCSWSignature = CSW_SIGNATURE;
            csw_.dCSWTag = current_cbw_.dCBWTag;
            if (command_failed_) {
                // BOT 1.0 §5.2：residue = dCBWDataTransferLength - 实际处理字节数。
                // 早期失败未处理任何数据（residue=声明长度）；数据阶段中途
                // 失败由具体命令记录实际处理量
                csw_.dCSWDataResidue = failure_residue_;
                csw_.bCSWStatus = 1;
                command_failed_ = false;
                failure_residue_ = 0;
            }
            else {
                csw_.dCSWDataResidue = data_residue_;
                csw_.bCSWStatus = 0;
            }

            const auto length = std::min(buffer.size(), sizeof(CSW));
            SPDLOG_TRACE("MSC CSW tag=0x{:08X} status={} residue={}", csw_.dCSWTag, csw_.bCSWStatus,
                         csw_.dCSWDataResidue);
            std::memcpy(buffer.data(), &csw_, length);
            state_ = BotState::Idle;
            // DataIn/Status 阶段 can_receive 一直为 false，`DcdBackend` 早已
            // 停止提交 OUT；回到 Idle 必须唤醒它，否则 CSW 之后永远收不到
            // 下一条 CBW。等价于 USB 2.0 §8.5.1 的 NAK 恢复
            notify_out_ready(out_ep_);
            return InResult::data(length);
        }

        default:
            // Idle 没有要发的数据；DataOut 方向错误地来了 IN 请求
            return InResult::no_data();
    }
}

void MscBulkOnlyHandler::on_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    if (address != out_ep_) {
        return;
    }

    bool notify = false;
    {
        std::lock_guard lock(mutex_);
        consume_out_locked(data);
        // CBW 解析完或 DataOut 收满后，IN 方向可能已经有 CSW/数据可发。
        // 传输层可能此前收到 NoData 而没有挂端点，这里必须主动叫醒它；
        // 无效 CBW 时 IN 端点已被 halt，叫醒是为了让已挂起的 IN URB 以
        // STALL 结束（BOT 1.0 §6.6.1）
        notify = state_ == BotState::DataIn || state_ == BotState::Status ||
                 is_endpoint_halted(in_ep_);
    }
    if (notify) {
        notify_in_ready(in_ep_);
    }
}

void MscBulkOnlyHandler::fail_staging_locked() {
    command_failed_ = true;
    set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::WriteError));
    state_ = BotState::Status;
    report_endpoint_stall(out_ep_);
}

void MscBulkOnlyHandler::consume_out_locked(std::span<const std::uint8_t> data) {
    switch (state_) {
        case BotState::Idle: {
            if (invalid_cbw_) {
                // BOT 1.0 §6.6.1：无效 CBW 后两条 bulk 端点都已 STALL，
                // 不会再有数据进来；这里只做防御
                return;
            }
            if (data.empty()) {
                return;
            }
            // CBW 固定 31 字节，但一次 OUT 可能只送来一部分（主机单次提交
            // 长度可以小于 CBW）；按字节累积到 31 字节再解析，多出的字节
            // 不属于这条 CBW，直接截断（后续字节应属于数据阶段）
            const auto missing = sizeof(CBW) - cbw_received_;
            const auto length = std::min(data.size(), missing);
            std::memcpy(cbw_bytes_.data() + cbw_received_, data.data(), length);
            cbw_received_ += length;
            if (cbw_received_ == sizeof(CBW)) {
                std::memcpy(&current_cbw_, cbw_bytes_.data(), sizeof(CBW));
                cbw_received_ = 0;
                handle_cbw_locked();
            }
            return;
        }

        case BotState::DataOut: {
            if (data_out_unmap_) {
                const auto missing = staging_data_.size() < unmap_data_length_
                                             ? unmap_data_length_ - staging_data_.size()
                                             : 0;
                const auto length = std::min(data.size(), missing);
                if (!staging_data_.append(data.first(length))) {
                    fail_staging_locked();
                    return;
                }
                if (staging_data_.size() >= unmap_data_length_) {
                    process_unmap_locked();
                }
                return;
            }

            if (data_out_write_same_) {
                const auto block_size = backend_->block_size();
                const auto missing = staging_data_.size() < block_size ? block_size - staging_data_.size() : 0;
                const auto length = std::min(data.size(), missing);
                if (!staging_data_.append(data.first(length))) {
                    fail_staging_locked();
                    return;
                }
                if (staging_data_.size() >= block_size) {
                    process_write_same_locked();
                    // BOT 1.0 §6.7.3 case (11) Ho > Do：主机声明长度大于设备
                    // 实际要处理的 1 块时，提前 STALL Bulk-Out，不能把剩余
                    // 数据留到 Status 阶段
                    if (current_cbw_.dCBWDataTransferLength > block_size) {
                        report_endpoint_stall(out_ep_);
                    }
                }
                return;
            }

            if (backend_ == nullptr) {
                command_failed_ = true;
                failure_residue_ = current_cbw_.dCBWDataTransferLength;
                state_ = BotState::Status;
                report_endpoint_stall(out_ep_);
                return;
            }

            const auto block_size = backend_->block_size();
            const auto expected = static_cast<std::size_t>(write_count_) * block_size;
            if (write_mmap_base_ != nullptr) {
                // 零拷贝 WRITE：传输层已把数据写进映射内存时走 direct 路径，
                // 这里是普通 on_out 回退
                const auto missing = write_accumulated_ < expected ? expected - write_accumulated_ : 0;
                const auto length = std::min(data.size(), missing);
                std::memcpy(static_cast<std::uint8_t *>(write_mmap_base_) + write_accumulated_, data.data(),
                            length);
                write_accumulated_ += length;
                if (data.size() > length) {
                    // 主机声明的数据阶段比 CBW 还长：多余部分丢弃并回 CHECK CONDITION
                    SPDLOG_ERROR("MSC WRITE 数据阶段超长：已收={} 期望={}", write_accumulated_, expected);
                    command_failed_ = true;
                    set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::InvalidFieldInCdb));
                    write_mmap_base_ = nullptr;
                    write_accumulated_ = 0;
                    state_ = BotState::Status;
                    report_endpoint_stall(out_ep_);
                    return;
                }
                if (write_accumulated_ >= expected) {
                    write_mmap_base_ = nullptr;
                    write_accumulated_ = 0;
                    data_residue_ = 0;
                    state_ = BotState::Status;
                }
                return;
            }

            const auto missing = staging_data_.size() < expected ? expected - staging_data_.size() : 0;
            const auto length = std::min(data.size(), missing);
            if (!staging_data_.append(data.first(length))) {
                // 零堆构建的暂存预算装不下本命令（CBW 解析时应已拦下）
                fail_staging_locked();
                return;
            }
            if (staging_data_.size() >= expected) {
                const auto written = backend_->write(write_lba_, write_count_, staging_data_.data().data());
                if (written < expected) {
                    SPDLOG_ERROR("WRITE10 LBA={} count={} 短写：期望{}字节，实际{}字节", write_lba_, write_count_,
                                 expected, written);
                    command_failed_ = true;
                    set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::WriteError));
                    // §5.2：residue = 声明长度 - 实际处理字节数。
                    // CBW 是 packed 结构，多字节字段不能按引用传给 std::min
                    // （未对齐引用是 UB）；先拷贝到对齐的局部变量
                    const auto declared = current_cbw_.dCBWDataTransferLength;
                    failure_residue_ =
                            declared - std::min<std::uint32_t>(declared, static_cast<std::uint32_t>(written));
                }
                staging_data_.clear();
                data_residue_ = 0;
                state_ = BotState::Status;
                // §6.7.3 case (11)：声明长度大于设备实际处理的块数时 STALL
                // Bulk-Out，主机清 halt 后再读 CSW
                if (current_cbw_.dCBWDataTransferLength > expected) {
                    report_endpoint_stall(out_ep_);
                }
            }
            return;
        }

        default:
            // DataIn/Status 阶段主机不应发 OUT 数据；丢弃
            return;
    }
}

void MscBulkOnlyHandler::handle_cbw_locked() {
    // 上一个命令的 IN 数据此时已经被主机取走（否则不会发新 CBW），可以清空
    staging_data_.clear();
    staging_offset_ = 0;
    read_mmap_base_ = nullptr;
    read_total_size_ = 0;
    write_mmap_base_ = nullptr;
    write_accumulated_ = 0;
    data_residue_ = 0;

    // CBW 签名必须是 0x43425355（"USBC"，BOT 1.0 §5.1）。无效 CBW 按
    // §6.6.1 处理：STALL Bulk-In，接受并丢弃 Bulk-Out 数据，保持到主机
    // 执行 Reset Recovery；不能返回 CSW（主机此时不会按 CSW 解析）
    // CBW 是 packed 结构，字段直接传引用会绑定到未对齐地址（UB），先拷贝
    const auto signature = current_cbw_.dCBWSignature;
    if (signature != CBW_SIGNATURE) {
        SPDLOG_ERROR("无效 CBW 签名: 0x{:08X}", signature);
        invalid_cbw_ = true;
        command_failed_ = false;
        failure_residue_ = 0;
        state_ = BotState::Idle;
        report_endpoint_stall(in_ep_);
        report_endpoint_stall(out_ep_);
        return;
    }

    // bmCBWFlags 的 D7 是数据阶段方向（1=Device→Host），dCBWDataTransferLength
    // 是主机期望的数据阶段字节数；dCBWTag 由主机分配，CSW 必须原样回传
    const std::uint8_t cmd = current_cbw_.CBWCB[0];
    const bool is_data_in = (current_cbw_.bmCBWFlags & 0x80) != 0;
    const auto transfer_len = current_cbw_.dCBWDataTransferLength;
    const auto cbw_tag = current_cbw_.dCBWTag;
    SPDLOG_TRACE("MSC CBW cmd=0x{:02X} dir={} len={} tag=0x{:08X}", cmd, is_data_in ? "in" : "out",
                 transfer_len, cbw_tag);

    // 新命令开始清除上一条命令的 sense；REQUEST SENSE 例外，它必须读到
    // 上一条失败命令留下的原因（SPC-5 sense 数据生命周期）
    if (cmd != ScsiCmd::RequestSense) {
        set_sense(to_byte(ScsiSenseKey::NoSense), to_byte(ScsiAsc::NoAdditionalSense));
    }

    SPDLOG_DEBUG("CBW cmd=0x{:02X} dir={} len={}", cmd, is_data_in ? "IN" : "OUT", transfer_len);

    switch (cmd) {
        case ScsiCmd::TestUnitReady:
            if (backend_ == nullptr || !backend_->is_valid()) {
                // SPC-5：无介质时 TEST UNIT READY 回 NOT READY / MEDIUM NOT PRESENT
                fail_command_locked(to_byte(ScsiSenseKey::NotReady), to_byte(ScsiAsc::MediumNotPresent));
            }
            else {
                state_ = BotState::Status;
            }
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
            set_sense(to_byte(ScsiSenseKey::NoSense), to_byte(ScsiAsc::NoAdditionalSense));
            const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(SenseData)));
            staging_offset_ = 0;
            staging_data_.try_assign(
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&sense), length));
            state_ = BotState::DataIn;
            break;
        }

        case ScsiCmd::Inquiry: {
            const bool evpd = (current_cbw_.CBWCB[1] & 0x01) != 0;
            const std::uint8_t page = current_cbw_.CBWCB[2];
            if (!evpd) {
                InquiryData inquiry{};
                inquiry.rmb = 0x80; // 可移动介质
                inquiry.version = 0x07; // SPC-5
                // byte 3：bit4 = HiSup（层次 LUN 寻址），bit3-0 = 响应数据格式。
                // 本设备只有 LUN 0、用平坦寻址，HiSup=0；格式 2 是 SPC-5 定义
                inquiry.hisup_format = 0x02;
                inquiry.additional_length = sizeof(InquiryData) - 5;
                inquiry.cmdque = 0x02; // CmdQue=1（byte 7 bit1）
                copy_padded_ascii(std::span<std::uint8_t>(inquiry.vendor_id, sizeof(inquiry.vendor_id)),
                                  config_.vendor);
                copy_padded_ascii(std::span<std::uint8_t>(inquiry.product_id, sizeof(inquiry.product_id)),
                                  config_.product);
                copy_padded_ascii(std::span<std::uint8_t>(inquiry.product_revision,
                                                          sizeof(inquiry.product_revision)),
                                  config_.revision);
                const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(InquiryData)));
                staging_offset_ = 0;
                staging_data_.try_assign(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&inquiry), length));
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
                const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(VpdSupportedPages)));
                staging_offset_ = 0;
                staging_data_.try_assign(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&vpd), length));
            }
            else if (page == static_cast<std::uint8_t>(VpdPageCode::UnitSerialNumber)) {
                VpdUnitSerialNumber vpd{};
                vpd.page_code = static_cast<std::uint8_t>(VpdPageCode::UnitSerialNumber);
                const auto serial_length = std::min<std::size_t>(config_.serial.size(), sizeof(vpd.serial));
                put_be16(vpd.page_length, static_cast<std::uint16_t>(serial_length));
                std::memcpy(vpd.serial, config_.serial.data(), serial_length);
                const auto length = std::min(transfer_len, static_cast<std::uint32_t>(4 + serial_length));
                staging_offset_ = 0;
                staging_data_.try_assign(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&vpd), length));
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
                const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(VpdBlockLimits)));
                staging_offset_ = 0;
                staging_data_.try_assign(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&vpd), length));
            }
            else if (page == static_cast<std::uint8_t>(VpdPageCode::BlockDeviceCharacteristics)) {
                // Block Device Characteristics（SBC-4 §5.4.3 Table 439）：
                // non-rotating（Table 440），其余特性不报告
                VpdBlockDeviceCharacteristics vpd{};
                vpd.page_code = static_cast<std::uint8_t>(VpdPageCode::BlockDeviceCharacteristics);
                put_be16(vpd.page_length, sizeof(VpdBlockDeviceCharacteristics) - 4);
                put_be16(vpd.medium_rotation_rate, MSC_MEDIUM_ROTATION_NON_ROTATING);
                const auto length =
                        std::min(transfer_len, static_cast<std::uint32_t>(sizeof(VpdBlockDeviceCharacteristics)));
                staging_offset_ = 0;
                staging_data_.try_assign(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&vpd), length));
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
                const auto length =
                        std::min(transfer_len, static_cast<std::uint32_t>(sizeof(VpdLogicalBlockProvisioning)));
                staging_offset_ = 0;
                staging_data_.try_assign(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&vpd), length));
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
            // MODE SENSE (6)：4 字节模式头，无块描述符/页面。WP 位在
            // byte 2 的 bit7（只读介质）
            ModeSense6Data mode{};
            mode.mode_data_length = sizeof(ModeSense6Data) - 1;
            if (read_only_) {
                mode.wp = 0x80;
            }
            const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(ModeSense6Data)));
            staging_offset_ = 0;
            staging_data_.try_assign(
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&mode), length));
            state_ = BotState::DataIn;
            break;
        }

        case ScsiCmd::PreventAllowMediumRemoval:
            state_ = BotState::Status;
            break;

        case ScsiCmd::ReadFormatCapacities: {
            // READ FORMAT CAPACITIES：Windows 客户端枚举/格式化时会发，
            // 回一个 8 字节格式化容量描述符
            ReadFormatCapacitiesData buf{};
            const auto blocks = backend_ ? backend_->block_count() : 0;
            const std::uint32_t block_size = backend_ ? backend_->block_size() : 512;
            buf.list_length = 8; // 一个 8 字节描述符
            put_be32(buf.capacity, static_cast<std::uint32_t>(blocks));
            // Format Type 在 byte 8 的 bit7-2（2 = 已格式化介质），
            // 不能直接把 0x02 写进整字节，否则主机会解析成类型 0
            buf.format_type = static_cast<std::uint8_t>(
                    static_cast<std::uint8_t>(ScsiFormatType::FormattedMedia) << 2);
            put_be24(buf.block_size, block_size);
            const auto length =
                    std::min(transfer_len, static_cast<std::uint32_t>(sizeof(ReadFormatCapacitiesData)));
            staging_offset_ = 0;
            staging_data_.try_assign(
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&buf), length));
            state_ = BotState::DataIn;
            break;
        }

        case ScsiCmd::ReadCapacity16: {
            // backend_ 为空（设备配置错误）时不能解引用；块数为 0 时
            // 也不能让 block_count()-1 回绕成 2^64-1（主机会据此建出超大卷）
            const auto blocks = backend_ ? backend_->block_count() : 0;
            ReadCapacity16Data buf{};
            put_be64(buf.last_lba, blocks > 0 ? blocks - 1 : 0);
            put_be32(buf.block_size, backend_ ? backend_->block_size() : 512);
            // SBC-4 §3.23.2 Table 122：byte 14 bit7 = LBPME，置 1 主机才会去读
            // 0xB2/0xB0 并启用 discard；bit6 = LBPRZ，punch_hole 后读回全 0
            buf.lbpme_lbprz_lowest_aligned[0] = RC16_LBPME | RC16_LBPRZ;
            const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(ReadCapacity16Data)));
            staging_offset_ = 0;
            staging_data_.try_assign(
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&buf), length));
            state_ = BotState::DataIn;
            break;
        }

        case ScsiCmd::ReadCapacity10: {
            // READ CAPACITY (10)：8 字节响应，last LBA + block size 都是
            // 32 位大端（SBC-4 §3.22.2 Table 120）
            const auto blocks = backend_ ? backend_->block_count() : 0;
            ReadCapacity10Data buf{};
            put_be32(buf.last_lba, static_cast<std::uint32_t>(blocks > 0 ? blocks - 1 : 0));
            put_be32(buf.block_size, backend_ ? backend_->block_size() : 512);
            const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(ReadCapacity10Data)));
            staging_offset_ = 0;
            staging_data_.try_assign(
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&buf), length));
            state_ = BotState::DataIn;
            break;
        }

        case ScsiCmd::Read10:
        case ScsiCmd::Write10: {
            const auto *cdb = reinterpret_cast<const ReadWrite10Cdb *>(current_cbw_.CBWCB);
            const auto lba = get_be32(cdb->lba);
            auto count = get_be16(cdb->block_count);
            // SCSI 约定：READ/WRITE (10) 的块数 0 表示 256 块（16 位字段
            // 无法表示 65536），与 WRITE SAME 的 0=到介质末尾不同
            if (count == 0) {
                count = 256;
            }

            // 64 位比较：lba 接近 0xFFFFFFFF 时 uint32_t 的 lba+count 会回绕，
            // 越界 CDB 可绕过检查直接读写后端缓冲区
            if (static_cast<std::uint64_t>(lba) + count > (backend_ ? backend_->block_count() : 0)) {
                SPDLOG_WARN("SCSI cmd 0x{:02X} LBA={} count={} 超出范围", cmd, lba, count);
                fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest),
                                    to_byte(ScsiAsc::LogicalBlockAddressOutOfRange));
                break;
            }

            if (cmd == ScsiCmd::Read10) {
                // READ：优先 mmap 直发（sendfile 路径），否则回退 staging
                staging_offset_ = 0;
                read_lba_ = lba;
                read_mmap_base_ = backend_->get_direct_buffer(lba);
                read_total_size_ = static_cast<std::size_t>(count) * backend_->block_size();
                if (read_mmap_base_ != nullptr) {
                    staging_data_.clear();
                }
                else {
                    // 零堆构建的暂存预算可能小于多块 READ：放不整块就按
                    // CDB 超出设备能力失败（BOT 1.0 §5.3.2 允许提前 STALL）
                    if (!staging_data_.try_resize(read_total_size_)) {
                        SPDLOG_ERROR("READ10 LBA={} count={} 超过暂存预算 {} 字节", lba, count,
                                     staging_data_.capacity_limit());
                        fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest),
                                            to_byte(ScsiAsc::InvalidFieldInCdb));
                        break;
                    }
                    const auto read_bytes = backend_->read(lba, count, staging_data_.data().data());
                    // 后端可能短读（镜像被截断、I/O 错误）：必须回 CHECK CONDITION
                    if (read_bytes < read_total_size_) {
                        SPDLOG_ERROR("READ10 LBA={} count={} 短读：期望{}字节，实际{}字节", lba, count,
                                     read_total_size_, read_bytes);
                        staging_data_.clear();
                        fail_command_locked(to_byte(ScsiSenseKey::MediumError),
                                            to_byte(ScsiAsc::UnrecoveredReadError));
                        break;
                    }
                }
                state_ = BotState::DataIn;
            }
            else if (read_only_) {
                fail_command_locked(to_byte(ScsiSenseKey::DataProtect), to_byte(ScsiAsc::WriteProtected));
            }
            else {
                // WRITE：优先 mmap 直写（socket 直读入 mmap），否则回退 staging
                write_lba_ = lba;
                write_count_ = count;
                write_accumulated_ = 0;
                write_mmap_base_ = backend_->get_direct_buffer(lba);
                if (write_mmap_base_ == nullptr) {
                    staging_data_.clear();
                    const auto total = static_cast<std::size_t>(count) * backend_->block_size();
                    if (total > staging_data_.capacity_limit()) {
                        // 没有 mmap 直写且暂存放不下整笔 WRITE：CBW 声明超出
                        // 设备暂存能力，数据阶段开始前失败（BOT 1.0 §5.3.2）
                        SPDLOG_ERROR("WRITE10 LBA={} count={} 超过暂存预算 {} 字节", lba, count,
                                     staging_data_.capacity_limit());
                        fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest),
                                            to_byte(ScsiAsc::InvalidFieldInCdb));
                        break;
                    }
                    staging_data_.reserve(total);
                }
                state_ = BotState::DataOut;
            }
            break;
        }

        case ScsiCmd::StartStopUnit:
        case ScsiCmd::Verify10:
            state_ = BotState::Status;
            break;

        case ScsiCmd::SynchronizeCache:
            // 虚拟设备没有写缓存，数据早已落盘，直接成功
            state_ = BotState::Status;
            break;

        case ScsiCmd::ModeSense10: {
            // MODE SENSE (10)：8 字节模式头，无块描述符/页面。WP 位位置与
            // 6 字节版不同（byte 3 bit7），对齐内核 do_mode_sense
            ModeSense10Data mode{};
            put_be16(mode.mode_data_length, sizeof(ModeSense10Data) - 2);
            if (read_only_) {
                mode.wp = 0x80;
            }
            const auto length = std::min(transfer_len, static_cast<std::uint32_t>(sizeof(ModeSense10Data)));
            staging_offset_ = 0;
            staging_data_.try_assign(
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(&mode), length));
            state_ = BotState::DataIn;
            break;
        }

        case ScsiCmd::WriteSame10:
        case ScsiCmd::WriteSame16: {
            // WRITE SAME：CDB[1] 位布局（SBC-4 §3.73 Table 236 / §3.74
            // Table 237）：bit7-5 = WRPROTECT、bit4 = ANCHOR、bit3 = UNMAP、
            // bit2-0 保留。UNMAP=1 无数据阶段，直接 punch_hole；UNMAP=0 收
            // 1 个逻辑块，用该数据填充整个 LBA 范围。块数 0 = 到介质末尾
            //（与 READ/WRITE 10 的 0=256 块语义不同）
            const bool unmap = (current_cbw_.CBWCB[1] & 0x08) != 0;
            std::uint64_t lba;
            std::uint64_t count;
            if (cmd == ScsiCmd::WriteSame10) {
                const auto *cdb = reinterpret_cast<const WriteSame10Cdb *>(current_cbw_.CBWCB);
                lba = get_be32(cdb->lba);
                count = get_be16(cdb->block_count);
            }
            else {
                const auto *cdb = reinterpret_cast<const WriteSame16Cdb *>(current_cbw_.CBWCB);
                lba = get_be64(cdb->lba);
                count = get_be32(cdb->block_count);
            }
            const auto blocks = backend_ ? backend_->block_count() : 0;
            if (lba >= blocks) {
                SPDLOG_WARN("WRITE SAME LBA={} 超出范围", lba);
                fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest),
                                    to_byte(ScsiAsc::LogicalBlockAddressOutOfRange));
                break;
            }
            if (count == 0) {
                count = blocks - lba; // 0 = 直到介质末尾
            }
            if (read_only_ || count > blocks - lba) {
                SPDLOG_WARN("WRITE SAME LBA={} cnt={} 超出范围或只读", lba, count);
                fail_command_locked(to_byte(read_only_ ? ScsiSenseKey::DataProtect : ScsiSenseKey::IllegalRequest),
                                    to_byte(read_only_ ? ScsiAsc::WriteProtected
                                                       : ScsiAsc::LogicalBlockAddressOutOfRange));
                break;
            }
            if (unmap) {
                backend_->punch_hole(lba, count);
                state_ = BotState::Status;
            }
            else {
                if (static_cast<std::size_t>(backend_->block_size()) > staging_data_.capacity_limit()) {
                    // 单块都放不下：WRITE SAME 的数据阶段无法暂存（BOT 1.0
                    // §5.3.2 允许在数据阶段前失败）
                    fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest),
                                        to_byte(ScsiAsc::InvalidFieldInCdb));
                    break;
                }
                write_same_lba_ = lba;
                write_same_count_ = count;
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
            fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest),
                                to_byte(ScsiAsc::InvalidCommandOperationCode));
            break;

        case ScsiCmd::Unmap: {
            // 数据长度以 CBW.dCBWDataTransferLength 为准（某些内核 CDB 参数长度为 0）
            const auto data_length = current_cbw_.dCBWDataTransferLength;
            if (read_only_ || backend_ == nullptr || !backend_->is_valid()) {
                fail_command_locked(
                        to_byte(read_only_ ? ScsiSenseKey::DataProtect : ScsiSenseKey::NotReady),
                        to_byte(read_only_ ? ScsiAsc::WriteProtected : ScsiAsc::MediumNotPresent));
                break;
            }
            // 本设备在 VPD 0xB0 里只宣告了最多 64 个描述符；超过这个长度的
            // 参数表不可能来自遵守能力的驱动，直接拒绝，避免按 CBW 声明长度
            // 无限累积主机数据
            constexpr std::uint32_t max_parameter_bytes =
                    8 + 16 * MSC_MAX_UNMAP_BLOCK_DESCRIPTORS;
            if (data_length > max_parameter_bytes ||
                static_cast<std::size_t>(data_length) > staging_data_.capacity_limit()) {
                SPDLOG_WARN("UNMAP 参数表长度 {} 超过上限 {}", data_length,
                            std::min<std::size_t>(max_parameter_bytes, staging_data_.capacity_limit()));
                fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::InvalidFieldInCdb));
                break;
            }
            if (data_length == 0) {
                state_ = BotState::Status;
                break;
            }
            unmap_data_length_ = data_length;
            data_out_unmap_ = true;
            staging_offset_ = 0;
            staging_data_.clear();
            staging_data_.reserve(unmap_data_length_);
            state_ = BotState::DataOut;
            break;
        }

        default:
            SPDLOG_WARN("不支持的 SCSI 命令: 0x{:02X}", cmd);
            fail_command_locked(to_byte(ScsiSenseKey::IllegalRequest),
                                to_byte(ScsiAsc::InvalidCommandOperationCode));
            break;
    }
}

void MscBulkOnlyHandler::process_unmap_locked() {
    auto &data = staging_data_;
    // SBC-4 UNMAP 参数表：前 8 字节是列表头，其后每个块描述符 16 字节。
    // 先整体校验再执行——LBA 或块数超出介质范围时必须回 CHECK CONDITION，
    // 不能把越界范围交给 punch_hole（后端会直接 memset/fallocate，越界即
    // 写坏内存或镜像）
    const auto blocks = backend_->block_count();
    bool out_of_range = false;
    for (std::size_t i = 8; i + 16 <= data.size(); i += 16) {
        const auto *desc = reinterpret_cast<const UnmapBlockDescriptor *>(data.data().data() + i);
        const auto lba = get_be64(desc->lba);
        const auto count = get_be32(desc->block_count);
        if (lba > blocks || count > blocks - lba) {
            SPDLOG_WARN("UNMAP LBA={} cnt={} 超出介质范围（共{}块）", lba, count, blocks);
            out_of_range = true;
            break;
        }
    }
    if (out_of_range) {
        command_failed_ = true;
        set_sense(to_byte(ScsiSenseKey::IllegalRequest), to_byte(ScsiAsc::LogicalBlockAddressOutOfRange));
        // 数据阶段已完整收下，没有未处理的数据字节
        failure_residue_ = 0;
    }
    else {
        for (std::size_t i = 8; i + 16 <= data.size(); i += 16) {
            const auto *desc = reinterpret_cast<const UnmapBlockDescriptor *>(data.data().data() + i);
            backend_->punch_hole(get_be64(desc->lba), get_be32(desc->block_count));
        }
    }
    data.clear();
    data_out_unmap_ = false;
    data_residue_ = 0;
    state_ = BotState::Status;
}

void MscBulkOnlyHandler::process_write_same_locked() {
    // WRITE SAME 填充：收满 1 个逻辑块后逐块写入整个范围。填充数据只有
    // 1 块，而 write() 的 data 缓冲需完整 count 块，故每次只写 1 块
    const auto block_size = backend_->block_size();
    auto lba = write_same_lba_;
    auto count = write_same_count_;
    while (count > 0) {
        const auto written = backend_->write(lba, 1, staging_data_.data().data());
        // 短写必须回 CHECK CONDITION（同 READ/WRITE 的短读写处理）
        if (written < block_size) {
            SPDLOG_ERROR("WRITE SAME LBA={} 短写：期望{}字节，实际{}字节", lba, block_size, written);
            command_failed_ = true;
            set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::WriteError));
            // §5.2：residue = 声明长度 - 实际处理字节数（packed 字段先拷贝）
            const auto declared = current_cbw_.dCBWDataTransferLength;
            failure_residue_ = declared - std::min<std::uint32_t>(declared, static_cast<std::uint32_t>(written));
            break;
        }
        ++lba;
        --count;
    }
    staging_data_.clear();
    data_out_write_same_ = false;
    state_ = BotState::Status;
}

bool MscBulkOnlyHandler::start_direct_in(std::uint8_t address, std::size_t max_length,
                                         DirectIoSource &source) {
    if (address != in_ep_) {
        return false;
    }
    std::lock_guard lock(mutex_);
    // 只有 READ 的 mmap 内存可以直接交给传输层：staging 数据会随下一次
    // 命令的 CBW 清空，不能跨越回调生命周期
    if (state_ != BotState::DataIn || read_mmap_base_ == nullptr || max_length == 0) {
        return false;
    }
    const auto total = in_total_size();
    if (staging_offset_ >= total) {
        return false;
    }
    const auto length = std::min(max_length, total - staging_offset_);
    source.memory = {static_cast<const std::uint8_t *>(read_mmap_base_) + staging_offset_, length};
    // 绝对文件偏移：传输层 sendfile/splice 直接用它定位镜像内容
    source.offset = read_lba_ * backend_->block_size() + staging_offset_;
    source.length = length;
    source.complete = &MscBulkOnlyHandler::direct_in_complete;
    source.context = this;
    return true;
}

bool MscBulkOnlyHandler::start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) {
    if (address != out_ep_) {
        return false;
    }
    std::lock_guard lock(mutex_);
    // 只支持 mmap WRITE：staging 的 vector 可能在后续回调里扩容，不能把
    // 内部指针交给传输层异步写
    if (state_ != BotState::DataOut || write_mmap_base_ == nullptr || backend_ == nullptr ||
        length == 0) {
        return false;
    }
    const auto block_size = backend_->block_size();
    const auto expected = static_cast<std::size_t>(write_count_) * block_size;
    if (write_accumulated_ >= expected) {
        return false;
    }
    const auto capacity = std::min(length, expected - write_accumulated_);
    sink.memory = {static_cast<std::uint8_t *>(write_mmap_base_) + write_accumulated_, capacity};
    sink.capacity = capacity;
    // 绝对文件偏移：传输层 recv_direct 直接用它定位镜像内容
    sink.offset = write_lba_ * block_size + write_accumulated_;
    sink.complete = &MscBulkOnlyHandler::direct_out_complete;
    sink.context = this;
    return true;
}

void MscBulkOnlyHandler::direct_in_complete(void *context, std::size_t actual, std::uint32_t status) noexcept {
    if (status == DIRECT_IO_NOT_CONSUMED) {
        // 传输层无法直连，数据没有被消费；保持 DataIn 状态等它走普通路径
        return;
    }
    auto *self = static_cast<MscBulkOnlyHandler *>(context);
    bool notify = false;
    {
        std::lock_guard lock(self->mutex_);
        self->finish_direct_in_locked(actual, status);
        notify = self->state_ == BotState::Status;
    }
    if (notify) {
        self->notify_in_ready(self->in_ep_);
    }
}

void MscBulkOnlyHandler::direct_out_complete(void *context, std::size_t actual, std::uint32_t status) noexcept {
    if (status == DIRECT_IO_NOT_CONSUMED) {
        // 传输层无法直连，目标内存没有被写；保持 DataOut 状态
        return;
    }
    auto *self = static_cast<MscBulkOnlyHandler *>(context);
    bool notify = false;
    {
        std::lock_guard lock(self->mutex_);
        self->finish_direct_out_locked(actual, status);
        notify = self->state_ == BotState::Status;
    }
    if (notify) {
        self->notify_in_ready(self->in_ep_);
    }
}

void MscBulkOnlyHandler::finish_direct_in_locked(std::size_t actual, std::uint32_t status) {
    if (state_ != BotState::DataIn) {
        // 传输完成前发生了 Bulk-Only Reset/断开，数据已经无效
        return;
    }
    const auto total = in_total_size();
    const auto remaining = staging_offset_ < total ? total - staging_offset_ : 0;
    if (status != 0) {
        command_failed_ = true;
        set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::UnrecoveredReadError));
        // 失败发生在数据阶段，未向主机提供任何有效数据
        failure_residue_ = current_cbw_.dCBWDataTransferLength;
        staging_offset_ = 0;
        state_ = BotState::Status;
        report_endpoint_stall(in_ep_);
        return;
    }
    if (actual == 0 && remaining > 0) {
        command_failed_ = true;
        set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::UnrecoveredReadError));
        failure_residue_ = current_cbw_.dCBWDataTransferLength;
        staging_offset_ = 0;
        state_ = BotState::Status;
        report_endpoint_stall(in_ep_);
        return;
    }
    staging_offset_ += std::min(actual, remaining);
    if (staging_offset_ >= total) {
        const auto requested = current_cbw_.dCBWDataTransferLength;
        data_residue_ = requested > total ? requested - static_cast<std::uint32_t>(total) : 0;
        staging_offset_ = 0;
        // 有效数据已经发完：清掉 mmap 游标，后续只可能是填充字节
        read_mmap_base_ = nullptr;
        read_total_size_ = 0;
        // §6.7.2 case (5)：声明长度大于实际响应时用填充补齐，避免短包/STALL
        if (requested > total) {
            data_in_pad_remaining_ = requested - static_cast<std::uint32_t>(total);
        }
        else {
            state_ = BotState::Status;
        }
    }
}

void MscBulkOnlyHandler::finish_direct_out_locked(std::size_t actual, std::uint32_t status) {
    if (state_ != BotState::DataOut) {
        return;
    }
    // packed CBW 字段不能按引用传递（未对齐引用是 UB），先拷贝
    const auto declared = current_cbw_.dCBWDataTransferLength;
    if (status != 0) {
        command_failed_ = true;
        set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::WriteError));
        failure_residue_ =
                declared - std::min<std::uint32_t>(declared, static_cast<std::uint32_t>(write_accumulated_));
        write_mmap_base_ = nullptr;
        write_accumulated_ = 0;
        state_ = BotState::Status;
        report_endpoint_stall(out_ep_);
        return;
    }
    if (backend_ == nullptr) {
        command_failed_ = true;
        failure_residue_ = declared;
        state_ = BotState::Status;
        return;
    }
    const auto expected = static_cast<std::size_t>(write_count_) * backend_->block_size();
    const auto remaining = write_accumulated_ < expected ? expected - write_accumulated_ : 0;
    write_accumulated_ += std::min(actual, remaining);
    if (actual == 0 && remaining > 0) {
        command_failed_ = true;
        set_sense(to_byte(ScsiSenseKey::MediumError), to_byte(ScsiAsc::WriteError));
        failure_residue_ =
                declared - std::min<std::uint32_t>(declared, static_cast<std::uint32_t>(write_accumulated_));
        write_mmap_base_ = nullptr;
        write_accumulated_ = 0;
        state_ = BotState::Status;
        report_endpoint_stall(out_ep_);
        return;
    }
    if (write_accumulated_ >= expected) {
        write_mmap_base_ = nullptr;
        write_accumulated_ = 0;
        data_residue_ = 0;
        state_ = BotState::Status;
        // §6.7.3 case (11)：主机声明长度大于设备处理的字节数时 STALL Bulk-Out
        if (current_cbw_.dCBWDataTransferLength > expected) {
            report_endpoint_stall(out_ep_);
        }
    }
}

ControlResult MscBulkOnlyHandler::on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                             std::span<std::uint8_t> in_buffer) {
    (void) out_data;
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class) ||
        setup.calc_recipient() != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
        return ControlResult::stall();
    }

    constexpr std::uint8_t get_max_lun = 0xFE;
    constexpr std::uint8_t bulk_only_reset = 0xFF;

    switch (setup.request) {
        case get_max_lun: {
            // BOT 1.0 §3.2：单 LUN 设备返回 0（STALL 也允许，但 Windows
            // 的后续恢复流程会踩到 EP0 请求，返回 0 更稳）
            if (in_buffer.empty()) {
                return ControlResult::data_in(0);
            }
            in_buffer[0] = 0;
            return ControlResult::data_in(1);
        }

        case bulk_only_reset: {
            // BOT 1.0 §3.1：保留 bulk 端点的 toggle/STALL，只让协议状态机
            // 回到 Idle
            std::lock_guard lock(mutex_);
            reset_bot_state();
            return ControlResult::handled();
        }

        default:
            return ControlResult::stall();
    }
}

} // namespace usbipdcpp::device
