#!/usr/bin/env bash
# e2e 公共函数：mock 服务器启停 / usbip attach-detach / 设备等待 / 断言
# 用法：source common.sh 后调用各函数；脚本需 sudo usbip（vhci 写 /sys 要 root）
set -u

# 构建目录（可被 BUILD_DIR 环境变量覆盖；默认 WSL2 构建）
E2E_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# 平台无关的辅助脚本（net_echo.py 等）放在 tests/e2e/ 顶层，两平台共用
SHARED_DIR="$(cd "$E2E_DIR/.." && pwd)"
PROJECT_DIR="$(cd "$E2E_DIR/../../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$PROJECT_DIR/build_wsl2}"

PORT="${PORT:-53240}"
HOST_IP="${HOST_IP:-127.0.0.1}"
WORK_DIR="${WORK_DIR:-/tmp/usbip_e2e}"
LOG_DIR="${LOG_DIR:-$WORK_DIR/logs}"

# 传输选择：usbip（默认）或 raw-gadget。
# raw-gadget 模式下设备直接枚举到本机 UDC，不经过网络、不需要 usbip attach；
# /dev/raw-gadget 默认只有 root 能打开，整个脚本要用 root 跑。
E2E_TRANSPORT="${E2E_TRANSPORT:-usbip}"
RAW_GADGET_UDC="${RAW_GADGET_UDC:-dummy_udc.0}"
RAW_GADGET_DRIVER="${RAW_GADGET_DRIVER:-dummy_udc}"
RAW_GADGET_PID_FILE=""

PASS_COUNT=0
FAIL_COUNT=0

# 工作目录与日志目录（每个测试独立工作目录防串扰）
setup_workdir() { # setup_workdir <测试名>
    WORK_DIR="/tmp/usbip_e2e/$1"
    LOG_DIR="$WORK_DIR/logs"
    rm -rf "$WORK_DIR"
    mkdir -p "$LOG_DIR"
}

# 断言工具：条件为真记 pass，否则记 fail（脚本最后按 fail 数退出非 0）
assert() { # assert <描述> <命令...>
    local desc="$1"
    shift
    if "$@"; then
        PASS_COUNT=$((PASS_COUNT + 1))
        echo "  [PASS] $desc"
    else
        FAIL_COUNT=$((FAIL_COUNT + 1))
        echo "  [FAIL] $desc"
    fi
}

# 服务器进程管理 ==============================================================
# 注意：pkill -x 按可执行名匹配，进程名超 15 字符会被内核截断（如
# mock_cdc_throttle→mock_cdc_thrott），按端口找 PID 杀最稳（不依赖进程名）

# 杀占用 PORT 的进程（等待优雅退出）。
# 必须 sudo：非 root 时 ss -p 的 pid 列是 "-"，拿不到 pid 杀不掉服务器，
# 残留服务器会占端口导致新服务器起不来、attach 连到旧会话
kill_by_port() {
    local pid
    pid=$(sudo ss -tlnp "sport = :$PORT" 2>/dev/null | grep -oP 'pid=\K[0-9]+' | head -1)
    if [ -n "$pid" ]; then
        sudo kill "$pid" 2>/dev/null
    fi
}

# 等待端口就绪（服务器开始监听）
wait_port_ready() { # wait_port_ready <超时秒>
    local timeout="${1:-10}"
    for _ in $(seq 1 $((timeout * 10))); do
        if ss -tln | grep -q ":$PORT "; then
            return 0
        fi
        sleep 0.1
    done
    return 1
}

# 等待端口释放（服务器优雅退出后端口才可复用，误 attach 旧设备）
wait_port_free() { # wait_port_free <超时秒>
    local timeout="${1:-10}"
    for _ in $(seq 1 $((timeout * 10))); do
        if ! ss -tln | grep -q ":$PORT "; then
            return 0
        fi
        sleep 0.1
    done
    return 1
}

# 启动 mock 服务器：先清旧进程 → setsid 后台（< /dev/null 防 stdin 挂住）→ 等端口
start_server() { # start_server <二进制名> [参数...]
    local bin="$1"
    shift
    detach_all # 清残留 attach（残留会话会让新 attach 失败/连到旧设备）
    kill_by_port
    wait_port_free || {
        echo "FAIL: 端口 $PORT 未释放（旧服务器没杀掉？）"
        return 1
    }
    if [ ! -x "$BUILD_DIR/$bin" ]; then
        echo "FAIL: 找不到 $BUILD_DIR/$bin（先编译？）"
        return 1
    fi
    cd "$WORK_DIR" 2>/dev/null || true
    setsid "$BUILD_DIR/$bin" "$@" < /dev/null > "$LOG_DIR/$bin.log" 2>&1 &
    if ! wait_port_ready; then
        echo "FAIL: $bin 未在端口 $PORT 监听（见 $LOG_DIR/$bin.log）"
        return 1
    fi
    return 0
}

# 停止服务器：先 detach 全部设备（否则会话占用端口不释放），杀进程 + 等端口释放
stop_server() {
    detach_all
    kill_by_port
    wait_port_free || echo "WARN: 端口 $PORT 未释放"
}

# 传输抽象 ====================================================================
# 测试脚本统一调 start_device / attach_device / stop_device，按 E2E_TRANSPORT
# 选具体实现。raw-gadget 模式没有网络和 attach：启动设备就等于把它枚举到
# 本机总线，停止进程就等于拔出。

device_log() { # device_log <设备名>（不带 mock_/raw_gadget_ 前缀）
    case "$E2E_TRANSPORT" in
    usbip) echo "$LOG_DIR/mock_$1.log" ;;
    raw-gadget)
        # raw 模式可能跑 raw_gadget_<kind> 变体，也可能跑 mock_<kind> --transport
        if [ -f "$LOG_DIR/raw_gadget_$1.log" ]; then
            echo "$LOG_DIR/raw_gadget_$1.log"
        else
            echo "$LOG_DIR/raw_gadget_mock_$1.log"
        fi
        ;;
    *) return 1 ;;
    esac
}

start_device() { # start_device <设备名> [参数...]
    local kind="$1"
    shift
    case "$E2E_TRANSPORT" in
    usbip)
        start_server "mock_$kind" "$@"
        ;;
    raw-gadget)
        if [ -x "$BUILD_DIR/raw_gadget_$kind" ]; then
            start_raw_gadget "raw_gadget_$kind" "$@"
        elif [ -x "$BUILD_DIR/mock_$kind" ]; then
            # 新示例用 --transport 复用同一二进制；e2e 不再要求 raw_gadget_* 变体
            start_raw_gadget "mock_$kind" --transport raw-gadget "$@"
        elif [ -x "$BUILD_DIR/$kind" ]; then
            # 没有 mock_ 前缀的示例（multi_interface_hid 等）
            start_raw_gadget "$kind" --transport raw-gadget "$@"
        else
            echo "FAIL: 找不到 $BUILD_DIR/raw_gadget_$kind、mock_$kind 或 $kind"
            return 1
        fi
        ;;
    *)
        echo "FAIL: 未知 E2E_TRANSPORT=$E2E_TRANSPORT（usbip|raw-gadget）"
        return 1
        ;;
    esac
}

attach_device() { # attach_device <busid>
    case "$E2E_TRANSPORT" in
    usbip)
        # sudo：vhci 写 /sys 要 root
        sudo usbip -t "$PORT" attach -r "$HOST_IP" -b "$1"
        ;;
    raw-gadget)
        # 设备启动时已经在本机总线上，等待枚举由测试脚本自己的等待逻辑完成
        :
        ;;
    esac
}

stop_device() {
    case "$E2E_TRANSPORT" in
    usbip) stop_server ;;
    raw-gadget) stop_raw_gadget ;;
    esac
}

# raw-gadget 设备管理 ---------------------------------------------------------

start_raw_gadget() { # start_raw_gadget <二进制名> [参数...]
    local bin="$1"
    shift
    local log="$LOG_DIR/raw_gadget_${bin#raw_gadget_}.log"

    if [ "$(id -u)" -ne 0 ]; then
        echo "FAIL: raw-gadget 模式需要 root（/dev/raw-gadget 默认只有 root 能打开）"
        return 1
    fi
    if [ ! -e /dev/raw-gadget ]; then
        echo "FAIL: /dev/raw-gadget 不存在（modprobe dummy_hcd raw_gadget？）"
        return 1
    fi
    if [ ! -x "$BUILD_DIR/$bin" ]; then
        echo "FAIL: 找不到 $BUILD_DIR/$bin（先编译？）"
        return 1
    fi

    cd "$WORK_DIR" 2>/dev/null || true
    # 记录启动前的块设备集合：raw-gadget 的拔出是异步的（进程退出后内核还要
    # 一会儿才删掉 sdX），stop_raw_gadget 等它恢复到这个基线，避免下一个
    # 测试把残留设备当成"启动前就有"
    RAW_GADGET_BEFORE_DEVS=$(snapshot_block_devices)
    setsid "$BUILD_DIR/$bin" --udc "$RAW_GADGET_UDC" --driver "$RAW_GADGET_DRIVER" "$@" \
        < /dev/null > "$log" 2>&1 &
    RAW_GADGET_PID_FILE="$WORK_DIR/$bin.pid"
    echo $! > "$RAW_GADGET_PID_FILE"

    # 示例在 UDC 绑定成功后打印 "device presented on"
    for _ in $(seq 1 100); do
        if grep -q "device presented on" "$log" 2>/dev/null; then
            return 0
        fi
        if ! kill -0 "$(cat "$RAW_GADGET_PID_FILE")" 2>/dev/null; then
            echo "FAIL: $bin 启动后退出（见 $log）"
            return 1
        fi
        sleep 0.1
    done
    echo "FAIL: $bin 未在 UDC $RAW_GADGET_UDC 上就绪（见 $log）"
    return 1
}

stop_raw_gadget() {
    local pid
    pid=$(cat "$RAW_GADGET_PID_FILE" 2>/dev/null || true)
    if [ -n "$pid" ]; then
        kill -TERM "$pid" 2>/dev/null || sudo kill -TERM "$pid" 2>/dev/null || true
        for _ in $(seq 1 50); do
            if ! kill -0 "$pid" 2>/dev/null; then
                break
            fi
            sleep 0.1
        done
        kill -9 "$pid" 2>/dev/null || true
    fi
    # 等内核把设备从总线上摘干净（sdX 节点消失）再返回
    if [ -n "${RAW_GADGET_BEFORE_DEVS:-}" ]; then
        for _ in $(seq 1 100); do
            if [ "$(snapshot_block_devices)" = "$RAW_GADGET_BEFORE_DEVS" ]; then
                break
            fi
            sleep 0.1
        done
        RAW_GADGET_BEFORE_DEVS=""
    fi
    RAW_GADGET_PID_FILE=""
}

# usbip 客户端 ================================================================

# detach 所有已导入设备（port 列表逐行解析）
detach_all() {
    sudo usbip port 2>/dev/null | grep -oP '^Port \K[0-9]+' | while read -r p; do
        sudo usbip detach -p "$p" 2>/dev/null
    done
    sleep 0.5
}

# 设备等待 ====================================================================

# 等待网络接口出现（ECM 网卡名 enx+MAC）
wait_netdev() { # wait_netdev <超时秒>
    local timeout="${1:-10}"
    for _ in $(seq 1 $((timeout * 10))); do
        local dev
        dev=$(ip -br link | grep -oP 'enx[0-9a-f]+' | head -1)
        if [ -n "$dev" ]; then
            echo "$dev"
            return 0
        fi
        sleep 0.1
    done
    return 1
}

# 等待字符设备出现（串口 /dev/ttyACM* 等）。
# 只认字符设备（-c）：设备 detach 后节点若残留普通文件（tee 误建），
# 按名字匹配会拿到假节点（stty/读写都会诡异失败）
wait_dev() { # wait_dev <路径前缀> <超时秒>
    local prefix="$1"
    local timeout="${2:-10}"
    for _ in $(seq 1 $((timeout * 10))); do
        local dev
        dev=$(ls "$prefix"* 2>/dev/null | while read -r d; do
            [ -c "$d" ] && echo "$d"
        done | head -1)
        if [ -n "$dev" ]; then
            echo "$dev"
            return 0
        fi
        sleep 0.1
    done
    return 1
}

# 等待 /proc/asound/cards 出现 usbip 声卡（UAC）。
# grep -i：声卡名是 "Usbipdcpp ..."（大写 U），大小写敏感匹配会漏
wait_usb_soundcard() { # wait_usb_soundcard <超时秒>
    local timeout="${1:-10}"
    for _ in $(seq 1 $((timeout * 10))); do
        if grep -qi "usbip" /proc/asound/cards 2>/dev/null; then
            cat /proc/asound/cards
            return 0
        fi
        sleep 0.1
    done
    return 1
}

# 块设备（MSC）===============================================================
# 安全规范（见项目 CLAUDE.md）：块设备读写必须分步，attach 后先单独确认新设备
# 是哪个，确认无误后再单独执行读写。禁止一条命令混查设备与写设备——WSL 里
# 还有其他物理硬盘，写错盘符会毁数据。

# 记录当前块设备集合（attach 前后对比用）
snapshot_block_devices() {
    lsblk -n -o NAME | sort
}

# 对比出新增的块设备（单独一步：只查不改）
# 返回新增的 sd 设备名（如 sdb）；无新增返回空
find_new_block_device() { # find_new_block_device <attach前快照>
    local before="$1"
    local after
    after=$(lsblk -n -o NAME | sort)
    comm -13 <(printf '%s\n' "$before") <(printf '%s\n' "$after") | grep -E '^sd' | head -1
}

# 向内核日志写一个唯一标记，返回该标记。dmesg 是环形缓冲，日志量大时会
# 回卷丢弃最旧的行，总行数基本不变，所以“记录行数再取增量”在回卷后会得到
# 空结果；必须用标记定位增量起点。
dmesg_mark() {
    local marker="usbip_e2e_mark_$$_$RANDOM$RANDOM"
    sudo sh -c "echo $marker > /dev/kmsg"
    echo "$marker"
}

# 从 attach 后的 dmesg 增量（标记之后的日志）里提取内核枚举的 sd 设备名
# （与 lsblk 对比互证，双保险：内核说枚举了哪个盘、lsblk 对比出哪个盘，
# 两者必须一致才认）
dmesg_find_new_device() { # dmesg_find_new_device <attach前写入的dmesg标记>
    local marker="$1"
    sudo dmesg | sed -n "/$marker/,\$p" | grep -oP '\[sd[a-z]+\]' | tail -1 | tr -d '[]'
}

# 校验块设备大小与预期一致（写操作前必须过这一关：大小不符说明设备身份可疑，
# 立即中止，绝不写入）。mock_msc 默认 2MiB（4096 块 × 512 字节）
check_block_device_size() { # check_block_device_size <设备名> <期望字节数>
    local dev="$1"
    local expected="$2"
    [ -b "/dev/$dev" ] || return 1
    local size
    size=$(sudo blockdev --getsize64 "/dev/$dev")
    [ "$size" = "$expected" ]
}

# 写操作前的硬性身份校验：sysfs 中 SCSI INQUIRY 的 vendor/model 必须是
# mock_msc 的默认字符串（Usbipdcpp / Usbipdcpp Virtual Device，INQUIRY
# 字段分别截断为 8/16 字节）。大小校验只能说明“是 2MiB 的盘”，再加一道
# 设备自己报告的身份，防止恰好同尺寸的其他块设备被误写。
# 不用 sg_inq：sg3-utils 是可选依赖，缺了也必须守得住写路径。
check_msc_identity() { # check_msc_identity <设备名>
    local dev="$1"
    local sysfs="/sys/block/$dev/device"
    [ -r "$sysfs/vendor" ] || return 1
    [ -r "$sysfs/model" ] || return 1
    grep -q '^Usbipdcp' "$sysfs/vendor" && grep -q '^Usbipdcpp Virtua' "$sysfs/model"
}

# 结果汇总 ====================================================================
report() { # report <测试名>
    echo "=============================================="
    echo "$1: $PASS_COUNT passed, $FAIL_COUNT failed"
    [ "$FAIL_COUNT" -eq 0 ]
}
