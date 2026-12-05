#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include <asio.hpp>
#include <libusb-1.0/libusb.h>

#include "usbipdcpp/DeviceHandler/DeviceHandler.h"
#include "usbipdcpp/LibusbHandler/LibusbDeviceHandlerConfig.h"
#include "usbipdcpp/LibusbHandler/tools.h"
#include "usbipdcpp/SetupPacket.h"
#include "usbipdcpp/constant.h"
#include "usbipdcpp/protocol.h"
#include "usbipdcpp/utils/ObjectPool.h"

namespace usbipdcpp {

struct BoundedChunkState;
struct PipelinedChunkState;

class USBIPDCPP_API LibusbDeviceHandler : public AbstDeviceHandler {
    friend class LibusbServer;

public:
    /**
     * @brief 普通模式构造函数（延迟绑定）
     *
     * 设备在客户端连接时（on_new_connection）才打开。
     *
     * @param handle_device The UsbDevice this handler is attached to.
     * @param native_device The libusb device (not yet opened). The handler takes ownership of this reference.
     * @param config 行为配置（按值拷贝）
     */
    explicit LibusbDeviceHandler(UsbDevice &handle_device, libusb_device *native_device,
                                 const LibusbDeviceHandlerConfig &config = {});

    /**
     * @brief Android 模式构造函数
     *
     * 使用系统设备文件描述符。每次客户端连接时会调用 libusb_wrap_sys_device 包装 fd。
     * 断连时会关闭 handle，下次连接时重新 wrap，支持重连。
     *
     * @param handle_device The UsbDevice this handler is attached to.
     * @param fd A valid file descriptor opened on the device node.
     *           The fd must remain valid until the handler is destroyed.
     * @param config 行为配置（按值拷贝）
     */
    explicit LibusbDeviceHandler(UsbDevice &handle_device, intptr_t fd,
                                 const LibusbDeviceHandlerConfig &config = {});

    ~LibusbDeviceHandler() override;
    void on_new_connection(TransferResponder &responder, error_code &ec) override;
    void on_disconnection(error_code &ec) override;
    void handle_unlink_seqnum(std::uint32_t unlink_seqnum, std::uint32_t cmd_seqnum) override;

    bool is_device_removed() const override {
        return device_removed;
    }

    void on_device_removed() override {
        device_removed = true;
    }

public:
    void receive_urb(UsbIpCommand::UsbIpCmdSubmit cmd, TransferSource &source, UsbEndpoint ep,
                     std::optional<UsbInterface> interface, usbipdcpp::error_code &ec) override;

    /**
     * @brief 分块 bulk OUT：读一块、提交一块，收发重叠
     *
     * 固定 depth 块缓冲轮转：读第 N+1 块时第 N 块已经在设备侧传输，socket
     * 接收与设备转发重叠，总分配约 depth * chunk，与 transfer_buffer_length
     * 无关。设备侧看到多个 URB，客户端仍只收到一条 RET_SUBMIT。
     *
     * 受 TCP 线序限制，本路径在 receiver 线程处理完整笔 URB 的 payload
     * （返回前等待所有在途块完成），期间不能解析下一条命令；不登记到
     * transfers_，UNLINK 只会在返回后被处理（此时 URB 已完成）。
     * @param cmd 命令（seqnum/长度/标志）
     * @param source 线上字节源
     * @param ep bulk OUT 端点
     * @param ec 错误码（socket 读失败或按策略断开时置位）
     */
    void receive_chunked_bulk_out(const UsbIpCommand::UsbIpCmdSubmit &cmd, TransferSource &source,
                                  const UsbEndpoint &ep, usbipdcpp::error_code &ec);

    /**
     * @brief 流水线 bulk OUT 分块：不在 receiver 线程等待设备完成
     *
     * 读一块立即提交一块，读/提交完整个 URB 的 payload 后立即返回；每个块
     * 独立占用槽位缓冲，未完成块的总量可随 URB 增长，但不要求整笔连续大
     * 缓冲。最后一个块的回调负责聚合结果并入队 RET_SUBMIT，因此 receiver
     * 能继续解析后续命令（包括依赖 OUT 流控的 bulk IN）。
     * @param cmd 命令（seqnum/长度/标志）
     * @param source 线上字节源
     * @param ep bulk OUT 端点
     * @param ec 错误码（socket 读失败或按策略断开时置位）
     */
    void receive_pipelined_bulk_out(const UsbIpCommand::UsbIpCmdSubmit &cmd, TransferSource &source,
                                    const UsbEndpoint &ep, usbipdcpp::error_code &ec);

    /**
     * @brief 流水线分块完成回调
     *
     * 更新聚合计数；所有已提交块完成且接收阶段结束后，由这里（或 receiver
     * 在无在途块时）统一入队响应。
     * @param trx 完成的 libusb 传输（user_data 为 ChunkSlot）
     */
    static void LIBUSB_CALL pipelined_chunk_complete(struct libusb_transfer *trx);

    /**
     * @brief 若流水线分块 URB 的所有提交块已完成，收尾并入队响应
     *
     * @param state 分块 URB 的共享状态
     */
    static void finish_pipelined_state(const std::shared_ptr<PipelinedChunkState> &state);

    /**
     * @brief 取消流水线分块 URB 的所有在途块
     *
     * 调用方必须持有 transfers_mutex_（共享或排他），保证 state 在取消期间
     * 不会被 finish_pipelined_state 从 map 移除。
     * @param state 分块 URB 的共享状态
     */
    static void cancel_pipelined_state(PipelinedChunkState &state);

    int tweak_clear_halt_cmd(const SetupPacket &setup_packet);
    int tweak_set_interface_cmd(const SetupPacket &setup_packet);
    int tweak_set_configuration_cmd(const SetupPacket &setup_packet);
    int tweak_reset_device_cmd(const SetupPacket &setup_packet);

    /**
     * @brief 处理特殊控制请求
     * @param setup_packet 控制传输的 setup 包
     * @return 0: tweak 已成功处理，不需要提交 transfer
     *        <0: 未处理，需要提交 transfer 让设备自行处理，含两种来源：
     *            -1，不需要 tweak（绝大多数情况）；
     *            libusb 错误码（全部为负），tweak 执行失败。
     *            两者共用同一出口与内核 tweak_special_requests 的 !err 归一化一致：
     *            内核把"失败"和"不需要 tweak"都算作"未 tweak"而照常提交给设备
     */
    int tweak_special_requests(const SetupPacket &setup_packet);

    static uint8_t get_libusb_transfer_flags(uint32_t in);

    /**
     * @brief 把配置的 bulk OUT 分块大小对齐到 wMaxPacketSize 的整数倍
     *
     * 不对齐会在每个分块末尾产生短包，设备固件会把分块边界误当成一次
     * 传输的结束。这里向下取整；小于一个包时按一个包分块。
     * @param chunk_size 配置的块大小
     * @param max_packet_size 端点 wMaxPacketSize（0 表示描述符拿不到，
     *        此时无法对齐，原样返回）
     * @return 对齐后的块大小（chunk_size 为 0 时返回 0，表示未启用分块）
     */
    static std::size_t align_bulk_out_chunk(std::size_t chunk_size, std::size_t max_packet_size);

    /**
     * @brief 判断一次 libusb_submit_transfer 失败是否应断开会话
     *
     * 只决定"要不要结束本会话"，不决定设备是否被移除。调用方在返回 true 的
     * 分支里还要单独检查 err == LIBUSB_ERROR_NO_DEVICE 才置 device_removed：
     * 严格策略下客户端构造的非法请求也会提交失败并断连，但设备本身完好，
     * 会话结束后必须放回可用列表，不能当作被拔出丢掉
     *
     * @param err libusb_submit_transfer 的返回值（负数）
     * @param policy 配置的断连策略
     * @return true 表示需要断开
     */
    static bool should_disconnect_on_submit_error(int err, LibusbSubmitErrorPolicy policy);

    static void masking_bogus_flags(bool is_out, struct libusb_transfer *trx);

    static int trxstat2error(enum libusb_transfer_status trxstat);
    static enum libusb_transfer_status error2trxstat(int e);

    struct libusb_callback_args {
        LibusbDeviceHandler *handler = nullptr;
        std::uint32_t seqnum; // CMD_SUBMIT 的 seqnum
        bool is_out;
        TransferHandle transfer; // 拥有 libusb_transfer* 的所有权
        bool unlinking = false; // unlink 正在取消中
        std::uint32_t unlink_cmd_seqnum = 0; // 对应的 CMD_UNLINK seqnum

        void reset() {
            handler = nullptr;
            seqnum = 0;
            is_out = false;
            transfer.reset();
            unlinking = false;
            unlink_cmd_seqnum = 0;
        }
    };

    struct CallbackArgsReset {
        static void reset(libusb_callback_args &args) {
            args.reset();
        }
    };

    static void LIBUSB_CALL transfer_callback(libusb_transfer *trx);

    // 对象池：256个，alloc 时自动调用 reset() 清理脏数据
    using CallbackArgsPool =
            ObjectPool<libusb_callback_args, 256, true, detail::DefaultLM<libusb_callback_args>, CallbackArgsReset>;
    CallbackArgsPool callback_args_pool_;

    /**
     * @brief 流式分块 bulk OUT 的一个槽位（复用的连续块缓冲）
     *
     * buffer 是真正的池化对象：容量只增不减，跨 URB 复用，每块 socket 数据
     * 直接读进来，不再每块 malloc。libusb_transfer 不放在这里，它从
     * LibusbTransferOperator 已有的 transfer_pool_ 借用，填充时让
     * trx->buffer 指向本槽位的 buffer，回调归还 transfer 时不会释放它。
     */
    struct ChunkSlot {
        std::vector<unsigned char> buffer;
        libusb_transfer *trx = nullptr; // 在途的 libusb 传输（未提交时为空）
        bool in_flight = false;
        BoundedChunkState *state = nullptr; // Bounded 模式（栈对象，仅借用）
        std::shared_ptr<PipelinedChunkState> pipelined_state; // Pipeline 模式
    };

    struct ChunkSlotReset {
        static void reset(ChunkSlot &slot) {
            // buffer 容量保留复用，只清本次传输的状态
            slot.trx = nullptr;
            slot.in_flight = false;
            slot.state = nullptr;
            slot.pipelined_state.reset();
        }
    };

    // 常见流水线深度（<= 32）全部走池子；更大的配置回退到 new，URB 结束时释放
    using ChunkSlotPool = ObjectPool<ChunkSlot, 32, true, detail::DefaultLM<ChunkSlot>, ChunkSlotReset>;
    ChunkSlotPool chunk_slot_pool_;

    // 用于等待所有传输完成
    std::mutex transfer_complete_mutex_;
    std::condition_variable transfer_complete_cv_;

    /**
     * @brief 递减 pending_count_ 并通知等待者。
     *
     * 所有递减点统一走本函数（transfer_callback 收尾、receive_urb 的 submit
     * 失败路径）。递减与通知必须放在 transfer_complete_mutex_ 锁内（标准
     * CV 模式），等待者（on_disconnection）在同一把锁内等待，两个并发
     * 正确性问题靠这把锁解决：
     * 1) 丢失唤醒：等待者的流程是「持锁检查谓词（pending_count_==0）→ 不满
     *    足则释放锁并睡眠」。若本函数在锁外递减+通知，递减可能落在等待者
     *    「检查谓词与释放锁入睡」之间：此时通知先于睡眠发生，等待者入睡后
     *    再也收不到通知，永久阻塞。锁内递减使 fetch_sub 必须等 on_disconnection
     *    释放锁（即已入睡）才能执行，随后的通知必然被已睡眠的等待者收到
     * 2) use-after-free：等待者的谓词满足（计数归零）后立即返回，receiver
     *    随后可能马上清理设备并析构本 handler（设备拔出路径无其他引用）。
     *    若递减与通知之间还访问本对象的成员（如 cv），即为悬垂访问。锁内
     *    完成 fetch_sub + notify 保证「计数归零」与「不再触碰 handler」同步
     *    发生：等待者拿到锁看到谓词满足时，本函数必然已全部执行完
     */
    void decrement_pending_and_notify() {
        std::lock_guard lock(transfer_complete_mutex_);
        pending_count_.fetch_sub(1, std::memory_order_release);
        transfer_complete_cv_.notify_one();
    }

    // 这个标记一旦为true那么就应该立即停止通信，所有用来标记通信状态的变量都无效
    std::atomic_bool client_disconnection = false;

    /**
     * @brief 设备是否已被物理移除（is_device_removed() 的存储）
     *
     * 单向终态，一旦 true 不允许改回 false。只由三类证据置位：
     * 1. 异步传输完成的 LIBUSB_TRANSFER_NO_DEVICE；
     * 2. libusb_submit_transfer 返回 LIBUSB_ERROR_NO_DEVICE；
     * 3. 热插拔/管理路径显式调用 on_device_removed()。
     *
     * 与 ErrorType::NO_DEVICE 的区别：后者只表示本会话必须中止，普通提交
     * 失败也会用到；本标记才代表"设备没了"，Server::release_device() 只在
     * 它为 true 时丢弃设备、不再移回可用列表
     */
    std::atomic_bool device_removed = false;

    // 正在进行的传输：seqnum → callback_args*
    std::shared_mutex transfers_mutex_;
    std::unordered_map<std::uint32_t, libusb_callback_args *> transfers_;

    /**
     * @brief 流水线 bulk OUT 分块的聚合状态：seqnum → PipelinedChunkState
     *
     * 流水线模式的 URB 在 receiver 返回后仍在途，必须登记在这里让
     * UNLINK/断连能取消全部块。与 transfers_ 共用 transfers_mutex_。
     */
    std::unordered_map<std::uint32_t, std::shared_ptr<PipelinedChunkState>> pipelined_transfers_;
    std::atomic<std::size_t> pending_count_{0};

    // 创建时拷贝的 handler 行为配置（运行期不变）
    LibusbDeviceHandlerConfig device_handler_config;

    // 设备句柄
    // - 普通模式：在 on_new_connection 时赋值
    // - Android 模式：在 on_new_connection 时通过 libusb_wrap_sys_device 创建
    libusb_device_handle *native_handle = nullptr;

    // 设备引用（仅普通模式使用）
    // 通过判断 native_device_ != nullptr 来区分普通模式和 Android 模式
    libusb_device *native_device_ = nullptr;

    // Android 模式：系统设备文件描述符
    intptr_t wrapped_fd_ = -1;

    bool interfaces_claimed_ = false; // 接口是否已声明

    /**
     * @brief Open device and claim interfaces (普通模式).
     * Called on client connection.
     * @return true on success, false on failure.
     */
    bool open_and_claim_device();

    /**
     * @brief Wrap fd and claim interfaces (Android 模式).
     * Called on client connection.
     * @return true on success, false on failure.
     */
    bool wrap_fd_and_claim_interfaces();

    /**
     * @brief Release interfaces and close device.
     * Called on client disconnection.
     */
    void release_and_close_device();

    // 不可以有timeout，因为timeout代表设备数据没准备好而不是错误，
    // 发生timeout了那么依然会提交一个rep_submit，但设备此时没响应因此不能有提交
    static constexpr int timeout_milliseconds = 0;
};

} // namespace usbipdcpp
