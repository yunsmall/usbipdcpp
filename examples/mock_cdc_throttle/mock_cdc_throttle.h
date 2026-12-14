#pragma once

#include <cstdint>
#include <mutex>
#include <span>
#include <thread>

#include "usbipdcpp/device/devices/CdcAcmVirtualInterfaceHandler.h"

/**
 * @brief 限流 + 统计串口数据接口处理器
 *
 * 1. 窗口限流：固定窗口内最多接收 limit_bytes 字节；达到上限后 `can_receive`
 *    返回 false，传输层把 OUT 请求挂起（主机 NAK 背压），窗口结束再 notify。
 * 2. 统计上报：累计 '1' 字符数，每 window_ms/2 毫秒以「数字\n」发回主机。
 */
class ThrottleCdcAcmDataInterfaceHandler : public usbipdcpp::device::CdcAcmDataInterfaceHandler {
public:
    ThrottleCdcAcmDataInterfaceHandler(usbipdcpp::UsbInterface &interface,
                                       std::uint32_t limit_bytes, std::uint32_t window_ms);

    static usbipdcpp::UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep) {
        return usbipdcpp::device::CdcAcmDataInterfaceHandler::make_interface(in_ep, out_ep);
    }

    bool on_data_received(std::span<const std::uint8_t> data) override;
    [[nodiscard]] bool can_receive(std::uint8_t address, std::size_t length) const override;
    void on_connection() override;
    void on_disconnection() override;

    [[nodiscard]] bool is_throttling() const;

private:
    void arm_throttle_timer();

    std::uint32_t limit_bytes;
    std::uint32_t window_ms;
    std::uint8_t out_ep_;

    mutable std::mutex state_mutex;
    std::size_t received_in_window = 0;
    std::size_t ones_count = 0;
    bool throttling = false;

    std::jthread throttle_timer;
    std::jthread report_timer;
};
