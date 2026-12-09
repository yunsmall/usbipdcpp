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
        Src["TransferSource"]
        Sink["TransferDataSink"]
        Resp["TransferResponder"]
    end

    subgraph device["device：虚拟设备栈"]
        VDH["VirtualDeviceHandler"]
        VIH["VirtualInterfaceHandler"]
        Ch["In/OutTransferChannel"]
        Sch["TransferScheduler"]
    end

    subgraph transport["transport：传输适配器"]
        UsbIp["USB/IP（已实现）<br/>Server / Session / protocol"]
        Redir["usbredir（已实现）"]
        Loop["loopback（已实现）"]
        Raw["raw-gadget（已实现，Linux）"]
    end

    subgraph host["host：主机侧执行器"]
        LibUsb["libusb DeviceHandler"]
    end

    UsbIp --> Req
    Redir --> Req
    Loop --> Req
    Raw --> Req
    Req --> VDH
    VDH --> VIH
    VIH --> Ch
    VIH --> Sch
    LibUsb --> Comp
    Ch --> Comp
    Sch --> Comp
    VDH --> Comp
    Comp --> Resp
    Resp --> UsbIp
    Resp --> Redir
    Resp --> Loop
    Resp --> Raw

    Src -.-> VDH
    Sink -.-> Comp
    TH -.-> Comp
    Dev -.-> VDH
```

依赖方向严格单向：

- `core` 只依赖标准库和通用工具，不认识 USB/IP，也不认识 libusb；
- `device` 只依赖 `core`；
- `transport` 依赖 `core`，可以选择性地驱动 `device` 或 `host`；
- `host/libusb` 只依赖 `core`，它把 URB 交给真实设备，不知道线格式。

当前文件路径与模块的对应（重排前的过渡状态）：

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
| transport/usbredir | `include/usbipdcpp/transport/usbredir/`（命名空间 `usbipdcpp::usbredir`） |
| host/libusb | `include/usbipdcpp/host/libusb/` |

## 2. 一次 URB 的路径

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session
    participant Handler
    participant Op
    participant Chan
    participant Resp
    participant Sock

    Client->>Session: CMD_SUBMIT(seqnum, ep, direction, length, setup)
    Session->>Session: 解析固定头，构造 TransferRequest
    Session->>Session: 构造 SocketTransferSource(payload + iso 描述符)
    Session->>Handler: receive_urb(request, source, ep, interface)
    Handler->>Op: alloc_transfer_handle(request)
    Note right of Op: 缓冲区由具体执行器持有<br/>Generic / libusb_transfer / mmap 槽位
    Handler->>Op: recv_transfer_data(handle, source)
    alt 数据可立即完成
        Handler->>Chan: 分发到控制/bulk/interrupt/iso 处理
        Chan->>Resp: submit(TransferCompletion)
        Resp->>Resp: 转成 RET_SUBMIT（被取消则 RET_UNLINK）
        Resp->>Sock: 入队，sender 线程写出
        Sock->>Op: write_transfer_data(handle, SocketDataSink)
        Op->>Sock: writev(包数据 + iso 描述符)
    else 需要等待
        Chan-->>Handler: 挂起，稍后由通道或调度线程完成
        Note right of Chan: 完成时同样走 submit → RET_SUBMIT
    end
```

要点：

- **请求只有一份表示**：`TransferRequest` 只包含 id、端点、方向、标志、长度、
  setup 和等时包数；`devid`、`busid` 等只属于 USB/IP 的字段留在适配器里。
- **payload 按需读**：设备侧可以在 `TransferSource` 上分块读（嵌入式后端），
  也可以整块读（默认实现）；没读完的由适配器 `drain()` 丢弃，保证下一条命令
  边界正确。
- **数据所有权在 `TransferOperator`**：`TransferCompletion` 只携带
  `TransferHandle`，不复制数据；适配器通过 `write_transfer_data` 让 operator
  把数据按自己的布局写到 `TransferDataSink`。
- **虚调用次数与改造前相同**：`receive_urb`、`submit`、`write_transfer_data`
  各一次，没有新增中间层。

## 3. 取消（UNLINK）

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session as Session（适配器）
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
  语义全部在 `Session` 适配器里；
- 不建 `id → cmd_seqnum` 映射：令牌直接挂在执行器的在途记录上（libusb 的
  `callback_args`），正常完成时令牌为 0，零额外查找。

## 4. 零拷贝能力

```mermaid
flowchart TD
    A["存储后端要发送/接收 IN/OUT 数据"] --> B{"sink/source.direct_io().handle >= 0 ?"}
    B -- 否（内存源 / usbredir / raw-gadget） --> C["普通 append+flush / read"]
    B -- 是（USB/IP socket） --> D["sendfile / TransmitFile / splice"]
    D -- 成功 --> E["完成，不经过用户态缓冲"]
    D -- 平台不支持（ec 为空） --> C
    D -- 中途失败（ec 非空） --> F["保留错误，不再重发（避免重复字节）"]
```

`direct_io()` 是一次虚函数返回 POD：

```cpp
struct DirectTransferIo {
    std::intptr_t handle = -1;
    void *context = nullptr;
    void (*mark_consumed)(void *, std::size_t) noexcept = nullptr;
};
```

只有 `SocketTransferSource` / `SocketDataSink` 覆写它。不使用 RTTI，也不给
字节流基类加 fd 语义；不支持的后端连这个方法都不用实现。

## 5. 线程模型

| 线程 | 职责 | 安全边界 |
|---|---|---|
| Session receiver | 解析命令、调用 `receive_urb`、处理取消 | 同一连接串行；设备侧状态由各 handler 自己的锁保护 |
| Session sender | 从响应队列取 RET_SUBMIT/RET_UNLINK 写 socket | 队列加锁；写入失败打断 receiver |
| 设备发送线程（HID/UAC 等） | 业务侧产生数据、塞入通道 | 通道内部加锁，可从任意线程提交 |
| TransferScheduler | 模拟帧节奏，服务挂起的 URB | 纯排队/到期判断（无 asio、无线程），由 `IsoSchedulerDriver` 到点调用 `poll()`；PC 默认线程驱动，RTOS 可注入定时器驱动；回调要求快速返回 |
| libusb 事件线程 | libusb 完成回调 | 在途表用 `shared_mutex`；完成入队后唤醒 sender |

`TransferResponder::submit` 是任意线程安全的（实现负责入队/唤醒）；设备侧在
`on_disconnection` 返回后不得再提交。

## 6. 新增一种传输需要做什么

1. 实现 `TransferResponder`：把 `TransferCompletion` 翻译成自己的线上应答，
   把完成消息里的 `cancel_token` 翻译成自己的取消应答（USB/IP 是 RET_UNLINK）；
2. 实现 `TransferSource`（payload + iso 描述符），需要零拷贝时覆写
   `direct_io()`；
3. 连接建立时调用 `handler->on_new_connection(responder, ec)`，断开时调用
   `on_disconnection`；
4. 收到请求时构造 `TransferRequest`，调用 `handler->receive_urb`，返回后
   `source.drain(ec)`；
5. 收到取消时调用 `handler->cancel_transfer(id, token)`，按返回值/令牌回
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

raw-gadget 的调用方必须先 `query_endpoints()` 查 UDC 端点，用返回的地址
创建设备（固定编号的 UDC 如 dummy_hcd 只接受自己的编号），再交给
`raw_gadget::Gadget`；传输层不做地址重映射。等时端点暂不支持（内核
raw-gadget 无法表达等时包描述符）。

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
