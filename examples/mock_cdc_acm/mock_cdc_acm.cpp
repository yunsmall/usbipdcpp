#include <spdlog/spdlog.h>

#include "mock_cdc_acm.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;

// ==================== MockCdcAcmCommunicationInterfaceHandler ====================

MockCdcAcmCommunicationInterfaceHandler::MockCdcAcmCommunicationInterfaceHandler(
        usbipdcpp::UsbInterface &interface) :
    CdcAcmCommunicationInterfaceHandler(interface) {
}

void MockCdcAcmCommunicationInterfaceHandler::on_set_line_coding(const LineCoding &coding) {
    SPDLOG_INFO("Line coding set: baud={}, data_bits={}, stop_bits={}, parity={}",
                coding.dwDTERate, coding.bDataBits, coding.bCharFormat, coding.bParityType);
}

void MockCdcAcmCommunicationInterfaceHandler::on_set_control_line_state(const ControlSignalState &state) {
    SPDLOG_INFO("Control line state: DTR={}, RTS={}", state.dtr, state.rts);

    // 当 DTR 变为高时，发送 DCD 和 DSR 信号
    if (state.dtr) {
        send_serial_state_notification(static_cast<std::uint16_t>(CdcAcmSerialState::DCD) |
                                       static_cast<std::uint16_t>(CdcAcmSerialState::DSR));
    }
}

// ==================== MockCdcAcmDataInterfaceHandler ====================

MockCdcAcmDataInterfaceHandler::MockCdcAcmDataInterfaceHandler(usbipdcpp::UsbInterface &interface) :
    CdcAcmDataInterfaceHandler(interface) {
}

void MockCdcAcmDataInterfaceHandler::on_connection() {
    // 基类维护 connected_（send_data_blocking 用它判断会话是否还在）
    CdcAcmDataInterfaceHandler::on_connection();
    connected = true;
}

void MockCdcAcmDataInterfaceHandler::on_disconnection() {
    CdcAcmDataInterfaceHandler::on_disconnection();
    connected = false;
}

bool MockCdcAcmDataInterfaceHandler::on_data_received(std::span<const std::uint8_t> data) {
    if (!connected || data.empty()) {
        return false;
    }
    SPDLOG_DEBUG("Echo {} bytes", data.size());
    send_data_blocking(data.data(), data.size());
    return true;
}
