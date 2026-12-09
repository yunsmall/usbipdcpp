#include "usbipdcpp/core/handler/DeviceHandler.h"

#include <algorithm>
#include <cstring>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/core/handler/InterfaceHandler.h"

using namespace usbipdcpp;

void AbstDeviceHandler::trigger_session_stop() {
    std::lock_guard lock(session_mutex_);
    if (responder)[[likely]] {
        responder->stop_transfer();
    }
}

void AbstDeviceHandler::submit_urb(const TransferRequest &request, UsbEndpoint ep, std::span<std::byte> storage,
                                   std::span<const std::byte> payload, bool payload_preplaced,
                                   std::span<const IsoPacketDescriptor> iso_descriptors,
                                   usbipdcpp::error_code &ec) {
    auto *routing_op = get_transfer_operator();
    auto *op = routing_op->get_operator_for_ep(request.endpoint);
    void *raw = op->alloc_transfer_handle(request, storage);
    if (!raw) {
        ec = std::make_error_code(std::errc::no_buffer_space);
        return;
    }
    TransferHandle transfer(raw, op);

    if (!payload.empty()) {
        auto buffer = op->transfer_buffer(raw);
        const auto offset = op->payload_offset(raw, payload.size());
        if (buffer.size() < offset + payload.size()) [[unlikely]] {
            ec = std::make_error_code(std::errc::no_buffer_space);
            return;
        }
        auto *dst = buffer.data() + offset;
        const bool already_there = payload_preplaced && dst == payload.data();
        if (!already_there) {
            std::memcpy(dst, payload.data(), payload.size());
        }
        op->set_actual_length(raw, payload.size());
        op->payload_received(raw, payload.size());
    }

    for (std::size_t i = 0; i < iso_descriptors.size(); ++i) {
        if (!op->set_iso_descriptor(raw, static_cast<int>(i), iso_descriptors[i])) {
            ec = std::make_error_code(std::errc::invalid_argument);
            return;
        }
    }

    receive_urb(request, std::move(transfer), ep, ec);
}
