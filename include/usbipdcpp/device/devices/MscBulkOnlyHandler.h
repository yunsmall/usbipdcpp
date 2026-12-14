#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/devices/MscTransferOperator.h"
#include "usbipdcpp/device/storage_backends/StorageBackend.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief Mass Storage Bulk-Only Transport 设备类
 *
 * 端点语义：Bulk OUT 收 CBW 和写数据，Bulk IN 发数据与 CSW。BOT 状态机
 * Idle → DataIn/DataOut → Status → Idle；CBW 固定 31 字节、CSW 固定 13
 * 字节（BOT 1.0 §5.1/§5.2），CSW 必须原样回传 CBW 的 dCBWTag，数据阶段
 * 差额按 dCBWDataTransferLength - 实际字节数填 dCSWDataResidue（§6.2）。
 * 数据阶段长度由 CBW 的 dCBWDataTransferLength 决定，因此同一个 OUT 回调
 * 可能只收到一条命令的一部分：CBW 按字节累积到 31 字节，写数据按 CBW 声明
 * 的长度累积。
 *
 * 类请求：GetMaxLUN 返回 0（BOT 1.0 §3.2，单 LUN 设备；STALL 也允许，
 * 但 Windows 更偏好 0），Bulk-Only Reset 复位状态机并保留 bulk 端点的
 * toggle/STALL（§3.1）。端点 feature/status 交给 DeviceHandler 的 ENDPOINT_HALT
 * 状态机（USB 2.0 §9.4.5）；SET/GET_INTERFACE 拒绝不存在的 alt
 * （USB 2.0 §9.4.10）。
 *
 * 主机在 SET_CONFIGURATION 后可能预先挂一条 Bulk IN 请求。BOT 在 Idle 状态
 * 没有可发的数据，on_in() 返回 NoData；当 OUT 方向解析出需要回数据的命令时，
 * 通过 notify_in_ready() 叫醒传输层，而不是 STALL（会被主机当成端点 halt）。
 *
 * 直接 I/O：READ 走 StorageBackend::get_direct_buffer() 返回的映射内存时，
 * start_direct_in() 可以把这段内存直接交给支持 sendfile/splice 的传输层；
 * WRITE 同理。传输层不支持时回退 on_in()/on_out()，两条路径语义一致。
 */
class USBIPDCPP_DEVICE_API MscBulkOnlyHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 构造 MSC 处理器
     * @param handle_interface 本处理器负责的接口（Bulk IN/OUT 端点地址取自它）
     * @param backend `StorageBackend`
     * @param config INQUIRY/VPD 标识字符串，空字段使用默认值
     * @param read_only 只读模式，WRITE/UNMAP/WRITE SAME 回写保护错误
     */
    explicit MscBulkOnlyHandler(UsbInterface &handle_interface, std::unique_ptr<StorageBackend> backend,
                                MscConfig config = {}, bool read_only = false);

    /**
     * @brief 创建 Mass Storage Bulk-Only 接口描述符
     *
     * 接口定义：Mass Storage 类（0x08）/ SCSI transparent 子类（0x06）/
     * Bulk-Only 协议（0x50），一个 Bulk IN + 一个 Bulk OUT。
     * @param in_ep Bulk IN 端点地址
     * @param out_ep Bulk OUT 端点地址
     * @param max_packet_size 端点最大包长（High speed 为 512，Full speed 为 64）
     * @return 未绑定处理器的接口描述
     */
    static UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep,
                                       std::uint16_t max_packet_size = 512);

    /**
     * @brief 获取块存储后端
     * @return `StorageBackend` 指针，生命周期与处理器相同
     */
    [[nodiscard]] StorageBackend *get_backend() const noexcept {
        return backend_.get();
    }

    void on_connection() override;
    void on_disconnection() override;
    void on_configuration(std::uint8_t configuration) override;
    void on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) override;
    void on_endpoint_halt(const EndpointInfo &info, bool halted) override;

    [[nodiscard]] bool can_receive(std::uint8_t address, std::size_t length) const override;
    [[nodiscard]] std::uint32_t next_out_transfer_length(std::uint8_t address) const override;
    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override;

    bool start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source) override;
    bool start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) override;

    /**
     * @brief 返回 MSC 专用操作器
     *
     * BOT 的 CBW/数据/CSW 需要直接读写存储后端，通用缓冲操作器无法表达；
     * 操作器由本 handler 持有，调用方只绑 handler，不需要知道它。
     * @return MSC 传输操作器
     */
    [[nodiscard]] TransferOperator *get_transfer_operator() override;

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override;

private:
    /**
     * @brief 清空 BOT 状态机（连接建立/断开、配置切换、Bulk-Only Reset 共用）
     */
    void reset_bot_state();

    /**
     * @brief 处理累积完成的 CBW
     * @note 调用者必须持有 mutex_
     */
    void handle_cbw_locked();

    /**
     * @brief 消费 DataOut 阶段的数据
     * @param data 主机数据
     * @note 调用者必须持有 mutex_
     */
    void consume_out_locked(std::span<const std::uint8_t> data);

    /**
     * @brief 执行 UNMAP 参数表
     * @note 调用者必须持有 mutex_
     */
    void process_unmap_locked();

    /**
     * @brief 用收到的 1 个逻辑块填充 WRITE SAME 范围
     * @note 调用者必须持有 mutex_
     */
    void process_write_same_locked();

    /**
     * @brief IN 数据阶段总字节数
     * @return 总字节数
     */
    [[nodiscard]] std::size_t in_total_size() const noexcept;

    /**
     * @brief DataOut 阶段还差多少字节
     * @return 剩余字节数
     * @note 调用者必须持有 mutex_
     */
    [[nodiscard]] std::size_t out_remaining_locked() const noexcept;

    static void direct_in_complete(void *context, std::size_t actual, std::uint32_t status) noexcept;
    static void direct_out_complete(void *context, std::size_t actual, std::uint32_t status) noexcept;
    void finish_direct_in_locked(std::size_t actual, std::uint32_t status);
    void finish_direct_out_locked(std::size_t actual, std::uint32_t status);

    /**
     * @brief 记录失败命令的 sense，REQUEST SENSE 原样返回
     * @param key sense key
     * @param asc additional sense code
     * @param ascq additional sense code qualifier
     */
    void set_sense(std::uint8_t key, std::uint8_t asc, std::uint8_t ascq = 0) noexcept {
        sense_key_ = key;
        sense_asc_ = asc;
        sense_ascq_ = ascq;
    }

    /**
     * @brief 按 BOT 1.0 §6.7 处理“数据阶段尚未开始就失败”的命令
     *
     * 主机已按 CBW 声明了数据阶段，设备不能直接把 CSW 塞进数据阶段：
     * - Data-Out：§6.7.3 case (9) 允许收下并丢弃 dCBWDataTransferLength
     *   字节，再回 Command Failed（residue = 未处理的声明长度）；
     * - Data-In：§6.7.2 case (4)/(5) 允许发送填充数据补齐到
     *   dCBWDataTransferLength，避免短包 + STALL Bulk-In。
     * @param key sense key
     * @param asc additional sense code
     * @param ascq additional sense code qualifier
     * @note 调用者必须持有 mutex_
     */
    void fail_command_locked(std::uint8_t key, std::uint8_t asc, std::uint8_t ascq = 0);

    /**
     * @brief 暂存缓冲放不下本笔数据时的统一失败处理
     *
     * 零堆构建的命令声明长度超过 USBIPDCPP_TRANSFER_PAYLOAD_BYTES 时，
     * CBW 解析阶段已经拦下；这里兜住运行期竞态/配置不一致，按 BOT 1.0
     * §5.3.2 提前 STALL Bulk-Out 并回 Command Failed。
     * @note 调用者必须持有 mutex_
     */
    void fail_staging_locked();

    std::unique_ptr<StorageBackend> backend_;
    /// MSC 端点的专用操作器。构造时只记录 this，不访问其他成员，因此可以早于
    /// 其余成员初始化
    MscTransferOperator transfer_operator_;
    bool read_only_ = false;
    MscConfig config_;
    std::uint8_t in_ep_ = 0;
    std::uint8_t out_ep_ = 0;

    mutable std::mutex mutex_;

    BotState state_ = BotState::Idle;
    /// 最近收到的 CBW，CSW 需原样回传 dCBWTag
    CBW current_cbw_{};

    /// CBW 可能被拆到多次 OUT 回调，按字节累积
    std::array<std::uint8_t, sizeof(CBW)> cbw_bytes_{};
    std::size_t cbw_received_ = 0;

    /// IN 数据暂存（非 mmap READ、INQUIRY 等）或 CSW 前的数据。
    /// 容量上限是单笔传输预算；零堆构建固定，普通构建按需增长
    ByteAccumulator<config::transfer_payload_bytes> staging_data_;
    std::size_t staging_offset_ = 0;

    /// dCBWDataTransferLength 与实际传输字节数的差额
    std::uint32_t data_residue_ = 0;
    bool command_failed_ = false;
    /// 失败命令的 CSW residue：早期失败 = 声明长度；数据阶段中途失败 =
    /// 声明长度 - 已处理字节数（BOT 1.0 §5.2）
    std::uint32_t failure_residue_ = 0;

    /// BOT 1.0 §6.6.1：无效 CBW 后 STALL Bulk-In 和 Bulk-Out，保持到主机
    /// 执行 Reset Recovery
    bool invalid_cbw_ = false;

    /// Data-In 阶段末尾的零填充字节数（§6.7.2 case 4/5 的填充选项）
    std::uint32_t data_in_pad_remaining_ = 0;

    /// 最近一次失败命令的 sense
    std::uint8_t sense_key_ = 0;
    std::uint8_t sense_asc_ = 0;
    std::uint8_t sense_ascq_ = 0;

    std::uint64_t write_lba_ = 0;
    std::uint16_t write_count_ = 0;
    std::uint32_t unmap_data_length_ = 0;
    bool data_out_unmap_ = false;

    std::uint64_t write_same_lba_ = 0;
    std::uint64_t write_same_count_ = 0;
    bool data_out_write_same_ = false;

    std::uint64_t read_lba_ = 0;
    void *read_mmap_base_ = nullptr;
    std::size_t read_total_size_ = 0;

    void *write_mmap_base_ = nullptr;
    std::size_t write_accumulated_ = 0;

    /// CSW 缓冲（on_in 返回的 13 字节在回调返回前保持有效）
    CSW csw_{};
};

} // namespace usbipdcpp::device
