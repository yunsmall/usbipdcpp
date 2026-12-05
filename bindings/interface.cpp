#include "usbipdcpp/core/Interface.h"
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

using namespace usbipdcpp::device;

namespace py = pybind11;

void bind_interface(py::module_ &m) {
    py::class_<usbipdcpp::UsbInterface>(m, "UsbInterface")
            .def(py::init<>())
            .def_readwrite("interface_class", &usbipdcpp::UsbInterface::interface_class)
            .def_readwrite("interface_subclass", &usbipdcpp::UsbInterface::interface_subclass)
            .def_readwrite("interface_protocol", &usbipdcpp::UsbInterface::interface_protocol)
            .def_property_readonly("endpoints",
                                   [](const usbipdcpp::UsbInterface &self) { return self.current_endpoints(); })
            .def("set_handler",
                 [](usbipdcpp::UsbInterface &self, std::shared_ptr<usbipdcpp::device::VirtualInterfaceHandler> handler) {
                     self.handler = handler;
                 })
            .def(
                    "add_endpoint",
                    [](usbipdcpp::UsbInterface &self, const usbipdcpp::UsbEndpoint &ep) {
                        if (self.endpoints.empty())
                            self.endpoints.resize(1);
                        self.current_endpoints().push_back(ep);
                    },
                    py::arg("endpoint"));
}
