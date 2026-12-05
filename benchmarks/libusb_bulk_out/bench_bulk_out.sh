#!/bin/bash
# bulk OUT 吞吐对比：同一套真实链路（FunctionFS 设备 → libusb_server →
# USB/IP → vhci → libusb 客户端），分别用“整笔 URB 一次提交”和服务端
# 流水线分块（多种块大小）发送同样多的数据，比较有效带宽。
#
# 手动运行（需要 root）：
#   sudo tests/e2e/libusb/bench_bulk_out.sh
# 可调参数：BENCH_BUFFER（单条传输字节数，默认 1MiB）、
#           BENCH_TOTAL（总字节数，默认 256MiB）、BENCH_INFLIGHT（并发数，默认 8）
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# 真实 USB 拓扑（dummy_hcd + FunctionFS + libusb_server + vhci）的启动
# 逻辑只有 e2e 环境脚本维护了一份，这里复用它的 bench 用例
E2E_RUNNER="$SCRIPT_DIR/../../tests/e2e/libusb/run_one.sh"

BUFFER="${BENCH_BUFFER:-1048576}"
TOTAL="${BENCH_TOTAL:-268435456}"
INFLIGHT="${BENCH_INFLIGHT:-8}"

# 标签:服务端分块参数（空 = 不分块，整笔 URB 一个 libusb transfer）
SCENARIOS=(
    "whole:"
    "chunk-1024:--bulk-out-chunk 1024"
    "chunk-16384:--bulk-out-chunk 16384"
    "chunk-65536:--bulk-out-chunk 65536"
)

for entry in "${SCENARIOS[@]}"; do
    label="${entry%%:*}"
    server_args="${entry#*:}"
    echo "=============================================="
    echo "== $label（buffer=$BUFFER total=$TOTAL inflight=$INFLIGHT）"
    BENCH_SERVER_ARGS="$server_args" \
    BENCH_CLIENT_ARGS="--label $label --buffer $BUFFER --total $TOTAL --inflight $INFLIGHT" \
        "$E2E_RUNNER" bench
    # 上一轮是正常退出，但给内核/UDC 一点时间释放端口和 gadget 再跑下一轮
    sleep 1
done
