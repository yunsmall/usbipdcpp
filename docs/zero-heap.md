# 运行期零堆分配（MCU / DCD）

[English version](zero-heap.en.md)

本文说明如何通过构建参数让设备栈在**连接建立后的运行期不再分配堆内存**，
以及如何用堆守卫验证。只针对 DCD 与虚拟设备路径；PC 上的 USB/IP、usbredir、
asio 等传输不受影响，默认构建行为不变。实现自定义设备本身见
[custom-device.md](custom-device.md)。

## 原则

- 初始化、连接建立阶段允许分配；主机流量处理阶段不得分配。
- 容量全部通过 CMake cache 变量配置，经 `usbipdcpp_core` 的 PUBLIC 宏下发；
  **所有使用库的目标必须看到同一组宏值**（链接 CMake 导出目标会自动满足）。
  下游不需要修改库源码。
- 结构性/计数型容器用 `FixedVector`（满了明确失败）；字节缓冲用预算 +
  边界检查；两者都由堆守卫在测试里证明。

## 构建参数

| 变量 | 默认 | 作用 |
|---|---|---|
| `USBIPDCPP_TRANSFER_DATA_BYTES` | 0 | 每笔传输 payload 预算；>0 时构造期给所有池槽预留，运行期不再分配 |
| `USBIPDCPP_TRANSFER_MAX_ISO_PACKETS` | 0 | 每笔传输的等时描述符预算 |
| `USBIPDCPP_TRANSFER_POOL_HEAP_FALLBACK` | 1 | 0 = 传输池满时拒绝（走 `no_buffer_space`），不回退 `new` |
| `USBIPDCPP_DCD_BUFFER_BYTES` | 0 | DCD 每个端点/EP0 的单笔缓冲预算；`start()` / 端点启用时校验并预留 |
| `USBIPDCPP_IN_PENDING_REQUESTS` | 0 | 每个端点允许挂起的 IN 请求数；内嵌存储总量 = 该值 × `USBIPDCPP_MAX_ENDPOINTS`（端点间容量独立） |
| `USBIPDCPP_IN_MESSAGE_SLOTS` / `USBIPDCPP_IN_MESSAGE_BYTES` | 0 | 消息通道固定槽位数 / 每槽内联字节数 |
| `USBIPDCPP_IN_STREAM_SCRATCH_BYTES` | 0 | 字节流通道应答分片的固定 scratch；不足时返回短包 |
| `USBIPDCPP_MAX_ENDPOINTS` / `USBIPDCPP_MAX_IADS` / `USBIPDCPP_MAX_RNDIS_FRAMES` | 32 / 8 / 16 | 固定容量容器上限 |

MCU 的典型配置（数值按设备实际调整）：

```bash
cmake -B build_mcu -G Ninja \
  -DUSBIPDCPP_TRANSFER_DATA_BYTES=4096 \
  -DUSBIPDCPP_TRANSFER_MAX_ISO_PACKETS=8 \
  -DUSBIPDCPP_TRANSFER_POOL_HEAP_FALLBACK=0 \
  -DUSBIPDCPP_DCD_BUFFER_BYTES=4096 \
  -DUSBIPDCPP_IN_PENDING_REQUESTS=8 \
  -DUSBIPDCPP_IN_MESSAGE_SLOTS=8 \
  -DUSBIPDCPP_IN_MESSAGE_BYTES=64 \
  -DUSBIPDCPP_IN_STREAM_SCRATCH_BYTES=256 \
  -DUSBIPDCPP_MAX_ENDPOINTS=8
```

## 超限语义

- 传输长度 / 等时包数超过预算：`alloc_transfer_handle` 返回 nullptr，设备层按
  `no_buffer_space` 结束会话（DCD 控制请求表现为 STALL）；
- DCD 的 OUT 控制长度由主机决定，超过预算是无法支持的请求，回 STALL；
- DCD 的端点单笔长度由 `DcdGadgetOptions`（`in_request_length`、
  `max_out_request_length`）和设备描述符推导，超过预算时按预算夹紧；
  只有单包 MPS 本身超过预算（连一包都装不下）才是配置错误，设备停止；
- IN 请求超过**本端点**深度：沿用 NAK 背压语义（挤掉本端点最旧一条并回空完成）；
  不同端点的挂起容量互相独立，不会因为别的端点繁忙被挤掉；只有实际端点数
  超过 `USBIPDCPP_MAX_ENDPOINTS` 这种配置错误才会拒绝新请求（只应答新请求，
  不动已挂起的 URB）；

## 验收：堆守卫

配置 `-DUSBIPDCPP_BUILD_HEAP_GUARD=ON` 后链接 `usbipdcpp_heap_guard`：

```cpp
#include "usbipdcpp/debug/HeapGuard.h"

// 初始化、连接建立完成之后
usbipdcpp::debug::arm_heap_guard();   // 或 arm_heap_guard(true)：第一次分配就 abort
// 跑最坏情况负载
usbipdcpp::debug::disarm_heap_guard();
assert(usbipdcpp::debug::heap_allocation_count() == 0);
```

守卫替换整个进程的全局 `new/delete`，同一进程只能链接一份，不要和别的分配器
替换一起使用。`tests/test_zero_heap.cpp` 是最小示例；未启用零堆配置的构建里
相关用例会跳过。
