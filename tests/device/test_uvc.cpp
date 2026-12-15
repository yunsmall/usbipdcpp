//  UVC 测试：VC/VS 描述符、PROBE/COMMIT、控制请求与 ISO 打包。

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"
#include "usbipdcpp/device/devices/UvcHandler.h"
#include "usbipdcpp/device/functions/UvcCameraFunction.h"
#include "usbipdcpp/device/video_sources/VideoSource.h"

#include "non_owning.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

namespace {

class MockVideoSource final : public VideoSource {
public:
    MockVideoSource() {
        format_ = VideoFormatInfo{
                .fourcc = UvcFourCC::MJPEG,
                .width = 320,
                .height = 240,
                .max_frame_size = 100,
                .default_frame_interval = 333333, // 30fps
                .min_frame_interval = 333333,
                .max_frame_interval = 1000000,
                .bits_per_pixel = 16,
        };
        frame_.resize(100);
        for (std::size_t i = 0; i < frame_.size(); ++i) {
            frame_[i] = static_cast<std::uint8_t>(i);
        }
    }

    std::vector<VideoFormatInfo> supported_formats() const override {
        return {format_};
    }

    VideoFormatInfo current_format() const override {
        return format_;
    }

    bool set_format(std::uint32_t fourcc, std::uint16_t width, std::uint16_t height,
                    std::uint32_t frame_interval) override {
        if (fourcc != format_.fourcc || width != format_.width || height != format_.height ||
            frame_interval == 0 || reject_format_) {
            return false;
        }
        format_.default_frame_interval = frame_interval;
        ++set_format_calls;
        return true;
    }

    bool get_frame(VideoFrame &frame) override {
        if (fail_next_) {
            fail_next_ = false;
            return false;
        }
        frame.data = frame_.data();
        frame.size = frame_.size();
        frame.is_keyframe = true;
        ++get_frame_calls;
        return true;
    }

    std::size_t max_frame_size() const override {
        return format_.max_frame_size;
    }

    std::uint32_t frame_interval() const override {
        return format_.default_frame_interval;
    }

    VideoFormatInfo format_{};
    std::vector<std::uint8_t> frame_;
    int set_format_calls = 0;
    int get_frame_calls = 0;
    bool reject_format_ = false;
    bool fail_next_ = false;
};

void set_configuration(DeviceHandler &core) {
    const SetupPacket setup{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    ASSERT_EQ(core.control(setup, {}, {}).action, ControlAction::Handled);
}

struct UvcFixture {
    UsbDevice device = make_device();
    std::unique_ptr<MockVideoSource> source_owner = std::make_unique<MockVideoSource>();
    MockVideoSource *source = source_owner.get();
    UvcVideoControlHandler control{device.interfaces[0]};
    UvcVideoStreamingHandler streaming{device.interfaces[1], std::move(source_owner)};
    std::unique_ptr<DeviceHandler> core;

    static UsbDevice make_device() {
        auto created = UsbDevice::make(
                "1-1", 0x1234, 0x5678,
                {UvcVideoControlHandler::make_interface(0x83),
                 UvcVideoStreamingHandler::make_interface(0x81, 512)},
                1, 1, 0xEF, {}, UsbSpeed::High, {0, 1, 0}, 0x02, 0x01, 1, 1);
        created->assign_interface_numbers();
        return *created;
    }

    UvcFixture() {
        control.set_interface_number(0);
        streaming.set_interface_number(1);
        control.set_vs_handler(&streaming);
        streaming.set_vc_handler(&control);
        core = std::make_unique<DeviceHandler>(device);
        core->bind_interface(0, test_support::non_owning(control));
        core->bind_interface(1, test_support::non_owning(streaming));
        EXPECT_FALSE(core->setup_interface_handlers());
        set_configuration(*core);
    }

    void set_alt(std::uint8_t alt) {
        const SetupPacket setup{
                .request_type = 0x01,
                .request = static_cast<std::uint8_t>(StandardRequest::SetInterface),
                .value = alt,
                .index = 1,
                .length = 0,
        };
        ASSERT_EQ(core->control(setup, {}, {}).action, ControlAction::Handled);
    }
};

ControlResult class_control(DeviceHandler &core, std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                            std::uint16_t index, std::span<const std::uint8_t> out = {},
                            std::span<std::uint8_t> in = {}) {
    const SetupPacket setup{
            .request_type = request_type,
            .request = request,
            .value = value,
            .index = index,
            .length = static_cast<std::uint16_t>(out.empty() ? in.size() : out.size()),
    };
    return core.control(setup, out, in);
}

std::array<std::uint8_t, 48> make_probe(std::uint32_t interval, std::uint32_t max_frame_size) {
    UvcStreamingControl control;
    control.dwFrameInterval = interval;
    control.dwMaxVideoFrameSize = max_frame_size;
    control.dwMaxPayloadTransferSize = 512;
    const auto bytes = control.serialize();
    std::array<std::uint8_t, 48> out{};
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

} // namespace

TEST(Uvc, DescriptorTopologyAndIad) {
    UvcFixture f;
    std::array<std::uint8_t, 255> vc_buffer{};
    const auto vc_length = f.control.copy_class_specific_descriptor(vc_buffer);
    std::span<const std::uint8_t> vc(vc_buffer.data(), vc_length);
    ASSERT_EQ(vc.size(), 53u); // Header13 + Camera18 + PU13 + OT9
    EXPECT_EQ(vc[2], VC_DESC_HEADER);
    EXPECT_EQ(vc[13 + 2], VC_DESC_INPUT_TERMINAL);
    EXPECT_EQ(vc[13 + 18 + 2], VC_DESC_PROCESSING_UNIT);
    EXPECT_EQ(vc[13 + 18 + 13 + 2], VC_DESC_OUTPUT_TERMINAL);
    EXPECT_EQ(vc[12], 1); // VS 接口号

    const auto iad = f.control.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, CC_VIDEO);
    EXPECT_EQ(iad->bFunctionSubClass, SC_VIDEO_INTERFACE_COLLECTION);

    std::array<std::uint8_t, 255> vs_buffer{};
    const auto vs_length = f.streaming.copy_class_specific_descriptor(vs_buffer);
    std::span<const std::uint8_t> vs(vs_buffer.data(), vs_length);
    ASSERT_GE(vs.size(), VS_INPUT_HEADER_LEN + 11u);
    EXPECT_EQ(vs[2], VS_DESC_INPUT_HEADER);
    EXPECT_EQ(vs[VS_INPUT_HEADER_LEN + 2], VS_DESC_FORMAT_MJPEG);
}

TEST(Uvc, ClassDescriptorGetDescriptorDispatch) {
    UvcFixture f;
    std::array<std::uint8_t, 64> buffer{};
    const SetupPacket setup{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(CS_INTERFACE << 8),
            .index = 0,
            .length = buffer.size(),
    };
    const auto result = f.core->control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 53u);
    EXPECT_EQ(buffer[2], VC_DESC_HEADER);
}

TEST(Uvc, PowerModeAndProcessingUnitControls) {
    UvcFixture f;
    std::array<std::uint8_t, 2> buffer{};
    auto result = class_control(*f.core, 0xA1, GET_CUR, VC_VIDEO_POWER_MODE_CONTROL << 8, 0, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 1);

    const std::array<std::uint8_t, 1> off{0};
    EXPECT_EQ(class_control(*f.core, 0x21, SET_CUR, VC_VIDEO_POWER_MODE_CONTROL << 8, 0, off).action,
              ControlAction::Handled);
    result = class_control(*f.core, 0xA1, GET_CUR, VC_VIDEO_POWER_MODE_CONTROL << 8, 0, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 0);

    result = class_control(*f.core, 0xA1, GET_CUR, PU_BRIGHTNESS << 8, ENTITY_PROCESSING_UNIT << 8, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(static_cast<std::int16_t>(buffer[0] | (buffer[1] << 8)), 128);

    result = class_control(*f.core, 0xA1, GET_MAX, PU_HUE << 8, ENTITY_PROCESSING_UNIT << 8, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(static_cast<std::int16_t>(buffer[0] | (buffer[1] << 8)), 180);
}

TEST(Uvc, ProbeCommitAndIsoPackets) {
    UvcFixture f;
    std::array<std::uint8_t, 48> probe{};
    auto result = class_control(*f.core, 0xA1, GET_DEF, VS_PROBE_CONTROL << 8, 1, {}, probe);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 48u);

    const auto commit = make_probe(500000, 100);
    EXPECT_EQ(class_control(*f.core, 0x21, SET_CUR, VS_COMMIT_CONTROL << 8, 1, commit).action,
              ControlAction::Handled);
    EXPECT_EQ(f.source->set_format_calls, 1);
    EXPECT_EQ(f.source->format_.default_frame_interval, 500000u);

    f.set_alt(1);
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 4, .length = 64};
    std::array<std::uint8_t, 64> packet{};
    const auto first = f.core->read_iso_in(0x81, packet, frame);
    EXPECT_EQ(first.status, 0u);
    EXPECT_GT(first.length, UVC_PAYLOAD_HEADER_SIZE);
    EXPECT_EQ(packet[0], UVC_PAYLOAD_HEADER_SIZE);
    EXPECT_NE(packet[1] & UVC_PAYLOAD_HEADER_EOH, 0);
    EXPECT_EQ(packet[2], 0); // 帧数据从 0 开始

    // 帧未完：继续发
    const auto second = f.core->read_iso_in(0x81, packet, frame);
    EXPECT_GT(second.length, UVC_PAYLOAD_HEADER_SIZE);
    EXPECT_EQ(packet[2], 62);

    // 收完最后一包后帧游标归零
    while (true) {
        const auto part = f.core->read_iso_in(0x81, packet, frame);
        if (part.length == 0) {
            break;
        }
        if ((packet[1] & UVC_PAYLOAD_HEADER_EOF) != 0) {
            break;
        }
    }

    // 帧间隔未到：空包等待，而不是快放
    std::array<std::uint8_t, 64> empty{};
    const auto wait = f.core->read_iso_in(0x81, empty, frame);
    EXPECT_EQ(wait.length, 0u);
    EXPECT_EQ(wait.status, 0u);
}

TEST(Uvc, IsoInBeforeCommitEmitsEmptyFrame) {
    UvcFixture f;
    f.set_alt(1); // 开流但没 COMMIT
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 4, .length = 64};
    std::array<std::uint8_t, 64> packet{};
    const auto result = f.core->read_iso_in(0x81, packet, frame);
    EXPECT_EQ(result.length, 0u); // 等时零长度包，主机跳过
    EXPECT_NE(result.status, 0u); // 未开流：端点按 STALL 语义报告错误
}

TEST(Uvc, CommitRejectedFormatStalls) {
    UvcFixture f;
    f.source->reject_format_ = true;
    // 源端拒绝提交的格式/帧率：COMMIT 必须 STALL，且不能进入已提交状态
    const auto commit = make_probe(500000, 100);
    EXPECT_EQ(class_control(*f.core, 0x21, SET_CUR, VS_COMMIT_CONTROL << 8, 1, commit).action,
              ControlAction::Stall);

    f.set_alt(1);
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 4, .length = 64};
    std::array<std::uint8_t, 64> packet{};
    EXPECT_EQ(f.core->read_iso_in(0x81, packet, frame).length, 0u);
}

TEST(Uvc, ShortCommitFallsBackToDefaults) {
    UvcFixture f;
    // 0 字节 COMMIT：按源端默认帧间隔提交，不能 STALL
    EXPECT_EQ(class_control(*f.core, 0x21, SET_CUR, VS_COMMIT_CONTROL << 8, 1).action,
              ControlAction::Handled);
    EXPECT_EQ(f.source->format_.default_frame_interval, 333333u);
    EXPECT_EQ(f.source->set_format_calls, 1);
}

TEST(Uvc, NewConnectionKeepsCommittedFormat) {
    UvcFixture f;
    const auto commit = make_probe(500000, 100);
    ASSERT_EQ(class_control(*f.core, 0x21, SET_CUR, VS_COMMIT_CONTROL << 8, 1, commit).action,
              ControlAction::Handled);

    f.control.on_disconnection();
    f.streaming.on_disconnection();
    f.control.on_connection();
    f.streaming.on_connection();

    std::array<std::uint8_t, 48> buffer{};
    ASSERT_EQ(class_control(*f.core, 0xA1, GET_CUR, VS_PROBE_CONTROL << 8, 1, {}, buffer).action,
              ControlAction::DataIn);
    UvcStreamingControl current;
    current.deserialize(buffer.data(), buffer.size());
    EXPECT_EQ(current.dwFrameInterval, 500000u);
}

TEST(Uvc, SharedInterfaceStringIndependentOfArrayOrder) {
    UvcFixture f;
    // USBCCGP 移除 IAD 后靠相同 iInterface 归组：VC/VS 必须共用同一个索引
    const auto control_index = f.core->interface_string_index(0);
    const auto streaming_index = f.core->interface_string_index(1);
    EXPECT_NE(control_index, 0);
    EXPECT_EQ(control_index, streaming_index);
}

TEST(Uvc, H264FormatAndFrameDescriptorFollowPayloadSpec) {
    auto source = std::make_unique<MockVideoSource>();
    source->format_.fourcc = UvcFourCC::H264;
    source->format_.width = 1280;
    source->format_.height = 720;
    source->format_.max_frame_size = 4096;
    source->format_.default_frame_interval = 333333;
    source->format_.min_frame_interval = 333333;
    source->format_.max_frame_interval = 666666;
    source->format_.bits_per_pixel = 0;

    auto interface = UvcVideoStreamingHandler::make_interface(0x81, 512);
    UvcVideoStreamingHandler handler(interface, std::move(source));
    handler.set_interface_number(1);
    ASSERT_FALSE(handler.on_setup_interface_handlers());

    std::array<std::uint8_t, 512> buffer{};
    const auto length = handler.copy_class_specific_descriptor(buffer);
    ASSERT_EQ(length, 14u + 52u + 52u);
    EXPECT_EQ(buffer[4] | (buffer[5] << 8), length); // wTotalLength

    const auto *format = buffer.data() + 14;
    EXPECT_EQ(format[0], 52);
    EXPECT_EQ(format[1], 0x24);
    EXPECT_EQ(format[2], VS_DESC_FORMAT_H264);
    EXPECT_EQ(format[4], 1); // bNumFrameDescriptors
    EXPECT_EQ(format[5], 1); // bDefaultFrameIndex
    for (int i = 6; i < 52; ++i) {
        EXPECT_EQ(format[i], 0) << "format offset " << i;
    }

    const auto *frame = format + 52;
    EXPECT_EQ(frame[0], 52); // 44 基础 + 2*4 帧间隔
    EXPECT_EQ(frame[1], 0x24);
    EXPECT_EQ(frame[2], VS_DESC_FRAME_H264);
    EXPECT_EQ(frame[3], 1);
    EXPECT_EQ(frame[4] | (frame[5] << 8), 1280);
    EXPECT_EQ(frame[6] | (frame[7] << 8), 720);
    EXPECT_EQ(frame[8] | (frame[9] << 8), 1);  // wSARwidth
    EXPECT_EQ(frame[10] | (frame[11] << 8), 1); // wSARheight
    EXPECT_EQ(frame[12] | (frame[13] << 8), 0x4240); // Constrained Baseline
    EXPECT_EQ(frame[14], 0x28); // Level 4.0
    EXPECT_EQ(frame[17] | (frame[18] << 8) | (frame[19] << 16) | (frame[20] << 24), 0x00010000u);
    EXPECT_EQ(frame[43], 2);
    EXPECT_EQ(frame[44] | (frame[45] << 8) | (frame[46] << 16) | (frame[47] << 24), 333333u);
    EXPECT_EQ(frame[48] | (frame[49] << 8) | (frame[50] << 16) | (frame[51] << 24), 666666u);
}

// ==================== 功能装配 ====================

TEST(UvcCameraFunction, InterfaceTemplatesMatchDescriptorLayout) {
    UvcCameraFunction function(std::make_unique<MockVideoSource>());
    auto interfaces = function.make_interfaces(UsbSpeed::High);
    ASSERT_EQ(interfaces.size(), 2u);
    EXPECT_EQ(interfaces[0].interface_class, 0x0E);    // Video
    EXPECT_EQ(interfaces[0].interface_subclass, 0x01); // VideoControl
    EXPECT_EQ(interfaces[0].interface_protocol, 0x01); // PC_PROTOCOL_15
    EXPECT_EQ(interfaces[1].interface_subclass, 0x02); // VideoStreaming
    ASSERT_EQ(interfaces[1].endpoints.size(), 2u);
    EXPECT_TRUE(interfaces[1].endpoints[0].empty());
    const auto &iso = interfaces[1].endpoints[1].at(0);
    EXPECT_EQ(iso.address, 0x81);
    EXPECT_EQ(iso.attributes,
              static_cast<std::uint8_t>(EndpointAttributes::Isochronous) |
                      static_cast<std::uint8_t>(IsoSyncType::Async));

    const auto iad = function.interface_association();
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->bFunctionClass, 0x0E);
    EXPECT_EQ(iad->bFunctionSubClass, 0x03); // Video Interface Collection
}

TEST(UvcCameraFunction, BuilderBindsAndWiresHandlers) {
    auto build = VirtualDeviceBuilder("1-1", 0x1234, 0x5681)
                         .set_speed(UsbSpeed::High)
                         .add(make_uvc_camera_function(std::make_unique<MockVideoSource>()))
                         .build();
    ASSERT_TRUE(build) << build.error.message();
    const auto &device = *build.device;
    ASSERT_EQ(device.interfaces.size(), 2u);
    EXPECT_EQ(device.device_class, 0xEF);
    EXPECT_EQ(device.device_subclass, 0x02);
    EXPECT_EQ(device.device_protocol, 0x01);
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device.handler);
    ASSERT_NE(bridge, nullptr);
    auto *core = dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
    ASSERT_NE(core, nullptr);
    EXPECT_NE(dynamic_cast<UvcVideoControlHandler *>(core->interface_handler(0)), nullptr);
    EXPECT_NE(dynamic_cast<UvcVideoStreamingHandler *>(core->interface_handler(1)), nullptr);

    const auto iad = core->get_interface_association(0);
    ASSERT_TRUE(iad.has_value());
    EXPECT_EQ(iad->bFirstInterface, 0);
    EXPECT_EQ(iad->bInterfaceCount, 2);
    EXPECT_EQ(iad->iFunction, core->interface_string_index(0));
}

TEST(UvcCameraFunction, RejectsMismatchedInterfaceStrings) {
    auto mismatch = VirtualDeviceBuilder("1-1", 0x1234, 0x5681)
                            .set_speed(UsbSpeed::High)
                            .add(make_uvc_camera_function(std::make_unique<MockVideoSource>()))
                            .set_interface_string(0, L"Custom Camera")
                            .build();
    EXPECT_FALSE(mismatch);
    EXPECT_EQ(mismatch.error, make_error_code(ErrorType::INVALID_ARG));

    auto matching = VirtualDeviceBuilder("1-1", 0x1234, 0x5681)
                            .set_speed(UsbSpeed::High)
                            .add(make_uvc_camera_function(std::make_unique<MockVideoSource>()))
                            .set_interface_string(0, L"Custom Camera")
                            .set_interface_string(1, L"Custom Camera")
                            .build();
    ASSERT_TRUE(matching) << matching.error.message();
    auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(matching.device->handler);
    ASSERT_NE(bridge, nullptr);
    auto *core = dynamic_cast<DeviceHandler *>(bridge->device_handler().get());
    ASSERT_NE(core, nullptr);
    const auto index = core->interface_string_index(0);
    ASSERT_NE(index, 0);
    EXPECT_EQ(index, core->interface_string_index(1));
    std::optional<std::wstring> stored;
    core->get_string_pool().with_string(index, [&](const std::wstring &value) { stored = value; });
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(*stored, L"Custom Camera");
}

TEST(Uvc, LargeFrameSpansMultipleUrbs) {
    // 大帧一包装不下：跨多笔 ISO IN 续传，EOF 只出现在整帧末尾
    UvcFixture f;
    f.source->frame_.resize(3000);
    for (std::size_t i = 0; i < f.source->frame_.size(); ++i) {
        f.source->frame_[i] = static_cast<std::uint8_t>(i);
    }

    const auto commit = make_probe(333333, 3000);
    ASSERT_EQ(class_control(*f.core, 0x21, SET_CUR, VS_COMMIT_CONTROL << 8, 1, commit).action,
              ControlAction::Handled);
    f.set_alt(1);

    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 2, .length = 510};
    std::array<std::uint8_t, 510> packet{};
    std::vector<std::uint8_t> assembled;
    bool eof_seen = false;
    for (int round = 0; round < 20 && !eof_seen; ++round) {
        const auto result = f.core->read_iso_in(0x81, packet, frame);
        ASSERT_EQ(result.status, 0u);
        ASSERT_GT(result.length, UVC_PAYLOAD_HEADER_SIZE);
        assembled.insert(assembled.end(), packet.begin() + UVC_PAYLOAD_HEADER_SIZE,
                         packet.begin() + static_cast<std::ptrdiff_t>(result.length));
        eof_seen = (packet[1] & UVC_PAYLOAD_HEADER_EOF) != 0;
    }
    ASSERT_TRUE(eof_seen);
    EXPECT_EQ(assembled.size(), 3000u);
    EXPECT_EQ(assembled, f.source->frame_);
}

TEST(Uvc, GetFrameFailureStalls) {
    // 源取帧失败：iso IN 报错误（驱动重试），下一次请求能正常取帧
    UvcFixture f;
    const auto commit = make_probe(500000, 100);
    ASSERT_EQ(class_control(*f.core, 0x21, SET_CUR, VS_COMMIT_CONTROL << 8, 1, commit).action,
              ControlAction::Handled);
    f.set_alt(1);

    f.source->fail_next_ = true;
    IsoFrameInfo frame{.packet_index = 0, .packets_in_frame = 2, .length = 64};
    std::array<std::uint8_t, 64> packet{};
    const auto failed = f.core->read_iso_in(0x81, packet, frame);
    EXPECT_EQ(failed.length, 0u);
    EXPECT_NE(failed.status, 0u);

    const auto recovered = f.core->read_iso_in(0x81, packet, frame);
    EXPECT_EQ(recovered.status, 0u);
    EXPECT_GT(recovered.length, UVC_PAYLOAD_HEADER_SIZE);
}

TEST(Uvc, ShortProbeCommitTolerated) {
    // 短于 26 字节的 PROBE/COMMIT 视为不完整主机：接受并保持原状态，不 STALL
    UvcFixture f;
    const std::array<std::uint8_t, 4> short_data{0, 0, 0, 0};
    for (const auto selector: {VS_PROBE_CONTROL, VS_COMMIT_CONTROL}) {
        EXPECT_EQ(class_control(*f.core, 0x21, SET_CUR,
                                static_cast<std::uint16_t>(selector << 8), 1, short_data)
                          .action,
                  ControlAction::Handled);
    }
}
