#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/transport/dcd/DcdOps.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

namespace usbipdcpp::test {

using dcd::DcdCapabilities;
using dcd::DcdOps;
using dcd::DcdXfer;
using dcd::XferKind;

/**
 * @brief 记录调用并允许测试模拟硬件行为的 DCD
 */
class MockDcd final : public DcdOps {
public:
    struct Xfer {
        std::uint8_t address = 0;
        std::vector<std::uint8_t> data; // IN 方向的数据；OUT 为空
        std::uint16_t length = 0;
        XferKind kind = XferKind::Data;
        /// ep_xfer 收到的缓冲地址：直连测试用它确认数据来自设备类内存
        const std::uint8_t *buffer = nullptr;
    };

    DcdCapabilities capabilities() const override {
        return caps;
    }

    bool supports_direct_memory() const override {
        return direct_memory;
    }

    bool init(UsbSpeed speed) override {
        init_called = true;
        init_speed = speed;
        return init_ok;
    }

    void deinit() override {
        ++deinit_calls;
    }

    void connect(bool connected) override {
        this->connected = connected;
        ++connect_calls;
    }

    void set_address(std::uint8_t address) override {
        addresses.push_back(address);
    }

    bool ep_open(const UsbEndpoint &endpoint) override {
        opened.push_back(endpoint.address);
        return open_ok;
    }

    void ep_close(std::uint8_t address) override {
        closed.push_back(address);
        pending_outs.erase(address);
    }

    void ep_close_all() override {
        ++close_all_calls;
        pending_outs.clear();
    }

    bool ep_xfer(const DcdXfer &xfer) override {
        if ((xfer.address & 0x80) != 0) {
            if (!xfer_in_ok) {
                return false;
            }
            Xfer record;
            record.address = xfer.address;
            record.length = xfer.length;
            record.kind = xfer.kind;
            record.buffer = xfer.buffer;
            if (xfer.length != 0) {
                record.data.assign(xfer.buffer, xfer.buffer + xfer.length);
            }
            xfers.push_back(std::move(record));
            return true;
        }

        if (!xfer_out_ok) {
            return false;
        }
        Xfer record;
        record.address = xfer.address;
        record.length = xfer.length;
        record.kind = xfer.kind;
        record.buffer = xfer.buffer;
        xfers.push_back(std::move(record));
        pending_outs[xfer.address] = PendingOut{xfer.buffer, xfer.length};
        last_out_address = xfer.address;
        return true;
    }

    void ep_set_halt(std::uint8_t address, bool halt) override {
        halts.emplace_back(address, halt);
    }

    /**
     * @brief 模拟主机把数据写进最近一次 OUT 传输并完成它
     * @param payload 主机写出的数据
     * @param status 传输状态
     * @return 是否有匹配的挂起 OUT 传输
     */
    bool deliver_out(const std::vector<std::uint8_t> &payload, std::int32_t status = 0) {
        return deliver_out_for(last_out_address, payload, status);
    }

    /**
     * @brief 指定端点完成一次 OUT 传输
     * @param address 端点地址（控制请求会覆盖“最近一次 OUT”，需要定向）
     * @param payload 主机写出的数据
     * @param status 传输状态
     * @return 是否有匹配的挂起 OUT 传输
     */
    bool deliver_out_for(std::uint8_t address, const std::vector<std::uint8_t> &payload, std::int32_t status = 0) {
        const auto it = pending_outs.find(address);
        if (it == pending_outs.end() || payload.size() > it->second.length) {
            return false;
        }
        if (!payload.empty()) {
            std::memcpy(it->second.buffer, payload.data(), payload.size());
        }
        pending_outs.erase(it);
        if (backend == nullptr) {
            return false;
        }
        backend->post_xfer_complete(address, static_cast<std::uint16_t>(payload.size()), status);
        return true;
    }

    dcd::DcdBackend *backend = nullptr;
    DcdCapabilities caps{};
    /// 是否声明支持直连内存（DcdOps::supports_direct_memory）
    bool direct_memory = false;

    bool init_ok = true;
    bool open_ok = true;
    bool xfer_in_ok = true;
    bool xfer_out_ok = true;
    bool init_called = false;
    UsbSpeed init_speed = UsbSpeed::Unknown;
    int deinit_calls = 0;
    bool connected = false;
    int connect_calls = 0;

    std::vector<Xfer> xfers;
    std::vector<std::uint8_t> opened;
    std::vector<std::uint8_t> closed;
    std::vector<std::pair<std::uint8_t, bool>> halts;
    std::vector<std::uint8_t> addresses;
    int close_all_calls = 0;

    struct PendingOut {
        std::uint8_t *buffer = nullptr;
        std::uint16_t length = 0;
    };

    std::unordered_map<std::uint8_t, PendingOut> pending_outs;
    std::uint8_t last_out_address = 0;
};

/**
 * @brief 最近一次匹配地址/长度/阶段的传输下标
 * @param ops 记录传输的 MockDcd
 * @param address 端点地址
 * @param length 期望长度，负值表示不限
 * @param kind 期望阶段，负值表示不限
 * @return 传输下标；没有匹配返回 npos
 */
inline std::size_t find_last_xfer(const MockDcd &ops, std::uint8_t address, std::int32_t length = -1,
                                  int kind = -1) {
    for (std::size_t i = ops.xfers.size(); i > 0; --i) {
        const auto &xfer = ops.xfers[i - 1];
        if (xfer.address == address && (length < 0 || xfer.length == static_cast<std::uint16_t>(length)) &&
            (kind < 0 || static_cast<int>(xfer.kind) == kind)) {
            return i - 1;
        }
    }
    return std::string::npos;
}

inline std::size_t count_xfers(const MockDcd &ops, std::uint8_t address, std::int32_t length = -1) {
    std::size_t count = 0;
    for (const auto &xfer: ops.xfers) {
        if (xfer.address == address && (length < 0 || xfer.length == static_cast<std::uint16_t>(length))) {
            ++count;
        }
    }
    return count;
}

} // namespace usbipdcpp::test
