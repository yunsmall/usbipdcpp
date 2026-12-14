#pragma once

// 设备类的端点接口。
//
// 设备类只实现端点语义：IN 请求、OUT 数据、等时帧、控制请求。所有回调都在
// 传输层的服务上下文里执行，必须快速返回；异步数据通过 notify_in_ready()/
// notify_out_ready() 推进。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <system_error>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/EndpointTypes.h"
#include "usbipdcpp/device/MsOsDescriptor.h"
#include "usbipdcpp/utils/StringPool.h"

namespace usbipdcpp {
class TransferOperator;
}

namespace usbipdcpp::device {

class DeviceHandler;

/**
 * @brief 一个已启用端点的描述信息
 */
struct EndpointInfo {
    /// 端点描述符（地址、属性、包长、间隔等）
    UsbEndpoint endpoint;
    /// 所属接口号
    std::uint8_t interface_number = 0;
    /// 当前 alternate setting
    std::uint8_t alternate_setting = 0;
};

/**
 * @brief 设备类接口：按端点实现回调
 *
 * 回调运行在传输层的服务上下文里。实现不得 sleep、等待条件变量或做长块
 * I/O；需要异步处理时丢给 worker，再用 notify_in_ready()/
 * notify_out_ready() 通知 DeviceHandler。
 *
 * 线程约定：
 * - on_in()/on_out()/on_iso_in()/on_iso_out()/on_control()/
 *   on_connection()/on_disconnection()/on_configuration()/on_alt_setting()/
 *   on_endpoint_halt() 由传输层或 `DcdBackend` 的服务线程调用；不同端点可能由不同线程
 *   服务（raw-gadget 每端点一个 worker），跨端点共享状态必须自行加锁；
 * - notify_in_ready()/notify_out_ready()/notify_control_ready() 可在任意
 *   线程调用，传输层实现保证线程安全；on_disconnection() 返回后不得再通知；
 * - report_endpoint_stall() 只能从该端点的传输回调线程调用；
 * - send_frame()/take_frame() 等业务 API 的线程安全性由具体设备类文档
 *   单独说明（ECM/RNDIS 等在类注释里列出）。
 */
class USBIPDCPP_DEVICE_API VirtualInterfaceHandler {
public:
    /**
     * @brief 从接口对象构造
     * @param handle_interface 设备接口定义；生命周期覆盖 handler
     */
    explicit VirtualInterfaceHandler(UsbInterface &handle_interface) : handle_interface(&handle_interface) {
    }

    virtual ~VirtualInterfaceHandler() = default;

    /**
     * @brief 设置所属的设备级处理器
     * @param handler 设备级处理器指针
     */
    void set_device_handler(DeviceHandler *handler) noexcept {
        device_handler = handler;
    }

    /**
     * @brief 所属接口
     * @return 设备接口定义
     */
    [[nodiscard]] UsbInterface &get_interface() const noexcept {
        return *handle_interface;
    }

    /**
     * @brief 设置本处理器对应的接口号
     *
     * 由 DeviceHandler 在构造时调用，供类特定描述符（如 CDC Union）使用。
     * @param number bInterfaceNumber
     */
    void set_interface_number(std::uint8_t number) noexcept {
        interface_number_ = number;
    }

    /**
     * @brief 本处理器对应的接口号
     * @return bInterfaceNumber
     */
    [[nodiscard]] std::uint8_t interface_number() const noexcept {
        return interface_number_;
    }

    /**
     * @brief 新会话建立
     *
     * 由 URB 桥或 DCD 后端在会话开始时调用。设备类可以在这里启动自己的
     * worker/定时器，或重置会话级状态。
     */
    virtual void on_connection() {
    }

    /**
     * @brief 会话断开
     *
     * 返回后不得再调用 notify_in_ready()/notify_out_ready()，也不得再访问
     * 传输层提供的缓冲。设备类应在这里停止自己的 worker/定时器。
     */
    virtual void on_disconnection() {
    }

    /**
     * @brief 端点被启用（配置或 alt setting 切换后）
     * @param info 端点信息
     */
    virtual void on_endpoint_enable(const EndpointInfo &info) {
        (void) info;
    }

    /**
     * @brief 端点被关闭
     * @param info 端点信息
     */
    virtual void on_endpoint_disable(const EndpointInfo &info) {
        (void) info;
    }

    /**
     * @brief 端点 halt 状态变化
     * @param info 端点信息
     * @param halted 新的 halt 状态
     */
    virtual void on_endpoint_halt(const EndpointInfo &info, bool halted) {
        (void) info;
        (void) halted;
    }

    /**
     * @brief 传输层在提交一笔 OUT 之前询问能否整笔接收
     *
     * 零堆构建的固定容量端点在整笔放得下时才返回 true；返回 false 时
     * 传输层挂起 URB（数据留在传输缓冲里，等 notify_out_ready），等价于
     * USB 2.0 §8.5.1 的 NAK（端点没有空间，主机稍后重试）。因此设备类
     * 不能靠截断或丢弃来适配缓冲，只有整笔接收或明确拒绝两种结果。
     * @param address 端点地址
     * @param length 本笔 OUT 的字节数
     * @return true 表示整笔可以接收
     */
    [[nodiscard]] virtual bool can_receive(std::uint8_t address, std::size_t length) const {
        (void) address;
        (void) length;
        return true;
    }

    /**
     * @brief 下一笔 OUT 传输还需要多少字节（可选）
     *
     * 协议知道当前阶段总长度时返回剩余字节数，传输层可以一次挂多包；
     * 返回 0 表示按端点包长处理。必须在 OUT 完成路径快速返回。
     * @param address OUT 端点地址
     * @return 剩余字节数；0 = 无提示
     */
    [[nodiscard]] virtual std::uint32_t next_out_transfer_length(std::uint8_t address) const {
        (void) address;
        return 0;
    }

    /**
     * @brief IN 请求
     * @param address 端点地址
     * @param buffer 传输层提供的可写缓冲
     * @return NoData / ZeroLength / Data(n)
     */
    virtual InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
        (void) address;
        (void) buffer;
        return InResult::no_data();
    }

    /**
     * @brief OUT 数据到达
     * @param address 端点地址
     * @param data 传输层提供的数据，只在回调期间有效
     */
    virtual void on_out(std::uint8_t address, std::span<const std::uint8_t> data) {
        (void) address;
        (void) data;
    }

    /**
     * @brief 尝试为 IN 提供直接 I/O 源
     *
     * 传输层只有在自身支持直连且端点愿意直连时才会调用。返回 false 表示这次
     * 回退到 on_in()，不是错误。成功返回后传输层可能直接读 source.memory，
     * 实现必须保证内存在 complete() 前有效，且这期间 on_in() 不会被调用。
     * complete() 恰好调用一次：status == 0 表示发送完成；
     * DIRECT_IO_NOT_CONSUMED 表示传输层没有消费内存，实现必须保持状态，
     * 让随后的 on_in() 把同一份数据发出去。
     * @param address 端点地址
     * @param max_length 传输层本次最多能发送的字节数
     * @param source 输出：直接源描述
     * @return true 表示 source 有效，传输层负责执行并调用 complete
     */
    virtual bool start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source) {
        (void) address;
        (void) max_length;
        (void) source;
        return false;
    }

    /**
     * @brief 尝试为 OUT 提供直接 I/O 目标
     *
     * 返回 true 后传输层会跳过 can_receive() 直接把接收内存挂到端点上，
     * 因此实现必须在这里完成自己的背压判断（队列已满、缓冲不足时返回 false）。
     * complete() 的调用约定与 start_direct_in 相同；NOT_CONSUMED 时目标内存
     * 没有被写入，实现保持原重组状态即可。
     * @param address 端点地址
     * @param length 传输层本次最多能接收的字节数
     * @param sink 输出：直接目标描述
     * @return true 表示 sink 有效，传输层负责执行并调用 complete
     */
    virtual bool start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) {
        (void) address;
        (void) length;
        (void) sink;
        return false;
    }

    /**
     * @brief 等时 IN：每帧调用一次，必须给出长度
     * @param address 端点地址
     * @param buffer 传输层提供的可写缓冲
     * @param frame 帧信息
     * @return 有效字节数与包状态
     */
    virtual IsoInResult on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                                  const IsoFrameInfo &frame) {
        (void) address;
        (void) buffer;
        (void) frame;
        return {};
    }

    /**
     * @brief 等时 OUT：每帧调用一次
     * @param address 端点地址
     * @param data 本帧数据，只在回调期间有效
     * @param frame 帧信息
     * @return 本包状态（UrbStatusType，0 = 成功）；非 0 会原样写进主机的
     *         逐包描述符。等时传输没有 STALL，包级错误只能这样上报
     */
    virtual std::uint32_t on_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                                     const IsoFrameInfo &frame) {
        (void) address;
        (void) data;
        (void) frame;
        return 0;
    }

    /**
     * @brief 一个等时 URB 对应的音频/视频时长（软件节拍用）
     *
     * 没有总线帧时钟的传输层（USB/IP、usbredir、loopback）按这个时长
     * 延迟完成等时 URB，避免主机“完成→重提交”循环失去节流。`DcdBackend`
     * 和以 `IsoPacing::Hardware` 启动的 `UrbExecutor` 路径忽略该值。
     * @param address 端点地址
     * @param bytes 本次 URB 声明的数据字节数
     * @return 服务时长；默认 0 表示立即处理
     */
    [[nodiscard]] virtual std::chrono::microseconds iso_service_duration(std::uint8_t address,
                                                                         std::size_t bytes) const {
        (void) address;
        (void) bytes;
        return {};
    }

    /**
     * @brief 类/厂商控制请求
     * @param setup Setup 包
     * @param out_data OUT 数据阶段（没有则为空）
     * @param in_buffer IN 数据阶段的可写缓冲
     * @return 控制结果
     */
    virtual ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                     std::span<std::uint8_t> in_buffer) {
        (void) setup;
        (void) out_data;
        (void) in_buffer;
        return ControlResult::stall();
    }

    /**
     * @brief 接口/端点 recipient 的标准请求（可选）
     *
     * DeviceHandler 在默认处理之前先询问处理器；返回 nullopt 表示按 DeviceHandler 的默认
     * 行为处理（配置/alt/halt 状态等）。Pipe 等通用设备用它恢复旧版的
     * 自定义标准请求能力。设备 recipient 的标准请求不会走到这里。
     * @param setup Setup 包
     * @param out_data OUT 数据阶段（没有则为空）
     * @param in_buffer IN 数据阶段的可写缓冲
     * @return 处理结果；nullopt 表示交给 DeviceHandler 默认处理
     */
    [[nodiscard]] virtual std::optional<ControlResult> on_standard_request(
            const SetupPacket &setup, std::span<const std::uint8_t> out_data,
            std::span<std::uint8_t> in_buffer) {
        (void) setup;
        (void) out_data;
        (void) in_buffer;
        return std::nullopt;
    }

    // ========== 标准请求钩子 ==========
    //
    // 这里有两类钩子，职责不同，不要混用：
    //
    // 1. request_*（旧版风格）：DeviceHandler 把请求交给设备类，设备类负责校验、更新
    //    自己的状态并用 p_status 决定应答，DeviceHandler 不参与判断。
    //    DeviceHandler 仍会调用的只有：接口 recipient 的 GET_STATUS / SET_FEATURE /
    //    CLEAR_FEATURE、接口/端点 recipient 的 GET_DESCRIPTOR、端点的
    //    SYNCH_FRAME。
    //
    // 2. on_*（新增）：DeviceHandler 已经处理完请求、设备状态已改变，设备类只同步
    //    自己的类状态，不能改变应答。on_configuration 对应 SET_CONFIGURATION，
    //    on_alt_setting 对应 SET_INTERFACE，on_endpoint_* 对应端点启停/halt。
    //
    // 配置/alt/halt/端点表归 DeviceHandler 所有。request_get_interface、
    // request_set_interface、request_endpoint_get_status、
    // request_endpoint_set_feature、request_endpoint_clear_feature DeviceHandler
    // 不再调用（重写它们不会生效），保留仅为旧版源码兼容。

    /**
     * @brief 接口 feature 请求（DeviceHandler 对接口 recipient 的 CLEAR_FEATURE 调用）
     *
     * 默认 STALL：接口没有合法的标准 feature selector。
     * @param feature_selector feature 选择子
     * @param p_status 输出状态
     */
    virtual void request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
        (void) feature_selector;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    }

    /**
     * @brief 端点 feature 请求（DeviceHandler 不调用）
     *
     * 端点 halt 状态归 DeviceHandler 所有，SET/CLEAR_FEATURE(ENDPOINT_HALT) 由 DeviceHandler 处理
     * 并通过 on_endpoint_halt 通知。本函数仅为旧版源码兼容保留。
     * @param feature_selector feature 选择子
     * @param ep_address 端点地址
     * @param p_status 输出状态
     */
    virtual void request_endpoint_clear_feature(std::uint16_t feature_selector, std::uint8_t ep_address,
                                                std::uint32_t *p_status) {
        (void) feature_selector;
        (void) ep_address;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    }

    /**
     * @brief GET_INTERFACE（DeviceHandler 不调用）
     *
     * alt 状态归 DeviceHandler 所有，GET_INTERFACE 由 DeviceHandler 直接应答。本函数仅为旧版
     * 源码兼容保留，重写不会生效。
     * @param p_status 输出状态
     * @return 当前 alt setting
     */
    virtual std::uint8_t request_get_interface(std::uint32_t *p_status) {
        *p_status = 0;
        return handle_interface->current_altsetting;
    }

    /**
     * @brief SET_INTERFACE（DeviceHandler 不调用）
     *
     * alt 状态归 DeviceHandler 所有，SET_INTERFACE 由 DeviceHandler 校验并切换端点，成功后通过
     * on_alt_setting 通知。本函数仅为旧版源码兼容保留，重写不会生效。
     * @param alternate_setting 目标 alt
     * @param p_status 输出状态
     */
    virtual void request_set_interface(std::uint16_t alternate_setting, std::uint32_t *p_status) {
        if (alternate_setting == 0 || alternate_setting < handle_interface->endpoints.size()) {
            *p_status = 0;
        }
        else {
            *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        }
    }

    /**
     * @brief 接口 GET_STATUS（DeviceHandler 对接口 recipient 的 GET_STATUS 调用）
     *
     * 默认回 0（无特殊状态）。
     * @param p_status 输出状态
     * @return 状态字
     */
    virtual std::uint16_t request_get_status(std::uint32_t *p_status) {
        *p_status = 0;
        return 0;
    }

    /**
     * @brief 端点 GET_STATUS（DeviceHandler 不调用）
     *
     * 端点 halt 状态归 DeviceHandler 所有，GET_STATUS 由 DeviceHandler 直接应答。本函数仅为旧版
     * 源码兼容保留。
     * @param ep_address 端点地址
     * @param p_status 输出状态
     * @return 状态字
     */
    virtual std::uint16_t request_endpoint_get_status(std::uint8_t ep_address, std::uint32_t *p_status) {
        (void) ep_address;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }

    /**
     * @brief 接口 recipient 的 GET_DESCRIPTOR（DeviceHandler 调用）
     *
     * 接口/端点 recipient 的类描述符只有设备类知道（HID 0x21/0x22、UAC/UVC
     * 的 CS_INTERFACE/CS_ENDPOINT），DeviceHandler 找到对应 handler 后先调用本函数；
     * 返回 0 时再调用 class_specific_descriptor_data()。
     * @param type 描述符类型
     * @param index wValue 低字节（类描述符里是描述符索引）
     * @param out 输出缓冲（大小等于主机 wLength）
     * @param p_status 输出状态
     * @return 完整描述符长度；0 表示本 handler 不处理
     */
    virtual std::size_t copy_descriptor(std::uint8_t type, std::uint8_t index, std::span<std::uint8_t> out,
                                        std::uint32_t *p_status) {
        (void) type;
        (void) index;
        (void) out;
        *p_status = 0;
        return 0;
    }

    /**
     * @brief 接口 feature 请求（DeviceHandler 对接口 recipient 的 SET_FEATURE 调用）
     *
     * 默认 STALL。
     * @param feature_selector feature 选择子
     * @param p_status 输出状态
     */
    virtual void request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
        (void) feature_selector;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    }

    /**
     * @brief 端点 feature 请求（DeviceHandler 不调用）
     *
     * 端点 halt 状态归 DeviceHandler 所有，SET_FEATURE(ENDPOINT_HALT) 由 DeviceHandler 处理并通过
     * on_endpoint_halt 通知。本函数仅为旧版源码兼容保留。
     * @param feature_selector feature 选择子
     * @param ep_address 端点地址
     * @param p_status 输出状态
     */
    virtual void request_endpoint_set_feature(std::uint16_t feature_selector, std::uint8_t ep_address,
                                              std::uint32_t *p_status) {
        (void) feature_selector;
        (void) ep_address;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    }

    /**
     * @brief 等时端点 SYNCH_FRAME（DeviceHandler 调用）
     *
     * 默认 STALL。
     * @param ep_address 端点地址
     * @param p_status 输出状态
     * @return 帧号
     */
    virtual std::uint16_t request_endpoint_sync_frame(std::uint8_t ep_address, std::uint32_t *p_status) {
        (void) ep_address;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }

    /**
     * @brief 配置变化通知（对应 SET_CONFIGURATION）
     *
     * DeviceHandler 已经应用完配置（端点已按新配置启停、接口已回 alt 0）后才调用；
     * 设备类只同步自己的类状态（如停流、复位协议状态机），不能改变应答。
     * 总线复位也会以 configuration=0 调用。
     * @param configuration 新配置值，0 表示未配置
     */
    virtual void on_configuration(std::uint8_t configuration) {
        (void) configuration;
    }

    /**
     * @brief 接口 alternate setting 变化通知（对应 SET_INTERFACE）
     *
     * DeviceHandler 已经校验并切换完端点后才调用；设备类在这里开流/停流、复位流状态，
     * 不能改变应答。配置变化不会调用本函数——那是 on_configuration 的职责。
     * @param interface_number 接口号
     * @param alternate_setting 新的 alt setting
     */
    virtual void on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) {
        (void) interface_number;
        (void) alternate_setting;
    }

    /**
     * @brief 接口的类特定描述符
     *
     * 紧跟在接口描述符之后输出（HID 报告描述符、CDC 功能描述符等）。由
     * DeviceHandler 提供缓冲，处理器直接在锁内拷入，避免把内部缓存指针暴露给
     * 调用方，也不需要每次调用分配堆内存。
     * @param out 输出缓冲
     * @return 描述符的完整长度；out 装不下时只写入前缀，返回值仍是完整长度。
     *         0 表示没有类特定描述符
     */
    [[nodiscard]] virtual std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
        (void) out;
        return 0;
    }

    /**
     * @brief 端点的类特定描述符
     *
     * 紧跟在端点描述符之后输出（UVC/UAC 的 CS_ENDPOINT 等）。
     * @param endpoint 端点描述符
     * @param out 输出缓冲
     * @return 描述符的完整长度；out 装不下时只写入前缀，返回值仍是完整长度。
     *         0 表示没有
     */
    [[nodiscard]] virtual std::size_t copy_class_specific_endpoint_descriptor(
            const UsbEndpoint &endpoint, std::span<std::uint8_t> out) const {
        (void) endpoint;
        (void) out;
        return 0;
    }

    /**
     * @brief 类特定描述符的 GET_DESCRIPTOR 请求
     *
     * 主机可以用标准 GET_DESCRIPTOR 读取 CS_INTERFACE / CS_ENDPOINT 等
     * 类描述符（UAC 的 AS 格式、UVC 的 VC/VS 描述符）。DeviceHandler 按
     * wIndex 找到接口或端点对应的处理器后调用本函数。
     * @param type 描述符类型（wValue 高字节，如 CS_INTERFACE）
     * @param index 描述符索引（wValue 低字节）
     * @param out 输出缓冲，长度等于 wLength
     * @return 实际写入 out 的字节数（不超过 out.size()）；0 表示不支持（DeviceHandler 回 STALL）
     */
    virtual std::size_t class_specific_descriptor_data(std::uint8_t type, std::uint8_t index,
                                                       std::span<std::uint8_t> out) {
        (void) index;
        if (type != CS_INTERFACE) {
            return 0;
        }
        // copy_class_specific_descriptor 返回完整长度；这里按 GET_DESCRIPTOR
        // 的 wLength 只报实际写入的字节数
        return std::min(copy_class_specific_descriptor(out), out.size());
    }

    /**
     * @brief 登记本接口用到的字符串
     *
     * 设备初始化时由 DeviceHandler 调用一次。默认实现把
     * interface_string_to_register() 分配进池并记录 iInterface 索引；需要
     * 额外字符串（MAC、厂商自定义字符串等）的子类先调用基类实现，再自行
     * 用 pool.try_new_string() 分配并保存索引。
     * @param pool 设备字符串池
     * @return 成功返回空；池满返回错误
     */
    [[nodiscard]] virtual std::error_code register_strings(StringPool &pool);

    /**
     * @brief 本接口 iInterface 要登记的默认文本
     * @return 字符串；空表示没有 iInterface
     */
    [[nodiscard]] virtual std::wstring interface_string_to_register() const {
        return L"Usbipdcpp Virtual Interface";
    }

    /**
     * @brief 类特定描述符是否要放进所有 alt setting
     *
     * 默认只放 alt 0（TinyUSB 做法）。UAC 的 AS 接口 alt 1 必须带格式
     * 描述符，返回 true；UVC 等接口放所有 alt 会把配置描述符撑过 255 字节。
     * @return true 表示每个 alt 都插入类描述符
     */
    [[nodiscard]] virtual bool class_specific_descriptor_in_all_alts() const {
        return false;
    }

    /**
     * @brief setup_interface_handlers 末尾回调
     *
     * 此时接口号已确定、字符串已登记，需要把兄弟接口号写进类描述符的设备类
     * （UVC/UAC/ECM/RNDIS）在这里重建类描述符。派生类重写时必须先调用父类
     * 实现并向上传递返回值。
     * @return 成功返回空；初始化失败返回具体错误
     */
    [[nodiscard]] virtual std::error_code on_setup_interface_handlers() {
        return {};
    }

    /**
     * @brief 接口描述符的 iInterface 字符串索引
     *
     * 索引由 register_strings() 从设备字符串池分配；0 表示没有接口字符串。
     * UVC 的 VC/VS 需要相同的 iInterface，两个 handler 在登记时用
     * sync_string_interface_from() 对齐。
     * @return 字符串索引
     */
    [[nodiscard]] virtual std::uint8_t get_string_interface_value() const {
        return string_interface;
    }

    /**
     * @brief 取 iInterface 指向的字符串
     * @return 已登记时返回池中的字符串；还没登记时返回 interface_string_to_register() 的默认名
     */
    [[nodiscard]] virtual std::wstring get_string_interface() const;

    /**
     * @brief 与同功能的另一个接口共享 iInterface 索引
     *
     * USBCCGP 移除 IAD 后靠相同 iInterface 把 VC/VS 归为同一功能。双方都
     * 在 register_strings() 里、分配自己的字符串之前调用本函数即可与顺序
     * 无关：先登记的一方分配，后登记的一方复制。登记之后再调用无效。
     * @param other 另一个接口处理器
     */
    void sync_string_interface_from(const VirtualInterfaceHandler &other) noexcept {
        if (other.string_interface != 0) {
            string_interface = other.string_interface;
        }
    }

    /**
     * @brief 设备装配时要求的 MS OS 描述符
     *
     * Windows 依赖 MS OS Compatible ID 给 RNDIS 等设备绑定内置驱动。
     * 设备类返回非空值时，DeviceHandler::setup_interface_handlers()
     * 在装配阶段自动启用；调用方之后仍可显式覆盖。
     * @return MS OS 描述符；不需要返回 nullopt
     */
    [[nodiscard]] virtual std::optional<MsOsDescriptor> required_ms_os_descriptor() const {
        return std::nullopt;
    }

    /**
     * @brief 接口关联描述符（IAD）
     *
     * 复合功能（CDC/UAC/UVC）的第一个接口返回它，DeviceHandler 在接口描述符之前输出。
     * bFirstInterface 由 DeviceHandler 回填，实现方不需要关心接口号。
     * @return IAD；单接口功能返回 nullopt
     */
    [[nodiscard]] virtual std::optional<IadDesc> interface_association() const {
        return std::nullopt;
    }

    /**
     * @brief 本接口端点使用的传输操作器
     *
     * 默认返回 nullptr，表示由 DeviceHandler 为这个接口分配一个通用操作器。接口
     * 需要专用数据路径（零拷贝、固定/DMA 缓冲等）时由设备类自己提供：
     * 可以返回成员指针，也可以在接口 handler 本身继承 TransferOperator 后
     * 返回 this。返回的操作器生命周期必须覆盖接口 handler。
     * @return 传输操作器；nullptr 表示使用 DeviceHandler 的通用操作器
     */
    [[nodiscard]] virtual TransferOperator *get_transfer_operator() {
        return nullptr;
    }

protected:
    /**
     * @brief 取所属设备的字符串描述符表
     * @note 只能在 register_strings 之后调用（setup_interface_handlers 之后）
     * @return 设备字符串池
     */
    StringPool &get_string_pool() const;

    /**
     * @brief 通知 DeviceHandler：该端点有新的 IN 数据
     *
     * 可在任意线程调用。USB/IP 传输层会重试挂起的 URB；DCD 后端会唤醒 USB
     * 任务。
     * @param address 端点地址
     */
    void notify_in_ready(std::uint8_t address);

    /**
     * @brief 通知 DeviceHandler：该端点从不可接收变为可接收
     *
     * 可在任意线程调用；传输层实现保证线程安全。
     * @param address 端点地址
     */
    void notify_out_ready(std::uint8_t address);

    /**
     * @brief 通知 DeviceHandler：控制请求现在可以重新询问了
     *
     * 只在 on_control() 返回 ControlResult::deferred() 后调用；传输层会拿同一
     * 份 setup 和 IN 缓冲重新调用 on_control()。
     */
    void notify_control_ready();

    /**
     * @brief 报告端点所属传输阶段失败，请求 DeviceHandler STALL 该端点
     *
     * 端点 halt 状态由 DeviceHandler 统一管理；设备类只报告“这个端点归属
     * 我的传输失败”，不能直接改写 DeviceHandler 状态。DeviceHandler 会校验端点确实属于本处理器，
     * 再置 halt 并通知传输层让在途/挂起的 URB 以 STALL 结束。典型场景是
     * BOT 1.0 §6.6.1/§6.7 的 Bulk-In/Bulk-Out 错误处理。
     *
     * 只能从该端点的传输回调线程调用（on_in/on_out/on_iso_* 或直连
     * complete），不能从任意业务线程异步调用；halt 只在下一笔主机事务被
     * 传输层观察。
     * @param address 端点地址
     */
    void report_endpoint_stall(std::uint8_t address);

    /**
     * @brief 查询端点 halt 状态
     * @param address 端点地址
     * @return 是否处于 halt
     */
    [[nodiscard]] bool is_endpoint_halted(std::uint8_t address) const;

protected:
    /// 接口定义（由构造函数传入）
    UsbInterface *handle_interface = nullptr;
    DeviceHandler *device_handler = nullptr;

    /// 接口字符串索引：setup 阶段由 register_strings 分配、sync_string_interface_from 复制，
    /// 导出后只读；0 表示还没登记到设备池
    std::uint8_t string_interface = 0;

    /// 设备字符串池（register_strings 时设置）；未登记时为空
    StringPool *string_pool = nullptr;

private:
    std::uint8_t interface_number_ = 0;

    friend class DeviceHandler;
};

} // namespace usbipdcpp::device
