#include "usbipdcpp/core/handler/DeviceHandler.h"

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/transport/usbip/Session.h"
#include "usbipdcpp/transport/usbip/protocol.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/core/handler/InterfaceHandler.h"

using namespace usbipdcpp;

void AbstDeviceHandler::trigger_session_stop() {
    std::lock_guard lock(session_mutex_);
    if (responder)[[likely]] {
        responder->stop_transfer();
    }
}
