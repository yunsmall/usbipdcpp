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
            .def_readwrite("interface_string", &usbipdcpp::UsbInterface::interface_string)
            .def_property_readonly("endpoints",
                                   [](const usbipdcpp::UsbInterface &self) {
                                       const auto span = self.current_endpoints();
                                       return std::vector<usbipdcpp::UsbEndpoint>(span.begin(), span.end());
                                   })
            .def(
                    "add_endpoint",
                    [](usbipdcpp::UsbInterface &self, const usbipdcpp::UsbEndpoint &ep) {
                        if (self.endpoints.empty())
                            self.endpoints.resize(1);
                        const auto alt = self.current_altsetting < self.endpoints.size()
                                                 ? static_cast<std::size_t>(self.current_altsetting)
                                                 : std::size_t{0};
                        self.endpoints[alt].push_back(ep);
                    },
                    py::arg("endpoint"));
}
