# 传输无关的设备栈架构

本文描述当前代码的实际结构：设备栈如何与 USB/IP 解耦、一次 URB 怎么走完、
取消和零拷贝分别由谁负责。模块与当前路径一并标注。

## 1. 分层

```mermaid
flowchart TD
    subgraph core["core：传输无关"]
        Dev["Device / Interface / Endpoint / 描述符"]
        Req["TransferRequest"]
        Comp["TransferCompletion"]
        TH["TransferHandle / TransferOperator"]
        Resp["TransferResponder"]
    end

    subgraph device["device：虚拟设备栈"]
        Bridge["VirtualDeviceUrbBridge"]
        Dcd["`DcdBackend`（DCD 后端，MCU）"]
        Core["DeviceHandler"]
        VIH["VirtualInterfaceHandler"]
        Sch["TransferScheduler"]
    end

    subgraph transport["transport：传输层"]
        UsbIp["USB/IP（已实现）<br/>Server / Session / protocol"]
        Redir["usbredir（已实现）"]
        Loop["loopback（已实现）"]
        Raw["raw-gadget（已实现，Linux）"]
    end

    subgraph host["host：主机侧执行器"]
        LibUsb["LibusbUrbExecutor"]
    end

    UsbIp --> Req
    Redir --> Req
    Loop --> Req
    Raw --> Req
    UsbIp -.-> TH
    Redir -.-> TH
    Loop -.-> TH
    Raw -.-> TH
    Dcd -.-> Core
    Req --> Bridge
    Bridge --> Core
    Core --> VIH
    Bridge --> Sch
    LibUsb --> Comp
    Bridge --> Comp
    Comp --> Resp
    Resp --> UsbIp
    Resp --> Redir
    Resp --> Loop
    Resp --> Raw

    TH -.-> Comp
    Dev -.-> Core
```

依赖方向严格单向：

- `core` 只依赖标准库和通用工具，不认识 USB/IP，也不认识 libusb；
- `device` 只依赖 `core`；
- `transport` 依赖 `core`，可以选择性地驱动 `device` 或 `host`；
- `host/libusb` 只依赖 `core`，它把 URB 交给真实设备，不知道线格式。

当前文件路径与模块的对应：

| 模块 | 当前路径 |
|---|---|
| core 描述符/设备模型 | `include/usbipdcpp/core/{Device,Interface,Endpoint,SetupPacket}.h` |
| core 传输契约 | `include/usbipdcpp/core/transfer/` |
| core 抽象 handler | `include/usbipdcpp/core/handler/` |
| device | `include/usbipdcpp/device/`（命名空间 `usbipdcpp::device`） |
| transport 通用工具 | `include/usbipdcpp/transport/network.h` |
| transport/usbip | `include/usbipdcpp/transport/usbip/`（命名空间 `usbipdcpp::usbip`） |
| transport/loopback | `include/usbipdcpp/transport/loopback/`（命名空间 `usbipdcpp::loopback`） |
| transport/raw_gadget | `include/usbipdcpp/transport/raw_gadget/`（命名空间 `usbipdcpp::raw_gadget`，仅 Linux） |
| transport/dcd | `include/usbipdcpp/transport/dcd/`（命名空间 `usbipdcpp::dcd`，MCU DCD 后端） |
| transport/usbredir | `include/usbipdcpp/transport/usbredir/`（命名空间 `usbipdcpp::usbredir`） |
| host/libusb | `include/usbipdcpp/host/libusb/` |

## 2. 一次 URB 的路径

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session
    participant Bridge as UrbExecutor
    participant Op
    participant Core as DeviceHandler
    participant Iface as VirtualInterfaceHandler
    participant Resp
    participant Sock

    Client->>Session: CMD_SUBMIT(seqnum, ep, direction, length, setup)
    Session->>Session: 解析固定头，构造 TransferRequest
    Session->>Bridge: operator_for_endpoint(real_ep)
    Bridge-->>Session: 所属端点的 TransferOperator
    Session->>Op: alloc_transfer_handle(request, storage?)
    Note right of Op: 缓冲区由执行器决定<br/>Generic / libusb_transfer / 端点缓冲
    Session->>Op: OUT 读 socket 到 transfer_buffer / receive_direct
    Session->>Bridge: receive_urb(request, std::move(transfer), ep)
    Bridge-->>Session: error_code（transfer 已被消费）
    alt 数据可立即完成
        Bridge->>Core: control / on_in / on_out / on_iso_*
        Core->>Iface: 接口回调
        Iface-->>Core: InResult / ControlResult
        Core-->>Bridge: 端点结果
        Bridge->>Resp: submit(TransferCompletion)
        Resp->>Resp: 转成 RET_SUBMIT（被取消则 RET_UNLINK）
        Resp->>Sock: 入队，sender 线程写出
        Sock->>Op: send_direct 或从 transfer_buffer 写包数据
        Op->>Sock: writev(包数据 + iso 描述符)
    else 需要等待
        Bridge-->>Session: 挂起（NoData / 背压），等 notify_in_ready / notify_out_ready
        Note right of Bridge: 通知到达后重试；完成同样走 submit -> RET_SUBMIT
    end
```

要点：

- **请求只有一份表示**：`TransferRequest` 只包含 id、端点、方向、标志、长度、
  setup 和等时包数；`devid`、`busid` 等只属于 USB/IP 的字段留在传输层里。
- **传输层自己创建 URB（USB/IP、usbredir、loopback）**：传输层先通过
  `operator_for_endpoint(ep)` 找到执行器（桥或主机执行器）的端点
  `TransferOperator`，自己决定 payload 怎么进去（socket 直接读、memcpy、DMA/端点缓冲），
  准备好后再把 `TransferHandle` 交给 `receive_urb`；`transfer` 所有权随之转移，
  无论返回成功还是错误，执行器都已消费/释放它。设备模型不再反向读传输层。
  raw-gadget 原生没有 URB：它把每笔 `EP_READ`/`EP_WRITE` 包装成内部
  `TransferRequest`，按同样的操作器/分配契约走桥的 `submit_urb`。
- **数据所有权在 `TransferOperator`**：`TransferCompletion` 除了
  `TransferHandle` 还带状态、实际长度和可选的下一笔 OUT 长度提示；传输层通过
  `transfer_buffer`/`payload_offset` 或 `send_direct` 把数据按自己的布局写到
  线上，不额外复制。
- **零拷贝可选**：`alloc_transfer_handle` 接受可选的 `storage`，operator 接受时
  传输句柄直接指向这块内存；MSC 这类需要文件直读直写的路径走 operator 的
  `receive_direct`/`send_direct`。

## 3. 取消（UNLINK）

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session as Session（传输层）
    participant Handler / 执行器
    participant Resp

    Client->>Session: CMD_UNLINK(unlink_seqnum, cmd_seqnum)
    Session->>Handler: cancel_transfer(unlink_seqnum, cmd_seqnum)
    alt 同步取消（虚拟设备的通道/调度器队列）
        Handler-->>Session: Cancelled
        Session->>Resp: 取消应答 RET_UNLINK(cmd_seqnum, -ECONNRESET)
    else 已完成或不存在
        Handler-->>Session: NotFound
        Session->>Resp: 取消应答 RET_UNLINK(cmd_seqnum, 0)
    else 异步取消（libusb）
        Handler-->>Session: CancelPending
        Note right of Handler: 把 cmd_seqnum 作为令牌写进<br/>该笔在途记录
        Handler-->>Resp: submit(completion{cancel_token})
        Resp->>Resp: 有令牌 → RET_UNLINK(token, status)
        Note right of Resp: 不再回该 URB 的 RET_SUBMIT
    end
```

- core 只有 `CancelResult { NotFound, Cancelled, CancelPending }` 和完成消息里的
  `cancel_token`，没有任何 `RET_UNLINK` 概念；
- USB/IP 的“第 2 条必须在第 1 条之后”“已完成回 0”“取消回 -ECONNRESET”等
  语义全部在 `Session` 传输层里；
- 不建 `id → cmd_seqnum` 映射：令牌直接挂在执行器的在途记录上（libusb 的
  `callback_args`），正常完成时令牌为 0，零额外查找。

## 4. 零拷贝能力

```mermaid
flowchart TD
    A["存储后端要发送/接收 IN/OUT 数据"] --> B{"operator 实现 receive_direct/send_direct ?"}
    B -- 否（Generic / libusb / 端点缓冲） --> C["普通 transfer_buffer 读写"]
    B -- 是（USB/IP 的 MSC 后端） --> D["sendfile / TransmitFile / splice"]
    D -- 成功 --> E["完成，不经过用户态缓冲"]
    D -- 平台不支持（返回 false） --> C
    D -- 中途失败（ec 非空） --> F["保留错误，不再重发（避免重复字节）"]
```

直读直写的入口是传输层交给 operator 的 POD：

```cpp
struct DirectTransferIo {
    std::intptr_t handle = -1;
    void *context = nullptr;
    void (*mark_consumed)(void *, std::size_t) noexcept = nullptr;
};
```

`MscTransferOperator`（MSC 端点的专用操作器）覆写 `receive_direct`/`send_direct`
使用它（socket fd 与文件之间的 splice/sendfile），设备类侧通过
`start_direct_in`/`start_direct_out` 返回 `DirectIoSource`/`DirectIoSink` 接入。
不使用 RTTI，也不给字节流基类加 fd 语义；不支持直连的传输层连这两个方法都不用实现。
传输层在分配 transfer 句柄之后按**句柄**询问 `supports_direct_memory(handle)`；
同一操作器可能按场景分配不同种类的句柄，只有部分句柄能直接使用设备类内存。
另一条零拷贝路径是 `alloc_transfer_handle` 接受调用方的 `storage`（raw-gadget
ioctl 缓冲等），operator 接受时 transfer 直接使用该内存，省掉一次拷贝。

`DcdBackend`复用同一个直连契约：`DcdOps::supports_direct_memory()` 为 true 时，
非等时 IN/OUT 先尝试 `start_direct_*`，成功则把设备类内存直接交给 `ep_xfer`；
内存为空或 OUT 接收容量不足时调用 `complete(..., DIRECT_IO_NOT_CONSUMED)`，
设备类状态不变并回退到端点缓冲。`start_direct_*` 成功本身不推进状态，
只有 `complete()` 推进；端点禁用、总线复位、停止前必须先 complete，保证
每笔直连恰好完成一次。等时端点不参与直连。

## 5. 线程模型

| 线程 | 职责 | 安全边界 |
|---|---|---|
| Session receiver（主线程） | 解析命令、调用 `receive_urb`、处理取消 | 同一连接串行；设备侧状态由各 handler 自己的锁保护 |
| Session sender | 从响应队列取 RET_SUBMIT/RET_UNLINK 写 socket | 每个连接一个；队列加锁；写入失败打断 receiver |
| 设备业务线程（HID/UAC 等） | 业务侧产生数据、调用 `notify_in_ready` / `notify_out_ready` | 通知可从任意线程调用；桥在服务线程重试挂起的 URB |
| raw-gadget 事件线程 / 端点 worker | EP0 控制与总线事件；每个数据端点独立收发 | 回调在该线程执行；桥在 `NoData` 时挂起 URB，worker 不提交 `EP_WRITE` |
| DCD USB 任务（MCU） | 端点事件、IN/OUT 缓冲挂载、SOF | 回调在 USB 任务上下文；`notify_*` 只唤醒/置位，不直接进硬件 |
| TransferScheduler | 模拟帧节奏，服务挂起的 URB | 纯排队/到期判断（无 asio、无线程），由 `IsoSchedulerDriver` 到点调用 `poll()`；PC 默认线程驱动，RTOS 可注入定时器驱动；回调要求快速返回 |
| libusb 事件线程 | libusb 完成回调 | 在途表用 `shared_mutex`；完成入队后唤醒 sender |

`TransferResponder::submit` 是任意线程安全的（实现负责入队/唤醒）；接口在
`on_disconnection` 返回后不得再调用 `notify_in_ready` / `notify_out_ready`，
桥的 `stop` 会清空挂起 URB 并拒绝新请求。

每个 USB/IP 连接使用两个线程：session 主线程负责协议解析和 receiver 调用，detach 后
自持有，会话对象析构时通知 Server；sender 线程在每个连接内创建，会话收尾时 join。
`Server::stop()` 等待所有活跃会话完成收尾和析构（`active_sessions` 归零）；session
主线程是 detached 的，不做 `join`。

## 6. 新增一种传输需要做什么

1. 实现 `TransferResponder`：把 `TransferCompletion` 翻译成自己的线上应答，
   把完成消息里的 `cancel_token` 翻译成自己的取消应答（USB/IP 是 RET_UNLINK）；
2. 连接建立时调用 `handler->start(responder, pacing)`，断开时调用
   `handler->stop()`，都返回 `std::error_code`；`start`/`stop` 必须能成对反复调用；
3. 收到请求时构造 `TransferRequest`，用 `handler->operator_for_endpoint(ep)` 找到
   端点对应的 operator，`alloc_transfer_handle(request, storage?)` 分配传输，
   自己把 payload 填进去（socket 读、memcpy 或直接绑定外部缓冲），再调用
   `handler->receive_urb(request, std::move(transfer), ep)`（返回 `std::error_code`，
   transfer 的所有权已被消费）；
4. 收到取消时调用 `handler->cancel_transfer(id, token)`，按返回值/令牌回
   自己的取消应答。

不需要改设备栈、类处理器或任何 USB/IP 代码。主机侧执行器（如 libusb）同理：
只实现 `receive_urb` / `cancel_transfer`，用 `TransferCompletion` 回报结果。

## 7. 传输实现状态

| 传输 | 用途 | 状态 |
|---|---|---|
| USB/IP | 现有网络导出，兼容 Linux vhci / usbip-win2 | 已实现 |
| loopback | 进程内驱动设备，单测/嵌入式，不再起 Server | 已实现 |
| usbredir | QEMU usb-redir、spice 等虚拟化场景 | 已实现（设备侧；依赖系统 `usbredirparser`） |
| raw-gadget | Linux 用户态 UDC，把虚拟设备直接枚举到本机总线 | 已实现（Linux） |
| DCD | MCU 设备控制器（实现 `dcd::DcdOps` 即可），端点事件直接驱动 `DeviceHandler`，不经过 URB | 已实现 |

DCD 是刻意保留的第二条路径：不实现 `UrbExecutor`，硬件事件直接调用
`DeviceHandler` 的端点接口，只有 MCU 构建使用它。

raw-gadget 的调用方必须先 `query_endpoints()` 查 UDC 端点，用返回的地址
创建设备（固定编号的 UDC 如 dummy_hcd 只接受自己的编号），再交给
`raw_gadget::Gadget`；传输层不做地址重映射。IN 请求长度由
`GadgetOptions::in_request_length` 控制（默认 16KB，过大会被 dummy_hcd 拒绝）；
OUT 在设备类给出 `next_out_transfer_length()` 提示时一次挂到
`max_out_request_length`（默认 64KB），否则一次只挂一个 MPS。等时端点暂不支持
（内核 raw-gadget 无法表达等时包描述符）。

usbredir 组件只依赖系统的 `usbredirparser`（不需要 usbredirhost），找不到
时默认不构建（`USBIPDCPP_BUILD_USBREDIR`）。当前实现是设备侧：握手后通告
设备/接口/端点信息，处理控制/批量/中断请求、配置与 alt setting、中断 IN
流；等时传输按协议实现为 `start_iso_stream` / `stop_iso_stream` 流模型
（IN 方向按 URB 持续推包并逐包上报状态，OUT 方向按 `pkts_per_urb` 攒 URB，
写队列积压时丢弃过期的等时包）。bulk streams、buffered bulk receiving 和
主机侧过滤暂不支持。

它们与 USB/IP 是同一层的兄弟实现，设备栈无需感知。USB/IP 也可以通过
`USBIPDCPP_BUILD_USBIP=OFF` 关闭；asio 只在 USB/IP 或 usbredir 启用时才会被
查找（虚拟设备组件的帧调度器已不依赖 asio）。
