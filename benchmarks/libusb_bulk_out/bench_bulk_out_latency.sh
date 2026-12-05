#!/bin/bash
# bulk OUT 在“网络有 RTT + 设备消费慢”条件下的对比：
# 对回环加 netem 延迟模拟局域网 RTT，客户端 inflight=1（类似 usb-storage
# BOT 的队列深度 1），并用设备的 set_out_delay 让每次 512 字节 read 前
# 睡 1ms（消费上限约 0.5MB/s）。这个组合才对分块流水线有利：
# 整笔模式必须等 payload 全部到齐才开始设备传输，流水线能把网络等待
# 和设备消费重叠起来。
#
# 手动运行（需要 root）：
#   sudo benchmarks/libusb_bulk_out/bench_bulk_out_latency.sh
# 可调参数：BENCH_BUFFER（默认 64KiB）、BENCH_TOTAL（默认 8MiB）、
#           BENCH_OUT_DELAY_MS（默认 1ms）、BENCH_DELAYS（netem 单向延迟，默认 "0 10 50"）、
#           BENCH_RATE（netem 带宽限制，如 "2mbit"，空 = 不限速）
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
E2E_RUNNER="$SCRIPT_DIR/../../tests/e2e/libusb/run_one.sh"

BUFFER="${BENCH_BUFFER:-65536}"
TOTAL="${BENCH_TOTAL:-8388608}"
OUT_DELAY_MS="${BENCH_OUT_DELAY_MS:-1}"
DELAYS="${BENCH_DELAYS:-0 10 50}"
# 带宽限制（如 "2mbit"）：只有 payload 到达速度慢于设备消费速度时，
# 流水线把“网络接收”和“设备消费”重叠起来才有吞吐收益；纯 RTT 不会
# 摊薄单笔 URB 的网络等待（每个 URB 都要等一次），两种模式一样。
RATE="${BENCH_RATE:-}"

if [ "$(id -u)" -ne 0 ]; then
    echo "需要 root 运行（netem 与 usbip attach）" >&2
    exit 1
fi
command -v tc >/dev/null 2>&1 || {
    echo "找不到 tc（iproute2）" >&2
    exit 1
}

clear_netem() {
    tc qdisc del dev lo root 2>/dev/null || true
}
trap clear_netem EXIT

SCENARIOS=(
    "whole:"
    "chunk-16384:--bulk-out-chunk 16384"
)

for delay in $DELAYS; do
    clear_netem
    if [ "$delay" != "0" ] || [ -n "$RATE" ]; then
        # lo 上双向各延迟 delay ms，单笔 URB 的 RTT 约为 2*delay；
        # RATE 非空时限制回环带宽，让 payload 到达时间与设备消费可比
        netem_args=()
        [ "$delay" != "0" ] && netem_args+=(delay "${delay}ms")
        [ -n "$RATE" ] && netem_args+=(rate "$RATE")
        tc qdisc add dev lo root netem "${netem_args[@]}"
    fi
    for entry in "${SCENARIOS[@]}"; do
        label="delay-${delay}ms-${entry%%:*}"
        server_args="${entry#*:}"
        echo "=============================================="
        echo "== $label（buffer=$BUFFER total=$TOTAL inflight=1 out-delay=${OUT_DELAY_MS}ms）"
        BENCH_SERVER_ARGS="$server_args" \
        BENCH_CLIENT_ARGS="--label $label --buffer $BUFFER --total $TOTAL --inflight 1 --out-delay $OUT_DELAY_MS" \
            "$E2E_RUNNER" bench
        sleep 1
    done
done
