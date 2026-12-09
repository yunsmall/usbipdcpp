#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/utils/ObjectPool.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp {

class TransferSource;
class TransferDataSink;

/**
 * @brief 传输操作器抽象基类（传输无关）
 *
 * 封装 transfer_handle 的创建、读写、释放，供 AbstDeviceHandler 委托。
 * 不同场景各自实现：GenericTransferOperator（默认）、libusb、零拷贝存储等。
 * 数据出口统一为 TransferDataSink，不直接接触任何传输的 socket。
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
     * @param request 本次 URB 请求
     * @return 传输句柄；失败返回 nullptr
     */
    virtual void *alloc_transfer_handle(const TransferRequest &request) = 0;
    virtual void free_transfer_handle(void *handle) = 0;

    virtual std::size_t get_actual_length(void *handle) = 0;

    virtual bool transfer_is_in(void *handle) = 0;

    virtual IsoPacketDescriptor get_iso_descriptor(void *handle, int index) = 0;
    virtual void set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) = 0;

    /**
     * @brief 把数据填入 handle（IN 应答数据准备，如虚拟设备的挂起-应答）
     *
     * 由 InChannel 等组件的应答路径调用：缓冲里的数据经此方法写入
     * 私有 transfer（按 max_length 截断，实际填入量由 transfer 容量决定，
     * 一般等于 min(data.size(), max_length)），并更新 actual_length。
     * 调用者保证 handle 是本 operator 的 alloc_transfer_handle 创建的。
     *
     * 默认空实现返回 0：仅 libusb 等不参与挂起-应答的 op 使用（它们的数据
     * 路径不经过 InChannel）；需要真实填充的 op（如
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
     * InChannel 的消息缓冲用内联小向量（SmallVector）保存，不保证是 data_type；
     * 走这个重载可以直接按指针拷贝，避免为每条消息构造临时 vector。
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
     * @brief 把 IN 数据写入传输无关的数据出口
     *
     * 由传输适配器在发送完成消息时调用。实现按自己的缓冲布局追加数据段；
     * 等时传输还要按包追加描述符（数据在前、描述符在后的线序由 sink 保证）。
     * @param handle alloc_transfer_handle 创建的句柄
     * @param sink 数据出口（USB/IP socket、usbredir 包等）
     * @param length 要发送的字节数；OUT 方向由调用方传 0
     */
    virtual void write_transfer_data(void *handle, TransferDataSink &sink, std::size_t length,
                                     std::error_code &ec) = 0;

    /**
     * @brief 从字节源读取本次传输的数据（OUT 方向 payload + 等时描述符）
     *
     * 由 AbstDeviceHandler::receive_urb 在创建 handle 后调用。实现可以在
     * source 上按自己的节奏读取：默认实现整块读入私有缓冲；需要把大传输
     * 拆成多个小传提交给设备的后端（嵌入式）可以分块拉取、逐块提交，
     * 由完成回调累计 actual_length。
     *
     * 读取顺序由协议固定：payload（IN 方向为 0 字节）在前，等时描述符在后；
     * 描述符必须通过 source.read_iso_descriptors() 读取。实现返回前应把
     * 需要的字节读完，剩余字节由传输适配器收尾丢弃。
     *
     * @param handle alloc_transfer_handle 创建的句柄
     * @param source 本次 URB 的字节源
     * @param ec 错误码
     */
    virtual void recv_transfer_data(void *handle, TransferSource &source, std::error_code &ec) = 0;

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
 *          如 GenericTransfer、StorageIoTransfer）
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

    static GenericTransfer *from_handle(void *ptr) {
        return static_cast<GenericTransfer *>(ptr);
    }
};

static_assert(FromHandleTransfer<GenericTransfer, GenericTransfer>);

/**
 * @brief 基于 GenericTransfer 的默认传输操作器
 *
 * 创建 GenericTransfer，数据存储在 vector 中，完成时经 TransferDataSink
 * 写出数据与等时描述符。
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

    void *alloc_transfer_handle(const TransferRequest &request) override;
    void free_transfer_handle(void *handle) override;

    std::size_t get_actual_length(void *handle) override;

    bool transfer_is_in(void *handle) override;

    IsoPacketDescriptor get_iso_descriptor(void *handle, int index) override;
    void set_iso_descriptor(void *handle, int index, const IsoPacketDescriptor &desc) override;

    std::size_t set_transfer_data(void *handle, const data_type &data, std::size_t max_length) override;
    std::size_t set_transfer_data(void *handle, std::span<const std::uint8_t> data,
                                  std::size_t max_length) override;
    std::size_t get_transfer_data(void *handle, data_type &out, bool &supported) override;

    void write_transfer_data(void *handle, TransferDataSink &sink, std::size_t length,
                             std::error_code &ec) override;
    void recv_transfer_data(void *handle, TransferSource &source, std::error_code &ec) override;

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
