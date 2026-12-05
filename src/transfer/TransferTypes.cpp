#include "usbipdcpp/transfer/TransferTypes.h"

namespace usbipdcpp {

TransferCompletion TransferCompletion::ok(std::uint32_t id, std::uint32_t actual_length) {
    TransferCompletion completion;
    completion.id = id;
    completion.status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
    completion.actual_length = actual_length;
    return completion;
}

TransferCompletion TransferCompletion::with_status(std::uint32_t id, std::uint32_t status,
                                                   std::uint32_t actual_length) {
    TransferCompletion completion;
    completion.id = id;
    completion.status = status;
    completion.actual_length = actual_length;
    return completion;
}

TransferCompletion TransferCompletion::stalled(std::uint32_t id, std::uint32_t actual_length) {
    return with_status(id, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE), actual_length);
}

TransferCompletion TransferCompletion::ok_with_transfer(std::uint32_t id, std::uint32_t actual_length,
                                                        TransferHandle transfer) {
    TransferCompletion completion;
    completion.id = id;
    completion.status = static_cast<std::uint32_t>(UrbStatusType::StatusOK);
    completion.actual_length = actual_length;
    completion.transfer = std::move(transfer);
    return completion;
}

TransferCompletion TransferCompletion::stalled_with_transfer(std::uint32_t id, std::uint32_t actual_length,
                                                             TransferHandle transfer) {
    return with_transfer(id, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE), actual_length, 0,
                         std::move(transfer));
}

TransferCompletion TransferCompletion::with_status_and_no_iso(std::uint32_t id, std::uint32_t status,
                                                              std::uint32_t actual_length,
                                                              TransferHandle transfer) {
    return with_transfer(id, status, actual_length, 0, std::move(transfer));
}

TransferCompletion TransferCompletion::ok_with_no_iso(std::uint32_t id, std::uint32_t actual_length,
                                                      TransferHandle transfer) {
    return with_transfer(id, static_cast<std::uint32_t>(UrbStatusType::StatusOK), actual_length, 0,
                         std::move(transfer));
}

TransferCompletion TransferCompletion::epipe_no_iso(std::uint32_t id, std::uint32_t actual_length,
                                                    TransferHandle transfer) {
    return with_transfer(id, static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE), actual_length, 0,
                         std::move(transfer));
}

TransferCompletion TransferCompletion::with_transfer(std::uint32_t id, std::uint32_t status,
                                                     std::uint32_t actual_length, std::uint32_t number_of_packets,
                                                     TransferHandle transfer) {
    TransferCompletion completion;
    completion.id = id;
    completion.status = status;
    completion.actual_length = actual_length;
    completion.number_of_packets = number_of_packets;
    completion.transfer = std::move(transfer);
    return completion;
}

} // namespace usbipdcpp
