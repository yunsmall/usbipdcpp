#include <pybind11/pybind11.h>
#include "usbipdcpp/transport/usbip/Session.h"

using namespace usbipdcpp::usbip;

namespace py = pybind11;

void bind_session(py::module_ &m) {
    py::class_<usbipdcpp::usbip::Session, std::shared_ptr<usbipdcpp::usbip::Session>>(m, "Session")
        .def("immediately_stop", &usbipdcpp::usbip::Session::immediately_stop);
}