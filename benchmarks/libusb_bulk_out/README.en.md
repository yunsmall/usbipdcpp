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
