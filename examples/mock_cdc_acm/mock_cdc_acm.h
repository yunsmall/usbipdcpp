#pragma once

#include <atomic>

#include "usbipdcpp/device/CdcAcmVirtualInterfaceHandler.h"

using namespace usbipdcpp::device;


/**
 * @brief CDC ACM 通信接口处理器实现（回显串口）
 */
class MockCdcAcmCommunicationInterfaceHandler : public usbipdcpp::device::CdcAcmCommunicationInterfaceHandler {
public:
    explicit MockCdcAcmCommunicationInterfaceHandler(usbipdcpp::UsbInterface &handle_interface);

    void on_set_line_coding(const usbipdcpp::device::LineCoding &coding) override;
    void on_set_control_line_state(const usbipdcpp::device::ControlSignalState &state) override;
};


/**
 * @brief CDC ACM 数据接口处理器实现（回显串口）
 */
class MockCdcAcmDataInterfaceHandler : public usbipdcpp::device::CdcAcmDataInterfaceHandler {
public:
    explicit MockCdcAcmDataInterfaceHandler(usbipdcpp::UsbInterface &handle_interface);

    void on_new_connection(usbipdcpp::TransferResponder &current_session, usbipdcpp::error_code &ec) override;
    void on_disconnection(usbipdcpp::error_code &ec) override;

    bool on_data_received(usbipdcpp::data_type &&data) override;

    std::atomic_bool should_immediately_stop = false;
};
