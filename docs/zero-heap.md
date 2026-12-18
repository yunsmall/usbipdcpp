# 设备模型运行期零堆分配（MCU / DCD）

[English version](zero-heap.en.md)

**契约：只约束 DCD 驱动的 `DeviceHandler` 和设备类。初始化/连接建立阶段允许
分配；主机流量开始后，二者的数据面零分配。**

这不是“库完全不碰堆”——库在设备装配、连接建立、字符串/描述符、线程创建时
仍会分配；固定的是设备模型运行期的数据面。USB/IP、usbredir、raw-gadget、
loopback 及其 URB 桥（包括 `VirtualDeviceUrbBridge` 的挂起 URB 队列和
raw-gadget 的 pending 表/ioctl 缓冲）**不在本契约内**：raw-gadget 通过桥到达
同一批设备类，设备类本身仍按零堆实现，但整条 raw-gadget 路径不是零堆。
MCU/DCD 构建不使用这些传输；不要在 PC 传输上拿这个配置档要求零堆。

默认构建（PC）不做任何限制；只有显式配置或启用该配置档才引入预算。
**普通构建必须充分发挥堆的优势**：所有对应容器都是无上限、按需增长的动态
容器；固定容量只出现在启用 `USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON` 时。

## 三种使用方式

```bash
# PC：什么都不配，行为与普通构建一致
cmake -B build -G Ninja ...

# MCU：一行启用配置档（未单独覆盖的预算项取下表 MCU 默认值）
cmake -B build_mcu -G Ninja -DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON ...

# 调单项：显式数字永远优先，写 0 表示这一项不设上限
cmake -B build_mcu -G Ninja -DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON \
      -DUSBIPDCPP_IN_MESSAGE_BYTES=512
```

优先级：**显式单项 > 配置档 > 0（无上限）**。所有预算项统一语义：
`0 = 不设上限/按需分配`，非 0 = 预算值。

## 在 CMake 命令行传参

```bash
# 首次配置
cmake -B build_mcu -G Ninja \
  -DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON \
  -DUSBIPDCPP_IN_MESSAGE_BYTES=512

# 调整已有构建目录（-D 会更新 cache，然后重新 generate）
cmake -B build_mcu -DUSBIPDCPP_IN_MESSAGE_BYTES=256

# 查看当前解析后的值
cmake -LA -N build_mcu | grep USBIPDCPP_
```

注意：

- `-D` 只在 configure 阶段生效；改完必须重新 `cmake --build`。
- cache 变量首次写入后不会被“配置档切换”重置：`auto` 项会在下次 configure
  按新的 `DEVICE_RUNTIME_NO_HEAP` 重新解析；已经显式写过的数字保持不变。
- 想回到配置档默认值，把它显式设回 `auto`：`-DUSBIPDCPP_XXX=auto`。
- CMake 会校验非法值（非数字、端点数不在 1..32、消息槽与字节数不匹配等），
  配置阶段直接报错。

## 不使用库自带 CMake 的构建（ESP-IDF 等）

库的头文件只认编译宏，不走 cache。没有 CMake 时按“优先级”手工定义，
**所有编译单元必须看到同一组值**（`FixedVector` 容量和 `inline constexpr`
常量都参与类型/布局，混用不同值会 ODR 违规）。

只定义配置档，其余取头文件默认值：

```cmake
# ESP-IDF 组件 CMakeLists.txt
idf_component_register(SRCS ${srcs} INCLUDE_DIRS include)
target_compile_definitions(${COMPONENT_LIB} PUBLIC
        USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=1)
```

需要单独覆盖时再加同名宏：

```cmake
target_compile_definitions(${COMPONENT_LIB} PUBLIC
        USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=2048
        USBIPDCPP_IN_MESSAGE_BYTES=64)
```

如果框架只提供全局编译选项（如 IDF 的 `add_compile_definitions` 或
`CXXFLAGS`），就在顶层项目文件里一次性写同一组宏：

```cmake
add_compile_definitions(
        USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=4096
        USBIPDCPP_IN_REQUESTS_PER_ENDPOINT=4)
```

部分源文件自行加入工程时，源文件清单以库 `CMakeLists.txt` 里的
`CORE_SRC_FILES`、`CORE_TRANSFER_SRC_FILES`、`CORE_HANDLER_SRC_FILES`、
`UTILS_SRC_FILES` 以及所用组件的 `*_SRC_FILES` 为准；不要只挑部分文件而
漏掉这些常量所在的头文件依赖。

非 CMake 构建没有 `auto` 关键字解析：未定义的项由 `BuildConfig.h` 按
`USBIPDCPP_DEVICE_RUNTIME_NO_HEAP` 填默认值，已定义的项原样使用。

## 预算项

| 变量 | 作用对象与单位 | 0 的含义 | MCU 默认 | 超限行为 |
|---|---|---|---|---|
| `USBIPDCPP_TRANSFER_PAYLOAD_BYTES` | 单笔传输的数据缓冲上限（字节；对应 URB 的 `transfer_buffer_length`） | 按需分配 | 4096 | 传输句柄分配失败 → 会话 `no_buffer_space` / DCD 控制 STALL |
| `USBIPDCPP_TRANSFER_ISO_PACKETS` | 单笔 ISO 传输的包描述符数量（个） | 按需分配 | 8 | 同上 |
| `USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP` | 传输对象池耗尽时的策略开关（0/1） | —（0/1 开关） | 0 | 1 = 池满回退 `new`；0 = 拒绝本次传输 |
| `USBIPDCPP_DCD_ENDPOINT_BYTES` | 每个启用端点一次模型传输的缓冲上限（字节；EP0 用控制预算） | 按需分配 | 4096 | 长度提示按预算夹紧；单包 MPS 超预算 → 停设备（配置错误） |
| `USBIPDCPP_DCD_CONTROL_BYTES` | EP0 控制传输的 setup/数据缓冲上限（字节） | 按需分配 | 4096 | 控制 OUT 超预算 → STALL；IN 应答超预算 → STALL |
| `USBIPDCPP_IN_REQUESTS_PER_ENDPOINT` | 每个端点挂起 IN URB 的驻留深度（条；USB/IP、usbredir、raw-gadget 等 URB 桥路径；DCD 不经过桥） | 无上限 | 8 | 只挤本端点最旧一条，回空完成（NAK 背压）；端点间容量独立 |
| `USBIPDCPP_IN_MESSAGE_SLOTS` | 每个消息模式 IN 端点的队列槽数（条；HID 报告、ECM 通知、RNDIS 通知） | 无上限 | 8 | 按 `drop_oldest` 丢弃最旧或返回 false |
| `USBIPDCPP_IN_MESSAGE_BYTES` | 每个消息槽容纳的单条消息长度上限（字节） | — | 1024 | 超长消息不入队；有挂起请求时仍可直接发送（按请求长度截断） |
| `USBIPDCPP_IN_STREAM_SCRATCH_BYTES` | 每个字节流模式 IN 端点的环形缓冲（字节；CDC TX、Pipe IN、ECM/RNDIS TX 帧） | 复用堆缓冲 | 256 | 返回短包，剩余数据留在缓冲；写入方按可用空间截断 |
| `USBIPDCPP_OUT_MESSAGE_SLOTS` | 每个消息模式 OUT 端点的队列槽数（条；ECM/RNDIS 接收帧、Pipe OUT、MSC 暂存由传输预算约束） | 无上限 | 8 | 队列满时 `can_receive` 返回 false，传输层按 USB 2.0 §8.5.1 NAK/挂起 URB |
| `USBIPDCPP_OUT_MESSAGE_BYTES` | 每个 OUT 消息槽的字节容量；Pipe 单笔超过它时拆块 | 按需分配 | `TRANSFER_PAYLOAD_BYTES` | 帧超过上限时按协议边界整条丢弃；不能截断 |
| `USBIPDCPP_OUT_STREAM_BYTES` | 字节流 OUT 端点的环形缓冲（CDC RX） | 按需分配 | `TRANSFER_PAYLOAD_BYTES` | 整笔放不下时 `can_receive` 返回 false（NAK）；不截断字节流 |

`OUT_MESSAGE_BYTES`/`OUT_STREAM_BYTES` 在配置档下跟随 `TRANSFER_PAYLOAD_BYTES`
（零堆传输池本来就不接受超过它的单笔 URB）；显式覆盖时由静态断言保证不会
出现“缓冲永远装不下一笔传输”的死锁。

`TRANSFER_POOL_ALLOW_HEAP` 和 `IN_MESSAGE_BYTES` 的 0 含义见上表；
`IN_MESSAGE_BYTES` 在 `IN_MESSAGE_SLOTS > 0` 时必须大于 0，
`OUT_MESSAGE_BYTES` 在 `OUT_MESSAGE_SLOTS > 0` 时必须大于 0（CMake 会报错）。

## 硬上限与派生量

| 变量 | 作用对象与单位 | 默认 | 说明 |
|---|---|---|---|
| `USBIPDCPP_MAX_ENDPOINTS` | 每个设备的端点表条目数（个，1..32） | 32 | USB 规范硬上限，不是零堆预算 |
| `USBIPDCPP_MAX_RNDIS_FRAMES` | 每个 RNDIS 接口的帧表内联容量（帧） | 0 | 0 = 动态；零堆配置档下按 `TRANSFER_PAYLOAD_BYTES / 44 + 1` 推导内联容量，也可显式覆盖 |

IAD 不再有固定上限：接口关联描述符只在设备装配阶段登记，使用
`SmallVector<InterfaceAssociation, 4>`，超过内联容量时在该阶段堆增长。

## 超限语义汇总

- 传输长度 / ISO 包数超过预算：拒绝分配，USB/IP 侧会话按 `no_buffer_space`
  结束；DCD 控制请求表现为 STALL。
- 传输池满且 `ALLOW_HEAP=0`：拒绝本次传输，不偷偷扩容。
- 某端点 IN 请求超过深度：只挤该端点最旧一条并回空完成；其他端点不受影响。
  只有实际端点数超过 `MAX_ENDPOINTS` 这种配置错误才会拒绝新请求（只应答新
  请求，不动已挂起的 URB）。
- 消息槽满：丢最旧或返回 false；单条超长无法入队，但可走有挂起请求的直接
  发送路径。
- 字节流 scratch 不足：返回短包，剩余数据留在缓冲。
- **OUT 准入（USB 2.0 §8.5.1）**：`can_receive(address, length)` 只有在整笔
  放得下时才返回 true；false 表示端点没有空间，传输层挂起 URB（数据留在
  传输缓冲里），主机看到 NAK 并稍后重试。设备类不会截断或只收半笔。
- **ECM（ECM 1.2 §3.3.1）**：段边界由短包/ZLP 决定。段超过重组预算时整段
  丢弃到下一个边界后重新同步，不把半帧交给上层。
- **RNDIS（[MS-RNDIS] §2.2.14）**：消息边界由 `MessageLength` 决定；超过
  预算的消息按长度整条丢弃并恢复同步。
- **等时（USB 2.0 §5.6.5）**：没有握手、不能反压，缓冲在启用端点时按最大
  单笔传输配足；UAC 等时帧超预算时丢帧，UVC 帧直接引用视频源缓冲。
- **MSC（BOT 1.0 §5.3.2/§6.7）**：暂存放不下整笔 WRITE/READ/UNMAP 时，
  在数据阶段前回 Command Failed 并 STALL 对应 bulk 端点，不越界写暂存。
- DCD 单包 MPS 超过端点预算：配置错误，停止设备。

## 零拷贝路径

URB 传输层自己创建 URB：先用执行器的 `operator_for_endpoint(ep)` 找到端点操作器，
`alloc_transfer_handle(request, storage)` 分配传输，再把数据放进这笔传输，最后
`receive_urb(request, std::move(transfer), ep)` 交给设备模型（返回 `std::error_code`，
transfer 所有权已转移）。设备模型只通过 operator 访问数据，不再从 `TransferSource` 读；
DCD 不经过 URB，直接调用端点回调：

- **DCD**：每个端点常驻一块按 `DCD_ENDPOINT_BYTES`（或集成方的 OUT 请求上限）配好的
  运行时缓冲。IN 直接在该缓冲上调用 `read_in`，返回的数据原样交给控制器的
  `ep_xfer`；OUT 由控制器填同一块缓冲后作为 `on_out` 的 `data`，没有
  `TransferHandle`、operator 或额外拷贝。缓冲在控制器完成前不会被下一次挂载复用。
- **raw-gadget**：IN 把 ioctl 数据区作为 `storage` 传入，完成时比较 `transfer_buffer`
  是否仍指向该 ioctl 缓冲，是则直接 EP_WRITE；OUT 的 ioctl 数据区直接作为 transfer
  存储。operator 不接受外部存储时回退为拷贝。
- **USB/IP**：socket 直接读到 transfer 缓冲，RET_SUBMIT 从同一缓冲写回（本来就是
  零拷贝）。MSC 的 OUT/IN 通过 operator 的 `receive_direct`/`send_direct` 用
  splice/sendfile 在 socket 与文件之间搬运，不经过中间缓冲。
- **usbredir**：完成数据直接从 `transfer_buffer` 的只读 span 交给 usbredirparser，
  不再先拷进中间缓冲；usbredirparser 发送时仍会把数据复制进自己的包缓冲，
  所以队列里保留这一次拷贝。
- **UVC**：`VideoSource::get_frame` 返回的帧指针在下一帧前有效，handler 直接
  引用该缓冲分块发送，不再复制整帧（堆/零堆构建都省掉大块分配）。
- **UAC**：等时 OUT 帧拷进固定暂存后应用音量/静音；等时没有握手，超过暂存
  预算的帧只能丢弃（USB 2.0 §5.6.5）。
- **OUT 方向**：设备类把整笔 OUT 拷进固定环形缓冲/消息槽，保证 NAK 语义
  成立；MSC 的 mmap/splice 直连路径不经过这些缓冲。
- **暂不覆盖**：EP0 控制传输仍走复制路径，因为 handler 直接操作传输内部
  缓冲和 setup 数据。

自定义传输执行器实现 `UrbExecutor::receive_urb(const TransferRequest &, TransferHandle,
UsbEndpoint)`（返回 `std::error_code`；transfer 按值接收并消费），通过端点操作器的
`transfer_buffer`/`payload_offset` 访问数据；需要零拷贝时实现操作器的
`send_direct`/`receive_direct`。设备类不接触
这些对象：需要直连的端点实现 `start_direct_in`/`start_direct_out`，返回
`DirectIoSource`/`DirectIoSink`（见 `docs/architecture/device-core.md` 第 6 节）。

## 验收：堆守卫

配置 `-DUSBIPDCPP_BUILD_HEAP_GUARD=ON` 并链接 `usbipdcpp_heap_guard`：

```cpp
#include "usbipdcpp/debug/HeapGuard.h"

// 设备装配、连接建立完成之后
usbipdcpp::debug::arm_heap_guard();   // arm_heap_guard(true)：首次分配即 abort
// 跑最坏情况负载
usbipdcpp::debug::disarm_heap_guard();
assert(usbipdcpp::debug::heap_allocation_count() == 0);
```

守卫替换整个进程的全局 `new/delete`，同一进程只链接一份。
`tests/test_zero_heap.cpp` 是验收用例集合；未启用零堆配置的构建会跳过。

已覆盖的设备模型运行期场景：

- IN：HID 报告队列、CDC TX 字节流、ECM/RNDIS TX 帧、Pipe IN FIFO；
- OUT：CDC 接收环形缓冲（含连续回绕）、ECM 单笔/跨包拼帧、RNDIS 单笔/
  半条消息重组、Pipe OUT 单笔/拆块；
- 控制面与配置：CDC `SET_LINE_CODING`、MSC `INQUIRY`、Pipe 标准请求回调、
  DCD `SET_CONFIGURATION` 启用端点缓冲；
- 通用传输对象池稳态分配。

**边界说明**：枚举期间的主机请求发生在运行期，但描述符应答已经全部走 span
路径（`copy_descriptor`/`copy_*_descriptor` 直接把描述符写进调用方缓冲并返回
需要的总长度），不构造 `data_type`、`vector` 或 `wstring`，零堆构建下不分配。
线程创建和 `StringPool` 的内容仍属于设备和连接建立阶段的分配，不在运行期
承诺内；RNDIS 的 OID 响应队列用固定容量消息槽实现。

**两种构建都要验证**：普通构建跑同一套设备类测试，验证动态容器无上限、
没有把固定容量泄漏出去；零堆构建编译期把所有容器收紧，再跑堆守卫断言。
