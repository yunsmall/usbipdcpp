#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "usbipdcpp/core/handler/DeviceHandler.h"
#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/utils/FixedVector.h"
#include "usbipdcpp/utils/SmallVector.h"
#include "usbipdcpp/utils/StringPool.h"
#include "usbipdcpp/device/IsoPacer.h"
#include "usbipdcpp/device/TransferScheduler.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/VirtualDeviceTransferOperator.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device {

class IsoSchedulerDriver;

class USBIPDCPP_API VirtualDeviceHandler : public AbstDeviceHandler {
public:
    explicit VirtualDeviceHandler(UsbDevice &handle_device,
                                  const Version &usb_version = {2, 0, 0}) :
        AbstDeviceHandler(handle_device, std::make_unique<VirtualDeviceTransferOperator>()),
        usb_version(usb_version), interface_handlers(handle_device.interfaces.size()) {
        change_device_ep0_max_size_by_speed();

        string_configuration_value = string_pool.new_string(L"Default Configuration");
        string_manufacturer_value = string_pool.new_string(L"Usbipdcpp");
        string_product_value = string_pool.new_string(L"Usbipdcpp Virtual Device");
        string_serial_value = 0; // 无序列号，匹配物理 UVC 设备行为
    }

    ~VirtualDeviceHandler() override = default;

    /**
     * @brief 为 handle_device.interfaces[index] 构造并绑定接口处理器
     *
     * 接口处理器只属于虚拟设备（libusb 后端的 URB 直接由 LibusbDeviceHandler
     * 处理，没有接口处理器）。创建后由 setup_interface_handlers 统一完成
     * 设备级初始化与端点路由登记。绑定必须在 setup_interface_handlers 之前
     * 完成；之后再绑定需要重新调用 setup 才会进入端点/接口号路由表。
     * @tparam T 接口处理器类型，必须继承 VirtualInterfaceHandler
     * @tparam Args 传给 T 构造函数（接口引用之后的）参数
     * @param index 接口在 handle_device.interfaces 中的下标
     * @param args 构造参数
     * @return 创建的处理器；下标越界返回空指针
     */
    template<typename T, typename... Args>
        requires std::derived_from<T, VirtualInterfaceHandler>
    std::shared_ptr<T> bind_interface(std::size_t index, Args &&...args) {
        if (index >= interface_handlers.size()) {
            return {};
        }
        auto new_handler = std::make_shared<T>(handle_device.interfaces[index], std::forward<Args>(args)...);
        interface_handlers[index] = new_handler;
        return new_handler;
    }

    /**
     * @brief 按接口对象绑定处理器（接口必须属于本设备）
     *
     * 装配函数拿到的是接口指针，用它比下标直观；内部按地址定位下标，
     * 只在装配阶段调用，不在 URB 热路径上。
     * @return 创建的处理器；接口不属于本设备时返回空指针
     */
    template<typename T, typename... Args>
        requires std::derived_from<T, VirtualInterfaceHandler>
    std::shared_ptr<T> bind_interface(UsbInterface &interface, Args &&...args) {
        for (std::size_t index = 0; index < handle_device.interfaces.size(); ++index) {
            if (&handle_device.interfaces[index] == &interface) {
                return bind_interface<T>(index, std::forward<Args>(args)...);
            }
        }
        return {};
    }

    /**
     * @brief 挂接一个已构造的接口处理器（装配函数先建 handler、后互连时用）
     * @param index 接口下标
     * @param handler 处理器
     */
    void bind_interface(std::size_t index, std::shared_ptr<VirtualInterfaceHandler> handler) {
        if (index < interface_handlers.size() && handler) {
            interface_handlers[index] = std::move(handler);
        }
    }

    /**
     * @brief 按接口对象挂接已构造的处理器（接口必须属于本设备）
     * @param interface 接口
     * @param handler 处理器
     */
    void bind_interface(UsbInterface &interface, std::shared_ptr<VirtualInterfaceHandler> handler) {
        for (std::size_t index = 0; index < handle_device.interfaces.size(); ++index) {
            if (&handle_device.interfaces[index] == &interface) {
                bind_interface(index, std::move(handler));
                return;
            }
        }
    }

    /**
     * @brief 取某个接口已绑定的处理器
     * @param index 接口下标
     * @return 处理器；未绑定或越界返回空指针
     */
    [[nodiscard]] VirtualInterfaceHandler *interface_handler(std::size_t index) const {
        if (index >= interface_handlers.size()) {
            return nullptr;
        }
        return interface_handlers[index].get();
    }

    void receive_urb(const TransferRequest &request, TransferHandle transfer, UsbEndpoint ep,
                     usbipdcpp::error_code &ec) override;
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

    CancelResult cancel_transfer(std::uint32_t transfer_id, std::uint32_t cancel_token) override;

    /**
     * @brief 声明本会话的等时节拍来源
     * @param pacing 软件模拟或硬件帧时钟
     *
     * 传输后端在 on_new_connection 之前调用。硬件节拍下即使设备声明需要
     * 软件节拍，也不会启动调度线程：节拍由控制器负责。
     */
    void set_iso_pacing(IsoPacing pacing) override {
        requested_iso_pacing = pacing;
    }

    /// 当前会话生效的等时节拍实现（软件模拟或硬件直通）
    IsoPacer &get_iso_pacer() {
        return *active_iso_pacer;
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

    /// 声明设备在软件节拍下需要延迟调度（默认不需要：UAC 等时流在构造
    /// 设备时打开）。是否真的启用还取决于传输层声明的 IsoPacing——硬件
    /// 节拍下调度线程不会启动
    void set_use_transfer_scheduler(bool enable) {
        use_transfer_scheduler = enable;
    }

    /**
     * @brief 安装软件节拍的唤醒驱动（可选；默认使用内置 std::thread 驱动）
     *
     * RTOS/裸机应用用自己的定时器/任务驱动调度器时，在建立连接之前传入；
     * 驱动对象须活到连接断开（on_disconnection 返回）。nullptr = 使用内置
     * ThreadIsoSchedulerDriver。同一设备先后挂到不同后端时可在两次连接之间
     * 重新安装。硬件节拍（DCD/raw-gadget）下不会使用驱动。
     * @param driver 驱动实现（非拥有）
     */
    void set_iso_scheduler_driver(IsoSchedulerDriver *driver) {
        iso_scheduler_driver = driver;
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
     * on_setup_interface_handlers。应在设备级 handler 创建、接口 handler 通过
     * bind_interface 绑定完成后、导出给服务器
     * （Server::add_device）之前调用：register_strings 会写接口 handler 的 string_pool
     * 指针，导出后再调用就与会话线程的读取构成数据竞争。复合设备的辅助函数（UAC/UVC）
     * 会重复调用，字符串登记和端点注册都按幂等处理。
     * 顺序是硬约束：register_strings 必须在 on_setup_interface_handlers 之前。
     * 任一接口的字符串登记、端点路由注册或 on_setup_interface_handlers 失败时
     * 立即停止并原样返回该错误（不回滚已处理的接口，调用方据此中止设备导出）。
     * 接口号（bInterfaceNumber）必须唯一；重复时打 ERROR 并直接返回错误，
     * 不登记任何 handler（低层创建路径需先调用 assign_interface_numbers()）。
     * 设为 virtual：子类重写后能自定义初始化 interface_handlers 的流程
     * @return 成功返回空；失败返回 INTERFACE_NUMBER_CONFLICT /
     *         STRING_POOL_FULL / ENDPOINT_CONFLICT 或 handler 自定义错误
     */
    [[nodiscard]] virtual std::error_code setup_interface_handlers();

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
    void dispatch_urb(const TransferRequest &request, std::uint32_t seqnum, const UsbEndpoint &ep,
                      std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                      const SetupPacket &setup_packet, TransferHandle transfer, usbipdcpp::error_code &ec);

    void handle_control_urb(std::uint32_t seqnum, const UsbEndpoint &ep, std::uint32_t transfer_flags,
                            std::uint32_t transfer_buffer_length, const SetupPacket &setup_packet,
                            TransferHandle transfer, std::error_code &ec);
    void handle_bulk_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, VirtualInterfaceHandler *handler,
                              std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                              TransferHandle transfer, std::error_code &ec);
    void handle_interrupt_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, VirtualInterfaceHandler *handler,
                                   std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                                   TransferHandle transfer, std::error_code &ec);

    void handle_isochronous_transfer(std::uint32_t seqnum, const UsbEndpoint &ep, VirtualInterfaceHandler *handler,
                                     std::uint32_t transfer_flags, std::uint32_t transfer_buffer_length,
                                     TransferHandle transfer, int num_iso_packets, std::error_code &ec);

    /// 端点地址 → 接口处理器（setup_interface_handlers 登记，URB 热路径 O(1)）
    [[nodiscard]] VirtualInterfaceHandler *handler_for_endpoint(std::uint8_t ep_address) const {
        const auto *slot = endpoint_handlers.at(ep_address);
        return slot != nullptr ? *slot : nullptr;
    }

    /// 接口号（bInterfaceNumber）→ 接口处理器（控制请求用，O(1)）
    [[nodiscard]] VirtualInterfaceHandler *handler_for_interface(std::uint8_t interface_number) const {
        return interface_number_handlers[interface_number];
    }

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

    /// 软件节拍调度器：只在当前会话确实需要软件节拍时才创建。调度器本身
    /// 不依赖 asio/线程，由驱动（默认内置 std::thread 驱动，或应用注入的
    /// RTOS 驱动）负责到点调用 poll()
    std::unique_ptr<TransferScheduler> transfer_scheduler;
    /// 应用注入的调度驱动（非拥有）；为空时调度器用内置线程驱动
    IsoSchedulerDriver *iso_scheduler_driver = nullptr;
    std::unique_ptr<SoftwareIsoPacer> software_iso_pacer;
    /// 硬件节拍无状态，所有会话共用一个实例
    HardwareIsoPacer hardware_iso_pacer;
    /// 当前会话生效的节拍实现；没有会话时指向硬件直通
    IsoPacer *active_iso_pacer = &hardware_iso_pacer;
    /// 传输层声明的节拍来源（默认软件，兼容未声明该能力的调用方）
    IsoPacing requested_iso_pacing = IsoPacing::Software;
    /// 软件节拍线程是否已启动：硬件节拍下即使设备需要软件节拍也不会启动
    bool software_pacer_started = false;
    /// 设备在软件节拍下是否需要延迟调度（见 set_use_transfer_scheduler）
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
    /// 每个接口的处理器，下标与 handle_device.interfaces 对齐；持有所有权
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> interface_handlers;
    /// 端点地址 → 处理器（setup 阶段登记，URB 热路径直接下标访问）
    EndpointArray<VirtualInterfaceHandler *> endpoint_handlers;
    /// 接口号 → 处理器（标准请求按 wIndex 路由）
    std::array<VirtualInterfaceHandler *, 256> interface_number_handlers{};

    /// 已登记的功能接口组。IAD 只在设备装配阶段登记，属于初始化分配，
    /// 数量没有规范上限，用 SmallVector 避免人为容量限制（常见 1–4 个内联）
    SmallVector<InterfaceAssociation, 4> interface_associations;
};
} // namespace usbipdcpp::device
