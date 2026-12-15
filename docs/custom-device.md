# 如何实现一个自定义 USB 虚拟设备

本文讲解如何在 usbipdcpp 中实现自定义的 USB 虚拟设备（不需要真实硬件），包含两种方法：

| 方法 | 需要了解的 USB 知识 | 适用场景 |
|---|---|---|
| [方法一：PipeDevice（通用管道）](#方法一pipedevice通用管道) | 几乎为零 | 只要一个「数据流」设备：主机写进来、设备读走；设备写出去、主机读走 |
| [方法二：继承 VirtualInterfaceHandler](#方法二继承virtualinterfacehandler完全自定义) | 需要了解端点、传输类型、控制请求 | 需要实现特定 USB 类协议（HID/UAC/UVC/MSC），或对控制请求有特殊处理 |

两种方法的共同骨架是一样的（定义设备模型 → 绑定 handler → 启动服务器），区别只在「handler 怎么实现」。

## 背景：虚拟设备的三层结构

虚拟设备按 USB 设备的三级结构组织：

```
UsbDevice（设备描述符 + 接口列表）
 ├── UsbInterface[0] ──── VirtualInterfaceHandler（接口级 handler）
 ├── UsbInterface[1] ──── VirtualInterfaceHandler
 └── ...
 + 设备级 handler：DeviceHandler
```

**数据流**（客户端 `usbip attach` 之后）：

```
主机发 CMD_SUBMIT（一次 USB 传输）
  → Session::receiver 线程读取
  → UrbExecutor（USB/IP 下是 VirtualDeviceUrbBridge）接收 URB
  → DeviceHandler 按端点路由：
     控制传输 → 标准请求由 DeviceHandler 处理，类/厂商请求转 VirtualInterfaceHandler::on_control
     Bulk/Interrupt/Iso → VirtualInterfaceHandler::on_in / on_out / on_iso_*
  → 有结果时立刻通过 TransferResponder 提交 RET_SUBMIT；
     设备暂时没数据时返回 NoData，URB 挂在桥里等 notify_in_ready
  → Session::sender 线程把 RET_SUBMIT 发回主机
```

设备类只实现端点回调，不接触 `TransferHandle`、`TransferResponder` 或
USB/IP 线格式；传输层由 `DeviceHandler` / 桥自动适配。

**描述符是自动生成的**：设备级 handler 根据你定义的 `UsbDevice` / `UsbInterface` / `UsbEndpoint` 结构自动拼出设备描述符、配置描述符、字符串描述符，主机枚举时直接使用，无需手工构造字节流。

## 第一步：定义设备模型

> **库内置 handler 的接口不要手写**：每个内置 VirtualInterfaceHandler 都提供同名静态工厂
> `make_interface(<每个端点一个地址参数>...)`，返回与本 handler 描述符一致的
> `UsbInterface`（如 `KeyboardHandler::make_interface(0x81)`）。接口 handler
> 内部可能对接口结构有硬编码假设（如构造函数里记录端点地址、假定端点数量/属性），
> 手写接口与 handler 的假设不符会导致枚举或数据传输异常，因此 **UsbInterface 一律
> 建议用工厂创建**（自定义 handler 也照此提供自己的工厂，见 [make_interface 工厂](#make_interface-工厂)）。
> 工厂**只返回描述符模板、不绑定 handler**：handler 构造持接口引用，接口对象须先入
> 设备（`UsbDevice::make` 完成后地址稳定）再绑定（见「公共步骤」）。
> `UsbDevice` 则没有此约束——想更灵活地配置时完全可以手动构造（所有成员都可改）。
> 下面的手写 `UsbInterface`/`UsbEndpoint` 仅用于理解底层结构。

> 字符串描述符表（`StringPool`）由设备级 handler 自己持有，每台设备一张；
> 接口名（iInterface）来自接口模型的 `UsbInterface::interface_string`，在
> `setup_interface_handlers()` 时由设备级 handler 登记，同名接口复用同一个字符串
> 索引（空串表示没有接口名）。内置 handler 的 `make_interface` 已经填好默认接口名；
> 自定义接口名直接改 `interface_string` 或在 `VirtualDeviceBuilder` 上调
> `set_interface_string(interface_number, name)`，不需要继承 handler。
> 接口自己的额外字符串（MAC、厂商自定义字符串等）在
> `on_setup_interface_handlers()` 里通过 `get_string_pool()` 登记：
>
> ```cpp
> #include "usbipdcpp/utils/StringPool.h"
>
> class MyInterfaceHandler : public VirtualInterfaceHandler {
> public:
>     using VirtualInterfaceHandler::VirtualInterfaceHandler;
>
>     std::error_code on_setup_interface_handlers() override {
>         if (vendor_string_index == 0) {                  // 幂等：重复 setup 不重复占索引
>             auto index = get_string_pool().try_new_string(L"Vendor String");
>             if (!index) {
>                 return make_error_code(ErrorType::STRING_POOL_FULL);
>             }
>             vendor_string_index = *index;
>         }
>         return VirtualInterfaceHandler::on_setup_interface_handlers();
>     }
>
>     std::uint8_t vendor_string_index = 0; // 厂家控制请求里用它回 iInterface 之外的字符串
> };
> ```
>
> `on_setup_interface_handlers()` 返回 `std::error_code`：返回非空时
> `setup_interface_handlers()` 立即停止并原样返回该错误（不再抛
> `std::system_error`），调用方据此中止设备导出；派生类重写时必须先/后调用
> 基类实现并传递返回值（若需要基类行为，先调用基类实现）。

字符串所在的 `StringPool` 由设备 handler 持有，主机按 `GET_DESCRIPTOR(STRING, index)`
取回；索引 0 是 Language ID，1–255 可分配给任意自定义字符串。

### 改设备名和接口名

**设备级字符串**（制造商、产品名、序列号、配置名）由 `DeviceHandler` 的
`change_string_manufacturer()` / `change_string_product()` / `change_string_serial()` /
`change_string_configuration()` 修改。要在把设备导出给 Server 之前改完：

```cpp
auto device_handler = device->with_device_handler<DeviceHandler>();
device_handler->change_string_manufacturer(L"我的公司");
device_handler->change_string_product(L"我的设备");
device_handler->change_string_serial(L"0001");     // 默认没有序列号，设置时新分配一个索引
device_handler->change_string_configuration(L"我的配置");
if (auto ec = device_handler->setup_interface_handlers(); ec) {
    return 1;   // 接口号冲突、字符串池满等，导出前中止
}
```

**接口名（iInterface）**来自 `UsbInterface::interface_string`，在
`setup_interface_handlers()` 时登记进设备字符串池；同名接口共用同一个字符串
索引（如 UVC 的 VC/VS 必须保持同名，否则装配会返回 `INVALID_ARG`），空串表示
没有接口名。内置 handler 的 `make_interface` 带有默认名字，要自定义直接在导出
前改接口模型，或用 builder：

```cpp
// 直接改接口模型（接口对象地址已稳定之后）
interfaces[0].interface_string = L"我的 HID 接口";

// 或使用 VirtualDeviceBuilder：按最终 bInterfaceNumber 指定，空串清除接口名；
// 接口号不存在时 build() 返回 INVALID_ARG
auto result = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                      .add<KeyboardHandler>(0x81)
                      .set_interface_string(0, L"我的 HID 接口")
                      .build();
```

不需要为改接口名继承 handler。


所有设备都从定义描述符结构开始：

```cpp
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/core/Device.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

// 接口定义：class/subclass/protocol 是 USB 类标识（0xFF = vendor 自定义类）
std::vector<UsbInterface> interfaces = {
        UsbInterface{
                .interface_class = 0xFF,        // vendor specific
                .interface_subclass = 0x00,
                .interface_protocol = 0x00,
                .endpoints = {{                 // 外层 = alternate setting 列表，内层 = 该 alt 的端点
                        UsbEndpoint{
                                .address = 0x81,          // 0x80 | 端点号 1 = IN（设备 → 主机）
                                .attributes = 0x02,       // Bulk（0x03 = Interrupt，0x01 = Isochronous）
                                .max_packet_size = 64,    // Full speed 的 bulk 上限
                                .interval = 0,
                        },
                        UsbEndpoint{
                                .address = 0x02,          // OUT（主机 → 设备）
                                .attributes = 0x02,
                                .max_packet_size = 64,
                                .interval = 0,
                        },
                }},
        },
};

// 设备定义：VID/PID、速度、接口列表、EP0
auto device = std::make_shared<UsbDevice>(UsbDevice{
        .path = "/usbipdcpp/my_device",   // 设备路径（usbip list 显示用）
        .busid = "1-1",                   // busid（usbip attach -b 用的标识）
        .bus_num = 1,
        .dev_num = 1,
        .speed = static_cast<std::uint32_t>(UsbSpeed::Full),
        .vendor_id = 0x1234,
        .product_id = 0x5678,
        .device_bcd = 0x0100,
        .device_class = 0x00,             // 0 = 在接口层定义类
        .device_subclass = 0x00,
        .device_protocol = 0x00,
        .configuration_value = 1,
        .num_configurations = 1,
        .interfaces = interfaces,
        .ep0_in = UsbEndpoint::get_ep0_in(UsbSpeed::Full),
        .ep0_out = UsbEndpoint::get_ep0_out(UsbSpeed::Full),
});
```

关键点：

- **端点地址**：高位置 1 是 IN（设备→主机），低 7 位是端点号。EP0 是控制端点，不用手动定义（上面的 `ep0_in`/`ep0_out` 字段）
- **`attributes`**：低 2 位是传输类型——`0x00` 控制、`0x01` 等时、`0x02` Bulk、`0x03` 中断。HID 用中断端点，存储/MSC 用 Bulk
- **`endpoints` 是 `vector<vector<UsbEndpoint>>`**：外层下标是 alternate setting（alt 0 必须有）
- **`speed`** 决定 EP0 大小（Full=64，Low=8）和描述符里的 bMaxPacketSize0，也决定了 `max_packet_size` 的合理取值

## 公共步骤：绑定 handler 并启动服务器

两种方法共用的骨架（方法一/二各自替换 `bind_interface` 那一行）：

```cpp
// 1. 创建设备级 handler，并把各接口的 handler 绑到它上面（关键一步）
auto handler = device->with_device_handler<DeviceHandler>();
handler->bind_interface<XXXInterfaceHandler>(0 /* 接口下标 */);
// 把所有接口 handler 的端点注册进设备级路由表；失败在导出前中止
if (auto ec = handler->setup_interface_handlers(); ec) {
    return 1;   // 端点路由注册失败等
}

// 2. 注册到服务器并启动
Server server;
server.add_device(std::move(device));

asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), 53240};
if (auto ec = server.start(endpoint); ec) {
    SPDLOG_ERROR("服务器启动失败：{}", ec.message());
    return 1;
}
// 连接：usbip attach -r <主机> -b 1-1
```

---

## 方法一：PipeDevice（通用管道）

`PipeDevice` 把设备实现成一组 FIFO：**不需要实现任何 USB 协议细节**，所有端点自动管道化，标准控制请求自动处理。业务代码只面对两个阻塞函数：

```cpp
#include "usbipdcpp/device/devices/PipeHandler.h"

struct PipeXfer {
    std::uint8_t ep;                  // 端点地址（含方向位）；控制请求时为 0
    std::optional<SetupPacket> setup; // 仅控制请求（ep==0）时有效
    PipeData data;                    // OUT 数据或控制请求数据（字节队列，见下）
};

bool read(PipeXfer &xfer, std::uint32_t timeout_ms = 0);       // 等一个 OUT 传输或非标准控制请求
std::size_t write(const PipeXfer &xfer, std::uint32_t timeout_ms = 0); // 发数据到 IN 端点（FIFO 满则阻塞）
```

- `read()`：阻塞等待主机发来的 OUT 数据（或 class/vendor 控制请求，此时 `setup` 有值）。`timeout_ms = 0` 无限等；断连返回 false
- `write()`：把数据写入指定 IN 端点的 FIFO。**FIFO 满时阻塞**（等主机把数据读走），`timeout_ms = 0` 无限等；断连返回 0
- 退出语义：断连时 `read` 返回 false、`write` 返回 0；`read` 会先把已排队的 OUT 数据消费完再返回 false

`PipeData` 是字节队列（`RuntimeQueue<std::uint8_t, ...>`）：普通构建按需增长，零堆构建
用固定容量并把一笔超长 OUT 拆成多块排队，块边界由调用方按 `ep` 自行拼回。

### 完整示例（回显设备）

```cpp
#include <atomic>
#include <thread>

#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/PipeHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main() {
    // （第一步里的 interfaces 定义，bulk IN 0x81 + bulk OUT 0x02，vendor 类）

    auto device = std::make_shared<UsbDevice>(UsbDevice{ /* 第一步里的设备定义 */ });
    PipeDevice pipe;
    auto pipe_interface = pipe.add_interface(device->interfaces[0]);
    auto device_handler = device->with_device_handler<DeviceHandler>();
    device_handler->bind_interface(0, pipe_interface);
    if (auto ec = device_handler->setup_interface_handlers(); ec) {
        return 1;
    }

    Server server;
    server.add_device(std::move(device));
    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), 53240};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    std::atomic<bool> running{true};
    // 业务线程：收到的 OUT 数据原样发回 IN 端点
    std::thread echo_thread([&]() {
        PipeXfer xfer;
        while (running) {
            if (pipe.read(xfer, 200)) {               // 200ms 超时轮询，便于退出
                pipe.write(PipeXfer{.ep = 0x81, .data = std::move(xfer.data)}, 200);
            }
        }
    });

    std::cin.get();
    running = false;      // 先停业务线程
    echo_thread.join();
    server.stop();        // 再停服务器
    return 0;
}
```

完整可编译版本见 `examples/mock_pipe/mock_pipe_main.cpp`（含回显 + 周期消息两个线程）。

**不需要业务线程的回显**：设置 OUT 同步回调后，OUT 数据直接在传输层回调里
处理，不再进入 `read()` 队列。回调必须快速返回；回显要用非阻塞的
`try_write()`，FIFO 满时它会立即返回 0，不要在回调里调用会阻塞的 `write()`：

```cpp
pipe.set_in_fifo_capacity(1 << 20);
pipe.set_out_handler([&pipe](std::uint8_t, std::span<const std::uint8_t> data) {
    pipe.try_write(0x81, data);   // 满了就丢/由设备协议自己重试
});
```

非标准控制请求也可以同步应答：`set_control_handler` 的回调签名与
`VirtualInterfaceHandler::on_control` 相同，未设置时 OUT 控制请求仍进入
`read()` 队列、IN 控制请求 STALL。

**退出顺序有讲究**：业务线程必须**先退出**（不再调用 `read`/`write`），再
`server.stop()`——否则 handler 随会话析构时，业务线程还阻塞在 read/write 上
就是 use-after-free（示例里用 `running` 标志 + 短超时轮询实现）。

### 需要 USB 类识别符时

管道设备默认是 vendor 类（接口 class=0xFF），**主机端没有驱动会加载**。要让主机按特定设备类识别（如 HID 鼠标），两个步骤：

1. 接口的 `interface_class` 改成对应类（如 `ClassCode::HID`），并把端点类型改成该类的规范（HID 用中断端点）
2. 提供类描述符——`PipeDevice` 本身不生成类描述符，需要手动设置（在连接前）：

```cpp
// HID 设备：HID 描述符（type 0x21）挂在接口描述符之后
pipe.set_class_specific_descriptor({
        0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x3E, 0x00,  // HID 描述符（9 字节）
});
// HID 报告描述符（type 0x22）：主机 GET_DESCRIPTOR 时按类型返回
pipe.set_custom_descriptor(0x22, report_descriptor_bytes);
```

参考 `examples/mock_pipe_hid/` 的完整例子。

### 标准请求行为可配置

管道设备的接口级标准请求默认行为：接受接口定义里存在的 alt（SET_INTERFACE，
其余拒绝）；接口级 CLEAR/SET_FEATURE 回 STALL（USB 2.0 Table 9-6 只给设备
和端点定义了标准 feature selector，接口级没有合法 selector，§9.4 要求 STALL）；
端点级 CLEAR/SET_FEATURE 由基类的 ENDPOINT_HALT 状态机处理（§9.4.5）。
需要特殊行为时，在连接前设置回调结构体 `standard_request_handler`——8 个回调
对应 8 个接口/端点级标准请求，未设置的回调保持默认行为。回调在传输层的控制
请求上下文调用，必须快速返回，第一个参数是 `PipeDevice` 自身的引用：

```cpp
// 演示重写方式（默认实现已经是 STALL；这里展示如何接管接口级 SET_FEATURE）
PipeStandardRequestHandler handler;
handler.set_feature = [](PipeDevice &pipe, std::uint16_t feature_selector, std::uint32_t *p_status) {
    *p_status = static_cast<std::uint32_t>(UrbStatusType::StatusEPIPE);
};
pipe.set_standard_request_handler(std::move(handler));
```

| 回调成员 | 对应请求 | 回调参数（除 pipe 引用外） |
|---|---|---|
| `clear_feature` / `set_feature` | 接口级 CLEAR/SET_FEATURE | feature_selector, p_status |
| `endpoint_clear_feature` / `endpoint_set_feature` | 端点级 CLEAR/SET_FEATURE | feature_selector, ep_address, p_status |
| `get_interface` | GET_INTERFACE | p_status（返回当前 alt） |
| `set_interface` | SET_INTERFACE | alternate_setting, p_status |
| `get_status` / `endpoint_get_status` | 接口/端点级 GET_STATUS | (ep_address), p_status（返回状态值） |

`p_status` 是应答状态（0 = 成功），非 0 时主机收到对应的 USB 错误。

### 适用边界

- 数据面只有「读 OUT 流 + 写 IN 流」两种操作——所有端点共享同一个数据流，没有按端点区分的语义
- 标准控制请求（枚举）自动处理；**非标准**控制请求（class/vendor setup）会出现在 `read()` 返回的 `PipeXfer` 里（`ep==0`、`setup` 有值），应答用 `write({.ep = 0, .data = ...})`
- 不适合：需要响应主机的带状态查询/配置类协议（如音频的采样率协商、UVC 的流参数协商）——这些控制请求又多又杂，管道模型处理起来不自然

---

## 方法二：继承 VirtualInterfaceHandler（完全自定义）

**这是实现自定义设备的推荐方式。** 需要实现类特定协议时，继承接口级 handler。先看继承关系：

```
VirtualInterfaceHandler              ← 虚拟设备的接口级基类
 ├── HidVirtualInterfaceHandler      （HID 基类：键盘/鼠标/手柄/数字化仪）
 ├── CdcAcmCommunicationInterfaceHandler / CdcAcmDataInterfaceHandler
 ├── EcmCommunicationInterfaceHandler / EcmDataInterfaceHandler
 ├── RndisCommunicationInterfaceHandler / RndisDataInterfaceHandler
 ├── UacAudioControlHandler / UacAudioStreamingSourceHandler / UacAudioStreamingSinkHandler
 ├── UvcVideoControlHandler / UvcVideoStreamingHandler
 └── 你自己的 handler                ← 从这里继承
```

设备级 handler 用 `DeviceHandler`（标准请求、描述符、配置状态由库处理），
接口 handler 只需实现自己关心的端点/控制回调；没重写的回调有安全的默认行为。

### 标准请求：库内部处理，默认行为已够用

**标准控制请求（枚举/状态查询）的解析和应答全部在库内部完成**（设备级
`DeviceHandler::control`）：

```
主机发标准控制请求（bmRequestType 低 5 位 = 0，如 GET_DESCRIPTOR / SET_ADDRESS /
SET_CONFIGURATION / GET_STATUS / GET_INTERFACE / SET_INTERFACE / SET_FEATURE ...）
  └→ DeviceHandler 解析并应答
       ├─ recipient = 设备   → 内部处理（描述符、地址、配置……全部自动）
       └─ recipient = 接口/端点 → 更新 DeviceHandler 状态（alt/halt/端点表）
                                 并通知 handler（on_alt_setting / on_endpoint_halt 等）；
                                 typed 标准请求钩子（request_get_status 等）可先接管
```

继承 `VirtualInterfaceHandler` 后**不需要实现任何端点函数**，基类默认行为是
安全的；设备类通常只需要重写：

| 回调 | 默认行为 |
|---|---|
| `on_in` | 返回 `NoData`（传输层挂起 URB 或 NAK） |
| `on_out` | 丢弃数据 |
| `can_receive` | 总是 true |
| `on_iso_in` / `on_iso_out` | 返回 0 长度 / 返回成功状态 0 |
| `on_control` | STALL（类/厂商请求必须自己实现） |
| `request_get_status` / `request_set_feature` / `request_clear_feature` | 返回 `nullopt`，交给 DeviceHandler 默认处理 |
| `request_get_interface` / `request_set_interface` | 返回 `nullopt`，交给 DeviceHandler 默认处理 |
| `request_endpoint_get_status` / `request_endpoint_set_feature` / `request_endpoint_clear_feature` / `request_endpoint_sync_frame` | 返回 `nullopt`，交给 DeviceHandler 默认处理 |
| `on_connection` / `on_disconnection` | 空；设备类在这里启动/停止自己的 worker |
| `on_endpoint_enable` / `on_endpoint_disable` / `on_endpoint_halt` | 空；用于同步类状态 |

DeviceHandler 已经接管配置/alt/halt/端点表：`SET_CONFIGURATION`、`SET_INTERFACE` 和
端点 `SET/CLEAR_FEATURE(ENDPOINT_HALT)` 的应答默认由 `DeviceHandler` 负责，
设备类只通过 `on_configuration` / `on_alt_setting` / `on_endpoint_halt` 收到
状态变化通知。接口/端点 recipient 的标准请求按类型分派到上表的 typed hook
（签名统一为 `(setup, out_data, in_buffer)`，返回 `std::optional<ControlResult>`）；
返回 `nullopt` 时走 DeviceHandler 的默认处理（GET_STATUS 回 0、按 DeviceHandler
维护的 alt/halt 状态应答等）。GET_DESCRIPTOR 的接口/端点类描述符走
`copy_descriptor` / `class_specific_descriptor_*`，不再有通用的 `on_standard_request`
逃生口。

**只有非标准请求（CLASS/VENDOR 类型）才需要你自己解析**——回调是
`on_control(setup, out_data, in_buffer)`，默认 STALL。例如 HID 的
GET_REPORT/SET_REPORT 是 class 请求，由 `HidVirtualInterfaceHandler` 在这个回调里解析。

`on_control` 返回 `ControlResult`：`handled()`（无数据阶段）、
`data_in(n)`（已把 n 字节写进 `in_buffer`）、`stall()` 或 `deferred()`。
IN 请求暂时拿不到数据时返回 `deferred()`，传输层保持 EP0 挂起（USB/IP 不回
RET_SUBMIT，即设备 NAK），业务线程准备好后调用 `notify_control_ready()`，
传输层会用同一份 setup 和 IN 缓冲重新询问。`deferred()` 只对 IN 方向有效：
OUT/无数据阶段的请求数据已经收到，必须当场处理完。
（控制传输的 deferred 行为对应 USB 2.0 §9.2.6：控制传输的数据阶段由设备
通过 NAK 控制节奏。）

### IN 数据面的「NoData + 就绪通知」模式

USB 设备协议是**异步**的：主机发 IN 请求时设备可能没有数据，设备有数据时主机可能没在请求。端点契约把这件事直接表达出来：

```
主机发 IN URB → 传输层（USB/IP 的桥）调用 on_in(ep, buffer)
  ├─ 有数据     → 返回 InResult::data(n) 或 zero_length()
  └─ 暂时没数据 → 返回 InResult::no_data()
                  桥把 URB 挂起（按端点 FIFO），等 notify_in_ready

业务线程产生数据 → notify_in_ready(ep)
  → 桥重试该端点挂起的 URB，重新调用 on_in
  → 有数据就回 RET_SUBMIT，没数据继续挂起
```

- `InResult` 三态：`no_data()`（暂时没有）、`zero_length()`（明确发 ZLP）、
  `data(n)`（n 字节）。`zero_length` 必须单独存在，不能和“没数据”混用。
- `on_out` 是**同步消费**：数据只在回调期间有效，需要异步处理必须自己拷贝。
  接收不过来时重写 `can_receive(address, length)` 返回 false（表示整笔放不下），
  传输层会按 USB 2.0 §8.5.1 NAK/挂起 URB，等 `notify_out_ready()` 后再投递。
- `on_in` / `on_out` / `on_control` **禁止阻塞**：它们运行在传输层的数据路径
  （USB/IP 收包线程或调用 `notify_*` 的线程、DCD USB 任务、raw-gadget 端点 worker）。
  耗时逻辑放到设备自己的 worker，数据准备好后调用 `notify_in_ready`。
- **不要在持有自己的锁时调用 `notify_*`**：URB 桥路径（USB/IP、usbredir、
  raw-gadget、loopback）会在调用线程里同步重入 `on_in` / `on_out` / `on_control`
  并完成挂起的 URB；如果此时还持着自己的非递归锁会自锁死（示例里都是先解锁再
  notify）。DCD 后端只置位，回调随后在 USB 任务里执行。
- 不需要 `InChannel`、`TransferHandle`、`Session`：缓冲由传输层提供，设备类
  只在回调期间读写；完成/取消由传输层负责。

**完整示例：一个回显接口 handler**（OUT 收什么，IN 还什么，顺带响应一个 vendor 控制请求）：

```cpp
#include <algorithm>
#include <deque>
#include <mutex>
#include <span>

#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

class EchoInterfaceHandler : public VirtualInterfaceHandler {
public:
    explicit EchoInterfaceHandler(UsbInterface &interface)
        : VirtualInterfaceHandler(interface) {
    }

    /**
     * @brief 创建回显接口（描述符模板，未绑定 handler）。库内置 handler 都提供
     * 同名工厂，自定义 handler 可选提供（约定见下文「make_interface 工厂」小节）。
     * @param in_ep Bulk IN 端点地址（设备→主机）
     * @param out_ep Bulk OUT 端点地址（主机→设备）
     */
    static UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep) {
        UsbInterface i{
                .interface_class = static_cast<std::uint8_t>(ClassCode::VendorSpecific),
                .interface_subclass = 0x00,
                .interface_protocol = 0x00,
                .endpoints = {{UsbEndpoint{.address = in_ep,
                                           .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                           .max_packet_size = 64,
                                           .interval = 0},
                               UsbEndpoint{.address = out_ep,
                                           .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                           .max_packet_size = 64,
                                           .interval = 0}}},
        };
        return i;
    }

    // ===== IN：有数据就填 buffer，没有就返回 NoData，让传输层挂起 URB =====
    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override {
        std::lock_guard lock(mutex_);
        if (pending_.empty()) {
            return InResult::no_data();
        }
        const auto count = std::min(buffer.size(), pending_.size());
        std::copy_n(pending_.begin(), count, buffer.begin());
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(count));
        return InResult::data(count);
    }

    // ===== OUT：数据只在回调期间有效，异步处理必须在这里拷贝 =====
    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override {
        {
            std::lock_guard lock(mutex_);
            pending_.insert(pending_.end(), data.begin(), data.end());
        }
        notify_in_ready(0x81);   // 叫醒该端点上挂起的 IN URB
    }

    // ===== 类/厂商控制请求：vendor 0xAA 返回两个字节 =====
    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t>,
                             std::span<std::uint8_t> in_buffer) override {
        if (setup.request == 0xAA && !setup.is_out()) {
            if (in_buffer.size() < 2) {
                return ControlResult::stall();
            }
            in_buffer[0] = 0x42;
            in_buffer[1] = 0x00;
            return ControlResult::data_in(2);
        }
        return ControlResult::stall();
    }

private:
    std::mutex mutex_;
    std::deque<std::uint8_t> pending_;
};
```

> 注意：
> - **回调必须快速返回**：`on_in` / `on_out` / `on_control` 在传输层数据路径
>   执行（USB/IP 收包线程或调用 `notify_*` 的线程、DCD USB 任务或 raw-gadget
>   端点 worker），禁止 sleep、等条件变量或做长块 I/O。需要异步的协议（UAC
>   音频、UVC 视频）在自己的 worker 里生成数据，然后调用 `notify_in_ready`。
> - **不要持锁调用 `notify_*`**：URB 桥路径会同步重入回调，持自己的锁通知会
>   自锁死；先在锁内改完状态，解锁后再 notify。
> - **缓冲只在回调期间有效**：`on_in` 的 `buffer` 和 `on_out` 的 `data` 都由
>   传输层提供，回调返回后不能保存指针；异步处理必须自己拷贝。
> - **断连后不得再通知**：`on_disconnection()` 返回后不能再调用
>   `notify_in_ready` / `notify_out_ready`，设备类的 worker 必须在这里停掉。
> - 多端点：同一个 handler 通过 `address` 区分端点；每个端点的 IN 挂起队列由
>   传输层维护，同端点保持 FIFO 顺序。
> - 完整参照：`include/usbipdcpp/device/devices/KeyboardHandler.h`（HID 报告 +
>   `notify_in_ready`）、`CdcAcmVirtualInterfaceHandler.h`（字节流 + 多端点）、
>   `PipeHandler.h`（通用 FIFO）。

### 完整文件：绑定与使用

两个绑定入口的区别：

- `device->with_device_handler<DeviceHandler>(...)`——创建设备级 handler（每个
  虚拟设备一个；设备级实现固定为 `DeviceHandler`，通常不需要自定义）
- `device_handler->bind_interface<T>(i, ...)`——给**单个接口**绑定接口级 handler。
  接口处理器只属于虚拟设备；必须在设备级 handler 创建之后调用（handler 构造持
  接口引用，接口入 `device->interfaces` 后地址才稳定；`make_interface` 只返回
  描述符模板，不绑 handler）。
  `setup_interface_handlers()` 要求**每个接口都已绑定 handler**：handler 数量与
  接口数量不一致、或任一接口为空都会返回 `INVALID_ARG`，不会静默跳过；方法一的
  `PipeDevice` 需要先调用 `add_interface(device->interfaces[i])` 建出接口 handler，
  再显式绑定。

### make_interface 工厂

库内置 handler 都提供同名静态工厂，按接口列出：

| handler | 工厂 |
|---|---|
| `KeyboardHandler` / `RelativeMouseHandler` / `AbsoluteMouseHandler` / `GamepadHandler` / `DigitizerHandler` | `make_interface(in_ep)`（Gamepad 另有可选 `out_ep`） |
| `MscBulkOnlyHandler` | `make_interface(in_ep, out_ep, ...)` |
| `CdcAcmCommunicationInterfaceHandler` | `make_interface(interrupt_in_ep)` |
| `CdcAcmDataInterfaceHandler` | `make_interface(in_ep, out_ep, max_packet_size)` |
| `EcmCommunicationInterfaceHandler` / `RndisCommunicationInterfaceHandler` | `make_interface(interrupt_in_ep)` |
| `EcmDataInterfaceHandler` / `RndisDataInterfaceHandler` | `make_interface(in_ep, out_ep, ...)` |
| `UacAudioControlHandler` | `make_interface(interrupt_in_ep, speed)` |
| `UacAudioStreamingSourceHandler` / `UacAudioStreamingSinkHandler` | `make_interface(iso_ep, max_packet_size, ...)` |
| `UvcVideoControlHandler` / `UvcVideoStreamingHandler` | `make_interface(interrupt_in_ep / iso_in_ep, ...)` |

具体参数和默认值以各头文件为准；共同约定如下：
```cpp
// 形参 = 该接口每个端点一个地址（参数名即用途），调用方可显式指定任意地址；
// 端点属性（attributes/max_packet_size/interval/方向）由工厂给定合理默认，
// 返回未绑定 handler 的描述符模板（handler 由调用方在设备创建后绑定）
static UsbInterface make_interface(std::uint8_t in_ep, std::uint8_t out_ep);
```

约定：

- **工厂只描述接口，不绑定 handler**：handler 构造持接口引用，接口对象入设备
  （`UsbDevice::make` 完成）后地址才稳定，此时在设备级 handler 上调用
  `bind_interface<T>(i, ...)` 绑定
- **端点地址必须显式传**（不能省）——外界要能控制端点号，参数名即该端点的用途
- **handler 构造带业务参数**（如 AbsoluteMouseHandler 的屏幕尺寸、DigitizerHandler 的
  坐标上限）：绑定时传给 bind_interface，工厂不接收
- **同方向多端点需要区分"作用"**（如同一接口两个 IN 端点用途不同）：工厂的地址参数
  不足以表达语义，由该 handler 的**构造函数**额外收一份「用途端点地址」，调用方
  绑定（bind_interface）时透传，handler 内部按用途记住地址、按 ep 分流。框架层不做映射猜测
- 自定义 handler 可选提供同名工厂（上面 EchoInterfaceHandler 就是范例），不提供也不
  影响——`UsbInterface` 仍可手写聚合 + `device_handler->bind_interface<T>(i, ...)` 绑定
- **UsbDevice 可以手动构造**：需要比 make 参数更灵活的配置时（如接口数量动态变化），
  直接 `UsbDevice{...}` 聚合初始化即可（所有成员都可改）；**UsbInterface 则建议一律
  走工厂**——接口 handler 内部可能硬编码了接口的端点结构（构造时记录端点地址、
  假定端点数量/属性），手写接口与 handler 的假设不一致会在枚举或数据传输时出问题
- 设备级同理：`UsbDevice::make(busid, vid, pid, interfaces, ...)` 一步建好设备——
  默认参数按改动频率从高到低排列（`bus_num`/`dev_num`/`device_class`/`path`/`speed` 在前，
  后面是 `device_bcd`/`device_subclass`/`device_protocol`/`configuration_value`/
  `num_configurations`），EP0 按 speed 自动生成；返回后仍可改任意字段再绑定设备级 handler
- **多接口手动装配必须调用 `device->assign_interface_numbers()`**：`UsbDevice::make` 不会
  自动给 `interface_number` 赋值（默认全是 0），不调用时配置描述符会带重复的
  `bInterfaceNumber`，主机只能寻址/claim 到其中一个接口。`setup_interface_handlers()`
  检测到重复接口号会返回 `INTERFACE_NUMBER_CONFLICT`，**必须检查这个返回值**，不能
  静默继续导出。走 `VirtualDeviceBuilder` 时编号由 builder 完成，不需要手动调用。

把上面各段拼起来，一个完整的自定义设备文件长这样（接口定义用
`EchoInterfaceHandler::make_interface`；数据面在接口 handler 内部，设备不需要业务线程）：

```cpp
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

// 这里放上面定义的 EchoInterfaceHandler 类

int main() {
    // EchoInterfaceHandler::make_interface 返回描述符模板（vendor 类，bulk IN
    // 0x81 + bulk OUT 0x02）；接口 handler 须在设备级 handler 创建后绑定
    // （handler 持接口引用，接口入设备后地址才稳定）
    auto device = UsbDevice::make("1-1", 0x1234, 0x5678,
                                  {EchoInterfaceHandler::make_interface(0x81, 0x02)});
    // 手动装配路径：make 不填 interface_number（默认 0）。单接口看不出问题，
    // 多接口不调用会生成重复 bInterfaceNumber，主机只能 claim 到接口 0
    device->assign_interface_numbers();
    auto device_handler = device->with_device_handler<DeviceHandler>();
    device_handler->bind_interface<EchoInterfaceHandler>(0);
    // 必须：注册端点路由 + 接口 handler；重复接口号等错误会在这里返回
    if (auto ec = device_handler->setup_interface_handlers(); ec) {
        SPDLOG_ERROR("setup failed: {}", ec.message());
        return 1;
    }

    Server server;
    server.add_device(std::move(device));
    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), 53240};
    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    std::cin.get();
    server.stop();
    return 0;
}
```

### 自定义端点的传输操作器（可选）

默认每个接口的端点走 `GenericTransferOperator`：它按请求分配缓冲，传输层通过
`transfer_buffer()` 读写 payload。只有下面这些情况才需要给端点换一个操作器：

- 想避开中间缓冲：让传输层用 sendfile/splice/TransmitFile 在 socket 与存储
  `StorageBackend` 之间直接搬数据（MSC 的 bulk 端点）；
- 端点必须使用固定地址/DMA 缓冲，或由设备类自己管理缓冲生命周期；
- payload 需要特殊布局（例如在数据前预留协议头或对齐）；
- 需要按端点独立的池/长度策略，而通用池的预算不合适。

普通 HID、CDC、UAC 等不需要：数据量小，通用操作器已经够用。

限制：操作器只对经过 `VirtualDeviceUrbBridge` 的 URB 传输生效（USB/IP、
usbredir、loopback、raw-gadget）。DCD 不经过 URB/操作器，直接用端点缓冲调用
`DeviceHandler` 的端点回调。

接口 handler 通过重写 `get_transfer_operator()` 提供操作器，**不需要、也不允许
自行注册到桥**：`setup_interface_handlers()` 会遍历该接口所有 alt setting 的
端点，把返回的操作器绑定到每个端点；没有返回操作器的接口由 DeviceHandler 自动分配一个
`GenericTransferOperator`。操作器可以是 handler 自己（`return this`，此时
handler 同时继承 `TransferOperator`），也可以是 handler 持有的成员。

```cpp
class MyInterfaceHandler : public VirtualInterfaceHandler, public TransferOperator {
public:
    // ... 实现 TransferOperator 的接口 ...
    TransferOperator *get_transfer_operator() override { return this; }
};
```

操作器按接口绑定：该接口所有 alt setting 的端点都会拿到同一个操作器，
所以实现必须覆盖这些端点；需要区分时在方法里按 `request.endpoint` 分支
（MSC 的 IN/OUT 就是共用一个操作器）。生命周期由 handler 持有：操作器必须
活到设备和桥销毁。

实现上继承 `TransferOperator`，至少实现 `alloc_transfer_handle`、
`free_transfer_handle`、`get_actual_length`、`transfer_is_in`、
`get_iso_descriptor`；数据面通常还要实现 `transfer_buffer`、
`set_actual_length`、`payload_offset`。要直连再实现 `receive_direct`/
`send_direct`/`bind_direct_in`/`direct_out_received`。handle 可以是自己的
结构体，定义 `static from_handle(void *)` 并用
`static_assert(FromHandleTransfer<...>)` 约束。

完整实现参考 `include/usbipdcpp/device/devices/MscTransferOperator.h` 和
`MscBulkOnlyHandler::get_transfer_operator()`，装配侧见
`examples/mock_msc/MscDevice.h`（只需要绑 handler，不需要接触桥）。

### 更真实的参考实现

| 文件 | 特点 |
|---|---|
| `include/usbipdcpp/device/devices/KeyboardHandler.h` + `src/device/devices/KeyboardHandler.cpp` | 继承 `HidVirtualInterfaceHandler` 的完整设备：报告描述符、报告数据面、LED 状态 |
| `examples/mock_keyboard/mock_keyboard_main.cpp` | 上述 handler 的完整用法（含 `press_key` 业务线程） |
| `src/device/devices/HidVirtualInterfaceHandler.cpp` | 中断端点的 `on_in` + `NoData` 挂起 + `notify_in_ready` 推送，最干净的参照 |
| `src/device/devices/CdcAcmVirtualInterfaceHandler.cpp` | 多端点 + 环形缓冲 + `can_receive` 背压 + alt setting，接口有 alt 时的样例 |
| `src/device/devices/PipeHandler.cpp` | `PipeDevice` 聚合多个接口 handler 的样例 |

## 两种方法对比

| | PipeDevice | 继承 VirtualInterfaceHandler |
|---|---|---|
| 学习成本 | 低：read/write 两个函数 | 高：要懂端点/传输类型/控制请求 |
| 数据面 | 统一数据流（所有端点共享） | 每端点/每接口独立语义 |
| 控制请求 | 标准请求自动处理；非标准的经 read() 透出 | 完全自己实现（可精确应答每种 class/vendor 请求） |
| 典型用途 | 通用管道、串口转发、简单回显、HID 快速原型 | HID/UAC/UVC/MSC 等真实 USB 类、带状态协商的设备 |
| 主机驱动 | 默认 vendor 类无驱动；需类描述符时手动 set_* | 接口 class 正确 + 类描述符齐全，主机驱动直接加载 |

**怎么选：实现自定义设备推荐方法二（继承 `VirtualInterfaceHandler`）**。
方法一适合「整设备就是一个字节管道」的场景（如把虚拟设备当文件读写），
一旦要按端点区分语义、或实现特定 USB 类协议（HID 报告、CDC 控制线状态、
UVC 流协商等），管道模型就不够用——方法二的回调里可以精确控制每个端点的
行为，标准请求仍由库消化。项目内所有类设备（HID / CDC ACM / UVC）都是
方法二实现，`PipeDevice` 本身也是通过内部接口 handler 走同一套端点回调。

## 用 DCD 后端跑（MCU / 无 URB 传输）

设备模型本身与传输无关，同一套 handler 也可以直接交给 `dcd::DcdBackend`：

```cpp
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/transport/dcd/DcdBackend.h"

// 直接构造 DeviceHandler 即可：DCD 不用 URB 桥，不要走
// UsbDevice::with_device_handler()（那会额外创建一个 VirtualDeviceUrbBridge）
auto device = UsbDevice::make("1-1", 0x1234, 0x5678,
                              {EchoInterfaceHandler::make_interface(0x81, 0x02)});
auto core = std::make_shared<DeviceHandler>(*device);
if (!core->bind_interface<EchoInterfaceHandler>(0) ||
    core->setup_interface_handlers()) {
    return 1;
}

MyDcdOps ops;            // 实现 dcd::DcdOps（init/ep_open/ep_xfer/...）
// core、ops 的生命周期必须覆盖 DcdBackend
usbipdcpp::dcd::DcdBackend backend(*core, ops, dcd_options);
usbipdcpp::error_code ec = backend.start();
if (ec) {
    return 1;
}
// USB 任务：
while (!backend.stop_requested()) {
    if (!backend.has_pending_work()) {
        wait_for_notify();   // DcdOptions::notify_from_isr / notify_task 唤醒
    }
    while (backend.poll()) {
    }
}
backend.stop();          // 析构时也会自动 stop，但显式调用便于在自己的任务里清理
```

- `DcdBackend` 不拥有线程：`start()/poll()/stop()` 在同一个 USB 任务里串行调用；
  中断里只调用 `post_*`。
- `notify_in_ready()` 在 DCD 下只置位并调用 `DcdOptions::notify_task`，回调在
  之后的 USB 任务 `poll()` 里执行，不会在调用线程重入（URB 桥路径会重入，见上文）。
- 设备类通过 `DcdOps::supports_direct_memory()` 声明能否直接访问 `start_direct_*`
  给出的内存；返回 false 时完整回退端点缓冲路径。自定义设备一般不需要实现直连。
- `DcdBackend` 构造持有 `DeviceHandler` / `DcdOps` 的引用，两者必须比后端活得久。

## 验证

1. 服务器启动后，主机端 `usbip -t <端口> list -r <服务器>` 能看到设备
2. `usbip -t <端口> attach -r <服务器> -b <busid>` 连接
3. 连接后按你的设备类型操作（写数据/读数据/看 `dmesg` 的枚举日志）
4. Windows 客户端用 `usbip.exe`（`usbip -t <端口> attach -r <服务器> -b <busid>`）；
   也可以在 WSL 里 attach 后看 `dmesg` 是否枚举出对应驱动

调试提示：Release/RelWithDebInfo 下 `spdlog::set_level(spdlog::level::trace)` 不会
打开被编译期裁掉的 TRACE/DEBUG 日志。要看 `DeviceHandler.cpp` 的 `[CTRL]` 明细，编译时
定义 `USBIPDCPP_STRACE`（如 `-DUSBIPDCPP_STRACE`）；要看其他文件的 TRACE 日志，按
`docs/` 里 spdlog 裁剪说明在该文件顶部重定义 `SPDLOG_ACTIVE_LEVEL`。

## 多接口协同工作（功能/接口组 + IAD）

RNDIS/ECM、UAC、UVC 这类一个功能由多个接口协同完成的设备，用
`VirtualFunction` + `VirtualDeviceBuilder` 装配。接口模板、handler 互连、
IAD、设备级要求、接口编号和 setup 顺序都由功能/构建器统一处理，详见
[multi-interface-functions.md](multi-interface-functions.md)。
