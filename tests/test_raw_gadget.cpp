#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/handler/DeviceHandler.h"
#include "usbipdcpp/transport/raw_gadget/EndpointInfo.h"
#include "usbipdcpp/transport/raw_gadget/Gadget.h"
#include "usbipdcpp/transport/raw_gadget/OutRequestLength.h"

// 内核 uapi 头会带进 USB_* 宏（与 SetupPacket 的静态常量同名），必须放在
// 项目头文件之后包含；endpoint_infos_from_raw 是组件内部接口
#include "Internal.h"

using namespace usbipdcpp;
using namespace usbipdcpp::raw_gadget;

namespace {

EndpointCaps caps_of(bool bulk, bool interrupt, bool iso, bool in, bool out) {
    EndpointCaps caps;
    caps.bulk = bulk;
    caps.interrupt = interrupt;
    caps.isochronous = iso;
    caps.in = in;
    caps.out = out;
    return caps;
}

EndpointInfo fixed_endpoint(const std::string &name, std::uint8_t number, EndpointCaps caps,
                            std::uint16_t limit) {
    EndpointInfo info;
    info.name = name;
    info.number = number;
    info.caps = caps;
    info.max_packet_limit = limit;
    return info;
}

EndpointInfo assignable_endpoint(const std::string &name, EndpointCaps caps, std::uint16_t limit) {
    auto info = fixed_endpoint(name, 0, caps, limit);
    info.address_is_assignable = true;
    return info;
}

class NullHandler final : public AbstDeviceHandler {
public:
    using AbstDeviceHandler::AbstDeviceHandler;

    void receive_urb(const TransferRequest &, TransferSource &, UsbEndpoint, usbipdcpp::error_code &) override {
    }

    CancelResult cancel_transfer(std::uint32_t, std::uint32_t) override {
        return CancelResult::NotFound;
    }
};

std::shared_ptr<UsbDevice> make_device(UsbSpeed speed = UsbSpeed::High, bool with_handler = true) {
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {UsbInterface{}}, 1, 1, 0, {}, speed);
    if (with_handler) {
        device->with_handler<NullHandler>();
    }
    return device;
}

} // namespace

TEST(EndpointInfoSupports, ChecksDirectionTypeAndPacketLimit) {
    const auto info = fixed_endpoint("ep1in-bulk", 1, caps_of(true, false, false, true, false), 512);

    EXPECT_TRUE(info.supports(EndpointAttributes::Bulk, true, 64));
    EXPECT_TRUE(info.supports(EndpointAttributes::Bulk, true, 512));
    // 超过 UDC 的 maxpacket_limit 不能承载
    EXPECT_FALSE(info.supports(EndpointAttributes::Bulk, true, 513));
    // 方向、类型都必须匹配
    EXPECT_FALSE(info.supports(EndpointAttributes::Bulk, false, 64));
    EXPECT_FALSE(info.supports(EndpointAttributes::Interrupt, true, 64));
    EXPECT_FALSE(info.supports(EndpointAttributes::Isochronous, true, 64));
}

TEST(EndpointInfosFromRaw, ParsesCapsAndSkipsEp0) {
    usb_raw_eps_info raw{};
    std::memcpy(raw.eps[0].name, "ep0", 4);
    raw.eps[0].addr = 0;
    raw.eps[0].caps.type_control = 1;
    raw.eps[0].caps.dir_in = 1;
    raw.eps[0].caps.dir_out = 1;
    raw.eps[0].limits.maxpacket_limit = 64;

    std::memcpy(raw.eps[1].name, "ep5in-int", 10);
    raw.eps[1].addr = 5;
    raw.eps[1].caps.type_int = 1;
    raw.eps[1].caps.dir_in = 1;
    raw.eps[1].limits.maxpacket_limit = 1024;
    raw.eps[1].limits.max_streams = 3;

    raw.eps[2].addr = USB_RAW_EP_ADDR_ANY;
    raw.eps[2].caps.type_bulk = 1;
    raw.eps[2].caps.dir_out = 1;
    raw.eps[2].limits.maxpacket_limit = 512;

    const auto eps = raw_gadget::endpoint_infos_from_raw(raw, 3);
    ASSERT_EQ(eps.size(), 2u);

    EXPECT_EQ(eps[0].name, "ep5in-int");
    EXPECT_EQ(eps[0].number, 5u);
    EXPECT_FALSE(eps[0].address_is_assignable);
    EXPECT_TRUE(eps[0].caps.interrupt);
    EXPECT_TRUE(eps[0].caps.in);
    EXPECT_FALSE(eps[0].caps.out);
    EXPECT_FALSE(eps[0].caps.bulk);
    EXPECT_EQ(eps[0].max_packet_limit, 1024u);
    EXPECT_EQ(eps[0].max_streams, 3u);

    EXPECT_TRUE(eps[1].address_is_assignable);
    EXPECT_TRUE(eps[1].caps.bulk);
    EXPECT_TRUE(eps[1].caps.out);
    EXPECT_EQ(eps[1].max_packet_limit, 512u);
}

TEST(EndpointInfosFromRaw, HandlesNameWithoutTerminator) {
    usb_raw_eps_info raw{};
    // 16 字节名字字段恰好写满、没有结尾 0，读取不能越界
    std::memcpy(raw.eps[0].name, "0123456789abcdef", USB_RAW_EP_NAME_MAX);
    raw.eps[0].addr = 1;
    raw.eps[0].caps.type_bulk = 1;
    raw.eps[0].caps.dir_in = 1;
    raw.eps[0].limits.maxpacket_limit = 512;

    const auto eps = raw_gadget::endpoint_infos_from_raw(raw, 1);
    ASSERT_EQ(eps.size(), 1u);
    EXPECT_EQ(eps[0].name, "0123456789abcdef");
}

TEST(EndpointPool, UsesFixedAddressWithDirectionBit) {
    raw_gadget::EndpointPool pool(
            {fixed_endpoint("ep1in-bulk", 1, caps_of(true, false, false, true, false), 512)});

    const auto address = pool.allocate(EndpointAttributes::Bulk, true, 512);
    ASSERT_TRUE(address.has_value());
    EXPECT_EQ(*address, 0x81);
    // 同一个固定端点不能分配两次
    EXPECT_FALSE(pool.allocate(EndpointAttributes::Bulk, true, 512).has_value());
}

TEST(EndpointPool, RejectsPacketLargerThanLimit) {
    raw_gadget::EndpointPool pool(
            {fixed_endpoint("ep1in-bulk", 1, caps_of(true, false, false, true, false), 64)});
    EXPECT_FALSE(pool.allocate(EndpointAttributes::Bulk, true, 65).has_value());
    EXPECT_TRUE(pool.allocate(EndpointAttributes::Bulk, true, 64).has_value());
}

TEST(EndpointPool, PrefersFixedEndpointOverAssignable) {
    raw_gadget::EndpointPool pool({
            fixed_endpoint("ep1in-bulk", 1, caps_of(true, false, false, true, false), 512),
            assignable_endpoint("ep-a", caps_of(true, false, false, true, false), 512),
    });

    // 固定端点能承载时优先用它，地址就是 UDC 规定的编号
    const auto first = pool.allocate(EndpointAttributes::Bulk, true, 512);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, 0x81);

    // 剩下的可任意编号端点不能用固定端点的编号
    const auto second = pool.allocate(EndpointAttributes::Bulk, true, 512);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(*second, 0x82);
}

TEST(EndpointPool, AssignableEndpointAvoidsReservedFixedNumbers) {
    // 固定端点是 IN，不参与 OUT 分配，但它的编号 1 仍然不能被 OUT 端点抢走
    raw_gadget::EndpointPool pool({
            fixed_endpoint("ep1in-bulk", 1, caps_of(true, false, false, true, false), 512),
            assignable_endpoint("ep-a", caps_of(true, false, false, false, true), 512),
    });

    const auto address = pool.allocate(EndpointAttributes::Bulk, false, 512);
    ASSERT_TRUE(address.has_value());
    EXPECT_EQ(*address, 0x02);

    // 固定端点仍能按原编号分配
    const auto fixed = pool.allocate(EndpointAttributes::Bulk, true, 512);
    ASSERT_TRUE(fixed.has_value());
    EXPECT_EQ(*fixed, 0x81);
}

TEST(EndpointPool, AssignsDistinctNumbersUntilExhausted) {
    EndpointCaps in_bulk = caps_of(true, false, false, true, false);
    raw_gadget::EndpointPool pool({
            assignable_endpoint("ep-a", in_bulk, 512),
            assignable_endpoint("ep-b", in_bulk, 512),
            assignable_endpoint("ep-c", in_bulk, 512),
    });

    const auto first = pool.allocate(EndpointAttributes::Bulk, true, 512);
    const auto second = pool.allocate(EndpointAttributes::Bulk, true, 512);
    const auto third = pool.allocate(EndpointAttributes::Bulk, true, 512);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    EXPECT_NE(*first, *second);
    EXPECT_NE(*first, *third);
    EXPECT_NE(*second, *third);
    EXPECT_EQ(*first & 0x80, 0x80);
    EXPECT_FALSE(pool.allocate(EndpointAttributes::Bulk, true, 512).has_value());
}

TEST(EndpointPool, SupportsIsochronousEndpoints) {
    raw_gadget::EndpointPool pool(
            {assignable_endpoint("ep-a", caps_of(false, false, true, true, false), 1024)});
    EXPECT_TRUE(pool.allocate(EndpointAttributes::Isochronous, true, 1024).has_value());
    EXPECT_FALSE(pool.allocate(EndpointAttributes::Isochronous, true, 1024).has_value());
    EXPECT_FALSE(pool.allocate(EndpointAttributes::Bulk, true, 1024).has_value());
}

TEST(RawGadgetStart, RejectsDeviceWithoutHandler) {
    auto device = make_device(UsbSpeed::High, false);
    raw_gadget::Gadget gadget(device);
    usbipdcpp::error_code ec;
    gadget.start(ec);
    EXPECT_TRUE(ec);
    EXPECT_FALSE(gadget.is_started());
}

TEST(RawGadgetStart, RejectsWirelessSpeed) {
    auto device = make_device(UsbSpeed::Wireless);
    raw_gadget::Gadget gadget(device);
    usbipdcpp::error_code ec;
    gadget.start(ec);
    EXPECT_TRUE(ec);
    EXPECT_FALSE(gadget.is_started());
}

// ==================== OUT 请求长度（完成提示 → 下一笔 EP_READ） ====================

TEST(RawGadgetOutRequestLength, NoHintFallsBackToOnePacket) {
    EXPECT_EQ(next_out_request_length(0, 64), 64u);
    EXPECT_EQ(next_out_request_length(0, 512), 512u);
    EXPECT_EQ(next_out_request_length(0, 1024), 1024u);
}

TEST(RawGadgetOutRequestLength, ExactMultipleIsUsedAsIs) {
    EXPECT_EQ(next_out_request_length(128, 64), 128u);
    EXPECT_EQ(next_out_request_length(1024, 512), 1024u);
    EXPECT_EQ(next_out_request_length(4096, 512), 4096u);
}

TEST(RawGadgetOutRequestLength, RoundsDownToPacketSize) {
    // 提示不是包长整数倍：只收整包部分，尾巴由主机的短包结束
    EXPECT_EQ(next_out_request_length(100, 64), 64u);
    EXPECT_EQ(next_out_request_length(4097, 512), 4096u);
    EXPECT_EQ(next_out_request_length(1023, 512), 512u);
}

TEST(RawGadgetOutRequestLength, HintSmallerThanPacketStillRequestsOnePacket) {
    EXPECT_EQ(next_out_request_length(1, 64), 64u);
    EXPECT_EQ(next_out_request_length(63, 64), 64u);
    EXPECT_EQ(next_out_request_length(100, 512), 512u);
}

TEST(RawGadgetOutRequestLength, CapsAtMaxRequestLength) {
    EXPECT_EQ(next_out_request_length(max_out_request_length, 512), max_out_request_length);
    EXPECT_EQ(next_out_request_length(max_out_request_length + 1, 64), max_out_request_length);
    // 超过上限后先截断再对齐，不会因为截断产生半个包
    EXPECT_EQ(next_out_request_length(0x20000, 512), max_out_request_length);
    EXPECT_EQ(next_out_request_length(0xFFFF, 512), std::uint32_t{0xFFFF - 0x1FF});
}

TEST(RawGadgetOutRequestLength, ZeroPacketSizeReturnsHintVerbatim) {
    // 端点未启用时 mps 不会为 0；这里只验证不会除零
    EXPECT_EQ(next_out_request_length(0, 0), 0u);
    EXPECT_EQ(next_out_request_length(777, 0), 777u);
}

// 注意：真正打开 /dev/raw-gadget、绑定 UDC、枚举设备的验证不在单测里做
// （依赖内核模块/root，且会改动真实内核状态）。手动 e2e 见
// tests/e2e/raw_gadget/README.md。
