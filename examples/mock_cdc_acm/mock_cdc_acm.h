#pragma once

#include <atomic>
#include <cstdint>
#include <span>

#include "usbipdcpp/device/devices/CdcAcmVirtualInterfaceHandler.h"

/**
 * @brief CDC ACM 通信接口处理器实现（回显串口，）
 */
class MockCdcAcmCommunicationInterfaceHandler
    : public usbipdcpp::device::CdcAcmCommunicationInterfaceHandler {
public:
    explicit MockCdcAcmCommunicationInterfaceHandler(usbipdcpp::UsbInterface &interface);

    void on_set_line_coding(const usbipdcpp::device::LineCoding &coding) override;
    void on_set_control_line_state(const usbipdcpp::device::ControlSignalState &state) override;
};

/**
 * @brief CDC ACM 数据接口处理器实现（回显串口，）
 */
class MockCdcAcmDataInterfaceHandler : public usbipdcpp::device::CdcAcmDataInterfaceHandler {
public:
    explicit MockCdcAcmDataInterfaceHandler(usbipdcpp::UsbInterface &interface);

    void on_connection() override;
    void on_disconnection() override;
    bool on_data_received(std::span<const std::uint8_t> data) override;

    std::atomic_bool connected = false;
};
