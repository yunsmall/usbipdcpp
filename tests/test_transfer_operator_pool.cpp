#include <gtest/gtest.h>

#include <set>
#include <vector>

#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

using namespace usbipdcpp;

namespace {

TransferRequest make_request(std::uint32_t length, bool in = true, std::uint32_t iso_packets = 0) {
    TransferRequest request{};
    request.endpoint = in ? 0x81 : 0x02;
    request.transfer_buffer_length = length;
    request.number_of_packets = iso_packets;
    return request;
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
    GenericTransferOperator op;
    constexpr std::uint32_t big_length = 128 * 1024;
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
