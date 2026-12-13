#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/Version.h"
#include "usbipdcpp/device/DeviceHandler.h"

namespace py = pybind11;

void bind_device(py::module_ &m) {
    // Version - BCD 版本号
    py::class_<usbipdcpp::Version>(m, "Version")
        .def(py::init<std::uint16_t>(), py::arg("bcd"))
        .def(py::init<std::uint8_t, std::uint8_t, std::uint8_t>(),
             py::arg("major"), py::arg("minor"), py::arg("patch"))
        .def("__int__", [](const usbipdcpp::Version &v) { return static_cast<std::uint16_t>(v); });

    py::class_<usbipdcpp::UsbDevice, std::shared_ptr<usbipdcpp::UsbDevice>>(m, "UsbDevice")
        .def(py::init<>())
        .def_property("path",
            [](const usbipdcpp::UsbDevice &self) { return self.path.string(); },
            [](usbipdcpp::UsbDevice &self, const std::string &val) { self.path = val; })
        .def_readwrite("busid", &usbipdcpp::UsbDevice::busid)
        .def_readwrite("bus_num", &usbipdcpp::UsbDevice::bus_num)
        .def_readwrite("dev_num", &usbipdcpp::UsbDevice::dev_num)
        .def_readwrite("speed", &usbipdcpp::UsbDevice::speed)
        .def_readwrite("vendor_id", &usbipdcpp::UsbDevice::vendor_id)
        .def_readwrite("product_id", &usbipdcpp::UsbDevice::product_id)
        .def_property("device_bcd",
            [](const usbipdcpp::UsbDevice &self) { return static_cast<std::uint16_t>(self.device_bcd); },
            [](usbipdcpp::UsbDevice &self, std::uint16_t bcd) { self.device_bcd = usbipdcpp::Version{bcd}; })
        .def_readwrite("device_class", &usbipdcpp::UsbDevice::device_class)
        .def_readwrite("device_subclass", &usbipdcpp::UsbDevice::device_subclass)
        .def_readwrite("device_protocol", &usbipdcpp::UsbDevice::device_protocol)
        .def_readwrite("configuration_value", &usbipdcpp::UsbDevice::configuration_value)
        .def_readwrite("num_configurations", &usbipdcpp::UsbDevice::num_configurations)
        .def_property_readonly("interfaces", [](const usbipdcpp::UsbDevice &self) {
            return self.interfaces;
        })
        .def_readwrite("ep0_in", &usbipdcpp::UsbDevice::ep0_in)
        .def_readwrite("ep0_out", &usbipdcpp::UsbDevice::ep0_out)
        .def("set_device_handler",
             [](usbipdcpp::UsbDevice &self, const std::shared_ptr<usbipdcpp::device::DeviceHandler> &handler) {
                 if (!handler) {
                     self.handler.reset();
                     return;
                 }
                 // 与 C++ 的 with_device_handler 相同：设备模型外面套 URB 桥，
                 // UsbDevice::handler 存的是传输端实现
                 self.handler = usbipdcpp::detail::attach_device_handler(self, handler);
             },
             py::arg("handler"),
             "绑定 设备级处理器并替换成 URB 传输桥（对应 C++ with_device_handler）")
        .def("add_interface", [](usbipdcpp::UsbDevice &self, const usbipdcpp::UsbInterface &intf) {
            self.interfaces.push_back(intf);
        }, py::arg("interface"))
        .def("assign_interface_numbers", &usbipdcpp::UsbDevice::assign_interface_numbers,
             "按数组下标给所有接口的 interface_number 依次赋值 0,1,2...")
        .def("get_interface", [](usbipdcpp::UsbDevice &self, std::size_t index) -> usbipdcpp::UsbInterface & {
            return self.interfaces.at(index);
        }, py::arg("index"), py::return_value_policy::reference_internal);
}
