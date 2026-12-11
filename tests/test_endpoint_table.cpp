#include <gtest/gtest.h>

#include <array>
#include <cstdint>

#include "usbipdcpp/utils/EndpointTable.h"
#include "usbipdcpp/device/VirtualDeviceTransferOperator.h"

using namespace usbipdcpp;

TEST(EndpointTable, SlotMappingCoversAllValidAddresses) {
    std::array<bool, 32> seen{};
    for (std::uint8_t number = 0; number < 16; ++number) {
        const std::uint8_t out = number;
        const std::uint8_t in = static_cast<std::uint8_t>(0x80 | number);
        ASSERT_TRUE(valid_endpoint_address(out));
        ASSERT_TRUE(valid_endpoint_address(in));
        const auto out_slot = endpoint_slot(out);
        const auto in_slot = endpoint_slot(in);
        EXPECT_LT(out_slot, 32u);
        EXPECT_LT(in_slot, 32u);
        EXPECT_NE(out_slot, in_slot);
        EXPECT_FALSE(seen[out_slot]);
        EXPECT_FALSE(seen[in_slot]);
        seen[out_slot] = true;
        seen[in_slot] = true;
    }
    for (const bool value: seen) {
        EXPECT_TRUE(value);
    }
}

TEST(EndpointTable, RejectsReservedAddressBits) {
    for (const std::uint8_t address: {std::uint8_t{0x10}, std::uint8_t{0x20}, std::uint8_t{0x40},
                                      std::uint8_t{0x70}, std::uint8_t{0x90}, std::uint8_t{0xA0},
                                      std::uint8_t{0xFF}}) {
        EXPECT_FALSE(valid_endpoint_address(address));
    }
}

TEST(EndpointTable, EndpointArraySeparatesDirectionAndHandlesInvalidAddress) {
    EndpointArray<int *> table;
    int out_value = 1;
    int in_value = 2;

    EXPECT_TRUE(table.set(0x01, &out_value));
    EXPECT_TRUE(table.set(0x81, &in_value));
    EXPECT_EQ(*table.at(0x01), &out_value);
    EXPECT_EQ(*table.at(0x81), &in_value);

    // 未注册但合法的槽位是一个空指针，不是越界
    ASSERT_NE(table.at(0x02), nullptr);
    EXPECT_EQ(*table.at(0x02), nullptr);
    EXPECT_NE(table.at(0x01), table.at(0x81));

    // 保留位非 0 的地址直接拒绝
    EXPECT_FALSE(table.set(0x10, &out_value));
    EXPECT_EQ(table.at(0x10), nullptr);

    table.reset();
    EXPECT_EQ(*table.at(0x01), nullptr);
    EXPECT_EQ(*table.at(0x81), nullptr);
}

TEST(EndpointTable, SparseMapEmplaceFindAndErase) {
    SparseEndpointMap<int, 4> map;
    EXPECT_TRUE(map.empty());

    auto *in = map.emplace(0x81);
    ASSERT_NE(in, nullptr);
    *in = 10;
    auto *out = map.emplace(0x02);
    ASSERT_NE(out, nullptr);
    *out = 20;
    EXPECT_EQ(map.size(), 2u);

    // 重复 emplace 返回同一个槽，不增加元素
    auto *again = map.emplace(0x81);
    EXPECT_EQ(again, in);
    EXPECT_EQ(map.size(), 2u);

    // 删中间元素后，后面的索引必须仍然正确
    EXPECT_TRUE(map.erase(0x81));
    EXPECT_EQ(map.find(0x81), nullptr);
    ASSERT_NE(map.find(0x02), nullptr);
    EXPECT_EQ(*map.find(0x02), 20);
    EXPECT_EQ(map.size(), 1u);

    EXPECT_FALSE(map.erase(0x81));
    EXPECT_FALSE(map.erase(0x10));
    EXPECT_TRUE(map.erase(0x02));
    EXPECT_TRUE(map.empty());
}

TEST(EndpointTable, SparseMapHandlesCapacityAndClear) {
    SparseEndpointMap<int, 2> map;
    ASSERT_NE(map.emplace(0x01), nullptr);
    ASSERT_NE(map.emplace(0x81), nullptr);
    EXPECT_EQ(map.emplace(0x02), nullptr);
    EXPECT_EQ(map.size(), 2u);

    EXPECT_TRUE(map.erase(0x01));
    ASSERT_NE(map.emplace(0x02), nullptr);
    EXPECT_EQ(map.size(), 2u);

    map.clear();
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(map.find(0x81), nullptr);
    EXPECT_TRUE(map.entries().empty());
}

TEST(EndpointTable, SparseMapIterationKeepsAddressWithValue) {
    SparseEndpointMap<int, 4> map;
    *map.emplace(0x03) = 3;
    *map.emplace(0x84) = 4;

    bool saw_out = false;
    bool saw_in = false;
    for (const auto &entry: map.entries()) {
        if (entry.address == 0x03) {
            EXPECT_EQ(entry.value, 3);
            saw_out = true;
        }
        if (entry.address == 0x84) {
            EXPECT_EQ(entry.value, 4);
            saw_in = true;
        }
    }
    EXPECT_TRUE(saw_out);
    EXPECT_TRUE(saw_in);
}

TEST(EndpointTable, VirtualDeviceOperatorRoutesByEndpointAndRejectsConflicts) {
    device::VirtualDeviceTransferOperator op;
    GenericTransferOperator first;
    GenericTransferOperator second;

    EXPECT_TRUE(op.register_endpoint_operator(0x10, &first));
    EXPECT_FALSE(op.register_endpoint_operator(0x81, &first));
    EXPECT_FALSE(op.register_endpoint_operator(0x81, &first));
    EXPECT_TRUE(op.register_endpoint_operator(0x81, &second));
    EXPECT_EQ(op.get_operator_for_ep(0x81), &first);

    // 未注册端点回退到默认 operator，而不是空指针
    EXPECT_NE(op.get_operator_for_ep(0x02), nullptr);
    EXPECT_NE(op.get_operator_for_ep(0x02), &first);
}
