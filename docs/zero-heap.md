# 运行期零堆分配（MCU / DCD）

[English version](zero-heap.en.md)

**契约：初始化/连接建立阶段允许分配；主机流量处理阶段零分配。**
这不是“库完全不碰堆”——库在设备装配、连接建立、字符串/描述符、线程创建时
仍会分配；固定的是运行期数据面。

默认构建（PC）不做任何限制；只有显式配置或启用 MCU 配置档才引入预算。
PC 传输（USB/IP、usbredir、asio、usbredirparser）不受这些预算影响。

## 三种使用方式

```bash
# PC：什么都不配，行为与普通构建一致
cmake -B build -G Ninja ...

# MCU：一行启用配置档（未单独覆盖的预算项取下表 MCU 默认值）
cmake -B build_mcu -G Ninja -DUSBIPDCPP_RUNTIME_NO_HEAP=ON ...

# 调单项：显式数字永远优先，写 0 表示这一项不设上限
cmake -B build_mcu -G Ninja -DUSBIPDCPP_RUNTIME_NO_HEAP=ON \
      -DUSBIPDCPP_IN_MESSAGE_BYTES=512
```

优先级：**显式单项 > 配置档 > 0（无上限）**。所有预算项统一语义：
`0 = 不设上限/按需分配`，非 0 = 预算值。

## 在 CMake 命令行传参

```bash
# 首次配置
cmake -B build_mcu -G Ninja \
  -DUSBIPDCPP_RUNTIME_NO_HEAP=ON \
  -DUSBIPDCPP_IN_MESSAGE_BYTES=512

# 调整已有构建目录（-D 会更新 cache，然后重新 generate）
cmake -B build_mcu -DUSBIPDCPP_IN_MESSAGE_BYTES=256

# 查看当前解析后的值
cmake -LA -N build_mcu | grep USBIPDCPP_
```

注意：

- `-D` 只在 configure 阶段生效；改完必须重新 `cmake --build`。
- cache 变量首次写入后不会被“配置档切换”重置：`auto` 项会在下次 configure
  按新的 `RUNTIME_NO_HEAP` 重新解析；已经显式写过的数字保持不变。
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
        USBIPDCPP_RUNTIME_NO_HEAP=1)
```

需要单独覆盖时再加同名宏：

```cmake
target_compile_definitions(${COMPONENT_LIB} PUBLIC
        USBIPDCPP_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=2048
        USBIPDCPP_IN_MESSAGE_BYTES=64)
```

如果框架只提供全局编译选项（如 IDF 的 `add_compile_definitions` 或
`CXXFLAGS`），就在顶层项目文件里一次性写同一组宏：

```cmake
add_compile_definitions(
        USBIPDCPP_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=4096
        USBIPDCPP_IN_REQUESTS_PER_ENDPOINT=4)
```

部分源文件自行加入工程时，源文件清单以库 `CMakeLists.txt` 里的
`CORE_SRC_FILES`、`CORE_TRANSFER_SRC_FILES`、`CORE_HANDLER_SRC_FILES`、
`UTILS_SRC_FILES` 以及所用组件的 `*_SRC_FILES` 为准；不要只挑部分文件而
漏掉这些常量所在的头文件依赖。

非 CMake 构建没有 `auto` 关键字解析：未定义的项由 `BuildConfig.h` 按
`USBIPDCPP_RUNTIME_NO_HEAP` 填默认值，已定义的项原样使用。

## 预算项

| 变量 | 作用对象与单位 | 0 的含义 | MCU 默认 | 超限行为 |
|---|---|---|---|---|
| `USBIPDCPP_TRANSFER_PAYLOAD_BYTES` | 单笔传输的数据缓冲上限（字节；对应 URB 的 `transfer_buffer_length`） | 按需分配 | 4096 | 传输句柄分配失败 → 会话 `no_buffer_space` / DCD 控制 STALL |
| `USBIPDCPP_TRANSFER_ISO_PACKETS` | 单笔 ISO 传输的包描述符数量（个） | 按需分配 | 8 | 同上 |
| `USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP` | 传输对象池耗尽时的策略开关（0/1） | —（0/1 开关） | 0 | 1 = 池满回退 `new`；0 = 拒绝本次传输 |
| `USBIPDCPP_DCD_ENDPOINT_BYTES` | 每个启用端点一次模型传输的缓冲上限（字节；EP0 用控制预算） | 按需分配 | 4096 | 长度提示按预算夹紧；单包 MPS 超预算 → 停设备（配置错误） |
| `USBIPDCPP_DCD_CONTROL_BYTES` | EP0 控制传输的 setup/数据缓冲上限（字节） | 按需分配 | 4096 | 控制 OUT 超预算 → STALL；IN 应答超预算 → STALL |
| `USBIPDCPP_IN_REQUESTS_PER_ENDPOINT` | 每个端点挂起 IN 请求的队列深度（条；各端点独立） | 无上限 | 8 | 只挤本端点最旧一条，回空完成（NAK 背压）；端点间容量独立 |
| `USBIPDCPP_IN_MESSAGE_SLOTS` | 每个消息模式 IN 通道的队列槽数（条） | 无上限 | 8 | 按 `drop_oldest` 丢弃最旧或返回 false |
| `USBIPDCPP_IN_MESSAGE_BYTES` | 每个消息槽容纳的单条消息长度上限（字节） | — | 1024 | 超长消息不入队；有挂起请求时仍可直接发送（按请求长度截断） |
| `USBIPDCPP_IN_STREAM_SCRATCH_BYTES` | 每个字节流模式 IN 通道的拼包暂存缓冲（字节） | 复用堆缓冲 | 256 | 返回短包，剩余数据留在缓冲 |

`TRANSFER_POOL_ALLOW_HEAP` 和 `IN_MESSAGE_BYTES` 的 0 含义见上表；
`IN_MESSAGE_BYTES` 在 `IN_MESSAGE_SLOTS > 0` 时必须大于 0（CMake 会报错）。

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
- DCD 单包 MPS 超过端点预算：配置错误，停止设备。

## 零拷贝路径

传输层自己创建 URB：先用设备 handler 的 `TransferOperator::alloc_transfer_handle(request,
storage)` 分配传输，再把数据放进这笔传输，最后 `receive_urb(request, std::move(transfer),
ep, ec)` 交给设备模型。设备模型只通过 operator 访问数据，不再从 `TransferSource` 读：

- **DCD**：OUT 方向把端点缓冲作为 `storage` 传入；operator 接受时 transfer 直接
  指向端点缓冲，不再拷贝。IN 方向模型通过 `transfer_buffer` 写入的缓冲在完成时
  直接提交给控制器；完成回调保留在途的 `TransferHandle`，避免控制器仍在使用时
  缓冲被回收。
- **raw-gadget**：IN 把 ioctl 数据区作为 `storage` 传入，完成时比较 `transfer_buffer`
  是否仍指向该 ioctl 缓冲，是则直接 EP_WRITE；OUT 的 ioctl 数据区直接作为 transfer
  存储。operator 不接受外部存储时回退为拷贝。
- **USB/IP**：socket 直接读到 transfer 缓冲，RET_SUBMIT 从同一缓冲写回（本来就是
  零拷贝）。MSC 的 OUT/IN 通过 operator 的 `receive_direct`/`send_direct` 用
  splice/sendfile 在 socket 与文件之间搬运，不经过中间缓冲。
- **usbredir**：usbredirparser 自己持有包缓冲，仍有一次拷贝。
- **暂不覆盖**：ISO 端点和 EP0 控制传输仍走复制路径，因为对应 handler 直接操作
  传输内部缓冲和等时描述符。

自定义 `AbstDeviceHandler` 实现 `receive_urb(const TransferRequest &, TransferHandle,
UsbEndpoint, error_code &)`，通过 `transfer_buffer`/`payload_offset`/
`set_actual_length` 等接口访问数据；需要零拷贝时在 `alloc_transfer_handle` 的
`storage` 参数上做绑定即可。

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
`tests/test_zero_heap.cpp` 是最小示例；未启用零堆配置的构建会跳过相关用例。

**边界说明**：当前零堆验收覆盖传输、IN 通道和 DCD 预算路径；控制面
（枚举期间的描述符构造）、线程创建、字符串池等仍属于初始化/连接建立阶段
的分配，不在“运行期零分配”的承诺内。
