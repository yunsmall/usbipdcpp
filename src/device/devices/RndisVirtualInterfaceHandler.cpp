#include "usbipdcpp/device/devices/RndisVirtualInterfaceHandler.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <type_traits>
#include <utility>

#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/CdcAcmConstants.h"
#include "usbipdcpp/device/UsbClassConstants.h"

namespace usbipdcpp::device {

using namespace usbipdcpp::device;

// 设备在 INITIALIZE_CMPLT 里通告 MaxTransferSize=RNDIS_MAX_TRANSFER_SIZE
// （[MS-RNDIS] §2.2.9），零堆构建的 OUT 重组缓冲必须至少容纳一条通告大小
// 的消息，否则合规主机的消息也会被丢掉
static_assert(!config::device_runtime_no_heap || config::out_message_bytes >= RNDIS_MAX_TRANSFER_SIZE,
              "runtime-no-heap profile requires USBIPDCPP_OUT_MESSAGE_BYTES >= RNDIS_MAX_TRANSFER_SIZE");

namespace {

/// 把帧数据装进消息容器：零堆的 FixedVector 用 try_assign，普通构建用 assign
template<typename Container>
bool assign_frame(Container &container, std::span<const std::uint8_t> data) {
    return try_assign_bytes(container, data.begin(), data.end());
}

template<typename T>
bool copy_message(std::span<const std::uint8_t> data, std::size_t offset, T &out) {
    if (offset + sizeof(T) > data.size()) {
        return false;
    }
    // 入站 RNDIS 消息是紧贴缓冲的字节序列，直接 reinterpret_cast 访问 packed
    // 成员会触发 UBSan 的 misaligned 报告；memcpy 到对齐的本地对象再访问字段
    std::memcpy(&out, data.data() + offset, sizeof(T));
    return true;
}

/// RNDIS 控制响应容器：零堆构建固定容量，普通构建动态增长
using RndisControlResponse = typename MessageQueue<config::in_message_slots, config::in_message_bytes>::Message;

/// 追加原始字节（MAC 地址等非标量字段）
template<typename Container>
bool append_raw(Container &container, std::span<const std::uint8_t> data) {
    if (data.size() > container_capacity_limit<Container>() - container.size()) {
        return false;
    }
    const auto offset = container.size();
    container.resize(offset + data.size());
    std::memcpy(container.data() + offset, data.data(), data.size());
    return true;
}

RndisControlResponse make_indicate(RndisStatus status) {
    RndisControlResponse response;
    RndisIndicateStatusMsg{rndis_msg(RndisMessageType::Indicate), 20, rndis_status(status), 0, 0}
            .append_to(response);
    return response;
}

/// 把一条 RNDIS_MSG_PACKET 写进队列槽位：44 字节头 + 帧 + 可选尾填充
void write_packet_message(std::span<std::uint8_t> out, const std::uint8_t *data, std::size_t size, bool pad) {
    // [MS-RNDIS] §2.2.14：设备方向固定头 44 字节（10 个 4 字节字段 + 8 字节
    // Reserved）；DataOffset 从 DataOffset 字段起算（消息偏移 8），8+36=44
    // 是数据起点。MessageLength=44+帧长，不含末尾填充
    const RndisPacketHeader header{
            static_cast<std::uint32_t>(rndis_msg(RndisMessageType::Packet)),
            static_cast<std::uint32_t>(44 + size), 36u, static_cast<std::uint32_t>(size),
    };
    header.write_to(out);
    if (size != 0) {
        std::memcpy(out.data() + sizeof(RndisPacketHeader), data, size);
    }
    if (pad) {
        // RNDIS 不允许 ZLP：总长是包长整数倍时补 1 字节，避免主机把消息当成
        // 未结束而等待下一包；MessageLength 不含这 1 字节
        out.back() = 0;
    }
}

} // namespace

// ==================== RndisCommunicationInterfaceHandler ====================

RndisCommunicationInterfaceHandler::RndisCommunicationInterfaceHandler(UsbInterface &handle_interface,
                                                     std::array<std::uint8_t, 6> mac_address, UsbSpeed speed) :
    VirtualInterfaceHandler(handle_interface), interrupt_in_ep_(interface_endpoint(handle_interface, 0, 0).address),
    mac_address_(mac_address) {
    switch (speed) {
        // OID_GEN_LINK_SPEED 单位 100bps；算法对齐内核 f_rndis.c 的
        // bitrate()/100。Full: 12Mbps；High: 480Mbps；Super: 5Gbps；
        // SuperPlus: 10Gbps。Low/Wireless/Unknown 不上报（0）。
        case UsbSpeed::Full:
            link_speed_100bps_ = 97'280;
            break;
        case UsbSpeed::High:
            link_speed_100bps_ = 4'259'840;
            break;
        case UsbSpeed::Super:
            link_speed_100bps_ = 37'500'000;
            break;
        case UsbSpeed::SuperPlus:
            link_speed_100bps_ = 42'500'000;
            break;
        default:
            link_speed_100bps_ = 0;
            break;
    }
}

UsbInterface RndisCommunicationInterfaceHandler::make_interface(std::uint8_t interrupt_in_ep) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::CDC),
            .interface_subclass = 0x02, // ACM 外壳
            .interface_protocol = 0xFF, // Vendor
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = interrupt_in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                // 状态端点最小 8 字节（cdc_ether 绑定 RNDIS 的硬性要求）
                                .max_packet_size = 8,
                                // 对齐内核 fs_control_intf_ep（Full speed）
                                .interval = 32},
            }},
            .interface_string = L"Usbipdcpp CDC RNDIS Control",
    };
}

std::optional<IadDesc> RndisCommunicationInterfaceHandler::interface_association() const {
    return IadDesc::make(2, static_cast<std::uint8_t>(ClassCode::CDC), 0x02, 0xFF);
}

void RndisCommunicationInterfaceHandler::rebuild_class_descriptor_locked() {
    // Header + CallManagement + ACM + Union（对齐内核 f_rndis.c 的
    // rndis_control_intf 描述符组合）
    const auto data_interface = data_handler_ != nullptr
                                        ? static_cast<std::uint8_t>(data_handler_->get_interface().interface_number)
                                        : data_interface_number_;
    class_descriptor_.clear();
    CdcHeaderFunctionalDesc{0x05, CS_INTERFACE, 0x00, 0x0110}.append_to(class_descriptor_);
    // bmCapabilities=0：数据接口不处理呼叫管理
    CdcCallManagementDesc{0x05, CS_INTERFACE, 0x01, 0x00, data_interface}.append_to(class_descriptor_);
    // bmCapabilities 必须为 0：cdc_ether 主机驱动检查非 0 判定“不是真 RNDIS”
    // 拒绝绑定（cdc_ether.c:225-235）
    CdcAcmFunctionalDesc{0x04, CS_INTERFACE, 0x02, 0x00}.append_to(class_descriptor_);
    // Union：bMasterInterface=本接口号，bSlaveInterface0=数据接口号。复合设备
    // 里通信接口不一定从 0 起，必须从关联 handler 取实际接口号。
    CdcUnionFunctionalDesc{0x05, CS_INTERFACE, 0x06, interface_number(), data_interface}.append_to(
            class_descriptor_);
}

std::size_t RndisCommunicationInterfaceHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    std::lock_guard lock(mutex_);
    const auto length = std::min(out.size(), class_descriptor_.size());
    std::copy_n(class_descriptor_.begin(), length, out.begin());
    return class_descriptor_.size();
}

std::error_code RndisCommunicationInterfaceHandler::on_setup_interface_handlers() {
    {
        std::lock_guard lock(mutex_);
        rebuild_class_descriptor_locked();
    }
    return VirtualInterfaceHandler::on_setup_interface_handlers();
}

InResult RndisCommunicationInterfaceHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    if (address != interrupt_in_ep_) {
        return InResult::no_data();
    }
    std::lock_guard lock(mutex_);
    if (notifications_.empty()) {
        return InResult::no_data();
    }
    auto &notification = notifications_.front();
    const auto length = std::min(buffer.size(), notification.size());
    std::copy_n(notification.begin(), length, buffer.begin());
    notifications_.pop_front();
    return InResult::data(length);
}

ControlResult RndisCommunicationInterfaceHandler::on_control(const SetupPacket &setup,
                                                    std::span<const std::uint8_t> out_data,
                                                    std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class) ||
        setup.calc_recipient() != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
        return ControlResult::stall();
    }

    const auto request = static_cast<CdcAcmRequest>(setup.request);
    if (request == CdcAcmRequest::SendEncapsulatedCommand && setup.is_out()) {
        // 主机送入一条 RNDIS 命令（数据阶段 = 整条消息），解析并排队响应；
        // 响应由主机稍后 GET_ENCAPSULATED_RESPONSE 取走（对齐内核 f_rndis.c
        // 的 rndis_setup：命令经 ep0 OUT 完整接收后在 completion 里解析）
        process_rndis_message(out_data);
        return ControlResult::handled();
    }
    if (request == CdcAcmRequest::GetEncapsulatedResponse && !setup.is_out()) {
        std::lock_guard lock(mutex_);
        if (responses_.empty()) {
            // 队列空回 STALL，主机 rndis_command 会以约 40ms 间隔轮询重试
            return ControlResult::stall();
        }
        auto &response = responses_.front();
        // 响应超过主机缓冲时按缓冲截断（主机 wLength 一般 ≥ 1558，正常
        // 不会发生）；截断后剩余字节丢弃，主机按 QUERY_C 长度字段处理
        const auto length = std::min(in_buffer.size(), response.size());
        std::copy_n(response.begin(), length, in_buffer.begin());
        responses_.pop_front();
        return ControlResult::data_in(length);
    }
    return ControlResult::stall();
}

void RndisCommunicationInterfaceHandler::process_rndis_message(std::span<const std::uint8_t> message) {
    RndisMessageHeader header{};
    if (!copy_message(message, 0, header)) {
        return;
    }
    if (header.message_length < sizeof(RndisMessageHeader) || header.message_length > message.size()) {
        return;
    }
    message = message.first(header.message_length);

    switch (static_cast<RndisMessageType>(header.message_type)) {
        case RndisMessageType::Init: {
            // INITIALIZE：回 INIT_C（52 字节），随后发 MEDIA_CONNECT 通知。
            // 虚拟设备初始化完成即链路可用，Windows 依赖该通知确认连接
            // （对齐内核 rndis_open 的 rndis_signal_connect）。
            RndisInitMsg init{};
            if (!copy_message(message, 0, init)) {
                return;
            }
            {
                std::lock_guard lock(mutex_);
                state_ = RndisState::Initialized;
            }
            RndisControlResponse response;
            RndisInitCmplt{rndis_msg(RndisMessageType::InitComplete), 52, init.request_id,
                           rndis_status(RndisStatus::Success), RNDIS_MAJOR_VERSION, RNDIS_MINOR_VERSION,
                           RNDIS_DF_CONNECTIONLESS, RNDIS_MEDIUM_802_3, 1, RNDIS_MAX_TRANSFER_SIZE, 0, 0, 0}
                    .append_to(response);
            enqueue_response(response);
            enqueue_response(make_indicate(RndisStatus::MediaConnect));
            break;
        }

        case RndisMessageType::Halt:
            // HALT：主机解绑/断开的告别消息，不响应；设备状态复位到
            // UNINITIALIZED（对齐 rndis.c）
            reset_device_state();
            break;

        case RndisMessageType::Query: {
            // 未知/不支持的 OID 必须回 NOT_SUPPORTED 的 QUERY_C，不能 STALL
            // 控制请求（否则 Windows 驱动初始化失败）
            RndisQueryMsg query{};
            if (!copy_message(message, 0, query)) {
                return;
            }
            RndisControlResponse payload;
            const auto status = query_oid(query.oid, payload) ? RndisStatus::Success : RndisStatus::NotSupported;
            RndisControlResponse response;
            RndisQueryCmplt{rndis_msg(RndisMessageType::QueryComplete),
                            static_cast<std::uint32_t>(24 + payload.size()), query.request_id, rndis_status(status),
                            static_cast<std::uint32_t>(payload.size()), 16}
                    .append_to(response);
            append_raw(response, std::span<const std::uint8_t>(payload.data(), payload.size()));
            enqueue_response(response);
            break;
        }

        case RndisMessageType::Set: {
            RndisSetMsg set{};
            if (!copy_message(message, 0, set)) {
                return;
            }
            const auto buffer_offset = 8 + set.information_buffer_offset;
            RndisStatus status = RndisStatus::NotSupported;
            switch (set.oid) {
                case OID_GEN_CURRENT_PACKET_FILTER: {
                    // 输入缓冲起点 = 消息第 8 字节 + offset（对齐内核 rndis.c
                    // 的偏移约定）。filter≠0 → DATA_INITIALIZED（carrier on
                    // 开始收发），filter==0 → INITIALIZED（carrier off）
                    if (buffer_offset + 4 > message.size()) {
                        status = RndisStatus::InvalidData;
                        break;
                    }
                    std::uint32_t filter = 0;
                    std::memcpy(&filter, message.data() + buffer_offset, 4);
                    std::lock_guard lock(mutex_);
                    packet_filter_ = static_cast<std::uint16_t>(filter); // 低 16 位是过滤位图
                    state_ = packet_filter_ != 0 ? RndisState::DataInitialized : RndisState::Initialized;
                    status = RndisStatus::Success;
                    break;
                }
                case OID_802_3_MULTICAST_LIST:
                    // 直接接受，忽略列表内容（对齐内核 gen_ndis_set_resp 的默认接受）
                    status = RndisStatus::Success;
                    break;
                default:
                    // 其余 OID 不支持：SET 未知 OID 回 NOT_SUPPORTED
                    break;
            }
            RndisControlResponse response;
            RndisSetCmplt{rndis_msg(RndisMessageType::SetComplete), 16, set.request_id, rndis_status(status)}
                    .append_to(response);
            enqueue_response(response);
            break;
        }

        case RndisMessageType::Reset: {
            // RESET：清空未取走的响应队列，回 RESET_C（AddressingReset=1）
            {
                std::lock_guard lock(mutex_);
                responses_.clear();
            }
            RndisControlResponse response;
            RndisResetCmplt{rndis_msg(RndisMessageType::ResetComplete), 16, rndis_status(RndisStatus::Success), 1}
                    .append_to(response);
            enqueue_response(response);
            break;
        }

        case RndisMessageType::Keepalive: {
            // KEEPALIVE 只有 12 字节头，request_id 在头里；Windows 每 5 秒
            // 发一次，回 KEEPALIVE_C SUCCESS（对齐内核 rndis.c）
            RndisControlResponse response;
            RndisKeepaliveCmplt{rndis_msg(RndisMessageType::KeepaliveComplete), 16, header.request_id,
                                rndis_status(RndisStatus::Success)}
                    .append_to(response);
            enqueue_response(response);
            break;
        }

        default:
            break;
    }
}

void RndisCommunicationInterfaceHandler::enqueue_response(std::span<const std::uint8_t> response) {
    {
        std::lock_guard lock(mutex_);
        if (responses_.size() >= RNDIS_RESPONSE_QUEUE_LIMIT) {
            responses_.pop_front();
        }
        // 零堆构建单条响应超过 in_message_bytes 时入队失败；控制响应最大
        // 约 108 字节（支持列表 + QUERY_C 头），默认预算足够
        (void) responses_.emplace_back(response.begin(), response.end());
        if (notifications_.size() >= 30) {
            notifications_.pop_front();
        }
        const auto notification = make_rndis_response_available_notification();
        notifications_.emplace_back(notification.begin(), notification.end());
    }
    notify_in_ready(interrupt_in_ep_);
}

bool RndisCommunicationInterfaceHandler::query_oid(std::uint32_t oid, RndisResponse &out) const {
    // OID 表对齐内核 rndis.c 的 oid_supported_list 与 rndis_query_response；
    // 返回 false 表示不支持（外层组装 NOT_SUPPORTED 的 QUERY_C）
    auto put32 = [&out](std::uint32_t value) {
        return append_le(out, value);
    };
    switch (oid) {
        case OID_GEN_SUPPORTED_LIST: {
            // 支持列表 = 除统计 OID（XMIT_OK/RCV_OK/…）外的全部（对齐内核）
            const std::uint32_t list[] = {
                    OID_GEN_SUPPORTED_LIST,       OID_GEN_HARDWARE_STATUS,    OID_GEN_MEDIA_SUPPORTED,
                    OID_GEN_MEDIA_IN_USE,         OID_GEN_MAXIMUM_FRAME_SIZE, OID_GEN_LINK_SPEED,
                    OID_GEN_TRANSMIT_BLOCK_SIZE,  OID_GEN_RECEIVE_BLOCK_SIZE, OID_GEN_VENDOR_ID,
                    OID_GEN_VENDOR_DESCRIPTION,   OID_GEN_VENDOR_DRIVER_VERSION, OID_GEN_CURRENT_PACKET_FILTER,
                    OID_GEN_MAXIMUM_TOTAL_SIZE,   OID_GEN_MEDIA_CONNECT_STATUS, OID_GEN_MAC_OPTIONS,
                    OID_GEN_PHYSICAL_MEDIUM,      OID_802_3_PERMANENT_ADDRESS, OID_802_3_CURRENT_ADDRESS,
                    OID_802_3_MULTICAST_LIST,     OID_802_3_MAXIMUM_LIST_SIZE, OID_802_3_MAC_OPTIONS,
            };
            for (auto entry: list) {
                if (!put32(entry)) {
                    return false;
                }
            }
            return true;
        }
        case OID_GEN_HARDWARE_STATUS:
            return put32(0); // 硬件就绪
        case OID_GEN_MEDIA_SUPPORTED:
        case OID_GEN_MEDIA_IN_USE:
            return put32(RNDIS_MEDIUM_802_3);
        case OID_GEN_MAXIMUM_FRAME_SIZE:
        case OID_GEN_TRANSMIT_BLOCK_SIZE:
        case OID_GEN_RECEIVE_BLOCK_SIZE:
            return put32(1500); // netdev mtu（对齐内核）
        case OID_GEN_LINK_SPEED:
            return put32(link_speed_100bps_);
        case OID_GEN_VENDOR_ID:
        case OID_GEN_VENDOR_DESCRIPTION:
        case OID_GEN_PHYSICAL_MEDIUM:
            return put32(0); // 厂商 OUI/描述未配置；PHYSICAL_MEDIUM=UNSPECIFIED
        case OID_GEN_VENDOR_DRIVER_VERSION:
            return put32(1);
        case OID_GEN_CURRENT_PACKET_FILTER: {
            std::lock_guard lock(mutex_);
            return put32(packet_filter_);
        }
        case OID_GEN_MAXIMUM_TOTAL_SIZE:
            return put32(RNDIS_MAX_TOTAL_SIZE);
        case OID_GEN_MEDIA_CONNECT_STATUS:
            return put32(0); // CONNECTED：主机控制连接建立即链路 up
        case OID_GEN_MAC_OPTIONS:
            return put32(RNDIS_MAC_OPTIONS_SERIALIZED_FULL_DUPLEX);
        case OID_GEN_XMIT_OK:
        case OID_GEN_RCV_OK:
        case OID_GEN_XMIT_ERROR:
        case OID_GEN_RCV_ERROR:
        case OID_GEN_RCV_NO_BUFFER:
        case OID_802_3_RCV_ERROR_ALIGNMENT:
        case OID_802_3_XMIT_ONE_COLLISION:
        case OID_802_3_XMIT_MORE_COLLISIONS:
            return put32(0); // 统计（示例不收集）
        case OID_802_3_PERMANENT_ADDRESS:
        case OID_802_3_CURRENT_ADDRESS:
            // 6 字节二进制 MAC。Linux 主机绑定时强制查询
            // PERMANENT_ADDRESS，失败则绑定失败（rndis_host.c generic_rndis_bind）
            return append_raw(out, std::span<const std::uint8_t>(mac_address_.data(), mac_address_.size()));
        case OID_802_3_MULTICAST_LIST:
            return put32(0xE0000000); // 组播基址
        case OID_802_3_MAXIMUM_LIST_SIZE:
            return put32(1);
        case OID_802_3_MAC_OPTIONS:
            return put32(0);
        default:
            return false;
    }
}

void RndisCommunicationInterfaceHandler::reset_device_state() {
    // HALT 是设备状态复位：状态机、包过滤、响应队列都属于设备类状态
    std::lock_guard lock(mutex_);
    state_ = RndisState::Uninitialized;
    packet_filter_ = 0;
    responses_.clear();
}

void RndisCommunicationInterfaceHandler::clear_session_state() {
    // 连接/断连只清会话资源：旧主机没取走的响应和通知不能留给下一个客户端。
    // state_ / packet_filter_ 是设备类状态，跨连接保留，由主机的 INITIALIZE /
    // SET_CURRENT_PACKET_FILTER / HALT 改变。
    std::lock_guard lock(mutex_);
    responses_.clear();
    notifications_.clear();
}

void RndisCommunicationInterfaceHandler::on_connection() {
    clear_session_state();
}

void RndisCommunicationInterfaceHandler::on_disconnection() {
    clear_session_state();
}

// ==================== RndisDataInterfaceHandler ====================

RndisDataInterfaceHandler::RndisDataInterfaceHandler(UsbInterface &handle_interface, NetworkBackend *backend,
                                   RndisCommunicationInterfaceHandler *comm) :
    VirtualInterfaceHandler(handle_interface), in_ep_(interface_endpoint(handle_interface, 0, 0).address),
    out_ep_(interface_endpoint(handle_interface, 0, 1).address),
    max_packet_size_(interface_endpoint(handle_interface, 0, 0).max_packet_size), backend_(backend), comm_(comm) {
    if (backend_ != nullptr) {
        // 后端产生帧时包 RNDIS 头再经通道推给主机（通道线程安全，任意线程可调）
        backend_->set_send_to_host([this](const std::uint8_t *data, std::size_t size) {
            send_frame(data, size);
        });
    }
}

RndisDataInterfaceHandler::~RndisDataInterfaceHandler() {
    if (backend_ != nullptr) {
        backend_->set_send_to_host({});
    }
}

UsbInterface RndisDataInterfaceHandler::make_interface(std::uint8_t in_ep, std::uint8_t out_ep,
                                              std::uint16_t max_packet_size) {
    // 对齐内核 f_rndis.c 的 rndis_data_intf：只有 alt0，没有 ECM 的 NOP
    // altsetting——RNDIS 用 OID 包过滤器控制收发，不需要靠 altsetting
    // 切换数据面
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::CDCData),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = max_packet_size,
                                .interval = 0},
                    UsbEndpoint{.address = out_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = max_packet_size,
                                .interval = 0},
            }},
            .interface_string = L"Usbipdcpp CDC RNDIS Data",
    };
}

InResult RndisDataInterfaceHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    if (address != in_ep_) {
        return InResult::no_data();
    }
    std::lock_guard lock(mutex_);
    finalize_direct_in_locked();
    // 传输层正在直连发送：同一条消息不能再通过 on_in 发第二次
    if (direct_in_owned_.load(std::memory_order_relaxed)) {
        return InResult::no_data();
    }
    // 一次 IN 服务恰好一条 RNDIS_MSG_PACKET（send_frame 已按此打包），不能把
    // 多条消息拼进同一个请求
    if (tx_frames_.empty()) {
        return InResult::no_data();
    }
    auto frame = std::move(tx_frames_.front());
    tx_frames_.pop_front();
    const auto length = std::min(buffer.size(), frame.size());
    std::copy_n(frame.begin(), length, buffer.begin());
    return InResult::data(length);
}

bool RndisDataInterfaceHandler::can_receive(std::uint8_t address, std::size_t length) const {
    (void) length;
    if (address != out_ep_) {
        return false;
    }
    std::lock_guard lock(mutex_);
    // 接收队列满时让主机端按 USB 2.0 §8.5.1 收到 NAK，防止内存无限增长。
    // 长度不参与判断：RNDIS 消息边界由报文头 MessageLength 决定
    // （[MS-RNDIS] §2.2.14），超长消息必须收完整才能丢掉并恢复同步，
    // NAK 会让主机永久卡住；超过预算的消息在 on_out 里按长度整条丢弃。
    return !rx_frames_.full();
}

void RndisDataInterfaceHandler::on_out(std::uint8_t address, std::span<const std::uint8_t> data) {
    if (address != out_ep_) {
        return;
    }

    {
        std::lock_guard lock(mutex_);
        // 主机方向是 RNDIS_MSG_PACKET 消息流：一次 bulk OUT 可能聚合多条
        // 消息，也可能只是半条（`DcdBackend` 按端点包交付，raw-gadget 按 ioctl 传输块交付）。按 MessageLength
        // 定位边界，按 DataOffset/DataLength 取帧，OOB 字段直接忽略（对齐
        // 内核 rndis_rm_hdr 与 rndis_host.c 的 rndis_rx_fixup）
        if (!out_stream_buffer_.append(data)) {
            // 主机违反通告的 MaxTransferSize（[MS-RNDIS] §2.2.9），或本端
            // 重组预算小于一条合法消息：流已无法按 MessageLength 定界
            out_stream_buffer_.clear();
            return;
        }
    }
    drain_stream();
}

void RndisDataInterfaceHandler::drain_stream() {
    const auto max_message = std::min(rx_max_buffer_, decltype(out_stream_buffer_)::capacity_limit());
    bool queued = false;
    while (true) {
        RxFrame frame;
        {
            std::lock_guard lock(mutex_);
            const auto available = out_stream_buffer_.size();
            if (available < RNDIS_HOST_HEADER_LEN) {
                break;
            }
            // 主机方向固定头只有 24 字节；不能按设备头 44 字节 memcpy
            // （会越界）
            const auto *header = reinterpret_cast<const RndisPacketHeader *>(out_stream_buffer_.data().data());
            const auto message_length = header->message_length;
            if (message_length < RNDIS_HOST_HEADER_LEN || message_length > max_message) {
                // 长度非法：流已失步
                out_stream_buffer_.clear();
                break;
            }
            if (available < message_length) {
                // 合法消息还没收完，等下一笔传输
                break;
            }
            if (header->message_type != rndis_msg(RndisMessageType::Packet)) {
                // 数据面出现非包消息：异常主机，清空重组缓冲
                out_stream_buffer_.clear();
                break;
            }
            const auto frame_offset = data_start_offset(*header);
            const auto frame_length = header->data_length;
            // 按 DataOffset/DataLength 定位帧（[MS-RNDIS] §2.2.14）。兼容性
            // 判断用整个接收流而不是 MessageLength：规范要求 MessageLength
            // 涵盖头/payload/填充，但部分主机把 OOB/间隙填充算在字段外；
            // Linux rndis_rm_hdr 也只校验数据落在本次 URB 内，这里对齐内核
            if (frame_offset + frame_length > available) {
                out_stream_buffer_.clear();
                break;
            }
            // 帧长 < 14 字节（以太网头）丢弃，对齐内核 u_ether 的 ETH_HLEN 校验
            if (frame_length >= 14) {
                const auto frame_data = out_stream_buffer_.data();
                assign_frame(frame, frame_data.subspan(frame_offset, frame_length));
            }
            out_stream_buffer_.consume_prefix(message_length);
        }

        if (frame.empty()) {
            continue;
        }
        if (backend_ != nullptr) {
            backend_->send_frame(frame.data(), frame.size());
        }
        else if (!on_frame_received(std::span<const std::uint8_t>(frame.data(), frame.size()))) {
            std::lock_guard lock(mutex_);
            // 队列满时丢最旧帧（网络数据可丢，由 TCP 等上层协议重传兜底）
            rx_frames_.push_back(std::move(frame));
            queued = true;
        }
    }
    if (queued) {
        frame_cv_.notify_one();
    }
}

bool RndisDataInterfaceHandler::start_direct_in(std::uint8_t address, std::size_t max_length,
                                                DirectIoSource &source) {
    if (address != in_ep_ || max_length == 0) {
        return false;
    }
    std::lock_guard lock(mutex_);
    finalize_direct_in_locked();
    if (direct_in_owned_.load(std::memory_order_relaxed) || !connected_ || tx_frames_.empty()) {
        return false;
    }
    // 引用队头而不是 move 出去：FixedVector 的 move 仍是一次整条拷贝，
    // 而传输层在 complete 之前不会让队头出队，槽位地址保持有效
    auto &frame = tx_frames_.front();
    const auto length = std::min(max_length, frame.size());
    if (length == 0) {
        return false;
    }
    direct_in_owned_.store(true, std::memory_order_relaxed);
    source.memory = {frame.data(), length};
    source.length = length;
    source.complete = &RndisDataInterfaceHandler::direct_in_complete;
    source.context = this;
    return true;
}

bool RndisDataInterfaceHandler::start_direct_out(std::uint8_t address, std::size_t length,
                                                 DirectIoSink &sink) {
    if (address != out_ep_ || length == 0) {
        return false;
    }
    std::lock_guard lock(mutex_);
    // 队列满时应让主机按 USB 2.0 §8.5.1 收到 NAK，不能借直连绕过背压
    if (!connected_ || rx_frames_.full()) {
        return false;
    }
    auto writable = out_stream_buffer_.writable_span(length);
    if (writable.size() < length) {
        return false;
    }
    sink.memory = writable.first(length);
    sink.capacity = length;
    sink.complete = &RndisDataInterfaceHandler::direct_out_complete;
    sink.context = this;
    return true;
}

void RndisDataInterfaceHandler::finalize_direct_in_locked() {
    if (!direct_in_owned_.load(std::memory_order_acquire) ||
        !direct_in_done_.load(std::memory_order_acquire)) {
        return;
    }
    direct_in_owned_.store(false, std::memory_order_relaxed);
    direct_in_done_.store(false, std::memory_order_relaxed);
    if (direct_in_status_ != DIRECT_IO_NOT_CONSUMED) {
        tx_frames_.pop_front();
    }
    // NOT_CONSUMED 时消息留在队头，on_in 会正常发出去
}

void RndisDataInterfaceHandler::direct_in_complete(void *context, std::size_t,
                                                   std::uint32_t status) noexcept {
    auto *self = static_cast<RndisDataInterfaceHandler *>(context);
    if (!self->direct_in_owned_.load(std::memory_order_acquire)) {
        // 断连后迟到的完成：状态已由 on_disconnection 清理
        return;
    }
    // 完成路径不碰队列，也不抢锁：传输层随后会在同一任务里重新询问
    // start_direct_in 或调用 on_in，由它们持锁统一出队
    self->direct_in_status_ = status;
    self->direct_in_done_.store(true, std::memory_order_release);
}

void RndisDataInterfaceHandler::direct_out_complete(void *context, std::size_t actual,
                                                    std::uint32_t status) noexcept {
    auto *self = static_cast<RndisDataInterfaceHandler *>(context);
    if (status != 0) {
        // 数据没有写进重组缓冲，保持原消息流状态等下一段
        return;
    }
    {
        std::lock_guard lock(self->mutex_);
        if (!self->out_stream_buffer_.commit_uninitialized(actual)) {
            return;
        }
    }
    self->drain_stream();
}

bool RndisDataInterfaceHandler::on_frame_received(std::span<const std::uint8_t> frame) {
    (void) frame;
    return false;
}

std::size_t RndisDataInterfaceHandler::send_frame(const std::uint8_t *data, std::size_t size) {
    if (data == nullptr || size == 0) {
        return 0;
    }
    {
        std::lock_guard lock(mutex_);
        if (!connected_) {
            return 0;
        }
        const bool pad = max_packet_size_ != 0 && (44 + size) % max_packet_size_ == 0;
        const auto total = 44 + size + (pad ? 1 : 0);
        // 直接写进队列槽位，避免“临时消息 → 队列”的第二次整帧拷贝
        if (!tx_frames_.emplace_back_with(total, [&](std::span<std::uint8_t> out) {
                write_packet_message(out, data, size, pad);
                return true;
            })) {
            return 0;
        }
    }
    notify_in_ready(in_ep_);
    return size;
}

std::size_t RndisDataInterfaceHandler::send_frame(const std::vector<std::uint8_t> &frame) {
    return send_frame(frame.data(), frame.size());
}

std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
RndisDataInterfaceHandler::take_frame(std::uint32_t timeout_ms) {
    std::unique_lock lock(mutex_);
    auto has_frame = [this] {
        return !rx_frames_.empty() || !connected_;
    };
    if (timeout_ms == 0) {
        frame_cv_.wait(lock, has_frame);
    }
    else if (!frame_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_frame)) {
        return std::nullopt;
    }
    if (rx_frames_.empty()) {
        return std::nullopt;
    }
    auto frame = std::move(rx_frames_.front());
    rx_frames_.pop_front();
    lock.unlock();
    // 队列腾出空间：传输层之前因 can_receive 为 false 停掉了 OUT 请求，
    // 必须通知它重试，否则队列排空一次后 OUT 会永久停住（USB 2.0 §8.5.1
    // 的 NAK 恢复语义）
    notify_out_ready(out_ep_);
    return frame;
}

std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
RndisDataInterfaceHandler::try_take_frame() {
    std::optional<typename MessageQueue<config::out_message_slots, config::out_message_bytes>::Message>
            frame;
    {
        std::unique_lock lock(mutex_);
        if (rx_frames_.empty()) {
            return std::nullopt;
        }
        frame = std::move(rx_frames_.front());
        rx_frames_.pop_front();
        lock.unlock();
    }
    // 同 take_frame：取走数据后必须重新唤起挂起的 OUT 请求
    notify_out_ready(out_ep_);
    return frame;
}

void RndisDataInterfaceHandler::set_tx_max_pending(std::size_t max_pending) {
    std::lock_guard lock(mutex_);
    tx_max_pending_ = max_pending;
    tx_frames_.set_capacity(max_pending);
}

void RndisDataInterfaceHandler::set_rx_max_pending(std::size_t max_pending) {
    std::lock_guard lock(mutex_);
    rx_max_pending_ = max_pending;
    // 零堆构建只会在容量更小时截断；普通构建按运行时上限丢最旧
    rx_frames_.set_capacity(max_pending);
}

void RndisDataInterfaceHandler::set_rx_max_buffer(std::size_t max_bytes) {
    std::lock_guard lock(mutex_);
    rx_max_buffer_ = max_bytes;
    // 零堆构建的重组缓冲容量由 USBIPDCPP_OUT_MESSAGE_BYTES 固定，无法运行时
    // 扩大；校验上限取两者较小值（见 on_out 的 max_message）
}

ControlResult RndisDataInterfaceHandler::on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                           std::span<std::uint8_t> in_buffer) {
    (void) setup;
    (void) out_data;
    (void) in_buffer;
    // RNDIS 的数据接口没有类请求：控制全走通信接口的 encapsulated 命令
    return ControlResult::stall();
}

void RndisDataInterfaceHandler::on_connection() {
    std::lock_guard lock(mutex_);
    connected_ = true;
    // 新会话从干净状态开始：旧连接残留的 TX/RX 消息不能发给新主机，
    // 半条重组消息也不能拼进新流
    out_stream_buffer_.clear();
    tx_frames_.clear();
    direct_in_owned_.store(false, std::memory_order_relaxed);
    direct_in_done_.store(false, std::memory_order_relaxed);
    rx_frames_.clear();
}

void RndisDataInterfaceHandler::on_disconnection() {
    {
        std::lock_guard lock(mutex_);
        connected_ = false;
        out_stream_buffer_.clear();
        tx_frames_.clear();
        // 传输层按契约先 complete 再通知断连；这里只是兜底释放
        direct_in_owned_.store(false, std::memory_order_relaxed);
        direct_in_done_.store(false, std::memory_order_relaxed);
        rx_frames_.clear();
    }
    // 唤醒等帧的线程：断开后它们必须能及时退出
    frame_cv_.notify_all();
    if (backend_ != nullptr) {
        backend_->reset();
    }
}

} // namespace usbipdcpp::device
