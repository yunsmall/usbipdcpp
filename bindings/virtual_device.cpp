#include <pybind11/pybind11.h>
#include <pybind11/functional.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <vector>

#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/SimpleDeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

namespace py = pybind11;

using namespace usbipdcpp::device;
using usbipdcpp::SetupPacket;
using usbipdcpp::UsbDevice;
using usbipdcpp::UsbEndpoint;
using usbipdcpp::UsbInterface;

namespace {

/**
 * @brief 把 Python 的 bytes 拷贝进 C++ 缓冲
 *
 * 只在 GIL 持有期间调用；返回值是实际写入的字节数（不会超过 target.size()）。
 */
std::size_t copy_python_bytes(const py::object &value, std::span<std::uint8_t> target) {
    if (value.is_none()) {
        return 0;
    }
    const std::string data = value.cast<std::string>();
    const auto length = std::min(target.size(), data.size());
    std::memcpy(target.data(), data.data(), length);
    return length;
}

/// 把 Python bytes 转成描述符 vector（调用时 GIL 已持有）
std::vector<std::uint8_t> bytes_to_vector(const py::bytes &value) {
    const std::string data = value;
    return {data.begin(), data.end()};
}

} // namespace

/**
 * @brief 接口处理器的 Python 继承桥
 *
 * Python 侧只需要实现简单的 bytes 回调，不需要接触 span/TransferHandle：
 * - on_in(address, max_length) -> bytes|None
 * - on_out(address, data)
 * - on_control(setup, out_data, in_length) -> None|bool|bytes|ControlResult
 * - copy_class_specific_descriptor(max_length) -> bytes
 * - on_connection()/on_disconnection()/on_configuration(config)/on_alt_setting(intf, alt)
 */
class PyVirtualInterfaceHandler : public VirtualInterfaceHandler {
public:
    using VirtualInterfaceHandler::VirtualInterfaceHandler;

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_in");
        if (!override) {
            return VirtualInterfaceHandler::on_in(address, buffer);
        }
        py::object result = override(address, buffer.size());
        if (result.is_none()) {
            return InResult::no_data();
        }
        const auto length = copy_python_bytes(result, buffer);
        return InResult::data(length);
    }

    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_out");
        if (!override) {
            VirtualInterfaceHandler::on_out(address, data);
            return;
        }
        override(address, py::bytes(reinterpret_cast<const char *>(data.data()), data.size()));
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_control");
        if (!override) {
            return VirtualInterfaceHandler::on_control(setup, out_data, in_buffer);
        }
        py::object result = override(
                setup, py::bytes(reinterpret_cast<const char *>(out_data.data()), out_data.size()),
                in_buffer.size());
        if (result.is_none()) {
            return ControlResult::stall();
        }
        if (py::isinstance<py::bool_>(result)) {
            return result.cast<bool>() ? ControlResult::handled() : ControlResult::stall();
        }
        if (py::isinstance<py::bytes>(result) || py::isinstance<py::bytearray>(result)) {
            const auto length = copy_python_bytes(result, in_buffer);
            return ControlResult::data_in(length);
        }
        return result.cast<ControlResult>();
    }

    std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "copy_class_specific_descriptor");
        if (!override) {
            return VirtualInterfaceHandler::copy_class_specific_descriptor(out);
        }
        return copy_python_bytes(override(out.size()), out);
    }

    std::size_t copy_class_specific_endpoint_descriptor(const UsbEndpoint &endpoint,
                                                        std::span<std::uint8_t> out) const override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "copy_class_specific_endpoint_descriptor");
        if (!override) {
            return VirtualInterfaceHandler::copy_class_specific_endpoint_descriptor(endpoint, out);
        }
        return copy_python_bytes(override(endpoint, out.size()), out);
    }

    std::error_code on_setup_interface_handlers() override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_setup_interface_handlers");
        if (!override) {
            return VirtualInterfaceHandler::on_setup_interface_handlers();
        }
        override();
        return {};
    }

    void on_connection() override {
        PYBIND11_OVERRIDE(void, VirtualInterfaceHandler, on_connection);
    }

    void on_disconnection() override {
        PYBIND11_OVERRIDE(void, VirtualInterfaceHandler, on_disconnection);
    }

    void on_configuration(std::uint8_t configuration) override {
        PYBIND11_OVERRIDE(void, VirtualInterfaceHandler, on_configuration, configuration);
    }

    void on_alt_setting(std::uint8_t interface_number, std::uint8_t alternate_setting) override {
        PYBIND11_OVERRIDE(void, VirtualInterfaceHandler, on_alt_setting, interface_number, alternate_setting);
    }

    /// Python 侧通知核心该端点已有 IN 数据（对应 protected notify_in_ready）
    void py_notify_in_ready(std::uint8_t address) {
        notify_in_ready(address);
    }

    /// Python 侧通知核心该端点重新可接收（对应 protected notify_out_ready）
    void py_notify_out_ready(std::uint8_t address) {
        notify_out_ready(address);
    }

    /// Python 侧通知核心控制请求可以重新询问（对应 protected notify_control_ready）
    void py_notify_control_ready() {
        notify_control_ready();
    }
};

/**
 * @brief HID 处理器的 Python 继承桥
 *
 * Python 侧实现 fill_report(max_length) -> bytes 生成输入报告；
 * on_output_report(data) 接收主机下发的输出报告（如键盘 LED）。
 */
class PyHidVirtualInterfaceHandler : public HidVirtualInterfaceHandler {
public:
    using HidVirtualInterfaceHandler::HidVirtualInterfaceHandler;

    /**
     * @brief Python bytes 独立的构造重载
     *
     * pybind11 的 std::vector<uint8_t> 转换器不接受 bytes（只接受整数序列），
     * 这里在进入 C++ 构造函数前统一转成 vector。
     */
    PyHidVirtualInterfaceHandler(UsbInterface &interface, py::bytes report_descriptor) :
        HidVirtualInterfaceHandler(interface, bytes_to_vector(report_descriptor)) {
    }

    std::size_t fill_report(std::span<std::uint8_t> buffer) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "fill_report");
        if (!override) {
            // 基类的 fill_report 是纯虚函数，没有默认实现；Python 子类没重写
            // 时返回 0（没有报告），而不是调用不存在的基类版本
            return 0;
        }
        return copy_python_bytes(override(buffer.size()), buffer);
    }

    void on_output_report(std::span<const std::uint8_t> data) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_output_report");
        if (!override) {
            HidVirtualInterfaceHandler::on_output_report(data);
            return;
        }
        override(py::bytes(reinterpret_cast<const char *>(data.data()), data.size()));
    }

    /// Python 侧标记报告状态已变化（对应 C++ 的 protected mark_dirty）
    void py_mark_dirty() {
        mark_dirty();
    }
};

void bind_virtual_device(py::module_ &m) {
    // SetupPacket：Python 自定义 on_control 需要看字段
    py::class_<usbipdcpp::SetupPacket>(m, "SetupPacket")
            .def(py::init<>())
            .def_readwrite("request_type", &usbipdcpp::SetupPacket::request_type)
            .def_readwrite("request", &usbipdcpp::SetupPacket::request)
            .def_readwrite("value", &usbipdcpp::SetupPacket::value)
            .def_readwrite("index", &usbipdcpp::SetupPacket::index)
            .def_readwrite("length", &usbipdcpp::SetupPacket::length)
            .def("calc_request_type",
                 [](const SetupPacket &self) { return self.calc_request_type(); })
            .def("calc_recipient",
                 [](const SetupPacket &self) { return self.calc_recipient(); })
            .def("is_in", [](const SetupPacket &self) { return self.is_in(); })
            .def("is_out", [](const SetupPacket &self) { return self.is_out(); });

    py::enum_<ControlAction>(m, "ControlAction")
            .value("Handled", ControlAction::Handled)
            .value("DataIn", ControlAction::DataIn)
            .value("Stall", ControlAction::Stall)
            .value("Deferred", ControlAction::Deferred)
            .export_values();

    py::class_<ControlResult>(m, "ControlResult")
            .def_readonly("action", &ControlResult::action)
            .def_readonly("length", &ControlResult::length)
            .def_static("handled", &ControlResult::handled)
            .def_static("stall", &ControlResult::stall)
            .def_static("data_in", &ControlResult::data_in, py::arg("length"))
            .def_static("deferred", &ControlResult::deferred);

    py::enum_<InStatus>(m, "InStatus")
            .value("NoData", InStatus::NoData)
            .value("ZeroLength", InStatus::ZeroLength)
            .value("Data", InStatus::Data)
            .export_values();

    py::class_<InResult>(m, "InResult")
            .def_readonly("status", &InResult::status)
            .def_readonly("length", &InResult::length)
            .def_readonly("zero_packet", &InResult::zero_packet)
            .def_static("no_data", &InResult::no_data)
            .def_static("zero_length", &InResult::zero_length)
            .def_static("data", &InResult::data, py::arg("length"), py::arg("zero_packet") = false);

    // 接口处理器基类：Python 可继承并实现简化回调
    py::class_<VirtualInterfaceHandler, PyVirtualInterfaceHandler, std::shared_ptr<VirtualInterfaceHandler>>(
            m, "VirtualInterfaceHandler",
            "接口处理器：Python 子类实现 on_in/on_out/on_control/类描述符回调")
            .def(py::init<UsbInterface &>(), py::arg("handle_interface"),
                 // handler 保存接口引用；把接口 Python 对象的存活期绑到 handler 上
                 py::keep_alive<1, 2>())
            .def("notify_in_ready",
                 [](VirtualInterfaceHandler &self, std::uint8_t address) {
                     // 所有 Python 实例都由 trampoline 构造，向下转型安全
                     static_cast<PyVirtualInterfaceHandler &>(self).py_notify_in_ready(address);
                 },
                 py::arg("address"), "通知核心该端点已有新的 IN 数据（任意线程可调）")
            .def("notify_out_ready",
                 [](VirtualInterfaceHandler &self, std::uint8_t address) {
                     static_cast<PyVirtualInterfaceHandler &>(self).py_notify_out_ready(address);
                 },
                 py::arg("address"), "通知核心该端点重新可接收")
            .def("notify_control_ready",
                 [](VirtualInterfaceHandler &self) {
                     static_cast<PyVirtualInterfaceHandler &>(self).py_notify_control_ready();
                 },
                 "通知核心重新询问 on_control（返回 ControlResult.deferred() 后使用）")
            .def("get_interface", &VirtualInterfaceHandler::get_interface,
                 py::return_value_policy::reference_internal)
            .def("interface_number", &VirtualInterfaceHandler::interface_number)
            .def("interface_string_to_register", &VirtualInterfaceHandler::interface_string_to_register,
                 "Python 子类可重写本方法自定义 iInterface 字符串")
            .def("on_connection", &VirtualInterfaceHandler::on_connection)
            .def("on_disconnection", &VirtualInterfaceHandler::on_disconnection)
            .def("on_configuration", &VirtualInterfaceHandler::on_configuration, py::arg("configuration"))
            .def("on_alt_setting", &VirtualInterfaceHandler::on_alt_setting, py::arg("interface_number"),
                 py::arg("alternate_setting"))
            .def("on_in", [](VirtualInterfaceHandler &, std::uint8_t, std::size_t) { return InResult::no_data(); },
                 py::arg("address"), py::arg("max_length"))
            .def("on_out", [](VirtualInterfaceHandler &, std::uint8_t, py::bytes) { })
            .def("on_control",
                 [](VirtualInterfaceHandler &, const usbipdcpp::SetupPacket &, py::bytes, std::size_t) {
                     return ControlResult::stall();
                 })
            .def("copy_class_specific_descriptor",
                 [](VirtualInterfaceHandler &, std::size_t) { return py::bytes(); }, py::arg("max_length"))
            .def("copy_class_specific_endpoint_descriptor",
                 [](VirtualInterfaceHandler &, const UsbEndpoint &, std::size_t) { return py::bytes(); },
                 py::arg("endpoint"), py::arg("max_length"));

    // HID 基类：报告描述符由处理器持有（Python bytes 通过 keep_alive 保持存活）
    py::class_<HidVirtualInterfaceHandler, PyHidVirtualInterfaceHandler, VirtualInterfaceHandler,
               std::shared_ptr<HidVirtualInterfaceHandler>>(
            m, "HidVirtualInterfaceHandler",
            "HID 接口处理器：Python 子类实现 fill_report(max_length) -> bytes")
            .def(py::init<UsbInterface &, py::bytes>(),
                 py::arg("handle_interface"), py::arg("report_descriptor"),
                 py::keep_alive<1, 2>())
            .def("mark_dirty",
                 [](HidVirtualInterfaceHandler &self) {
                     // 所有 Python 实例都由 trampoline 构造，向下转型安全
                     static_cast<PyHidVirtualInterfaceHandler &>(self).py_mark_dirty();
                 },
                 "标记报告状态已变化并唤醒中断 IN")
            .def("is_connected", &HidVirtualInterfaceHandler::is_connected)
            .def("wait_for_client", &HidVirtualInterfaceHandler::wait_for_client,
                 py::arg("timeout_ms") = -1)
            .def("get_interface", &HidVirtualInterfaceHandler::get_interface,
                 py::return_value_policy::reference_internal)
            .def("fill_report", [](HidVirtualInterfaceHandler &, std::size_t) { return py::bytes(); },
                 py::arg("max_length"))
            .def("on_output_report", [](HidVirtualInterfaceHandler &, py::bytes) { });

    // 设备级处理器
    py::class_<DeviceHandler, std::shared_ptr<DeviceHandler>>(
            m, "DeviceHandler",
            "设备级处理器：持有接口处理器并实现标准请求/描述符服务")
            .def(py::init<UsbDevice &, const usbipdcpp::Version &>(), py::arg("handle_device"),
                 py::arg("usb_version") = usbipdcpp::Version(2, 0, 0),
                 py::keep_alive<1, 2>())
            .def("bind_interface",
                 [](DeviceHandler &self, std::size_t index,
                    std::shared_ptr<VirtualInterfaceHandler> handler) {
                     self.bind_interface(index, std::move(handler));
                 },
                 py::arg("index"), py::arg("handler"))
            .def("bind_interface",
                 [](DeviceHandler &self, UsbInterface &interface,
                    std::shared_ptr<VirtualInterfaceHandler> handler) {
                     self.bind_interface(interface, std::move(handler));
                 },
                 py::arg("interface"), py::arg("handler"))
            .def("interface_handler", &DeviceHandler::interface_handler, py::arg("index"),
                 py::return_value_policy::reference_internal)
            .def("setup_interface_handlers",
                 [](DeviceHandler &self) {
                     if (auto ec = self.setup_interface_handlers()) {
                         throw std::runtime_error("setup_interface_handlers failed: " + ec.message());
                     }
                 })
            .def("change_string_manufacturer", &DeviceHandler::change_string_manufacturer,
                 py::arg("new_str"))
            .def("change_string_product", &DeviceHandler::change_string_product, py::arg("new_str"))
            .def("change_string_serial", &DeviceHandler::change_string_serial, py::arg("new_str"))
            .def("change_string_configuration", &DeviceHandler::change_string_configuration,
                 py::arg("new_str"))
            .def("get_isoch_delay_ns", &DeviceHandler::get_isoch_delay_ns)
            .def("notify_connection", &DeviceHandler::notify_connection, py::arg("connected"))
            // 直接驱动设备核心（测试/无传输场景）：Python 传 setup/OUT 数据、
            // 指定 IN 缓冲长度，返回 (ControlResult, 实际 IN 数据)
            .def("control",
                 [](DeviceHandler &self, const SetupPacket &setup, py::bytes out_data,
                    std::size_t in_length) {
                     const std::string out = out_data;
                     std::vector<std::uint8_t> in(in_length);
                     auto result = self.control(
                             setup, std::span<const std::uint8_t>(
                                            reinterpret_cast<const std::uint8_t *>(out.data()), out.size()),
                             in);
                     const auto length = result.action == ControlAction::DataIn
                                                 ? std::min(result.length, in.size())
                                                 : 0;
                     return py::make_tuple(
                             result, py::bytes(reinterpret_cast<const char *>(in.data()), length));
                 },
                 py::arg("setup"), py::arg("out_data") = py::bytes(), py::arg("in_length") = 0)
            .def("read_in",
                 [](DeviceHandler &self, std::uint8_t address, std::size_t max_length) {
                     std::vector<std::uint8_t> buffer(max_length);
                     auto result = self.read_in(address, buffer);
                     const auto length = result.status == InStatus::Data ? result.length : 0;
                     return py::make_tuple(
                             result,
                             py::bytes(reinterpret_cast<const char *>(buffer.data()), length));
                 },
                 py::arg("address"), py::arg("max_length"))
            .def("write_out",
                 [](DeviceHandler &self, std::uint8_t address, py::bytes data) {
                     const std::string bytes = data;
                     self.write_out(address,
                                    std::span<const std::uint8_t>(
                                            reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                            bytes.size()));
                 },
                 py::arg("address"), py::arg("data"));

    // 兼容旧版名称的薄子类
    py::class_<SimpleDeviceHandler, DeviceHandler, std::shared_ptr<SimpleDeviceHandler>>(
            m, "SimpleDeviceHandler", " 简单设备处理器（兼容旧版名称）")
            .def(py::init<UsbDevice &, const usbipdcpp::Version &>(), py::arg("handle_device"),
                 py::arg("usb_version") = usbipdcpp::Version(2, 0, 0),
                 py::keep_alive<1, 2>());
}
