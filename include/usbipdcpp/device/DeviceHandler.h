#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/DeviceHooks.h"
#include "usbipdcpp/device/EndpointTypes.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/MsOsDescriptor.h"
#include "usbipdcpp/device/OsDescriptorProvider.h"
#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/utils/FixedVector.h"
#include "usbipdcpp/utils/SmallVector.h"
#include "usbipdcpp/utils/StringPool.h"

namespace usbipdcpp::device {

enum class DeviceFeature;

/**
 * @brief DeviceHandler：标准请求、配置状态与接口处理器的调度中心
 *
 * 线程模型（传输层与设备类实现者都必须遵守）：
 * - bind_interface()/setup_interface_handlers() 只能在启动前单线程调用；
 *   setup_interface_handlers() 之后不再接受绑定（端点路由表保存的是裸指针）
 * - read_in()/write_out()/read_iso_in()/write_iso_out()/control()/
 *   can_receive()/next_out_transfer_length()/start_direct_*() 由传输层的
 *   数据路径调用，本类不做内部串行化：控制/配置事务与端点启用必须由
 *   传输层串行；不同端点的数据回调可能来自不同线程（raw-gadget 每个
 *   端点一个 worker），设备类必须自己保护跨端点共享状态；
 * - DeviceHooks 的 notify_* 从这里进入传输层，传输层实现必须线程安全；
 *   URB 桥（USB/IP、usbredir、raw-gadget、loopback）会在调用 notify_* 的
 *   线程里同步重入设备类回调，设备类不得持自己的锁调用 notify_*；DCD 只
 *   置位唤醒 USB 任务，回调在 USB 任务里执行
 * - bus_reset()/notify_connection() 由传输层在控制线程调用。
 */
class USBIPDCPP_DEVICE_API DeviceHandler {
public:
    explicit DeviceHandler(UsbDevice &handle_device,
                                  const Version &usb_version = {2, 0, 0}) :
        usb_version(usb_version), handle_device(handle_device),
        interface_handlers(handle_device.interfaces.size()) {
        change_device_ep0_max_size_by_speed();

        string_configuration_value = string_pool.new_string(L"Default Configuration");
        string_manufacturer_value = string_pool.new_string(L"Usbipdcpp");
        string_product_value = string_pool.new_string(L"Usbipdcpp Virtual Device");
        string_serial_value = 0; // 无序列号，匹配物理 UVC 设备行为
    }

    virtual ~DeviceHandler() = default;

    /**
     * @brief 为 handle_device.interfaces[index] 构造并绑定接口处理器
     *
     * 接口处理器由设备级 handler 持有，绑定必须在
     * setup_interface_handlers() 之前完成。
     * @tparam T 接口处理器类型，必须继承 VirtualInterfaceHandler
     * @tparam Args 传给 T 构造函数的参数
     * @param index 接口在 handle_device.interfaces 中的下标
     * @param args 构造参数
     * @return 创建的处理器；下标越界或已调用 setup_interface_handlers() 后返回空指针
     */
    template<typename T, typename... Args>
        requires std::derived_from<T, VirtualInterfaceHandler>
    std::shared_ptr<T> bind_interface(std::size_t index, Args &&...args) {
        if (index >= interface_handlers.size() || interface_valid) {
            return {};
        }
        auto handler = std::make_shared<T>(handle_device.interfaces[index], std::forward<Args>(args)...);
        interface_handlers[index] = handler;
        return handler;
    }

    /**
     * @brief 按接口对象构造并绑定接口处理器
     *
     * 装配函数拿到的是接口指针，用它比下标直观；内部按地址定位下标。
     * @tparam T 接口处理器类型，必须继承 VirtualInterfaceHandler
     * @tparam Args 传给 T 构造函数的参数
     * @param interface 接口对象（必须属于本设备）
     * @param args 构造参数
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
     * @brief 挂接一个已构造的接口处理器
     *
     * setup_interface_handlers() 之后接口路由表已建立且保存的是裸指针，
     * 再替换 handler 会留下悬垂指针，因此拒绝；处理器携带的接口必须与
     * handle_device.interfaces[index] 布局一致（允许同布局副本），否则描述符
     * 与 handler 引用的对象不是同一份布局。
     * @param index 接口下标
     * @param handler 处理器（设备级 handler 持有）
     * @return 绑定成功返回 true；下标越界、接口不匹配或已 setup 返回 false
     */
    bool bind_interface(std::size_t index, std::shared_ptr<VirtualInterfaceHandler> handler) {
        if (index >= interface_handlers.size() || !handler || interface_valid) {
            return false;
        }
        const auto &expected = handle_device.interfaces[index];
        const auto &actual = handler->get_interface();
        if (&actual != &expected &&
            (actual.interface_class != expected.interface_class ||
             actual.interface_subclass != expected.interface_subclass ||
             actual.interface_protocol != expected.interface_protocol ||
             actual.endpoints != expected.endpoints)) {
            return false;
        }
        interface_handlers[index] = std::move(handler);
        return true;
    }

    /**
     * @brief 按接口对象绑定处理器（接口必须属于本设备）
     * @param interface 接口
     * @param handler 处理器
     * @return 绑定成功返回 true；接口不属于本设备或已 setup 返回 false
     */
    bool bind_interface(UsbInterface &interface, std::shared_ptr<VirtualInterfaceHandler> handler) {
        for (std::size_t index = 0; index < handle_device.interfaces.size(); ++index) {
            if (&handle_device.interfaces[index] == &interface) {
                return bind_interface(index, std::move(handler));
            }
        }
        return false;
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

    /**
     * @brief 设备描述符模型
     * @return 设备对象
     */
    [[nodiscard]] virtual const UsbDevice &device() const noexcept {
        return handle_device;
    }

    /**
     * @brief 接口处理器与接口定义是否匹配
     * @return 匹配返回 true
     */
    [[nodiscard]] virtual bool valid() const noexcept {
        return interface_valid;
    }

    /**
     * @brief 安装传输层/DCD 后端的就绪钩子
     * @param hooks 钩子集合
     */
    virtual void set_hooks(const DeviceHooks &hooks) noexcept;

    /**
     * @brief 设备字符串池
     * @return 字符串池
     */
    [[nodiscard]] virtual StringPool &get_string_pool() noexcept {
        return string_pool;
    }

    [[nodiscard]] virtual const StringPool &get_string_pool() const noexcept {
        return string_pool;
    }

    /**
     * @brief 设置 Microsoft OS 1.0 描述符
     * @param descriptor MS OS Compatible ID 配置
     */
    virtual void set_ms_os_descriptor(MsOsDescriptor descriptor);

    /**
     * @brief 登记一个操作系统专用描述符提供者
     *
     * 提供者接管自己的特殊字符串索引和厂商请求；DeviceHandler 按登记顺序询问，
     * 不再把 Windows 的行为写死在设备模型里。特殊字符串索引冲突在登记
     * 时直接拒绝。
     * @param provider 提供者；生命周期由设备 handler 持有
     * @return 成功返回空；冲突返回 OS_DESCRIPTOR_CONFLICT
     */
    [[nodiscard]] std::error_code add_os_descriptor_provider(std::shared_ptr<OsDescriptorProvider> provider);

    /**
     * @brief 查询设备级 handler 是否支持某项功能要求
     *
     * 功能通过 VirtualFunction::requires_feature() 声明依赖，builder 在
     * 绑定接口前询问这里；不支持时 build() 返回 DEVICE_FEATURE_UNSUPPORTED。
     * 基类实现支持 MS OS 描述符；自定义 handler 可以按自己的能力覆盖。
     * @param feature 能力
     * @return 支持返回 true
     */
    [[nodiscard]] virtual bool supports_feature(DeviceFeature feature) const;

    /**
     * @brief 通知设备类会话建立或断开
     * @param connected true 表示新会话建立
     */
    virtual void notify_connection(bool connected);

    /**
     * @brief 总线复位/断开
     *
     * 关闭所有端点并回到未配置状态。
     */
    virtual void bus_reset();

    /**
     * @brief 处理一笔控制传输
     * @param setup Setup 包
     * @param out_data OUT 数据阶段（没有则为空）
     * @param in_buffer IN 数据阶段的可写缓冲
     * @return 控制结果；标准请求由设备级 handler 处理
     */
    [[nodiscard]] virtual ControlResult control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                        std::span<std::uint8_t> in_buffer);

    /**
     * @brief 请求一笔 IN 数据
     * @param address 端点地址
     * @param buffer 调用方提供的可写缓冲
     * @return NoData / ZeroLength / Data(n)
     */
    [[nodiscard]] virtual InResult read_in(std::uint8_t address, std::span<std::uint8_t> buffer);

    /**
     * @brief 询问端点能否整笔接收指定长度的 OUT 数据
     *
     * 固定容量端点的环形缓冲/槽位只有在整笔放得下时才返回 true；false 时
     * 传输层挂起 URB，等价于 USB 2.0 §8.5.1 的 NAK（主机稍后重试）。
     * @param address 端点地址
     * @param length 本笔 OUT 的字节数
     * @return true 表示整笔可以接收
     */
    [[nodiscard]] virtual bool can_receive(std::uint8_t address, std::size_t length) const noexcept;

    /**
     * @brief 下一笔 OUT 传输还需要多少字节（可选）
     *
     * 设备类知道当前协议阶段的总长度时返回剩余字节数，传输层可以把下一笔
     * OUT 请求一次挂到该长度，减少按包拆分的固定开销（raw-gadget 尤其明显）。
     * 返回 0 表示没有提示，传输层按端点包长处理。本函数在 OUT 完成路径调用，
     * 必须快速返回且不得阻塞。
     * @param address OUT 端点地址
     * @return 剩余字节数；0 = 无提示
     */
    [[nodiscard]] virtual std::uint32_t next_out_transfer_length(std::uint8_t address) const;

    /**
     * @brief 交付一笔 OUT 数据
     * @param address 端点地址
     * @param data 数据；回调返回后调用方可以复用
     */
    virtual void write_out(std::uint8_t address, std::span<const std::uint8_t> data);

    /**
     * @brief 尝试为 IN 端点建立直接 I/O
     *
     * 在数据面调用方的服务线程调用。成功返回后，传输层会在 complete() 之前独占
     * 使用 source.memory，这期间不会再调用 on_in()；设备类必须保证内存在
     * complete() 前有效。complete() 的线程约定见 DirectIoSource。
     * @param address 端点地址
     * @param max_length 本次最多可发送的字节数
     * @param source 输出：直接源
     * @return true 表示 source 有效
     */
    virtual bool start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source);

    /**
     * @brief 尝试为 OUT 端点建立直接 I/O
     *
     * 在数据面调用方的服务线程调用。返回 true 后传输层可能跳过 can_receive() 直接
     * 把 sink.memory 挂到端点，因此实现必须在这里完成自己的背压判断。
     * @param address 端点地址
     * @param length 本次最多可接收的字节数
     * @param sink 输出：直接目标
     * @return true 表示 sink 有效
     */
    virtual bool start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink);

    /**
     * @brief 请求一帧等时 IN 数据
     * @param address 端点地址
     * @param buffer 可写缓冲
     * @param frame 帧信息
     * @return 有效字节数与包状态
     */
    [[nodiscard]] virtual IsoInResult read_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                                          const IsoFrameInfo &frame);

    /**
     * @brief 交付一帧等时 OUT 数据
     * @param address 端点地址
     * @param data 本帧数据
     * @param frame 帧信息
     * @return 本包状态（UrbStatusType，0 = 成功）
     */
    virtual std::uint32_t write_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                                        const IsoFrameInfo &frame);

    /**
     * @brief 查询端点等时服务的时长（软件节拍用）
     * @param address 端点地址
     * @param bytes 本次声明的数据量
     * @return 服务时长；没有对应端点时返回 0
     */
    [[nodiscard]] virtual std::chrono::microseconds iso_service_duration(std::uint8_t address,
                                                                std::size_t bytes) const;

    /**
     * @brief 查询端点 halt 状态
     *
     * halt 是端点自身状态（USB 2.0 §9.4.5），只在下一笔主机事务被观察；
     * 传输层在挂请求前查询即可。写入方（SET_FEATURE/CLEAR_FEATURE 与
     * report_endpoint_stall）必须与传输路径串行，不能从任意业务线程调用。
     * @param address 端点地址
     * @return 是否 halt
     */
    [[nodiscard]] virtual bool is_endpoint_halted(std::uint8_t address) const noexcept;

    /**
     * @brief 设备类报告端点传输阶段错误，请求 DeviceHandler STALL 该端点
     *
     * 端点 halt 状态归 DeviceHandler 所有。设备类只表达“这个端点所属的传输阶段失败”，
     * 由 DeviceHandler 校验归属后统一置 halt 并通知传输层；设备类不能直接改 halt 状态。
     * 典型用法是 BOT 1.0 §6.6.1/§6.7 的 Bulk-In/Bulk-Out STALL。
     * @param address 端点地址
     * @param owner 报告该错误的接口处理器
     * @return true 表示端点属于 owner 且已进入 halt
     */
    bool report_endpoint_stall(std::uint8_t address, VirtualInterfaceHandler *owner);

    /**
     * @brief 设备 recipient 的类/厂商请求扩展点
     *
     * 默认不处理，DeviceHandler 按 STALL 返回。需要设备级自定义协议时覆写。
     * @param setup Setup 包
     * @param out_data OUT 数据阶段
     * @param in_buffer IN 数据阶段缓冲
     * @param result 输出：处理结果
     * @return true 表示已处理
     */
    virtual bool on_device_request(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                   std::span<std::uint8_t> in_buffer, ControlResult &result) {
        (void) setup;
        (void) out_data;
        (void) in_buffer;
        (void) result;
        return false;
    }

    /**
     * @brief 当前配置下已启用的数据端点
     * @return 端点信息列表；未配置时为空
     */
    [[nodiscard]] std::span<const EndpointInfo> active_endpoints() const noexcept {
        return {endpoint_infos.data(), active_endpoint_count};
    }

    /**
     * @brief 当前配置值
     * @return 0 表示未配置
     */
    [[nodiscard]] std::uint8_t configuration() const noexcept {
        return current_configuration;
    }

    /**
     * @brief 取端点绑定的传输操作器
     *
     * EP0 或没有绑定操作器的端点使用内部通用操作器；URB 传输层按端点取
     * leaf 操作器后直接 alloc/读写，不再维护第二张端点操作器路由表。
     * @param address 端点地址
     * @return 传输操作器；端点地址非法时返回通用操作器
     */
    [[nodiscard]] TransferOperator *endpoint_transfer_operator(std::uint8_t address) noexcept;

    /**
     * @brief 查询接口的 iInterface 字符串索引
     *
     * 索引在 setup_interface_handlers() 时按 UsbInterface::interface_string 分配；
     * 同名接口复用同一个索引。
     * @param interface_number bInterfaceNumber
     * @return 字符串池索引（1..255）；没有接口名或接口不存在返回 0
     */
    [[nodiscard]] std::uint8_t interface_string_index(std::uint8_t interface_number) const noexcept {
        const auto *handler = interface_number_handlers[interface_number];
        return handler != nullptr ? handler->interface_string_index_ : std::uint8_t{0};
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
     * @brief 当前设备总线速度
     *
     * 接口 handler 计算端点事务间隔（bInterval 的编码随速度不同）等需要
     * 设备速度，而它们只持有 device_handler 指针，故在此暴露只读访问。
     * @return 设备描述符里的 UsbSpeed
     */
    [[nodiscard]] UsbSpeed get_speed() const {
        return static_cast<UsbSpeed>(handle_device.speed);
    }

    /**
     * @brief 完成接口 handler 的绑定初始化
     *
     * 对每个已绑定 handler 的接口依次：设置 device_handler/字符串池、
     * 按 UsbInterface::interface_string 登记设备字符串（同名复用索引、空串表示
     * 无 iInterface）、注册端点路由、调用 on_setup_interface_handlers。应在设备级
     * handler 创建、接口 handler 通过 bind_interface 绑定完成后、导出给服务器
     * （Server::add_device）之前调用。setup 之后 bind_interface() 会被拒绝
     * （端点路由表保存的是裸指针）；重复调用本身幂等，但只应在导出前完成。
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

    /**
     * @brief 端点地址 → 接口处理器
     *
     * 端点热路径 O(1) 查找；setup_interface_handlers 时登记。
     * @param ep_address 端点地址
     * @return 处理器；端点不存在返回 nullptr
     */
    [[nodiscard]] VirtualInterfaceHandler *handler_for_endpoint(std::uint8_t ep_address) const {
        const auto *slot = endpoint_bindings.at(ep_address);
        return slot != nullptr ? slot->handler : nullptr;
    }

    /**
     * @brief 接口号（bInterfaceNumber）→ 接口处理器
     *
     * 控制请求用，O(1) 查找；接口号不是数组下标，必须按 bInterfaceNumber 查。
     * @param interface_number 接口号
     * @return 处理器；接口不存在或未绑定返回 nullptr
     */
    [[nodiscard]] VirtualInterfaceHandler *handler_for_interface(std::uint8_t interface_number) const {
        return interface_number_handlers[interface_number];
    }

    virtual void request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status);

    virtual std::uint8_t request_get_configuration(std::uint32_t *p_status);

    virtual std::uint16_t request_get_status(std::uint32_t *p_status);
    virtual void request_set_address(std::uint16_t new_address, std::uint32_t *status);
    virtual void request_set_configuration(std::uint16_t configuration_value, std::uint32_t *p_status);
    /**
     * @brief 处理 SET_DESCRIPTOR（USB 2.0 §9.4.8，可选请求）
     * @param desc_type 描述符类型（wValue 高字节）
     * @param desc_index 描述符索引（wValue 低字节）
     * @param language_id 语言 ID（wIndex）
     * @param descriptor_length wLength
     * @param descriptor 数据阶段内容，只在回调期间有效
     * @param p_status 输出状态；默认实现置 EPIPE
     */
    virtual void request_set_descriptor(std::uint8_t desc_type, std::uint8_t desc_index, std::uint16_t language_id,
                                        std::uint16_t descriptor_length, std::span<const std::uint8_t> descriptor,
                                        std::uint32_t *p_status);

    virtual void request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status);

    /**
     * @brief 处理 SET_SEL（USB 3.0 §9.4.12），保存主机给出的 U1/U2 退出时延
     * @param exit_latencies 数据阶段的 6 字节（U1SEL、U1PEL、U2SEL、U2PEL，单位 μs），只在回调期间有效
     * @param w_value Setup 包的 wValue，规范要求必须为 0
     * @param w_index Setup 包的 wIndex，规范要求必须为 0
     * @param p_status 输出状态；非 SuperSpeed、参数非法或长度不是 6 时置 EPIPE
     */
    virtual void request_set_sel(std::span<const std::uint8_t> exit_latencies, std::uint16_t w_value,
                                 std::uint16_t w_index, std::uint32_t *p_status);

    /**
     * @brief 处理 SET_ISOCH_DELAY（USB 3.0 §9.4.11）
     * @param delay_ns 主机到设备的单向传输时延（ns，0..65535）
     * @param p_status 输出状态；非 SuperSpeed 时置 EPIPE
     */
    virtual void request_set_isoch_delay(std::uint16_t delay_ns, std::uint32_t *p_status);

public:
    /**
     * @brief 处理设备级 GET_DESCRIPTOR（枚举路径，不分配堆）
     *
     * 所有 copy_* 描述符方法遵循同一约定：把能放下的字节写进 out，返回
     * 完整描述符长度。主机只请求前 N 字节（典型是先读 9 字节配置头）时
     * out 很短，但返回值仍是完整长度，供调用方决定 DataIn 的实际长度。
     * @param type 描述符类型（wValue 高字节）
     * @param index 描述符索引（wValue 低字节）
     * @param out 输出缓冲（大小等于主机 wLength）
     * @param p_status 输出状态；不支持时置 EPIPE
     * @return 完整描述符长度
     */
    std::size_t copy_descriptor(std::uint8_t type, std::uint8_t index, std::span<std::uint8_t> out,
                                std::uint32_t *p_status) const;

    std::uint8_t request_get_interface(std::uint16_t intf, std::uint32_t *p_status);
    void request_set_interface(std::uint16_t alternate_setting, std::uint16_t intf, std::uint32_t *p_status);


public:
    [[nodiscard]] virtual std::size_t copy_device_descriptor(std::span<std::uint8_t> out) const;
    [[nodiscard]] virtual std::size_t copy_bos_descriptor(std::span<std::uint8_t> out,
                                                          std::uint32_t *p_status) const;
    [[nodiscard]] virtual std::size_t copy_configuration_descriptor(std::span<std::uint8_t> out) const;
    [[nodiscard]] virtual std::size_t copy_string_descriptor(std::uint8_t index, std::uint16_t language_id,
                                                             std::span<std::uint8_t> out,
                                                             std::uint32_t *p_status) const;

    /**
     * @brief 字符串描述符使用的 Language ID（USB 2.0 §9.6.7）
     *
     * 索引 0 的 GET_DESCRIPTOR(String) 返回该值，其他索引的请求只有 wIndex
     * 等于该值时才返回字符串。默认英语（0x0409），需要其他语言时覆盖。
     */
    [[nodiscard]] virtual std::uint16_t get_string_language_id() const {
        return 0x0409;
    }
    [[nodiscard]] virtual std::size_t copy_device_qualifier_descriptor(std::span<std::uint8_t> out,
                                                                       std::uint32_t *p_status) const;
    [[nodiscard]] virtual std::size_t copy_other_speed_descriptor(std::span<std::uint8_t> out,
                                                                  std::uint32_t *p_status) const;

    /**
     * @brief 处理主机请求的非标准描述符
     * @param type 描述符类型（wValue 高字节）
     * @param index 描述符索引（wValue 低字节）
     * @param out 输出缓冲
     * @param p_status 输出状态；不支持时置 EPIPE
     * @return 完整描述符长度；0 表示不支持
     */
    [[nodiscard]] virtual std::size_t copy_custom_descriptor(std::uint8_t type, std::uint8_t index,
                                                             std::span<std::uint8_t> out,
                                                             std::uint32_t *p_status) const;

    /**
     * @brief 写特殊字符串描述符（由操作系统描述符提供者接管）
     * @param index 字符串索引
     * @param out 输出缓冲
     * @return 完整长度；nullopt 表示没有提供者接管该索引
     */
    [[nodiscard]] std::optional<std::size_t> copy_special_string_descriptor(
            std::uint8_t index, std::span<std::uint8_t> out) const;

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

    /// 设备自己的字符串描述符表（索引分配器）。设备与所有接口 handler
    /// 共用这一张表
    StringPool string_pool;

    Version usb_version;

    /// 传输层/DCD 后端的就绪钩子（端点语义）
    DeviceHooks hooks{};
    /// 操作系统专用描述符提供者（MS OS 只是其中一个），按登记顺序询问
    std::vector<std::shared_ptr<OsDescriptorProvider>> os_descriptor_providers;
    /// MS OS 提供者的当前位置；set_ms_os_descriptor 重复调用时原位替换
    std::shared_ptr<MsOsDescriptorProvider> ms_os_provider;

    /// 设备 GET_STATUS 状态字（bit0 self-powered、bit1 remote wakeup、
    /// bit2 U1 Enable、bit3 U2 Enable、bit4 LTM Enable，USB 3.0 §9.4.5
    /// Figure 9-5）。标准请求在会话接收线程处理，状态只在控制路径读写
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

public:
    void notify_in_ready(std::uint8_t address);
    void notify_out_ready(std::uint8_t address);
    void notify_control_ready();

private:
    /// 校验接口号唯一且范围合法；装配阶段调用
    [[nodiscard]] std::error_code validate_interface_numbers() const;
    /// 把接口名字符串登记进设备字符串池，并写入 handler 的运行时索引
    [[nodiscard]] std::error_code register_interface_strings(std::size_t index, const UsbInterface &intf,
                                                             VirtualInterfaceHandler *handler);
    /// 选择接口的传输操作器并登记接口下所有端点的路由
    [[nodiscard]] std::error_code register_interface_endpoints(std::size_t index, const UsbInterface &intf,
                                                               VirtualInterfaceHandler *handler);
    /**
     * @brief 处理标准请求
     *
     * 按 StandardRequest 和 recipient 路由到设备级 typed 方法或接口 handler
     * 的类型化标准请求钩子；未支持的请求回 STALL。
     */
    ControlResult control_standard(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                   std::span<std::uint8_t> in_buffer);

    /**
     * @brief 处理类/厂商请求
     *
     * 接口/端点请求交给对应 handler；设备级厂商请求先询问 OS 描述符提供者，
     * 再询问 on_device_request 钩子。
     */
    ControlResult control_class_or_vendor(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                          std::span<std::uint8_t> in_buffer, std::uint8_t type,
                                          std::uint8_t recipient);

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
    EndpointInfo *find_endpoint(std::uint8_t address) noexcept;
    /// 端点地址对应的接口处理器；地址未登记返回 nullptr。
    /// 端点表在 setup 阶段建好，热路径一次下标访问，不暴露给传输层
    [[nodiscard]] VirtualInterfaceHandler *endpoint_handler(std::uint8_t address) noexcept;
    [[nodiscard]] const VirtualInterfaceHandler *endpoint_handler(std::uint8_t address) const noexcept;

    /**
     * @brief 数据面快查：端点当前已启用且登记了处理器
     *
     * 端点数据面每笔传输都要查一次。这里把地址校验、启用状态和处理器查询
     * 合成一次下标访问，避免在 read_in 等热路径里再调用 find_endpoint /
     * endpoint_handler 带来的跨库调用开销。
     * @param address 端点地址
     * @return 处理器；端点未启用或未登记返回 nullptr
     */
    [[nodiscard]] VirtualInterfaceHandler *active_endpoint_handler(std::uint8_t address) const noexcept {
        if (!valid_endpoint_address(address)) {
            return nullptr;
        }
        const auto slot = endpoint_slot(address);
        const auto index = endpoint_index[slot];
        if (index == 0 || index > active_endpoint_count) {
            return nullptr;
        }
        return endpoint_bindings.slots()[slot].handler;
    }

    /**
     * @brief 数据面快查：端点已启用、登记了处理器且未 halt
     *
     * halt 的端点不能从设备类取数据（USB 2.0 §9.4.5），传输层看到 halt 要回
     * STALL；这里直接返回 nullptr 表示本次没有可服务的数据。
     * @param address 端点地址
     * @return 处理器；端点未启用、未登记或已 halt 返回 nullptr
     */
    [[nodiscard]] VirtualInterfaceHandler *serviceable_endpoint_handler(std::uint8_t address) const noexcept {
        auto *handler = active_endpoint_handler(address);
        // 地址已由 active_endpoint_handler 校验
        if (handler != nullptr && halted_state[endpoint_slot(address)]) {
            return nullptr;
        }
        return handler;
    }
    /// 按指定速度生成配置描述符；other_speed 请求用 Full 速度生成
    [[nodiscard]] std::size_t copy_configuration_descriptor_for_speed(std::span<std::uint8_t> out,
                                                                      UsbSpeed speed) const;
    void rebuild_endpoint_index() noexcept;
    void disable_all_endpoints();
    bool enable_interface_endpoints(std::uint8_t interface_number, std::uint8_t alternate_setting);
    void disable_interface_endpoints(std::uint8_t interface_number);
    bool apply_configuration(std::uint8_t configuration);
    bool apply_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting);
    void set_endpoint_halted_state(std::uint8_t address, bool halted_state);
    /// 每个接口的处理器，下标与 handle_device.interfaces 对齐；持有所有权
    std::vector<std::shared_ptr<VirtualInterfaceHandler>> interface_handlers;
    /// 接口 handler 没有提供操作器时，DeviceHandler 为每个接口创建的默认操作器。
    /// 按接口独立，避免所有端点共享一个传输池
    std::vector<std::unique_ptr<GenericTransferOperator>> default_interface_operators;
    /// 端点绑定：处理和操作器放在同一张表中，装配阶段一次写入
    struct EndpointBinding {
        VirtualInterfaceHandler *handler = nullptr;
        TransferOperator *op = nullptr;
    };
    /// 端点地址 → 处理状态（setup 阶段登记，端点热路径直接下标访问）
    EndpointArray<EndpointBinding> endpoint_bindings;
    /// EP0 或未绑定端点的通用操作器
    GenericTransferOperator control_operator;
    /// 接口号 → 处理器（标准请求按 wIndex 路由）
    std::array<VirtualInterfaceHandler *, 256> interface_number_handlers{};

    /// 已登记的功能接口组。IAD 只在设备装配阶段登记，属于初始化分配，
    /// 数量没有规范上限，用 SmallVector 避免人为容量限制（常见 1–4 个内联）
    SmallVector<InterfaceAssociation, 4> interface_associations;

    /// 当前已启用的端点
    std::array<EndpointInfo, EndpointArray<bool>::capacity> endpoint_infos{};
    std::size_t active_endpoint_count = 0;
    /// 端点地址 → endpoint_infos 下标 + 1（0 = 不存在）
    std::array<std::uint8_t, EndpointArray<bool>::capacity> endpoint_index{};
    /// 端点 halt 状态，按 endpoint_slot 索引
    std::array<bool, EndpointArray<bool>::capacity> halted_state{};

    std::uint8_t address = 0;
    bool interface_valid = false;

    /// 设备描述符模型（生命周期由装配方保证）
    UsbDevice &handle_device;
};
} // namespace usbipdcpp::device
