# Bulk OUT throughput benchmark

Compares the libusb backend's two receive strategies for bulk OUT:

- **whole**: read the entire URB into one contiguous buffer, then submit a single
  `libusb_submit_transfer` (no `--bulk-out-chunk`)
- **pipeline**: the server splits the URB into fixed-size chunks and submits each
  chunk as soon as it is read (`--bulk-out-chunk <bytes>`, the only chunking mode
  left)

The topology matches the e2e suite: FunctionFS device → dummy_hcd → libusb_server
→ USB/IP → vhci → libusb client. The client submits a fixed number of in-flight
transfers asynchronously and reports effective bandwidth after sending the
requested number of bytes.

## Build

```bash
cmake -B build_wsl2 -DUSBIPDCPP_BUILD_BENCHMARKS=ON
cmake --build build_wsl2 -j6 --target libusb_bulk_out_bench
```

## Run (requires root)

```bash
sudo tests/e2e/libusb/run_one.sh bench      # single scenario
sudo benchmarks/libusb_bulk_out/bench_bulk_out.sh   # four scenarios in sequence
```

`bench_bulk_out.sh` environment variables:

| Variable | Default | Meaning |
|---|---|---|
| `BENCH_BUFFER` | 1MiB | bytes per libusb transfer (URB) |
| `BENCH_TOTAL` | 256MiB | total bytes per scenario |
| `BENCH_INFLIGHT` | 8 | concurrent in-flight client transfers |

`run_one.sh bench` takes `BENCH_SERVER_ARGS` (e.g. `"--bulk-out-chunk 16384"`,
empty = whole URB) and `BENCH_CLIENT_ARGS` (e.g.
`"--label x --buffer 262144 --total 33554432"`).

**usbfs memory limit**: WSL's
`/sys/module/usbcore/parameters/usbfs_memory_mb` defaults to 16MB, shared by the
client and server in-flight URBs. Large URBs with several in-flight transfers hit
`LIBUSB_ERROR_NO_MEM` (the device appears to disconnect). Raise it first, e.g.
`echo 128 > .../usbfs_memory_mb`.

## Measured results

Environment: custom WSL2 kernel + dummy_hcd, 2026-12-05, high-speed bulk,
inflight=8.

64MiB / 1MiB URB:

| Scenario | MB/s |
|---|---|
| whole | 3.07 |
| chunk-1024 | 1.87 |
| chunk-16384 | 2.93 |
| chunk-65536 | 3.04 |

32MiB / 256KiB URB:

| Scenario | MB/s |
|---|---|
| whole | 2.98 |
| chunk-1024 | 2.77 |
| chunk-16384 | 2.99 |
| chunk-65536 | 2.99 |

16MiB / 16KiB URB:

| Scenario | MB/s |
|---|---|
| whole | 2.17 |
| chunk-1024 | 2.25 |
| chunk-16384 | 2.11 |
| chunk-65536 | 2.14 |

Conclusions:

- Submitting the whole URB at once is **not slower** than the pipeline; it is
  slightly faster or on par (1MiB URB: 3.07 vs 2.93–3.04 MB/s).
- With chunk sizes ≥16KB the pipeline matches the whole-URB path; 1KB chunks
  turn one URB into over a thousand libusb transfers and are about 7% slower
  at 256KiB URBs and 39% slower at 1MiB URBs.
- Absolute bandwidth is capped by the test device (each FFS read is only
  maxpacket=512 bytes), so these numbers are for comparing the two strategies,
  not the absolute throughput of a real UDC/physical device.

The pipeline mode was kept and bounded mode removed for semantic reasons, not
performance: bounded makes the receiver thread wait for the whole OUT to finish,
breaking USB asynchrony (devices such as J-Link deadlock). See commit `b510953`.

## Latency / bandwidth / slow-device scenarios

`bench_bulk_out_latency.sh` adds RTT/bandwidth limits on loopback via `tc netem`
and uses the device's `set_out_delay` vendor request (client `--out-delay <ms>`)
to sleep before each 512-byte OUT read, emulating a slow consumer; the client
uses `inflight=1` to mimic BOT queue depth 1. Defaults: 64KiB URBs, 1ms
out-delay (about 0.5MB/s device).

```bash
sudo benchmarks/libusb_bulk_out/bench_bulk_out_latency.sh
# bandwidth limit: BENCH_RATE=2mbit
# slower device:   BENCH_OUT_DELAY_MS=8
```

Measured (2026-12-05, WSL2 dummy_hcd):

| Condition | whole | chunk-16384 |
|---|---|---|
| netem 50ms both ways + out-delay 1ms, 8MiB | 32.72s | 32.56s |
| 2mbit + 5ms + out-delay 1ms, 2MiB | 13.786s | 13.777s |
| 8mbit + 2ms + out-delay 8ms, 512KiB | 8.973s | 8.914s |
| 1mbit + out-delay 8ms, 256KiB | 6.299s | 6.039s |
| 8mbit control (out-delay 0), 512KiB | 0.764s | 0.758s |

Conclusions:

- **Pure RTT does not change the relative performance**: with `inflight=1` every
  URB pays one RTT in both modes; at 50ms each way they differ by 0.5% only.
- With limited bandwidth and a slow device, the pipeline should theoretically
  overlap payload arrival with device consumption (the last row above should be
  15–25% faster), but this testbed shows at most about 4% (1mbit + 8ms delay),
  far below theory. FunctionFS/dummy_hcd buffering means device consumption does
  not start exactly when a chunk is submitted. **The overlap benefit needs
  validation on a real UDC/physical device; do not draw conclusions from this
  testbed.**
- Small chunks (1KB) are already clearly slower on loopback and pay even more
  per-chunk protocol overhead under latency/rate limits.
