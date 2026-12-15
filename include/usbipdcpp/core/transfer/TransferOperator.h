#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/utils/ObjectPool.h"
#include "usbipdcpp/core/transfer/DirectTransferIo.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp {

/**
 * @brief 传输操作器抽象基类（传输无关）
 *
 * 负责 transfer 的分配、payload 缓冲暴露、设备侧读写以及可选的底层句柄
 * 直通 I/O。不同场景各自实现：GenericTransferOperator（默认）、libusb、
 * 零拷贝存储等。传输层只通过这里的接口决定数据怎么进/出 transfer。
 */
class USBIPDCPP_CORE_API TransferOperator {
public:
    virtual ~TransferOperator() = default;

    /**
     * @brief 创建传输句柄
     *
     * 实现必须记录该传输的方向（request.is_in()），记录方式不限（transfer
     * 结构体字段、map 等均可），transfer_is_in 查询依赖它：完成序列化时按
     * 方向决定是否回发数据（OUT 恒为 0）。
     *
     * storage 是传输层建议的 payload 存放位置（例如 raw-gadget 的 ioctl
     * 缓冲）。它只是建议：使用固定 DMA 结构/外部缓冲的实现可以忽略，
     * 传输层随后通过 transfer_buffer() 的返回值决定是零拷贝还是回退拷贝。
     * @param request 本次 URB 请求
     * @param storage 可选的调用方 payload 存储
     * @return 传输句柄；失败返回 nullptr
     */
    virtual void *alloc_transfer_handle(const TransferRequest &request,
                                        std::span<std::byte> storage = {}) = 0;
    virtual void free_transfer_handle(void *handle) = 0;

    /**
     * @brief 返回 handle 实际使用的 payload 连续缓冲
     *
     * 传输层/DCD 后端用它做零拷贝收发（socket 直读、DCD ep_xfer 等）。返回空表示
     * 实现没有可暴露的连续缓冲（例如 DMA 描述符结构），传输层无法搬运。
     */
    [[nodiscard]] virtual std::span<std::byte> transfer_buffer(void *handle) {
        (void) handle;
        return {};
    }

    /**
     * @brief payload 在 transfer_buffer() 中的起始偏移
     *
     * 例如 libusb 控制传输的 buffer 前 8 字节是 setup 包。length 是本次要
     * 读/写的 payload 字节数：OUT 填充时等于请求长度，IN 发送时等于实际
     * 长度。默认 0。
     */
    [[nodiscard]] virtual std::size_t payload_offset(void *handle, std::size_t length) const {
        (void) handle;
        (void) length;
        return 0;
    }

    /**
     * @brief 传输层填完 OUT 数据后设置实际长度
     *
     * 默认实现忽略。GenericTransferOperator 会据此把内部 payload 缓冲收缩到
     * 实际收到的字节数，让 handler 直接读 data.size() 时看到真实长度。
     * @param handle 传输句柄
     * @param length 实际收到的字节数
     */
    virtual void set_actual_length(void *handle, std::size_t length) {
        (void) handle;
        (void) length;
    }

    /**
     * @brief 传输层把 OUT payload 写入 transfer_buffer 后通知实现
     *
     * 存储后端用它把数据交给 MSC 状态机（直通路径在 receive_direct 内部
     * 已处理）。默认实现忽略。
     */
    virtual void payload_received(void *handle, std::size_t length) {
        (void) handle;
        (void) length;
    }

    /**
     * @brief 返回当前传输的实际长度
     * @param handle 传输句柄
     * @return 实际字节数（IN 为设备写入量，OUT 为已接收量）
     */
    virtual std::size_t get_actual_length(void *handle) = 0;

    /**
     * @brief 查询传输方向
     * @param handle 传输句柄
     * @return true 表示 IN（设备 → 主机），false 表示 OUT
     */
    virtual bool transfer_is_in(void *handle) = 0;

    /**
     * @brief 读取一个等时包描述符
     * @param handle 传输句柄
     * @param index 包下标，范围 [0, number_of_packets)
     * @return 对应包的描述符
     */
    virtual IsoPacketDescriptor get_iso_descriptor(void *handle, int index) = 0;

    /**
     * @brief 写入一个等时包描述符
     *
     * 实现可以校验描述符（长度/偏移/累计是否超出缓冲）；返回 false 表示
     * 描述符非法，传输层应拒绝整个请求。
     */
    virtual bool set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) {
        (void) handle;
        (void) index;
        (void) desc;
        return true;
    }

    /**
     * @brief 把数据填入 handle（IN 应答数据准备，如虚拟设备的挂起-应答）
     *
     * 由需要把已就绪数据填入挂起 transfer 的传输层调用：数据经此方法写入
     * 私有 transfer（按 max_length 截断，实际填入量由 transfer 容量决定，
     * 一般等于 min(data.size(), max_length)），并更新 actual_length。
     * 调用者保证 handle 是本 operator 的 alloc_transfer_handle 创建的。
     *
     * 默认空实现返回 0：仅 libusb 等不参与挂起-应答的 op 使用（它们的数据
     * 路径不经过虚拟设备桥）；需要真实填充的 op（如
     * GenericTransferOperator）必须 override
     *
     * @return 实际填入字节数（默认实现 0）
     */
    virtual std::size_t set_transfer_data(void *handle, const data_type &data, std::size_t max_length) {
        (void) handle;
        (void) data;
        (void) max_length;
        return 0;
    }

    /**
     * @brief 同 set_transfer_data，但数据以 span 传入
     *
     * 设备类或传输层用内联小向量（SmallVector）保存待发数据时，不保证是
     * data_type；走这个重载可以直接按指针拷贝，避免为每条消息构造临时 vector。
     * 默认实现退回 data_type 版本；需要零分配的 op 应 override。
     */
    virtual std::size_t set_transfer_data(void *handle, std::span<const std::uint8_t> data,
                                          std::size_t max_length) {
        return set_transfer_data(handle, data_type(data.begin(), data.end()), max_length);
    }

    /**
     * @brief 从 handle 读出已接收的数据，追加到 out 末尾（OUT 数据消费）
     *
     * 由 OutTransferChannel 等组件的消费路径调用：挂起的 OUT 请求在业务侧
     * 取走时经此方法读出数据（追加写入，长度以实际接收为准）。
     * 调用者保证 handle 是本 operator 的 alloc_transfer_handle 创建的。
     *
     * 默认实现置 supported=false（不参与挂起-消费，仅 libusb 等 op 使用）；
     * 需要真实读取的 op（如 GenericTransferOperator）置 supported=true 并追加
     *
     * @param out 输出缓冲，数据追加到末尾
     * @param supported 出参：本 op 是否支持读取
     * @return 追加的字节数
     */
    virtual std::size_t get_transfer_data(void *handle, data_type &out, bool &supported) {
        (void) handle;
        (void) out;
        supported = false;
        return 0;
    }

    /**
     * @brief 用底层句柄直接接收 payload（可选，如 socket 的 splice）
     *
     * 传输层自己有底层句柄时先尝试：返回 true 表示已在句柄上完成接收
     * （成功或已置 ec），false 表示不支持，调用方退回把数据读进
     * transfer_buffer()。length 为本次 OUT payload 长度。
     */
    virtual bool receive_direct(void *handle, DirectTransferIo io, std::size_t length,
                                std::error_code &ec) {
        (void) handle;
        (void) io;
        (void) length;
        (void) ec;
        return false;
    }

    /**
     * @brief 用底层句柄直接发送 payload（可选，如 sendfile/TransmitFile）
     *
     * @return true 表示已发送（成功或已置 ec）；false 表示不支持，调用方
     *         从 transfer_buffer() 普通写出
     */
    virtual bool send_direct(void *handle, DirectTransferIo io, std::size_t length,
                             std::error_code &ec) {
        (void) handle;
        (void) io;
        (void) length;
        (void) ec;
        return false;
    }

    /**
     * @brief 这个传输句柄能否直接使用设备类给出的内存
     *
     * 同一操作器可能分配多种句柄（普通缓冲、外部 storage、池化槽位），
     * 每种句柄的访问能力不同，所以必须按 handle 询问，不能按操作器实例
     * 询问。传输层在分配句柄之后、调用 start_direct_in 之前调用。
     *
     * 调用线程是传输层或 `DcdBackend` 的服务线程；如果同一操作器的句柄可能被多个线程
     * 同时访问，实现必须自己加锁。
     * @param handle 传输句柄
     * @return 支持返回 true；默认 false
     */
    [[nodiscard]] virtual bool supports_direct_memory(void *handle) const {
        (void) handle;
        return false;
    }

    /**
     * @brief 绑定直接 IN 数据源（可选能力，供设备传输层使用）
     *
     * 设备类通过传输层返回一段可直接发送的连续内存（通常是存储后端的
     * mmap）时调用。绑定后该 transfer 的负载就是 memory 的前 length 字节，
     * 发送路径优先走 send_direct()。
     * @param handle 传输句柄
     * @param memory 待发送的内存
     * @param file_offset 绝对文件偏移，供 sendfile/splice 使用
     * @param length 本次发送的字节数
     * @return true 表示绑定成功；false 表示不支持，调用方回退普通 payload 路径
     */
    virtual bool bind_direct_in(void *handle, std::span<const std::uint8_t> memory, std::uint64_t file_offset,
                                std::size_t length) {
        (void) handle;
        (void) memory;
        (void) file_offset;
        (void) length;
        return false;
    }

    /**
     * @brief 安装直连 IN 数据源的完成回调（可选能力）
     *
     * 桥在 bind_direct_in 成功后调用。实现必须在 transfer 不再引用 source
     * memory 时（发送完成或 transfer 被释放）调用 complete(context, length, 0)
     * 恰好一次。默认实现立即回调（同步传输层）；会异步发送的实现（如
     * MscTransferOperator 由 sender 线程 send_direct）应覆盖并延迟到 transfer 释放。
     * @param handle 传输句柄
     * @param length 本次绑定的字节数
     * @param complete 完成回调；可能为空
     * @param context 回调上下文
     */
    virtual void set_direct_in_complete(void *handle, std::size_t length,
                                        void (*complete)(void *, std::size_t, std::uint32_t) noexcept,
                                        void *context) {
        (void) handle;
        if (complete != nullptr) {
            complete(context, length, 0);
        }
    }

    /**
     * @brief 查询 OUT payload 是否已经由 receive_direct() 直接落位
     *
     * 直接接收不会把数据写进 transfer_buffer()，设备传输层据此跳过
     * on_out 回调（此时设备类已在 receive_direct 里消费完数据）。
     * @param handle 传输句柄
     * @return true 表示数据已直接落位
     */
    [[nodiscard]] virtual bool direct_out_received(void *handle) const {
        (void) handle;
        return false;
    }

    /**
     * @brief 返回指定端点的 leaf TransferOperator
     *
     * 用于端点路由：路由层 op（如 VirtualDeviceTransferOperator）通过此方法
     * 按 ep 返回最终的 leaf op，然后 caller 直接在 leaf op 上 alloc / I/O，
     * 不再需要 map 查找。非路由层的 op 直接返回 this。
     */
    virtual TransferOperator *get_operator_for_ep(std::uint8_t ep) {
        (void) ep;
        return this;
    }
};

/**
 * @brief 传输对象类型约束：能把 handle 指针取回为 TransferType*
 *
 * @tparam TransferType 传输对象类型（TransferHandle 持有的具体类型，
 *          如 GenericTransfer 或具体操作器自己的传输对象）
 * @tparam FromHandleProvider 提供静态 from_handle(void *) 返回 TransferType*
 *          的类型。通常与 TransferType 相同（类型自身提供 from_handle），
 *          但也可分离：如第三方 C 类型（libusb_transfer）不能添加成员函数，
 *          from_handle 由包装类型提供。项目约定：所有自定义 transfer 类型
 *          定义后 static_assert 此约束，防止依赖 handle 具体类型的代码
 *          强转取回时 UB
 */
template <typename TransferType, typename FromHandleProvider>
concept FromHandleTransfer = requires(void *ptr) {
    { FromHandleProvider::from_handle(ptr) } -> std::same_as<TransferType *>;
};

/**
 * @brief 通用传输结构，虚拟设备使用
 */
struct GenericTransfer {
    std::vector<std::uint8_t> data;
    std::vector<IsoPacketDescriptor> iso_descriptors;
    std::size_t actual_length = 0;
    std::size_t data_offset = 0;
    /// 传输方向（alloc 时确定）：true=IN，数据需要回发
    bool is_in = true;
    /// 传输层通过 alloc_transfer_handle(storage) 提供的存储；为空表示用 data
    std::uint8_t *external_data = nullptr;
    std::size_t external_capacity = 0;
    /// 已经写进 external_data 的字节数（0 = 数据仍在 data 里）
    std::size_t external_length = 0;

    /**
     * @brief 是否绑定了传输层提供的 payload 存储
     * @return 外部存储已绑定且已写入数据时返回 true
     */
    [[nodiscard]] bool has_external_payload() const noexcept {
        return external_data != nullptr && external_length > 0;
    }

    /**
     * @brief 返回当前 payload 的只读视图
     *
     * 外部存储优先，否则用内部 vector；内部 vector 以 data.size() 为准，
     * 与 handler 直接读 data 的历史语义一致。
     * @return payload 视图；没有数据时为空
     */
    [[nodiscard]] std::span<const std::uint8_t> payload_span() const noexcept {
        if (has_external_payload()) {
            return {external_data, external_length};
        }
        if (data.empty()) {
            return {};
        }
        // 不用 std::min：libusb.h 会引入 Windows 的 min 宏，头文件里会被展开
        const auto offset = data_offset < data.size() ? data_offset : data.size();
        // 与 handler 直接读 data 的历史语义一致：内部缓冲以 vector 长度为准
        return {data.data() + offset, data.size() - offset};
    }

    static GenericTransfer *from_handle(void *ptr) {
        return static_cast<GenericTransfer *>(ptr);
    }
};

static_assert(FromHandleTransfer<GenericTransfer, GenericTransfer>);

/**
 * @brief 基于 GenericTransfer 的默认传输操作器
 *
 * 创建 GenericTransfer，数据存储在 vector 中（或绑定的外部存储里），
 * 传输层通过 transfer_buffer() 直接读写 payload。
 */
class USBIPDCPP_CORE_API GenericTransferOperator : public TransferOperator {
public:
    /**
     * @brief 构造操作器
     *
     * 配置了传输预算（USBIPDCPP_TRANSFER_PAYLOAD_BYTES / USBIPDCPP_TRANSFER_ISO_PACKETS）
     * 时在这里把每个池槽的缓冲一次性预留好，运行期 resize/assign 不再分配。
     */
    GenericTransferOperator();

    void *alloc_transfer_handle(const TransferRequest &request,
                                std::span<std::byte> storage = {}) override;
    void free_transfer_handle(void *handle) override;

    [[nodiscard]] std::span<std::byte> transfer_buffer(void *handle) override;
    void set_actual_length(void *handle, std::size_t length) override;

    std::size_t get_actual_length(void *handle) override;

    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    bool set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

    std::size_t set_transfer_data(void *handle, const data_type &data, std::size_t max_length) override;
    std::size_t set_transfer_data(void *handle, std::span<const std::uint8_t> data,
                                  std::size_t max_length) override;
    std::size_t get_transfer_data(void *handle, data_type &out, bool &supported) override;

private:
    /// 对象池槽位数；池满时 alloc 回退到 new。MCU 构建可通过 CMake 选项
    /// USBIPDCPP_TRANSFER_POOL_SIZE 调整（必须所有 TU 一致）
#ifndef USBIPDCPP_TRANSFER_POOL_SIZE
#define USBIPDCPP_TRANSFER_POOL_SIZE 8
#endif
    static constexpr std::size_t transfer_pool_size = USBIPDCPP_TRANSFER_POOL_SIZE;
    /// alloc 和 free 可能来自不同线程（提交线程/完成消费者线程）
    StaticObjectPool<GenericTransfer, transfer_pool_size, true> pool_;
};

} // namespace usbipdcpp
