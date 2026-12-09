# usbredir 等时传输 QEMU e2e

这套流程验证 usbredir 设备侧的 **ISO 流**：虚拟 ISO 设备 → usbredir(TCP) →
QEMU `usb-redir` → QEMU xHCI → Alpine guest → 静态 usbfs 客户端。手动运行，
不注册进 ctest。

## 链路

```
e2e_qemu_iso_device（本项目的虚拟 ISO 设备，监听 127.0.0.1:<port>）
  └─ usbredir → QEMU -device usb-redir,chardev=socket,...
       └─ qemu-xhci → Alpine live（guest）
            └─ /mnt/iso_client（静态 usbfs 程序）
```

- 设备：`1209:0001`，厂商类接口，ISO IN `0x81` / ISO OUT `0x02`，mps 64。
- IN：设备侧每包填 `{seq, seq ^ magic, ...}`，客户端校验内容和序号递增。
- OUT：客户端发 16 个单包 URB，设备侧按 QEMU 给的 `pkts_per_urb` 攒成 URB 后
  逐包校验；客户端再发厂商控制请求 `0xF1` 读回设备统计，确认包确实到达。
- 首次 IN URB 可能收到 0 字节成功包（QEMU 60ms 缓冲未填满，等时 underrun），
  客户端按协议跳过，不计为失败。

## 前置条件

- WSL 里安装 `qemu-system-x86_64`、`xorriso`、`cc`（都已在当前环境验证）。
- QEMU 镜像：`tmp/alpine-virt-3.25.0-x86_64.iso`（路径可用 `--iso` 覆盖）。
- 先编译设备端：`cmake --build build_wsl2 --target e2e_qemu_iso_device -j6`。

## 运行

```bash
cd <项目根目录>
python3 tests/e2e/usbredir/run_qemu_iso.py
# 可选：--build-dir <目录>  --iso <Alpine ISO>  --timeout <秒>
```

成功输出 `QEMU ISO e2e passed`，QEMU 串口日志在 `tmp/qemu_iso_e2e/qemu.log`。

## 说明

- 客户端用 usbfs ioctl 直接提交 ISO URB，不依赖 libusb/udev，Alpine 里不需要装包；
  静态链接后通过第二张 CD-ROM 挂到 `/mnt` 运行。
- guest 的 ISO IN/OUT 主循环每次提交单包 URB，另外单独提交一个 4 包 OUT URB
  验证多包映射。实测 QEMU 8.2 xHCI 会逐包送到设备侧（统计增量为 10，含此前
  缓冲的 6 包）；设备侧多包 URB 组包和逐包状态由 `test_usbredir` 覆盖。
- 设备端手动装配（`UsbDevice::make` + `bind_interface`）必须先调用
  `assign_interface_numbers()` 并检查 `setup_interface_handlers()` 的返回值，
  否则三个接口的 `bInterfaceNumber` 全是 0，guest 只能 claim 到接口 0。
- 脚本只检查退出码和 `QEMU_ISO_E2E_OK` 标记；设备端 OUT 包校验失败时会打印
  到 stderr 并反映在厂商统计的 `out_errors` 里。
