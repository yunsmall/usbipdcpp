#include <gtest/gtest.h>

#include <cstddef>
#include <cstring>
#include <set>
#include <span>
#include <vector>

#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/utils/BuildConfig.h"

using namespace usbipdcpp;

namespace {

TransferRequest make_request(std::uint32_t length, bool in = true, std::uint32_t iso_packets = 0) {
    TransferRequest request{};
    request.endpoint = in ? 0x81 : 0x02;
    request.transfer_buffer_length = length;
    request.number_of_packets = iso_packets;
    return request;
}

std::span<std::byte> byte_span(std::vector<std::uint8_t> &storage) {
    return {reinterpret_cast<std::byte *>(storage.data()), storage.size()};
}

} // namespace

TEST(TestGenericTransferOperatorPool, ReusesSameObjectAndResetsState) {
    GenericTransferOperator op;
    void *first = op.alloc_transfer_handle(make_request(1024));
    auto *first_transfer = GenericTransfer::from_handle(first);
    first_transfer->actual_length = 99;
    first_transfer->data_offset = 7;
    first_transfer->is_in = false;
    op.free_transfer_handle(first);

    void *second = op.alloc_transfer_handle(make_request(512));
    // 池按 LIFO 复用，连续 alloc/free 应拿回同一个对象
    EXPECT_EQ(first, second);
    auto *second_transfer = GenericTransfer::from_handle(second);
    EXPECT_EQ(second_transfer->actual_length, 0u);
    EXPECT_EQ(second_transfer->data_offset, 0u);
    EXPECT_TRUE(second_transfer->is_in);
    EXPECT_EQ(second_transfer->data.size(), 512u);
    op.free_transfer_handle(second);
}

TEST(TestGenericTransferOperatorPool, ReusesPayloadCapacity) {
    if (config::transfer_payload_bytes != 0 && config::transfer_payload_bytes < 4096) {
        GTEST_SKIP() << "传输预算小于本用例的 4096 字节";
    }
    GenericTransferOperator op;
    void *first = op.alloc_transfer_handle(make_request(4096));
    const auto capacity = GenericTransfer::from_handle(first)->data.capacity();
    ASSERT_GE(capacity, 4096u);
    op.free_transfer_handle(first);

    void *second = op.alloc_transfer_handle(make_request(16));
    auto *second_transfer = GenericTransfer::from_handle(second);
    EXPECT_EQ(second_transfer->data.size(), 16u);
    // 容量保留，没有重新分配
    EXPECT_GE(second_transfer->data.capacity(), capacity);
    op.free_transfer_handle(second);
}

TEST(TestGenericTransferOperatorPool, ReleasesOversizedPayload) {
    constexpr std::uint32_t big_length = 128 * 1024;
    if (config::transfer_payload_bytes != 0) {
        GTEST_SKIP() << "预算模式不允许超过预算上限的请求";
    }
    GenericTransferOperator op;
    void *big = op.alloc_transfer_handle(make_request(big_length));
    op.free_transfer_handle(big);

    void *small = op.alloc_transfer_handle(make_request(16));
    auto *small_transfer = GenericTransfer::from_handle(small);
    // 超过保留上限的缓冲不能在池里常驻
    EXPECT_LT(small_transfer->data.capacity(), big_length);
    op.free_transfer_handle(small);
}

TEST(TestGenericTransferOperatorPool, ResetsIsoDescriptors) {
    GenericTransferOperator op;
    void *iso = op.alloc_transfer_handle(make_request(64, true, 3));
    EXPECT_EQ(GenericTransfer::from_handle(iso)->iso_descriptors.size(), 3u);
    op.free_transfer_handle(iso);

    void *plain = op.alloc_transfer_handle(make_request(64));
    EXPECT_TRUE(GenericTransfer::from_handle(plain)->iso_descriptors.empty());
    op.free_transfer_handle(plain);
}

TEST(TestGenericTransferOperatorPool, PoolExhaustionFallsBackToHeap) {
    if (!config::transfer_pool_allow_heap) {
        GTEST_SKIP() << "零堆配置关闭了池满回退";
    }
    GenericTransferOperator op;
    std::vector<void *> handles;
    handles.reserve(20);
    for (int i = 0; i < 20; ++i) {
        handles.push_back(op.alloc_transfer_handle(make_request(64)));
    }

    const std::set<void *> unique(handles.begin(), handles.end());
    EXPECT_EQ(unique.size(), handles.size());
    for (auto *handle: handles) {
        op.free_transfer_handle(handle);
    }
}

TEST(TestGenericTransferOperatorPool, BudgetRejectsOversizedTransfer) {
    if (config::transfer_payload_bytes == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_TRANSFER_PAYLOAD_BYTES > 0）";
    }
    GenericTransferOperator op;
    EXPECT_EQ(op.alloc_transfer_handle(make_request(config::transfer_payload_bytes + 1)), nullptr);
    // 恰好等于预算允许
    void *handle = op.alloc_transfer_handle(make_request(config::transfer_payload_bytes));
    ASSERT_NE(handle, nullptr);
    op.free_transfer_handle(handle);
}

TEST(TestGenericTransferOperatorPool, BudgetRejectsTooManyIsoPackets) {
    if (config::transfer_iso_packets == 0) {
        GTEST_SKIP() << "需要零堆配置构建（USBIPDCPP_TRANSFER_ISO_PACKETS > 0）";
    }
    GenericTransferOperator op;
    EXPECT_EQ(op.alloc_transfer_handle(make_request(64, true, config::transfer_iso_packets + 1)), nullptr);
    void *handle = op.alloc_transfer_handle(make_request(64, true, config::transfer_iso_packets));
    ASSERT_NE(handle, nullptr);
    EXPECT_EQ(GenericTransfer::from_handle(handle)->iso_descriptors.size(), config::transfer_iso_packets);
    op.free_transfer_handle(handle);
}

TEST(TestGenericTransferOperatorPool, NoHeapFallbackRejectsWhenPoolExhausted) {
    if (config::transfer_pool_allow_heap) {
        GTEST_SKIP() << "本用例要求 USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP=0";
    }
    GenericTransferOperator op;
    std::vector<void *> handles;
    for (int i = 0; i < 256; ++i) {
        void *handle = op.alloc_transfer_handle(make_request(64));
        if (!handle) {
            break;
        }
        handles.push_back(handle);
    }
    // 池大小由构建参数决定，至少有一个槽，且用完后必须拒绝而不是回退 new
    ASSERT_FALSE(handles.empty());
    EXPECT_LT(handles.size(), 256u);
    EXPECT_EQ(op.alloc_transfer_handle(make_request(64)), nullptr);
    for (auto *handle: handles) {
        op.free_transfer_handle(handle);
    }
    // 归还后重新可用
    EXPECT_NE(op.alloc_transfer_handle(make_request(64)), nullptr);
}

TEST(GenericTransferExternalStorage, SetDataWritesIntoStorage) {
    GenericTransferOperator op;
    std::vector<std::uint8_t> storage(64, 0);
    auto request = make_request(storage.size());

    void *handle = op.alloc_transfer_handle(request, byte_span(storage));
    ASSERT_NE(handle, nullptr);
    auto *trx = GenericTransfer::from_handle(handle);
    // 绑定外部存储后内部 vector 不再分配/占用
    EXPECT_TRUE(trx->data.empty());
    EXPECT_EQ(trx->external_data, storage.data());

    const std::vector<std::uint8_t> source = {1, 2, 3, 4};
    EXPECT_EQ(op.set_transfer_data(handle, std::span<const std::uint8_t>(source), storage.size()),
              source.size());
    EXPECT_EQ(std::vector<std::uint8_t>(storage.begin(), storage.begin() + 4), source);
    EXPECT_EQ(op.get_actual_length(handle), source.size());

    const auto view = trx->payload_span();
    EXPECT_EQ(view.data(), storage.data());
    EXPECT_EQ(view.size(), source.size());

    op.free_transfer_handle(handle);
}


TEST(GenericTransferExternalStorage, TooSmallStorageFallsBackToInternal) {
    GenericTransferOperator op;
    std::vector<std::uint8_t> storage(8, 0);
    auto request = make_request(64);

    void *handle = op.alloc_transfer_handle(request, byte_span(storage));
    ASSERT_NE(handle, nullptr);
    auto *trx = GenericTransfer::from_handle(handle);
    EXPECT_EQ(trx->external_data, nullptr);
    EXPECT_EQ(trx->data.size(), 64u);
    op.free_transfer_handle(handle);
}

TEST(GenericTransferExternalStorage, EmptyStorageKeepsInternalBuffer) {
    GenericTransferOperator op;
    auto request = make_request(16);
    void *handle = op.alloc_transfer_handle(request);
    ASSERT_NE(handle, nullptr);
    EXPECT_EQ(GenericTransfer::from_handle(handle)->external_data, nullptr);
    EXPECT_EQ(GenericTransfer::from_handle(handle)->data.size(), 16u);
    op.free_transfer_handle(handle);
}

TEST(GenericTransferExternalStorage, DirectInternalWriteStillVisibleInView) {
    // 不走 set_transfer_data、直接改 trx->data 的旧 handler（控制面）仍然
    // 能从视图看到数据，传输层据此回退到复制路径
    GenericTransferOperator op;
    std::vector<std::uint8_t> storage(8, 0);
    auto request = make_request(8);
    void *handle = op.alloc_transfer_handle(request, byte_span(storage));
    ASSERT_NE(handle, nullptr);

    auto *trx = GenericTransfer::from_handle(handle);
    trx->external_data = nullptr; // 模拟实现忽略外部存储
    trx->data.assign({9, 8, 7});
    trx->actual_length = 3;
    const auto view = trx->payload_span();
    EXPECT_EQ(view.size(), 3u);
    EXPECT_EQ(view[0], 9);
    op.free_transfer_handle(handle);
}
