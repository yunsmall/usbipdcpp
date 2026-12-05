# bulk OUT 吞吐基准

对比 libusb 后端对 bulk OUT 的两种接收策略：

- **whole**：整笔 URB 读进连续缓冲后一次 `libusb_submit_transfer`
  （不启用 `--bulk-out-chunk`）
- **pipeline**：服务端把 URB 拆成固定大小的块，读一块提交一块
  （`--bulk-out-chunk <bytes>`，当前唯一的分块模式）

链路与 e2e 相同：FunctionFS 设备 → dummy_hcd → libusb_server → USB/IP →
vhci → libusb 客户端。客户端异步提交固定数量的在途传输，发满指定字节数
后统计有效带宽。

## 构建

```bash
cmake -B build_wsl2 -DUSBIPDCPP_BUILD_BENCHMARKS=ON
cmake --build build_wsl2 -j6 --target libusb_bulk_out_bench
```

## 运行（需要 root）

```bash
sudo tests/e2e/libusb/run_one.sh bench      # 单场景，参数见下
sudo benchmarks/libusb_bulk_out/bench_bulk_out.sh   # 四个场景依次对比
```

`bench_bulk_out.sh` 可用环境变量控制：

| 变量 | 默认值 | 说明 |
|---|---|---|
| `BENCH_BUFFER` | 1MiB | 单条 libusb 传输（URB）字节数 |
| `BENCH_TOTAL` | 256MiB | 每个场景发送的总字节数 |
| `BENCH_INFLIGHT` | 8 | 客户端并发在途传输数 |

`run_one.sh bench` 用 `BENCH_SERVER_ARGS`（如 `"--bulk-out-chunk 16384"`，空 =
整笔 URB）和 `BENCH_CLIENT_ARGS`（如 `"--label x --buffer 262144 --total 33554432"`）
传参。

**注意 usbfs 内存上限**：WSL 的
`/sys/module/usbcore/parameters/usbfs_memory_mb` 默认 16MB，客户端和服务器
两侧的在途 URB 共用这个额度，大 URB + 多并发会 `LIBUSB_ERROR_NO_MEM`（表现为
设备掉线）。测大 URB 前先调大，例如 `echo 128 > .../usbfs_memory_mb`。

## 实测结果

环境：WSL2 自建内核 + dummy_hcd，2026-12-05，高速 bulk，inflight=8。

64MiB / 1MiB URB：

| 场景 | MB/s |
|---|---|
| whole | 3.07 |
| chunk-1024 | 1.87 |
| chunk-16384 | 2.93 |
| chunk-65536 | 3.04 |

32MiB / 256KiB URB：

| 场景 | MB/s |
|---|---|
| whole | 2.98 |
| chunk-1024 | 2.77 |
| chunk-16384 | 2.99 |
| chunk-65536 | 2.99 |

16MiB / 16KiB URB：

| 场景 | MB/s |
|---|---|
| whole | 2.17 |
| chunk-1024 | 2.25 |
| chunk-16384 | 2.11 |
| chunk-65536 | 2.14 |

结论：

- 整笔 URB 一次提交**不比流水线慢**，实测略快或持平（1MiB URB 下 3.07 vs
  2.93–3.04 MB/s）。
- 流水线在块大小 ≥16KB 时与整笔基本持平；1KB 小块在每笔 URB 里拆出上千条
  libusb 传输，256KiB URB 下慢约 7%，1MiB URB 下慢约 39%。
- 绝对带宽受测试设备侧限制（FFS 每次 read 只有 maxpacket=512 字节），
  所以以上只用于横向比较两种策略，不代表真实 UDCI/物理设备的绝对吞吐。

分块模式保留流水线、删除 bounded 的原因与性能无关，是 bounded 会让 receiver
线程等整笔 OUT 完成，破坏 USB 异步语义（J-Link 这类设备会死锁），见
`b510953` 提交说明。

## 延迟 / 带宽 / 慢设备场景

`bench_bulk_out_latency.sh` 用 `tc netem` 给回环加 RTT/带宽限制，并用设备的
`set_out_delay` 厂商请求（客户端 `--out-delay <ms>`）让每次 512 字节 OUT
读取前睡指定毫秒，模拟消费慢的设备；客户端 `inflight=1` 模拟 BOT 队列深度 1。
默认参数：64KiB URB、1ms out-delay（设备约 0.5MB/s）。

```bash
sudo benchmarks/libusb_bulk_out/bench_bulk_out_latency.sh
# 带宽受限：BENCH_RATE=2mbit
# 调设备速度：BENCH_OUT_DELAY_MS=8
```

实测（2026-12-05，WSL2 dummy_hcd）：

| 条件 | whole | chunk-16384 |
|---|---|---|
| netem 50ms 双向 + out-delay 1ms，8MiB | 32.72s | 32.56s |
| 2mbit + 5ms + out-delay 1ms，2MiB | 13.786s | 13.777s |
| 8mbit + 2ms + out-delay 8ms，512KiB | 8.973s | 8.914s |
| 1mbit + out-delay 8ms，256KiB | 6.299s | 6.039s |
| 8mbit 对照（out-delay 0），512KiB | 0.764s | 0.758s |

结论：

- **纯 RTT 不会改变两种模式的相对性能**：`inflight=1` 时每个 URB 都要等一次
  RTT，整笔和分块都躲不掉；50ms 双向延迟下两者只差 0.5%。
- 带宽受限 + 设备消费慢时，流水线理论上能把“payload 到达”和“设备消费”
  重叠起来（上表最后一行理论上应能快 15%–25%），但这个测试环境里最多只测到
  约 4%（1mbit + 8ms out-delay），远低于理论值。说明设备侧经 FunctionFS/
  dummy_hcd 的缓冲后，设备实际开始消费的时间并不完全受这里的分块提交时机
  控制。**流水线的重叠收益需要真实 UDC/物理设备验证，不能拿这套测试床的
  数字下结论。**
- 小块（1KB）在本地回环下已经明显更慢，有延迟/限速时每块还要多付一次协议
  开销，更不划算。
