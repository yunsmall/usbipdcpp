# usbipdcpp

**完整的用户态 C++ USB 设备栈** —— 建模 USB 设备，由库处理标准/类请求，
再通过 USB/IP、usbredir、Linux raw-gadget、MCU DCD 或进程内回环导出。

| 🧠 设备侧 | 🔌 传输 | 🧪 现成设备 | 🖥️ 物理设备 |
|---|---|---|---|
| EP0、标准请求、描述符、BOS/MS OS、类请求 | USB/IP · usbredir · raw-gadget · DCD · loopback | HID · MSC · CDC ECM/RNDIS · UAC · UVC · webcam | libusb 转发——不需要 root 和内核模块 |

> [English Documentation](README.md)

## ✨ 功能特性

- ✅ **完整的设备侧协议栈**: 描述符、USB 2.0/3.0 标准请求状态机、字符串/BOS/MS OS 描述符与类请求全部由库处理——不依赖内核或 MCU 的 USB 栈
- ✅ **传输无关的设备栈**: 同一套 `UsbDevice` + handler 可运行在任意传输上；换传输不需要改设备代码
- ✅ **多种传输**: USB/IP（Linux vhci / usbip-win2）、usbredir（QEMU / SPICE usb-redir 设备侧）、raw-gadget（Linux 用户态 UDC，直接枚举到本机总线）、DCD（MCU 设备控制器，硬件访问只需实现 `dcd::DcdOps`）、loopback（进程内提交 URB，用于测试/嵌入式）
- ✅ **物理 USB 设备转发**: 通过 libusb 把本机设备以 USB/IP 或 usbredir 导出，导出端不需要 root，也不需要 USB/IP 内核模块（安卓/Termux 可用）
- ✅ **四种 USB 传输类型**（控制、批量、中断、同步）均通过 libusb 后端在 USB/IP 上测试
- ✅ **虚拟设备**: HID（鼠标、键盘、手柄、触摸屏）、MSC（U盘）、CDC ACM（串口）、CDC ECM/RNDIS（网卡）、UVC（摄像头）、UAC（麦克风、扬声器）、webcam（UVC 摄像头 + UAC 麦克风复合设备）—— 无需 libusb
- 📦 **开箱即用的示例**: 每个内置设备在 [`examples/`](examples) 下都有完整可运行的程序——`mock_keyboard`、`mock_mouse`、`absolute_mouse`、`mock_gamepad`、`mock_msc`、`mock_cdc_acm`、`mock_cdc_throttle`、`mock_ecm`、`mock_rndis`、`mock_uvc`、`mock_audio`、`mock_speaker`、`mock_webcam`、`mock_pipe`、`mock_pipe_hid`，以及传输示例 `raw_gadget_keyboard`、`raw_gadget_pipe`、`loopback_keyboard`、`usbredir_pipe`（详见[例子](#例子)）
- 🔌 **热插拔支持**: 自动检测设备插入/拔出（`usbip::LibusbServer`、`usbredir::LibusbServer`）
- 🧩 **可扩展设计**: 提供完善的抽象接口供开发者扩展

欢迎贡献代码！🚀

> 💡 **提示**: 如果这个项目对你有用，请考虑给它一个 ⭐，这能帮助更多人发现它。

---

## 🎬 演示视频

[![Bilibili 演示视频](https://img.shields.io/badge/Bilibili-观看演示视频-00A1D6?logo=bilibili&logoColor=white&style=for-the-badge)](https://www.bilibili.com/video/BV1EuosBkEdW)

> 🎬 视频录制于 2026 年 4 月，部分 API 与功能细节此后已有更新，请以本 README 为准。

---

## 🚀 快速开始

> ⚠️ **版本提示**：本库仍在初期阶段，不同小版本之间 API 可能发生变化（暂不保证严格的语义化版本兼容）。
> 建议在项目中锁定一个具体版本使用（例如开始使用时的最新发布版），升级前先查看提交记录了解改动。

最简单的虚拟键盘设备（完整示例见 `examples/mock_keyboard`）：

```cpp
#include <cstdint>
#include <iostream>
#include <vector>

#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

int main() {
    // 1. 用 KeyboardHandler::make_interface 建 HID 键盘接口描述符模板
    //    （类/子类/协议 + 给定地址的中断 IN 端点）；make_interface 不绑 handler，
    //    绑定须在设备创建后（接口入设备、地址稳定，见下）
    // 2. 从接口列表创建设备——UsbDevice::make 为其余字段提供合理默认
    //    （speed=Full、EP0 按它自动生成等）；先创建设备级 handler 再绑定接口 handler
    auto device = UsbDevice::make("1-1", 0x1234, 0x5679,
                                  {KeyboardHandler::make_interface(0x81)});
    auto device_handler = device->with_device_handler<DeviceHandler>();
    device_handler->bind_interface<KeyboardHandler>(0);
    if (auto ec = device_handler->setup_interface_handlers(); ec) {
        std::cerr << "接口初始化失败: " << ec.message() << std::endl;
        return 1;
    }

    // 3. 启动 USB/IP 服务器（TCP，监听 53240 端口）
    Server server;
    server.add_device(std::move(device));

    asio::ip::tcp::endpoint ep{asio::ip::tcp::v4(), 53240};
    if (auto ec = server.start(ep); ec) {
        std::cerr << "服务器启动失败: " << ec.message() << std::endl;
        return 1;
    }
    // 客户端连接: usbip -t 53240 attach -r <主机> -b 1-1
    // 连接后可在任意线程驱动 KeyboardHandler，
    // 例如 kb->press_key(HIDKey::A) / kb->release_key(HIDKey::A)

    std::cin.get(); // 回车退出
    server.stop();
}
```

设备模型与传输无关：上面的代码通过 USB/IP 导出，而 EP0、标准请求和设备状态
机都在库里，不需要内核或 MCU 的 USB 栈。把 `usbip::Server` 换成
`raw_gadget::Gadget`（本机 UDC）、`usbredir::Server`（QEMU/SPICE）或
`loopback::Connection`（进程内）不需要改任何设备代码。

本库支持两类设备：**虚拟设备**（纯软件，如上所示——见 `examples/mock_keyboard`、`mock_mouse`、`mock_msc` 等）和 **libusb 设备**（通过 USB/IP 共享物理 USB 设备——见 `examples/libusb_server`；或通过 usbredir——见 `examples/usbredir_libusb`）。

---

## 📦 编译安装

### 预编译二进制

每次推送版本 tag 后，各平台的预编译包都会发布到 [Releases](https://github.com/yunsmall/usbipdcpp/releases) 页面。

如果你不想等版本发布就想拿到包，或者想从某个特定提交构建：

1. **Fork** 本仓库
2. 在 fork 仓库的 **Actions** 页签中选择 **"Build packages (manual)"** → **"Run workflow"**
3. 工作流跑完后，下载对应平台的构建产物

> ⚠️ `linux-aarch64` 任务需要 ARM64 runner，GitHub 仅对**公开**仓库免费提供。
> 如果你的 fork 是私有的，该任务会被跳过，其余三个平台仍会正常构建。

### 编译器要求

若使用gcc编译，最低gcc版本为**gcc13**。gcc13 虽然支持 C++23，但
`std::println` 是从 gcc14 才开始支持的，gcc13 下只能用 `std::format`。
为了兼容 gcc13，本库代码统一使用 `std::format`，不用 `std::println`。

### CMake 选项

有多个CMake选项用于控制相应模块是否编译：

| 选项 | 默认值 | 说明 |
|------|--------|------|
| `USBIPDCPP_BUILD_USBIP` | ON | 编译 USB/IP 传输（`usbipdcpp::usbipdcpp`） |
| `USBIPDCPP_BUILD_LOOPBACK` | ON | 编译进程内回环传输 |
| `USBIPDCPP_BUILD_RAW_GADGET` | ON（Linux 且存在 `raw_gadget.h`） | 编译 raw-gadget 传输 |
| `USBIPDCPP_BUILD_DCD` | ON | 编译 MCU 设备控制器（DCD）传输 |
| `USBIPDCPP_BUILD_USBREDIR` | 找到依赖时 ON | 编译 usbredir 设备侧传输（依赖系统 `usbredirparser`，找不到时默认 OFF） |
| `USBIPDCPP_BUILD_LIBUSB_COMPONENTS` | ON | 编译 libusb 设备执行器（传输无关；USB/IP 开启时构建 `usbip_libusb`，usbredir 可用时构建 `usbredir_libusb`） |
| `USBIPDCPP_BUILD_DEVICE` | ON | 编译端点优先设备栈（1.x 选项名 `USBIPDCPP_BUILD_VIRTUAL_DEVICE` 仍作为别名接受） |
| `USBIPDCPP_BUILD_SHARED_LIBS` | ON | 编译为动态库（符合 LGPL 合规要求，推荐）；设为 OFF 编译静态库 |
| `USBIPDCPP_BUILD_EXAMPLES` | ON (顶级项目) | 编译所有示例程序 |
| `USBIPDCPP_BUILD_TESTS` | ON (顶级项目) | 编译测试套件 |
| `USBIPDCPP_BUILD_BENCHMARKS` | OFF | 编译 DCD/设备模型吞吐基准（需要 cxxopts） |
| `USBIPDCPP_USE_PKGCONF_ASIO` | OFF | 改用 pkgconf 查找 asio，而非 CMake 的 `find_package`。asio 只提供 `asio.pc`、没有 CMake config 时必须开启（apt 装的 `libasio-dev`、Termux 的 `libasio` 都是这样）；vcpkg 的 asio 自带 CMake config，无需此项 |

`asio` 只在编译 USB/IP 或 usbredir 时需要。这些关掉后，core、loopback、
raw-gadget、DCD、虚拟设备组件（等时调度器用普通 `std::thread` 驱动，RTOS 应用
可注入自己的定时器驱动）和 libusb 执行器都可以在没有 asio 的环境下编译。

#### 资源受限 / MCU 构建

一行 `-DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON` 启用设备模型运行期零堆配置档：
设备装配、连接建立阶段仍允许分配；主机流量开始后，DCD 驱动的
`DeviceHandler`、各设备类和传输池不再分配堆内存，IN/OUT 队列与 DCD 端点缓冲
全部收敛到固定预算。USB/IP、usbredir、raw-gadget、loopback 及其 URB 桥不在
承诺范围内：raw-gadget 通过 `VirtualDeviceUrbBridge` 到达同一批设备类，桥的
挂起 URB 队列和 raw-gadget 自己的 pending 表/ioctl 缓冲仍使用堆。该配置档面向
MCU/DCD 构建，这些构建不使用上述传输。各预算项的默认值、单独覆盖方式
（CMake 与 ESP-IDF 等非 CMake 构建）以及堆守卫验收方法见
[docs/zero-heap.md](docs/zero-heap.md)。

不启用配置档时各项按需分配；下面两个对象池参数仍可用于约束堆占用：

| 变量 | 默认 | 含义 |
|---|---|---|
| `USBIPDCPP_TRANSFER_POOL_SIZE` | 8 | `GenericTransfer` 对象池槽位数 |
| `USBIPDCPP_MAX_CACHED_TRANSFER_BYTES` | 65536 | 每个槽位保留的最大 payload 容量；更大的缓冲归还时释放 |

常用的运行期配置：`HidVirtualInterfaceHandler::set_max_pending_input_reports`、
`PipeDevice::set_in_fifo_capacity`、`CdcAcmDataInterfaceHandler::set_tx_buffer_capacity`、
`EcmDataInterfaceHandler::set_rx_max_pending`、`RndisDataInterfaceHandler::set_rx_max_buffer`，
以及 `DcdOptions::{in_request_length, max_out_request_length}`。用
`VirtualDeviceUrbBridge::set_iso_scheduler_driver` 注入 RTOS 定时器驱动后，
等时调度器不需要 `std::thread`。

`DcdOptions::max_out_request_length` 默认是 **0**：每个 OUT 端点只挂一个
`max_packet_size` 的请求（最省内存，与 TinyUSB 的保守模式一致）。大帧协议
必须在装配时显式调大：RNDIS/ECM 取 MTU 量级（如 2048），MSC 取块大小或
几 KB。每个非等时 OUT 端点都会占用这么多缓冲，ESP32-S3 这类应用可用堆只有
约 200KB 的平台禁止使用 64KB 级别的默认值。

预编译发布包使用 `USBIPDCPP_BUILD_USBREDIR=OFF` 构建，避免携带未打包的
`libusbredirparser` 运行时依赖；需要 usbredir 时请从源码构建（或安装系统的
usbredir 开发包后自行构建）。

更多选项详见 `CMakeLists.txt`

### 完整编译命令

#### Linux (Ubuntu/Debian) — 不使用 vcpkg

直接通过 apt 安装依赖，无需 vcpkg：

```bash
# 必需（core）
sudo apt install libspdlog-dev

# USB/IP、usbredir 或虚拟设备组件需要
sudo apt install libasio-dev pkg-config

# 如果需要编译示例（默认 USBIPDCPP_BUILD_EXAMPLES=ON）
sudo apt install libcxxopts-dev

# 如果需要编译测试（默认 USBIPDCPP_BUILD_TESTS=ON）
sudo apt install libgtest-dev

# 如果需要 libusb 转发物理设备（默认 USBIPDCPP_BUILD_LIBUSB_COMPONENTS=ON）
sudo apt install libusb-1.0-0-dev

# 如果需要 usbredir 传输（可选）
sudo apt install libusbredirparser-dev

# 可选示例：libevdev_mouse / mock_uvc_ffmpeg（缺依赖时自动跳过）
sudo apt install libevdev-dev libavformat-dev libavcodec-dev libswscale-dev libavutil-dev

# 如果需要 mock_audio 的 --audio 音频文件播放 / mock_speaker 的本机播放（可选，位于 universe 软件源；不装则自动跳过）
sudo apt install libminiaudio-dev

# 编译
# apt 的 libasio-dev 只提供 asio.pc、没有 CMake config，所以要开 USBIPDCPP_USE_PKGCONF_ASIO
cmake -B build -DUSBIPDCPP_USE_PKGCONF_ASIO=ON
cmake --build build
cmake --install build
```

禁用对应功能时可跳过相应的 apt 包和 cmake 选项：
- `-DUSBIPDCPP_BUILD_EXAMPLES=OFF` → 可不装 `libcxxopts-dev`
- `-DUSBIPDCPP_BUILD_TESTS=OFF` → 可不装 `libgtest-dev`
- `-DUSBIPDCPP_BUILD_LIBUSB_COMPONENTS=OFF` → 可不装 `libusb-1.0-0-dev`
- `-DUSBIPDCPP_BUILD_USBIP=OFF -DUSBIPDCPP_BUILD_USBREDIR=OFF -DUSBIPDCPP_BUILD_DEVICE=OFF` → 可不装 `libasio-dev`

如果你的软件源里没有 `libminiaudio-dev`，可以从 [miniaudio](https://miniaudio.app/) 官网
下载 `miniaudio.h` 放到 include 路径——找不到 miniaudio 头文件时
mock_audio 的 `--audio` 选项（`AudioFileSource`）会自动跳过（configure 时有 WARNING），
其他音源不受影响。miniaudio 查找支持两种方式：直接找头文件，找不到走 pkgconf。
stb_vorbis 的布局差异（vcpkg 在 include 根、Termux 在 include/stb/）由源码
`__has_include` 自适应，缺 stb 时仅 OGG 解码不可用（WAV/MP3/FLAC 正常）。

#### Windows — vcpkg

安装 [Visual Studio](https://visualstudio.microsoft.com/)（勾选"使用 C++ 的桌面开发"工作负载）和 [vcpkg](https://github.com/microsoft/vcpkg)。

安装依赖：

```bash
./vcpkg install asio libusb spdlog cxxopts gtest miniaudio
```

配置并编译（不指定生成器，默认使用 Visual Studio 生成器和 MSVC）：

```bash
cmake -B build -DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build --config Release
cmake --install build
```

注意事项：

- Visual Studio 生成器是多配置的：`cmake --build` 和 `ctest` 需要加 `--config Release`（或 Debug）。
- Windows 下依赖库是 DLL，`cmake --install` 会自动把依赖 DLL 拷贝到可执行文件旁。
- 禁用对应功能时可跳过相应的 vcpkg 包：测试 → `gtest`、示例 → `cxxopts`、libusb 组件 → `libusb`、mock_audio 的音频文件播放 / mock_speaker 的本机播放 → `miniaudio`。

#### Termux (Android)

Termux 使用 clang 编译，不受上文 gcc13 版本限制。

安装依赖：

```bash
pkg update
pkg install clang cmake ninja pkg-config libasio libspdlog googletest libusb libc++ libusbredir
```

Termux 仓库中没有 `cxxopts`。如需编译示例，请手动安装（以下以安装到 `$PREFIX/opt/cxxopts` 为例）：

```bash
git clone https://github.com/jarro2783/cxxopts.git
cd cxxopts
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$PREFIX/opt/cxxopts
cmake --build build
cmake --install build
```

配置并编译：

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -GNinja \
    -DUSBIPDCPP_USE_PKGCONF_ASIO=ON \
    -Dcxxopts_DIR=$PREFIX/opt/cxxopts/share/cmake/cxxopts
cmake --build build
cmake --install build --prefix $PREFIX
```

注意事项：

- 必须开启 `-DUSBIPDCPP_USE_PKGCONF_ASIO=ON`：Termux 的 libasio 是 autotools 构建，只提供 `asio.pc`，没有 CMake config。
- 依赖里点名安装 `libc++`：libc++ 的头文件由 `ndk-sysroot` 提供、运行时库（`libc++_shared.so`）由 `libc++` 包提供，仓库升了前者却没带上后者时两者会错位，链接期报 `std::__ndk1::__hash_memory` 未定义。点名安装可让两者保持同一版本。
- 不装 cxxopts 也可以，examples 会被整块跳过（configure 时会有 WARNING）；也可通过 `-DUSBIPDCPP_BUILD_EXAMPLES=OFF -DUSBIPDCPP_BUILD_TESTS=OFF` 只编译库。
- `libevdev_mouse` 和 `mock_uvc_ffmpeg` 依赖的 libevdev / FFmpeg 在 Termux 没有 dev 包，configure 时自动跳过，无需额外选项。
- Termux 仓库没有 miniaudio，mock_audio 的 `--audio` 选项（`AudioFileSource`）与 mock_speaker 的本机播放自动跳过；可手动安装头文件启用。stb 头文件在 Termux 放在 `include/stb/` 子目录（vcpkg 在 include 根目录），源码用 `__has_include` 自适应两种布局。
- 如需编译 termux_libusb_server 示例，添加 `-DUSBIPDCPP_BUILD_EXAMPLE_TERMUX_LIBUSB_SERVER=ON`；运行它需要 `pkg install termux-api`（提供 termux-usb 命令）。usbredir 版本对应 `-DUSBIPDCPP_BUILD_EXAMPLE_TERMUX_USBREDIR=ON`（需要 usbredir 传输）。

#### 使用vcpkg包管理器
请提前装好asio libusb libevdev spdlog等库。
如需编译示例，还需安装 cxxopts：
```bash
./vcpkg install asio libusb libevdev spdlog cxxopts
```
如需编译测试，还需安装 gtest：
```bash
./vcpkg install gtest
```
如需 mock_audio 的音频文件播放（`AudioFileSource`）或 mock_speaker 的本机播放，还需安装 miniaudio：
```bash
./vcpkg install miniaudio
```

```bash
cmake -B build \
-DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build
cmake --install build
```

#### 使用conan作为包管理器：
```bash
conan install . --build=missing -s build_type=Release
cmake --preset conan-release
cmake --build build/Release
cmake --install build/Release
```

### 运行测试

开启测试编译（顶级项目默认开启）后运行：

```bash
ctest --test-dir build --output-on-failure
```

测试套件覆盖传输无关的 core 与设备栈（协议、描述符、类处理器、通道/调度器）、
loopback 与 raw-gadget 传输、usbredir 设备侧以及 libusb 后端。USB/IP 网络
测试套件额外覆盖：

- 服务器重启循环（`start` → `stop` → `start`），包括 100 轮循环和 stop 与连接并发竞争
- 客户端在各个协议阶段的断连：空闲期（未发数据）、请求收到一半、垃圾数据、import 后立即断连、URB 传输中断连——优雅断开（FIN）和异常断开（RST）两种方式
- 设备生命周期：反复 import/释放、多客户端抢占同一设备、import 不存在的设备

### 性能基准

编译设备端吞吐基准（需要 cxxopts）：

```bash
cmake -B build -DUSBIPDCPP_BUILD_BENCHMARKS=ON
cmake --build build --target bench_transfer bench_pipe bench_cdc bench_ecm bench_rndis \
    bench_msc bench_hid bench_uac bench_uvc
```

所有基准都在进程内用 `MockDcd` 模拟设备控制器，由 `DcdBackend` 直接驱动
`DeviceHandler` 和设备类，不经过 USB/IP、libusb 或内核 vhci；测的是 MCU 上
设备端数据路径（DCD → DeviceHandler → 设备类）的处理吞吐。

- `bench_transfer`：专门的 benchmark handler，提供 control/bulk/interrupt/iso
  四种传输，用 `--transfer bulk|interrupt|iso|control|all` 选择
- `bench_pipe` / `bench_cdc` / `bench_ecm` / `bench_rndis` / `bench_msc` /
  `bench_hid` / `bench_uac` / `bench_uvc`：具体设备类（MSC/UAC/UVC 用内存
  后端或测试源，不落盘）

示例：

```bash
./build/bench_transfer --transfer bulk --both --chunk 16384 --seconds 3
./build/bench_cdc --in --chunk 4096 --seconds 3
```

零堆构建（`USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON`）下测的是固定容量分支。

### Python 绑定

Python 绑定使用 pybind11，需要先安装 `pybind11`（vcpkg 或 pip 均可）。
绑定目前只暴露 USB/IP 服务器 API 和虚拟设备处理器，其他传输仅提供 C++ 接口。

**编译：**
```bash
cmake -B build -DUSBIPDCPP_BUILD_PYTHON_BINDINGS=ON
cmake --build build
```

编译后设置 PYTHONPATH 并测试：
```bash
# Windows
set PYTHONPATH=build/python_package
python examples/python/test_absolute_mouse.py
# Linux/macOS
export PYTHONPATH=build/python_package
python examples/python/test_absolute_mouse.py
```

**依赖：**
- pybind11（vcpkg 安装：`./vcpkg install pybind11`，或 pip：`pip install pybind11`）
- 可选，用于生成 `.pyi` 存根文件：`pip install pybind11-stubgen`

**注意事项：**
- 绑定的是 设备栈：`device.set_device_handler(handler)` 把 `DeviceHandler` 接到 URB 桥
- HID 处理器继承时实现 `fill_report(max_length) -> bytes` 生成输入报告，状态变化后调用 `mark_dirty()` 唤醒中断 IN
- `on_control()` 返回 `None` 表示 STALL、`True` 表示 ACK、`bytes` 表示 IN 数据；需要延迟应答时返回 `ControlResult.deferred()` 并稍后调用 `notify_control_ready()`
- Python 可继承 `HidVirtualInterfaceHandler` 实现自定义 HID 设备（参考 `examples/python/flip_left_button.py`）
- `start()` 和 `stop()` 会释放 Python GIL，可在主线程安全调用
- Python 可调用 `Session.immediately_stop()`；正常情况下该接口仅供服务器停止流程内部使用

### Python 绑定开发状态 🚧

Python 绑定正在**积极开发中**，可能存在 bug 或崩溃问题。

如果你遇到报错：

1. **提 issue**，附上完整的 Python 回溯（traceback）
2. **获取 C++ 堆栈**：在 CLion 中调试原生应用程序
   - Run → Edit Configurations → Add New → **Native Application**
   - Target：选择 `usbipdcpp_python`
   - Executable：选择 `python.exe` 路径
   - Program arguments：目标脚本路径（如 `examples/python/flip_left_button.py`）
   - Working directory：项目根目录
   
   CLion 会在崩溃时断住，显示完整的 C++ 调用栈。

3. 请提供：
   - Python 版本和操作系统
   - 使用的构建配置
   - 完整的错误输出（Python 回溯 + C++ 堆栈）
   - 最小可复现代码

---

## 🧩 使用

```cmake
find_package(usbipdcpp CONFIG REQUIRED COMPONENTS device)
target_link_libraries(main PRIVATE usbipdcpp::device usbipdcpp::usbipdcpp)

# 物理设备走 USB/IP（LibusbServer）
find_package(usbipdcpp CONFIG REQUIRED COMPONENTS usbip_libusb)
target_link_libraries(main PRIVATE usbipdcpp::usbipdcpp usbipdcpp::usbip_libusb)

# 物理设备走 usbredir（LibusbServer，QEMU/SPICE）
find_package(usbipdcpp CONFIG REQUIRED COMPONENTS usbredir_libusb)
target_link_libraries(main PRIVATE usbipdcpp::usbredir_libusb)
```

库按依赖方向拆分：`usbipdcpp::core`（设备模型与传输契约，不依赖 asio）、
`usbipdcpp::usbipdcpp`（USB/IP 传输，依赖 core）、`usbipdcpp::device`
（纯软件设备，只依赖 core）、`usbipdcpp::libusb`（传输无关的 libusb 执行器：
`LibusbUrbExecutor` 和物理设备工厂 `make_host_device`，
只依赖 core + libusb）、`usbipdcpp::usbip_libusb`（USB/IP 自带的
`LibusbServer`，依赖 USB/IP + 执行器）和 `usbipdcpp::usbredir_libusb`
（usbredir 自带的 `LibusbServer`，依赖 usbredir + 执行器）。另有可选传输：
`usbipdcpp::loopback`（进程内提交 URB）、`usbipdcpp::raw_gadget`（Linux 用户态
UDC）、`usbipdcpp::dcd`（MCU 设备控制器，硬件访问由集成方实现
`dcd::DcdOps`）和 `usbipdcpp::usbredir`（SPICE / QEMU usb-redir 的设备侧，依赖系统
`usbredirparser`，找不到时默认不构建）。虚拟设备程序链接
`usbipdcpp::device` 和实际用到的传输。

头文件按同样的方式拆分：`usbipdcpp/usbipdcpp_core.h` 传输无关，
`usbipdcpp/usbipdcpp_device.h` 增加端点优先设备栈，`usbipdcpp/usbipdcpp_usbip.h`
增加 USB/IP 服务器，`usbipdcpp/usbipdcpp_libusb.h` 增加传输无关的 libusb
执行器（`make_host_device`、`LibusbUrbExecutor`）。`transport/usbip/LibusbServer.h`
属于 `usbip_libusb`，`transport/usbredir/LibusbServer.h` 属于
`usbredir_libusb`。各传输的头文件位于 `usbipdcpp/transport/<传输>/`。

### 🌐 传输

| 传输 | 设备出现在哪里 | 平台 | 入口 | 额外依赖 |
|------|----------------|------|------|----------|
| USB/IP | 远端主机通过 `vhci_hcd` / usbip-win2 导入 | 全部 | `usbip::Server`（虚拟）/ `usbip::LibusbServer`（物理） | asio |
| usbredir | QEMU `-device usb-redir` / SPICE 里的 guest | 全部 | `usbredir::Server`（虚拟）/ `usbredir::LibusbServer`（物理） | asio + usbredirparser |
| raw-gadget | 本机总线，作为一个物理 USB 设备 | Linux | `raw_gadget::Gadget`（配合 `query_endpoints()`） | Linux 内核 UAPI 头（`linux/usb/raw_gadget.h`） |
| DCD | 本机总线，作为一个物理 USB 设备 | MCU | `dcd::DcdBackend` + 自己实现的 `dcd::DcdOps` | 无（厂商 DCD SDK） |
| loopback | 不出现——URB 在进程内直接提交 | 全部 | `loopback::Connection` | 无 |

设备代码在五种传输下完全相同，只有会话/生命周期 API 不同。raw-gadget 要求
调用方先用 `query_endpoints()` 查端点、用返回的地址创建设备；DCD 由集成方在
自己的 USB 任务里循环调用 `poll()`，中断里只投递事件；loopback 没有
连接概念（`start()` 即接入，`stop()` 即断开）。等时端点同样不需要改设备代码：
DCD 每帧提交一个包，节拍由控制器 SOF 驱动；USB/IP、usbredir 和 loopback 由
设备栈的软件节拍器模拟帧节奏（传输层会自动声明，同一个设备可以直接换后端）。
软件节拍器本身是被动调度：由 `IsoSchedulerDriver` 决定何时调用 `poll()`。
PC 上默认用内置的 `std::thread` 驱动；RTOS 应用可以调用
`VirtualDeviceUrbBridge::set_iso_scheduler_driver` 传入自己的定时器/任务驱动，
完全不用 `std::thread`。

#### DCD 中断 → USB 任务唤醒

`dcd::DcdBackend` 不含线程：`start()`/`stop()`/`poll()` 必须在同一个 USB 任务里
串行调用，控制器中断只调用 `post_*`。`DcdOptions` 里的两个可选钩子负责
把任务从睡眠中叫醒：

- `notify_from_isr(context)`：`post_*` 把事件写进队列后调用（队列溢出也会调用），
  运行在中断上下文，必须 ISR 安全（禁止阻塞、禁止分配）。FreeRTOS 下用
  `xSemaphoreGiveFromISR` / `vTaskNotifyGiveFromISR`。
- `notify_task(context)`：设备模型完成消息到达时调用。它可能在提交完成消息的
  任务/线程里运行，所以这里用普通（非 ISR）的 `xSemaphoreGive` /
  `vTaskNotifyGive`。

`poll()` 返回本次是否至少处理了一条事件或完成消息；`has_pending_work()` 用来
在睡眠前判断是否还有积压。两个钩子共用 `notify_context`。典型循环：

```cpp
while (!gadget.stop_requested()) {
    if (!gadget.has_pending_work()) {
        wait_for_notify();
    }
    while (gadget.poll()) {
    }
}
```

二值信号量/任务通知会锁存唤醒，因此 `has_pending_work()` 返回 false 之后、
真正睡眠之前到达的事件不会丢。

### 🧩 扩展功能

实现自定义设备完整指南（含两种实现方法与完整代码示例）见 [docs/custom-device.md](docs/custom-device.md)。

MCU / DCD 的运行期零堆分配配置与验收方法见 [docs/zero-heap.md](docs/zero-heap.md)。

实现自定义 USB 设备：

1. 使用 `usbipdcpp::UsbDevice` 定义设备描述符
2. 创建设备级 `DeviceHandler`（标准请求、描述符、配置状态），并把接口
   handler 绑定到它
3. 使用 `VirtualInterfaceHandler` 处理接口操作，同时实现接口内的端点的逻辑

接口定义建议用各 handler 的 `make_interface` 工厂——它创建的接口与 handler 内部
预期的端点结构一致（手写 `UsbInterface` 可能和接口 handler 的硬编码假设不符）。
工厂只返回描述符模板、不绑定 handler：接口 handler 构造持接口引用，须在设备级
handler 创建后（接口入 `device->interfaces`、地址稳定）用
`device_handler->bind_interface<T>(index, ...)` 绑定。
`UsbDevice` 本身则完全可以手动构造，方便更灵活的配置。

`DeviceHandler` 已经实现标准请求，简单设备只需要写接口 handler，没有单独的
“简单设备”类。

> **注意**：`VirtualInterfaceHandler::on_connection()` / `on_disconnection()`
> 是会话级钩子。前者启动 worker/定时器，后者停止它们；`on_disconnection()`
> 返回后接口不得再调用 `notify_in_ready()` / `notify_out_ready()`，也不得
> 访问传输层提供的缓冲。

### 🔤 自定义 USB 字符串

在把设备导出给服务器**之前**（`setup_interface_handlers()` 之前）调用 `change_string_*`
修改设备字符串：

**设备级字符串**（通过 `DeviceHandler`）：
```cpp
device_handler->change_string_manufacturer(L"我的公司");
device_handler->change_string_product(L"我的 USB 设备");
device_handler->change_string_serial(L"1234567890");
device_handler->change_string_configuration(L"我的配置");
```

**接口字符串**（iInterface）：保存在 `UsbInterface::interface_string` 里，由
`setup_interface_handlers()` 登记进设备字符串池；同名的接口共用一个字符串索引
（UVC 的 VC/VS 必须保持同名，不一致时装配返回 `INVALID_ARG`），空串表示没有接口名。
内置 handler 的工厂会填好默认名字，不用继承 handler，直接改接口模型或在
`VirtualDeviceBuilder` 上指定即可：
```cpp
interfaces[0].interface_string = L"我的 HID 接口";

auto result = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                      .add<KeyboardHandler>(0x81)
                      .set_interface_string(0, L"我的 HID 接口")
                      .build();
```
接口自己的额外字符串（如 MAC 地址）在 `on_setup_interface_handlers()` 里用
`get_string_pool()` 分配。设备级的 `change_string_*` 方法最终调用设备内部的
`StringPool`，若字符串索引无效会抛异常。

---

## 🔌 物理 USB 设备转发（libusb）

除了虚拟设备，本库也能把**本机真实插入的 USB 设备**导出出去。libusb 后端是
设备模型的主机侧对应物：它不自己生成描述符和类响应，而是打开真实设备、
声明接口，把每条 URB 原样转发给它。客户端看到的是真实设备（VID/PID/描述符/
序列号），使用方式与本地插入完全一致。

与内核的 USB/IP 服务器（`usbip_host` / `vhci_hcd`）不同，这套实现完全运行在
用户态：导出端不需要任何 USB/IP 内核模块，Linux 下只需要给 `/dev/bus/usb`
配 udev 规则（或把用户加入 `plugdev` 组），**不需要 root**。这也正是它能在
安卓上工作的原因——安卓没有 USB/IP 内核模块，走 termux-usb 的 fd 路径即可。

它接入同一个 `Server`，因此物理设备和虚拟设备可以共用同一个监听端口和
设备表。

### 🚀 最小示例

```cpp
#include <asio.hpp>
#include <libusb-1.0/libusb.h>

#include "usbipdcpp/transport/usbip/LibusbServer.h"

using namespace usbipdcpp;
using namespace usbipdcpp::usbip;

int main() {
    libusb_init(nullptr);

    LibusbServerConfig config;
    config.auto_bind_hotplug = true; // 运行期间插入的设备自动绑定
    LibusbServer server(config);

    asio::ip::tcp::endpoint ep{asio::ip::tcp::v4(), 53240};
    if (auto ec = server.start(ep); ec) {
        return 1;
    }

    server.bind_existing_devices();   // 导出当前已插入的所有设备
    // 或者按 busid 只绑定一个：
    // auto dev = LibusbServer::find_by_busid("1-2");
    // if (dev) server.bind_host_device(dev); // 接管该引用的所有权

    // 客户端：usbip -t 53240 attach -r <本机> -b 1-2
    std::cin.get();
    server.stop();
    libusb_exit(nullptr);
}
```

`examples/libusb_server` 是现成的交互式程序：`l` 列出主机设备、`d` 显示已绑定
设备、`b <busid>` / `u <busid>` 绑定/解绑、`s` 查看会话数、`q` 停止服务器；
`--daemon` 启动时绑定全部设备并等待 SIGINT/SIGTERM。

### ⚙️ 行为说明

- **延迟打开**：`bind_host_device()` 只读描述符并把设备加入可用列表；客户端
  import 时才真正打开设备、声明接口。描述符读取失败在绑定阶段报告，
  接口声明失败在导入阶段报告。
- **热插拔**：`config.auto_bind_hotplug = true` 时，服务器运行期间插入的设备
  会自动绑定。不支持热插拔的平台（如无 root 的 Android）必须在 `start()`
  之前调用 `set_hotplug_enabled(false)`。
- **过滤**：`config.skip_hub` 跳过 hub（默认开启）；
  `config.device_bind_filter(libusb_device*, 描述符)` 可按 VID/PID/类自定义
  排除规则（返回 true 表示跳过）。两者对热插拔和 `bind_existing_devices()`
  同时生效。
- **解绑/清理**：`unbind_host_device()`、`unbind_host_device_by_fd()` 和设备移除路径会调用执行器的幂等 `dispose_host_resources()`：释放已声明接口、重新挂回内核驱动、关闭句柄并释放 `libusb_device` 引用；`stop()` 对所有已绑定设备做同样处理，把设备还给主机。fd 模式下调用方传入的 fd 不会被关闭。正常会话的 `stop()` 只释放会话资源，保留设备供重连。
- **移除**：`try_remove_dead_device(busid)` 清理已经消失的设备（使用中则先停止
  会话）；系统通知设备拔出时可用 `notify_device_removed(busid)`。
  `UrbExecutor::is_device_removed()` 会把设备标记为永久移除。

### 🔀 物理设备与虚拟设备混用

`LibusbServer::get_server()` 返回内部的 `Server`，直接把虚拟设备加进去：

```cpp
server.get_server().add_device(virtual_device);
```

两类设备就都能在同一个 TCP 端口上被导入。注意 busid 必须唯一：客户端按
busid attach，虚拟设备默认的 busid（常见 `"1-1"`）可能和真实设备的总线路径
冲突，混用前给虚拟设备指定一个不冲突的 busid。

### 🔀 物理设备走其他传输

`usbredir::LibusbServer` 内部组合了 libusb 执行器、事件循环和 usbredir 传输：

```cpp
libusb_init(nullptr);
usbipdcpp::usbredir::LibusbServer server;
server.set_device_removed_callback([] { /* 设备拔出 */ });

usbipdcpp::libusb::HostDeviceError err;
if (!server.set_device_by_busid("1-2", err)) { /* err: 无效/描述符/配置... */ }
if (auto ec = server.start({asio::ip::tcp::v4(), 4000}); ec) { /* 绑定失败 */ }

// ... 运行 ...
server.stop();
libusb_exit(nullptr);
```

Android / Termux 用 `set_device_by_fd(fd)`。拔出时会先发 `device_disconnect`
再关闭（只有对端声明 ack 能力才等）；没有 hotplug 时靠下一次 `NO_DEVICE`
发现。等时传输、bulk receiving、bulk streams 和设备过滤不支持，会回错误。

接自定义传输时，用 `make_host_device()` 构建模型、调用方自己跑
`libusb_handle_events`，再把设备交给 `raw_gadget::Gadget`、
`loopback::Connection` 或 `usbredir::Server`。`find_by_busid()` 只是本机选择
设备用的，usbredir 本身没有 busid。示例见 `examples/usbredir_libusb`。

### 🖥️ 各平台说明

- **Linux / macOS**：安装 libusb 开发包；Linux 还需要 `/dev/bus/usb/...` 的
  读写权限（通常配一条 udev 规则，测试时可直接用 root）。
- **Windows**：设备需要先装 WinUSB 驱动（如 Zadig）libusb 才能打开，见
  [平台说明](#平台说明)。在 Windows 上转发物理设备通常更推荐
  [usbipd-win](https://github.com/dorssel/usbipd-win)；本库在 Windows 上的
  强项是虚拟设备。
- **Android / Termux**：用 fd 接口
  `bind_host_device_with_wrapped_fd(fd)`（fd 由 `termux-usb` 提供），并关闭
  热插拔。参考 `examples/termux_libusb_server`。
- **等时传输**：`LibusbServerConfig::device_handler_config` 选择传输失败策略；
  默认任何 `libusb_submit_transfer` 失败都断开会话（与 Linux stub 驱动的悲观
  处理一致）。偶尔在 ISO 提交上失败的设备（部分 Android 设备）可以换成更
  宽松的策略。

---

## 例子

第 1–22 个示例通过 USB/IP 导出设备；第 23–28 个示例用同一套设备模型演示
raw-gadget、loopback、usbredir 传输。

### 🧪 虚拟设备与 libusb（USB/IP）

**1. libevdev_mouse**

   使用libevdev库，在支持evdev的系统上，通过读取`/dev/input/event*`，模拟一个usbip的鼠标，实现转发本地的鼠标信号
**2. mock_mouse**

   基于 `RelativeMouseHandler` 的相对鼠标示例。默认每秒切换左键状态，
   加 `--circle` 参数则控制光标绕圈移动。
**3. mock_keyboard**

   一个键盘示例，基于 `KeyboardHandler` 类，内置 Consumer Control（音量、播放暂停等媒体键）。
   每秒模拟按下和释放'A'键。
**4. mock_gamepad**

   一个游戏手柄示例，基于 `GamepadHandler` 类。D-pad 八方向旋转，左摇杆画圆，按钮 0 交替开关。
**5. mock_cdc_acm**

   虚拟串口（CDC ACM）示例，展示 USB Bulk 端点的双向数据传输。
**6. mock_cdc_throttle**

   限流虚拟串口（CDC ACM）示例，演示 **OUT NAK 背压**：固定窗口 `--window-sec` 秒内最多接收
   `--limit-bytes` 字节；额度用完即停止接收（OUT NAK——主机 URB 挂起），窗口结束恢复并排空
   挂起的请求。数据处理器同时统计收到的 `'1'` 字符数，每半个窗口把累计数发回主机
   （`<数字>\n`）。使用：`mock_cdc_throttle -l 64 -w 5`。
**7. multi_devices**

   包含10个虚拟HID设备的示例。展示了如何使用工厂模式创建多个设备。
**8. absolute_mouse**

   绝对坐标鼠标虚拟设备示例，提供完整的鼠标操作API：
   - **屏幕坐标API**：使用像素坐标定位，通过 `set_screen_bounds()` 设置屏幕边界
   - **HID原始坐标API**：使用 `_raw` 后缀的方法直接操作HID坐标（0-32767）
   - **移动函数**：`move(from, to)` 和 `humanized_move(from, to)` 接受起点终点参数
   - **拖动功能**：`drag(from, to)` 和 `humanized_drag(from, to)` 按下左键移动
   - **按钮操作**：左键、右键、中键、点击、双击
   
   `set_screen_bounds(x1, y1, x2, y2)` 工作原理：
   - 定义屏幕坐标的有效范围边界，如 `bounds(0, 0, 1920, 1080)` 表示屏幕范围 [0, 1920] × [0, 1080]
   - 屏幕坐标通过线性映射转换为 HID 坐标 [0, 32767]
   - 超出 bounds 的坐标会被 clamp 到边界值
   - 注意：Windows 主机不接受 HID (0, 0)，建议屏幕坐标避开 (x1, y1) 边界
**9. libusb_server**

   转发本机的usb设备，带一个非常简陋的命令行，输入`h`查看用法，可自行选择转发哪些设备。
   与虚拟设备共享同一个 usbip server：`LibusbServer` 内部组合一个 `Server`，
   物理设备经 bind 进入其设备表，虚拟设备用 `get_server().add_device(虚拟设备)` 加入
   同一个 Server，一个监听端口即可同时导出两类设备（Server 对设备后端无感知）。
   混用时注意 busid 唯一性——客户端按 busid attach，虚拟设备默认 busid 常与真实
   设备的总线号（如 "1-1"）撞车，撞车时 `add_device` 会拒绝添加（返回 `AlreadyBound`），
   需给虚拟设备另行指定不冲突的 busid
**10. mock_msc**

   虚拟 USB 大容量存储（U盘）设备，可用磁盘镜像文件或纯内存作为存储介质。
   支持 BOT (Bulk-Only Transport) 协议和常见 SCSI 命令（INQUIRY、READ CAPACITY、
   READ(10)、WRITE(10)、MODE SENSE 等）。通过 `StorageBackend` 抽象接口可替换底层存储
   —— 示例默认使用 `RawImageBackend` 以内存映射文件实现，`--memory-mb` 时使用
   `MemoryBackend`，也可通过多态接入 qcow2 等自定义后端。

   使用：`mock_msc [-i disk.img] [--memory-mb N] [--super] [--transport usbip|raw-gadget]`
   （默认 `disk.img`，4096 块 × 512 字节 = 2 MiB；`--memory-mb` 选择 N MiB 的纯内存
   设备并忽略 `--image`）。`--transport raw-gadget`
   `dummy_udc.0`/`dummy_udc`），不经过 USB/IP；`--super` 只对 USB/IP 生效。

   **启用 discard/TRIM（打洞）**：

   Linux 内核默认对 USB 存储设备跳过 VPD 查询，导致 UNMAP 命令无法下发。需在客户端启用：

   ```bash
   # 查看设备 SCSI 路径
   ls /sys/class/scsi_disk/
   # 对找到的路径写入 unmap（替换 X:0:0:0 为实际值）
   echo unmap > /sys/class/scsi_disk/X:0:0:0/provisioning_mode
   ```

   或创建 udev 规则持久生效：
   ```bash
   # /etc/udev/rules.d/50-usb-ssd-trim.rules
   ACTION=="add|change", SUBSYSTEM=="scsi_disk", ATTR{provisioning_mode}="unmap"
   ```

   启用后通过 `sudo fstrim -v /mountpoint` 手动触发 discard，
   或 `sudo systemctl enable fstrim.timer` 开启定时 trim。

**11. mock_uvc**

   虚拟 UVC 摄像头，使用 `ColorBarSource` 输出 320×240 YUY2 彩条测试图。
   演示如何实现 `UvcVideoControlHandler` + `UvcVideoStreamingHandler` + `VideoSource` 组合。
   Linux 和 Windows 均可使用。

**12. mock_uvc_ffmpeg**

   虚拟 UVC 摄像头，通过 FFmpeg 读取视频文件作为视频源。支持 FFmpeg 能解码的所有格式
   （MP4、MKV、AVI 等），可选 MJPEG/H264 透传模式。

   使用：`mock_uvc_ffmpeg --video video.mp4`（添加 `--passthrough` 启用 MJPEG/H264 透传）

   需要 FFmpeg 库（libavformat、libavcodec、libswscale、libavutil）。

**13. mock_audio**

   虚拟 USB 麦克风（UAC 1.0）。演示
   `UacAudioControlHandler` + `UacAudioStreamingSourceHandler` + `AudioSource` 组合
   （Feature Unit 静音/音量控制、采样率协商、ISO PCM 推流）。

   支持三种音源：
   - 正弦波测试音（默认）：`--freq 440 --amp 50`
   - 傅里叶级数合成：`--harmonics "440:50,880:25"`（频率Hz : 幅度% [: 相位弧度]）
   - 音频文件播放：`--audio music.mp3`（WAV/MP3/FLAC/OGG，基于 miniaudio，默认循环播放；
     需安装 miniaudio，未找到时自动跳过）

   使用：`mock_audio --rates 48000,16000,8000`（首个为初始采样率）

**14. mock_speaker**

   虚拟 USB 扬声器（UAC 1.0，ISO OUT 收流方向）。演示
   `UacAudioControlHandler` + `UacAudioStreamingSinkHandler` + `AudioSink` 组合
   （Feature Unit 静音/音量控制、采样率协商、ISO OUT PCM 收流消费）。

   三种消费方式：
   - 本机播放（默认）：基于 miniaudio，需安装 miniaudio，未找到时自动跳过
   - WAV 落盘：`--output out.wav`（收下的 PCM 写入 WAV 文件，无需 miniaudio）
   - 丢弃计数（无 miniaudio 且未指定 `--output`）：仅统计接收字节

   使用：`mock_speaker --rates 48000,44100,96000 --channels 2`（首个为初始采样率；
   播放设备用 `--device <名称>` 指定，默认系统默认设备）

**15. termux_libusb_server**

   可在非root安卓设备的termux中使用的libusb server，通过
   `termux-usb -e /path/to/termux_libusb_server /dev/bus/usb/xxx/xxx`启动。

   由于termux-usb只支持传入一个fd，因此可使用不同端口启动多个服务器以支持多个设备。
   使用`USBIPDCPP_LISTEN_PORT`环境变量来指定监听端口

   termux-usb的使用可查看termux官方的相关文档

**16. multi_interface_hid**

   复合 USB 设备示例，在单个设备上同时实现**两个 HID 接口**（鼠标 + 键盘）。
   展示如何使用 `DeviceHandler` + `bind_interface` 创建多接口虚拟设备。

**17. mock_pipe**

   通用虚拟管道设备（vendor 类接口，bulk IN + bulk OUT）。展示 `PipeDevice` 的
   read()/write() 接口：像读写文件一样操作虚拟设备的端点数据流（FunctionFS 风格的
   FIFO 阻塞语义；非标准控制请求也通过 read() 以带 setup_req 的 PipeXfer 返回）。

**18. mock_pipe_hid**

   用通用 `PipeDevice` 实现的 **HID 键盘**（无需 `KeyboardHandler`）——"任意
   bulk/interrupt 设备只需 read/write 就能实现"的教程示例。HID 设备的关键步骤：

   ```cpp
   // 1. 创建管道接口并绑定到设备级 handler
   PipeDevice pipe;
   auto pipe_interface = pipe.add_interface(device->interfaces[0]);
   auto device_handler = device->with_device_handler<DeviceHandler>();
   device_handler->bind_interface(0, pipe_interface);
   device_handler->setup_interface_handlers();
   // 2. 设置 HID 描述符（0x21）：追加在接口描述符后，驱动加载必需
   pipe.set_class_specific_descriptor({0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x3F, 0x00});
   // 3. 设置报告描述符（0x22）：GET_DESCRIPTOR 时返回
   pipe.set_custom_descriptor(0x22, keyboard_report_descriptor);
   // 4. 数据面就是阻塞 read/write
   pipe.write(PipeXfer{.ep = 0x81, .data = {0x00, 0x00, 0x04, 0, 0, 0, 0, 0}}); // 按下 A 键
   ```

   控制请求（GET_REPORT / SET_REPORT 等 class 请求）经 read() 以带 setup_req 的
   PipeXfer 返回，IN 方向用 `write(PipeXfer{.ep = 0, .data = ...})` 应答。

**19. mock_ecm**

   虚拟以太网卡（CDC ECM，在主机上表现为一块网卡）。两种后端：

   - 默认：纯用户态 `EthernetEchoBackend`——应答 ARP/ICMP/TCP echo（不需要 root，
     所有平台可用）
   - `--tun <接口名>`（仅 Linux/Android，需要 root）：`TunBackend` 经 TAP 接口把虚拟
     网卡接入本机内核协议栈（如 `usbip%d`），ARP/ICMP/TCP 与路由全由真实内核处理

   用法：`mock_ecm --tun usbip%d`，主机侧 `ip addr add 192.168.53.2/24 dev usbX` 后
   `ping 192.168.53.1`。macOS 没有 TAP 接口（utun 是三层设备，tuntaposx 驱动在新系统
   已禁用），因此 macOS 不编译 `--tun` 选项。

**20. libusb_windows_service**

   将 libusb 服务器包装为 **Windows 服务**（仅 Windows）。使用 Windows SCM API 运行
   `LibusbServer`，支持完整的服务生命周期管理（通过 `net start`/`net stop` 或
   `sc.exe` 启停）。支持启动时自动绑定所有已连接的 USB 设备。

**21. mock_rndis**

   虚拟以太网卡（CDC RNDIS）——**Windows 免驱**（"远程 NDIS 兼容设备"），这是与
   `mock_ecm` 的关键区别（ECM 在 Windows 上需要第三方驱动）。后端与用法同
   mock_ecm（默认纯用户态 echo，或 Linux/Android 的 `--tun`）。RNDIS 控制通道
   （CDC 封装命令走 INIT/QUERY/SET）、OID 表与数据封装均对齐 Linux 内核 gadget
   实现（f_rndis.c / rndis.c）。

   用法：`mock_rndis --tun usbip%d`，主机侧 `ip addr add 192.168.53.2/24 dev usbX` 后
   `ping 192.168.53.1`。

**22. mock_webcam**

   虚拟 **UVC 摄像头 + UAC 麦克风** 复合设备——单个 USB 设备同时呈现摄像头与麦克风，
   即外接摄像头的真实形态，**Windows 免驱**（同一时间枚举出"USB 摄像头"和"麦克风"，
   与物理摄像头一致）。UVC 功能组声明 IAD；摄像头（ISO IN 视频帧）与麦克风（ISO IN
   音频）同时从服务器推流。

   用法：`mock_webcam --width 640 --height 480 --fps 30 --rates 48000`（mock_uvc 的
   `--width/--height/--fps` 与 mock_audio 的 `--freq/--rates/--channels/--amp/--harmonics/--audio` 合并）。

### 🔀 其他传输

**23. raw_gadget_keyboard**

   通过 Linux **raw-gadget** 传输导出键盘：设备直接枚举到本机 UDC（dummy_hcd 或真实
   控制器）上，出现在 `lsusb` / `/dev/input` 中，不经过网络、不需要 USB/IP。需要 root
   和 `/dev/raw-gadget`；示例先调用 `raw_gadget::query_endpoints()` 选取 UDC 支持的
   端点地址。

**24. raw_gadget_pipe**

   同一传输下的厂商类 bulk IN/OUT 管道（VID:PID `1234:5690`），把收到的 OUT 数据原样
   回显到 IN，并定期发送计数消息。`tests/e2e/linux/test_pipe.sh` 在
   `E2E_TRANSPORT=raw-gadget` 下使用它。

**25. loopback_keyboard**

   通过 `loopback::Connection` 在进程内驱动键盘：直接向 handler 提交 GET_DESCRIPTOR
   与中断 IN 请求并打印每个完成。没有服务器、没有 socket，所有平台可用。

**26. usbredir_pipe**

   通过 **usbredir** 协议（设备侧）在 TCP 4000 端口导出 bulk 管道，供 QEMU
   `-device usb-redir` / SPICE 连接。需要编译 usbredir 传输（系统 `usbredirparser`）。

**27. usbredir_libusb**

   通过 usbredir 导出**本机物理 USB 设备**：`usbipdcpp::usbredir::LibusbServer`
   内部构建设备模型、跑 libusb 事件循环，并交给 QEMU/SPICE。先运行
   `usbredir_libusb --list` 查看本机 busid，再
   `usbredir_libusb --busid 1-2.3 --port 4000`。

**28. termux_usbredir**

   `termux-usb` 把设备 fd 作为 `argv[1]` 传进来，程序用
   `LibusbServer::set_device_by_fd()` 把该物理设备通过 usbredir 导出。无 root
   时没有 hotplug，拔出要等下一次传输错误才发现。用法：
   `termux-usb -e ./termux_usbredir /dev/bus/usb/001/002`；监听端口取
   环境变量 `USBIPDCPP_LISTEN_PORT`（默认 4000）。

---

## 🏗️ 架构设计

设备栈（设备模型、传输契约、虚拟设备处理器）与传输无关：它从不包含 USB/IP
代码。传输层实现 `TransferResponder`，把每条请求送进 `receive_urb`；
因此同一台设备可以通过 USB/IP、usbredir、raw-gadget、DCD 或 loopback 导出。

```mermaid
flowchart LR
    subgraph devices["设备"]
        V["虚拟设备<br/>（HID / MSC / CDC / UAC / UVC）"]
        P["物理设备<br/>（libusb）"]
    end
    subgraph core["传输无关核心"]
        D["UsbDevice + handlers<br/>EP0 与标准请求"]
        C["传输契约<br/>URB 进 → 完成出"]
    end
    subgraph transports["传输"]
        IP["USB/IP"]
        RD["usbredir"]
        RG["raw-gadget"]
        DC["DCD"]
        LP["loopback"]
    end
    V --> D
    P --> D
    D --> C
    C --> IP
    C --> RD
    C --> RG
    C --> DC
    C --> LP
```

USB 通信和网络通信都是 I/O 密集型任务。以 USB/IP 传输为例，架构组合如下：

- 使用 **asio** 处理网络 I/O——连接接收为异步（网络线程上由协程驱动的 accept 循环）
- 每个 session 线程内使用**同步阻塞 socket I/O**——编写简单、易于推理
- 使用 libusb 异步接口处理 USB 通信（物理设备）

### 🔄 为什么 USB/IP Session I/O 采用同步

USB/IP 传输早期版本曾使用 C++20 协程处理 session 数据，但后来改成了同步阻塞 socket I/O，原因如下：

1. **架构不匹配**：本项目采用"每连接一线程"模型，每个客户端连接有独立的线程和 `io_context`。协程的核心优势是"单线程处理多任务"，在这种架构下无法发挥。

2. **代码复杂度**：协程版本和非协程版本的逻辑几乎相同，但需要维护两套代码，增加了维护成本。

3. **编译开销**：协程相关的模板实例化会显著增加编译时间。

4. **ESP32 考量**：对于嵌入式平台，更推荐使用 FreeRTOS 原生任务而非协程，或者改用单线程事件循环架构。

网络线程上的 accept 循环（`Server::do_accept`）仍保留单个协程——它足够简单、自成一体，上述问题都不适用于它。

如果未来需要支持大量并发连接（数百/数千），可以考虑重构为单 `io_context` + 协程模型，届时协程优势才能真正体现。

### 📦 为什么 USB/IP 不做 bulk OUT 分块

libusb 后端曾经实现过 bulk OUT 分块（pipeline 与 bounded 两种），现已全部删除：bulk OUT 一律整笔读入、一次 `libusb_submit_transfer`。原因：

1. **没有吞吐收益**。实测整笔提交与分块持平或更快；1KB 小块会把一笔 URB 拆成上千条 libusb 传输，明显更慢。叠加网络 RTT、限速、慢设备等条件后也没有可复现的收益。
2. **破坏错误原子性**。拆成多个 libusb 传输后，某一块失败时其他块可能已经被 libusb/HCD 取走并在发送途中，`libusb_cancel_transfer` 只能尽力而为，无法阻止已经发出的包；设备会收到带缺口的字节流。单笔 URB 由内核整体管理，出错后不会继续发送后续包，分块给不了这个语义；聚合后的 `actual_length` 也无法表达错误前有效的前缀。
3. **不降低内存占用**。流水线的在途块总量随 URB 增长，不比整笔少；用 bounded 限制在途块数才能限制总量，但 bounded 会让 receiver 等整笔 OUT 完成，设备要求先处理后续 IN 才让 OUT 完成时（如 J-Link）会死锁。
4. **大 URB 场景本身不现实**。usbfs 受 `usbfs_memory_mb` 配额限制（默认 16MB，按用户累计），几 MB 的 bulk OUT URB 在真实驱动里也很少见。

嵌入式后端如果需要小缓冲，应实现自己的 `TransferOperator`（从自己的存储分配，如 DCD 端点缓冲），而不是在 USB/IP 层拆 URB。

### 🧱 依赖项

| 依赖 | 是否必需 | 说明 |
|------|----------|------|
| asio | 可选 | USB/IP 与 usbredir 的网络 I/O；虚拟设备的帧调度器也用到 |
| spdlog | ✅ 必需 | 日志库 |
| libusb-1.0 | 可选 | 用于物理USB设备转发 |
| usbredirparser | 可选 | usbredir 设备侧传输 |
| libevdev | 可选 (仅Linux) | 用于evdev输入设备转发 |
| cxxopts | 可选 | 用于编译示例程序 |
| GTest | 可选 | 用于编译测试 |
| miniaudio + stb | 可选 | mock_audio 的音频文件播放（--audio）与 mock_speaker 的本机播放（纯头文件） |

raw-gadget、DCD 和 loopback 不依赖任何第三方库；raw-gadget 只使用 Linux 内核
UAPI（`/dev/raw-gadget`），DCD 由集成方的厂商 SDK 提供硬件访问。

### 🖥️ 平台支持

| 平台 | 虚拟设备 | 物理设备 (libusb) | 传输 | 备注 |
|------|----------|-------------------|------|------|
| Windows | ✅ | ⚠️ 需安装WinUSB驱动 | USB/IP、usbredir、loopback | 适合虚拟HID设备 |
| Linux | ✅ | ✅ | USB/IP、usbredir、raw-gadget、DCD、loopback | 完全支持 |
| macOS | ✅ | ✅ | USB/IP、usbredir、loopback | 完全支持 |
| Android (Termux) | ✅ | ✅ 通过termux-usb | USB/IP、usbredir、loopback | 支持非root访问 |
| ESP32 | ✅ | ✅ | USB/IP（网络） | 使用ESP-IDF和asio组件 |

usbredir 还需要平台提供 `usbredirparser` 开发包（Termux 上是
`pkg install libusbredir`）；找不到时该组件默认关闭。

### 🧬 核心类

| 类 | 说明 |
|----|------|
| `usbip::Server` | USB/IP 服务器，管理设备列表并接受连接 |
| `usbip::Session` | USB/IP 客户端连接，处理 USB/IP 协议 |
| `loopback::Connection` | 进程内传输：把 URB 直接提交给设备 |
| `raw_gadget::Gadget` | Linux raw-gadget 传输：把设备枚举到本机 UDC |
| `dcd::DcdBackend` | MCU 设备控制器后端：把设备呈现在 MCU 的 USB 设备口 |
| `dcd::DcdOps` | 集成方实现的硬件接口（EP0/端点读写、halt、set_address 等） |
| `usbredir::Server` | QEMU / SPICE 的 usbredir 设备侧 |
| `UsbDevice` | USB设备描述符和配置 |
| `UrbExecutor` | 每个被导出设备的传输侧合同（`start`/`stop`、URB 提交、取消） |
| `DeviceHandler` | 设备级模型：标准请求、描述符、配置状态、端点路由 |
| `VirtualDeviceUrbBridge` | 把 URB 翻译成 `DeviceHandler` 端点调用的 `UrbExecutor` 实现 |
| `LibusbUrbExecutor` | 通过 libusb 驱动物理设备的 `UrbExecutor` 实现 |
| `usbip::LibusbServer` | 物理 USB 设备转发服务器封装（USB/IP） |
| `usbredir::LibusbServer` | 物理 USB 设备转发服务器封装（usbredir） |
| `StringPool` | 每台虚拟设备内部的 USB 字符串描述符表（由设备 handler 自己持有） |

### 🗑️ 设备被移除后的释放语义（USB/IP）

设备被物理移除（`UrbExecutor::is_device_removed()` 返回 true；后端收到系统拔出通知后调用 `notify_device_removed()`）后：

- **释放时丢弃**：会话断开 / `stop()` 时设备直接从"使用中"列表丢弃，不再放回可用列表——后端只在设备消失那一刻扫过一遍列表，放回去就是没人再清得掉的僵尸（下次导入时白跑一次打开失败）
- **导入必然失败**：仍残留在列表里的已移除设备被导入时打不开，失败后同样被丢弃
- 因此不需要后台扫描或会话退出时的兜底清理，僵尸从源头就不会产生

### 🚚 传输数据载体

传输数据通过 [`TransferHandle`](include/usbipdcpp/core/transfer/TransferHandle.h) 类管理，这是一个 RAII 包装类，析构时自动释放传输句柄。支持移动语义转移所有权，注意 `release()` 方法会放弃所有权，需手动释放。

### 🧰 工具类

| 类 | 说明 |
|----|------|
| `ObjectPool<T, Storage, ThreadSafe, LifeManager, Reset>` | 对象池，存储策略可插拔：`StaticObjectPool<T, N, ...>`（容量编译期固定、无堆分配）与 `DynamicObjectPool<T, ...>`（构造时指定运行时容量）。支持自定义创建/销毁/重置策略。alloc O(1)，free O(log n)。 |

### 🎛️ 虚拟设备类

| 类 | 说明 |
|----|------|
| `DeviceHandler` | 设备级处理器：标准请求、描述符、配置状态、端点路由 |
| `VirtualDeviceBuilder` | 多功能设备装配：接口编号、设备类仲裁、IAD 登记 |
| `VirtualInterfaceHandler` | 实现虚拟USB接口的基类 |
| `HidVirtualInterfaceHandler` | HID设备基类（鼠标、键盘等） |
| `AbsoluteMouseHandler` | 绝对坐标鼠标，支持屏幕坐标映射和人性化移动 |
| `RelativeMouseHandler` | 相对坐标鼠标，偏移量累积发送，5 键 + 滚轮 |
| `KeyboardHandler` | USB HID 键盘，内置 Consumer Control 媒体键支持 |
| `GamepadHandler` | USB HID 游戏手柄，16 按钮 + 十字键 + 4 模拟轴 |
| `DigitizerHandler` | USB HID 触摸屏，支持按压力度 |
| `MscBulkOnlyHandler` | USB 大容量存储 BOT 协议处理器，实现 SCSI 命令处理 |
| `StorageBackend` | 块存储后端抽象接口，为 MSC 设备提供读写能力 |
| `RawImageBackend` | 基于内存映射的磁盘镜像文件后端（跨平台） |
| `MemoryBackend` | 基于内存的块存储后端，用于 MSC 测试 |
| `CdcAcmCommunicationInterfaceHandler` | CDC ACM 通信接口处理器 |
| `CdcAcmDataInterfaceHandler` | CDC ACM 数据接口处理器 |
| `UvcVideoControlHandler` | UVC VideoControl 接口（摄像头控制、状态中断） |
| `UvcVideoStreamingHandler` | UVC VideoStreaming 接口（PROBE/COMMIT、ISO 视频流） |
| `VideoSource` | UVC 虚拟摄像头视频源抽象接口 |
| `ColorBarSource` | 彩条测试图视频源 |
| `UacAudioControlHandler` | UAC AudioControl 接口（Feature Unit 静音/音量控制） |
| `UacAudioStreamingSourceHandler` | UAC AudioStreaming 接口（ISO PCM 推流） |
| `AudioSource` | UAC 虚拟麦克风 PCM 音频源抽象接口 |
| `UacAudioStreamingSinkHandler` | UAC AudioStreaming 接口（ISO OUT 收流消费，扬声器方向） |
| `AudioSink` | UAC 虚拟扬声器 PCM 消费端抽象接口 |
| `SineWaveSource` | 正弦波测试音源 |
| `FourierSource` | 傅里叶级数合成音源（多谐波叠加，各谐波独立相位） |
| `AudioFileSource` | mock_audio 示例的音源（WAV/MP3/FLAC/OGG，基于 miniaudio，支持重采样和循环播放；在 examples/mock_audio/） |
| `EcmCommunicationInterfaceHandler` | CDC ECM 通信接口（以太网连接/状态通知） |
| `EcmDataInterfaceHandler` | CDC ECM 数据接口（以太网帧收发） |
| `NetworkBackend` | 虚拟以太网卡的网络后端抽象（帧收发 + 统计） |
| `EthernetEchoBackend` | mock_ecm 的纯用户态 echo 后端（应答 ARP/ICMP/TCP echo，不需要 root） |
| `TunBackend` | Linux TAP 后端：把虚拟网卡帧接入本机内核协议栈（仅 Linux/Android，需要 root） |
| `RndisCommunicationInterfaceHandler` | CDC RNDIS 通信接口（封装命令通道、RNDIS 状态机与 OID 表） |
| `RndisDataInterfaceHandler` | CDC RNDIS 数据接口（RNDIS_MSG_PACKET 封装/解封装，帧收发） |

### 🧭 类继承关系

```
UrbExecutor                      (传输侧合同)
├── VirtualDeviceUrbBridge       (虚拟设备：URB -> 端点调用)
└── LibusbUrbExecutor            (通过 libusb 的物理设备)

DeviceHandler                    (设备级模型)
└── VirtualInterfaceHandler      (每个接口的 HID/CDC/MSC/UAC/UVC ...)
```

### 🧵 USB/IP 传输的线程模型

一个 USB/IP 服务器实例使用到的线程：

1. **网络 I/O 线程**：每个 `Server` 一个——运行 `asio::io_context::run()` 和 accept 协程，等待客户端连接
2. **Session 线程**：每个连接一个——detach 后自持有，执行同步阻塞 socket I/O 和设备处理器调用
3. **Sender 线程**：每个连接一个——从响应队列取数据写入 socket
4. **libusb 事件线程**：运行 `libusb_handle_events()` 循环，libusb 后端服务器使用（`usbip::LibusbServer` 和 `usbredir::LibusbServer`）
5. **主线程**：调用 `start()` / `stop()`，控制服务器

每个连接使用独立的 session 和 sender 线程，保证一个连接上的阻塞操作（如设备同步）不会卡住其他连接。
session 主线程 detach 后自持有，sender 线程在会话收尾时 join。

`start()` / `stop()` 可以反复调用以重启服务器。`stop()` 会关闭监听、打断所有活跃 session，并等待所有活跃会话完成收尾和析构（包括各自的 sender 线程 join 完成、设备 handler 停止）后才返回——返回后可以安全析构 `Server`。session 主线程是 detached 自持有的，这里等待的是会话析构完成，不是对这些主线程做 `join`。

数据传输流程：

```
客户端 → session 线程（读取 URB）→ 设备处理器 → sender 线程（写响应）→ 客户端
```

该架构通过最小化线程竞争实现高 CPU 效率。

### 🛠️ 虚拟设备实现

开发虚拟设备时需注意：

- 避免阻塞传输线程（`on_in` / `on_out` / `on_control` 在传输层的服务上下文执行）
- 无法同步完成的请求放到工作线程处理，完成后调用 `notify_in_ready()` /
  `notify_out_ready()`
- 不要自己提交响应——`TransferResponder` 和 URB 句柄归执行器（USB/IP 的桥、
  DCD 后端等）所有

#### 为什么 IN URB 会被挂起

客户端会发送 URB，同一端点可能同时有多笔在途。虚拟设备暂时没有数据时，
`on_in` 返回 `InResult::no_data()`，传输层把这笔 URB 放进按端点的 FIFO；
设备调用 `notify_in_ready()` 后，挂起的 URB 按顺序重试。这样复现了真实控制器
“按顺序保存 URB”的行为，同时不把队列暴露给设备类。

#### USB 3.0（SuperSpeed）支持范围

以 `UsbSpeed::Super`/`SuperPlus` 导出的虚拟设备可以在 Linux `vhci_hcd` 的
SuperSpeed 根集线器上枚举（用 `mock_msc --super` 做过端到端验证：设备速率
5000 Mb/s，MSC 读写正常）。

设备侧按 USB 3.0 实现了设备必须满足的部分：

- 设备描述符：SuperSpeed 下 `bcdUSB` 至少为 0x0300，`bMaxPacketSize0` 用指数
  编码 9（512 字节）。
- 配置描述符：每个非 EP0 端点描述符后跟 SuperSpeed Endpoint Companion
  描述符（§9.6.7）；Bulk 的 `wMaxPacketSize` 固定 1024，`bMaxBurst > 0` 的
  中断/等时端点也报 1024；`wBytesPerInterval` 覆盖 `(bMaxBurst+1)` 个包；
  `bMaxPower` 改用 8mA 单位而不是 2mA。
- BOS：USB 2.0 Extension 描述符置 LPM 位（§9.6.2.1），SuperSpeed capability
  报告非零的 U1/U2 退出时延（全零会让 Linux 关闭 LPM）。
- `SET_SEL`（§9.4.12）和 `SET_ISOCH_DELAY`（§9.4.11）接受并保存；
  `SET/CLEAR_FEATURE(U1_ENABLE/U2_ENABLE)` 在 Configured 状态生效，并反映到
  GET_STATUS(Device) 的 bit2/bit3。
- 不返回 Device_Qualifier 和 OtherSpeedConfiguration（§9.4.3）。

仍不支持的部分：

- Bulk stream（`MaxStreams`）和等时 `Mult`：伴随描述符里固定报 0。
- `LTM_ENABLE` 和 `FUNCTION_SUSPEND` 仍然回 STALL：BOS 没声明 LTM 能力，
  也没有功能挂起状态机。
- 不生成 SuperSpeedPlus（USB 3.1）BOS capability 描述符，参考规范只有
  USB 3.0。
- burst/stream 参数不经过 USB/IP 传输，只影响主机侧调度。

## 平台说明

### 🪟 Windows：libusb 需要替换驱动

在 Windows 使用 libusb 服务器需要替换驱动：

1. 使用 [Zadig](https://zadig.akeo.ie/) 安装 WinUSB 驱动
    - 选择目标设备（找不到设备时启用"列出所有设备"）
    - **警告**：替换鼠标/键盘驱动会导致输入失效
2. 使用后通过设备管理器回滚驱动：
    - `Win+X` → 设备管理器 → 选择设备 → 回滚驱动程序

对于物理设备，推荐使用 [usbipd-win](https://github.com/dorssel/usbipd-win) ，
该项目使用VBoxUSB从驱动层面实现上述功能
本项目更适合在 Windows 实现**虚拟 USB 设备**

### 📉 USB/IP 连接资源限制

服务端不做空闲超时，也没有最大会话数限制：USB/IP 协议没有 keep-alive，连接可以长时间
空闲。客户端建连后不再发送数据时，它的接收/发送线程会一直保留到 TCP 连接关闭。暴露在
不可信网络时应在外层（防火墙/接入层）限制并发连接数；来源过滤可以用
`set_connection_filter()`。

---

## 📖 背景

项目最初只解决一个很窄的需求：把本机 USB 设备通过网络转发给另一台机器，
而且**没有 root、也没有内核 USB/IP 模块**（`usbip_host` / `vhci_hcd`）。
安卓系统根本不带 USB/IP 内核模块，内核 USB/IP 服务器又需要 root 才能绑定
设备，这条路在安卓上完全走不通。当时没有现成好用的库，于是基于 libusb
自己写了一个用户态服务器。

数据面既然已经走网络，把软件定义的设备也导出就很自然了。虚拟设备越写越多
——HID、MSC、CDC ECM/RNDIS、UAC、UVC、webcam 等等——最后库里长出了一整套
设备侧协议栈：EP0、标准请求、描述符、字符串、BOS/MS OS 和类请求。

后来有人拿它做只有设备栈才能做的事，这才让定位真正清晰：它不是“附带虚拟
设备的 USB/IP 服务器”，而是一套完整的用户态 USB 设备栈，USB/IP 只是其中
一种传输。usbredir、raw-gadget、loopback 都是在这之后补上的。

## 🤝 贡献指南

### 代码说明

> 📝 **语言说明**：公开 API 文档（doxygen）和运行时消息使用**英语**。内部实现注释可使用**中文或英语**——这是项目中仅允许的两种语言，其他语言的 PR 不予接受。

### 分支工作流

本项目采用单 main 分支工作流：

- 修复和小改动直接提交到 main
- 较大的或实验性改动在独立分支开发，完成后合并回 main
- 外部贡献者：fork 本仓库并针对 main 提交 PR
- 发布版本：更新 CMakeLists.txt 中的版本号并提交推送，然后推送 v* tag，CI 自动构建并发布包

---

## 许可证

本项目使用 [LGPLv3](LICENSE) 许可证。

> **必须署名**：无论以任意形式使用本库——包括源码引用、动态/静态链接、修改后的
> 衍生作品，以及在任意产品或服务中分发——都**必须**在醒目位置（如产品的"关于/
> 致谢"页面或文档中）明确标识使用了本库：
>
> ```text
> 本产品使用了 usbipdcpp（https://github.com/yunsmall/usbipdcpp），遵循 LGPLv3 许可证。
> ```

usbipdcpp 是我业余时间一个人用爱发电维护的项目。对这样的库来说，署名往往是使用者
知道它存在的主要途径——这也是上面这条要求的意义所在。

修改本库代码后如需以闭源方式分发，请联系：yun_small@163.com

---

## 🌟 谁在使用 usbipdcpp

- [moonlight-qt](https://github.com/qiin2333/moonlight-qt) —— macOS 端 USB 转发 helper
  （`moonlight-usbd`，随 macOS 版一起打包）
- [moonlight-vplus](https://github.com/qiin2333/moonlight-vplus) —— Android 端 USB/IP
  导出后端（`usbip-backend`）

你也用 usbipdcpp 做了东西？欢迎提 PR 在这里加一行——记得按[许可证](#许可证)一节显示署名。

---

## 🙏 致谢

本项目受益于以下开源项目：

- [usbipd-libusb](https://github.com/raydudu/usbipd-libusb)
- [usbip](https://github.com/jiegec/usbip)
