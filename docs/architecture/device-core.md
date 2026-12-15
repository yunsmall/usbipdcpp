# DeviceHandler：端点优先的设备栈

> 状态：已完成。设备栈、传输执行器和测试统一使用本架构。
>
> 本文描述设备侧架构；主机侧 URB 执行器分层见 `docs/architecture/urb-executor.md`。
>
> 代码位置：
> - 实现：`include/usbipdcpp/device/{EndpointTypes,VirtualInterfaceHandler,DeviceHandler}.h`、
>   `src/device/DeviceHandler.cpp`；
> - 契约测试：`tests/device/`；
> - 主机侧分层：`docs/architecture/urb-executor.md`。
>
> 命名空间统一为 `usbipdcpp::device`。

## 1. 设计约束

USB/IP 的主机侧本来就是 URB：传输层构造 `TransferRequest`，设备 handler
收到一个 URB，完成时通过 `TransferResponder` 回一笔 `TransferCompletion`。
这套模型对 USB/IP 是准确的。

UDC/DCD 没有 URB 这个概念，它只有：

- 端点使能/关闭；
- 每个端点挂一个缓冲，没缓冲就 NAK；
- 控制传输的 SETUP/DATA/STATUS 阶段；
- 完成中断、短包、ZLP、STALL、SOF/帧。

把 URB 模型直接套到 DCD，就等于在 MCU 里模拟一个主机控制器：分配
`PendingTransfer`、生成 `id`、按 `id` 路由完成、维护完成队列。这能工作，
但会引入几个和 UDC 语义不一致的假设：

| URB 模型假设 | USB/IP | DCD |
|---|---|---|
| 没数据时可以稍后完成 | 合法 | 必须 NAK，不能“稍后回复” |
| 一笔 URB 对应一个 transfer 对象 | 自然 | 需要额外模拟 |
| handler 可以阻塞等数据 | 每连接一个线程，能接受 | 阻塞会停掉整个 USB 任务 |
| 等时没有截止时间 | 合法 | 必须按帧交付 |
| 缓冲归 handler 所有 | 自然 | 端点缓冲由控制器给 |

因此设备栈以端点语义为中心，URB 只保留在传输层和桥内部。

## 2. 目标与非目标

### 目标

- 设备类只看见端点语义，不看见 URB、seqnum、完成队列、transfer 对象；
- 同一套设备类实现可以跑 USB/IP、DCD、usbredir、raw-gadget、loopback；
- 主机执行器（libusb / ESP32 USB Host / VBox）与虚拟设备中间层平级，
  传输层按目标选择其中一个；
- DCD 不再合成 URB，不再需要 `PendingTransfer`/`next_id_`；
- 明确表达“没数据”和“零长度包”，让传输层决定 NAK、挂起 URB 或完成；
- 明确“设备类回调不得阻塞”，异步数据通过显式的就绪通知推进；
- 运行期零堆分配仍可配置；
- 主机侧（libusb）保持 URB 模型不变。

### 非目标（初始版本）

- 不改 USB/IP 线格式和主机侧语义；
- 不在第一版支持 bulk streams、buffered bulk receive、多配置；
- 不把 MSC 的 sendfile/splice 做成只有 USB/IP 才能用的私有旁路；它作为
  第 6 节的可选端点能力，所有传输层按能力决定直连或回退。

## 3. 分层

架构分三层。第 1 层是传输层；`DcdBackend` 是虚拟设备栈的 DCD 后端，不在
这层，也不产生 URB；raw-gadget 是 Linux gadget 侧的端点传输层，自身没有
URB，内部把 EP_READ/EP_WRITE 包装成 `TransferRequest` 后复用
`VirtualDeviceUrbBridge`。

```mermaid
flowchart TD
    subgraph L1["1. 传输层"]
        UsbIp["USB/IP"]
        Redir["usbredir"]
        Loop["loopback"]
        Raw["raw-gadget（包装成 URB）"]
    end

    subgraph L2["2. 设备接入层"]
        subgraph HostExec["主机执行器（URB 语义）"]
            LibUsb["LibusbUrbExecutor"]
            EspHost["ESP32 USB Host"]
            VBox["VBox / 其他主机侧 `UrbExecutor`"]
        end

        subgraph VirtMid["虚拟设备栈"]
            Bridge["VirtualDeviceUrbBridge<br/>URB → 端点请求"]
            Udc["`DcdBackend`<br/>DCD 后端<br/>端点事件直接调 DeviceHandler"]
            Core["DeviceHandler<br/>设备级唯一实现：端点、描述符、标准请求"]
            Iface["VirtualInterfaceHandler<br/>接口级 HID/CDC/MSC/UAC/UVC"]
        end
    end

    subgraph L3["3. 目标层"]
        RealDev["真实 USB 设备"]
        VirtualDev["虚拟设备类<br/>HID / CDC / MSC / UAC / UVC ..."]
    end

    UsbIp --> HostExec
    UsbIp --> Bridge
    Redir --> HostExec
    Redir --> Bridge
    Loop --> HostExec
    Loop --> Bridge
    Raw --> Bridge
    HostExec --> RealDev
    Udc --> Core
    Bridge --> Core
    Core --> Iface
```

- **第 1 层：传输层**
  USB/IP、usbredir、loopback 说主机 URB 协议；raw-gadget 原生是 gadget 侧
  `EP_READ`/`EP_WRITE`，内部包装成 URB 请求。它们都通过 URB 执行器
  （`VirtualDeviceUrbBridge`）驱动设备侧，可以导出真实设备，也可以导出虚拟设备。

- **第 2 层：设备接入层**
  - **主机执行器**：接收 URB，把它变成对真实设备的操作。`libusb
    HostDevice`/`LibusbUrbExecutor` 属于这一层的 URB 实现；ESP32 USB Host、
    VBox 等主机侧 `UrbExecutor`是同级实现。它们共享 `UrbExecutor` 接口，不知道虚拟
    设备的存在，也不是设备级 `DeviceHandler`。
  - **虚拟设备栈**：
    - `VirtualDeviceUrbBridge` 实现 `UrbExecutor`，接收 URB 并翻译成
      端点操作；raw-gadget 走这条路径；
    - `DcdBackend` 直接产生端点事件，不经过 URB；
    - 两者都只依赖设备级 `DeviceHandler`；
    - `DeviceHandler` 是设备级唯一类，既是传输层/DCD 后端依赖的合同，也是默认
      实现，负责标准请求、配置/alt/halt、描述符、字符串池、IAD 和端点路由，
      再分发给 `VirtualInterfaceHandler`。

- **第 3 层：目标层**
  真实 USB 设备（由主机执行器驱动）或虚拟设备接口（由 `DeviceHandler`
  分发给 `VirtualInterfaceHandler`）。

依赖方向：

- `DeviceHandler` 和 `VirtualInterfaceHandler` 不依赖任何传输，
  不认识 URB、seqnum、socket、USB/IP 头，也不认识 `DcdOps` 控制器驱动或 raw-gadget ioctl API；
- `VirtualDeviceUrbBridge` 实现 `UrbExecutor`，DCD 后端直接调用 `DeviceHandler`；
  两者下游都只依赖 `DeviceHandler`，但所属层不同；
- 主机执行器和虚拟设备栈是第 2 层的两个分支，互不依赖；
- URB、`TransferHandle`、对象池只存在于 URB 传输层、主机执行器和
  `VirtualDeviceUrbBridge` 内部；raw-gadget 自身没有 URB，内部借 `UrbExecutor` 复用；
  DCD 后端没有 URB 概念。

### 3.1 传输合同与设备级抽象

- `UrbExecutor` 是传输侧合同：
  `submit_urb`/`receive_urb`、`cancel_transfer`、会话建立/断开、等时节拍。
  每个被导出的设备有一个实现。
- `DeviceHandler` 是设备级唯一类：描述符/字符串池、控制请求、端点读写/等时、
  连接/复位生命周期。它既是传输层和 DCD 后端依赖的合同，也是默认实现，
  负责标准请求、配置状态机、描述符和接口 handler 组合。
- `LibusbUrbExecutor` 属于主机执行器层，是实现 `UrbExecutor` 的
  URB → 真实硬件的 URB 执行器，不是设备级 `DeviceHandler`。

因此：

- 传输层只认 URB 合同；`DcdBackend` 只认 `DcdOps` 控制器驱动接口；
- 虚拟设备类只认 `VirtualInterfaceHandler` 的端点回调，通过设备级 handler 组织；
- 没有任何一层需要同时理解 USB/IP 和 UDC。

## 4. 设备侧契约

### 4.1 端点回调

设备类按端点实现回调，不实现“URB 回调”。

```cpp
// IN：主机/传输层提供一块可写缓冲，设备类决定这一笔有没有数据
InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer);

// OUT：传输层已经收到数据，设备类同步消费
void on_out(std::uint8_t address, std::span<const std::uint8_t> data);

// 传输层在提交一笔 OUT 前询问能否整笔接收（USB 2.0 §8.5.1 的 NAK 语义）
bool can_receive(std::uint8_t address, std::size_t length) const;

// ISO 的 IN/OUT 按帧调用，没有 NoData
IsoInResult on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                      const IsoFrameInfo &frame);
// 返回该包状态（UrbStatusType，0 = 成功）；等时没有 STALL，包级错误只能这样上报
std::uint32_t on_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                         const IsoFrameInfo &frame);
```

`InResult` 三态：

| 结果 | 含义 | `DcdBackend` | USB/IP 等 URB 传输层 |
|---|---|---|---|
| `NoData` | 暂时没有数据 | 不挂端点，硬件 NAK | 把 URB 挂起，等就绪通知 |
| `ZeroLength` | 明确要发零长度包 | 发 ZLP | `RET_SUBMIT(actual=0)` |
| `Data(n)` | 有 n 字节数据 | 直接发 n 字节 | `RET_SUBMIT(actual=n)` |

raw-gadget 经 `VirtualDeviceUrbBridge` 走 URB 路径：`NoData` 时桥挂起请求、
worker 不发 `EP_WRITE`，主机侧看到 NAK；`Data` 时才写 UDC。

`ZeroLength` 必须单独存在：USB/IP 的 0 长度完成和“暂时没数据”是两件事，
不能都用一个空返回值表示。

`Data(n)` 可以带 `zero_packet` 标志，表示整包长度后需要补 ZLP；由传输层按
自己的总线规则处理。

### 4.2 流控与就绪通知

设备类可以在任意线程产生数据，但回调本身只在传输层的服务上下文里执行。
两类通知由 DeviceHandler 转发给传输层：

```cpp
// 设备类：端点有新的 IN 数据，或 OUT 侧从“不可接收”变成“可接收”
void notify_in_ready(std::uint8_t address);
void notify_out_ready(std::uint8_t address);
```

- **DCD**：`notify_in_ready` 只唤醒 USB 任务；任务在下次 IN token/SOF 时调用
  `on_in`。`NoData` 时端点保持未挂载，硬件自动 NAK。
- **raw-gadget**：桥把 IN URB 挂起，`notify_in_ready` 后重试并完成该 URB，
  worker 才发 `EP_WRITE`；没有数据时没有待发的 `EP_WRITE`，主机侧看到 NAK。
- **USB/IP**：传输层把因 `NoData` 挂起的 URB 保存下来；收到
  `notify_in_ready` 后按顺序重试这些 URB，有数据就回 `RET_SUBMIT`。
- **OUT 背压**：`DcdBackend`在 `can_receive(address, length) == false` 时不挂
  OUT 缓冲，硬件 NAK。raw-gadget 与 USB/IP 等 URB 传输不直接控制硬件缓冲：
  raw-gadget 逐包读取（上一笔设备处理完前不再提交下一笔），桥在
  `can_receive` 为 false 时把整笔 URB 挂起，等 `notify_out_ready` 后重试；
  USB/IP 把 URB 留在传输层队列里。长度参数保证“整笔放得下”才确认：返回 true
  就表示设备类能完整收下这一笔，不会截断或丢弃半笔。已经交给 `on_out` 的
  数据不能反悔，设备类必须同步接收或自己拷贝。

`notify_*_ready` 必须可在任意线程调用；传输层负责把它变成自己的唤醒/队列
操作。

### 4.3 缓冲所有权

- IN 的 `buffer` 由传输层提供，设备类只在回调期间写入，不能保存指针；
- OUT/ISO OUT 的 `data` 由传输层提供，只在回调期间有效，设备类要异步处理
  必须自己拷贝；
- 传输层保证回调返回后可以立即复用/释放该缓冲；
- 设备类不再持有 `TransferHandle`，也不通过 `resize/assign` 管理传输对象。

需要零拷贝（MSC 的 READ/WRITE）时，走第 6 节的 `DirectIoSource` /
`DirectIoSink` 可选能力；设备类仍然不拥有 transfer 对象，只负责提供数据源/
目标并在 `complete` 里推进自己的状态机。

### 4.4 线程与阻塞

- 所有 `on_*` 回调都在数据面调用方的服务上下文里执行（USB/IP 收包线程、`DcdBackend` 的 USB
  任务、raw-gadget 端点 worker/事件线程）；
- 回调必须快速返回，禁止 sleep、等条件变量、做长块 I/O；
- 需要等待的设备逻辑放到设备类自己的 worker，数据准备好后调用
  `notify_in_ready` / `notify_out_ready`；
- DeviceHandler 不创建线程，也不提供调度器；等时节拍由传输层驱动。

这条约束会写进文档和测试：用一个故意慢的测试 handler 验证 DCD 不会因为
某个端点阻塞而停掉其他端点（慢 handler 只允许在 worker 里慢）。

### 4.5 等时传输

等时没有 NAK，必须按帧给出结果：

- `on_iso_in` 必须返回 `0..buffer.size()` 的长度，0 是合法的零长度帧；
- `on_iso_out` 每帧调用一次，返回该包状态；非 0 原样写进主机的逐包描述符，
  失败包的实际长度按 0 上报；
- `IsoFrameInfo` 带帧号、包序号、包偏移/长度、微帧等传输层能提供的信息；
- USB/IP 没有真实 SOF，传输层按 URB 的包描述符逐包调用，必要时用软件节拍；
- DCD 由 SOF/帧中断驱动，每帧调用一次；
- 不再有全局 `IsoPacer` 让设备类判断“硬件节拍还是软件节拍”。

UAC/UVC 的“按采样率/帧率产出”属于设备类内部逻辑，由帧回调驱动，不再通过
`IsoPacing` 特判。

### 4.6 控制传输

标准请求由 `DeviceHandler` 统一处理，设备类只处理类/厂商请求：

```cpp
ControlResult on_control(const SetupPacket &setup,
                         std::span<const std::uint8_t> out_data,
                         std::span<std::uint8_t> in_buffer);
```

结果：

| 结果 | 含义 |
|---|---|
| `Handled` | 成功，无数据阶段（或 OUT 已消费） |
| `DataIn(n)` | IN 数据阶段返回 n 字节 |
| `Deferred` | 暂时没有 IN 数据，保持 EP0 挂起（设备 NAK） |
| `Stall` | STALL 这笔控制传输 |

`Deferred` 只允许用于 IN 方向：数据就绪后设备类调用 `notify_control_ready()`，
传输层用同一份 setup 和 IN 缓冲重新调用 `on_control`。OUT/无数据阶段的请求
数据已经收到，必须当场处理完。`Deferred` 是设备主动 NAK 数据阶段的 IN
令牌，符合 USB 2.0 §9.2.6 对控制传输流控的描述。

`SET_CONFIGURATION` / `SET_INTERFACE` 由 DeviceHandler 更新状态并通知设备类；
`GET/SET_STATUS`、`CLEAR/SET_FEATURE(ENDPOINT_HALT)` 由 DeviceHandler 维护，设备类收到
`on_endpoint_halt` 通知。

`GET_DESCRIPTOR` 已覆盖设备描述符、配置描述符、LangID 和字符串
（`copy_string_descriptor(index, langid, out, &status)`，由 DeviceHandler 直接写入调用方
缓冲）；配置描述符会把
`copy_class_specific_descriptor(out)` / `copy_class_specific_endpoint_descriptor(ep, out)`
拼到标准接口/端点描述符后面，并支持 `interface_association()`。类特定描述符
（CS_INTERFACE / CS_ENDPOINT）通过 `class_specific_descriptor_data()` 由
接口处理器应答，UAC/UVC 用这条路径返回 AS/VC/VS 描述符。拷贝接口由 DeviceHandler
提供缓冲，handler 在锁内写入，不暴露内部缓存指针，也不产生堆分配。

## 5. 传输层契约

### 5.1 USB/IP

USB/IP 传输层只认一个 URB 入口。这个入口可以是：

- `UrbExecutor`：导出真实设备（libusb / ESP32 USB Host / VBox）；
- `VirtualDeviceUrbBridge`：导出虚拟设备，内部翻译成 `DeviceHandler` 的端点操作。

两者对 USB/IP 传输层是同一个形状：接收 `TransferRequest` + `TransferHandle`，
返回 `TransferCompletion`。USB/IP 传输层不知道下游是真实设备还是虚拟设备。

```mermaid
sequenceDiagram
    participant Client
    participant Session as USB/IP Session
    participant Core as DeviceHandler
    participant Cls as VirtualInterfaceHandler

    Client->>Session: CMD_SUBMIT(seqnum, ep, IN, len)
    Session->>Core: read_in(ep, buffer[len])
    alt Data/ZeroLength
        Core->>Cls: on_in(ep, buffer)
        Cls-->>Core: Data(n) / ZeroLength
        Core-->>Session: InResult
        Session->>Client: RET_SUBMIT(seqnum, actual=n)
    else NoData
        Core-->>Session: NoData
        Session->>Session: park URB(seqnum, ep, len)
        Note over Session: 等 notify_in_ready
        Cls->>Core: notify_in_ready(ep)
        Core->>Session: in_ready(ep)
        Session->>Core: 重试 parked URB
    end
```

- 每个端点维护自己的挂起 URB 队列，不阻塞接收线程；
- `CMD_UNLINK` 删除挂起 URB；已经回 `RET_SUBMIT` 的不能撤销；
- OUT：`can_receive` 为 false 时挂起 URB；否则收到 socket 数据后调用
  `on_out`，回调返回即回 `RET_SUBMIT`；
- 等时：按 URB 的包描述符逐包调用 `on_iso_in` / `on_iso_out`，拼
  `RET_SUBMIT` 的包描述符；软件节拍下桥把整笔 URB 交给
  `TransferScheduler`，延迟时长来自 `VirtualInterfaceHandler::iso_service_duration()`
  （音频/视频设备按码率折算），避免主机“完成→重提交”循环失去节流；
- USB/IP 的 `zero_packet` 由传输层根据 `InResult::zero_packet` 和端点规则
  决定，设备类不接触线格式。

传输层内部仍然可以有 `URB` 结构、seqnum 映射、对象池、完成队列；这些都不
进入 `DeviceHandler`。

### 5.2 `DcdBackend`（DCD 后端）

DCD 不实现 URB 入口，它把控制器的端点事件直接交给 `DeviceHandler`：

- 端点使能时按当前配置打开硬件端点；
- IN：主机 IN token/SOF 时，如果端点没有已挂缓冲，调用 `on_in` 填一块
  `max_packet_size`（或传输层配置的批量大小）的缓冲；
  `NoData` 则不挂，硬件 NAK；`Data/ZeroLength` 挂上；
- OUT：`can_receive` 为 true 时挂接收缓冲；完成后调用 `on_out`，再按需重挂。
  默认每端点只挂一个 `max_packet_size` 的请求；`DcdOptions::max_out_request_length`
  非 0 时按集成方给的上限预挂（该缓冲在每个 OUT 端点常驻，小内存 MCU
  不能沿用 64KB 级默认值）；
- 控制：传输层维护 SETUP/DATA/STATUS 状态机，凑齐 setup + OUT 数据后调用
  `DeviceHandler::control(...)`，按结果推进；
- 等时：SOF/帧中断驱动 `on_iso_in` / `on_iso_out`；没有 NAK；
- halt：停止该端点的挂载，通知设备类；CLEAR_FEATURE 后重新挂；
- 总线复位/断开：DeviceHandler::bus_reset()，端点全部关闭，设备类收到配置复位通知。

`DcdBackend`不需要 `PendingTransfer`、`next_id_`、`async_completions_`：它只
处理端点事件。

### 5.3 raw-gadget（gadget 侧端点传输层）

raw-gadget 是 Linux gadget 侧的端点传输接口，本身没有 URB。本实现把
`EP_READ`/`EP_WRITE` 和事件包装成内部 `TransferRequest`，复用
`VirtualDeviceUrbBridge` 的设备侧逻辑：

- 事件线程处理 EP0 控制请求与总线事件；每个已配置的数据端点一个 worker；
- IN worker 合成 URB 提交给桥；设备类返回 `NoData` 时桥挂起 URB，没有
  待发的 `EP_WRITE`，主机侧看到 NAK；
- OUT worker 逐包读取 UDC 数据。设备类通过 `next_out_transfer_length()`
  给出当前协议阶段的剩余字节时，桥把提示放进完成，worker 一次挂多包
  （不超过 `GadgetOptions::max_out_request_length`，默认 64KB）；没有提示
  时仍按一个 MPS 处理，避免主机整包传输等不到短包；
- IN 请求长度由 `GadgetOptions::in_request_length` 控制（默认 16KB）；
  过大的请求会被 dummy_hcd 等 UDC 拒绝，调参时应保持包长整数倍；
- raw-gadget 无法表达 ISO 包描述符，遇到等时端点直接报错。

### 5.4 设备装配

装配流程：`UsbDevice::with_device_handler<T>()` 创建
设备级处理器并把 `VirtualDeviceUrbBridge` 注册为 `UsbDevice::handler`，
随后用 `bind_interface` 绑定接口处理器、`setup_interface_handlers` 完成
初始化。USB/IP、usbredir、loopback、raw-gadget 拿到的是普通 `UsbDevice`，
不需要知道 `DeviceHandler` 的存在：

```cpp
auto device = UsbDevice::make(busid, vid, pid, {KeyboardHandler::make_interface(0x81)});
auto device_handler = device->with_device_handler<DeviceHandler>();
auto keyboard = device_handler->bind_interface<KeyboardHandler>(0);
device_handler->setup_interface_handlers();
server.add_device(device);
```

多功能设备用 `VirtualDeviceBuilder` + `VirtualFunction`（`make_cdc_acm_function`、
`make_ecm_function`、`make_rndis_function`、`make_uac_*_function`、
`make_uvc_camera_function`），builder 负责接口编号、设备类仲裁、IAD 登记和
功能要求的设备级能力校验，`build()` 直接返回可交给服务器的 `UsbDevice`。

需要专用数据路径的端点（MSC 零拷贝）由接口 handler 重写
`get_transfer_operator()` 返回自己的操作器；`setup_interface_handlers()` 会把
它绑定到该接口所有 alt setting 的端点，接口没有提供时 DeviceHandler 在需要时分配一个
`GenericTransferOperator`。DeviceHandler 的端点绑定表同时保存 handler 和操作器，
桥通过 `endpoint_transfer_operator()` 直接查该表；只有 URB 桥会设置
`DeviceHooks::needs_transfer_operators`，DCD 路径不分配操作器。EP0 始终走通用缓冲
操作器。调用方不需要也不允许手动注册端点操作器。适用场景、需要实现的方法和生命周期
管理见 `docs/custom-device.md` 的“自定义端点的传输操作器（可选）”。

设备级 OS 特定描述符通过 `OsDescriptorProvider` 扩展：provider 声明自己占用的
特殊字符串索引和要接管的 vendor 控制请求，`DeviceHandler::add_os_descriptor_provider`
注册后由 DeviceHandler 统一回调。`set_ms_os_descriptor` 只是安装内置的 MS OS provider。
两个 provider 声明同一特殊字符串索引时注册返回 `OS_DESCRIPTOR_CONFLICT`；
厂商请求无法在登记时枚举，按登记顺序由第一个 `claims_control` 命中的
provider 处理。

### 5.5 其他传输层

| 传输 | IN 的 `NoData` | OUT 背压 | ISO |
|---|---|---|---|
| USB/IP | 挂起 URB，等 `in_ready` | 挂起 URB | 按包描述符逐包 |
| DCD | 不挂缓冲，硬件 NAK | 不挂缓冲，硬件 NAK | SOF 每帧 |
| usbredir | 不推包，等 `in_ready` | 队列/丢包按流规则 | 按流逐包 |
| raw-gadget | 不挂端点缓冲 | 逐包串行读取，桥挂起整笔 URB | 暂不支持 |
| loopback | 挂起调用方的 URB | 挂起调用方的 URB | 按调用方包 |

## 6. 零拷贝与直接 I/O

直接 I/O 是端点契约的一等能力，不是以后再加的旁路。MSC 的 READ/WRITE 如果
必须经过“socket → vector → 文件”或“文件 → vector → socket”，U 盘吞吐会很
难看。 允许设备类把一条端点的数据面直接交给传输层，由传输层决定用
sendfile/splice、DMA，还是普通拷贝。

### 6.1 端点能力

设备类可以选择实现下面两个可选回调；不实现时传输层使用普通
`on_in`/`on_out`：

```cpp
// IN：设备类给出一段可直接发送的源
bool start_direct_in(std::uint8_t address, std::size_t max_length,
                     DirectIoSource &source);

// OUT：设备类给出一段可直接接收的目标
bool start_direct_out(std::uint8_t address, std::size_t length,
                      DirectIoSink &sink);
```

`DirectIoSource` 表示设备 → 主机的数据已经在某个地方：

- `memory`：连续内存（mmap 文件、固定缓冲），传输层可以直接读；
- `offset`：源在所属文件/存储中的起始偏移，USB/IP 操作器可用
  sendfile/splice/TransmitFile 按偏移直接发送；
- `length`：本次最多可发送的字节数；
- `complete(context, actual, status)`：传输层不再引用 `memory` 时调用一次
  （DCD 在硬件传输完成后，URB 桥在发送完成或 transfer 释放后），设备类据此
  推进文件偏移、更新 MSC 状态机、构造 CSW；
- 回调返回后，设备类不能假设 source 还有效；传输层也不能在 `complete` 之后
  再读写它。

`DirectIoSink` 对称：

- `memory`：连续可写内存；
- `offset`：目标在所属文件/存储中的起始偏移（`recv_direct` 用）；
- `capacity`：本次最多可接收的字节数；
- `complete(context, actual, status)`：传输结束/释放时调用一次。

### 6.2 传输层能力与回退

传输层声明自己的能力，设备类不假设一定支持：

| 传输层 | IN 直接源 | OUT 直接目标 | 回退 |
|---|---|---|---|
| USB/IP（socket） | sendfile/splice/TransmitFile | splice/recv 直写文件/映射 | 普通 `on_in`/`on_out` |
| DCD（端点缓冲） | 连续内存 → 端点缓冲/DMA | 端点缓冲 → 连续内存/`StorageBackend` | 普通 span |
| raw-gadget | ioctl 数据区，通常只接受连续内存 | 同左 | 普通 span |
| usbredir | socket 直写，或连续内存 | socket/队列直读 | 普通 span |
| loopback | 连续内存 | 连续内存 | 普通 span |

实际接线是：

- 桥在 IN 路径先问 `DeviceHandler::start_direct_in()`，拿到 `DirectIoSource`
  后调用 leaf 操作器的 `bind_direct_in()` 把 mmap 内存和绝对文件偏移挂到
  transfer 上，再通过 `set_direct_in_complete()` 把 `complete` 交给操作器
  延迟触发（transfer 释放/发送完成时回调），不提前推进设备类状态；USB/IP
  发送线程随后通过操作器的 `send_direct()` 做 sendfile/splice。
- 桥在 OUT 路径先看 leaf 操作器的 `receive_direct()` 是否已经直接收下数据
  （操作器在 `direct_out_received()` 里标记）；已直接落位时不再调用
  `on_out()`，只回完成。
- 桥不认识 socket fd，也不认识 USB/IP；零拷贝能力集中在
  DeviceHandler 的端点绑定表和具体操作器（`MscTransferOperator`）里。

规则：

1. 传输层只在端点声明支持直接 I/O 且自己的平台能力匹配时调用
   `start_direct_*`；
2. `start_direct_*` 返回 false 表示“这次不能直连”，传输层必须回退到
   `on_in`/`on_out`，不能报错；
3. 内存为空、内存不连续、长度超过能力时，同样回退；
4. 直接 I/O 的 `complete` 必须恰好调用一次；取消也要调用；
5. 主机给出的长度始终是不可信输入，设备类必须按存储后端边界校验，
   传输层不得凭长度直接越界读写。

### 6.3 MSC 的直连路径

READ(10)：

```text
host READ(10) → MSC 状态机确定 LBA/长度
             → start_direct_in(ep, length, source)
             → source = {mmap 内存 或 文件 fd + offset, length}
USB/IP 传输层: sendfile/splice 直接进 socket，完成后 complete(actual)
raw-gadget: 经 `VirtualDeviceUrbBridge` 的 URB 路径，外部内存作为 `EP_WRITE` 的 payload
`DcdBackend`: 从 mmap 连续内存拷进端点缓冲（或 DMA），完成后 complete(actual)
MSC          : 根据 actual 构造 CSW，状态机进入 Status
```

WRITE(10)：

```text
host WRITE(10) → MSC 状态机确定 LBA/长度
              → start_direct_out(ep, length, sink)
              → sink = {mmap 内存 或 文件 fd + offset, capacity}
USB/IP 传输层: splice/recv 从 socket 直写文件或映射，完成后 complete(actual)
raw-gadget: 经 `VirtualDeviceUrbBridge` 的 URB 路径，写入 ioctl 端点缓冲
`DcdBackend`: 端点缓冲收完，写进 mmap/`StorageBackend`，完成后 complete(actual)
MSC          : 根据 actual 更新 residue，构造 CSW
```

CSW、CBW 这类小传输走普通 `on_in`/`on_out`，不值得为它们增加直连分支。

## 7. 零堆与 MCU

以下约束只在启用 `USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON` 时成立；普通构建使用
无上限、按需增长的动态容器（见 `docs/zero-heap.md`）。

- `DeviceHandler` 使用定长端点表（最多 32 个数据端点）和固定配置状态；
- 设备类不创建 transfer 对象，不按 URB 分配；
- 设备类与 `DcdBackend`的数据面使用 `DeviceQueues.h` 的固定容量容器；队列满时
  按传输规则拒绝/丢包，不扩容；
- 所有设备模型回调路径不分配堆内存；设备构造和装配期预热仍允许；
- `notify_*_ready` 必须是 ISR 可调用的轻量操作，由传输层决定是否进入临界区；
- 承诺只覆盖 DCD 驱动的 `DeviceHandler` 和设备类。USB/IP、usbredir、
  raw-gadget、loopback 的传输层与 URB 桥不在内：raw-gadget 的 pending 表、
  ioctl 缓冲和桥的 OUT 挂起队列仍使用堆。

## 8. 兼容性与从 1.x 迁移设备代码

2.x 不保证 1.x 的设备侧 API 源码兼容；主机侧 `host/libusb`、USB/IP 线协议和
usbredir 协议不变。

设备代码按公开 API 对照迁移：

| 1.x | 2.x |
|---|---|
| `VirtualDeviceHandler` | `DeviceHandler`：端点回调 `on_in`/`on_out`，IN 返回 `InResult` |
| `UsbDevice::with_handler<VirtualDeviceHandler>` | `with_device_handler<DeviceHandler>`；`with_handler` 现在只用于装传输处理器（如 `LibusbUrbExecutor`） |
| `VirtualInterfaceHandler` | 同名类，但接口模板和端点回调签名已变；数据队列改用 `DeviceQueues` |
| `UsbInterface::with_handler<T>()` | `DeviceHandler::bind_interface<T>(接口号或下标)`；接口 handler 由设备级 handler 统一持有 |
| 接口构造时传 `unique_ptr<TransferOperator>` | 重写 `get_transfer_operator()` 返回裸指针（可 `return this`）；`setup_interface_handlers()` 自动绑定，禁止手动注册 |
| `InChannel` 挂起 `TransferHandle` | 设备类只维护数据队列，用 `notify_in_ready`/`notify_out_ready` 推进 |
| `InEndpointChannel` / `OutEndpointChannel` / `TransferSource` / `StorageIoTransfer` | `DeviceQueues.h` 的 `ByteQueue`、`MessageQueue`、`ByteAccumulator`；零拷贝改用 `start_direct_in`/`start_direct_out` 返回 `DirectIoSource`/`DirectIoSink` |
| `TransferHandle` / `TransferOperator` / `TransferResponder` | `TransferHandle` 和 `TransferResponder` 设备类不再接触；`TransferOperator` 只由接口 handler 通过 `get_transfer_operator()` 提供，数据传输仍走端点回调 |
| `TransferResponder::enqueue_ret_submit` / `enqueue_ret_unlink` / `wakeup_sender` | `TransferResponder::submit(TransferCompletion)`，一次提交即包含入队与唤醒 |
| `send_input_report(asio::const_buffer)` | 派生 HID handler 改状态后调用 `mark_dirty()`；报告生成改用 `fill_report(span)`、`on_output_report(span)`、`on_get_report(span)` |
| `request_get_descriptor` 等 `request_*` 覆写，用 `p_status` 回填并返回 `data_type` | `copy_descriptor`/`copy_*_descriptor` 直接把描述符写进 span 并返回完整长度；其他类请求在 `on_control` 返回 `ControlResult` |
| 控制请求当场给结果 | `on_control` 可返回 `ControlResult::deferred()`（仅 IN），数据就绪后调用 `notify_control_ready()`，传输层用同一 setup 重问 |
| `UsbDevice::to_bytes_with_interfaces()` / `UsbInterface::to_bytes()`（返回 vector） | 描述符走 `DeviceHandler::copy_descriptor`/`copy_configuration_descriptor`（span）；USB/IP 线格式由 `transport/usbip/DeviceWire.h` 处理 |
| 1.x `TransferScheduler`（自带 asio 线程和定时器） | `device::TransferScheduler`（纯排队/到期逻辑）+ `IsoSchedulerDriver`（默认 `ThreadIsoSchedulerDriver`，RTOS 注入自己的驱动） |
| `VirtualDeviceHandler::get_transfer_scheduler()` + `TransferScheduler::submit`/`on_urb_done` | 设备类实现 `on_iso_in`/`on_iso_out` 和 `iso_service_duration`，节拍由传输层驱动 |
| `LibusbDeviceHandler` | `LibusbUrbExecutor`（主机侧 `UrbExecutor` 实现） |
| `IsoPacer` / `IsoPacing` | 传输层驱动 `on_iso_*`，设备类不管理节拍 |
| `TransferRequest` / `TransferCompletion` | 传输侧类型，设备类不再接收/返回 |
| `AbstInterfaceHandler` / `InterfaceHandler.h` | 已删除；接口 handler 统一继承 `VirtualInterfaceHandler` |
| `SimpleDeviceHandler` / `MSOSSimpleDeviceHandler` / `RndisMsOsDeviceHandler` | 已删除；直接使用 `DeviceHandler`，MS OS 描述符用 `set_ms_os_descriptor` 配置（RNDIS 功能装配时自动带预设） |
| `VirtualInterfaceHandler::on_standard_request` | 已删除；改用类型化钩子 `request_get_status` / `request_set_feature` / `request_clear_feature` / `request_get_interface` / `request_set_interface` / `request_endpoint_*` 与 `copy_descriptor`，返回 `nullopt` 走默认处理 |
| `UrbExecutor::start/stop/submit_urb(..., ec)`、`receive_urb(..., ec)` | 改为直接返回 `std::error_code`；`start/stop` 是非虚 NVI，派生类实现 `do_start/do_stop`；`receive_urb` 按值接收并消费 `TransferHandle` |
| `DcdBackend::start(ec)` / `raw_gadget::Gadget::start(ec)` / `loopback::Connection::start(ec)` | 改为直接返回 `std::error_code` |
| `Server::get_available_devices()` / `get_using_devices()` / `get_devices_mutex()` | 已删除；用持锁回调 `with_devices(fn)`（读锁）/ `with_devices_mut(fn)`（写锁）访问设备列表 |
| `UsbInterface::current_endpoints()` 返回可变容器 | 返回 `std::span<const UsbEndpoint>`；`UsbInterface::operator==` 比较描述符配置字段（忽略当前 alt） |
| CMake 组件/目标 `virtual_device`、选项 `USBIPDCPP_BUILD_VIRTUAL_DEVICE` | 改名为 `device` / `USBIPDCPP_BUILD_DEVICE`；本版本保留旧名映射，升级后建议改用新名 |

迁移步骤：

1. 设备级 handler 改为继承 `DeviceHandler`，标准请求和配置状态由基类处理；
2. 接口 handler 改为端点回调：IN 返回 `InResult::no_data()` /
   `zero_length()` / `data(n)`，OUT 在 `on_out` 同步消费，接收不过来时让
   `can_receive(address, length)` 返回 false；
3. 需要主动通知时调用 `notify_in_ready` / `notify_out_ready`，不要在回调里阻塞；
4. 复杂设备用 `VirtualFunction` + `VirtualDeviceBuilder` 装配，不再手工登记
   IAD 和接口编号；
5. 需要直连的端点实现 `start_direct_in`/`start_direct_out`，返回
   `DirectIoSource`/`DirectIoSink`，不要依赖 `TransferHandle`；
6. 接口需要专用数据面时重写 `get_transfer_operator()` 返回自己持有的操作器，
   不要再用 1.x 的构造参数传递或手动注册。
