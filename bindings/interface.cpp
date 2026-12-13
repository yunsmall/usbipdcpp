#include "usbipdcpp/core/Interface.h"
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include "usbipdcpp/core/Endpoint.h"

namespace py = pybind11;

void bind_interface(py::module_ &m) {
    py::class_<usbipdcpp::UsbInterface>(m, "UsbInterface")
            .def(py::init<>())
            .def_readwrite("interface_class", &usbipdcpp::UsbInterface::interface_class)
            .def_readwrite("interface_subclass", &usbipdcpp::UsbInterface::interface_subclass)
            .def_readwrite("interface_protocol", &usbipdcpp::UsbInterface::interface_protocol)
            // 复合设备里接口号不一定等于数组下标；接口级控制请求按
            // bInterfaceNumber 路由，必须可写
            .def_readwrite("interface_number", &usbipdcpp::UsbInterface::interface_number)
            .def_readwrite("current_altsetting", &usbipdcpp::UsbInterface::current_altsetting)
            .def_property_readonly("endpoints",
                                   [](const usbipdcpp::UsbInterface &self) { return self.current_endpoints(); })
            .def(
                    "add_endpoint",
                    [](usbipdcpp::UsbInterface &self, const usbipdcpp::UsbEndpoint &ep) {
                        if (self.endpoints.empty())
                            self.endpoints.resize(1);
                        self.current_endpoints().push_back(ep);
                    },
                    py::arg("endpoint"));
}
