// [CTRL] 等调试日志默认编译期裁掉（TRACE 级别）：排查客户端初始化流程时定义
// USBIPDCPP_STRACE 保留
#ifndef USBIPDCPP_STRACE
    #undef SPDLOG_ACTIVE_LEVEL
    #define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_INFO
#endif

#include "usbipdcpp/device/DeviceHandler.h"

#include <array>
#include <cstring>

#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/utils/utils.h"
#include "DeviceHandlerInternal.h"

namespace usbipdcpp::device {

using namespace usbipdcpp;
using namespace detail;


std::error_code DeviceHandler::validate_interface_numbers() const {
    // 接口号必须唯一：重复会让 interface_number_handlers 静默覆盖，
    // 并生成重复 bInterfaceNumber 的非法配置描述符。低层创建路径
    // （UsbDevice::make + with_handler）需要先调用 assign_interface_numbers()
    std::array<bool, 256> seen{};
    for (std::size_t index = 0; index < handle_device.interfaces.size(); ++index) {
        const auto number = handle_device.interfaces[index].interface_number;
        if (seen[number]) {
            SPDLOG_ERROR("接口号 {} 重复（接口下标 {}）：多接口虚拟设备请先调用 assign_interface_numbers()",
                         number, index);
            return make_error_code(ErrorType::INTERFACE_NUMBER_CONFLICT);
        }
        seen[number] = true;
    }
    return {};
}

std::error_code DeviceHandler::register_interface_strings(std::size_t index, const UsbInterface &intf,
                                                          VirtualInterfaceHandler *handler) {
    // 接口名来自接口模型（UsbInterface::interface_string）：同名复用索引，
    // 空串表示没有 iInterface。字符串池指针先交给 handler，on_setup 里登记
    // 类特定额外字符串（如 ECM 的 MAC）时可用
    handler->string_pool = &string_pool;
    handler->interface_string_index_ = 0;
    if (!intf.interface_string.empty()) {
        auto string_index = string_pool.try_intern_string(intf.interface_string);
        if (!string_index) {
            SPDLOG_ERROR("接口 {} 的接口名字符串登记失败：字符串池已满", index);
            return make_error_code(ErrorType::STRING_POOL_FULL);
        }
        handler->interface_string_index_ = *string_index;
    }
    return {};
}

std::error_code DeviceHandler::register_interface_endpoints(std::size_t index, const UsbInterface &intf,
                                                            VirtualInterfaceHandler *handler) {
    // URB 传输桥才需要端点操作器；DCD 直接走端点回调，不创建操作器，
    // 避免 MCU 为用不到的传输池付出内存
    TransferOperator *endpoint_operator = nullptr;
    if (hooks.needs_transfer_operators) {
        endpoint_operator = handler->get_transfer_operator();
        if (endpoint_operator == nullptr) {
            if (default_interface_operators.size() != interface_handlers.size()) {
                default_interface_operators.resize(interface_handlers.size());
            }
            if (!default_interface_operators[index]) {
                default_interface_operators[index] = std::make_unique<GenericTransferOperator>();
            }
            endpoint_operator = default_interface_operators[index].get();
        }
    }
    for (const auto &alt_eps: intf.endpoints) {
        for (const auto &ep: alt_eps) {
            auto *slot = endpoint_bindings.at(ep.address);
            if (slot == nullptr) {
                SPDLOG_ERROR("端点地址 0x{:02x} 非法", ep.address);
                return make_error_code(ErrorType::INVALID_ARG);
            }
            // 同一地址只能有一个归属：不同接口声明同一端点时无法决定
            // 数据面路由给谁，必须在装配阶段拒绝（同接口不同 alt 复用
            // 同一地址是合法的，handler 相同）
            if (slot->handler != nullptr && slot->handler != handler) {
                SPDLOG_ERROR("端点 0x{:02x} 被多个接口 handler 占用", ep.address);
                return make_error_code(ErrorType::ENDPOINT_CONFLICT);
            }
            slot->handler = handler;
            slot->op = endpoint_operator;
        }
    }
    return {};
}

std::error_code DeviceHandler::setup_interface_handlers() {
    // 重新装配失败时设备不能保留上一轮的“有效”状态
    interface_valid = false;
    // handler 数量必须与接口数量一致，否则配置描述符与端点路由会错位
    if (interface_handlers.size() != handle_device.interfaces.size()) {
        SPDLOG_ERROR("接口 handler 数量 {} 与接口数量 {} 不一致", interface_handlers.size(),
                     handle_device.interfaces.size());
        return make_error_code(ErrorType::INVALID_ARG);
    }
    if (auto ec = validate_interface_numbers()) {
        return ec;
    }

    // 建立端点/接口号 → handler 的直接索引表。端点数据面由本 handler
    // 直接分发给 VirtualInterfaceHandler，不再经过接口级 TransferOperator。
    endpoint_bindings = EndpointArray<EndpointBinding>{};
    interface_number_handlers.fill(nullptr);
    for (std::size_t index = 0; index < interface_handlers.size(); ++index) {
        auto &intf = handle_device.interfaces[index];
        auto *virtual_handler = interface_handlers[index].get();
        if (!virtual_handler) {
            SPDLOG_ERROR("接口 {} 没有绑定 handler", index);
            return make_error_code(ErrorType::INVALID_ARG);
        }
        virtual_handler->set_device_handler(static_cast<DeviceHandler *>(this));
        virtual_handler->set_interface_number(intf.interface_number);
        if (auto ec = register_interface_strings(index, intf, virtual_handler)) {
            return ec;
        }
        if (auto ec = register_interface_endpoints(index, intf, virtual_handler)) {
            return ec;
        }
        interface_number_handlers[intf.interface_number] = virtual_handler;
        if (auto ec = virtual_handler->on_setup_interface_handlers()) {
            return ec;
        }
    }
    // 设备类要求的 MS OS 描述符（如 RNDIS 的 Compatible ID）在装配阶段自动
    // 启用；调用方之后仍可显式覆盖
    if (!ms_os_provider) {
        for (const auto &slot: interface_handlers) {
            if (auto descriptor = slot->required_ms_os_descriptor()) {
                set_ms_os_descriptor(std::move(*descriptor));
                break;
            }
        }
    }
    interface_valid = true;
    return {};
}

std::error_code DeviceHandler::add_interface_association(std::uint8_t first_interface_number,
                                                                 IadDesc descriptor) {
    // IAD 是固定 8 字节描述符，覆盖至少一个接口；数量为 0 或长度不对说明
    // 调用方传入了非 IadDesc::make 构造的脏数据
    if (descriptor.bLength != 8 || descriptor.bInterfaceCount == 0) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    const auto first = static_cast<std::uint16_t>(first_interface_number);
    const auto last = first + descriptor.bInterfaceCount - 1;
    if (last > 0xFF) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    // 覆盖范围内每个接口号都必须真实存在：IAD 指向不存在的接口，主机
    // 驱动会按错误的接口组绑定
    for (std::uint16_t number = first; number <= last; ++number) {
        if (!find_interface_by_number(number)) {
            return make_error_code(ErrorType::INVALID_ARG);
        }
    }
    for (const auto &assoc: interface_associations) {
        const auto assoc_first = static_cast<std::uint16_t>(assoc.first_interface_number);
        const auto assoc_last = assoc_first + assoc.descriptor.bInterfaceCount - 1;
        if (first <= assoc_last && assoc_first <= last) {
            return make_error_code(ErrorType::INTERFACE_ASSOCIATION_CONFLICT);
        }
    }
    interface_associations.push_back(InterfaceAssociation{first_interface_number, descriptor});
    return {};
}

std::optional<IadDesc> DeviceHandler::get_interface_association(
        std::uint8_t first_interface_number) const {
    for (const auto &assoc: interface_associations) {
        if (assoc.first_interface_number != first_interface_number) {
            continue;
        }
        auto iad = assoc.descriptor;
        iad.bFirstInterface = first_interface_number;
        // iFunction 未显式指定时取功能首个接口的 iInterface：UVC/UAC
        // 规范要求两者一致，而字符串索引要到 setup_interface_handlers
        // 才分配，所以在这里（生成描述符时）现取
        if (iad.iFunction == 0) {
            iad.iFunction = interface_string_index(first_interface_number);
        }
        return iad;
    }
    return std::nullopt;
}

void DeviceHandler::change_device_ep0_max_size_by_speed() {
    auto speed = static_cast<UsbSpeed>(handle_device.speed);
    switch (speed) {
        case UsbSpeed::Unknown: {
            SPDLOG_WARN("Unknown device speed");
            [[fallthrough]];
        }
        case UsbSpeed::Low: {
            handle_device.ep0_in.max_packet_size = 8;
            handle_device.ep0_out.max_packet_size = 8;
            break;
        }
        case UsbSpeed::Full:
        case UsbSpeed::High:
        case UsbSpeed::Wireless:
            handle_device.ep0_in.max_packet_size = 64;
            handle_device.ep0_out.max_packet_size = 64;
            break;
        case UsbSpeed::Super:
        case UsbSpeed::SuperPlus: {
            // USB 3.x 的 EP0 最大包固定 512 字节。设备描述符的
            // bMaxPacketSize0 字段对 SuperSpeed 用指数编码（9），见
            // get_device_descriptor；这里存实际字节数供内部使用
            handle_device.ep0_in.max_packet_size = 512;
            handle_device.ep0_out.max_packet_size = 512;
            break;
        }
        default: {
            SPDLOG_WARN("invalid speed value");
            break;
        }
    }
}


// ====================  设备级接口 ====================

void DeviceHandler::set_hooks(const DeviceHooks &value) noexcept {
    hooks = value;
}

void DeviceHandler::notify_in_ready(std::uint8_t address) {
    if (hooks.in_ready != nullptr) {
        hooks.in_ready(hooks.context, address);
    }
}

void DeviceHandler::notify_out_ready(std::uint8_t address) {
    if (hooks.out_ready != nullptr) {
        hooks.out_ready(hooks.context, address);
    }
}

void DeviceHandler::notify_control_ready() {
    if (hooks.control_ready != nullptr) {
        hooks.control_ready(hooks.context);
    }
}

std::error_code DeviceHandler::add_os_descriptor_provider(
        std::shared_ptr<OsDescriptorProvider> provider) {
    if (!provider) {
        return make_error_code(ErrorType::INVALID_ARG);
    }
    for (const auto &existing: os_descriptor_providers) {
        if (existing.get() == provider.get()) {
            return {};
        }
        // 特殊字符串索引是 8 位空间，可以完整检查冲突；厂商请求只能按
        // 实际到达的 Setup 包匹配，登记时无法枚举，按登记顺序优先
        for (std::uint16_t index = 0; index <= 0xFF; ++index) {
            const auto value = static_cast<std::uint8_t>(index);
            if (existing->claims_special_string(value) && provider->claims_special_string(value)) {
                return make_error_code(ErrorType::OS_DESCRIPTOR_CONFLICT);
            }
        }
    }
    os_descriptor_providers.push_back(std::move(provider));
    return {};
}

void DeviceHandler::set_ms_os_descriptor(MsOsDescriptor descriptor) {
    auto provider = std::make_shared<MsOsDescriptorProvider>(std::move(descriptor));
    if (ms_os_provider) {
        const auto it = std::find(os_descriptor_providers.begin(), os_descriptor_providers.end(), ms_os_provider);
        if (it != os_descriptor_providers.end()) {
            *it = provider;
        }
        else {
            os_descriptor_providers.push_back(provider);
        }
    }
    else if (auto ec = add_os_descriptor_provider(provider)) {
        // setter 没有错误返回；冲突说明另一个 OS 提供者占用了 0xEE，
        // 此时保留原提供者，不能让 MS OS 覆盖别人的探测串
        SPDLOG_ERROR("MS OS 描述符登记失败：{}", ec.message());
        return;
    }
    ms_os_provider = std::move(provider);
}

bool DeviceHandler::supports_feature(DeviceFeature feature) const {
    // 基类持有 MS OS 描述符槽，任何派生 handler 都能通过 set_ms_os_descriptor
    // 启用它；其他能力默认不支持，由具体 handler 覆盖
    return feature == DeviceFeature::MsOsDescriptors;
}

void DeviceHandler::notify_connection(bool connected) {
    for (const auto &handler_slot: interface_handlers) {
        auto *handler = handler_slot.get();
        if (handler == nullptr) {
            continue;
        }
        if (connected) {
            handler->on_connection();
        }
        else {
            handler->on_disconnection();
        }
    }
}

void DeviceHandler::bus_reset() {
    disable_all_endpoints();
    current_configuration = 0;
    for (auto &intf: handle_device.interfaces) {
        intf.current_altsetting = 0;
    }
    address = 0;
    device_status &= static_cast<std::uint16_t>(
            ~(DEVICE_STATUS_U1_ENABLE | DEVICE_STATUS_U2_ENABLE | DEVICE_STATUS_LTM_ENABLE));
    for (const auto &handler_slot: interface_handlers) {
        auto *handler = handler_slot.get();
        if (handler != nullptr) {
            handler->on_configuration(0);
        }
    }
    if (hooks.bus_reset != nullptr) {
        hooks.bus_reset(hooks.context);
    }
}

EndpointInfo *DeviceHandler::find_endpoint(std::uint8_t address) noexcept {
    if (!valid_endpoint_address(address)) {
        return nullptr;
    }
    // endpoint_index 存的是 1-based 下标，0 表示该地址当前没有端点（配置/alt
    // 切换后端点集合会变，索引表在 enable/disable 时同步维护）
    const auto slot = endpoint_slot(address);
    const auto index = endpoint_index[slot];
    if (index == 0 || index > active_endpoint_count) {
        return nullptr;
    }
    return &endpoint_infos[index - 1];
}

VirtualInterfaceHandler *DeviceHandler::endpoint_handler(std::uint8_t address) noexcept {
    // at() 负责地址校验；operator[] 是不校验的热路径入口，不在这里用
    auto *slot = endpoint_bindings.at(address);
    return slot != nullptr ? slot->handler : nullptr;
}

const VirtualInterfaceHandler *DeviceHandler::endpoint_handler(std::uint8_t address) const noexcept {
    const auto *slot = endpoint_bindings.at(address);
    return slot != nullptr ? slot->handler : nullptr;
}

TransferOperator *DeviceHandler::endpoint_transfer_operator(std::uint8_t address) noexcept {
    if (valid_endpoint_address(address)) {
        if (auto *op = endpoint_bindings[address].op; op != nullptr) {
            return op;
        }
    }
    return &control_operator;
}

void DeviceHandler::rebuild_endpoint_index() noexcept {
    // disable_interface_endpoints 会把数组前移压实，地址索引必须整体重建
    endpoint_index.fill(0);
    for (std::size_t i = 0; i < active_endpoint_count; ++i) {
        const auto address = endpoint_infos[i].endpoint.address;
        if (valid_endpoint_address(address)) {
            endpoint_index[endpoint_slot(address)] = static_cast<std::uint8_t>(i + 1);
        }
    }
}

void DeviceHandler::disable_all_endpoints() {
    // 每个端点都要通知 handler 和传输层（停止已排期的 URB/清理硬件状态），
    // 然后清空路由表和 halt 状态
    for (std::size_t i = 0; i < active_endpoint_count; ++i) {
        auto &info = endpoint_infos[i];
        if (auto *handler = endpoint_handler(info.endpoint.address)) {
            handler->on_endpoint_disable(info);
        }
        if (hooks.endpoint_disabled != nullptr) {
            hooks.endpoint_disabled(hooks.context, info);
        }
    }
    active_endpoint_count = 0;
    endpoint_index.fill(0);
    halted_state.fill(false);
}

bool DeviceHandler::enable_interface_endpoints(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    auto *interface = find_interface_by_number(interface_number);
    if (interface == nullptr) {
        return false;
    }
    // 无端点接口只有 alt 0 合法；有端点的接口按 endpoints 下标选 alt
    if (interface->endpoints.empty()) {
        return alternate_setting == 0;
    }
    if (alternate_setting >= interface->endpoints.size()) {
        return false;
    }

    auto *handler = handler_for_interface(interface_number);
    if (handler == nullptr) {
        return false;
    }

    // 逐个端点建立路由：地址非法、同一地址已被占用、路由表容量不足都视为
    // 失败。失败前已经启用的端点由调用方统一回滚（disable_all_endpoints）
    for (const auto &endpoint: interface->endpoints[alternate_setting]) {
        if (!valid_endpoint_address(endpoint.address)) {
            return false;
        }
        const auto slot = endpoint_slot(endpoint.address);
        if (endpoint_index[slot] != 0) {
            return false;
        }
        if (active_endpoint_count >= endpoint_infos.size()) {
            return false;
        }
        EndpointInfo info{
                .endpoint = endpoint,
                .interface_number = interface_number,
                .alternate_setting = alternate_setting,
        };
        endpoint_infos[active_endpoint_count] = info;
        endpoint_index[slot] = static_cast<std::uint8_t>(active_endpoint_count + 1);
        ++active_endpoint_count;
        halted_state[slot] = false;
        handler->on_endpoint_enable(endpoint_infos[active_endpoint_count - 1]);
        if (hooks.endpoint_enabled != nullptr) {
            hooks.endpoint_enabled(hooks.context, endpoint_infos[active_endpoint_count - 1]);
        }
    }
    return true;
}

void DeviceHandler::disable_interface_endpoints(std::uint8_t interface_number) {
    // 用读写双指针压实数组：保留其他接口的端点，顺序不变
    std::size_t write = 0;
    for (std::size_t read = 0; read < active_endpoint_count; ++read) {
        auto &info = endpoint_infos[read];
        if (info.interface_number == interface_number) {
            if (auto *handler = endpoint_handler(info.endpoint.address)) {
                handler->on_endpoint_disable(info);
            }
            if (hooks.endpoint_disabled != nullptr) {
                hooks.endpoint_disabled(hooks.context, info);
            }
            if (valid_endpoint_address(info.endpoint.address)) {
                halted_state[endpoint_slot(info.endpoint.address)] = false;
            }
            continue;
        }
        if (write != read) {
            endpoint_infos[write] = info;
        }
        ++write;
    }
    active_endpoint_count = write;
    rebuild_endpoint_index();
}

bool DeviceHandler::apply_configuration(std::uint8_t configuration) {
    // 不支持的配置值必须在校验阶段拒绝，不能先拆掉当前配置（USB 2.0 §9.4.7：
    // 应答 Request Error 时设备状态保持不变）
    if (configuration != 0 && configuration != handle_device.configuration_value) {
        return false;
    }
    // SET_CONFIGURATION 会先拆掉现有配置再建新配置：端点全停、接口回 alt 0
    disable_all_endpoints();
    current_configuration = 0;
    for (auto &intf: handle_device.interfaces) {
        intf.current_altsetting = 0;
    }

    // 配置 0 = 未配置状态（USB 2.0 §9.4.7），所有接口回 alt 0、端点都不存在
    if (configuration == 0) {
        for (const auto &handler_slot: interface_handlers) {
            auto *handler = handler_slot.get();
            if (handler != nullptr) {
                handler->on_configuration(0);
            }
        }
        return true;
    }

    for (auto &intf: handle_device.interfaces) {
        // 配置/切换配置会把接口复位到 alt 0（USB 2.0 §9.1.1.5）
        if (!enable_interface_endpoints(intf.interface_number, 0)) {
            // 任何接口装配失败就整体回滚，不能留下半配置的设备
            disable_all_endpoints();
            return false;
        }
    }

    current_configuration = configuration;
    for (const auto &handler_slot: interface_handlers) {
        auto *handler = handler_slot.get();
        if (handler != nullptr) {
            handler->on_configuration(configuration);
        }
    }
    return true;
}

bool DeviceHandler::apply_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    if (current_configuration == 0) {
        // SET_INTERFACE 只在 Configured 状态有效（USB 2.0 §9.4.10）
        return false;
    }
    auto *handler = handler_for_interface(interface_number);
    if (handler == nullptr) {
        return false;
    }
    auto *interface = find_interface_by_number(interface_number);
    if (interface == nullptr) {
        return false;
    }

    const auto old_alt = interface->current_altsetting;
    if (old_alt == alternate_setting) {
        // 重复设置同一 alt 是合法的：按规范仍要复位该接口的端点（toggle 等
        // 由后端处理），所以先全停再重建
        disable_interface_endpoints(interface_number);
        if (!enable_interface_endpoints(interface_number, alternate_setting)) {
            return false;
        }
    }
    else {
        // 新 alt 装配失败时回滚到旧 alt，保证设备仍处于主机认为的状态
        disable_interface_endpoints(interface_number);
        if (!enable_interface_endpoints(interface_number, alternate_setting)) {
            disable_interface_endpoints(interface_number);
            (void) enable_interface_endpoints(interface_number, old_alt);
            return false;
        }
        interface->current_altsetting = alternate_setting;
    }

    handler->on_alt_setting(interface_number, alternate_setting);
    return true;
}

void DeviceHandler::set_endpoint_halted_state(std::uint8_t address, bool value) {
    // ENDPOINT_HALT 是每个端点独立的状态（USB 2.0 §9.4.5）：CLEAR_FEATURE
    // 清 halt 时 handler 还要重置数据 toggle 等内部状态
    if (!valid_endpoint_address(address)) {
        return;
    }
    const auto slot = endpoint_slot(address);
    halted_state[slot] = value;
    if (auto *endpoint = find_endpoint(address)) {
        if (auto *handler = endpoint_handler(address)) {
            handler->on_endpoint_halt(*endpoint, value);
        }
    }
}

bool DeviceHandler::is_endpoint_halted(std::uint8_t address) const noexcept {
    if (!valid_endpoint_address(address)) {
        return false;
    }
    return halted_state[endpoint_slot(address)];
}

bool DeviceHandler::report_endpoint_stall(std::uint8_t address, VirtualInterfaceHandler *owner) {
    if (owner == nullptr || !valid_endpoint_address(address)) {
        return false;
    }
    auto *endpoint = find_endpoint(address);
    // 设备类只能 STALL 自己接口声明的端点，防止误伤其他功能
    if (endpoint == nullptr || endpoint_handler(address) != owner) {
        SPDLOG_WARN("接口处理器无权 STALL 端点 0x{:02x}", address);
        return false;
    }
    set_endpoint_halted_state(address, true);
    // 叫醒传输层：已挂起/在途的 URB 要按 STALL 结束，而不是继续等数据
    if ((address & 0x80) != 0) {
        notify_in_ready(address);
    }
    else {
        notify_out_ready(address);
    }
    return true;
}

InResult DeviceHandler::read_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    // halt 的端点不服务数据：传输层看到 is_endpoint_halted 会回 STALL，这里
    // 只兜底返回 NAK，绝不能再向 handler 取数据（会破坏 halt 语义）
    auto *handler = serviceable_endpoint_handler(address);
    if (handler == nullptr) {
        return InResult::no_data();
    }
    auto result = handler->on_in(address, buffer);
    // handler 报告的长度不能超过调用方给的缓冲区，否则传输层会越界拷贝
    if (result.status == InStatus::Data && result.length > buffer.size()) {
        return InResult::no_data();
    }
    return result;
}

bool DeviceHandler::can_receive(std::uint8_t address, std::size_t length) const noexcept {
    const auto *handler = serviceable_endpoint_handler(address);
    return handler != nullptr && handler->can_receive(address, length);
}

std::uint32_t DeviceHandler::next_out_transfer_length(std::uint8_t address) const {
    const auto *handler = serviceable_endpoint_handler(address);
    return handler != nullptr ? handler->next_out_transfer_length(address) : 0;
}

void DeviceHandler::write_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    auto *handler = active_endpoint_handler(address);
    if (handler == nullptr) {
        return;
    }
    handler->on_out(address, data);
}

bool DeviceHandler::start_direct_in(std::uint8_t address, std::size_t max_length, DirectIoSource &source) {
    auto *handler = serviceable_endpoint_handler(address);
    if (handler == nullptr) {
        return false;
    }
    return handler->start_direct_in(address, max_length, source);
}

bool DeviceHandler::start_direct_out(std::uint8_t address, std::size_t length, DirectIoSink &sink) {
    auto *handler = serviceable_endpoint_handler(address);
    if (handler == nullptr) {
        return false;
    }
    return handler->start_direct_out(address, length, sink);
}

IsoInResult DeviceHandler::read_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                                              const IsoFrameInfo &frame) {
    auto *handler = active_endpoint_handler(address);
    if (handler == nullptr) {
        return {};
    }
    auto result = handler->on_iso_in(address, buffer, frame);
    // 等时包超长按 USB 语义回 overrun，而不是把长度截断后当成功（主机
    // 驱动会按实际长度收数据，静默截断会造成音频/视频花屏）
    if (result.length > buffer.size()) {
        result.length = buffer.size();
        result.status = static_cast<std::uint32_t>(UrbStatusType::StatusEEOVERFLOW);
    }
    return result;
}

std::chrono::microseconds DeviceHandler::iso_service_duration(std::uint8_t address,
                                                                    std::size_t bytes) const {
    const auto *handler = active_endpoint_handler(address);
    return handler != nullptr ? handler->iso_service_duration(address, bytes) : std::chrono::microseconds{};
}

std::uint32_t DeviceHandler::write_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                                           const IsoFrameInfo &frame) {
    auto *handler = active_endpoint_handler(address);
    if (handler == nullptr) {
        return 0;
    }
    return handler->on_iso_out(address, data, frame);
}


} // namespace usbipdcpp::device
