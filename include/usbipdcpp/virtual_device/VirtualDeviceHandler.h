#pragma once

#include <atomic>
#include <optional>

#include "usbipdcpp/DeviceHandler/DeviceHandler.h"
#include "usbipdcpp/utils/SmallVector.h"
#include "usbipdcpp/utils/StringPool.h"
#include "usbipdcpp/virtual_device/TransferScheduler.h"
#include "usbipdcpp/virtual_device/UsbClassConstants.h"
#include "usbipdcpp/virtual_device/VirtualDeviceTransferOperator.h"

namespace usbipdcpp {

class USBIPDCPP_API VirtualDeviceHandler : public AbstDeviceHandler {
public:
    explicit VirtualDeviceHandler(UsbDevice &handle_device,
                                  const Version &usb_version = {2, 0, 0}) :
        AbstDeviceHandler(handle_device, std::make_unique<VirtualDeviceTransferOperator>()),
        usb_version(usb_version), transfer_scheduler(static_cast<UsbSpeed>(handle_device.speed)) {
        change_device_ep0_max_size_by_speed();

        string_configuration_value = string_pool.new_string(L"Default Configuration");
        string_manufacturer_value = string_pool.new_string(L"Usbipdcpp");
        string_product_value = string_pool.new_string(L"Usbipdcpp Virtual Device");
        string_serial_value = 0; // 无序列号，匹配物理 UVC 设备行为
    }

    ~VirtualDeviceHandler() override = default;

    void receive_urb(UsbIpCommand::UsbIpCmdSubmit cmd, TransferSource &source, UsbEndpoint ep,
                     std::optional<UsbInterface> interface, usbipdcpp::error_code &ec) override;
    /**
     * @brief 新的客户端连接时会调这个函数
     * @param current_session
     * @param ec 发生的ec
     * @note 只做会话重建：绑定 responder、启动调度器、通知各接口重建会话
     *       资源（见 VirtualInterfaceHandler 类注释的“连接生命周期与设备
     *       状态”）。客户端连接不是 USB 复位，不重置配置值、接口 alt、
     *       端点 halt、远端唤醒/U1/U2/SET_SEL/SET_ISOCH_DELAY 等设备状态；
     *       这些由新主机枚举时的标准请求改变。
     */
    void on_new_connection(TransferResponder &current_session, error_code &ec) override;
    /**
     * @brief 当发生错误、客户端detach、主动关闭服务器等情况需要完全终止传输时会调用这个函数。被调用后不可以再提交消息
     * @note 停调度器并通知各接口清会话资源；不重置设备/类状态（同
     *       on_new_connection，见 VirtualInterfaceHandler 类注释）。
     */
    void on_disconnection(error_code &ec) override;

    void handle_unlink_seqnum(std::uint32_t unlink_seqnum, std::uint32_t cmd_seqnum) override;

    /// 访问设备级传输调度器（vudc 等价物，见 TransferScheduler）。
    /// 等时等需要按帧节奏响应的传输由 handler 提交给它调度
    TransferScheduler &get_transfer_scheduler() {
        return transfer_scheduler;
    }

    /**
     * @brief 当前设备总线速度
     *
     * 接口 handler 计算端点事务间隔（bInterval 的编码随速度不同）等需要
     * 设备速度，而它们只持有 device_handler 指针，故在此暴露只读访问。
     * @return 设备描述符里的 UsbSpeed
     */
    [[nodiscard]] UsbSpeed get_speed() const {
        return static_cast<UsbSpeed>(handle_device.speed);
    }

    /// 启用/禁用设备级传输调度器（默认禁用：不需要调度器的设备不启动
    /// 调度线程，避免无谓开销）。需要等时等帧节奏传输的派生类在构造时
    /// 调用此函数启用，调度器随连接建立/断开自动启动/停止
    void set_use_transfer_scheduler(bool enable) {
        use_transfer_scheduler = enable;
    }

    /**
     * @brief 声明设备是否支持远程唤醒（USB 2.0 §9.6.3 bmAttributes bit5）
     *
     * 配置描述符的 bmAttributes 与 DEVICE_REMOTE_WAKEUP 的 SET/CLEAR_FEATURE
     * 必须一致：声明支持才接受该请求并维护 GET_STATUS bit1，否则按规范 STALL。
     * 必须在设备导出前调用（配置描述符构造时读取）
     */
    void set_remote_wakeup_support(bool support) {
        remote_wakeup_supported = support;
    }

    /**
     * @brief 完成接口 handler 的绑定初始化
     *
     * 对每个已绑定 handler 的接口依次：设置 device_handler、调用
     * register_strings 把接口字符串登记进设备池、注册端点路由、调用
     * on_setup_interface_handlers。应在设备创建且接口 handler 绑定完成后、导出给服务器
     * （Server::add_device）之前调用：register_strings 会写接口 handler 的 string_pool
     * 指针，导出后再调用就与会话线程的读取构成数据竞争。复合设备的辅助函数（UAC/UVC）
     * 会重复调用，字符串登记和端点注册都按幂等处理。
     * 顺序是硬约束：register_strings 必须在 on_setup_interface_handlers 之前。
     * 字符串池满时 register_strings 会抛 std::system_error，设备构造失败。
     * 设为 virtual：子类重写后能自定义初始化 interface_handlers 的流程
     */
    virtual void setup_interface_handlers();

    /**
     * @brief 一个接口关联描述符（IAD）覆盖的接口组
     *
     * IAD 属于“功能”而不是单个接口：它描述从 first_interface_number 开始、
     * 连续 bInterfaceCount 个接口组成的功能（UVC、UAC、CDC/ECM/RNDIS 等）。
     * 由多功能功能的装配代码在接口 handler 绑定后登记，配置描述符生成时
     * 在功能首个接口描述符之前输出。
     */
    struct InterfaceAssociation {
        std::uint8_t first_interface_number;
        IadDesc descriptor;
    };

    /**
     * @brief 登记一个功能接口组（IAD）
     *
     * 校验接口组覆盖的每个接口号都存在、编号未溢出 uint8、且与已登记的
     * IAD 不重叠。bFirstInterface 和 iFunction 不要求在登记时填好：
     * 生成配置描述符时按实际接口号回填 bFirstInterface；iFunction 为 0
     * 时自动使用功能首个接口的 iInterface 字符串索引（对齐 UVC/UAC 的
     * 规范要求，也让功能可以在字符串登记之前就完成装配）。
     * @param first_interface_number 功能首个接口的 interface_number
     * @param descriptor IAD 内容（bInterfaceCount 必须与功能接口数一致）
     * @return 成功返回默认构造；接口缺失/重叠返回
     *         ErrorType::INVALID_ARG / ErrorType::INTERFACE_ASSOCIATION_CONFLICT
     */
    std::error_code add_interface_association(std::uint8_t first_interface_number, IadDesc descriptor);

    /**
     * @brief 查询以某接口为首接口的 IAD（已回填 bFirstInterface / iFunction）
     * @param first_interface_number 功能首个接口的 interface_number
     * @return 可立即写入配置描述符的 IAD；没有时返回 nullopt
     */
    [[nodiscard]] std::optional<IadDesc> get_interface_association(std::uint8_t first_interface_number) const;

protected:
    void change_device_ep0_max_size_by_speed();

    // 由 receive_urb 调用，分发给具体的 handle_xxx_transfer
    void dispatch_urb(const UsbIpCommand::UsbIpCmdSubmit &cmd, std::uint32_t seqnum, const UsbEndpoint &ep,
                      std::optional<UsbInterface> &interface, std::uint32_t transfer_flags,
                      std::uint32_t transfer_buffer_length, const SetupPacket &setup_packet, TransferHandle transfer,
                      usbipdcpp::error_code &ec);

    void handle_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                            std::uint32_t transfer_buffer_length, const SetupPacket &setup_packet,
                            TransferHandle transfer, std::error_code &ec);
    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, UsbInterface &interface,
                              std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                              TransferHandle transfer, std::error_code &ec);
    void handle_interrupt_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, UsbInterface &interface,
                                   std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                                   TransferHandle transfer, std::error_code &ec);

    void handle_isochronous_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, UsbInterface &interface,
                                     std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                                     TransferHandle transfer, int num_iso_packets, std::error_code &ec);

    virtual void handle_non_standard_request_type_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep,
                                                              std::uint32_t transfer_flags,
                                                              std::uint32_t transfer_buffer_length,
                                                              const SetupPacket &setup_packet, TransferHandle transfer,
                                                              std::error_code &ec) = 0;

    virtual void request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status);

    virtual std::uint8_t request_get_configuration(std::uint32_t *p_status);

    virtual std::uint16_t request_get_status(std::uint32_t *p_status);
    virtual void request_set_address(std::uint16_t address, std::uint32_t *status) = 0;
    virtual void request_set_configuration(std::uint16_t configuration_value, std::uint32_t *p_status) = 0;
    virtual void request_set_descriptor(std::uint8_t desc_type, std::uint8_t desc_index, std::uint16_t language_id,
                                        std::uint16_t descriptor_length, const data_type &descriptor,
                                        std::uint32_t *p_status) = 0;

    virtual void request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status);

    /**
     * @brief 处理 SET_SEL（USB 3.0 §9.4.12），保存主机给出的 U1/U2 退出时延
     * @param exit_latencies 数据阶段的 6 字节（U1SEL、U1PEL、U2SEL、U2PEL，单位 μs）
     * @param w_value Setup 包的 wValue，规范要求必须为 0
     * @param w_index Setup 包的 wIndex，规范要求必须为 0
     * @param p_status 输出状态；非 SuperSpeed、参数非法或长度不是 6 时置 EPIPE
     */
    virtual void request_set_sel(const data_type &exit_latencies, std::uint16_t w_value, std::uint16_t w_index,
                                 std::uint32_t *p_status);

    /**
     * @brief 处理 SET_ISOCH_DELAY（USB 3.0 §9.4.11）
     * @param delay_ns 主机到设备的单向传输时延（ns，0..65535）
     * @param p_status 输出状态；非 SuperSpeed 时置 EPIPE
     */
    virtual void request_set_isoch_delay(std::uint16_t delay_ns, std::uint32_t *p_status);

    data_type request_get_descriptor(std::uint8_t type, std::uint8_t language_id, std::uint16_t descriptor_length,
                                     std::uint32_t *p_status);

    /**
     * @brief 按接口号（bInterfaceNumber，即控制请求的 wIndex）查找接口
     *
     * 复合设备的接口在 interfaces 里的排列顺序与 interface_number 不保证一致
     * （见 UsbInterface::interface_number），wIndex 是接口号，不能拿来当数组下标，
     * 否则接口级请求会路由到另一个接口的 handler。
     * @param interface_number 接口号
     * @return 对应接口；没有该编号的接口时返回 nullptr
     */
    UsbInterface *find_interface_by_number(std::uint16_t interface_number);

    std::uint8_t request_get_interface(std::uint16_t intf, std::uint32_t *p_status);
    void request_set_interface(std::uint16_t alternate_setting, std::uint16_t intf, std::uint32_t *p_status);


    virtual data_type get_device_descriptor(std::uint16_t language_id, std::uint16_t descriptor_length,
                                            std::uint32_t *p_status);
    virtual data_type get_bos_descriptor(std::uint16_t language_id, std::uint16_t descriptor_length,
                                         std::uint32_t *p_status);
    virtual data_type get_configuration_descriptor(std::uint16_t language_id, std::uint16_t descriptor_length,
                                                   std::uint32_t *p_status);
    virtual data_type get_string_descriptor(std::uint16_t language_id, std::uint8_t descriptor_index,
                                            std::uint16_t descriptor_length, std::uint32_t *p_status);

    /**
     * @brief 字符串描述符使用的 Language ID（USB 2.0 §9.6.7）
     *
     * 索引 0 的 GET_DESCRIPTOR(String) 返回该值，其他索引的请求只有 wIndex
     * 等于该值时才返回字符串。默认英语（0x0409），需要其他语言时覆盖。
     */
    [[nodiscard]] virtual std::uint16_t get_string_language_id() const {
        return 0x0409;
    }
    virtual data_type get_device_qualifier_descriptor(std::uint8_t language_id, std::uint16_t descriptor_length,
                                                      std::uint32_t *p_status);
    virtual data_type get_other_speed_descriptor(std::uint8_t language_id, std::uint16_t descriptor_length,
                                                 std::uint32_t *p_status) = 0;

    /**
     * @brief If host wants a descriptor which is not in enum DescriptorType, then this function will be called
     * @param type descriptor tye
     * @param language_id which language
     * @param descriptor_length descriptor_length
     * @param p_status
     * @return descriptor
     */
    virtual data_type get_custom_descriptor(std::uint8_t type, std::uint8_t language_id,
                                            std::uint16_t descriptor_length, std::uint32_t *p_status);

    /// 处理特殊字符串索引（如 Microsoft OS 0xEE）。返回 nullopt 表示继续走 string_pool 查找
    virtual std::optional<data_type> get_special_string_descriptor(std::uint8_t string_index);

    virtual void set_descriptor(std::uint16_t configuration_value) = 0;

public:
    /**
     * @brief 取 SET_ISOCH_DELAY 最近一次设置的值（USB 3.0 §9.4.11）
     * @return 时延（ns）
     */
    [[nodiscard]] std::uint16_t get_isoch_delay_ns() const {
        return isoch_delay_ns;
    }

    /**
     * @brief 取 SET_SEL 最近一次设置的 U1 系统退出时延（USB 3.0 §9.4.12）
     * @return 时延（μs）
     */
    [[nodiscard]] std::uint8_t get_u1_system_exit_latency() const {
        return u1_system_exit_latency;
    }

    /**
     * @brief 取 SET_SEL 最近一次设置的 U1 设备到主机退出时延（USB 3.0 §9.4.12）
     * @return 时延（μs）
     */
    [[nodiscard]] std::uint8_t get_u1_device_to_host_latency() const {
        return u1_device_to_host_latency;
    }

    /**
     * @brief 取 SET_SEL 最近一次设置的 U2 系统退出时延（USB 3.0 §9.4.12）
     * @return 时延（μs）
     */
    [[nodiscard]] std::uint16_t get_u2_system_exit_latency() const {
        return u2_system_exit_latency;
    }

    /**
     * @brief 取 SET_SEL 最近一次设置的 U2 设备到主机退出时延（USB 3.0 §9.4.12）
     * @return 时延（μs）
     */
    [[nodiscard]] std::uint16_t get_u2_device_to_host_latency() const {
        return u2_device_to_host_latency;
    }

    /**
     * @brief 修改配置名字符串（iConfiguration）
     * @param new_str 新的字符串
     * @note 只能在设备导出给 Server 之前调用：主机枚举时就取走了字符串，
     *       运行期修改不会被重新读取，所以这里不做任何同步
     */
    void change_string_configuration(const std::wstring &new_str) {
        // 首次设置（索引 0 未分配）时先分配有效索引，避免 change_string(0) 抛异常；
        // 已分配则直接更新。四个 change_string_* 统一此健壮性处理
        if (string_configuration_value == 0) {
            string_configuration_value = string_pool.new_string(new_str);
        }
        else {
            string_pool.change_string(string_configuration_value, new_str);
        }
    }

    /**
     * @brief 修改制造商字符串（iManufacturer）
     * @param new_str 新的字符串
     * @note 同 change_string_configuration：只能在导出前调用
     */
    void change_string_manufacturer(const std::wstring &new_str) {
        if (string_manufacturer_value == 0) {
            string_manufacturer_value = string_pool.new_string(new_str);
        }
        else {
            string_pool.change_string(string_manufacturer_value, new_str);
        }
    }

    /**
     * @brief 修改产品名字符串（iProduct）
     * @param new_str 新的字符串
     * @note 同 change_string_configuration：只能在导出前调用
     */
    void change_string_product(const std::wstring &new_str) {
        if (string_product_value == 0) {
            string_product_value = string_pool.new_string(new_str);
        }
        else {
            string_pool.change_string(string_product_value, new_str);
        }
    }

    /**
     * @brief 修改序列号字符串（iSerialNumber）
     * @param new_str 新的字符串
     * @note 同 change_string_configuration：只能在导出前调用
     */
    void change_string_serial(const std::wstring &new_str) {
        // string_serial_value 默认 0（无序列号，不占字符串池索引）
        if (string_serial_value == 0) {
            string_serial_value = string_pool.new_string(new_str);
        }
        else {
            string_pool.change_string(string_serial_value, new_str);
        }
    }

    std::wstring get_string_manufacturer() const {
        return string_pool.get_string(string_manufacturer_value).value_or(L"");
    }

    std::wstring get_string_product() const {
        return string_pool.get_string(string_product_value).value_or(L"");
    }

    std::wstring get_string_serial() const {
        return string_pool.get_string(string_serial_value).value_or(L"");
    }

protected:
    std::uint8_t string_configuration_value;
    std::uint8_t string_manufacturer_value;
    std::uint8_t string_product_value;
    std::uint8_t string_serial_value;

    /// 设备自己的字符串描述符表（索引分配器）。接口 handler 通过
    /// setup_interface_handlers 传入的 register_strings 拿它，不直接暴露给外部
    StringPool string_pool;

    /**
     * @brief 取设备自己的字符串描述符表
     *
     * 设备与它的所有接口 handler 共用这一张表。接口 handler 在
     * register_strings 里拿到它，不再由调用方另行创建和传递
     * @return 字符串描述符表
     */
    StringPool &get_string_pool() {
        return string_pool;
    }

    Version usb_version;

    /// 设备级传输调度器：连接建立时启动、断开时停止（生命周期见
    /// on_new_connection / on_disconnection），所有接口共享
    TransferScheduler transfer_scheduler;
    /// 是否启用 transfer_scheduler（默认关，见 set_use_transfer_scheduler）
    bool use_transfer_scheduler = false;

    /// 设备 GET_STATUS 状态字（bit0 self-powered、bit1 remote wakeup、
    /// bit2 U1 Enable、bit3 U2 Enable、bit4 LTM Enable，USB 3.0 §9.4.5
    /// Figure 9-5）。标准请求在会话接收线程处理，描述符构造在连接前，
    /// 不需要额外同步
    std::uint16_t device_status = 0;
    /// 是否支持远程唤醒（见 set_remote_wakeup_support）
    bool remote_wakeup_supported = false;
    /// SET_ISOCH_DELAY 设置的时延（ns，USB 3.0 §9.4.11）。标准请求在会话线程
    /// 写入，应用/接口线程可能经 getter 读取，用原子量避免数据竞争
    std::atomic<std::uint16_t> isoch_delay_ns{0};
    /// SET_SEL 设置的退出时延（μs，USB 3.0 §9.4.12）：U1 的系统/设备到主机时延
    std::atomic<std::uint8_t> u1_system_exit_latency{0};
    std::atomic<std::uint8_t> u1_device_to_host_latency{0};
    /// SET_SEL 设置的退出时延（μs，USB 3.0 §9.4.12）：U2 的系统/设备到主机时延
    std::atomic<std::uint16_t> u2_system_exit_latency{0};
    std::atomic<std::uint16_t> u2_device_to_host_latency{0};
    /// 当前配置值（0 = Address 状态/未配置）。USB 2.0 §9.4.7：SET_CONFIGURATION(0)
    /// 使设备回到 Address 状态；§9.4.2：未配置时 GET_CONFIGURATION 必须返回 0。
    /// 不能直接返回 handle_device.configuration_value——那是描述符里声明的配置值，
    /// 不代表设备当前是否已配置
    std::uint8_t current_configuration = 0;

private:
    /// 已登记的功能接口组（数量通常等于多功能功能个数，很小）
    SmallVector<InterfaceAssociation, 4> interface_associations;
};
} // namespace usbipdcpp
