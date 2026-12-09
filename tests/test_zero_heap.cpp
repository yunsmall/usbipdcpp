// 运行期零堆分配的验收测试：初始化完成后武装全局堆守卫，跑设备栈的稳态
// 路径并断言 0 次分配。需要零堆配置构建（USBIPDCPP_RUNTIME_NO_HEAP=ON 等），
// 默认构建下相关用例跳过

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <new>
#include <span>

#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/debug/HeapGuard.h"
#include "usbipdcpp/device/InChannel.h"
#include "usbipdcpp/utils/BuildConfig.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::debug;

namespace {

/// 只丢弃完成的应答接口：通道推送不经过主机请求时不需要真的应答
class NullResponder final : public TransferResponder {
public:
    void submit(TransferCompletion &&) override {
    }

    void stop_transfer() override {
    }
};

/// 把分配结果写到进程级变量，阻止编译器把 new/delete 配对优化掉
void *volatile allocation_sink = nullptr;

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

TEST(ZeroHeap, InMessageChannelBufferedPushDoesNotAllocate) {
    if (config::in_message_slots == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_IN_MESSAGE_SLOTS > 0）";
    }

    InMessageChannel channel;
    NullResponder responder;
    channel.on_new_connection(&responder);

    std::array<std::uint8_t, 8> report{};
    report.fill(0x33);

    // 预热一轮：主机没有挂起请求时走缓冲入队路径
    ASSERT_TRUE(channel.push(std::span<const std::uint8_t>(report)));
    ASSERT_EQ(channel.size(), 1u);
    channel.on_disconnection();
    channel.on_new_connection(&responder);

    arm_heap_guard();
    EXPECT_TRUE(channel.push(std::span<const std::uint8_t>(report)));
    EXPECT_EQ(channel.size(), 1u);
    disarm_heap_guard();

    EXPECT_EQ(heap_allocation_count(), 0u);
}
