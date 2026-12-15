#include "usbipdcpp/device/devices/UvcHandler.h"

#include <algorithm>
#include <cstring>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp::device {

using namespace usbipdcpp::device;

namespace {

std::size_t copy_prefix(std::span<const std::uint8_t> descriptor, std::span<std::uint8_t> out) {
    const auto length = std::min(out.size(), descriptor.size());
    std::copy_n(descriptor.begin(), length, out.begin());
    return length;
}

void write_u16(std::span<std::uint8_t> out, std::int16_t value) {
    if (out.size() < 2) {
        return;
    }
    out[0] = static_cast<std::uint8_t>(value & 0xFF);
    out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
}

} // namespace

// ==================== VideoControl ====================

UvcVideoControlHandler::UvcVideoControlHandler(UsbInterface &handle_interface) :
    VirtualInterfaceHandler(handle_interface), interrupt_in_ep_(interface_endpoint(handle_interface, 0, 0).address) {
    build_class_descriptor();
    // UVC 1.5 §3.8.2.2 Table 3-12：VC 接口的中断端点后面必须跟
    // class-specific endpoint 描述符（bLength=5、bDescriptorType=CS_ENDPOINT、
    // bDescriptorSubtype=EP_INTERRUPT），缺少它 usbvideo.sys 会拒绝该接口
    VcInterruptEndpointDesc{0x05, CS_ENDPOINT, EP_INTERRUPT, 16}.append_to(endpoint_descriptor_);
}

UsbInterface UvcVideoControlHandler::make_interface(std::uint8_t interrupt_in_ep, std::uint16_t max_packet_size,
                                                    std::uint8_t interval) {
    return UsbInterface{
            .interface_class = CC_VIDEO,
            .interface_subclass = SC_VIDEOCONTROL,
            .interface_protocol = PC_PROTOCOL_15,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = interrupt_in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                .max_packet_size = max_packet_size,
                                .interval = interval},
            }},
            .interface_string = L"Usbipdcpp UVC Camera",
    };
}

std::optional<IadDesc> UvcVideoControlHandler::interface_association() const {
    // VC+VS 两个接口属于同一个视频功能（bInterfaceCount=2）。Windows 的
    // USBCCGP 会把 IAD 从复合设备的子 PDO 配置描述符里移除，usbvideo.sys
    // 靠两个接口相同的 iInterface 字符串重新关联它们，因此 VC/VS 的
    // UsbInterface::interface_string 默认相同，DeviceHandler 登记时会复用
    // 同一个字符串索引
    return IadDesc::make(2, CC_VIDEO, SC_VIDEO_INTERFACE_COLLECTION);
}

std::uint8_t UvcVideoControlHandler::vs_interface_number() const {
    // VC Header 的 baInterfaceNr 必须是 VS 接口号：复合设备里 UVC 组不从
    // 接口 0 起，硬编码 1 会指错接口。装配时由 set_vs_handler 关联；未装配
    // 时退回 1（单设备形态 VC=0 → VS=1）
    return vs_handler_ != nullptr ? static_cast<std::uint8_t>(vs_handler_->get_interface().interface_number)
                                  : static_cast<std::uint8_t>(1);
}

void UvcVideoControlHandler::build_class_descriptor() {
    // UVC 1.0/1.5 的 VC 类描述符总长：
    // VC Header(13) + Camera Terminal(18) + Processing Unit(13) +
    // Output Terminal(9) = 53 字节
    data_type descriptor;
    // VC Header：13 字节，bcdUVC=0x0150 表示 UVC 1.5，dwClockFrequency=27MHz
    // （0x019BFCC0），bInCollection=1 后跟 VS 接口号 baInterfaceNr
    VcHeaderDesc{VC_HEADER_1ITF_LEN, CS_INTERFACE, VC_DESC_HEADER, UVC_BCD_1_50, 0x00, 0x019BFCC0, 0x01,
                 vs_interface_number()}
            .append_to(descriptor);
    // Camera Terminal：18 字节（UVC 1.5 的 bControlSize=3 版本）。这里不暴露
    // 任何摄像头终端控制（bmControls 全 0），镜头相关 SET/GET_CUR 由 ACK 兜底
    VcCameraTerminalDesc{CAMERA_TERM_LEN, CS_INTERFACE, VC_DESC_INPUT_TERMINAL, ENTITY_INPUT_TERMINAL, ITT_CAMERA,
                         0x00, 0x00, 0x00, 0x00, 0x00, 0x03, {0x00, 0x00, 0x00}}
            .append_to(descriptor);
    // Processing Unit：13 字节，bControlSize=3 后多一个 bmVideoStandards
    // （UVC 1.5 Table 3-8）。bmControls = Brightness|Contrast|Hue|Saturation|
    // Sharpness|Gain；bmVideoStandards=0 表示没有模拟视频标准
    VcProcessingUnitDesc{PU_LEN, CS_INTERFACE, VC_DESC_PROCESSING_UNIT, ENTITY_PROCESSING_UNIT,
                         ENTITY_INPUT_TERMINAL, 0x0000, 0x03, {0x1F, 0x02, 0x00}, 0x00, 0x00}
            .append_to(descriptor);
    // Output Terminal：bTerminalID=3，bSourceID 指向 PU；VS Input Header 的
    // bTerminalLink 必须回指这个 ID
    VcOutputTerminalDesc{OUTPUT_TERM_LEN, CS_INTERFACE, VC_DESC_OUTPUT_TERMINAL, ENTITY_OUTPUT_TERMINAL, TT_STREAMING,
                         0x00, ENTITY_PROCESSING_UNIT, 0x00}
            .append_to(descriptor);

    // wTotalLength 在 VC Header 的 offset 5-6，构建完成后回填实际总长
    descriptor[5] = static_cast<std::uint8_t>(descriptor.size() & 0xFF);
    descriptor[6] = static_cast<std::uint8_t>((descriptor.size() >> 8) & 0xFF);
    class_descriptor_ = std::move(descriptor);
}

std::size_t UvcVideoControlHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    // 主机用标准 GET_DESCRIPTOR(CS_INTERFACE=0x24) 单独读取类描述符时，
    // DeviceHandler 会经 class_specific_descriptor_data() 回到这里
    std::lock_guard lock(mutex_);
    (void) copy_prefix(class_descriptor_, out);
    return class_descriptor_.size();
}

std::size_t UvcVideoControlHandler::copy_class_specific_endpoint_descriptor(
        const UsbEndpoint &endpoint, std::span<std::uint8_t> out) const {
    if ((endpoint.attributes & 0x03) == static_cast<std::uint8_t>(EndpointAttributes::Interrupt)) {
        std::lock_guard lock(mutex_);
        (void) copy_prefix(endpoint_descriptor_, out);
        return endpoint_descriptor_.size();
    }
    return 0;
}

InResult UvcVideoControlHandler::on_in(std::uint8_t address, std::span<std::uint8_t> buffer) {
    if (address != interrupt_in_ep_) {
        return InResult::no_data();
    }
    std::lock_guard lock(mutex_);
    // 状态事件频率很低：有事件就立即应答，没有则 NAK 让主机继续等
    if (pending_status_.empty()) {
        return InResult::no_data();
    }
    const auto length = copy_prefix(pending_status_.data(), buffer);
    pending_status_.clear();
    return InResult::data(length);
}

void UvcVideoControlHandler::send_status(std::span<const std::uint8_t> status) {
    // 没有挂起的中断 IN 时先缓存；主机下一次轮询立即拿到，避免事件丢失
    {
        std::lock_guard lock(mutex_);
        // 中断 IN 事件只有最新状态有意义；零堆构建放不下说明状态描述符
        // 超过 IN 消息预算（配置错误），丢弃旧值保持上一次的有效内容
        pending_status_.try_assign(status);
    }
    notify_in_ready(interrupt_in_ep_);
}

ControlResult UvcVideoControlHandler::on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                                 std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class) ||
        setup.calc_recipient() != static_cast<std::uint8_t>(RequestRecipient::Interface)) {
        return ControlResult::stall();
    }

    // UVC 1.5 §4.1：类请求的 wValue 高字节是控制选择器（CS），wIndex 高字节
    // 是 entity ID、低字节是接口号
    const auto entity = static_cast<std::uint8_t>(setup.index >> 8);
    const auto selector = static_cast<std::uint8_t>(setup.value >> 8);

    // entity=0 表示接口本身（VC Interface Control），不是某个 terminal/unit
    if (entity == ENTITY_VC_INTERFACE) {
        if (selector == VC_VIDEO_POWER_MODE_CONTROL) {
            switch (setup.request) {
                case GET_CUR:
                    if (in_buffer.empty()) {
                        return ControlResult::stall();
                    }
                    in_buffer[0] = power_on_ ? 1 : 0;
                    return ControlResult::data_in(1);
                case GET_INFO:
                    if (in_buffer.empty()) {
                        return ControlResult::stall();
                    }
                    in_buffer[0] = 0x03; // GET | SET
                    return ControlResult::data_in(1);
                case SET_CUR:
                    if (!out_data.empty()) {
                        power_on_ = out_data[0] != 0;
                        // 摄像头断电等价于停止出流；主机随后会切 alt 0，
                        // 这里主动停掉数据面，避免断电后仍在送帧
                        if (!power_on_ && vs_handler_ != nullptr) {
                            vs_handler_->notify_stop_streaming();
                        }
                    }
                    return ControlResult::handled();
                default:
                    return ControlResult::stall();
            }
        }
        if (selector == VC_REQUEST_ERROR_CODE_CONTROL) {
            // Video Request Error Code：GET_CUR 必须返回 0（no error），
            // GET_INFO 只支持 GET（bit0）
            switch (setup.request) {
                case GET_CUR:
                    if (in_buffer.empty()) {
                        return ControlResult::stall();
                    }
                    in_buffer[0] = 0x00;
                    return ControlResult::data_in(1);
                case GET_INFO:
                    if (in_buffer.empty()) {
                        return ControlResult::stall();
                    }
                    in_buffer[0] = 0x01; // GET only
                    return ControlResult::data_in(1);
                default:
                    return ControlResult::stall();
            }
        }
        return ControlResult::stall();
    }

    // IT/OT 没有可控制属性；ACK 空数据防止主机 STALL（TinyUSB 对描述符中
    // 存在的 entity 直接返回成功，Windows 的 usbvideo.sys 会探测它们）
    if (entity == ENTITY_INPUT_TERMINAL || entity == ENTITY_OUTPUT_TERMINAL) {
        return ControlResult::handled();
    }
    if (entity != ENTITY_PROCESSING_UNIT) {
        return ControlResult::stall();
    }

    // Processing Unit 控制：UVC 1.5 Table 3-9 规定各属性为 16 位有符号，
    // 这里给出一组固定能力值。GET_RES 返回步长，GET_LEN 固定 2 字节
    struct PuControl {
        std::uint8_t selector;
        std::int16_t cur, min, max, def, step;
    };
    static const PuControl controls[] = {
            {PU_BRIGHTNESS, 128, 0, 255, 128, 1}, {PU_CONTRAST, 128, 0, 255, 128, 1},
            {PU_HUE, 0, -180, 180, 0, 1},        {PU_SATURATION, 128, 0, 255, 128, 1},
            {PU_SHARPNESS, 2, 0, 15, 2, 1},      {PU_GAIN, 64, 0, 255, 64, 1},
    };
    const PuControl *control = nullptr;
    for (const auto &candidate: controls) {
        if (candidate.selector == selector) {
            control = &candidate;
            break;
        }
    }

    switch (setup.request) {
        case GET_CUR:
            write_u16(in_buffer, control ? control->cur : 0);
            return in_buffer.size() >= 2 ? ControlResult::data_in(2) : ControlResult::stall();
        case GET_MIN:
            write_u16(in_buffer, control ? control->min : 0);
            return in_buffer.size() >= 2 ? ControlResult::data_in(2) : ControlResult::stall();
        case GET_MAX:
            write_u16(in_buffer, control ? control->max : 0);
            return in_buffer.size() >= 2 ? ControlResult::data_in(2) : ControlResult::stall();
        case GET_DEF:
            write_u16(in_buffer, control ? control->def : 0);
            return in_buffer.size() >= 2 ? ControlResult::data_in(2) : ControlResult::stall();
        case GET_RES:
            write_u16(in_buffer, control ? control->step : 1);
            return in_buffer.size() >= 2 ? ControlResult::data_in(2) : ControlResult::stall();
        case GET_LEN:
            if (in_buffer.size() < 2) {
                return ControlResult::stall();
            }
            in_buffer[0] = 0x02;
            in_buffer[1] = 0x00;
            return ControlResult::data_in(2);
        case GET_INFO:
            if (in_buffer.empty()) {
                return ControlResult::stall();
            }
            in_buffer[0] = control != nullptr ? 0x03 : 0x00;
            return ControlResult::data_in(1);
        case SET_CUR:
            // 类描述符声明了这些能力，SET_CUR 必须接受；本模块不保存具体值
            // （虚拟摄像头没有真实的图像调节），GET_CUR 始终返回默认值
            return ControlResult::handled();
        default:
            return ControlResult::stall();
    }
}

std::error_code UvcVideoControlHandler::on_setup_interface_handlers() {
    // Windows USBCCGP 移除 IAD 后靠相同的 iInterface 把 VC/VS 归成同一功能，
    // 两侧名字不一致会导致设备管理器无法启动 usbvideo.sys
    if (vs_handler_ != nullptr && get_interface().interface_string !=
                                          vs_handler_->get_interface().interface_string) {
        SPDLOG_ERROR("UVC VC/VS 接口名字符串必须一致");
        return make_error_code(ErrorType::INVALID_ARG);
    }
    std::lock_guard lock(mutex_);
    build_class_descriptor();
    return {};
}

void UvcVideoControlHandler::on_connection() {
    std::lock_guard lock(mutex_);
    pending_status_.clear();
}

void UvcVideoControlHandler::on_disconnection() {
    std::lock_guard lock(mutex_);
    pending_status_.clear();
}

// ==================== VideoStreaming ====================

UvcVideoStreamingHandler::UvcVideoStreamingHandler(UsbInterface &handle_interface,
                                                   std::unique_ptr<VideoSource> source) :
    // alt 0 是零带宽设置，ISO 端点在 alt 1（UVC 1.5 §3.9.2.2）；端点地址
    // 从 streaming alt 取，不能从接口 endpoints[0] 取（那里是空的）
    VirtualInterfaceHandler(handle_interface), source_(std::move(source)),
    iso_in_ep_(interface_endpoint(handle_interface, 1, 0).address) {
    // 初始 PROBE 状态：帧长取源端上限；dwMaxPayloadTransferSize 默认取 ISO
    // 端点的 wMaxPacketSize（512），不是整帧长度
    probe_data_.dwMaxVideoFrameSize = static_cast<std::uint32_t>(source_->max_frame_size());
    probe_data_.dwMaxPayloadTransferSize = 512;
    probe_data_.dwFrameInterval = source_->frame_interval();
    // VideoSource 的帧间隔单位是 100ns（dwFrameInterval 规范单位），转成 µs
    frame_interval_ = std::chrono::microseconds(source_->frame_interval() / 10);
    build_class_descriptor();
}

UsbInterface UvcVideoStreamingHandler::make_interface(std::uint8_t iso_in_ep, std::uint16_t max_packet_size,
                                                      std::uint8_t interval) {
    // alt 0 无端点（零带宽），alt 1 才有 ISO IN 端点；UVC 1.5 §3.9.2.2 要求
    // 主机先 SET_INTERFACE(alt 0) 查格式，再切 alt 1 开流。ISO 端点用异步
    // 同步类型（bSyncAddress 无意义）
    return UsbInterface{
            .interface_class = CC_VIDEO,
            .interface_subclass = SC_VIDEOSTREAMING,
            .interface_protocol = PC_PROTOCOL_15,
            .interface_number = 0,
            .endpoints = {
                    {},
                    {UsbEndpoint{.address = iso_in_ep,
                                 .attributes = static_cast<std::uint8_t>(
                                         static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                                         static_cast<std::uint8_t>(IsoSyncType::Async)),
                                 .max_packet_size = max_packet_size,
                                 .interval = interval}},
            },
            .interface_string = L"Usbipdcpp UVC Camera",
    };
}

void UvcVideoStreamingHandler::build_class_descriptor() {
    const auto format = source_->current_format();
    const auto ep_address = iso_in_ep_;
    const auto category = uvc_format_category(format.fourcc);
    const auto guid = UvcGuid::from_fourcc(format.fourcc);
    const auto bpp = static_cast<std::uint8_t>(format.bits_per_pixel);

    std::uint8_t frame_subtype = 0;
    data_type format_desc;
    if (category == UvcFormatCategory::Uncompressed) {
        frame_subtype = VS_DESC_FRAME_UNCOMPRESSED;
        // Uncompressed Format：27 字节。offset 5-20 是 16 字节 guidFormat，
        // offset 21 是 bBitsPerPixel，offset 22 是 bDefaultFrameIndex
        format_desc.resize(27, 0);
        format_desc[0] = 27;
        format_desc[1] = 0x24;
        format_desc[2] = VS_DESC_FORMAT_UNCOMPRESSED;
        format_desc[3] = 0x01;
        format_desc[4] = 0x01;
        std::memcpy(&format_desc[5], guid.data, 16);
        format_desc[21] = bpp;
        format_desc[22] = 0x01;
    }
    else if (category == UvcFormatCategory::Mjpeg) {
        frame_subtype = VS_DESC_FRAME_MJPEG;
        // MJPEG Format：11 字节（UVC 1.5 MJPEG Payload Table 3-1），没有
        // guidFormat/bits per pixel 字段：offset 5 是 bmFlags，offset 6 是
        // bDefaultFrameIndex
        format_desc.resize(11, 0);
        format_desc[0] = 11;
        format_desc[1] = 0x24;
        format_desc[2] = VS_DESC_FORMAT_MJPEG;
        format_desc[3] = 0x01;
        format_desc[4] = 0x01;
        format_desc[5] = 0x01;
        format_desc[6] = 0x01;
    }
    else if (category == UvcFormatCategory::FrameBased) {
        frame_subtype = VS_DESC_FRAME_FRAME_BASED;
        // Frame-Based Format：28 字节（UVC 1.5 Frame-Based Payload Table 3-1），
        // GUID 后在 offset 27 多一个 bVariableSize
        format_desc.resize(28, 0);
        format_desc[0] = 28;
        format_desc[1] = 0x24;
        format_desc[2] = VS_DESC_FORMAT_FRAME_BASED;
        format_desc[3] = 0x01;
        format_desc[4] = 0x01;
        std::memcpy(&format_desc[5], guid.data, 16);
        format_desc[21] = bpp;
        format_desc[22] = 0x01;
        format_desc[27] = 0x01;
    }
    else {
        frame_subtype = VS_DESC_FRAME_H264;
        // H.264 Format：52 字节（UVC 1.5 H.264 Payload Table 3-1）。该描述符
        // 没有 guidFormat 字段：offset 6 起是编码器能力/吞吐量字段，把 GUID
        // 写到 21 会覆盖 wMaxMBperSecTwoResolutionsNoScalability
        format_desc.resize(VS_FMT_H264_LEN, 0);
        format_desc[0] = VS_FMT_H264_LEN;
        format_desc[1] = 0x24;
        format_desc[2] = VS_DESC_FORMAT_H264;
        format_desc[3] = 0x01;
        format_desc[4] = 0x01;
        format_desc[5] = 0x01;
    }

    const auto fps = 10'000'000ULL / format.default_frame_interval;
    const auto bit_rate = static_cast<std::uint32_t>(format.max_frame_size * 8 * fps);
    data_type frame_desc;
    if (category == UvcFormatCategory::H264) {
        // H.264 帧描述符字段偏移与通用布局完全不同：没有 bmCapabilities 和
        // dwMaxVideoFrameBufferSize，wWidth 从 offset 4 开始；帧间隔是
        // “数量 + 离散列表”（该格式没有连续间隔形式）
        std::vector<std::uint32_t> intervals{format.min_frame_interval};
        if (format.max_frame_interval > format.min_frame_interval) {
            intervals.push_back(format.max_frame_interval);
        }
        const auto length = static_cast<std::size_t>(VS_FRM_H264_BASE_LEN + 4 * intervals.size());
        frame_desc.assign(length, 0);
        frame_desc[0] = static_cast<std::uint8_t>(length);
        frame_desc[1] = 0x24;
        frame_desc[2] = frame_subtype;
        frame_desc[3] = 0x01; // bFrameIndex
        frame_desc[4] = static_cast<std::uint8_t>(format.width & 0xFF); // wWidth
        frame_desc[5] = static_cast<std::uint8_t>((format.width >> 8) & 0xFF);
        frame_desc[6] = static_cast<std::uint8_t>(format.height & 0xFF); // wHeight
        frame_desc[7] = static_cast<std::uint8_t>((format.height >> 8) & 0xFF);
        frame_desc[8] = 0x01; // wSARwidth = 1（方形像素）
        frame_desc[10] = 0x01; // wSARheight = 1
        frame_desc[12] = 0x40; // wProfile = 0x4240 Constrained Baseline（小端）
        frame_desc[13] = 0x42;
        frame_desc[14] = 0x28; // bLevelIDC = Level 4.0
        // bmSupportedUsages（offset 17，4 字节）：D16 “File Storage I,P,P”
        // 是规范要求必须支持的位
        frame_desc[19] = 0x01;
        for (int i = 0; i < 4; ++i) {
            frame_desc[31 + i] = static_cast<std::uint8_t>((bit_rate >> (i * 8)) & 0xFF); // dwMinBitRate
            frame_desc[35 + i] = static_cast<std::uint8_t>((bit_rate >> (i * 8)) & 0xFF); // dwMaxBitRate
            frame_desc[39 + i] = static_cast<std::uint8_t>((format.default_frame_interval >> (i * 8)) & 0xFF);
        }
        frame_desc[43] = static_cast<std::uint8_t>(intervals.size()); // bNumFrameIntervals
        for (std::size_t i = 0; i < intervals.size(); ++i) {
            for (int b = 0; b < 4; ++b) {
                frame_desc[44 + i * 4 + b] = static_cast<std::uint8_t>((intervals[i] >> (b * 8)) & 0xFF);
            }
        }
    }
    else {
        // Uncompressed/MJPEG/FrameBased 用通用帧描述符（26 基础 + 12 间隔 = 38），
        // 帧间隔为连续形式：min/max/step 三个 32 位值
        constexpr std::size_t frame_base = 26;
        frame_desc.assign(frame_base + 12, 0);
        frame_desc[0] = static_cast<std::uint8_t>(frame_base + 12);
        frame_desc[1] = 0x24;
        frame_desc[2] = frame_subtype;
        frame_desc[3] = 0x01; // bFrameIndex
        frame_desc[4] = 0x00; // bmCapabilities
        frame_desc[5] = static_cast<std::uint8_t>(format.width & 0xFF); // wWidth
        frame_desc[6] = static_cast<std::uint8_t>((format.width >> 8) & 0xFF);
        frame_desc[7] = static_cast<std::uint8_t>(format.height & 0xFF); // wHeight
        frame_desc[8] = static_cast<std::uint8_t>((format.height >> 8) & 0xFF);
        for (int i = 0; i < 4; ++i) {
            frame_desc[9 + i] = static_cast<std::uint8_t>((bit_rate >> (i * 8)) & 0xFF);  // dwMinBitRate
            frame_desc[13 + i] = static_cast<std::uint8_t>((bit_rate >> (i * 8)) & 0xFF); // dwMaxBitRate
            frame_desc[17 + i] = static_cast<std::uint8_t>((format.max_frame_size >> (i * 8)) & 0xFF); // dwMaxVideoFrameBufferSize
            frame_desc[21 + i] = static_cast<std::uint8_t>((format.default_frame_interval >> (i * 8)) & 0xFF);
            frame_desc[frame_base + i] = static_cast<std::uint8_t>((format.min_frame_interval >> (i * 8)) & 0xFF);
            frame_desc[frame_base + 4 + i] =
                    static_cast<std::uint8_t>((format.max_frame_interval >> (i * 8)) & 0xFF);
            // dwFrameIntervalStep 取 min：保证 (max-min) 一定是 step 的整数倍，
            // 见下方光栅化约束
            frame_desc[frame_base + 8 + i] =
                    static_cast<std::uint8_t>((format.min_frame_interval >> (i * 8)) & 0xFF);
        }
        // usbvideo.sys!DumpAndValidateFrameUncompressed 对连续帧间隔有三项整除检查：
        //   if (step != 0) {
        //       if (max <= min)                → STATUS_INVALID_PARAMETER
        //       if ((max - min) % step != 0)   → STATUS_INVALID_PARAMETER
        //   }
        // 因此 max 必须是 min + N*step（N 为正整数），否则 Windows 直接 Code 10。
        // min/max/step 均取自 VideoSource，step=min 保证整除
        frame_desc[25] = 0x00; // bFrameIntervalType = 0 (continuous)
    }

    data_type header;
    // VS Input Header：bNumFormats=1，bTerminalLink 指回 VC 的 Output Terminal
    // ID；bStillCaptureMethod/bTriggerSupport/bTriggerUsage 都为 0（不支持
    // 静态抓拍和触发），bmaControls 全 0 表示没有每格式的独立控制
    VsInputHeaderDesc{VS_INPUT_HEADER_LEN, CS_INTERFACE, VS_DESC_INPUT_HEADER, 0x01, 0x00, ep_address, 0x00,
                      ENTITY_OUTPUT_TERMINAL, 0x00, 0x00, 0x00, 0x01, 0x00}
            .append_to(header);

    data_type descriptor = header;
    descriptor.insert(descriptor.end(), format_desc.begin(), format_desc.end());
    descriptor.insert(descriptor.end(), frame_desc.begin(), frame_desc.end());
    // Color Matching：Uncompressed 和 MJPEG 强制要求（各自 payload spec §3）；
    // Frame-Based/H.264 不需要。BT.709 原色 + BT.709 传输函数 + SMPTE170M 系数
    if (category == UvcFormatCategory::Uncompressed || category == UvcFormatCategory::Mjpeg) {
        VsColorMatchingDesc{VS_COLOR_MATCHING_LEN, CS_INTERFACE, VS_DESC_COLORFORMAT, VIDEO_COLOR_PRIMARIES_BT709,
                            VIDEO_COLOR_XFER_CH_BT709, VIDEO_COLOR_COEF_SMPTE170M}
                .append_to(descriptor);
    }
    // wTotalLength 在 VS Input Header 的 offset 4-5，回填整组描述符的实际总长
    descriptor[4] = static_cast<std::uint8_t>(descriptor.size() & 0xFF);
    descriptor[5] = static_cast<std::uint8_t>((descriptor.size() >> 8) & 0xFF);
    class_descriptor_ = std::move(descriptor);
}

std::size_t UvcVideoStreamingHandler::copy_class_specific_descriptor(std::span<std::uint8_t> out) const {
    // 主机用 GET_DESCRIPTOR(CS_INTERFACE) 单独读取 VS 描述符时，DeviceHandler
    // 经 class_specific_descriptor_data() 回到这里
    std::lock_guard lock(stream_mutex_);
    (void) copy_prefix(class_descriptor_, out);
    return class_descriptor_.size();
}

ControlResult UvcVideoStreamingHandler::on_control(const SetupPacket &setup,
                                                   std::span<const std::uint8_t> out_data,
                                                   std::span<std::uint8_t> in_buffer) {
    if (setup.calc_request_type() != static_cast<std::uint8_t>(RequestType::Class)) {
        return ControlResult::stall();
    }
    // PROBE/COMMIT 的选择器在 wValue 高字节；两者共用同一份 UvcStreamingControl
    const auto control_code = static_cast<std::uint8_t>(setup.value >> 8);
    if (!(control_code == VS_PROBE_CONTROL || control_code == VS_COMMIT_CONTROL ||
          control_code == VS_STREAM_ERROR_CODE_CONTROL)) {
        return ControlResult::stall();
    }

    if (control_code == VS_STREAM_ERROR_CODE_CONTROL) {
        // Stream Error Code Control：GET_CUR 恒为 0（no error），只支持 GET
        switch (setup.request) {
            case GET_CUR:
                if (in_buffer.empty()) {
                    return ControlResult::stall();
                }
                in_buffer[0] = 0;
                return ControlResult::data_in(1);
            case GET_INFO:
                if (in_buffer.empty()) {
                    return ControlResult::stall();
                }
                in_buffer[0] = 0x01;
                return ControlResult::data_in(1);
            default:
                return ControlResult::stall();
        }
    }

    std::lock_guard lock(stream_mutex_);
    const bool is_commit = control_code == VS_COMMIT_CONTROL;

    // GET_CUR/MIN/MAX/DEF 返回 PROBE 协商参数：UVC 1.5 §4.3.1.1 Table 4-75
    //（PROBE/COMMIT 控制的数据格式）
    if (setup.request == GET_CUR || setup.request == GET_MIN || setup.request == GET_MAX ||
        setup.request == GET_DEF) {
        const auto format = source_->current_format();
        const auto max_frame_size = static_cast<std::uint32_t>(source_->max_frame_size());
        auto control = probe_data_;
        // 以下字段是设备能力，host 不可修改（UVC 1.5 §4.3.1.1 Table 4-75）：
        // bmFramingInfo 的 D0 表示必须支持 FID、D1 表示可选 EOF；
        // bPreferredVersion/bMinVersion/bMaxVersion = 1（payload 版本 1）；
        // dwClockFrequency = 27MHz（offset 26）
        control.bmFramingInfo = 0x03;
        control.bPreferredVersion = 1;
        control.bMinVersion = 1;
        control.bMaxVersion = 1;
        control.dwClockFrequency = 27000000;
        // 不压缩视频：压缩相关字段必须为 0，否则与 VS Input Header
        // bmaControls=0 矛盾
        control.wKeyFrameRate = 0;
        control.wPFrameRate = 0;
        control.wCompQuality = 0;
        control.wCompWindowSize = 0;
        control.wDelay = 0;

        if (setup.request == GET_MIN) {
            // UVC 1.5 Table 4-76：GET_MIN 返回各协商字段的最小值。帧长/单次
            // payload 不能为 0——非零避免 host 误判为“字段未设置”触发 fix-up
            //（libuvc stream.c:273）；1 是最小合法值。此时帧间隔取最长（最低
            // 数据速率）
            control.dwMaxVideoFrameSize = 1;
            control.dwMaxPayloadTransferSize = 1;
            control.dwFrameInterval = format.max_frame_interval;
        }
        else if (setup.request == GET_MAX) {
            // GET_MAX：帧长取源端上限，帧间隔取最短（最高帧率）
            control.dwMaxVideoFrameSize = max_frame_size;
            control.dwMaxPayloadTransferSize = max_frame_size;
            control.dwFrameInterval = format.min_frame_interval;
        }
        else if (setup.request == GET_DEF) {
            // GET_DEF：默认格式/帧索引固定为 1，帧间隔/帧长取源端默认值。
            // dwMaxPayloadTransferSize 取 ISO 端点 wMaxPacketSize（512）：
            // 这是设备设定、host 只读，不是整帧长度
            control.bFormatIndex = 1;
            control.bFrameIndex = 1;
            control.dwFrameInterval = format.default_frame_interval;
            control.dwMaxVideoFrameSize = max_frame_size;
            control.dwMaxPayloadTransferSize = 512;
        }
        else {
            // GET_CUR：用上次协商的值；从未协商过时用默认值补全
            if (control.dwMaxVideoFrameSize == 0) {
                control.dwMaxVideoFrameSize = max_frame_size;
            }
            if (control.dwFrameInterval == 0) {
                control.dwFrameInterval = format.default_frame_interval;
            }
        }
        const auto response = control.serialize();
        const auto length = copy_prefix(response, in_buffer);
        return length > 0 ? ControlResult::data_in(length) : ControlResult::stall();
    }

    if (setup.request == GET_LEN) {
        // GET_LEN 返回 UvcStreamingControl 的字节数（小端 16 位）
        if (in_buffer.size() < 2) {
            return ControlResult::stall();
        }
        in_buffer[0] = static_cast<std::uint8_t>(UvcStreamingControl::SIZE & 0xFF);
        in_buffer[1] = static_cast<std::uint8_t>((UvcStreamingControl::SIZE >> 8) & 0xFF);
        return ControlResult::data_in(2);
    }
    if (setup.request == GET_INFO) {
        // GET_INFO：bit0=GET、bit1=SET，PROBE/COMMIT 两者都支持
        if (in_buffer.empty()) {
            return ControlResult::stall();
        }
        in_buffer[0] = 0x03;
        return ControlResult::data_in(1);
    }

    if (setup.request == SET_CUR && !is_commit) {
        // 容错契约：少于 26 字节（最小解析长度）的 PROBE 数据视为不完整主机
        // 的提交，接受但保持原 probe 状态（见 ShortCommitFallsBackToDefaults
        // 的同类行为）。不能改成 STALL——该容错是为兼容发送短请求的驱动保留的。
        // 26/34/48 字节按 deserialize 的分层字段解析（基础字段/帧字段/H.264
        // 扩展字段），短包只更新已出现的字段
        if (out_data.size() >= 26) {
            probe_data_.deserialize(out_data.data(), out_data.size());
            // UVC 1.5 §4.3.1.1 Table 4-75：设备能力字段，host 不可修改
            probe_data_.bmFramingInfo = 0x03;       // FID+EOF
            probe_data_.bPreferredVersion = 1;
            probe_data_.bMinVersion = 1;
            probe_data_.bMaxVersion = 1;
            probe_data_.dwClockFrequency = 27000000;
            // UVC 1.5 Table 4-75 offset 34–47：时域编码字段仅 H.264 有效，
            // 其余格式清零
            if (uvc_format_category(source_->current_format().fourcc) != UvcFormatCategory::H264) {
                probe_data_.bUsage = 0;
                probe_data_.bBitDepthLuma = 0;
                probe_data_.bmSettings = 0;
                probe_data_.bMaxNumberOfRefFramesPlus1 = 0;
                probe_data_.bmRateControlModes = 0;
                probe_data_.bmLayoutPerStream = 0;
            }
        }
        return ControlResult::handled();
    }

    if (setup.request == SET_CUR && is_commit) {
        // 短包容错同 PROBE：接受不完整提交并沿用当前 probe 状态
        auto previous = probe_data_;
        if (out_data.size() >= 26) {
            probe_data_.deserialize(out_data.data(), out_data.size());
            // UVC 1.5 §4.3.1.1 Table 4-75：同 PROBE SET_CUR，写入设备状态
            probe_data_.bmFramingInfo = 0x03;
            probe_data_.bPreferredVersion = 1;
            probe_data_.bMinVersion = 1;
            probe_data_.bMaxVersion = 1;
            probe_data_.dwClockFrequency = 27000000;
            if (uvc_format_category(source_->current_format().fourcc) != UvcFormatCategory::H264) {
                probe_data_.bUsage = 0;
                probe_data_.bBitDepthLuma = 0;
                probe_data_.bmSettings = 0;
                probe_data_.bMaxNumberOfRefFramesPlus1 = 0;
                probe_data_.bmRateControlModes = 0;
                probe_data_.bmLayoutPerStream = 0;
            }
        }
        const auto format = source_->current_format();
        // 短 COMMIT（或不完整提交）沿用当前 probe；从未协商过时帧间隔/帧长
        // 为 0，必须补成源端默认值，否则会把 0 当成“拒绝”或协商出无效帧率
        if (probe_data_.dwFrameInterval == 0) {
            probe_data_.dwFrameInterval = format.default_frame_interval;
        }
        if (probe_data_.dwMaxVideoFrameSize == 0) {
            probe_data_.dwMaxVideoFrameSize = static_cast<std::uint32_t>(source_->max_frame_size());
        }
        if (!source_->set_format(format.fourcc, format.width, format.height, probe_data_.dwFrameInterval)) {
            // 提交的帧间隔/格式源端不接受：按请求错误 STALL，并恢复提交前的
            // probe 状态。不能置 committed_ 让主机以为已按新参数开流——后续流
            // 仍用旧格式，帧长/时序会与主机预期不符
            probe_data_ = std::move(previous);
            return ControlResult::stall();
        }
        committed_ = true;
        // 帧数据由 VideoSource 持有，这里不预分配整帧缓冲
        frame_data_ = nullptr;
        frame_size_ = 0;
        frame_offset_ = 0;
        current_fid_ = false;
        frame_started_at_ = {};
        // 开播后帧间隔可能已变（重新协商帧率），按新格式重算帧时钟并重建
        // 描述符（帧长字段依赖当前格式）
        frame_interval_ = std::chrono::microseconds(source_->frame_interval() / 10);
        build_class_descriptor();
        return ControlResult::handled();
    }

    return ControlResult::stall();
}

IsoInResult UvcVideoStreamingHandler::on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                                                const IsoFrameInfo &frame) {
    (void) frame;
    if (address != iso_in_ep_) {
        return {};
    }
    std::lock_guard lock(stream_mutex_);
    // 只有已 COMMIT 且主机切到 alt 1 才出流；否则主机拉到的是无效流
    if (!streaming_ || !committed_ || buffer.size() < UVC_PAYLOAD_HEADER_SIZE) {
        return {0, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE)};
    }

    // 帧时钟：帧率由帧时钟决定，不随主机消费速度漂移。帧传完但未到帧间隔
    // → 发空包等下一帧（0 字节等时包合法，驱动跳过），避免主机拉得快时快放。
    // 时间只在帧起点取：帧中间（frame_offset_ != 0）不需要再判断间隔，
    // 每包取一次 steady_clock 在大帧上会占 30%+（perf 实测）
    std::chrono::steady_clock::time_point now{};
    if (frame_offset_ == 0) {
        now = std::chrono::steady_clock::now();
        if (frame_interval_.count() > 0 && now < frame_started_at_ + frame_interval_) {
            // 帧间隔未到：发空包，避免主机拉得快时快放
            return {0, 0};
        }
    }

    if (frame_offset_ == 0) {
        VideoFrame video_frame{};
        if (!source_->get_frame(video_frame)) {
            return {0, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE)};
        }
        // 源保证 data 在下一次 get_frame 前有效；本帧传完前不会再次拉帧
        frame_data_ = video_frame.data;
        frame_size_ = video_frame.size;
        // FID 每帧翻转，主机靠它识别新帧
        current_fid_ = !current_fid_;
        frame_started_at_ = now;
    }

    // 帧传不完帧间隔（主机消费慢）时：不切帧，完整传完当前帧再拉下一帧
    // （半截帧会被主机驱动标记 corrupted 整帧丢弃，宁慢勿碎）。chunk 同时受
    // 本次服务请求的缓冲区和剩余帧长限制
    const auto remaining = frame_size_ - frame_offset_;
    const auto chunk = std::min(buffer.size() - UVC_PAYLOAD_HEADER_SIZE, remaining);
    // UVC 1.5 §2.4.3.3 Table 2-5：D7 = End of header（每包恒置位），
    // D0 = Frame ID，末包再置 D1 = End of Frame。Linux uvcvideo /
    // Windows usbvideo.sys 都靠 D1 切帧（对齐内核 gadget uvc_video.c）
    std::uint8_t header_info =
            UVC_PAYLOAD_HEADER_EOH | (current_fid_ ? UVC_PAYLOAD_HEADER_FID : 0);
    if (frame_offset_ + chunk >= frame_size_) {
        header_info |= UVC_PAYLOAD_HEADER_EOF;
    }
    // payload header：bHeaderLength + bmHeaderInfo，后面紧跟数据
    buffer[0] = UVC_PAYLOAD_HEADER_SIZE;
    buffer[1] = header_info;
    std::memcpy(buffer.data() + UVC_PAYLOAD_HEADER_SIZE, frame_data_ + frame_offset_, chunk);
    frame_offset_ += chunk;
    if (frame_offset_ >= frame_size_) {
        frame_offset_ = 0;
    }
    return {UVC_PAYLOAD_HEADER_SIZE + chunk, 0};
}

std::chrono::microseconds UvcVideoStreamingHandler::iso_service_duration(std::uint8_t address,
                                                                        std::size_t bytes) const {
    (void) address;
    (void) bytes;
    // 立即响应（不走 125µs×包 的等时节流）：虚拟设备没有真实总线带宽限制，
    // 主机拉多快数据就传多快——大帧在帧间隔内传得完才能画面流畅。帧时钟已
    // 限制帧率上限，不会失控。音频不能这么做（采样率必须精确节流），但视频
    // 帧数据有界，立即响应安全
    return {};
}

void UvcVideoStreamingHandler::notify_stop_streaming() {
    std::lock_guard lock(stream_mutex_);
    streaming_ = false;
}

std::error_code UvcVideoStreamingHandler::on_setup_interface_handlers() {
    if (vc_handler_ != nullptr && get_interface().interface_string !=
                                          vc_handler_->get_interface().interface_string) {
        SPDLOG_ERROR("UVC VC/VS 接口名字符串必须一致");
        return make_error_code(ErrorType::INVALID_ARG);
    }
    std::lock_guard lock(stream_mutex_);
    build_class_descriptor();
    return {};
}

void UvcVideoStreamingHandler::on_connection() {
    // streaming_、帧游标、帧时钟是会话资源：旧会话的请求和帧缓冲已失效。
    // committed_ 是 UVC PROBE/COMMIT 协商出的设备状态，和物理摄像头一样
    // 跨连接保留，等新主机重新 PROBE/COMMIT 才改变
    std::lock_guard lock(stream_mutex_);
    streaming_ = false;
    frame_offset_ = 0;
    current_fid_ = false;
    frame_started_at_ = {};
}

void UvcVideoStreamingHandler::on_disconnection() {
    std::lock_guard lock(stream_mutex_);
    streaming_ = false;
    frame_offset_ = 0;
    current_fid_ = false;
    frame_started_at_ = {};
}

void UvcVideoStreamingHandler::on_configuration(std::uint8_t configuration) {
    (void) configuration;
    std::lock_guard lock(stream_mutex_);
    // SET_CONFIGURATION 把接口复位到 alt 0。committed_ 是 PROBE/COMMIT
    // 协商出的设备状态，和物理摄像头一样跨配置保留，等主机重新 COMMIT
    // 才改变
    streaming_ = false;
}

void UvcVideoStreamingHandler::on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) {
    (void) interface_number;
    std::lock_guard lock(stream_mutex_);
    // alt 0 = 零带宽（停流）；alt 1 = 开流，但必须先 COMMIT，否则没有协商好的
    // 帧格式/帧率可发
    if (alternate_setting == 0) {
        streaming_ = false;
    }
    else if (alternate_setting == 1) {
        streaming_ = committed_;
        frame_offset_ = 0;
        current_fid_ = false;
    }
}

} // namespace usbipdcpp::device
