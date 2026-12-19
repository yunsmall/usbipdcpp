// 运行期零堆分配的验收测试：初始化完成后武装全局堆守卫，跑设备栈的稳态
// 路径并断言 0 次分配。需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON 等），
// 默认构建下相关用例跳过

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <vector>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/debug/HeapGuard.h"
#include "usbipdcpp/device/CdcAcmConstants.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/devices/CdcAcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/devices/EcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/devices/PipeHandler.h"
#include "usbipdcpp/device/devices/RndisVirtualInterfaceHandler.h"
#include "usbipdcpp/utils/BuildConfig.h"

#ifdef USBIPDCPP_TEST_HAS_DCD
#include "usbipdcpp/transport/dcd/DcdBackend.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::debug;

namespace {

/// 把分配结果写到进程级变量，阻止编译器把 new/delete 配对优化掉
void *volatile allocation_sink = nullptr;

/// 非拥有 shared_ptr：handler 生命周期由测试栈对象保证，控制块在 arm 前分配
template<typename T>
std::shared_ptr<VirtualInterfaceHandler> non_owned(T &handler) {
    return std::shared_ptr<VirtualInterfaceHandler>(&handler, [](VirtualInterfaceHandler *) {});
}

UsbInterface make_bulk_interface(std::uint8_t in_ep) {
    UsbInterface interface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {{UsbEndpoint{.address = in_ep,
                                       .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                       .max_packet_size = 64,
                                       .interval = 0}}},
    };
    return interface;
}

} // namespace

TEST(HeapGuard, CountsAllocationsOnlyWhileArmed) {
    disarm_heap_guard();

    auto before = heap_allocation_count();
    auto *outside = new int(1);
    allocation_sink = outside;
    delete outside;
    // 未武装时不计数
    EXPECT_EQ(heap_allocation_count(), before);

    arm_heap_guard();
    auto *inside = new int(2);
    allocation_sink = inside;
    delete inside;
    disarm_heap_guard();
    EXPECT_EQ(heap_allocation_count(), 1u);
}

TEST(HeapGuard, RearmResetsCount) {
    arm_heap_guard();
    auto *first = new int(1);
    allocation_sink = first;
    delete first;
    disarm_heap_guard();
    ASSERT_EQ(heap_allocation_count(), 1u);

    arm_heap_guard();
    EXPECT_EQ(heap_allocation_count(), 0u);
    disarm_heap_guard();
}

TEST(HeapGuard, AlignedAndNothrowAllocationsAreCounted) {
    struct alignas(64) OverAligned {
        int value = 0;
    };

    arm_heap_guard();
    auto *aligned = new OverAligned{};
    allocation_sink = aligned;
    delete aligned;
    auto *nothrow = new (std::nothrow) int(3);
    allocation_sink = nothrow;
    delete nothrow;
    disarm_heap_guard();

    EXPECT_EQ(heap_allocation_count(), 2u);
}

TEST(HeapGuard, AbortsWhenConfigured) {
    EXPECT_DEATH(
            {
                arm_heap_guard(true);
                auto *value = new int(1);
                allocation_sink = value;
                delete value;
            },
            "");
}

TEST(ZeroHeap, GenericTransferSteadyStateDoesNotAllocate) {
    if (config::transfer_payload_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_TRANSFER_PAYLOAD_BYTES > 0）";
    }

    // 构造期预热是允许的：构造完成后进入运行期
    GenericTransferOperator op;

    TransferRequest request{};
    request.endpoint = 0x81;
    request.transfer_buffer_length = 64;
    std::array<std::uint8_t, 64> payload{};
    payload.fill(0x5A);

    // 稳态：池里同时占用 4 笔（不超过默认 8 槽），逐笔填充数据后归还
    auto round = [&] {
        std::array<void *, 4> handles{};
        for (auto *&handle: handles) {
            handle = op.alloc_transfer_handle(request);
            EXPECT_NE(handle, nullptr);
        }
        for (auto *handle: handles) {
            if (!handle) {
                continue;
            }
            EXPECT_EQ(op.set_transfer_data(handle, std::span<const std::uint8_t>(payload), 64), 64u);
        }
        for (auto *handle: handles) {
            op.free_transfer_handle(handle);
        }
    };

    // 第一轮放在武装之前：若首次使用仍有惰性分配，它在预热里发生而不是稳态
    round();

    arm_heap_guard();
    round();
    round();
    disarm_heap_guard();

    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, EnumerationDescriptorsDoNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }

    // 构造期完成设备装配和类描述符预构建；枚举阶段只允许读
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {KeyboardHandler::make_interface(0x81)},
                                  1, 1, 0, {}, UsbSpeed::Super);
    device->assign_interface_numbers();
    DeviceHandler core{*device};
    ASSERT_NE(core.bind_interface<KeyboardHandler>(0), nullptr);
    ASSERT_FALSE(core.setup_interface_handlers());

    std::array<std::uint8_t, 1024> full{};
    std::array<std::uint8_t, 9> header{};
    std::uint32_t status = 0;

    auto enumerate = [&] {
        EXPECT_EQ(core.copy_descriptor(static_cast<std::uint8_t>(DescriptorType::Device), 0, full, &status),
                  18u);
        EXPECT_EQ(status, 0u);
        // 主机先读 9 字节配置头是常见流程；返回值必须是完整长度，
        // wTotalLength 也必须是完整值
        const auto total = core.copy_descriptor(static_cast<std::uint8_t>(DescriptorType::Configuration), 0,
                                                header, &status);
        EXPECT_GT(total, header.size());
        EXPECT_EQ(status, 0u);
        EXPECT_EQ(static_cast<std::uint16_t>(header[2] | (header[3] << 8)), total);
        EXPECT_EQ(core.copy_descriptor(static_cast<std::uint8_t>(DescriptorType::Configuration), 0, full,
                                       &status),
                  total);
        EXPECT_EQ(core.copy_string_descriptor(0, core.get_string_language_id(), full, &status), 4u);
        const auto expected_string =
                core.copy_string_descriptor(1, core.get_string_language_id(), std::span<std::uint8_t>{}, &status);
        EXPECT_GT(expected_string, 2u);
        EXPECT_EQ(core.copy_string_descriptor(1, core.get_string_language_id(), full, &status),
                  expected_string);
        EXPECT_EQ(core.copy_descriptor(static_cast<std::uint8_t>(DescriptorType::BOS), 0, full, &status),
                  22u);
        EXPECT_EQ(status, 0u);
        // 控制请求的数据阶段由传输层缓冲提供，处理路径也不能把数据拷进
        // vector：SET_DESCRIPTOR 直接看 span，SET_SEL 只读 6 字节
        const std::array<std::uint8_t, 6> exit_latencies{0x0A, 0x14, 0x34, 0x12, 0x78, 0x56};
        const SetupPacket set_sel{0x00, static_cast<std::uint8_t>(StandardRequest::SetSel), 0, 0,
                                  static_cast<std::uint16_t>(exit_latencies.size())};
        EXPECT_EQ(core.control(set_sel, exit_latencies, {}).action, ControlAction::Handled);
        const std::array<std::uint8_t, 4> descriptor_data{0x11, 0x22, 0x33, 0x44};
        const SetupPacket set_descriptor{0x00, static_cast<std::uint8_t>(StandardRequest::SetDescriptor),
                                         static_cast<std::uint16_t>(
                                                 static_cast<std::uint8_t>(DescriptorType::Device) << 8), 0x0409,
                                         static_cast<std::uint16_t>(descriptor_data.size())};
        EXPECT_EQ(core.control(set_descriptor, descriptor_data, {}).action, ControlAction::Stall);
    };

    enumerate(); // 预热：任何惰性初始化都放在武装之前
    arm_heap_guard();
    enumerate();
    disarm_heap_guard();
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, HidPendingReportQueueDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = KeyboardHandler::make_interface(0x81);
    KeyboardHandler keyboard(interface);

    arm_heap_guard();
    keyboard.press_key(0x04); // A
    keyboard.release_key(0x04);
    disarm_heap_guard();

    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, CdcTxByteStreamDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = CdcAcmDataInterfaceHandler::make_interface(0x81, 0x01);
    CdcAcmDataInterfaceHandler data(interface);
    data.on_connection();

    const std::array<std::uint8_t, 8> payload{1, 2, 3, 4, 5, 6, 7, 8};
    arm_heap_guard();
    const auto written = data.send_data(payload.data(), payload.size());
    disarm_heap_guard();

    EXPECT_EQ(written, payload.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, EcmTxFrameQueueDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    EcmDataInterfaceHandler data(interface, nullptr);
    data.on_connection();

    const std::array<std::uint8_t, 16> frame{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    arm_heap_guard();
    const auto written = data.send_frame(frame.data(), frame.size());
    disarm_heap_guard();

    EXPECT_EQ(written, frame.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, RndisTxFrameQueueDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = RndisDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    RndisDataInterfaceHandler data(interface, nullptr);
    data.on_connection();

    const std::array<std::uint8_t, 16> frame{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    arm_heap_guard();
    const auto written = data.send_frame(frame.data(), frame.size());
    disarm_heap_guard();

    EXPECT_EQ(written, frame.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, PipeInFifoDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = make_bulk_interface(0x81);
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(interface);
    pipe_interface->on_connection();

    const std::array<std::uint8_t, 8> payload{1, 2, 3, 4, 5, 6, 7, 8};
    arm_heap_guard();
    const auto written = pipe.write(0x81, payload, 10);
    disarm_heap_guard();

    EXPECT_EQ(written, payload.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, CdcOutRingDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = CdcAcmDataInterfaceHandler::make_interface(0x81, 0x01);
    CdcAcmDataInterfaceHandler data(interface);
    data.on_connection();

    const std::array<std::uint8_t, 16> payload{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    arm_heap_guard();
    EXPECT_TRUE(data.can_receive(0x01, payload.size()));
    data.on_out(0x01, payload);
    const auto taken = data.try_take_out();
    disarm_heap_guard();

    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->size(), payload.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, EcmOutFrameDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    EcmDataInterfaceHandler data(interface, nullptr);
    data.on_connection();

    // 14 字节 < max packet size，按 ECM 1.2 §3.3.1 是一个完整的短包段
    const std::array<std::uint8_t, 14> frame{0x02, 0x00, 0x00, 0x01, 0x02, 0x03, 0x00,
                                             0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00};
    arm_heap_guard();
    EXPECT_TRUE(data.can_receive(0x01, frame.size()));
    data.on_out(0x01, frame);
    const auto taken = data.try_take_frame();
    disarm_heap_guard();

    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->size(), frame.size());
    EXPECT_EQ((*taken)[0], 0x02);
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, RndisOutFrameDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = RndisDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    RndisDataInterfaceHandler data(interface, nullptr);
    data.on_connection();

    // [MS-RNDIS] §2.2.14：主机方向 24 字节头 + DataOffset(16) 处的帧；
    // message_length = 24 + 14
    std::vector<std::uint8_t> message;
    vector_append_to_le(message, 1u, 38u, 16u, 14u, 0u, 0u);
    const std::array<std::uint8_t, 14> frame{0x02, 0x00, 0x00, 0x01, 0x02, 0x03, 0x00,
                                             0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00};
    message.insert(message.end(), frame.begin(), frame.end());

    arm_heap_guard();
    EXPECT_TRUE(data.can_receive(0x01, message.size()));
    data.on_out(0x01, message);
    const auto taken = data.try_take_frame();
    disarm_heap_guard();

    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->size(), frame.size());
    EXPECT_EQ((*taken)[0], 0x02);
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, EcmOutMultiTransferAssemblyDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = EcmDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    EcmDataInterfaceHandler data(interface, nullptr);
    data.on_connection();

    // 两个满包 + 一个短包：阈值 128 字节处结束一帧（ECM 1.2 §3.3.1）
    const std::array<std::uint8_t, 64> full{};
    const std::array<std::uint8_t, 32> tail{};
    arm_heap_guard();
    EXPECT_TRUE(data.can_receive(0x01, full.size()));
    data.on_out(0x01, full);
    data.on_out(0x01, full);
    EXPECT_TRUE(data.can_receive(0x01, tail.size()));
    data.on_out(0x01, tail);
    const auto taken = data.try_take_frame();
    disarm_heap_guard();

    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->size(), full.size() * 2 + tail.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, RndisOutPartialMessageDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = RndisDataInterfaceHandler::make_interface(0x81, 0x01, 64);
    RndisDataInterfaceHandler data(interface, nullptr);
    data.on_connection();

    std::vector<std::uint8_t> message;
    vector_append_to_le(message, 1u, 38u, 16u, 14u, 0u, 0u);
    const std::array<std::uint8_t, 14> frame{0x02, 0x00, 0x00, 0x01, 0x02, 0x03, 0x00,
                                             0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00};
    message.insert(message.end(), frame.begin(), frame.end());

    arm_heap_guard();
    // 头 + 部分数据两笔到达，跨传输重组不能分配
    EXPECT_TRUE(data.can_receive(0x01, 20));
    data.on_out(0x01, std::span<const std::uint8_t>(message.data(), 20));
    EXPECT_TRUE(data.can_receive(0x01, message.size() - 20));
    data.on_out(0x01, std::span<const std::uint8_t>(message.data() + 20, message.size() - 20));
    const auto taken = data.try_take_frame();
    disarm_heap_guard();

    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->size(), frame.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, PipeOutMultiChunkDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    UsbInterface interface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {{UsbEndpoint{.address = 0x81,
                                       .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                       .max_packet_size = 64,
                                       .interval = 0},
                           UsbEndpoint{.address = 0x01,
                                       .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                       .max_packet_size = 64,
                                       .interval = 0}}},
    };
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(interface);
    pipe_interface->on_connection();

    // 单笔超过一个槽位：固定槽位按 out_message_bytes 拆块
    std::vector<std::uint8_t> payload(config::out_message_bytes + 8, 0x33);
    PipeXfer first;
    PipeXfer second;
    arm_heap_guard();
    EXPECT_TRUE(pipe_interface->can_receive(0x01, payload.size()));
    pipe_interface->on_out(0x01, payload);
    const bool got_first = pipe.read(first, 10);
    const bool got_second = pipe.read(second, 10);
    disarm_heap_guard();

    EXPECT_TRUE(got_first);
    EXPECT_TRUE(got_second);
    EXPECT_EQ(first.data.size(), config::out_message_bytes);
    EXPECT_EQ(second.data.size(), 8u);
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, CdcOutRingWrapDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = CdcAcmDataInterfaceHandler::make_interface(0x81, 0x01);
    CdcAcmDataInterfaceHandler data(interface);
    data.on_connection();

    const std::array<std::uint8_t, 16> payload{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    arm_heap_guard();
    for (int round = 0; round < 4; ++round) {
        EXPECT_TRUE(data.can_receive(0x01, payload.size()));
        data.on_out(0x01, payload);
        const auto taken = data.try_take_out();
        EXPECT_TRUE(taken.has_value());
    }
    disarm_heap_guard();

    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, PipeOutQueueDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    UsbInterface interface{
            .interface_class = 0xFF,
            .interface_subclass = 0,
            .interface_protocol = 0,
            .interface_number = 0,
            .endpoints = {{UsbEndpoint{.address = 0x81,
                                       .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                       .max_packet_size = 64,
                                       .interval = 0},
                           UsbEndpoint{.address = 0x01,
                                       .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                       .max_packet_size = 64,
                                       .interval = 0}}},
    };
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(interface);
    pipe_interface->on_connection();

    const std::array<std::uint8_t, 8> payload{1, 2, 3, 4, 5, 6, 7, 8};
    PipeXfer xfer;
    arm_heap_guard();
    EXPECT_TRUE(pipe_interface->can_receive(0x01, payload.size()));
    pipe_interface->on_out(0x01, payload);
    const bool got = pipe.read(xfer, 10);
    disarm_heap_guard();

    EXPECT_TRUE(got);
    EXPECT_EQ(xfer.ep, 0x01);
    EXPECT_EQ(xfer.data.size(), payload.size());
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, CdcSetLineCodingDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = CdcAcmCommunicationInterfaceHandler::make_interface(0x82);
    CdcAcmCommunicationInterfaceHandler comm(interface);
    const std::array<std::uint8_t, 7> data{0x00, 0xC2, 0x01, 0x00, 0x01, 0x02, 0x08};
    const SetupPacket setup{
            .request_type = 0x21,
            .request = static_cast<std::uint8_t>(CdcAcmRequest::SetLineCoding),
            .value = 0,
            .index = 0,
            .length = static_cast<std::uint16_t>(data.size()),
    };
    std::array<std::uint8_t, 7> in_buffer{};

    arm_heap_guard();
    const auto result = comm.on_control(setup, data, in_buffer);
    disarm_heap_guard();

    EXPECT_EQ(result.action, ControlAction::Handled);
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, MscInquiryDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = MscBulkOnlyHandler::make_interface(0x81, 0x01);
    MscBulkOnlyHandler handler(interface, nullptr);
    handler.on_connection();

    CBW cbw{};
    cbw.dCBWSignature = CBW_SIGNATURE;
    cbw.dCBWTag = 1;
    cbw.dCBWDataTransferLength = 36;
    cbw.bmCBWFlags = 0x80;
    cbw.bCBWCBLength = 16;
    cbw.CBWCB[0] = ScsiCmd::Inquiry;
    cbw.CBWCB[4] = 36;
    std::array<std::uint8_t, sizeof(CBW)> cbw_bytes{};
    std::memcpy(cbw_bytes.data(), &cbw, sizeof(CBW));
    std::array<std::uint8_t, 36> response{};

    // Debug 构建会编译 SPDLOG_TRACE/DEBUG，成功路径上的日志调用会首次惰性
    // 创建默认 logger 并分配对象；在武装堆守卫前完成初始化并关闭日志
    (void) spdlog::default_logger();
    spdlog::set_level(spdlog::level::off);

    arm_heap_guard();
    handler.on_out(0x01, cbw_bytes);
    const auto result = handler.on_in(0x81, response);
    disarm_heap_guard();

    EXPECT_EQ(result.status, InStatus::Data);
    EXPECT_EQ(result.length, 36u);
    EXPECT_EQ(heap_allocation_count(), 0u);
}

TEST(ZeroHeap, PipeStandardRequestHookDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    auto interface = make_bulk_interface(0x81);
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(interface);

    std::array<std::uint8_t, 64> captured{};
    captured[0] = 4;
    PipeStandardRequestHandler request_handler;
    request_handler.get_interface = [captured](PipeDevice &, std::uint32_t *status) {
        *status = 0;
        return captured[0];
    };
    pipe.set_standard_request_handler(std::move(request_handler));

    const SetupPacket setup{
            .request_type = 0x01,
            .request = 0x0A, // GET_INTERFACE
            .value = 0,
            .index = 0,
            .length = 1,
    };
    std::array<std::uint8_t, 1> in_buffer{};
    arm_heap_guard();
    const auto result = pipe_interface->request_get_interface(setup, {}, in_buffer);
    disarm_heap_guard();

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->action, ControlAction::DataIn);
    EXPECT_EQ(in_buffer[0], 4);
    EXPECT_EQ(heap_allocation_count(), 0u);
}

#ifdef USBIPDCPP_TEST_HAS_DCD
TEST(ZeroHeap, DcdEndpointConfigurationDoesNotAllocate) {
    if constexpr (!config::device_runtime_no_heap) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON）";
        return;
    }
    class NoAllocDcdOps final : public dcd::DcdOps {
    public:
        bool init(UsbSpeed) override {
            return true;
        }
        void deinit() override {
        }
        void set_address(std::uint8_t) override {
        }
        bool ep_open(const UsbEndpoint &) override {
            return true;
        }
        void ep_close(std::uint8_t) override {
        }
        void ep_close_all() override {
        }
        bool ep_xfer(const dcd::DcdXfer &) override {
            return true;
        }
        void ep_set_halt(std::uint8_t, bool) override {
        }
    };

    auto device = UsbDevice::make("1-1", 0x1234, 0x5678, {make_bulk_interface(0x81)});
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(device->interfaces[0]);
    DeviceHandler core{*device};
    core.bind_interface(0, pipe_interface);
    ASSERT_FALSE(core.setup_interface_handlers());

    NoAllocDcdOps ops;
    dcd::DcdBackend backend(core, ops);
    ASSERT_FALSE(backend.start());

    const SetupPacket set_configuration{
            .request_type = 0x00,
            .request = static_cast<std::uint8_t>(StandardRequest::SetConfiguration),
            .value = 1,
            .index = 0,
            .length = 0,
    };
    const auto setup_bytes = set_configuration.to_bytes();
    arm_heap_guard();
    backend.post_setup(setup_bytes.data());
    backend.poll();
    disarm_heap_guard();

    EXPECT_FALSE(backend.stop_requested());
    EXPECT_EQ(heap_allocation_count(), 0u);
    backend.stop();
}
#endif