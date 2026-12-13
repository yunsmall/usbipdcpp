# raw-gadget 真机 e2e

把 `usbipdcpp` 的虚拟设备通过 Linux raw-gadget 直接呈现到本机 UDC 上，
验证"查询端点 → 创建设备 → 枚举 → 数据面"整条链路。

不注册进 ctest：需要加载内核模块和 root 权限，属于手动验证。

## 前置条件

- 内核配置 `CONFIG_USB_RAW_GADGET=m`、`CONFIG_USB_DUMMY_HCD=m`
  （WSL 自编译内核已包含）
- `/dev/raw-gadget` 默认为 root 可读写，下面的命令需要 root

```bash
sudo modprobe dummy_hcd
sudo modprobe raw_gadget
ls /sys/class/udc          # 应看到 dummy_udc.0
```

## 编译

```bash
cmake --build build_wsl2 -j6 --target raw_gadget_keyboard raw_gadget_pipe
```

产物在构建目录根目录：`build_wsl2/raw_gadget_keyboard`、`build_wsl2/raw_gadget_pipe`。

## 手动验证（键盘）

```bash
# 参数：--udc UDC 名（默认 dummy_udc.0） --driver UDC 驱动名（默认 dummy_udc）
# --no-demo 只枚举、不注入按键
sudo ./build_wsl2/raw_gadget_keyboard --udc dummy_udc.0
```

程序先 `query_endpoints()` 查 UDC 端点，再用 `EndpointPool` 选中中断 IN
端点（dummy_hcd 上是 `ep5in-int`，地址 0x85），把键盘枚举到本机总线，
之后每 500ms 按下/释放一次 `a` 键。`Ctrl+C` / `SIGTERM` 退出并移除设备。

另开一个终端：

```bash
# 1. 设备已枚举（ID 为程序里的 1234:5679）
lsusb | grep 1234:5679

# 2. 按键事件：先按 by-path 找设备节点（eventX 编号不可靠）
ls /dev/input/by-path/
sudo evtest /dev/input/by-path/<键盘设备的 event 节点>
# 应持续看到 EVENT_KEY ... KEY_A 的按下/释放
```

程序退出后设备从总线上消失：

```bash
lsusb | grep 1234:5679   # 无输出
```

## 自动化 e2e

键盘、管道、鼠标、手柄、CDC ACM、ECM、RNDIS、复合 HID、MSC 和网络压力
已经接入 `tests/e2e/linux` 的传输参数化，直接复用同一批验证脚本：

```bash
sudo E2E_TRANSPORT=raw-gadget HID_EVENTS=1 bash tests/e2e/linux/test_keyboard.sh
sudo E2E_TRANSPORT=raw-gadget bash tests/e2e/linux/test_pipe.sh
sudo E2E_TRANSPORT=raw-gadget bash tests/e2e/linux/test_msc.sh
```

说明见 `tests/e2e/linux/README.md` 的 "raw-gadget 传输" 一节。默认的
`E2E_TRANSPORT=usbip` 行为不变。

## 排查

- `打开 /dev/raw-gadget 失败`：模块没加载或没用 root 运行。
- `USB_RAW_IOCTL_RUN 失败（UDC ... 不存在或被占用）`：`/sys/class/udc`
  里没有这个 UDC，或已有其他 gadget 绑定。
- `UDC ... 上没有能承载端点 0x.. 的端点`：设备用的是 UDC 不支持的固定
  编号。必须先 `query_endpoints()` 查端点，用返回的地址创建设备；示例
  已经这么做。
- 等时（ISO）端点不支持：raw-gadget 无法表达等时包描述符，dummy_hcd
  本身也不提供 ISO 端点。
