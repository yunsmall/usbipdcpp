# e2e 测试

端到端测试按平台分目录：

| 目录 | 平台 | 说明 |
|---|---|---|
| `linux/` | WSL2 / Linux | 启动 mock 服务器 → 本机 usbip 客户端 attach → 验证设备数据面；用法见 `linux/README.md` |
| `windows/` | Windows | 管理员权限下用 usbip-win2 真正导入设备并验证数据面；用法见 `windows/README.md` |
| `libusb/` | WSL2 / Linux | libusb 后端专项 e2e（FunctionFS 设备 + 虚拟 iso 设备），手动运行、不注册 ctest；用法见 `libusb/README.md` |
| `usbredir/` | WSL2 / Linux | usbredir 设备侧等时流 e2e（虚拟 ISO 设备 → QEMU usb-redir → Alpine guest），手动运行、不注册 ctest；用法见 `usbredir/README.md` |
| `raw_gadget/` | WSL2 / Linux | raw-gadget 传输说明；测试脚本仍在 `linux/`，用 `E2E_TRANSPORT=raw-gadget` 跑键盘/管道/鼠标/手柄/CDC/ECM/RNDIS/复合 HID/MSC/MSC 挂载/网络压力，手动运行、不注册 ctest；用法见 `raw_gadget/README.md` |

各套脚本互不依赖：`linux/`、`libusb/` 有 `run_all` 入口，`raw_gadget/`
复用 `linux/` 的脚本，`usbredir/` 是单脚本入口。
