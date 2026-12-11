#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <system_error>

#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/handler/InterfaceHandler.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/InChannel.h"

namespace usbipdcpp {
class StringPool;
}

namespace usbipdcpp::device {

class VirtualDeviceHandler;

/**
 * @brief 虚拟设备接口处理器基类：响应接口级标准/类请求与数据面传输
 *
 * @note 实现静态工厂 make_interface 时禁止在函数内绑定 handler：
 *       handler 构造持接口引用，而 make_interface 里的接口对象是局部/临时对象，
 *       返回（拷贝/移动）后引用立即悬垂（ECM 曾因在 make_interface 里绑定而崩溃）。
 *       make_interface 只返回描述符正确的 UsbInterface；handler 由调用方在
 *       设备级处理器创建后（接口入 device->interfaces、地址稳定）通过
 *       device_handler->bind_interface<T>(index, ...) 绑定。
 *
 * @par 连接生命周期与设备状态（子类实现 on_new_connection / on_disconnection 时）
 *      客户端连接、断开只表示会话更替，不是 USB 总线复位：usbip 服务端导出的
 *      是同一台物理设备，客户端连上来不会重新上电或复位它。所以这两个回调里：
 *      - **必须清**：与本会话绑定的资源——通道里的挂起 URB 和缓冲、后台线程/
 *        定时器、流式游标/帧时钟/限速统计、指向旧 Session 的指针。它们引用的是
 *        已经析构的 Session，留着会泄漏或 use-after-free。
 *      - **不能清**：设备/类状态——配置值、接口 alternate setting、端点 halt、
 *        HID 的协议/idle rate、UVC 的 PROBE/COMMIT、RNDIS 的状态机/包过滤、
 *        UAC 的 mute/volume、远端唤醒、U1/U2、SET_SEL、SET_ISOCH_DELAY。
 *        真实设备跨连接保留这些值，只由主机的标准/类请求（SET_CONFIGURATION、
 *        SET_INTERFACE、SET_PROTOCOL、RNDIS HALT 等）改变；在连接事件里清掉
 *        会让新主机看到一个“被偷偷复位”的设备，与标准 usbip 服务端不一致。
 *      - **例外**：上一台主机发到一半、无法续传的传输状态（如 MSC Bulk-Only
 *        的 CBW/staging）必须在断连时丢弃，否则新会话无法安全开始。这类状态
 *        不是主机可查询的设备状态，清理时要在实现处写清理由。
 *
 *      @par 子类写法
 *      会话资源的生命周期交给基类和通道 helper，不要在连接回调里改设备状态：
 *      @code
 *      void MyHandler::on_new_connection(TransferResponder &r, error_code &ec) {
 *          VirtualInterfaceHandler::on_new_connection(r, ec); // 先绑 responder
 *          channel.on_new_connection(&r);                    // 重建会话资源
 *          streaming_ = false;                               // 会话状态，复位
 *          // 不要动 alt/halt/HID 协议/UVC COMMIT/RNDIS state 等设备状态
 *      }
 *      void MyHandler::on_disconnection(error_code &ec) {
 *          channel.on_disconnection();                       // 清挂起 URB/缓冲
 *          stop_worker_and_timers();                         // 停后台活动
 *          VirtualInterfaceHandler::on_disconnection(ec);    // 最后清 responder
 *      }
 *      @endcode
 *      设备/类状态请在对应的请求处理里改：SET_CONFIGURATION/SET_INTERFACE 走
 *      request_set_interface，HID 走 request_set_protocol/request_set_idle，
 *      RNDIS 走 INITIALIZE/SET_CURRENT_PACKET_FILTER/HALT。判断标准：某个值
 *      是否会出现在新主机枚举后的 GET_* 应答里？会 → 不能在连接回调里清；
 *      只影响上一个会话的 URB/线程/缓冲 → 必须清。
 *      on_disconnection 可能在 on_new_connection 失败后的回滚路径被调用，
 *      清理必须幂等，不能假设连接一定建立成功。
 */
class USBIPDCPP_API VirtualInterfaceHandler : public AbstInterfaceHandler {
public:
    explicit VirtualInterfaceHandler(UsbInterface &handle_interface,
                                     std::unique_ptr<TransferOperator> op = nullptr) :
        AbstInterfaceHandler(handle_interface),
        transfer_op_(op ? std::move(op) : std::make_unique<GenericTransferOperator>()) {
    }

    // ========== 连接生命周期 API ==========

    /**
     * @brief 设置所属的 DeviceHandler
     * @param handler DeviceHandler 指针
     * @note 一个接口 handler 只应绑定一台设备；重复绑定到不同设备会被忽略
     */
    void set_device_handler(VirtualDeviceHandler *handler);

    /**
     * @brief 把本接口需要的字符串登记到设备字符串池
     * @param pool 所属设备的字符串描述符池
     * @return 成功返回空；字符串池满返回 STRING_POOL_FULL
     *
     * setup_interface_handlers 在 set_device_handler 之后、on_setup_interface_handlers
     * 之前调用。基类实现登记 iInterface；派生类重写时必须先调用父类实现，再登记
     * 自己额外的字符串（如 ECM 的 iMACAddress）。实现需幂等：重复 setup 不能重复占索引。
     * 调父类之前可以先做索引同步等准备（UVC 的 VC/VS 共享 iInterface 就是先
     * sync_string_interface_from 对端，再调基类登记）。
     *
     * 登记额外字符串的写法：
     * @code
     * std::error_code register_strings(StringPool &pool) override {
     *     if (auto ec = VirtualInterfaceHandler::register_strings(pool)) {
     *         return ec;
     *     }
     *     if (extra_string_index == 0) {
     *         auto index = pool.try_new_string(L"Vendor String");
     *         if (!index) {
     *             return make_error_code(ErrorType::STRING_POOL_FULL);
     *         }
     *         extra_string_index = *index;
     *     }
     *     return {};
     * }
     * @endcode
     */
    [[nodiscard]] virtual std::error_code register_strings(StringPool &pool);

    /**
     * @brief setup_interface_handlers 末尾回调
     * @return 成功返回空；初始化失败返回具体错误，setup 会停止并原样返回
     * @note 此时 device_handler 已设置、字符串已登记，子类可在此做初始化。
     *       派生类必须检查并向上传递父类的返回值。
     */
    [[nodiscard]] virtual std::error_code on_setup_interface_handlers() {
        return {};
    }

    /**
     * @brief 新的客户端连接时会调这个函数
     * @param current_session
     * @param ec 发生的ec
     * @note 子类重写时必须调用父类实现，在函数开头调用，父类会设置session指针。
     *       子类只在这里做“会话重建”：用 channel.on_new_connection(&current_session)
     *       重绑通道、启动本会话线程、复位流式游标等会话状态；不要自己保存
     *       responder（基类已保存），也不要动设备/类状态（alt、halt、HID 协议、
     *       UVC PROBE/COMMIT、RNDIS 状态机等），清单和写法见类注释的
     *       “连接生命周期与设备状态”。没有连接相关资源的接口不需要重写。
     */
    void on_new_connection(TransferResponder &current_session, error_code &ec) override {
        responder = &current_session;
        // 端点 halt 是设备状态，不随客户端连接复位：物理设备一直挂在
        // 服务器上，新客户端连进来不会清它的 halt。新主机枚举时的
        // SET_CONFIGURATION/SET_INTERFACE 会按 USB 2.0 §9.4.5 清 halt
        // （见 VirtualDeviceHandler::reset_endpoint_halt_state 的调用）。
    }

    /**
     * @brief 当发生错误、客户端detach、主动关闭服务器等情况需要完全终止传输时会调用这个函数。被调用后不可以再提交消息。
     * @note 子类重写时必须调用父类实现，在函数末尾调用，父类会清理session指针。
     *       子类在这里清会话资源：channel.on_disconnection() 丢掉挂起 URB/缓冲，
     *       停掉本会话启动的线程/定时器，复位流式游标；清理要幂等（回滚路径
     *       可能在连接未完全建立时调用）。设备/类状态保留，等新主机用标准/
     *       类请求改变（清单和写法见类注释）。
     *       只有持有连接相关资源的接口才需要重写。
     */
    void on_disconnection(error_code &ec) override {
        responder = nullptr;
    }

    // ========== 数据面回调（默认回 EPIPE，功能设备必须重写） ==========

    virtual void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                                      std::uint32_t transfer_buffer_length, TransferHandle transfer, error_code &ec);
    virtual void handle_interrupt_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                                           std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                           error_code &ec);
    virtual void handle_isochronous_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                                             std::uint32_t transfer_buffer_length, TransferHandle transfer,
                                             int num_iso_packets, error_code &ec);

    virtual void handle_non_standard_request_type_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                              std::uint32_t transfer_flags,
                                                              std::uint32_t transfer_buffer_length,
                                                              const SetupPacket &setup, TransferHandle transfer,
                                                              std::error_code &ec);
    virtual void handle_non_standard_request_type_control_urb_to_endpoint(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                                          std::uint32_t transfer_flags,
                                                                          std::uint32_t transfer_buffer_length,
                                                                          const SetupPacket &setup,
                                                                          TransferHandle transfer, std::error_code &ec);

    // ========== 标准请求回调（默认实现：未实现即回成功/EPIPE，子类按需重写）==========
    // 默认实现都很简单，放头文件内联：头文件即文档，子类无需跳去 cpp 看默认行为。
    
    // 接口级 feature 请求一律 STALL：USB 2.0 Table 9-6 只给 Device 和 Endpoint
    // 定义了标准 feature selector，接口没有合法的 selector；§9.4 规定不支持
    // 或无效的请求必须在 Data/Status 阶段回 STALL。
    // 端点级 feature 由下面的 halt 状态机处理（§9.4.5）。

    virtual void request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
        (void)feature_selector;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    }
    virtual void request_endpoint_clear_feature(std::uint16_t feature_selector, std::uint8_t ep_address,
                                                std::uint32_t *p_status);

    virtual std::uint8_t request_get_interface(std::uint32_t *p_status) {
        // 返回当前 alternate setting（设备级在 SET_INTERFACE 成功时已更新）。
        // 对齐内核 f->get_alt：接口无 get_alt 回调时返回 0（只支持 alt 0）
        *p_status = 0;
        return handle_interface.current_altsetting;
    }
    virtual void request_set_interface(std::uint16_t alternate_setting, std::uint32_t *p_status) {
        // 只接受设备定义里存在的 alt（endpoints 外层下标即 alt 号）：请求不存在的
        // alt 回 EPIPE，否则 GET_INTERFACE 返回的值与端点集合不一致（假装成功
        // 会让主机驱动读到矛盾的接口状态）。alt 0 是接口的默认设置，恒存在
        // （USB 2.0 §9.6.5）：无端点的接口（bNumEndpoints=0）endpoints 为空，
        // 但 SET_INTERFACE(0) 仍必须成功。对齐内核 composite：接口无 set_alt/
        // get_alt 回调时只支持 alt 0，请求其他 alt 回 STALL
        if (alternate_setting == 0 || alternate_setting < handle_interface.endpoints.size()) {
            *p_status = 0;
        }
        else {
            *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        }
    }

    virtual std::uint16_t request_get_status(std::uint32_t *p_status) {
        // GET_STATUS 回 0：主机栈（如 Windows）对状态查询有基础依赖，
        // 回 0 是"无特殊状态"的宽松响应（对齐内核 GET_STATUS 无 get_status
        // 回调时返回 0 的语义）
        *p_status = 0;
        return 0;
    }
    virtual std::uint16_t request_endpoint_get_status(std::uint8_t ep_address, std::uint32_t *p_status);

    /**
     * @brief this function is not necessary for all device,
     * HID device is required to implement this function
     * @param type
     * @param language_id
     * @param descriptor_length
     * @param p_status
     * @return
     */
    virtual data_type request_get_descriptor(std::uint8_t type, std::uint8_t language_id,
                                             std::uint16_t descriptor_length, std::uint32_t *p_status) {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return {};
    }

    virtual void request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status) {
        (void)feature_selector;
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
    }
    virtual void request_endpoint_set_feature(std::uint16_t feature_selector, std::uint8_t ep_address,
                                              std::uint32_t *p_status);

    // ========== 取消 ==========

    /**
     * @brief 尝试取消本接口挂起的传输（不发应答）
     * @param transfer_id 要取消的传输 id
     * @return 是否真的取消了挂起的传输（false 表示已完成或不在本接口）
     * @note 设备级 cancel_transfer 遍历所有接口汇总结果；具体应答由传输
     *       适配器负责，多接口设备不需要每个接口各自应答。
     *       只有会挂起主机 URB 的接口（使用 In/Out 通道或自己的挂起队列）
     *       才需要重写；不挂起 URB 的接口保持默认返回 false 即可。
     */
    virtual bool cancel_pending_urb(std::uint32_t transfer_id) {
        (void) transfer_id;
        return false;
    }

    /**
     * @brief Only use for isochronous transfer, so give a default empty implement.
     * @param ep_address
     * @param p_status
     * @return
     */
    virtual std::uint16_t request_endpoint_sync_frame(std::uint8_t ep_address, std::uint32_t *p_status) {
        // 未实现：对齐 composite 对 SYNC_FRAME 的 STALL 行为
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        return 0;
    }


    /// 类描述符（挂在配置描述符的接口描述符之后），默认空表示没有类描述符
    [[nodiscard]] virtual data_type get_class_specific_descriptor() {
        return {};
    }

    /**
     * @brief 端点级类特定描述符（紧跟在标准端点描述符之后）
     *
     * UAC/UVC 等设备类的端点需要类特定描述符；由接口 handler 按自己的类规则
     * 生成，设备级基类只负责拼接，避免基类反向依赖具体设备类。
     * @param ep 当前端点（地址、属性、包长）
     * @return 追加到该端点标准描述符之后的字节，默认空
     */
    [[nodiscard]] virtual data_type get_class_specific_endpoint_descriptor(const UsbEndpoint &ep) {
        return {};
    }

    /**
     * @brief class-specific 描述符是否放在所有 alternate setting 之后
     *
     * 默认 false：仅放 alt 0（UVC 等描述符较大的类，放所有 alt 会撑爆
     * 配置描述符 255 字节上限导致 Windows 截断解析失败）。
     * UAC 的 AS 接口描述符很小，且 alt 1 必须有格式描述符供驱动解析，需返回 true。
     */
    [[nodiscard]] virtual bool put_class_specific_descriptor_in_all_alts() const {
        return false;
    }

    // ========== TransferOperator ==========

    TransferOperator *get_transfer_operator() {
        return transfer_op_.get();
    }

    /**
     * @brief 查询端点是否处于 HALT 状态
     *
     * 数据面（VirtualDeviceHandler::dispatch_urb）据此回 STALL：真实设备上
     * halt 端点的 URB 直接以 -EPIPE 完成，不再由设备处理（USB 2.0 §9.4.5）
     * @param ep_address 端点地址（含方向位）
     */
    [[nodiscard]] bool is_endpoint_halted(std::uint8_t ep_address) const {
        if (!valid_endpoint_address(ep_address)) {
            return false;
        }
        return endpoint_halted[endpoint_slot(ep_address)].load(std::memory_order_relaxed);
    }

    /**
     * @brief 清除本接口所有端点的 HALT 状态
     *
     * USB 2.0 §9.4.5：SetConfiguration() 和 SetInterface() 成功后端点 Halt
     * 必须清零，即使请求的配置/接口与当前相同。设备级在标准请求成功后调用。
     */
    void reset_endpoint_halt_state();

    void set_transfer_operator(std::unique_ptr<TransferOperator> op) {
        // 注意：HID 等基于 GenericTransfer 的类（handle_control_urb、
        // handle_interrupt_transfer、send_input_report 里的
        // GenericTransfer::from_handle）硬性依赖 handle 是 GenericTransfer。
        // 默认 GenericTransferOperator 符合此假设；仅存储类（MSC 的
        // StorageTransferOperator，走 Bulk 不经 from_handle）例外。除非你
        // 清楚自己在做什么，否则不要给依赖 GenericTransfer 的接口换非
        // Generic 的 op，否则 from_handle 强转是未定义行为
        transfer_op_ = std::move(op);
    }

    // ========== 工具函数 ==========

    [[nodiscard]] virtual std::uint8_t get_string_interface_value() const {
        return string_interface;
    }

    /// 取 iInterface 指向的字符串；还没登记（未 setup）时返回 interface_string_to_register() 的默认名
    [[nodiscard]] virtual std::wstring get_string_interface() const;

    /**
     * @brief 登记到设备字符串池的接口名（iInterface 的内容）
     * @return 默认名字；需要自定义接口名的 handler（如 UAC 各接口、用户自定义 handler）重写本函数
     * @note 在 register_strings（setup_interface_handlers）时读取一次
     */
    [[nodiscard]] virtual std::wstring interface_string_to_register() const {
        return L"Usbipdcpp Virtual Interface";
    }

    /**
     * @brief 使 iInterface 与另一个 handler 一致（USBCCGP 移除 IAD 后，同功能接口靠 iInterface 分组）
     * @param other 另一个接口 handler
     * @note 必须在本 handler 登记字符串之前调用（register_strings 里、基类实现
     *       之前）。对方已登记则复制其索引；对方尚未登记（索引为 0）时保持原值，
     *       由先登记的一方分配、后登记的一方复制，因此双方都调用即可与顺序无关。
     *       登记之后调用会把自己已占用的索引丢掉，别的地方还在用该索引时就对不上了
     */
    void sync_string_interface_from(const VirtualInterfaceHandler &other);

protected:
    /**
     * @brief 取所属设备的字符串描述符表
     * @note 只能在 register_strings 之后调用（setup_interface_handlers 之后）
     * @return 设备字符串池
     */
    StringPool &get_string_pool() const;

    TransferResponder *responder = nullptr;
    VirtualDeviceHandler *device_handler = nullptr;
    std::unique_ptr<TransferOperator> transfer_op_;

    /// 端点 halt 状态（下标 = 端点号 + 方向位压缩后的 0..31）。数据面在
    /// 会话接收线程读、标准请求在同一线程写，但调度线程也可能路径经过
    /// dispatch 之外的检查，用 atomic 避免数据竞争
    std::array<std::atomic_bool, EndpointArray<bool>::capacity> endpoint_halted{};

    /// 接口字符串索引：setup 阶段由 register_strings 分配、sync_string_interface_from 复制，
    /// 导出后只读；0 表示还没登记到设备池
    std::uint8_t string_interface = 0;

    /// 设备字符串池（register_strings 时设置）；未登记时为空
    StringPool *string_pool = nullptr;
};

} // namespace usbipdcpp::device
