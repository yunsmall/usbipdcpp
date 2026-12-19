# URB 执行器分层

本文描述传输层、URB 执行器与设备实现之间的分层。`UrbExecutor` 是唯一
数据面接口，`LibusbUrbExecutor` 与 `VirtualDeviceUrbBridge` 分别实现真实设备
与虚拟设备路径，DCD 直接操作设备栈。

## 结构

```text
USB/IP / usbredir / loopback
        │  构造 URB，向下一层要存储 buffer
        ▼
    UrbExecutor
        ├── LibusbUrbExecutor     → libusb_transfer->buffer → 真实 USB 设备
        ├── VirtualDeviceUrbBridge → 拆成端点传输 → DeviceHandler
        └── 其他主机执行器         → ESP32 USB Host 等
raw-gadget（原生 EP_READ/EP_WRITE）
        └── 把每笔传输包装成内部 TransferRequest → VirtualDeviceUrbBridge
DCD ─────────────────────────────→ DeviceHandler（不经过 URB 接口）
```

数据流方向统一：URB 向下，完成向上。真实设备执行器和虚拟设备执行器是同一个接口的两个实现，不存在“方向相反”。

## 接口（节选）

```cpp
class UrbExecutor {
public:
    explicit UrbExecutor(UsbDevice &handle_device,
                         std::unique_ptr<TransferOperator> op = nullptr);

    // 非虚入口：注册 responder 后调用 do_start；失败自动撤销注册
    std::error_code start(TransferResponder &responder, IsoPacing pacing);

    // 非虚入口：调用 do_stop 后撤销 responder 注册
    std::error_code stop();

    // 上层构造好的 URB 向下提交；transfer 所有权转移给执行器，
    // 无论成功或失败执行器都已消费/释放它
    virtual std::error_code receive_urb(const TransferRequest &request, TransferHandle transfer,
                                        UsbEndpoint ep) = 0;

    // 便捷入口：分配 transfer、写入 payload/等时描述符，再调用 receive_urb
    std::error_code submit_urb(const TransferRequest &request, UsbEndpoint ep,
                               std::span<std::byte> storage,
                               std::span<const std::byte> payload, bool payload_preplaced,
                               std::span<const IsoPacketDescriptor> iso_descriptors);

    // 取消；语义为 CancelResult（NotFound/Cancelled/CancelPending）
    virtual CancelResult cancel_transfer(std::uint32_t id, std::uint32_t token) = 0;

    // 设备状态：拔除/不可恢复错误后为 true
    virtual bool is_device_removed() const;

    // 设备已被物理移除：置位并停止当前会话
    virtual void notify_device_removed();

    // 端点操作器：默认 GenericTransferOperator；
    // 虚拟设备桥改走 DeviceHandler 的端点绑定表
    TransferOperator *transfer_operator() const;
    TransferOperator *operator_for_endpoint(std::uint8_t endpoint) const;
protected:
    virtual std::error_code do_start(TransferResponder &responder, IsoPacing pacing);
    virtual std::error_code do_stop();
};
```

`start/stop` 是非虚 NVI 入口：基类统一负责 responder 注册与失败撤销，派生类只实现
`do_start`/`do_stop`，打开设备、启动节拍器、清理挂起 URB 都放在里面；
`receive_urb`/`cancel_transfer` 由具体执行器实现。接口只认识 URB 和 `TransferOperator`，
不认识 `DeviceHandler`、端点回调或任何设备类。`submit_urb` 是给传输层的便捷入口；
需要自己控制分配过程的传输层应先用 `operator_for_endpoint(ep)` 取该端点的 leaf 操作器，
`alloc_transfer_handle`、`transfer_buffer`、`payload_offset` 等数据接口都在同一个 leaf
操作器上调用，再通过 `receive_urb` 提交。

## 生命周期语义

- `start(responder, pacing)` 与 `stop()` 返回 `std::error_code`，必须支持同一设备反复调用：
  USB/IP 客户端会导入、断开、再导入。
  - 每个会话使用新的 responder；`stop` 撤销旧注册，`start` 注册新 responder。
  - 桥在 `stop` 中清空 `pending_control_`、`in_parked_`、`out_parked_` 并停止 IsoPacer；
    上一会话挂起的 URB 不能泄漏到下一会话。
- `stop()` 是同步阻塞调用，必须等在途工作完成：
  - libusb：取消所有在途传输，等待 `pending_count_ == 0`，再释放接口、关闭设备；
  - 虚拟设备：停 IsoPacer、清挂起 URB，再 `DeviceHandler::notify_connection(false)` 同步执行
    每个接口 handler 的 `on_disconnection()`；
  - 返回后传输层保证不再调用 responder，设备可以安全析构。
- `start` 失败时基类负责撤销 responder 注册，子类必须清掉自己的半成品状态（线程、接口）。
  虚拟设备桥的 `do_start` 在检查到设备已移除时返回 `NO_DEVICE`，让导入按“设备打不开”
  失败。

## 设备会话通知

- 上层 → 设备：`start` 对应虚拟设备的 `notify_connection(true)`、
  libusb 的打开/claim；`stop` 对应 `notify_connection(false)`、释放/关闭。
  设备接口可以在 `on_disconnection()` 里阻塞做最后处理。
- 下层 → 上层：`notify_device_removed()` 置 `is_device_removed()` 并调用
  `responder->stop_transfer()`。USB/IP 的 `SessionResponder::stop_transfer`
  会打断 socket 并让 receiver/sender 收尾；usbredir、loopback、raw-gadget
  各自实现自己的停止。外部 hotplug 与 libusb 传输错误（`NO_DEVICE`）走同一入口。

## 存储与零拷贝

- USB/IP 与 usbredir 通过
  `executor->operator_for_endpoint(ep)` 取得端点操作器；默认实现委托给
  `transfer_operator()->get_operator_for_ep(ep)`，虚拟设备桥直接查
  `DeviceHandler::endpoint_transfer_operator(ep)`（避免重复路由表）。
  raw-gadget 的原生接口是 `EP_READ`/`EP_WRITE`：它把每笔传输包装成内部
  `TransferRequest`，通过桥的 `submit_urb` 提交，存储同样来自该操作器。
- `alloc_transfer_handle(request, storage?)` 从执行器自己的池/缓冲里给出存储；
  `storage` 是数据面调用方建议的落点（raw-gadget 的 ioctl 缓冲等），操作器
  可以接受也可以忽略。
- 接口 handler 通过 `VirtualInterfaceHandler::get_transfer_operator()` 提供专用
  操作器（如 MSC 的 `MscTransferOperator`），`setup_interface_handlers()` 自动
  把它绑定到该接口所有 alt setting 的端点；未提供的接口由 DeviceHandler 分配通用操作器。
  - OUT：`operator->receive_direct(...)` 向设备要 `DirectIoSink`，
    把 socket 数据直接写进设备 mmap/缓冲；
  - IN：桥把设备的 `DirectIoSource` 通过 `bind_direct_in` 绑到 transfer，
    发送时 `operator->send_direct(...)` 从设备内存/文件直接发 socket。
- 没有直连能力时自动退回：读进 `transfer_buffer` 后走 `on_out/on_in`。
- Windows 的 OUT 直连用 `recv` 写入文件映射内存；IN 用 `TransmitFile`。
  Linux 两个方向都用 `splice`；macOS 的 OUT 用 `recv` 写入文件映射内存，
  IN 用 `sendfile`。

## 两个 URB 执行器实现

### LibusbUrbExecutor

- 持有 `libusb_device` 引用、当前会话的 `libusb_device_handle`、接口 claim 状态、
  fd 模式的外部 fd（不拥有也不关闭该 fd）、对象池和在途表，不继承设备 handler。
  libusb 事件线程由 `LibusbServer` 持有。
- `do_start` 在普通模式打开设备、fd 模式 wrap fd 并 claim 接口；`do_stop` 取消所有在途
  传输，等 `pending_count_ == 0` 后释放接口、重新挂回内核驱动并关闭 handle，保留
  `libusb_device` 引用供下次连接重连。
- `dispose_host_resources()` 是设备永久移除时的幂等清理：释放尚未清理的会话资源，
  然后 `libusb_unref_device`；`LibusbServer` 在解绑、设备移除和 `stop()` 路径调用它，
  析构函数作为兜底。外部 fd 不关闭。
- `wrapped_fd()` 返回 fd 模式绑定的外部 fd（普通模式为 -1）；`LibusbServer` 通过
  `dispose_host_resources()` / `wrapped_fd()` 管理设备，不再直接访问执行器私有字段。
- `receive_urb` 按端点类型填 `libusb_fill_control/bulk/interrupt/iso_transfer` 并提交。
- 完成回调构造 `TransferCompletion` 后 `responder->submit`。
- 取消设置 cancel token 并调用 `libusb_cancel_transfer`，完成消息带回 token。
- `LIBUSB_TRANSFER_NO_DEVICE` 或提交返回 `LIBUSB_ERROR_NO_DEVICE` 时调用
  `notify_device_removed()`，立即通知传输层停止会话。

### VirtualDeviceUrbBridge

- 实现同一个 `UrbExecutor`，内部持有 `device::DeviceHandler`。
- `receive_urb` 按控制/IN/OUT/等时拆成：
  `DeviceHandler::control`、`DeviceHandler::read_in`、`DeviceHandler::write_out`、`DeviceHandler::read_iso_in`、`DeviceHandler::write_iso_out`。
- 设备暂时没有数据时在桥内挂起 URB；设备类调用 `notify_in_ready/notify_out_ready` 后由桥重新服务。
- `start/stop` 负责 `notify_connection(true/false)`、IsoPacer 生命周期和挂起 URB 清理。
- 完成通过 `responder` 向上提交。

`DcdBackend`不实现 `UrbExecutor`，硬件事件直接调用 `DeviceHandler` 的端点接口。

## 约束

- 设备栈只依赖端点回调，不接触 URB、`TransferHandle` 或具体传输。
- 执行器只依赖 URB 和 `TransferOperator`，不接触设备类。
- DCD 直连设备栈，是刻意保留的第二条路径，不强行套 URB。
- 不使用“方向相反”描述 libusb 与虚拟设备的 URB 执行器：两者都是 URB 向下执行。
