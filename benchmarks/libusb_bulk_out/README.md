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
