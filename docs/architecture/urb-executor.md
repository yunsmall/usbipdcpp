# URB 执行器分层方案

本文记录“传输载体 → URB 执行器 → 设备”的最终分层。方案已落地：
`UrbExecutor` 是唯一数据面接口，`LibusbUrbExecutor` 与
`VirtualDeviceUrbBridge` 分别实现真实设备与虚拟设备路径，DCD 直接操作设备栈。

## 目标结构

```text
USB/IP / usbredir / loopback
        │  构造 URB，向下一层要存储 buffer
        ▼
    UrbExecutor
        ├── LibusbUrbExecutor     → libusb_transfer->buffer → 真实 USB 设备
        ├── VirtualDeviceUrbBridge → 拆成端点传输 → DeviceHandler
        └── 其他主机执行器         → ESP32 USB Host 等
DCD ─────────────────────────────→ DeviceHandler（不经过 URB 接口）
```

数据流方向统一：URB 向下，完成向上。真实设备执行器和虚拟设备执行器是同一个接口的两个实现，不存在“方向相反”。

## 接口

```cpp
class UrbExecutor {
public:
    virtual ~UrbExecutor() = default;

    // 会话建立：注册 responder；libusb 还要打开/claim 设备，
    // 虚拟设备执行器通知 DeviceHandler 连接建立
    virtual void start(TransferResponder &responder, IsoPacing pacing, error_code &ec) {
        ec.clear();
        register_responder(responder);
    }

    // 会话结束：子类先等在途工作结束，再调用基类撤销 responder 注册
    virtual void stop(error_code &ec) {
        ec.clear();
        remove_responder();
    }

    // URB 存储由执行器提供：端点算子负责分配、给出连续 buffer、
    // 支持 socket/文件直通读入（receive_direct）
    virtual TransferOperator *transfer_operator() = 0;

    // 上层构造好的 URB 向下提交
    virtual void receive_urb(const TransferRequest &request, TransferHandle transfer,
                             UsbEndpoint ep, error_code &ec) = 0;

    // 取消；语义沿用现有 CancelResult（NotFound/Cancelled/CancelPending）
    virtual CancelResult cancel_transfer(std::uint32_t id, std::uint32_t token) = 0;

    // 下层 → 上层的设备状态：拔除/不可恢复错误后为 true
    virtual bool is_device_removed() const {
        return device_removed_.load(std::memory_order_acquire);
    }

    // 设备已被物理移除：置位并停止当前会话
    virtual void notify_device_removed();
};
```

`start/stop` 在基类给出了最小实现（注册/撤销 responder），子类在此基础上
增加打开设备、启动节拍器等；`receive_urb`/`cancel_transfer` 由具体执行器
实现。接口只认识 URB 和 `TransferOperator`，不认识 `DeviceHandler`、端点回调
或任何设备类。

## 生命周期语义

- `start(responder, pacing, ec)` 与 `stop(ec)` 必须支持同一设备反复调用：
  USB/IP 客户端会导入、断开、再导入。
  - 每个会话使用新的 responder；`stop` 撤销旧注册，`start` 注册新 responder。
  - 桥在 `stop` 中清空 `pending_control_`、`in_parked_`、`out_parked_` 并停止 IsoPacer；
    上一会话挂起的 URB 不能泄漏到下一会话。
- `stop(ec)` 是同步阻塞调用，必须等在途工作完成：
  - libusb：取消所有在途传输，等待 `pending_count_ == 0`，再释放接口、关闭设备；
  - 虚拟设备：停 IsoPacer、清挂起 URB，再 `core.notify_connection(false)` 同步执行
    每个接口 handler 的 `on_disconnection()`；
  - 返回后传输层保证不再调用 responder，设备可以安全析构。
- `start` 失败必须在返回前撤销自己的半成品状态（responder 注册、线程、接口）。

## 设备会话通知

- 上层 → 设备：`start` 对应虚拟设备的 `notify_connection(true)`、
  libusb 的打开/claim；`stop` 对应 `notify_connection(false)`、释放/关闭。
  设备接口可以在 `on_disconnection()` 里阻塞做最后处理。
- 下层 → 上层：`notify_device_removed()` 置 `is_device_removed()` 并调用
  `responder->stop_transfer()`。USB/IP 的 `SessionResponder::stop_transfer`
  会打断 socket 并让 receiver/sender 收尾；usbredir、loopback、raw-gadget
  各自实现自己的停止。外部 hotplug 与 libusb 传输错误（`NO_DEVICE`）走同一入口。

## 存储与零拷贝

- 上层（USB/IP、usbredir）通过 `executor->transfer_operator()->get_operator_for_ep(ep)` 取得端点算子。
- `alloc_transfer_handle(request)` 从执行器自己的池/缓冲里给出存储。
- 端点可以注册专用算子（如 MSC 的 `MscTransferOperator`），把设备提供的
  直连能力接到传输层：
  - OUT：`operator->receive_direct(...)` 向设备要 `DirectIoSink`，
    把 socket 数据直接写进设备 mmap/缓冲；
  - IN：桥把设备的 `DirectIoSource` 通过 `bind_direct_in` 绑到 transfer，
    发送时 `operator->send_direct(...)` 从设备内存/文件直接发 socket。
- 没有直连能力时自动退回：读进 `transfer_buffer` 后走 `on_out/on_in`。
- Windows 的 OUT 直连用 `recv` 写入文件映射内存；IN 用 `TransmitFile`。
  Linux 两个方向都用 `splice`；macOS 用 `sendfile`。

## 两个实现

### LibusbUrbExecutor

- 组合 libusb 设备句柄、事件线程、对象池、在途表，不继承设备 handler。
- `receive_urb` 按端点类型填 `libusb_fill_control/bulk/interrupt/iso_transfer` 并提交。
- 完成回调构造 `TransferCompletion` 后 `responder->submit`。
- 取消设置 cancel token 并调用 `libusb_cancel_transfer`，完成消息带回 token。
- `LIBUSB_TRANSFER_NO_DEVICE` 或提交返回 `LIBUSB_ERROR_NO_DEVICE` 时调用
  `notify_device_removed()`，立即通知传输层停止会话。

### VirtualDeviceUrbBridge

- 实现同一个 `UrbExecutor`，内部持有 `device::DeviceHandler`。
- `receive_urb` 按控制/IN/OUT/等时拆成：
  `core.control`、`core.read_in`、`core.write_out`、`core.read_iso_in`、`core.write_iso_out`。
- 设备暂时没有数据时在桥内挂起 URB；设备类调用 `notify_in_ready/notify_out_ready` 后由桥重新服务。
- `start/stop` 负责 `notify_connection(true/false)`、IsoPacer 生命周期和挂起 URB 清理。
- 完成通过 `responder` 向上提交。

DCD 后端不实现 `UrbExecutor`，硬件事件直接调用 `DeviceHandler` 的端点接口。

## 已完成的迁移

1. 删除旧设备层，设备栈统一为 `usbipdcpp::device`。
2. `UrbTransportHandler` 重命名为 `UrbExecutor`，生命周期改为 `start/stop`。
3. `LibusbUrbTransport` 重命名为 `LibusbUrbExecutor`，不再承担设备 handler 语义。
4. USB/IP、usbredir、loopback、raw-gadget 全部通过 `UrbExecutor` 驱动。
5. 拔除通知统一为 `notify_device_removed()`：执行器置位并调用
   `responder->stop_transfer()`，上层不再分两步通知。
6. 重复 `start/stop`、拔除中途停止、零拷贝 OUT/IN 均有测试覆盖。

## 约束

- 设备栈只依赖端点回调，不接触 URB、`TransferHandle` 或具体传输。
- 执行器只依赖 URB 和 `TransferOperator`，不接触设备类。
- DCD 直连设备栈，是刻意保留的第二条路径，不强行套 URB。
- 不使用“方向相反”描述 libusb 与虚拟设备后端：两者都是 URB 向下执行。
