# 多接口功能装配（VirtualFunction / VirtualDeviceBuilder + IAD）

很多 USB 类不是一个接口能完成的：RNDIS/ECM 是「通信接口 + 数据接口」两个
接口协同，UAC 是「AC 控制接口 + AS 流接口」，UVC 是「VC + VS」。这类设备
用 **功能（`VirtualFunction`）** 声明：一个功能负责自己的接口模板、接口
handler、功能内互连、IAD 和设备级要求；`VirtualDeviceBuilder` 负责统一
装配（接口编号、设备类仲裁、handler 创建、setup 顺序、冲突校验）。

单接口设备的自定义方式见 [custom-device.md](custom-device.md)。

## 推荐用法：VirtualDeviceBuilder + 内置功能

```cpp
#include "usbipdcpp/device/functions/RndisFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"

auto build = VirtualDeviceBuilder(busid, 0x1234, 0x56E5)
                     .set_path("/usbipdcpp/mock_rndis")
                     .add(make_rndis_function(backend.get(), mac))
                     .build();
if (!build) {
    SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
    return 1;
}
server.add_device(std::move(build.device));
```

builder 会：

1. 调用各功能的 `make_interfaces()` 拼接接口，并从 0 连续分配
   `interface_number`；
2. 汇总各功能声明的设备级类信息（冲突返回 `DEVICE_CLASS_CONFLICT`，
   可用 `set_device_class()` 显式覆盖）；
3. 创建设备级 handler（默认 `DeviceHandler`，也可用
   `with_device_handler<T>()` 注入自定义类型）；
4. 校验功能要求的设备级能力（如 RNDIS 需要 MS OS 描述符；能力用接口判断，
   例如实现 `MsOsDescriptorHost`，不绑定具体 handler 子类）和端点地址
   冲突（不同接口复用同一端点地址返回 `ENDPOINT_CONFLICT`，同一接口的
   不同 alt 复用合法）；
5. 逐个功能调用 `configure_device_handler`、`bind_interfaces`，并登记 IAD；
6. 全部功能绑定后统一调用一次 `setup_interface_handlers()`。

RNDIS 的设备类（EF/04/01）和 MS OS Compatible ID（"RNDIS" /
"5162001"）由 `RndisFunction` 自己声明和配置，调用方不需要再手写。

内置功能：

| 功能 | 接口数 | 说明 |
|---|---|---|
| `CdcAcmFunction` | 2 | CDC ACM 串口（通信 + 数据） |
| `EcmFunction` | 2 | CDC ECM 以太网（需外部 `NetworkBackend`） |
| `RndisFunction` | 2 | RNDIS 以太网（Windows 免驱，要求 MS OS 支持） |
| `UvcCameraFunction` | 2 | UVC 摄像头（VC + VS，接管 `VideoSource`） |
| `UacMicrophoneFunction` | 2 | UAC 麦克风（AC + AS IN，接管 `AudioSource`） |
| `UacSpeakerFunction` | 2 | UAC 扬声器（AC + AS OUT，接管 `AudioSink`） |

单接口功能与多接口功能走同一套接口：`interface_count()` 返回 1 即可，
不需要 IAD 时 `interface_association()` 返回空。

## 自定义功能

以下代码位于 `namespace usbipdcpp::device`（或在使用方加
`using namespace usbipdcpp::device;`）。

```cpp
class MyFeature : public VirtualFunction {
public:
    [[nodiscard]] std::size_t interface_count() const override { return 2; }

    [[nodiscard]] std::vector<UsbInterface> make_interfaces(UsbSpeed speed) const override {
        return {MyControlHandler::make_interface(...), MyDataHandler::make_interface(...)};
    }

    // 可选：设备级类信息（多个功能冲突时 builder 报错，可显式覆盖）
    [[nodiscard]] std::optional<DeviceClassInfo> device_class() const override {
        return DeviceClassInfo{0xEF, 0x02, 0x01};
    }

    // 可选：功能要求的设备级能力
    [[nodiscard]] bool requires_feature(DeviceFeature feature) const override {
        return false;
    }

    // 可选：IAD；bFirstInterface 和 iFunction 不用填（生成描述符时回填）
    [[nodiscard]] std::optional<IadDesc> interface_association() const override {
        return IadDesc::make(2, 0x02, 0x06);
    }

    // 可选：配置设备级 handler（调度器、MS OS ID 等）
    std::error_code configure_device_handler(DeviceHandler &) override { return {}; }

    // 必须：创建并互连本功能的 handler
    std::error_code bind_interfaces(DeviceHandler &device_handler,
                                    std::span<UsbInterface *> interfaces, UsbSpeed speed) override {
        auto control = std::make_shared<MyControlHandler>(*interfaces[0]);
        auto data = std::make_shared<MyDataHandler>(*interfaces[1], control.get());
        device_handler.bind_interface(*interfaces[0], control);
        device_handler.bind_interface(*interfaces[1], data);
        control->set_data_handler(data.get());
        return {};
    }

    [[nodiscard]] const char *name() const override { return "MyFeature"; }
};
```

`bind_interfaces` 拿到的接口已按 `interface_number` 定位、地址稳定，数量
等于 `interface_count()`；功能内部通过 `device_handler.bind_interface` 绑定
并建立 handler 之间的引用，调用方不需要知道 `set_xxx_handler` 的名字。

完整可运行示例见 `examples/custom_function/custom_function_main.cpp`
（`mock_custom_function`）：一个厂商私有双接口功能，控制接口响应
GET_VERSION，数据接口 Bulk 回显，演示 handler 互连、IAD 和设备类声明。

## IAD：接口关联描述符

多接口功能要在 Windows 上被识别为**复合设备**必须有 IAD（接口关联描述符，
对齐内核 gadget 各功能的 `*_iad_descriptor`）。没有它，Windows 不会按功能
分组枚举子接口，也不做 MS OS 描述符探测——实测 RNDIS 设备没有 IAD 时被
usbser 误绑成串口（COM 口）而不是网卡。

IAD 是**功能（接口组）的属性**，由功能的 `interface_association()` 声明，
装配时登记到设备级：

```cpp
// bLength/bDescriptorType 自动填；bFirstInterface 生成描述符时按功能首个
// 接口的实际编号回填；iFunction 为 0 时自动取首个接口的 iInterface
std::optional<IadDesc> interface_association() const override {
    return IadDesc::make(2, static_cast<std::uint8_t>(ClassCode::CDC),
                         0x06 /* USB_CDC_SUBCLASS_ETHERNET */);
}
```

- RNDIS/ECM：`IadDesc::make(2, ClassCode::CDC, 0x06)`（通信 + 数据，对齐内核
  f_rndis.c / f_ecm.c）
- UVC：`IadDesc::make(2, CC_VIDEO, SC_VIDEO_INTERFACE_COLLECTION)`，生成的
  iFunction 等于 VC 接口的 iInterface（UVC 1.5 Table 3-1）
- UAC：`IadDesc::make(2, CC_AUDIO, 0, 0)`，iFunction 取 AC 的 iInterface

一个设备可以登记多个 IAD（每个功能各一个），配置描述符生成时按接口顺序
内插，**每个 IAD 紧邻所属功能首个接口描述符之前**。登记时会校验接口存在、
编号不溢出、IAD 之间不重叠。

## 低级 API：装配到已有设备

如果设备已经用 `UsbDevice::make` 建好（例如需要跳号接口号或特殊布局），
用 `attach_function` 走同一条装配路径：

```cpp
if (auto ec = attach_function(*device, function, first_interface_number); ec) {
    // 失败时设备可能已部分绑定，不要继续导出
    return 1;
}
// attach_function 不调用 setup：所有功能都绑定完后统一调用一次。
// device->handler 是传输执行器（桥），设备级 DeviceHandler 从桥取回：
auto bridge = std::dynamic_pointer_cast<VirtualDeviceUrbBridge>(device->handler);
auto handler = bridge->device_handler();
if (auto ec = handler->setup_interface_handlers(); ec) {
    // 接口号重复等错误在这里返回（低级 API 需先 assign_interface_numbers）
    return 1;
}
```

`attach_function` 会按 `first_interface_number` 定位功能接口、调用
`configure_device_handler`/`bind_interfaces`、登记 IAD；设备没有设备级
handler 时自动创建 `DeviceHandler` 和对应的 `VirtualDeviceUrbBridge`。

## interface_number：接口编号的语义与赋值

`UsbInterface::interface_number` 是 USB 规范的 bInterfaceNumber（接口号），
控制请求（SET_INTERFACE 等）按它寻址，配置描述符的 bInterfaceNumber 严格
按它生成。**它与数组下标是两个概念**：

- `make_interface` 等描述符模板工厂**不负责填接口号**（默认 0）；
- builder 按功能添加顺序连续编号（0, 1, 2, ...），调用方不需要手动赋值；
- 低级 API 用 `device->assign_interface_numbers()` 做同样的连续编号；
- 跳号/自定义编号的设备（如模拟真实设备的布局）手动填 `interface_number`，
  但同一功能的接口编号仍必须连续（IAD 的硬性要求）。

## 从旧 helper 迁移

`UvcDeviceHelper` / `UacDeviceHelper` 已删除，原先的调用改为功能对象：

```cpp
// 原来：UvcDeviceHelper::setup(device, 0, std::move(source));
UvcCameraFunction function(std::move(source));
if (auto ec = attach_function(*device, function, 0); ec) {
    return ec;
}

// 原来：UacDeviceHelper::setup_microphone(device, 0, std::move(source), config);
UacMicrophoneFunction function(std::move(source), config);
if (auto ec = attach_function(*device, function, 0); ec) {
    return ec;
}

// 原来：UacDeviceHelper::setup_speaker(device, 0, std::move(sink), config);
UacSpeakerFunction function(std::move(sink), config);
if (auto ec = attach_function(*device, function, 0); ec) {
    return ec;
}
```

`attach_function` 不调用 setup：所有功能都绑定完后统一调用一次
`setup_interface_handlers()`（新代码直接用 `VirtualDeviceBuilder` 更省事）。

注意：`CdcAcm*VirtualInterfaceHandler::make_interface`、`Ecm*`、`Rndis*` 的
`make_interface` 只返回接口模板，**不再自动带 IAD**（IAD 已收归功能）。
直接手工装配这些接口的代码需要改用对应的 `*Function`，或自己调用
`DeviceHandler::add_interface_association()` 登记 IAD，否则 Windows
会把多功能设备拆成单接口设备。
