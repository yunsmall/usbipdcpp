#!/usr/bin/env bash
# 手柄中断 OUT 端到端：走正常系统路径 attach，内核对设备的中断 OUT 端点
# 下发 HID Output 报告（写 /dev/hidraw），服务器侧 GamepadHandler 收到并
# 更新马达强度（示例在强度变化时打日志）。验证的是真实主机驱动链路，
# 不是直接按 USB/IP 线协议发请求。
set -e
source "$(dirname "$0")/common.sh"

setup_workdir gamepad_out
echo "== gamepad_out: 启动服务器（--no-demo）+ attach"
start_server mock_gamepad --no-demo || { report gamepad_out; exit 1; }
attach_device 1-1

# 设备枚举后 hid-generic 会为 HID 接口建 hidraw 节点；按 VID:PID 定位，
# 避免拿到同机其他 HID 设备（hidraw 编号与设备顺序无关）
HIDRAW=""
for _ in $(seq 1 100); do
    HIDRAW=$(grep -l "00001234:00005680" /sys/class/hidraw/hidraw*/device/uevent 2>/dev/null |
        head -1 | cut -d/ -f5)
    [ -n "$HIDRAW" ] && break
    sleep 0.1
done
assert "手柄 hidraw 设备出现（$HIDRAW）" [ -n "$HIDRAW" ]
[ -n "$HIDRAW" ] || { stop_server; report gamepad_out; exit 1; }

# hidraw 写输出报告：首字节是报告号（本设备无 Report ID，写 0），后面
# 才是报告数据 {0x40, 0x80}。内核 usbhid_output_report 会去掉首字节，
# 经中断 OUT 端点把 2 字节报告发给设备。
# 这里不用 evdev 的力反馈（FF）接口：FF 需要内核 hid-pidff 按 PID 规范
# 认出设备才注册，本设备的震动报告是厂商自定义 usage page，内核不知道
# 语义，hidraw write 是用户态下发这种 Output 报告的系统标准通道。
echo "== gamepad_out: 经 hidraw 写输出报告（左 64 / 右 128）"
printf '\000\100\200' | sudo tee "/dev/$HIDRAW" > /dev/null

FOUND=0
for _ in $(seq 1 100); do
    if grep -q "Rumble changed: left=64 right=128" "$LOG_DIR/mock_gamepad.log" 2>/dev/null; then
        FOUND=1
        break
    fi
    sleep 0.1
done
assert "中断 OUT 输出报告被设备接收并更新震动状态" [ "$FOUND" = "1" ]

stop_server
report gamepad_out
