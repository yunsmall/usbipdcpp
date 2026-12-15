// DeviceHandler 的端点契约测试。
//
// 这些测试不经过 URB、不经过 USB/IP：它们直接驱动 DeviceHandler 的端点操作，
// 验证 IN 三态、OUT 背压、halt、alt setting、配置切换、直接 I/O 和钩子。

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/Version.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/device/UsbClassConstants.h"
#include "usbipdcpp/device/DeviceHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

UsbInterface make_interface() {
    return UsbInterface{
            .interface_class = 0xFF,
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {
                    {
                            UsbEndpoint{.address = 0x01,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                            UsbEndpoint{.address = 0x81,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                        .max_packet_size = 64,
                                        .interval = 0},
                    },
                    {
                            UsbEndpoint{.address = 0x82,
                                        .attributes = static_cast<std::uint8_t>(EndpointAttributes::Isochronous),
                                        .max_packet_size = 16,
                                        .interval = 10},
                    },
            },
    };
}

UsbDevice make_device() {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {make_interface()});
    return *device;
}

class EchoHandler final : public VirtualInterfaceHandler {
public:
    explicit EchoHandler(UsbInterface &interface) : VirtualInterfaceHandler(interface) {
    }

    void on_endpoint_enable(const EndpointInfo &info) override {
        enabled.push_back(info.endpoint.address);
    }

    void on_endpoint_disable(const EndpointInfo &info) override {
        disabled.push_back(info.endpoint.address);
    }

    void on_endpoint_halt(const EndpointInfo &info, bool halted) override {
        halts.emplace_back(info.endpoint.address, halted);
    }

    void on_configuration(std::uint8_t configuration) override {
        configurations.push_back(configuration);
    }

    void on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) override {
        alts.emplace_back(interface_number, alternate_setting);
    }

    bool can_receive(std::uint8_t, std::size_t) const override {
        return out_ready;
    }

    InResult on_in(std::uint8_t, std::span<std::uint8_t> buffer) override {
        if (oversize_in) {
            return InResult::data(buffer.size() + 4);
        }
        if (in_data.empty()) {
            return InResult::no_data();
        }
        if (zero_length) {
            in_data.clear();
            return InResult::zero_length();
        }
        const auto count = std::min(buffer.size(), in_data.size());
        std::copy_n(in_data.begin(), count, buffer.begin());
        in_data.erase(in_data.begin(), in_data.begin() + static_cast<std::ptrdiff_t>(count));
        return InResult::data(count, zero_packet);
    }

    void on_out(std::uint8_t, std::span<const std::uint8_t> data) override {
        last_out.assign(data.begin(), data.end());
    }

    bool start_direct_in(std::uint8_t, std::size_t max_length, DirectIoSource &source) override {
        if (!direct_in_enabled || in_data.empty()) {
            return false;
        }
        source.memory = in_data;
        source.length = std::min(max_length, in_data.size());
        source.context = this;
        source.complete = [](void *, std::size_t, std::uint32_t) noexcept {
        };
        return true;
    }

    bool start_direct_out(std::uint8_t, std::size_t length, DirectIoSink &sink) override {
        if (!direct_out_enabled) {
            return false;
        }
        direct_out_buffer.assign(length, 0);
        sink.memory = direct_out_buffer;
        sink.capacity = direct_out_buffer.size();
        sink.context = this;
        sink.complete = [](void *, std::size_t, std::uint32_t) noexcept {
        };
        return true;
    }

    IsoInResult on_iso_in(std::uint8_t, std::span<std::uint8_t> buffer, const IsoFrameInfo &) override {
        const auto count = std::min(iso_length, buffer.size());
        std::fill_n(buffer.begin(), count, std::uint8_t{0xA5});
        return {iso_length, 0};
    }

    std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override {
        const auto length = std::min(out.size(), class_desc.size());
        std::copy_n(class_desc.begin(), length, out.begin());
        return length;
    }

    std::size_t copy_class_specific_endpoint_descriptor(const UsbEndpoint &,
                                                        std::span<std::uint8_t> out) const override {
        const auto length = std::min(out.size(), class_ep_desc.size());
        std::copy_n(class_ep_desc.begin(), length, out.begin());
        return length;
    }

    std::uint32_t on_iso_out(std::uint8_t, std::span<const std::uint8_t> data,
                             const IsoFrameInfo &) override {
        ++iso_out_count;
        last_iso_out.assign(data.begin(), data.end());
        return 0;
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override {
        last_control = setup;
        last_control_out.assign(out_data.begin(), out_data.end());
        if (setup.request == 0x44 && defer_control) {
            if (!control_data_ready) {
                return ControlResult::deferred();
            }
            control_data_ready = false;
            if (in_buffer.empty()) {
                return ControlResult::stall();
            }
            in_buffer[0] = 0x7E;
            return ControlResult::data_in(1);
        }
        if (setup.request == 0x42) {
            if (in_buffer.empty()) {
                return ControlResult::stall();
            }
            in_buffer[0] = 0x5A;
            return ControlResult::data_in(1);
        }
        return ControlResult::handled();
    }

    std::optional<ControlResult> request_get_interface(const SetupPacket &,
                                                       std::span<const std::uint8_t>,
                                                       std::span<std::uint8_t> in_buffer) override {
        if (oversize_standard_request) {
            return ControlResult::data_in(in_buffer.size() + 1);
        }
        if (override_get_interface) {
            if (in_buffer.empty()) {
                return ControlResult::stall();
            }
            in_buffer[0] = 0x2A;
            return ControlResult::data_in(1);
        }
        return std::nullopt;
    }

    void provide_control_data() {
        control_data_ready = true;
        notify_control_ready();
    }

    void push_in(std::initializer_list<std::uint8_t> data) {
        in_data.assign(data.begin(), data.end());
        notify_in_ready(0x81);
    }

    void set_out_ready(bool ready) {
        out_ready = ready;
        if (ready) {
            notify_out_ready(0x01);
        }
    }

    std::vector<std::uint8_t> in_data;
    std::vector<std::uint8_t> last_out;
    std::vector<std::uint8_t> last_control_out;
    std::vector<std::uint8_t> last_iso_out;
    std::vector<std::uint8_t> direct_out_buffer;
    std::vector<std::uint8_t> enabled;
    std::vector<std::uint8_t> disabled;
    std::vector<std::pair<std::uint8_t, bool>> halts;
    std::vector<std::uint8_t> configurations;
    std::vector<std::pair<std::uint8_t, std::uint8_t>> alts;
    SetupPacket last_control{};
    bool out_ready = true;
    bool zero_length = false;
    bool zero_packet = false;
    bool oversize_in = false;
    bool direct_in_enabled = false;
    bool direct_out_enabled = false;
    bool defer_control = false;
    bool control_data_ready = false;
    bool override_get_interface = false;
    bool oversize_standard_request = false;
    std::size_t iso_length = 4;
    std::size_t iso_out_count = 0;
    std::vector<std::uint8_t> class_desc{0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x20, 0x00};
    std::vector<std::uint8_t> class_ep_desc{0x05, 0x25, 0x01};
};

struct HookRecord {
    std::vector<std::uint8_t> in_ready;
    std::vector<std::uint8_t> out_ready;
    std::vector<std::uint8_t> enabled;
    std::vector<std::uint8_t> disabled;
    int control_ready = 0;
    int bus_resets = 0;
};

void in_ready_cb(void *context, std::uint8_t address) noexcept {
    static_cast<HookRecord *>(context)->in_ready.push_back(address);
}

void out_ready_cb(void *context, std::uint8_t address) noexcept {
    static_cast<HookRecord *>(context)->out_ready.push_back(address);
}

void enabled_cb(void *context, const EndpointInfo &info) noexcept {
    static_cast<HookRecord *>(context)->enabled.push_back(info.endpoint.address);
}

void disabled_cb(void *context, const EndpointInfo &info) noexcept {
    static_cast<HookRecord *>(context)->disabled.push_back(info.endpoint.address);
}

void bus_reset_cb(void *context) noexcept {
    ++static_cast<HookRecord *>(context)->bus_resets;
}

void control_ready_cb(void *context) noexcept {
    ++static_cast<HookRecord *>(context)->control_ready;
}

bool device_control_cb(void *, const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                       std::span<std::uint8_t> in_buffer, ControlResult &result) noexcept {
    if (!out_data.empty() || setup.request != 0x55 || in_buffer.size() < 2) {
        return false;
    }
    in_buffer[0] = 0xAA;
    in_buffer[1] = 0xBB;
    result = ControlResult::data_in(2);
    return true;
}

struct TestDeviceHandler : DeviceHandler {
    using DeviceHandler::DeviceHandler;

    bool handle_device_control = false;

    bool on_device_request(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                           std::span<std::uint8_t> in_buffer, ControlResult &result) override {
        if (!handle_device_control) {
            return false;
        }
        return device_control_cb(nullptr, setup, out_data, in_buffer, result);
    }
};

struct Fixture {
    UsbDevice device = make_device();
    EchoHandler handler{device.interfaces[0]};
    std::array<VirtualInterfaceHandler *, 1> handler_ptrs{&handler};
    HookRecord hooks;
    TestDeviceHandler core;

    static std::vector<std::shared_ptr<VirtualInterfaceHandler>> make_handlers(EchoHandler &handler) {
        return {std::shared_ptr<VirtualInterfaceHandler>(&handler, [](VirtualInterfaceHandler *) {})};
    }

    Fixture() : core(device) {
        core.bind_interface(0, make_handlers(handler).front());
        EXPECT_FALSE(core.setup_interface_handlers());
        core.set_hooks(DeviceHooks{
                .context = &hooks,
                .in_ready = in_ready_cb,
                .out_ready = out_ready_cb,
                .control_ready = control_ready_cb,
                .endpoint_enabled = enabled_cb,
                .endpoint_disabled = disabled_cb,
                .bus_reset = bus_reset_cb,
        });
    }

    ControlResult standard(std::uint8_t request, std::uint16_t value = 0, std::uint16_t index = 0) {
        SetupPacket setup{
                .request_type = 0x00,
                .request = request,
                .value = value,
                .index = index,
                .length = 0,
        };
        return core.control(setup, {}, {});
    }

    ControlResult standard_interface(std::uint8_t request, std::uint16_t value = 0, std::uint16_t index = 0) {
        SetupPacket setup{
                .request_type = 0x01,
                .request = request,
                .value = value,
                .index = index,
                .length = 0,
        };
        return core.control(setup, {}, {});
    }

    ControlResult standard_endpoint(std::uint8_t request, std::uint16_t value = 0, std::uint16_t index = 0) {
        SetupPacket setup{
                .request_type = 0x02,
                .request = request,
                .value = value,
                .index = index,
                .length = 0,
        };
        return core.control(setup, {}, {});
    }

    ControlResult get_status(std::uint8_t request_type, std::uint16_t index, std::span<std::uint8_t> buffer) {
        SetupPacket setup{
                .request_type = request_type,
                .request = static_cast<std::uint8_t>(StandardRequest::GetStatus),
                .value = 0,
                .index = index,
                .length = static_cast<std::uint16_t>(buffer.size()),
        };
        return core.control(setup, {}, buffer);
    }

    void configure() {
        ASSERT_EQ(standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1).action,
                  ControlAction::Handled);
    }
};

} // namespace

TEST(DeviceHandler, ConstructorRequiresMatchingHandlers) {
    UsbDevice device = make_device();
    DeviceHandler core(device);
    EXPECT_FALSE(core.valid());
    EXPECT_EQ(core.control(SetupPacket{.request_type = 0x00,
                                       .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
                                       .value = 1,
                                       .index = 0,
                                       .length = 0},
                           {}, {})
                      .action,
              ControlAction::Stall);
}

TEST(DeviceHandler, SetConfigurationEnablesAndDisablesEndpoints) {
    Fixture f;
    ASSERT_TRUE(f.core.valid());
    EXPECT_TRUE(f.core.active_endpoints().empty());

    f.configure();
    ASSERT_EQ(f.core.active_endpoints().size(), 2u);
    EXPECT_EQ(f.core.active_endpoints()[0].endpoint.address, 0x01);
    EXPECT_EQ(f.core.active_endpoints()[1].endpoint.address, 0x81);
    EXPECT_EQ(f.core.configuration(), 1);
    EXPECT_EQ(f.handler.configurations, (std::vector<std::uint8_t>{1}));
    EXPECT_EQ(f.hooks.enabled, (std::vector<std::uint8_t>{0x01, 0x81}));

    EXPECT_EQ(f.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 0).action,
              ControlAction::Handled);
    EXPECT_TRUE(f.core.active_endpoints().empty());
    EXPECT_EQ(f.handler.configurations, (std::vector<std::uint8_t>{1, 0}));
    EXPECT_EQ(f.hooks.disabled, (std::vector<std::uint8_t>{0x01, 0x81}));
}

TEST(DeviceHandler, RejectsUnknownConfiguration) {
    Fixture f;
    EXPECT_EQ(f.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 2).action,
              ControlAction::Stall);
    EXPECT_EQ(f.core.configuration(), 0);
    EXPECT_TRUE(f.core.active_endpoints().empty());
}

TEST(DeviceHandler, RejectsUnknownConfigurationPreservesActiveConfig) {
    Fixture f;
    f.configure();
    ASSERT_EQ(f.core.configuration(), 1);
    ASSERT_EQ(f.core.active_endpoints().size(), 2u);

    EXPECT_EQ(f.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 2).action,
              ControlAction::Stall);
    // 不支持的配置值不能拆掉已有配置，也不能给 handler 发 on_configuration 通知
    EXPECT_EQ(f.core.configuration(), 1);
    EXPECT_EQ(f.core.active_endpoints().size(), 2u);
    EXPECT_EQ(f.handler.configurations, (std::vector<std::uint8_t>{1}));
    EXPECT_TRUE(f.handler.disabled.empty());
}

TEST(DeviceHandler, EndpointRecipientDispatchRequiresActiveEndpoint) {
    Fixture f;
    std::array<std::uint8_t, 1> buffer{};
    SetupPacket vendor_endpoint_in{
            .request_type = 0xC2, // IN | Vendor | Endpoint
            .request = 0x42,
            .value = 0,
            .index = 0x81,
            .length = 1,
    };
    // 未配置时端点未启用：不能被交给 handler
    EXPECT_EQ(f.core.control(vendor_endpoint_in, {}, buffer).action, ControlAction::Stall);

    f.configure();
    auto active = f.core.control(vendor_endpoint_in, {}, buffer);
    EXPECT_EQ(active.action, ControlAction::DataIn);
    EXPECT_EQ(active.length, 1u);
    EXPECT_EQ(buffer[0], 0x5A);

    // 0x82 只在 alt 1 生效，alt 0 下必须 STALL
    SetupPacket inactive_alt_endpoint = vendor_endpoint_in;
    inactive_alt_endpoint.index = 0x82;
    EXPECT_EQ(f.core.control(inactive_alt_endpoint, {}, buffer).action, ControlAction::Stall);
}

TEST(DeviceHandler, OversizedStandardRequestHookReplyIsStalled) {
    Fixture f;
    f.configure();
    f.handler.oversize_standard_request = true;
    std::array<std::uint8_t, 1> buffer{};
    SetupPacket setup{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetInterface),
            .value = 0,
            .index = 0,
            .length = 1,
    };
    EXPECT_EQ(f.core.control(setup, {}, buffer).action, ControlAction::Stall);
}

TEST(DeviceHandler, BindInterfaceRejectsMismatchAndAfterSetup) {
    UsbDevice device = make_device();
    TestDeviceHandler core(device);
    UsbInterface foreign{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = 0x81,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                .max_packet_size = 64,
                                .interval = 0},
            }},
    };
    EchoHandler foreign_handler{foreign};
    EXPECT_FALSE(core.bind_interface(0, std::shared_ptr<VirtualInterfaceHandler>(
            &foreign_handler, [](VirtualInterfaceHandler *) {})));

    EchoHandler handler{device.interfaces[0]};
    EXPECT_TRUE(core.bind_interface(0, std::shared_ptr<VirtualInterfaceHandler>(
            &handler, [](VirtualInterfaceHandler *) {})));
    ASSERT_FALSE(core.setup_interface_handlers());

    // setup 之后路由表保存的是裸指针，替换 handler 会悬垂，必须拒绝
    EXPECT_FALSE(core.bind_interface(0, std::shared_ptr<VirtualInterfaceHandler>(
            &foreign_handler, [](VirtualInterfaceHandler *) {})));
    EXPECT_TRUE(core.bind_interface<EchoHandler>(0) == nullptr);
}

TEST(DeviceHandler, InReturnsNoDataDataZeroLength) {
    Fixture f;
    f.configure();

    std::array<std::uint8_t, 8> buffer{};
    EXPECT_EQ(f.core.read_in(0x81, buffer).status, InStatus::NoData);

    f.handler.push_in({1, 2, 3});
    ASSERT_EQ(f.hooks.in_ready, (std::vector<std::uint8_t>{0x81}));
    auto result = f.core.read_in(0x81, buffer);
    EXPECT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 3u);
    EXPECT_EQ(buffer[0], 1);
    EXPECT_EQ(buffer[2], 3);

    f.handler.zero_length = true;
    f.handler.push_in({9});
    result = f.core.read_in(0x81, buffer);
    EXPECT_EQ(result.status, InStatus::ZeroLength);
    EXPECT_EQ(result.length, 0u);
}

TEST(DeviceHandler, InRejectsOversizedHandlerReply) {
    Fixture f;
    f.configure();
    f.handler.oversize_in = true;
    std::array<std::uint8_t, 8> buffer{};
    EXPECT_EQ(f.core.read_in(0x81, buffer).status, InStatus::NoData);
}

TEST(DeviceHandler, OutBackpressureAndDispatch) {
    Fixture f;
    f.configure();
    EXPECT_TRUE(f.core.can_receive(0x01, 0));

    const std::array<std::uint8_t, 3> data{7, 8, 9};
    f.core.write_out(0x01, data);
    EXPECT_EQ(f.handler.last_out, (std::vector<std::uint8_t>{7, 8, 9}));

    f.handler.set_out_ready(false);
    EXPECT_FALSE(f.core.can_receive(0x01, 0));
    f.handler.set_out_ready(true);
    EXPECT_EQ(f.hooks.out_ready, (std::vector<std::uint8_t>{0x01}));
    EXPECT_TRUE(f.core.can_receive(0x01, 0));
}

TEST(DeviceHandler, HaltStopsInAndStatusReportsIt) {
    Fixture f;
    f.configure();

    EXPECT_EQ(f.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                                  SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Handled);
    EXPECT_TRUE(f.core.is_endpoint_halted(0x81));
    ASSERT_EQ(f.handler.halts.size(), 1u);
    EXPECT_EQ(f.handler.halts[0], std::make_pair(std::uint8_t{0x81}, true));

    std::array<std::uint8_t, 8> buffer{};
    f.handler.push_in({1});
    EXPECT_EQ(f.core.read_in(0x81, buffer).status, InStatus::NoData);

    // halt 期间不允许建立直接 I/O
    f.handler.direct_in_enabled = true;
    DirectIoSource source;
    EXPECT_FALSE(f.core.start_direct_in(0x81, 8, source));

    // 未启用的端点地址必须 STALL，而不是回两字节 0
    EXPECT_EQ(f.get_status(0x82, 0x83, std::span<std::uint8_t>(buffer.data(), 2)).action,
              ControlAction::Stall);
    EXPECT_EQ(f.get_status(0x81, 9, std::span<std::uint8_t>(buffer.data(), 2)).action,
              ControlAction::Stall);

    f.handler.in_data = {1};
    auto status = f.get_status(0x82, 0x81, std::span<std::uint8_t>(buffer.data(), 2));
    EXPECT_EQ(status.action, ControlAction::DataIn);
    EXPECT_EQ(status.length, 2u);
    EXPECT_EQ(buffer[0] & 1, 1);

    EXPECT_EQ(f.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::ClearFeature),
                                  SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Handled);
    EXPECT_FALSE(f.core.is_endpoint_halted(0x81));
    EXPECT_EQ(f.core.read_in(0x81, buffer).status, InStatus::Data);
}

TEST(DeviceHandler, Ep0EndpointRequestsAreAccepted) {
    Fixture f;

    // USB 2.0 §9.4.5：EP0 不要求实现 Halt，GET_STATUS 必须成功回 2 字节 0
    std::array<std::uint8_t, 2> status{0xFF, 0xFF};
    auto result = f.get_status(0x82, 0x00, std::span<std::uint8_t>(status.data(), status.size()));
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 2u);
    EXPECT_EQ(status[0], 0);
    EXPECT_EQ(status[1], 0);

    // wIndex 低字节 0x80 也是 EP0（方向位不影响端点号）
    result = f.get_status(0x82, 0x80, std::span<std::uint8_t>(status.data(), status.size()));
    ASSERT_EQ(result.action, ControlAction::DataIn);

    // SET/CLEAR_FEATURE 对 EP0 必须成功应答，不能 STALL
    EXPECT_EQ(f.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                                  SetupPacket::USB_ENDPOINT_HALT, 0x00)
                      .action,
              ControlAction::Handled);
    EXPECT_EQ(f.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::ClearFeature),
                                  SetupPacket::USB_ENDPOINT_HALT, 0x80)
                      .action,
              ControlAction::Handled);

    // EP0 不支持的端点级标准请求仍按 Request Error 处理
    EXPECT_EQ(f.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SynchFrame), 0, 0x00).action,
              ControlAction::Stall);
}

TEST(DeviceHandler, AltSettingSwitchesEndpointSet) {
    Fixture f;
    f.configure();

    EXPECT_EQ(f.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0).action,
              ControlAction::Handled);
    ASSERT_EQ(f.core.active_endpoints().size(), 1u);
    EXPECT_EQ(f.core.active_endpoints()[0].endpoint.address, 0x82);
    EXPECT_EQ(f.handler.alts, (std::vector<std::pair<std::uint8_t, std::uint8_t>>{{0, 1}}));

    std::array<std::uint8_t, 1> buffer{};
    SetupPacket get_interface{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetInterface),
            .value = 0,
            .index = 0,
            .length = 1,
    };
    auto result = f.core.control(get_interface, {}, buffer);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 1);

    EXPECT_EQ(f.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 2, 0).action,
              ControlAction::Stall);
    ASSERT_EQ(f.core.active_endpoints().size(), 1u);
    EXPECT_EQ(f.core.active_endpoints()[0].endpoint.address, 0x82);
}

TEST(DeviceHandler, BusResetClosesEndpointsAndClearsConfiguration) {
    Fixture f;
    f.configure();
    f.core.bus_reset();
    EXPECT_EQ(f.core.configuration(), 0);
    EXPECT_TRUE(f.core.active_endpoints().empty());
    EXPECT_EQ(f.hooks.bus_resets, 1);
    EXPECT_EQ(f.handler.configurations.back(), 0);
}

TEST(DeviceHandler, DirectIoIsForwardedWithFallback) {
    Fixture f;
    f.configure();
    f.handler.push_in({1, 2, 3, 4});

    DirectIoSource source;
    EXPECT_FALSE(f.core.start_direct_in(0x81, 8, source));

    f.handler.direct_in_enabled = true;
    ASSERT_TRUE(f.core.start_direct_in(0x81, 8, source));
    EXPECT_EQ(source.length, 4u);
    EXPECT_EQ(source.memory[0], 1);

    DirectIoSink sink;
    EXPECT_FALSE(f.core.start_direct_out(0x01, 4, sink));
    f.handler.direct_out_enabled = true;
    ASSERT_TRUE(f.core.start_direct_out(0x01, 4, sink));
    EXPECT_EQ(sink.capacity, 4u);
}

TEST(DeviceHandler, IsoFramesUseFrameCallbackAndClampOversize) {
    Fixture f;
    f.configure();
    ASSERT_EQ(f.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0).action,
              ControlAction::Handled);

    std::array<std::uint8_t, 8> buffer{};
    IsoFrameInfo frame{.frame = 7, .packet_index = 0, .packets_in_frame = 1, .offset = 0, .length = 8};
    auto result = f.core.read_iso_in(0x82, buffer, frame);
    EXPECT_EQ(result.length, 4u);
    EXPECT_EQ(buffer[0], 0xA5);

    // 设备类返回超过缓冲长度时，DeviceHandler 必须截断并标记溢出，不能越界
    f.handler.iso_length = 16;
    result = f.core.read_iso_in(0x82, buffer, frame);
    EXPECT_EQ(result.length, 8u);
    EXPECT_EQ(result.status, static_cast<std::uint32_t>(UrbStatusType::StatusEEOVERFLOW));
    EXPECT_EQ(f.core.read_iso_in(0x82, buffer, frame).length, 8u);

    const std::array<std::uint8_t, 2> out{3, 4};
    f.core.write_iso_out(0x82, out, frame);
    EXPECT_EQ(f.handler.iso_out_count, 1u);
    EXPECT_EQ(f.handler.last_iso_out, (std::vector<std::uint8_t>{3, 4}));
}

TEST(DeviceHandler, ClassAndVendorControlDispatch) {
    Fixture f;
    f.configure();

    std::array<std::uint8_t, 1> in{};
    SetupPacket vendor_in{
            .request_type = 0xC1, // IN | Vendor | Interface
            .request = 0x42,
            .value = 0,
            .index = 0,
            .length = 1,
    };
    auto result = f.core.control(vendor_in, {}, in);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 1u);
    EXPECT_EQ(in[0], 0x5A);

    const std::array<std::uint8_t, 2> out{9, 10};
    SetupPacket vendor_out{
            .request_type = 0x41, // OUT | Vendor | Interface
            .request = 0x43,
            .value = 0,
            .index = 0,
            .length = 2,
    };
    EXPECT_EQ(f.core.control(vendor_out, out, {}).action, ControlAction::Handled);
    EXPECT_EQ(f.handler.last_control_out, (std::vector<std::uint8_t>{9, 10}));
}

TEST(DeviceHandler, DeferredControlIsReaskedAfterNotify) {
    Fixture f;
    f.configure();
    f.handler.defer_control = true;

    const SetupPacket vendor_in{
            .request_type = 0xC1,
            .request = 0x44,
            .value = 0,
            .index = 0,
            .length = 4,
    };
    std::array<std::uint8_t, 4> buffer{};
    EXPECT_EQ(f.core.control(vendor_in, {}, buffer).action, ControlAction::Deferred);
    EXPECT_EQ(f.hooks.control_ready, 0);

    f.handler.provide_control_data();
    EXPECT_EQ(f.hooks.control_ready, 1);

    // 传输层收到通知后用同一份 setup/缓冲重问
    const auto result = f.core.control(vendor_in, {}, buffer);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 1u);
    EXPECT_EQ(buffer[0], 0x7E);
}

TEST(DeviceHandler, InterfaceStandardRequestHookOverridesDefault) {
    Fixture f;
    f.configure();

    const SetupPacket get_interface{
            .request_type = 0x01,
            .request = static_cast<std::uint8_t>(StandardRequest::GetInterface),
            .value = 0,
            .index = 0,
            .length = 1,
    };
    std::array<std::uint8_t, 1> buffer{};
    auto result = f.core.control(get_interface, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 0);

    f.handler.override_get_interface = true;
    result = f.core.control(get_interface, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 0x2A);
}

TEST(DeviceHandler, DeviceLevelControlHookHandlesVendorRequests) {
    Fixture f;
    f.configure();
    f.core.handle_device_control = true;

    const SetupPacket vendor_in{
            .request_type = 0xC0, // IN | Vendor | Device
            .request = 0x55,
            .value = 0,
            .index = 0,
            .length = 2,
    };
    std::array<std::uint8_t, 2> buffer{};
    const auto result = f.core.control(vendor_in, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 2u);
    EXPECT_EQ(buffer[0], 0xAA);
    EXPECT_EQ(buffer[1], 0xBB);

    SetupPacket unknown = vendor_in;
    unknown.request = 0x56;
    EXPECT_EQ(f.core.control(unknown, {}, buffer).action, ControlAction::Stall);
}

TEST(DeviceHandler, GetDeviceDescriptor) {
    Fixture f;
    std::array<std::uint8_t, 64> buffer{};
    SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::Device) << 8),
            .index = 0,
            .length = static_cast<std::uint16_t>(buffer.size()),
    };
    auto result = f.core.control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 18u);
    EXPECT_EQ(buffer[0], 18);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::Device));
    EXPECT_EQ(buffer[8], 0x34); // idVendor = 0x1234, little endian
    EXPECT_EQ(buffer[9], 0x12);
    EXPECT_EQ(buffer[10], 0x78); // idProduct = 0x5678
    EXPECT_EQ(buffer[11], 0x56);
    EXPECT_EQ(buffer[17], 1); // bNumConfigurations
}

TEST(DeviceHandler, GetConfigurationDescriptorWithClassDescriptors) {
    Fixture f;
    std::array<std::uint8_t, 512> buffer{};
    SetupPacket setup{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::Configuration) << 8),
            .index = 0,
            .length = static_cast<std::uint16_t>(buffer.size()),
    };
    auto result = f.core.control(setup, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    const auto total = static_cast<std::size_t>(buffer[2] | (buffer[3] << 8));
    EXPECT_EQ(result.length, total);
    EXPECT_EQ(buffer[0], 9);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::Configuration));
    EXPECT_EQ(buffer[4], 1); // bNumInterfaces
    EXPECT_EQ(buffer[5], 1); // bConfigurationValue

    ASSERT_GT(total, 18u);
    EXPECT_EQ(buffer[9], 9);
    EXPECT_EQ(buffer[10], static_cast<std::uint8_t>(DescriptorType::Interface));
    EXPECT_EQ(buffer[11], 0); // bInterfaceNumber
    EXPECT_EQ(buffer[12], 0); // bAlternateSetting
    EXPECT_EQ(buffer[13], 2); // bNumEndpoints

    // 接口描述符后紧跟设备类的类特定描述符
    EXPECT_EQ(buffer[18], f.handler.class_desc[0]);
    EXPECT_EQ(buffer[19], f.handler.class_desc[1]);

    const auto ep0_off = 9u + 9u + f.handler.class_desc.size();
    EXPECT_EQ(buffer[ep0_off], 7);
    EXPECT_EQ(buffer[ep0_off + 1], static_cast<std::uint8_t>(DescriptorType::Endpoint));
    EXPECT_EQ(buffer[ep0_off + 2], 0x01);
    // 端点描述符后紧跟类特定端点描述符
    EXPECT_EQ(buffer[ep0_off + 7], f.handler.class_ep_desc[0]);
    EXPECT_EQ(buffer[ep0_off + 8], f.handler.class_ep_desc[1]);
}

TEST(DeviceHandler, GetStringDescriptorZeroAndUnknownIndex) {
    Fixture f;
    std::array<std::uint8_t, 16> buffer{};
    SetupPacket langid{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(static_cast<std::uint8_t>(DescriptorType::String) << 8),
            .index = 0,
            .length = static_cast<std::uint16_t>(buffer.size()),
    };
    auto result = f.core.control(langid, {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 4u);
    EXPECT_EQ(buffer[0], 4);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::String));
    EXPECT_EQ(buffer[2], 0x09);
    EXPECT_EQ(buffer[3], 0x04);

    langid.value = static_cast<std::uint16_t>((static_cast<std::uint8_t>(DescriptorType::String) << 8) | 1);
    EXPECT_EQ(f.core.control(langid, {}, buffer).action, ControlAction::Stall);
}

TEST(DeviceHandler, GetConfigurationAndDeviceStatus) {
    Fixture f;
    f.configure();

    std::array<std::uint8_t, 1> config{};
    SetupPacket get_config{
            .request_type = 0x80,
            .request = static_cast<std::uint8_t>(StandardRequest::GetConfiguration),
            .value = 0,
            .index = 0,
            .length = 1,
    };
    auto result = f.core.control(get_config, {}, config);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(config[0], 1);

    std::array<std::uint8_t, 2> status{0xFF, 0xFF};
    result = f.get_status(0x80, 0, status);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(status[0], 0);
    EXPECT_EQ(status[1], 0);
}
namespace {

UsbInterface interface_with_endpoints(std::initializer_list<UsbEndpoint> endpoints) {
    UsbInterface interface{.interface_class = 0xFF};
    interface.endpoints.push_back(std::vector<UsbEndpoint>(endpoints));
    return interface;
}

UsbEndpoint bulk_endpoint(std::uint8_t address) {
    return UsbEndpoint{.address = address,
                       .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                       .max_packet_size = 64,
                       .interval = 0};
}

UsbInterface bulk_interface(std::uint8_t in_ep = 0x81, std::uint8_t out_ep = 0x01) {
    return interface_with_endpoints({bulk_endpoint(out_ep), bulk_endpoint(in_ep)});
}

/// 两档 alt：alt 0 / alt 1 各一个 Bulk 端点
UsbInterface two_alt_interface(std::uint8_t first_ep = 0x81, std::uint8_t second_ep = 0x82) {
    UsbInterface interface{.interface_class = 0xFF};
    interface.endpoints.push_back({bulk_endpoint(first_ep)});
    interface.endpoints.push_back({bulk_endpoint(second_ep)});
    return interface;
}

struct Env {
    std::shared_ptr<UsbDevice> device;
    std::unique_ptr<DeviceHandler> core;

    explicit Env(UsbSpeed speed, Version usb_version = {2, 0, 0},
                 std::vector<UsbInterface> interfaces = {}, Version device_bcd = {0, 1, 0}) {
        device = UsbDevice::make("1-1", 0x1234, 0x5678, std::move(interfaces), 1, 1, 0, {}, speed,
                                 device_bcd);
        core = std::make_unique<DeviceHandler>(*device, usb_version);
    }

    bool setup() {
        return !core->setup_interface_handlers();
    }

    ControlResult control(std::uint8_t request_type, std::uint8_t request, std::uint16_t value,
                          std::uint16_t index, std::span<const std::uint8_t> out = {},
                          std::span<std::uint8_t> in = {}) {
        const SetupPacket setup_packet{
                .request_type = request_type,
                .request = request,
                .value = value,
                .index = index,
                .length = static_cast<std::uint16_t>(out.empty() ? in.size() : out.size()),
        };
        return core->control(setup_packet, out, in);
    }

    ControlResult standard(std::uint8_t request, std::uint16_t value = 0, std::uint16_t index = 0) {
        return control(0x00, request, value, index);
    }

    ControlResult standard_interface(std::uint8_t request, std::uint16_t value = 0,
                                     std::uint16_t index = 0) {
        return control(0x01, request, value, index);
    }

    ControlResult standard_endpoint(std::uint8_t request, std::uint16_t value = 0,
                                    std::uint16_t index = 0) {
        return control(0x02, request, value, index);
    }

    ControlResult get_status(std::uint8_t request_type, std::uint16_t index,
                             std::span<std::uint8_t> buffer) {
        return control(request_type, static_cast<std::uint8_t>(StandardRequest::GetStatus), 0, index,
                       {}, buffer);
    }

    ControlResult get_descriptor(std::uint8_t request_type, std::uint8_t type, std::uint8_t index,
                                 std::uint16_t language_id, std::span<std::uint8_t> buffer) {
        return control(request_type, static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
                       static_cast<std::uint16_t>((type << 8) | index), language_id, {}, buffer);
    }

    void configure() {
        ASSERT_EQ(standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1).action,
                  ControlAction::Handled);
    }
};

struct NoopHandler : VirtualInterfaceHandler {
    using VirtualInterfaceHandler::VirtualInterfaceHandler;
};

/// 返回超过 255 字节的操作系统/厂商类描述符块，用于验证配置描述符不会
/// 按“单个描述符 255 字节”误截断整块（USB 2.0 §9.5 的 bLength 只限制
/// 单个描述符，整份配置由 §9.6.3 Table 9-10 的 wTotalLength 决定）
struct LargeClassDescriptorHandler final : NoopHandler {
    using NoopHandler::NoopHandler;

    static constexpr std::size_t block_size = 300;

    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override {
        const auto length = std::min(out.size(), block_size);
        for (std::size_t i = 0; i < length; ++i) {
            out[i] = static_cast<std::uint8_t>(i & 0xFF);
        }
        return block_size;
    }
};

std::uint16_t le16(std::uint8_t low, std::uint8_t high) {
    return static_cast<std::uint16_t>(low | (high << 8));
}

std::uint16_t le16(const data_type &data, std::size_t offset) {
    return le16(data[offset], data[offset + 1]);
}

std::vector<std::pair<std::uint8_t, data_type>> split_descriptors(const data_type &desc) {
    std::vector<std::pair<std::uint8_t, data_type>> parts;
    for (std::size_t pos = 0; pos + 2 <= desc.size();) {
        const auto length = desc[pos];
        if (length < 2 || pos + length > desc.size()) {
            break;
        }
        parts.emplace_back(desc[pos + 1], data_type(desc.begin() + pos, desc.begin() + pos + length));
        pos += length;
    }
    return parts;
}

std::wstring decode_string_descriptor(const data_type &desc) {
    std::wstring result;
    for (std::size_t i = 2; i + 1 < desc.size(); i += 2) {
        result.push_back(static_cast<wchar_t>(desc[i] | (desc[i + 1] << 8)));
    }
    return result;
}

} // namespace

// ==================== Device_Qualifier / BOS ====================

TEST(StandardRequest, ConfigurationDescriptorKeepsClassBlockAbove255Bytes) {
    UsbInterface interface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {},
    };
    auto device = UsbDevice::make("1-1", 0x1234, 0x5680, {interface});
    DeviceHandler core{*device};
    auto handler = std::make_shared<LargeClassDescriptorHandler>(device->interfaces[0]);
    core.bind_interface(0, std::static_pointer_cast<VirtualInterfaceHandler>(handler));
    ASSERT_FALSE(core.setup_interface_handlers());

    std::array<std::uint8_t, 512> out{};
    const auto total = core.copy_configuration_descriptor(out);
    // 9 字节配置头 + 9 字节接口描述符 + 300 字节类描述符
    EXPECT_EQ(total, 318u);
    EXPECT_EQ(static_cast<std::uint16_t>(out[2] | (out[3] << 8)), total);
    // 类描述符块的后半段必须真实存在，不能被截到 255
    EXPECT_EQ(out[9 + 9 + 254], static_cast<std::uint8_t>(254));
    EXPECT_EQ(out[9 + 9 + 299], static_cast<std::uint8_t>(299));

    // 主机只请求 9 字节时仍要返回完整 wTotalLength
    std::array<std::uint8_t, 9> header{};
    EXPECT_EQ(core.copy_configuration_descriptor(header), total);
    EXPECT_EQ(static_cast<std::uint16_t>(header[2] | (header[3] << 8)), total);
}

TEST(StandardRequest, ClassDescriptorGetDescriptorClampsToRequestLength) {
    UsbInterface interface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {},
    };
    auto device = UsbDevice::make("1-1", 0x1234, 0x5680, {interface});
    DeviceHandler core{*device};
    auto handler = std::make_shared<LargeClassDescriptorHandler>(device->interfaces[0]);
    core.bind_interface(0, std::static_pointer_cast<VirtualInterfaceHandler>(handler));
    ASSERT_FALSE(core.setup_interface_handlers());

    // 接口 recipient 的 GET_DESCRIPTOR(CS_INTERFACE)：handler 的拷贝函数
    // 返回完整 300 字节，但控制传输只能回 wLength 指定的长度
    std::array<std::uint8_t, 16> buffer{};
    SetupPacket setup{
            .request_type = 0x81,
            .request = static_cast<std::uint8_t>(StandardRequest::GetDescriptor),
            .value = static_cast<std::uint16_t>(CS_INTERFACE << 8),
            .index = 0,
            .length = static_cast<std::uint16_t>(buffer.size()),
    };
    const auto result = core.control(setup, {}, buffer);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, buffer.size());
    EXPECT_EQ(buffer[15], 15);
}

TEST(StandardRequest, FullSpeedHasNoDeviceQualifier) {
    Env env(UsbSpeed::Full);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 64> buffer{};
    EXPECT_EQ(env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::DeviceQualifier), 0, 0,
                                 buffer)
                      .action,
              ControlAction::Stall);
}

TEST(StandardRequest, HighSpeedReturnsDeviceQualifier) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 64> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::DeviceQualifier),
                                           0, 0, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 10u);
    EXPECT_EQ(buffer[0], 0x0A);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::DeviceQualifier));
}

TEST(StandardRequest, BcdUsb20HasNoBos) {
    Env env(UsbSpeed::High, {2, 0, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 64> buffer{};
    EXPECT_EQ(env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::BOS), 0, 0, buffer).action,
              ControlAction::Stall);
}

TEST(StandardRequest, BcdUsb210ReturnsBosWithoutSsCapability) {
    Env env(UsbSpeed::High, {2, 1, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 64> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::BOS), 0, 0, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 12u);
    EXPECT_EQ(buffer[0], 0x05);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::BOS));
    EXPECT_EQ(le16(buffer[2], buffer[3]), 12u);
    EXPECT_EQ(buffer[4], 1); // bNumCapabilities
}

TEST(StandardRequest, SuperSpeedBosContainsSsCapability) {
    Env env(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 64> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::BOS), 0, 0, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 22u);
    EXPECT_EQ(le16(buffer[2], buffer[3]), 22u);
    EXPECT_EQ(buffer[4], 2); // USB 2.0 Extension + SuperSpeed

    // 退出时延取最小非零值（01H / 0001H），0 在 Linux 里会关闭 LPM
    const data_type expect_ss{0x0A, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x03, 0x01, 0x01, 0x00};
    const data_type actual_ss(buffer.begin() + 12, buffer.begin() + result.length);
    EXPECT_EQ(actual_ss, expect_ss);
}

TEST(StandardRequest, SuperSpeedHasNoDeviceQualifierOrOtherSpeed) {
    Env env(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 64> buffer{};
    EXPECT_EQ(env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::DeviceQualifier), 0, 0,
                                 buffer)
                      .action,
              ControlAction::Stall);
    EXPECT_EQ(env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::OtherSpeedConfiguration),
                                 0, 0, buffer)
                      .action,
              ControlAction::Stall);
}

// ==================== 设备描述符 ====================

TEST(StandardRequest, SuperSpeedDeviceDescriptorUsesExponentForEp0) {
    Env env(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 18> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::Device), 0, 0,
                                           buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 18u);
    EXPECT_EQ(buffer[7], 9); // USB 3.0 §9.6.1：唯一合法值 9（512 字节）
}

TEST(StandardRequest, FullSpeedDeviceDescriptorUsesActualEp0Size) {
    Env env(UsbSpeed::Full);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 18> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::Device), 0, 0,
                                           buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[7], 64);
}

TEST(StandardRequest, SuperSpeedDeviceDescriptorReportsBcdUsb30) {
    Env env(UsbSpeed::Super, {2, 0, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 18> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::Device), 0, 0,
                                           buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(le16(buffer[2], buffer[3]), 0x0300);

    std::array<std::uint8_t, 64> bos{};
    EXPECT_EQ(env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::BOS), 0, 0, bos).action,
              ControlAction::DataIn);
}

TEST(StandardRequest, BcdDeviceIsFullBcdValue) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {}, {2, 3, 4});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 18> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::Device), 0, 0,
                                           buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[12], 0x34);
    EXPECT_EQ(buffer[13], 0x02);
}

TEST(StandardRequest, SuperSpeedBosUsb20ExtensionSetsLpmBit) {
    Env env(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 64> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::BOS), 0, 0, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 22u);
    // USB 2.0 Extension 的 bmAttributes 在偏移 8..11（小端），bit1 = LPM
    EXPECT_EQ(buffer[8], 0x02);
    EXPECT_EQ(buffer[9], 0x00);
    EXPECT_EQ(buffer[10], 0x00);
    EXPECT_EQ(buffer[11], 0x00);
}

TEST(StandardRequest, WirelessEp0UsesHighSpeedPacketSize) {
    Env env(UsbSpeed::Wireless, {2, 0, 0});
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 18> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::Device), 0, 0,
                                           buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(buffer[7], 64);
}

// ==================== 配置描述符（SuperSpeed 伴随） ====================

namespace {

UsbEndpoint endpoint_of_type(std::uint8_t address, EndpointAttributes type, std::uint16_t packet_size,
                             std::uint8_t interval, std::uint8_t max_burst = 0) {
    return UsbEndpoint{.address = address,
                       .attributes = static_cast<std::uint8_t>(type),
                       .max_packet_size = packet_size,
                       .interval = interval,
                       .max_burst = max_burst};
}

std::vector<std::uint16_t> endpoint_packet_sizes(const data_type &desc) {
    std::vector<std::uint16_t> sizes;
    for (const auto &part: split_descriptors(desc)) {
        if (part.first == static_cast<std::uint8_t>(DescriptorType::Endpoint)) {
            sizes.push_back(le16(part.second, 4));
        }
    }
    return sizes;
}

data_type get_configuration_descriptor(Env &env) {
    std::array<std::uint8_t, 1024> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::Configuration),
                                           0, 0, buffer);
    EXPECT_EQ(result.action, ControlAction::DataIn);
    return data_type(buffer.begin(), buffer.begin() + result.length);
}

} // namespace

TEST(StandardRequest, OtherSpeedConfigurationUsesFullSpeedPacketSizes) {
    // USB 2.0 §9.6.4：高速设备的另一速度 = 全速：Bulk/Interrupt 最大 64，
    // ISO 最大 1023，且没有每微帧多事务编码
    Env env(UsbSpeed::High, {2, 0, 0},
            {interface_with_endpoints({
                    endpoint_of_type(0x81, EndpointAttributes::Bulk, 512, 0),
                    endpoint_of_type(0x82, EndpointAttributes::Interrupt, 512, 10),
                    endpoint_of_type(0x83, EndpointAttributes::Isochronous, 1024, 1),
            })});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());

    std::array<std::uint8_t, 1024> buffer{};
    const auto result = env.get_descriptor(
            0x80, static_cast<std::uint8_t>(DescriptorType::OtherSpeedConfiguration), 0, 0, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    const data_type desc(buffer.begin(), buffer.begin() + result.length);
    ASSERT_GE(desc.size(), 2u);
    EXPECT_EQ(desc[1], static_cast<std::uint8_t>(DescriptorType::OtherSpeedConfiguration));

    const auto sizes = endpoint_packet_sizes(desc);
    ASSERT_EQ(sizes.size(), 3u);
    EXPECT_EQ(sizes[0], 64u);   // Bulk 512 → 64
    EXPECT_EQ(sizes[1], 64u);   // Interrupt 512 → 64
    EXPECT_EQ(sizes[2], 1023u); // ISO 1024 → 1023
}

TEST(StandardRequest, SuperSpeedConfigurationInsertsBulkCompanion) {
    // USB 3.0 §9.6.5/§9.6.7：每个非 EP0 端点后紧跟 Endpoint Companion；
    // §9.6.6：SuperSpeed Bulk 的 wMaxPacketSize 固定 1024；
    // §9.6.3：bMaxPower 以 8mA 为单位（500mA → 63）
    Env env(UsbSpeed::Super, {3, 0, 0},
            {interface_with_endpoints({
                    endpoint_of_type(0x81, EndpointAttributes::Bulk, 512, 0, 3),
                    endpoint_of_type(0x02, EndpointAttributes::Bulk, 512, 0),
            })});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());

    const auto desc = get_configuration_descriptor(env);
    ASSERT_GE(desc.size(), 9u);
    EXPECT_EQ(desc[8], 63); // 500mA / 8mA
    EXPECT_EQ(le16(desc, 2), desc.size());
    EXPECT_EQ(desc.size(), 9u + 9u + 2u * (7u + 6u));

    const auto parts = split_descriptors(desc);
    ASSERT_EQ(parts.size(), 6u);
    EXPECT_EQ(parts[2].first, static_cast<std::uint8_t>(DescriptorType::Endpoint));
    ASSERT_EQ(parts[2].second.size(), 7u);
    EXPECT_EQ(le16(parts[2].second, 4), 1024);
    EXPECT_EQ(parts[3].first, static_cast<std::uint8_t>(DescriptorType::SsEndpointCompanion));
    EXPECT_EQ(parts[3].second, (data_type{0x06, 0x30, 0x03, 0x00, 0x00, 0x00}));

    EXPECT_EQ(parts[4].first, static_cast<std::uint8_t>(DescriptorType::Endpoint));
    EXPECT_EQ(le16(parts[4].second, 4), 1024);
}

TEST(StandardRequest, SuperSpeedInterruptCompanionReservesServiceIntervalBytes) {
    // USB 3.0 §9.6.7 Table 9-20：wBytesPerInterval = (bMaxBurst+1) * wMaxPacketSize
    Env env(UsbSpeed::Super, {3, 0, 0},
            {interface_with_endpoints({
                    endpoint_of_type(0x81, EndpointAttributes::Interrupt, 16, 1, 1),
                    endpoint_of_type(0x82, EndpointAttributes::Interrupt, 16, 1),
            })});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());

    const auto parts = split_descriptors(get_configuration_descriptor(env));
    ASSERT_EQ(parts.size(), 6u);
    EXPECT_EQ(le16(parts[2].second, 4), 1024);
    EXPECT_EQ(parts[3].second, (data_type{0x06, 0x30, 0x01, 0x00, 0x00, 0x08}));
    EXPECT_EQ(le16(parts[4].second, 4), 16);
    EXPECT_EQ(parts[5].second, (data_type{0x06, 0x30, 0x00, 0x00, 0x10, 0x00}));
}

TEST(StandardRequest, HighSpeedConfigurationHasNoCompanion) {
    Env env(UsbSpeed::High, {2, 0, 0},
            {interface_with_endpoints({
                    endpoint_of_type(0x81, EndpointAttributes::Bulk, 512, 0),
            })});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());

    const auto desc = get_configuration_descriptor(env);
    EXPECT_EQ(desc[8], 0xFA); // 500mA / 2mA
    const auto parts = split_descriptors(desc);
    ASSERT_EQ(parts.size(), 3u);
    EXPECT_EQ(parts[2].first, static_cast<std::uint8_t>(DescriptorType::Endpoint));
    EXPECT_EQ(le16(parts[2].second, 4), 512);
}

// ==================== 设备状态（remote wakeup） ====================

TEST(StandardRequest, RemoteWakeupNotSupportedByDefault) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    EXPECT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                           SetupPacket::USB_DEVICE_REMOTE_WAKEUP)
                      .action,
              ControlAction::Stall);

    std::array<std::uint8_t, 2> status{0xFF, 0xFF};
    const auto result = env.get_status(0x80, 0, status);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(le16(status[0], status[1]), 0u);
}

TEST(StandardRequest, RemoteWakeupStateFollowsFeatures) {
    Env env(UsbSpeed::High);
    env.core->set_remote_wakeup_support(true);
    ASSERT_TRUE(env.setup());

    EXPECT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                           SetupPacket::USB_DEVICE_REMOTE_WAKEUP)
                      .action,
              ControlAction::Handled);
    std::array<std::uint8_t, 2> status{};
    ASSERT_EQ(env.get_status(0x80, 0, status).action, ControlAction::DataIn);
    EXPECT_EQ(le16(status[0], status[1]), 0x0002u);

    EXPECT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::ClearFeature),
                           SetupPacket::USB_DEVICE_REMOTE_WAKEUP)
                      .action,
              ControlAction::Handled);
    ASSERT_EQ(env.get_status(0x80, 0, status).action, ControlAction::DataIn);
    EXPECT_EQ(le16(status[0], status[1]), 0u);
}

TEST(StandardRequest, RemoteWakeupBitReflectedInConfigurationDescriptor) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    const auto without = get_configuration_descriptor(env);
    ASSERT_GE(without.size(), 8u);
    EXPECT_EQ(without[7], 0x80); // bus powered

    env.core->set_remote_wakeup_support(true);
    const auto with = get_configuration_descriptor(env);
    ASSERT_GE(with.size(), 8u);
    EXPECT_EQ(with[7], 0xA0); // bus powered + remote wakeup
}

TEST(StandardRequest, UnsupportedDeviceFeatureStalls) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    EXPECT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                           SetupPacket::USB_DEVICE_TEST_MODE)
                      .action,
              ControlAction::Stall);
}

TEST(StandardRequest, InterfaceFeatureRequestsStall) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {bulk_interface()});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    EXPECT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetFeature)).action,
              ControlAction::Stall);
    EXPECT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::ClearFeature)).action,
              ControlAction::Stall);
}

// ==================== 端点 HALT ====================

TEST(StandardRequest, EndpointHaltSetGetClearThroughControl) {
    Env env(UsbSpeed::High, {2, 0, 0}, {bulk_interface()});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    EXPECT_EQ(env.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                                    SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Handled);
    EXPECT_TRUE(env.core->is_endpoint_halted(0x81));

    std::array<std::uint8_t, 2> status{};
    ASSERT_EQ(env.get_status(0x82, 0x81, status).action, ControlAction::DataIn);
    EXPECT_EQ(le16(status[0], status[1]), 1u);

    EXPECT_EQ(env.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::ClearFeature),
                                    SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Handled);
    EXPECT_FALSE(env.core->is_endpoint_halted(0x81));
}

TEST(StandardRequest, IsochronousEndpointCannotBeHalted) {
    // USB 2.0 §9.4.5：Halt 只为中断和 Bulk 端点实现，等时端点回 Request Error
    Env env(UsbSpeed::High, {2, 0, 0},
            {interface_with_endpoints({
                    endpoint_of_type(0x81, EndpointAttributes::Isochronous, 1024, 1),
            })});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    EXPECT_EQ(env.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                                    SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Stall);
    EXPECT_FALSE(env.core->is_endpoint_halted(0x81));

    EXPECT_EQ(env.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::ClearFeature),
                                    SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Stall);
}

TEST(StandardRequest, UnknownEndpointFeatureStalls) {
    Env env(UsbSpeed::High, {2, 0, 0}, {bulk_interface()});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    EXPECT_EQ(env.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SetFeature), 0x0001, 0x81)
                      .action,
              ControlAction::Stall);
}

TEST(StandardRequest, SetConfigurationResetsEndpointHalt) {
    Env env(UsbSpeed::High, {2, 0, 0}, {bulk_interface()});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    ASSERT_EQ(env.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                                    SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Handled);
    ASSERT_TRUE(env.core->is_endpoint_halted(0x81));

    // USB 2.0 §9.4.5：SET_CONFIGURATION 之后所有端点 Halt 必须清零
    ASSERT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1).action,
              ControlAction::Handled);
    EXPECT_FALSE(env.core->is_endpoint_halted(0x81));
}

TEST(StandardRequest, SetInterfaceResetsEndpointHalt) {
    Env env(UsbSpeed::High, {2, 0, 0}, {two_alt_interface()});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    ASSERT_EQ(env.standard_endpoint(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                                    SetupPacket::USB_ENDPOINT_HALT, 0x81)
                      .action,
              ControlAction::Handled);
    ASSERT_TRUE(env.core->is_endpoint_halted(0x81));

    ASSERT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 0, 0).action,
              ControlAction::Handled);
    EXPECT_FALSE(env.core->is_endpoint_halted(0x81));
}

// ==================== 配置 / alt 状态 ====================

namespace {

/// 记录配置/alt 通知，用来区分两个标准请求的路由
struct RecordingHandler : VirtualInterfaceHandler {
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    void on_configuration(std::uint8_t configuration) override {
        configurations.push_back(configuration);
    }

    void on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) override {
        alts.emplace_back(interface_number, alternate_setting);
    }

    std::vector<std::uint8_t> configurations;
    std::vector<std::pair<std::uint8_t, std::uint8_t>> alts;
};

/// 记录接口级类请求落到哪个 handler
struct RoutingHandler : NoopHandler {
    using NoopHandler::NoopHandler;

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t>) override {
        last_class_value = setup.value;
        return ControlResult::handled();
    }

    std::uint16_t last_class_value = 0;
};

} // namespace

TEST(StandardRequest, InRequestClampedToWLength) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 1> buffer{};
    const auto result = env.get_status(0x80, 0, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 1u);
}

TEST(StandardRequest, ReservedRequestTypeStalls) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    EXPECT_EQ(env.control(0x60, 0, 0, 0).action, ControlAction::Stall);
}

TEST(StandardRequest, SetConfigurationZeroUnconfiguresDevice) {
    Env env(UsbSpeed::Full);
    ASSERT_TRUE(env.setup());

    ASSERT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1).action,
              ControlAction::Handled);
    std::array<std::uint8_t, 1> buffer{0xFF};
    ASSERT_EQ(env.control(0x80, static_cast<std::uint8_t>(StandardRequest::GetConfiguration), 0, 0, {},
                          buffer)
                      .action,
              ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 1);

    ASSERT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 0).action,
              ControlAction::Handled);
    ASSERT_EQ(env.control(0x80, static_cast<std::uint8_t>(StandardRequest::GetConfiguration), 0, 0, {},
                          buffer)
                      .action,
              ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 0);
}

TEST(StandardRequest, SetConfigurationResetsAlternateSettings) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {two_alt_interface()});
    auto handler = env.core->bind_interface<RecordingHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    ASSERT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0).action,
              ControlAction::Handled);
    EXPECT_EQ(env.device->interfaces[0].current_altsetting, 1);
    ASSERT_EQ(handler->alts.size(), 1u);
    EXPECT_EQ(handler->alts[0].second, 1);

    // 配置事件只发 on_configuration，不伪装成 alt 0 事件
    handler->alts.clear();
    ASSERT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1).action,
              ControlAction::Handled);
    EXPECT_EQ(env.device->interfaces[0].current_altsetting, 0);
    EXPECT_TRUE(handler->alts.empty());
    ASSERT_FALSE(handler->configurations.empty());
    EXPECT_EQ(handler->configurations.back(), 1);
}

TEST(StandardRequest, FailedAltSettingKeepsAltAndModelInSync) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {two_alt_interface()});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    ASSERT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0).action,
              ControlAction::Handled);
    ASSERT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 2, 0).action,
              ControlAction::Stall);

    std::array<std::uint8_t, 1> buffer{0xFF};
    ASSERT_EQ(env.control(0x81, static_cast<std::uint8_t>(StandardRequest::GetInterface), 0, 0, {}, buffer)
                      .action,
              ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 1);
    EXPECT_EQ(env.device->interfaces[0].current_altsetting, 1);
}

TEST(StandardRequest, EmptyEndpointInterfaceAcceptsAltZero) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {UsbInterface{}});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    EXPECT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 0, 0).action,
              ControlAction::Handled);
    EXPECT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 0).action,
              ControlAction::Stall);
}

TEST(StandardRequest, InterfaceRequestsRouteByInterfaceNumber) {
    // 接口号与数组下标不一致：请求必须按 bInterfaceNumber 路由
    Env env(UsbSpeed::Full, {2, 0, 0},
            {two_alt_interface(0x81, 0x83), two_alt_interface(0x82, 0x84)});
    env.device->interfaces[0].interface_number = 5;
    env.device->interfaces[1].interface_number = 2;
    auto five = env.core->bind_interface<RoutingHandler>(0);
    auto two = env.core->bind_interface<RoutingHandler>(1);
    ASSERT_TRUE(env.setup());
    env.configure();

    // SET_INTERFACE 发往接口号 2（数组下标 1）
    ASSERT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 1, 2).action,
              ControlAction::Handled);
    EXPECT_EQ(env.device->interfaces[1].current_altsetting, 1);
    EXPECT_EQ(env.device->interfaces[0].current_altsetting, 0);

    // GET_INTERFACE 发往接口号 2，必须返回 1
    std::array<std::uint8_t, 1> buffer{0xFF};
    ASSERT_EQ(env.control(0x81, static_cast<std::uint8_t>(StandardRequest::GetInterface), 0, 2, {}, buffer)
                      .action,
              ControlAction::DataIn);
    EXPECT_EQ(buffer[0], 1);

    // 类请求发往接口号 5（数组下标 0）
    ASSERT_EQ(env.control(0x21, 0x09, 0x1234, 5).action, ControlAction::Handled);
    EXPECT_EQ(five->last_class_value, 0x1234u);
    EXPECT_EQ(two->last_class_value, 0u);

    // 不存在的接口号必须 STALL
    EXPECT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 0, 3).action,
              ControlAction::Stall);
    std::array<std::uint8_t, 1> missing{};
    EXPECT_EQ(env.control(0x81, static_cast<std::uint8_t>(StandardRequest::GetInterface), 0, 3, {}, missing)
                      .action,
              ControlAction::Stall);
}

// ==================== 描述符 / 字符串 ====================

namespace {

/// 额外登记一个自定义字符串
struct ExtraStringInterface : NoopHandler {
    using NoopHandler::NoopHandler;

    std::error_code on_setup_interface_handlers() override {
        if (extra_index == 0) {
            auto index = get_string_pool().try_new_string(L"Vendor Extra");
            if (!index) {
                return make_error_code(ErrorType::STRING_POOL_FULL);
            }
            extra_index = *index;
        }
        return VirtualInterfaceHandler::on_setup_interface_handlers();
    }

    std::uint8_t extra_index = 0;
};

/// 返回“数据 + EPIPE”的违约接口 handler
struct FailingDescriptorInterface : NoopHandler {
    using NoopHandler::NoopHandler;

    std::size_t copy_descriptor(std::uint8_t, std::uint8_t, std::span<std::uint8_t> out,
                                std::uint32_t *p_status) override {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        const std::array<std::uint8_t, 3> data{0x01, 0x02, 0x03};
        const auto length = std::min(out.size(), data.size());
        std::copy_n(data.begin(), length, out.begin());
        return data.size();
    }
};

} // namespace

TEST(StandardRequest, StringDescriptorUsesWIndexAsLanguageId) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 255> buffer{};

    // 索引 0 返回 LANGID 列表（USB 2.0 §9.6.7）
    const auto lang = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String), 0, 0,
                                         buffer);
    ASSERT_EQ(lang.action, ControlAction::DataIn);
    ASSERT_EQ(lang.length, 4u);
    EXPECT_EQ(buffer[0], 4);
    EXPECT_EQ(buffer[2], 0x09);
    EXPECT_EQ(buffer[3], 0x04);

    // 正确 LANGID 返回字符串（索引 2 = manufacturer）
    const auto manufacturer = env.get_descriptor(
            0x80, static_cast<std::uint8_t>(DescriptorType::String), 2, 0x0409, buffer);
    ASSERT_EQ(manufacturer.action, ControlAction::DataIn);
    EXPECT_GT(manufacturer.length, 2u);

    // 不支持的 LANGID 回 STALL
    EXPECT_EQ(env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String), 2, 0x0407,
                                 buffer)
                      .action,
              ControlAction::Stall);
}

TEST(StandardRequest, LongStringDescriptorTruncatesTo255Bytes) {
    Env env(UsbSpeed::High);
    const auto index = env.core->get_string_pool().new_string(std::wstring(200, L'A'));
    ASSERT_NE(index, 0);
    ASSERT_TRUE(env.setup());

    std::array<std::uint8_t, 255> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String), index,
                                           0x0409, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(result.length, 254u);
    EXPECT_EQ(buffer[0], 254);
    EXPECT_EQ(buffer[1], static_cast<std::uint8_t>(DescriptorType::String));
}

TEST(StandardRequest, InterfaceStringUsesDeviceStringPool) {
    Env env(UsbSpeed::High, {2, 0, 0}, {UsbInterface{.interface_string = L"Named Interface"}});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());

    const auto index = env.core->interface_string_index(0);
    ASSERT_NE(index, 0);
    std::optional<std::wstring> stored;
    env.core->get_string_pool().with_string(index, [&](const std::wstring &value) { stored = value; });
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(*stored, L"Named Interface");

    std::array<std::uint8_t, 255> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String), index,
                                           0x0409, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(decode_string_descriptor(data_type(buffer.begin(), buffer.begin() + result.length)),
              L"Named Interface");
}

TEST(StandardRequest, InterfaceStringIndexZeroWhenUnnamed) {
    Env env(UsbSpeed::High, {2, 0, 0}, {UsbInterface{}});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    EXPECT_EQ(env.core->interface_string_index(0), 0);
}

TEST(StandardRequest, SameInterfaceStringSharesStringIndex) {
    Env env(UsbSpeed::High, {2, 0, 0},
            {UsbInterface{.interface_string = L"Shared HID"},
             UsbInterface{.interface_number = 1, .interface_string = L"Shared HID"}});
    env.core->bind_interface<NoopHandler>(0);
    env.core->bind_interface<NoopHandler>(1);
    ASSERT_TRUE(env.setup());

    const auto first = env.core->interface_string_index(0);
    const auto second = env.core->interface_string_index(1);
    ASSERT_NE(first, 0);
    EXPECT_EQ(first, second);
}

TEST(StandardRequest, InterfaceCanRegisterExtraStrings) {
    Env env(UsbSpeed::High, {2, 0, 0}, {UsbInterface{.interface_string = L"Named Interface"}});
    auto handler = env.core->bind_interface<ExtraStringInterface>(0);
    ASSERT_TRUE(env.setup());

    const auto interface_index = env.core->interface_string_index(0);
    ASSERT_NE(interface_index, 0);
    ASSERT_NE(handler->extra_index, 0);
    EXPECT_NE(interface_index, handler->extra_index);

    std::array<std::uint8_t, 255> buffer{};
    const auto result = env.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String),
                                           handler->extra_index, 0x0409, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    EXPECT_EQ(decode_string_descriptor(data_type(buffer.begin(), buffer.begin() + result.length)),
              L"Vendor Extra");

    // 重复 setup 不能重复占索引
    const auto extra_index = handler->extra_index;
    ASSERT_TRUE(env.setup());
    EXPECT_EQ(env.core->interface_string_index(0), interface_index);
    EXPECT_EQ(handler->extra_index, extra_index);
}

TEST(StandardRequest, EachDeviceOwnsItsStringPool) {
    Env one(UsbSpeed::High, {2, 0, 0}, {UsbInterface{.interface_string = L"Interface One"}});
    Env two(UsbSpeed::High, {2, 0, 0}, {UsbInterface{.interface_string = L"Interface Two"}});
    one.core->bind_interface<NoopHandler>(0);
    two.core->bind_interface<NoopHandler>(0);
    one.core->change_string_configuration(L"Config One");
    two.core->change_string_configuration(L"Config Two");
    ASSERT_TRUE(one.setup());
    ASSERT_TRUE(two.setup());

    std::array<std::uint8_t, 255> buffer{};
    auto desc_one = one.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String), 1, 0x0409,
                                       buffer);
    ASSERT_EQ(desc_one.action, ControlAction::DataIn);
    EXPECT_EQ(decode_string_descriptor(data_type(buffer.begin(), buffer.begin() + desc_one.length)),
              L"Config One");

    auto desc_two = two.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String), 1, 0x0409,
                                       buffer);
    ASSERT_EQ(desc_two.action, ControlAction::DataIn);
    EXPECT_EQ(decode_string_descriptor(data_type(buffer.begin(), buffer.begin() + desc_two.length)),
              L"Config Two");

    // 接口名各用各设备的池
    const auto index_one = one.core->interface_string_index(0);
    const auto index_two = two.core->interface_string_index(0);
    ASSERT_EQ(index_one, index_two);
    desc_one = one.get_descriptor(0x80, static_cast<std::uint8_t>(DescriptorType::String), index_one, 0x0409,
                                  buffer);
    ASSERT_EQ(desc_one.action, ControlAction::DataIn);
    EXPECT_EQ(decode_string_descriptor(data_type(buffer.begin(), buffer.begin() + desc_one.length)),
              L"Interface One");
}

TEST(StandardRequest, UnknownDescriptorTypeStalls) {
    // USB 2.0 §9.4.3：不支持的描述符回 Request Error，且不能带数据阶段
    Env env(UsbSpeed::Full);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 8> buffer{};
    const auto result = env.get_descriptor(0x80, 0x99, 0, 0, buffer);
    EXPECT_EQ(result.action, ControlAction::Stall);
    EXPECT_EQ(result.length, 0u);
}

TEST(StandardRequest, InterfaceGetDescriptorErrorCarriesNoData) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {UsbInterface{}});
    env.core->bind_interface<FailingDescriptorInterface>(0);
    ASSERT_TRUE(env.setup());

    std::array<std::uint8_t, 8> buffer{};
    const auto result = env.get_descriptor(0x81, 0x22, 0, 0, buffer);
    EXPECT_EQ(result.action, ControlAction::Stall);
    EXPECT_EQ(result.length, 0u);
}

// ==================== SET_DESCRIPTOR / SYNCH_FRAME ====================

namespace {

/// 记录 SET_DESCRIPTOR 收到的数据
struct RecordingDevice : DeviceHandler {
    using DeviceHandler::DeviceHandler;

    void request_set_descriptor(std::uint8_t, std::uint8_t, std::uint16_t, std::uint16_t,
                                std::span<const std::uint8_t> descriptor, std::uint32_t *p_status) override {
        seen.assign(descriptor.begin(), descriptor.end());
        *p_status = 0;
    }

    data_type seen;
};

/// 违约返回“数据 + EPIPE”的设备描述符实现
struct FailingDescriptorDevice : DeviceHandler {
    using DeviceHandler::DeviceHandler;

    std::size_t copy_custom_descriptor(std::uint8_t, std::uint8_t, std::span<std::uint8_t> out,
                                       std::uint32_t *p_status) const override {
        *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
        const std::array<std::uint8_t, 3> data{0x01, 0x02, 0x03};
        const auto length = std::min(out.size(), data.size());
        std::copy_n(data.begin(), length, out.begin());
        return data.size();
    }
};

/// 返回固定帧号的 SYNCH_FRAME 处理器
struct SyncHandler : NoopHandler {
    using NoopHandler::NoopHandler;

    std::optional<ControlResult> request_endpoint_sync_frame(
            const SetupPacket &, std::span<const std::uint8_t>,
            std::span<std::uint8_t> in_buffer) override {
        if (in_buffer.size() < 2) {
            return ControlResult::stall();
        }
        in_buffer[0] = 0x34;
        in_buffer[1] = 0x12;
        return ControlResult::data_in(2);
    }
};

} // namespace

TEST(StandardRequest, SetDescriptorStallsOnSimpleDevice) {
    Env env(UsbSpeed::High);
    ASSERT_TRUE(env.setup());
    EXPECT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetDescriptor), 0x0100).action,
              ControlAction::Stall);
}

TEST(StandardRequest, SetDescriptorTruncatesToReceivedBytes) {
    // 主机声明 wLength=16 但实际只收到 4 字节：不能按声明长度越界构造数据
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {});
    RecordingDevice core(*device);
    ASSERT_FALSE(core.setup_interface_handlers());

    const SetupPacket setup_packet{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetDescriptor),
            .value = 0x0100,
            .index = 0,
            .length = 16,
    };
    const std::array<std::uint8_t, 4> short_data{0xAA, 0xAA, 0xAA, 0xAA};
    EXPECT_EQ(core.control(setup_packet, short_data, {}).action, ControlAction::Handled);
    EXPECT_EQ(core.seen.size(), 4u);

    // 传输层给的缓冲比 wLength 大时只交声明长度，handler 不能读到尾巴
    std::array<std::uint8_t, 20> long_data{};
    EXPECT_EQ(core.control(setup_packet, long_data, {}).action, ControlAction::Handled);
    EXPECT_EQ(core.seen.size(), setup_packet.length);
}

TEST(StandardRequest, DeviceGetDescriptorErrorCarriesNoData) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {});
    FailingDescriptorDevice core(*device);
    ASSERT_FALSE(core.setup_interface_handlers());

    std::array<std::uint8_t, 8> buffer{};
    const auto result = core.control(SetupPacket{.request_type = 0x80,
                                                 .request = static_cast<std::uint8_t>(
                                                         StandardRequest::GetDescriptor),
                                                 .value = 0x0F00,
                                                 .index = 0,
                                                 .length = 8},
                                     {}, buffer);
    EXPECT_EQ(result.action, ControlAction::Stall);
    EXPECT_EQ(result.length, 0u);
}

TEST(StandardRequest, SynchFrameReturnsFrameNumber) {
    Env env(UsbSpeed::High, {2, 0, 0},
            {interface_with_endpoints({
                    endpoint_of_type(0x81, EndpointAttributes::Isochronous, 64, 1),
            })});
    env.core->bind_interface<SyncHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    std::array<std::uint8_t, 2> buffer{};
    const auto result = env.control(0x82, static_cast<std::uint8_t>(StandardRequest::SynchFrame), 0, 0x81,
                                    {}, buffer);
    ASSERT_EQ(result.action, ControlAction::DataIn);
    ASSERT_EQ(result.length, 2u);
    EXPECT_EQ(buffer[0], 0x34);
    EXPECT_EQ(buffer[1], 0x12);
}

// ==================== SET_SEL / SET_ISOCH_DELAY ====================

TEST(StandardRequest, SetSelStoresExitLatencies) {
    // USB 3.0 §9.4.12：数据阶段 U1SEL/U1PEL 各 1 字节、U2SEL/U2PEL 各 2 字节
    Env env(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(env.setup());
    const std::array<std::uint8_t, 6> data{0x0A, 0x14, 0x34, 0x12, 0x78, 0x56};
    ASSERT_EQ(env.control(0x00, static_cast<std::uint8_t>(StandardRequest::SetSel), 0, 0, data, {})
                      .action,
              ControlAction::Handled);
    EXPECT_EQ(env.core->get_u1_system_exit_latency(), 0x0A);
    EXPECT_EQ(env.core->get_u1_device_to_host_latency(), 0x14);
    EXPECT_EQ(env.core->get_u2_system_exit_latency(), 0x1234);
    EXPECT_EQ(env.core->get_u2_device_to_host_latency(), 0x5678);
}

TEST(StandardRequest, SetSelAndIsochDelayRejectMalformedSetup) {
    Env env(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(env.setup());
    const auto set_sel = static_cast<std::uint8_t>(StandardRequest::SetSel);
    const auto set_isoch = static_cast<std::uint8_t>(StandardRequest::SetIsochDelay);

    // SET_SEL 的 wLength 必须是 6
    std::array<std::uint8_t, 8> eight{};
    EXPECT_EQ(env.control(0x00, set_sel, 0, 0, eight, {}).action, ControlAction::Stall);

    // SET_SEL 的 wValue/wIndex 必须是 0
    std::array<std::uint8_t, 6> six{};
    EXPECT_EQ(env.control(0x00, set_sel, 1, 0, six, {}).action, ControlAction::Stall);
    EXPECT_EQ(env.control(0x00, set_sel, 0, 2, six, {}).action, ControlAction::Stall);

    // SET_ISOCH_DELAY 的 wIndex/wLength 必须是 0
    EXPECT_EQ(env.control(0x00, set_isoch, 100, 1).action, ControlAction::Stall);
    EXPECT_EQ(env.control(0x00, set_isoch, 100, 0, std::array<std::uint8_t, 2>{}, {}).action,
              ControlAction::Stall);
}

TEST(StandardRequest, SetSelRejectsInvalidParameters) {
    Env ss(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(ss.setup());
    std::array<std::uint8_t, 6> six{};
    EXPECT_EQ(ss.control(0x00, static_cast<std::uint8_t>(StandardRequest::SetSel), 1, 0, six, {}).action,
              ControlAction::Stall);
    EXPECT_EQ(ss.control(0x00, static_cast<std::uint8_t>(StandardRequest::SetSel), 0, 2, six, {}).action,
              ControlAction::Stall);
    std::array<std::uint8_t, 5> five{};
    EXPECT_EQ(ss.control(0x00, static_cast<std::uint8_t>(StandardRequest::SetSel), 0, 0, five, {}).action,
              ControlAction::Stall);

    // 该请求只对 SuperSpeed 设备有效
    Env hs(UsbSpeed::High, {2, 0, 0});
    ASSERT_TRUE(hs.setup());
    EXPECT_EQ(hs.control(0x00, static_cast<std::uint8_t>(StandardRequest::SetSel), 0, 0, six, {}).action,
              ControlAction::Stall);
}

TEST(StandardRequest, SetIsochDelayStoresValue) {
    Env ss(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(ss.setup());
    ASSERT_EQ(ss.control(0x00, static_cast<std::uint8_t>(StandardRequest::SetIsochDelay), 1200, 0).action,
              ControlAction::Handled);
    EXPECT_EQ(ss.core->get_isoch_delay_ns(), 1200);

    Env hs(UsbSpeed::High, {2, 0, 0});
    ASSERT_TRUE(hs.setup());
    EXPECT_EQ(hs.control(0x00, static_cast<std::uint8_t>(StandardRequest::SetIsochDelay), 1200, 0).action,
              ControlAction::Stall);
}

TEST(StandardRequest, U1U2EnableOnlyInConfiguredSuperSpeedState) {
    Env ss(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(ss.setup());

    // Address 状态（未配置）收到 U1_Enable 必须回 Request Error
    EXPECT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                          SetupPacket::USB_DEVICE_U1_ENABLE)
                      .action,
              ControlAction::Stall);

    ss.configure();
    EXPECT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                          SetupPacket::USB_DEVICE_U1_ENABLE)
                      .action,
              ControlAction::Handled);
    EXPECT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                          SetupPacket::USB_DEVICE_U2_ENABLE)
                      .action,
              ControlAction::Handled);

    std::array<std::uint8_t, 2> status{};
    ASSERT_EQ(ss.get_status(0x80, 0, status).action, ControlAction::DataIn);
    EXPECT_EQ(le16(status[0], status[1]), 0x000C);

    ASSERT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::ClearFeature),
                          SetupPacket::USB_DEVICE_U1_ENABLE)
                      .action,
              ControlAction::Handled);
    ASSERT_EQ(ss.get_status(0x80, 0, status).action, ControlAction::DataIn);
    EXPECT_EQ(le16(status[0], status[1]), 0x0008);

    // LTM 没有在 BOS 里声明能力，必须 STALL
    EXPECT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                          SetupPacket::USB_DEVICE_LTM_ENABLE)
                      .action,
              ControlAction::Stall);

    Env hs(UsbSpeed::High, {2, 0, 0});
    ASSERT_TRUE(hs.setup());
    EXPECT_EQ(hs.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                          SetupPacket::USB_DEVICE_U1_ENABLE)
                      .action,
              ControlAction::Stall);
}

TEST(StandardRequest, SetConfigurationZeroClearsU1U2Enable) {
    Env ss(UsbSpeed::Super, {3, 0, 0});
    ASSERT_TRUE(ss.setup());
    ss.configure();
    ASSERT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                          SetupPacket::USB_DEVICE_U1_ENABLE)
                      .action,
              ControlAction::Handled);
    ASSERT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::SetFeature),
                          SetupPacket::USB_DEVICE_U2_ENABLE)
                      .action,
              ControlAction::Handled);

    ASSERT_EQ(ss.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 0).action,
              ControlAction::Handled);
    std::array<std::uint8_t, 2> status{};
    ASSERT_EQ(ss.get_status(0x80, 0, status).action, ControlAction::DataIn);
    EXPECT_EQ(le16(status[0], status[1]), 0u);
}

TEST(StandardRequest, ReservedSetupFieldsFollowKernelBehavior) {
    // 与内核 gadget 一致：SET_CONFIGURATION/SET_INTERFACE 用完整 wValue，
    // 高字节非 0 天然失败；GET_STATUS 的 wValue 和端点 wIndex 高字节被忽略
    Env env(UsbSpeed::Full, {2, 0, 0}, {bulk_interface()});
    env.core->bind_interface<NoopHandler>(0);
    ASSERT_TRUE(env.setup());
    env.configure();

    EXPECT_EQ(env.standard(static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 0x0101).action,
              ControlAction::Stall);
    EXPECT_EQ(env.standard_interface(static_cast<std::uint8_t>(StandardRequest::SetInterface), 0x0101, 0)
                      .action,
              ControlAction::Stall);

    std::array<std::uint8_t, 2> status{};
    const auto device_status = env.control(0x80, static_cast<std::uint8_t>(StandardRequest::GetStatus), 1,
                                           0, {}, status);
    ASSERT_EQ(device_status.action, ControlAction::DataIn);
    EXPECT_EQ(device_status.length, 2u);

    const auto endpoint_status = env.get_status(0x82, 0x0181, status);
    ASSERT_EQ(endpoint_status.action, ControlAction::DataIn);
    EXPECT_EQ(endpoint_status.length, 2u);
}

// ==================== 错误路径 ====================

TEST(StandardRequest, GetInterfaceForMissingInterfaceStalls) {
    Env env(UsbSpeed::Full);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 1> buffer{};
    EXPECT_EQ(env.control(0x81, static_cast<std::uint8_t>(StandardRequest::GetInterface), 0, 3, {}, buffer)
                      .action,
              ControlAction::Stall);
}

TEST(StandardRequest, ControlRequestToMissingEndpointStalls) {
    Env env(UsbSpeed::Full);
    ASSERT_TRUE(env.setup());
    std::array<std::uint8_t, 2> buffer{};
    EXPECT_EQ(env.get_status(0x82, 0x85, buffer).action, ControlAction::Stall);
}

// ==================== 装配错误 ====================

namespace {

struct SetupFailInterface : NoopHandler {
    using NoopHandler::NoopHandler;

    std::error_code on_setup_interface_handlers() override {
        return make_error_code(ErrorType::TRANSFER_ERROR);
    }
};

} // namespace

TEST(StandardRequest, BindInterfaceValidatesIndex) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {UsbInterface{}});
    DeviceHandler core(*device);

    EXPECT_EQ(core.bind_interface<NoopHandler>(1), nullptr);
    EXPECT_EQ(core.interface_handler(1), nullptr);

    UsbInterface foreign{};
    EXPECT_EQ(core.bind_interface<NoopHandler>(foreign), nullptr);
    EXPECT_EQ(core.interface_handler(0), nullptr);

    auto first = core.bind_interface<NoopHandler>(0);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(core.interface_handler(0), first.get());

    // 同一下标重复绑定：新 handler 生效
    auto second = core.bind_interface<NoopHandler>(0);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(core.interface_handler(0), second.get());
}

TEST(StandardRequest, DuplicateInterfaceNumberRejectedAtSetup) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {UsbInterface{}, UsbInterface{}});
    env.core->bind_interface<NoopHandler>(0);
    env.core->bind_interface<NoopHandler>(1);

    EXPECT_EQ(env.core->setup_interface_handlers(),
              make_error_code(ErrorType::INTERFACE_NUMBER_CONFLICT));

    env.device->assign_interface_numbers();
    EXPECT_FALSE(env.core->setup_interface_handlers());
}

TEST(StandardRequest, SetupPropagatesStringPoolFull) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {UsbInterface{.interface_string = L"Named Interface"}});
    env.core->bind_interface<NoopHandler>(0);
    while (env.core->get_string_pool().try_new_string(L"filler")) {
    }
    EXPECT_EQ(env.core->setup_interface_handlers(), make_error_code(ErrorType::STRING_POOL_FULL));
}

TEST(StandardRequest, SetupPropagatesInterfaceHandlerError) {
    Env env(UsbSpeed::Full, {2, 0, 0}, {UsbInterface{}});
    env.core->bind_interface<SetupFailInterface>(0);
    EXPECT_EQ(env.core->setup_interface_handlers(), make_error_code(ErrorType::TRANSFER_ERROR));
}

TEST(StandardRequest, SetupRejectsEndpointSharedByDifferentHandlers) {
    // 同一端点地址被两个接口声明：数据面无法决定路由，装配阶段必须拒绝
    Env env(UsbSpeed::Full, {2, 0, 0},
            {interface_with_endpoints({bulk_endpoint(0x81)}),
             interface_with_endpoints({bulk_endpoint(0x81)})});
    env.device->assign_interface_numbers();
    env.core->bind_interface<NoopHandler>(0);
    env.core->bind_interface<NoopHandler>(1);

    EXPECT_EQ(env.core->setup_interface_handlers(), make_error_code(ErrorType::ENDPOINT_CONFLICT));
}

TEST(StandardRequest, SetupAllowsSameEndpointAcrossAltSettings) {
    // 同一接口的不同 alt 复用同一端点地址是合法的（UVC 的 alt 1..N）
    Env env(UsbSpeed::High, {2, 0, 0}, {two_alt_interface(0x81, 0x81)});
    env.core->bind_interface<NoopHandler>(0);
    EXPECT_FALSE(env.core->setup_interface_handlers());
}
