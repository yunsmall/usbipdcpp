#include "usbipdcpp/core/error.h"

namespace usbipdcpp {

namespace {
const TransferErrorCategory g_error_category;
} // namespace

const char *TransferErrorCategory::name() const noexcept {
    return "UsbIp Error Category";
}

std::string TransferErrorCategory::message(int _Errval) const {
    auto e = static_cast<ErrorType>(_Errval);
    switch (e) {
        case ErrorType::OK: {
            return "OK";
        }
        case ErrorType::UNKNOWN_VERSION: {
            return "Unknown UsbIp Version";
        }
        case ErrorType::UNKNOWN_CMD: {
            return "Unknown Command";
        }
        case ErrorType::PROTOCOL_ERROR: {
            return "Protocol Error";
        }
        case ErrorType::NO_DEVICE: {
            return "No Device";
        }
        case ErrorType::SOCKET_EOF: {
            return "Connection closed by peer";
        }
        case ErrorType::SOCKET_ERR: {
            return "Connection err";
        }
        case ErrorType::INTERNAL_ERROR: {
            return "Internal Error";
        }
        case ErrorType::INVALID_ARG: {
            return "Invalid Argument";
        }
        case ErrorType::UNIMPLEMENTED: {
            return "Unimplemented";
        }
        case ErrorType::TRANSFER_ERROR: {
            return "Transfer Error";
        }
        case ErrorType::INTERFACE_ASSOCIATION_CONFLICT: {
            return "Interface Association Conflict";
        }
        case ErrorType::DEVICE_CLASS_CONFLICT: {
            return "Device Class Conflict";
        }
        case ErrorType::DEVICE_FEATURE_UNSUPPORTED: {
            return "Device Feature Unsupported";
        }
        case ErrorType::ENDPOINT_CONFLICT: {
            return "Endpoint Address Conflict";
        }
        case ErrorType::OS_DESCRIPTOR_CONFLICT: {
            return "OS Descriptor Conflict";
        }
        case ErrorType::INTERFACE_NUMBER_CONFLICT: {
            return "Interface Number Conflict";
        }
        case ErrorType::STRING_POOL_FULL: {
            return "String Pool Full";
        }
        default:;
            return "Unknown Error";
    }
}

std::error_code make_error_code(ErrorType e) {
    return {static_cast<int>(e), g_error_category};
}

} // namespace usbipdcpp
