#!/usr/bin/env bash
# pipe 端到端：设备枚举 + 周期传输活动（mock_pipe/raw_gadget_pipe 每 2 秒写
# 一条计数消息到 IN 通道；vendor 类设备主机无标准驱动，没有 /dev 节点，
# 验证枚举状态与设备侧传输日志）。
# 传输由 E2E_TRANSPORT 选择：usbip（默认）或 raw-gadget（需要 root）。
set -e
source "$(dirname "$0")/common.sh"

setup_workdir pipe
echo "== pipe: 启动设备（传输 $E2E_TRANSPORT）+ 连接"
start_device pipe || { report pipe; exit 1; }
attach_device 1-1

if [ "$E2E_TRANSPORT" = "usbip" ]; then
    # 等 attach 成功（usbip port 显示导入）
    sleep 1
    PORTS=$(sudo usbip port 2>/dev/null || true)
    assert "设备已导入" grep -q "1-1 -> usbip://$HOST_IP:$PORT/1-1" <<<"$PORTS"
else
    echo "  [SKIP] raw-gadget 模式没有 usbip port；设备已在本机总线枚举"
    # raw-gadget 的设备启动返回时主机侧枚举可能还没完成，等 usbfs 节点出现
    for _ in $(seq 1 50); do
        lsusb -d 1234:5690 > /dev/null 2>&1 && break
        sleep 0.1
    done
fi

# 实际数据面：python(pyusb) bulk OUT 发一条 → bulk IN 读回显。
# vendor 类主机无驱动，没有 /dev 节点，libusb 直接访问是唯一的数据面验证。
# 临时关掉 set -e：失败也要继续走 stop_device 清理，不能让设备进程残留
set +e
timeout 15 sudo python3 "$E2E_DIR/pipe_test.py" > "$WORK_DIR/pipe_test.out" 2>&1
PIPE_RESULT=$?
set -e
assert "数据面传输正常（OUT 回显 IN 读回）" [ "$PIPE_RESULT" -eq 0 ]

# 设备侧：周期发送线程日志（每 2 秒一条计数消息）
assert "设备日志有周期发送" grep -qE "周期发送|periodic send" "$(device_log pipe)"

stop_device
report pipe
