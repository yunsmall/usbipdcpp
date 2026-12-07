#include <pybind11/pybind11.h>
#include <pybind11/functional.h>
#include <pybind11/stl.h>
#include <stdexcept>
#include <system_error>
#include "usbipdcpp/core/handler/DeviceHandler.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/HidVirtualInterfaceHandler.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/transport/usbip/Session.h"

using namespace usbipdcpp::device;

using namespace usbipdcpp::usbip;

namespace py = pybind11;

// Trampoline 类：允许 Python 继承 C++ 虚类
class PyVirtualInterfaceHandler : public usbipdcpp::device::VirtualInterfaceHandler {
public:
    using usbipdcpp::device::VirtualInterfaceHandler::VirtualInterfaceHandler;

    std::wstring interface_string_to_register() const override {
        PYBIND11_OVERRIDE_NAME(std::wstring, usbipdcpp::device::VirtualInterfaceHandler,
                               "interface_string_to_register", interface_string_to_register);
    }

    void on_new_connection(usbipdcpp::TransferResponder &responder, usbipdcpp::error_code &ec) override {
        // 手写转发而不是 PYBIND11_OVERRIDE：ec 是纯输出参数，Python 侧的
        // on_new_connection(self, responder) 只接收 responder（与下面 .def
        // 暴露的签名一致）；基类登记 responder 由 Python 侧经
        // super().on_new_connection(responder) 完成
        pybind11::gil_scoped_acquire gil;
        pybind11::function override = pybind11::get_override(this, "on_new_connection");
        if (override) {
            override(pybind11::cast(&responder, pybind11::return_value_policy::reference));
        }
        else {
            // Python 子类没重写时基类登记必须照常发生，否则 responder 永远为空，
            // 之后任何经基类提交应答的路径（如 HID 的 send_input_report）都会
            // 解引用空指针。PYBIND11_OVERRIDE 的默认回退行为在这里必须手写
            usbipdcpp::device::VirtualInterfaceHandler::on_new_connection(responder, ec);
        }
    }

    void on_disconnection(usbipdcpp::error_code &ec) override {
        PYBIND11_OVERRIDE(void, usbipdcpp::device::VirtualInterfaceHandler, on_disconnection, std::ref(ec));
    }

    void request_clear_feature(std::uint16_t feature_selector, std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(void, usbipdcpp::device::VirtualInterfaceHandler, request_clear_feature,
                               feature_selector, p_status);
    }

    void request_endpoint_clear_feature(std::uint16_t feature_selector, std::uint8_t ep_address,
                                        std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(void, usbipdcpp::device::VirtualInterfaceHandler, request_endpoint_clear_feature,
                               feature_selector, ep_address, p_status);
    }

    std::uint8_t request_get_interface(std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(std::uint8_t, usbipdcpp::device::VirtualInterfaceHandler, request_get_interface, p_status);
    }

    void request_set_interface(std::uint16_t alternate_setting, std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(void, usbipdcpp::device::VirtualInterfaceHandler, request_set_interface,
                               alternate_setting, p_status);
    }

    std::uint16_t request_get_status(std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(std::uint16_t, usbipdcpp::device::VirtualInterfaceHandler, request_get_status, p_status);
    }

    std::uint16_t request_endpoint_get_status(std::uint8_t ep_address, std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(std::uint16_t, usbipdcpp::device::VirtualInterfaceHandler, request_endpoint_get_status,
                               ep_address, p_status);
    }

    usbipdcpp::data_type request_get_descriptor(std::uint8_t type, std::uint8_t language_id,
                                                 std::uint16_t descriptor_length, std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE(usbipdcpp::data_type, usbipdcpp::device::VirtualInterfaceHandler, request_get_descriptor,
                          type, language_id, descriptor_length, p_status);
    }

    void request_set_feature(std::uint16_t feature_selector, std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(void, usbipdcpp::device::VirtualInterfaceHandler, request_set_feature,
                               feature_selector, p_status);
    }

    void request_endpoint_set_feature(std::uint16_t feature_selector, std::uint8_t ep_address,
                                      std::uint32_t *p_status) override {
        PYBIND11_OVERRIDE_PURE(void, usbipdcpp::device::VirtualInterfaceHandler, request_endpoint_set_feature,
                               feature_selector, ep_address, p_status);
    }

    usbipdcpp::data_type get_class_specific_descriptor() override {
        PYBIND11_OVERRIDE_PURE(usbipdcpp::data_type, usbipdcpp::device::VirtualInterfaceHandler, get_class_specific_descriptor);
    }
};

// HID Handler Trampoline
class PyHidVirtualInterfaceHandler : public usbipdcpp::device::HidVirtualInterfaceHandler {
public:
    using usbipdcpp::device::HidVirtualInterfaceHandler::HidVirtualInterfaceHandler;

    usbipdcpp::data_type get_report_descriptor() override {
        pybind11::gil_scoped_acquire gil;
        pybind11::function override = pybind11::get_override(this, "get_report_descriptor");
        if (override) {
            std::string str = pybind11::cast<std::string>(override());
            return usbipdcpp::data_type(str.begin(), str.end());
        }
        throw pybind11::error_already_set();
    }

    std::uint16_t get_report_descriptor_size() override {
        pybind11::gil_scoped_acquire gil;
        pybind11::function override = pybind11::get_override(this, "get_report_descriptor_size");
        if (override)
            return pybind11::cast<std::uint16_t>(override());
        throw pybind11::error_already_set();
    }

    void on_new_connection(usbipdcpp::TransferResponder &responder, usbipdcpp::error_code &ec) override {
        pybind11::gil_scoped_acquire gil;
        pybind11::function overload = pybind11::get_override(this, "on_new_connection");
        if (overload) {
            overload(pybind11::cast(&responder, pybind11::return_value_policy::reference));
        }
        else {
            // 未重写时补上 HID 基类登记（绑定 input_channel 的会话指针），
            // 否则 send_input_report 的通道没有会话可用（同 VirtualInterfaceHandler）
            usbipdcpp::device::HidVirtualInterfaceHandler::on_new_connection(responder, ec);
        }
    }

    void on_disconnection(usbipdcpp::error_code &ec) override {
        {
            pybind11::gil_scoped_acquire gil;
            pybind11::function overload = pybind11::get_override(this, "on_disconnection");
            if (overload)
                overload();
        }
        HidVirtualInterfaceHandler::on_disconnection(ec);
    }
};

void bind_virtual_device(py::module_ &m) {
    // TransferResponder：传输应答接口。Python 继承 handler 重写
    // on_new_connection 时会收到它，只暴露对 Python 有意义的方法（停止传输），
    // 回包系列（submit/enqueue_ret_*）是 C++ 内部通道，不暴露
    py::class_<usbipdcpp::TransferResponder>(m, "TransferResponder",
                                             "传输应答接口（控制操作用）")
        .def("stop_transfer", &usbipdcpp::TransferResponder::stop_transfer,
             "请求停止传输");

    // VirtualInterfaceHandler - 支持继承
    // 注意：Python 侧不暴露 StringPool，register_strings 使用 C++ 基类实现
    // （iInterface 会自动登记）；Python handler 需要登记额外字符串时目前只能用 C++ 写
    py::class_<usbipdcpp::device::VirtualInterfaceHandler, PyVirtualInterfaceHandler,
               std::shared_ptr<usbipdcpp::device::VirtualInterfaceHandler>>(m, "VirtualInterfaceHandler")
        .def(py::init<usbipdcpp::UsbInterface &>(),
             py::arg("handle_interface"),
             // handler 内部保存接口的引用：必须把接口 Python 对象的存活期
             // 绑到 handler 上，否则临时对象被回收后引用悬垂
             py::keep_alive<1, 2>())
        .def("on_new_connection", [](usbipdcpp::device::VirtualInterfaceHandler &self,
                                     usbipdcpp::TransferResponder &responder) {
            std::error_code ec;
            self.VirtualInterfaceHandler::on_new_connection(responder, ec);
        }, py::arg("responder"))
        .def("on_disconnection", [](usbipdcpp::device::VirtualInterfaceHandler &self) {
            // Python 重写 on_disconnection 时按契约在末尾调 super()，这里必须
            // 真正执行基类清理（清 session 指针），否则 responder 悬垂到断连后
            std::error_code ec;
            self.VirtualInterfaceHandler::on_disconnection(ec);
        })
        .def("get_string_interface_value", &usbipdcpp::device::VirtualInterfaceHandler::get_string_interface_value)
        .def("get_string_interface", &usbipdcpp::device::VirtualInterfaceHandler::get_string_interface)
        .def("interface_string_to_register", &usbipdcpp::device::VirtualInterfaceHandler::interface_string_to_register,
             "Python 子类可重写本方法自定义 iInterface 字符串");

    // HidVirtualInterfaceHandler - 支持继承
    py::class_<usbipdcpp::device::HidVirtualInterfaceHandler, PyHidVirtualInterfaceHandler,
               std::shared_ptr<usbipdcpp::device::HidVirtualInterfaceHandler>>(m, "HidVirtualInterfaceHandler",
                                                                       py::base<usbipdcpp::device::VirtualInterfaceHandler>())
        .def(py::init<usbipdcpp::UsbInterface &>(),
             py::arg("handle_interface"),
             py::keep_alive<1, 2>())
        // 覆盖基类同名绑定：Python 子类 super().on_new_connection(responder)
        // 必须落到 HID 实现上，否则 input_channel 拿不到会话指针
        .def("on_new_connection", [](usbipdcpp::device::HidVirtualInterfaceHandler &self,
                                     usbipdcpp::TransferResponder &responder) {
            std::error_code ec;
            self.HidVirtualInterfaceHandler::on_new_connection(responder, ec);
        }, py::arg("responder"))
        .def("get_report_descriptor", &usbipdcpp::device::HidVirtualInterfaceHandler::get_report_descriptor)
        .def("get_report_descriptor_size", &usbipdcpp::device::HidVirtualInterfaceHandler::get_report_descriptor_size)
        .def("send_input_report", [](usbipdcpp::device::HidVirtualInterfaceHandler &self, py::bytes data) {
            std::string str = data;
            self.send_input_report(std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t *>(str.data()), str.size()));
        });

    // AbstDeviceHandler - 基类（不直接构造，仅供继承链注册）
    py::class_<usbipdcpp::AbstDeviceHandler, std::shared_ptr<usbipdcpp::AbstDeviceHandler>>(
        m, "AbstDeviceHandler");

    // SimpleVirtualDeviceHandler - 设备级 Handler
    py::class_<usbipdcpp::device::SimpleVirtualDeviceHandler, usbipdcpp::AbstDeviceHandler,
               std::shared_ptr<usbipdcpp::device::SimpleVirtualDeviceHandler>>(
        m, "SimpleVirtualDeviceHandler")
        .def(py::init<usbipdcpp::UsbDevice &>(),
             py::arg("handle_device"),
             // 同接口 handler：设备的引用由 handler 长期持有
             py::keep_alive<1, 2>())
        .def("setup_interface_handlers",
             [](usbipdcpp::device::SimpleVirtualDeviceHandler &self) {
                 if (auto ec = self.setup_interface_handlers()) {
                     throw std::runtime_error("setup_interface_handlers failed: " + ec.message());
                 }
             })
        .def("bind_interface",
             [](usbipdcpp::device::SimpleVirtualDeviceHandler &self, std::size_t index,
                std::shared_ptr<usbipdcpp::device::VirtualInterfaceHandler> handler) {
                 self.bind_interface(index, std::move(handler));
             },
             py::arg("index"), py::arg("handler"))
        .def("change_string_manufacturer", &usbipdcpp::device::SimpleVirtualDeviceHandler::change_string_manufacturer,
             py::arg("new_str"))
        .def("change_string_product", &usbipdcpp::device::SimpleVirtualDeviceHandler::change_string_product,
             py::arg("new_str"))
        .def("change_string_serial", &usbipdcpp::device::SimpleVirtualDeviceHandler::change_string_serial,
             py::arg("new_str"))
        .def("change_string_configuration", &usbipdcpp::device::SimpleVirtualDeviceHandler::change_string_configuration,
             py::arg("new_str"));
}
