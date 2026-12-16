# usbipdcpp

**A complete C++ USB device stack for user space** — model USB devices, let the
library answer standard and class requests, and export them over USB/IP,
usbredir, Linux raw-gadget, an MCU DCD, or an in-process loopback connection.

| 🧠 Device side | 🔌 Transports | 🧪 Ready-made devices | 🖥️ Physical devices |
|---|---|---|---|
| EP0, standard requests, descriptors, BOS/MS OS, class requests | USB/IP · usbredir · raw-gadget · DCD · loopback | HID · MSC · CDC ECM/RNDIS · UAC · UVC · webcam | libusb passthrough — no root, no kernel module |

> [中文文档](README.zh.md)

## ✨ Features

- ✅ **Complete device-side stack**: descriptors, the USB 2.0/3.0 standard-request state machine, string/BOS/MS OS descriptors and class requests are all handled by the library — no kernel or MCU USB stack required
- ✅ **Transport-agnostic device stack**: the same `UsbDevice` + handler works over every transport; switching transports does not touch device code
- ✅ **Multiple transports**: USB/IP (Linux vhci / usbip-win2), usbredir (QEMU / SPICE usb-redir, device side), raw-gadget (Linux userspace UDC, enumerated on the local bus), DCD (MCU device controller; hardware access only needs a `dcd::DcdOps` implementation), and loopback (in-process URB submission for tests/embedded)
- ✅ **Physical USB device forwarding**: export local devices over USB/IP or usbredir via libusb — no root and no USB/IP kernel module on the exporting machine (works on Android / Termux)
- ✅ **All four USB transfer types** (control, bulk, interrupt, isochronous) tested and working over USB/IP through the libusb backend
- ✅ **Virtual devices**: HID (mouse, keyboard, gamepad, digitizer), MSC (USB flash drive), CDC ACM (serial port), CDC ECM/RNDIS (ethernet), UVC (camera), UAC (microphone, speaker), webcam (UVC camera + UAC microphone composite) — no libusb dependency
- 📦 **Ready-to-run examples**: every built-in device has a complete program under [`examples/`](examples) — `mock_keyboard`, `mock_mouse`, `absolute_mouse`, `mock_gamepad`, `mock_msc`, `mock_cdc_acm`, `mock_cdc_throttle`, `mock_ecm`, `mock_rndis`, `mock_uvc`, `mock_audio`, `mock_speaker`, `mock_webcam`, `mock_pipe`, `mock_pipe_hid`, plus transport examples `raw_gadget_keyboard`, `raw_gadget_pipe`, `loopback_keyboard`, `usbredir_pipe` (details in [Examples](#examples))
- 🔌 **Hot-plug support**: Automatic device insertion/removal detection (`usbip::LibusbServer`, `usbredir::LibusbServer`)
- 🧩 **Extensible design**: well-defined abstract interfaces for developers to extend

Contributions welcome! 🚀

> 💡 **Hint**: If this project is useful to you, please consider giving it a ⭐. This can help more people discover it.

---

## 🎬 Demo Video

[![Bilibili Demo Video](https://img.shields.io/badge/Bilibili-Watch%20the%20Demo-00A1D6?logo=bilibili&logoColor=white&style=for-the-badge)](https://www.bilibili.com/video/BV1EuosBkEdW)

> 🎬 The video is in Chinese; Bilibili may provide auto-generated subtitles/translation, so feel free to check it out. It was recorded in April 2026, and some APIs and details may have changed since then — this README is the authoritative source.

---

## 🚀 Quick Start

> ⚠️ **Versioning notice**: this library is still in an early stage, and APIs may change between minor releases (strict semantic versioning compatibility is not guaranteed yet).
> Pin a specific version in your project — e.g. the latest release when you start using it — and check the commit history before upgrading.

Minimal virtual keyboard device (full example in `examples/mock_keyboard`):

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
    // 1. Build the HID keyboard interface descriptor with KeyboardHandler::make_interface
    //    (class/subclass/protocol + interrupt IN endpoint at the given address).
    //    It does NOT bind the handler — binding must happen after the device is
    //    created, when the interface object has a stable address (see below).
    // 2. Build the device from the interface list — UsbDevice::make provides sensible
    //    defaults for the remaining fields (speed=Full, EP0 derived from it, ...).
    //    Create the device-level handler first, then bind the interface handler to it.
    auto device = UsbDevice::make("1-1", 0x1234, 0x5679,
                                  {KeyboardHandler::make_interface(0x81)});
    auto device_handler = device->with_device_handler<DeviceHandler>();
    device_handler->bind_interface<KeyboardHandler>(0);
    if (auto ec = device_handler->setup_interface_handlers(); ec) {
        std::cerr << "Interface setup failed: " << ec.message() << std::endl;
        return 1;
    }

    // 3. Start the USB/IP server (TCP, listen on port 53240)
    Server server;
    server.add_device(std::move(device));

    asio::ip::tcp::endpoint ep{asio::ip::tcp::v4(), 53240};
    if (auto ec = server.start(ep); ec) {
        std::cerr << "Failed to start server: " << ec.message() << std::endl;
        return 1;
    }
    // Attach from another machine:  usbip -t 53240 attach -r <host> -b 1-1
    // Once attached, the KeyboardHandler can be driven from any thread,
    // e.g. kb->press_key(HIDKey::A) / kb->release_key(HIDKey::A)

    std::cin.get(); // Run until Enter is pressed
    server.stop();
}
```

The snippet uses the USB/IP transport. The device model itself is
transport-independent: EP0, the standard requests and the device state machine
live in the library, so replacing `usbip::Server` with `raw_gadget::Gadget`
(local UDC), `usbredir::Server` (QEMU/SPICE) or `loopback::Connection`
(in-process) requires no change to the device code.

The library ships two kinds of devices: **virtual devices** (pure software, as above — see `examples/mock_keyboard`, `mock_mouse`, `mock_msc`, ...) and **libusb devices** (share a physical USB device over USB/IP via `examples/libusb_server`, or over usbredir via `examples/usbredir_libusb`).

---

## 📦 Building

### Pre-built Binaries

Pre-built packages for each platform are available on the [Releases](https://github.com/yunsmall/usbipdcpp/releases) page when a version tag is pushed.

If you need a package without waiting for a release, or want to build from a specific commit:

1. **Fork** this repository
2. Go to the **Actions** tab in your fork → select **"Build packages (manual)"** → **"Run workflow"**
3. After the workflow completes, download the artifacts for your platform

> ⚠️ The `linux-aarch64` job requires an ARM64 runner, which GitHub provides for free only on **public** repositories.
> If your fork is private, that job will be skipped; the other three platforms will still build.

### Compiler Requirements

If compiled with gcc, the minimum gcc version is **gcc13**. gcc13 supports C++23, but
`std::println` was only introduced in gcc14 — with gcc13 you have to use `std::format` instead.
For gcc13 compatibility, the library code consistently uses `std::format` and avoids `std::println`.

### CMake Options

There are multiple CMake options to control which parts are compiled:

| Option | Default | Description |
|--------|---------|-------------|
| `USBIPDCPP_BUILD_USBIP` | ON | Build the USB/IP transport (`usbipdcpp::usbipdcpp`) |
| `USBIPDCPP_BUILD_LOOPBACK` | ON | Build the in-process loopback transport |
| `USBIPDCPP_BUILD_RAW_GADGET` | ON (Linux with `raw_gadget.h`) | Build the raw-gadget transport |
| `USBIPDCPP_BUILD_DCD` | ON | Build the MCU device-controller (DCD) transport |
| `USBIPDCPP_BUILD_USBREDIR` | ON if found | Build the usbredir device-side transport (requires the system `usbredirparser`; OFF when not found) |
| `USBIPDCPP_BUILD_LIBUSB_COMPONENTS` | ON | Build the libusb device executor (transport-independent; USB/IP's `LibusbServer` is built as `usbip_libusb` when USB/IP is on, usbredir's as `usbredir_libusb` when usbredir is available) |
| `USBIPDCPP_BUILD_DEVICE` | ON | Build endpoint-first device stack (the 1.x option name `USBIPDCPP_BUILD_VIRTUAL_DEVICE` is still accepted as an alias) |
| `USBIPDCPP_BUILD_SHARED_LIBS` | ON | Build as shared library (recommended for LGPL compliance); OFF builds static libraries |
| `USBIPDCPP_BUILD_EXAMPLES` | ON (top-level) | Build all example applications |
| `USBIPDCPP_BUILD_TESTS` | ON (top-level) | Build test suite |
| `USBIPDCPP_BUILD_BENCHMARKS` | OFF | Build the DCD/device-model throughput benchmarks (requires cxxopts) |
| `USBIPDCPP_USE_PKGCONF_ASIO` | OFF | Find asio with pkgconf instead of CMake's `find_package`. Required when asio ships only `asio.pc` with no CMake config (apt's `libasio-dev` and Termux's `libasio` both do); vcpkg's asio includes a CMake config, so it isn't needed there |

`asio` is only required when USB/IP or usbredir is built. With those disabled, core,
loopback, raw-gadget, DCD, the virtual-device component (its ISO scheduler uses a
plain `std::thread` driver; an RTOS app can install its own timer driver) and the
libusb executor build without asio.

#### Resource-constrained / MCU builds

A single `-DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON` enables the device-model runtime
zero-heap profile: device assembly and connection setup may still allocate, but
once host traffic starts, the DCD-driven `DeviceHandler`, every device class
and the transfer pool do not allocate; IN/OUT queues and DCD endpoint buffers are
all bounded by fixed budgets. USB/IP, usbredir, raw-gadget, loopback and their
URB bridge are outside this guarantee: raw-gadget reaches the same device classes
through `VirtualDeviceUrbBridge`, whose parked-URB queues and raw-gadget's own
pending table/ioctl buffers still use the heap. The profile targets MCU/DCD
builds, which do not use those transports. See
[docs/zero-heap.en.md](docs/zero-heap.en.md) for each budget, how to override
individual items (both with CMake and in non-CMake builds such as ESP-IDF), and
how to verify with the heap guard.

Without the profile, buffers are allocated on demand; the two object-pool
variables below still bound heap usage:

| Variable | Default | Meaning |
|---|---|---|
| `USBIPDCPP_TRANSFER_POOL_SIZE` | 8 | slots in the `GenericTransfer` pool |
| `USBIPDCPP_MAX_CACHED_TRANSFER_BYTES` | 65536 | payload bytes kept per slot; larger buffers are freed |

Useful runtime knobs: `HidVirtualInterfaceHandler::set_max_pending_input_reports`,
`PipeDevice::set_in_fifo_capacity`, `CdcAcmDataInterfaceHandler::set_tx_buffer_capacity`,
`EcmDataInterfaceHandler::set_rx_max_pending`, `RndisDataInterfaceHandler::set_rx_max_buffer`,
and `DcdOptions::{in_request_length, max_out_request_length}`. The ISO
scheduler avoids `std::thread` when `VirtualDeviceUrbBridge::set_iso_scheduler_driver`
is given an RTOS timer driver.

`DcdOptions::max_out_request_length` defaults to **0**, meaning each OUT endpoint
parks only one `max_packet_size` request (the memory-safe, TinyUSB-style mode).
A large-frame protocol must raise it explicitly at assembly time: RNDIS/ECM
around the MTU (e.g. 2048), MSC at block size or a few KB. Every non-isochronous
OUT endpoint reserves that much buffer, so small-memory MCUs (e.g. ESP32-S3 with
~200 KB of usable heap) must not leave a 64 KB default in place.

Pre-built release packages are built with `USBIPDCPP_BUILD_USBREDIR=OFF` so they
do not carry an unbundled runtime dependency on `libusbredirparser`; build from
source (or install the system usbredir development package) to use usbredir.

See `CMakeLists.txt` for more options and details.

### Full compile commands

#### Linux (Ubuntu/Debian) — without vcpkg

Install dependencies directly via apt:

```bash
# Required (core)
sudo apt install libspdlog-dev

# Required for USB/IP, usbredir or the virtual-device component
sudo apt install libasio-dev pkg-config

# If building examples (USBIPDCPP_BUILD_EXAMPLES=ON by default)
sudo apt install libcxxopts-dev

# If building tests (USBIPDCPP_BUILD_TESTS=ON by default)
sudo apt install libgtest-dev

# If building libusb components (USBIPDCPP_BUILD_LIBUSB_COMPONENTS=ON by default)
sudo apt install libusb-1.0-0-dev

# If building the usbredir transport (optional)
sudo apt install libusbredirparser-dev

# Optional examples: libevdev_mouse / mock_uvc_ffmpeg (skipped automatically when missing)
sudo apt install libevdev-dev libavformat-dev libavcodec-dev libswscale-dev libavutil-dev

# For mock_audio --audio file playback / mock_speaker local playback (optional, universe repository; skipped automatically when missing)
sudo apt install libminiaudio-dev

# Build
# apt's libasio-dev ships only asio.pc (no CMake config), hence USBIPDCPP_USE_PKGCONF_ASIO
cmake -B build -DUSBIPDCPP_USE_PKGCONF_ASIO=ON
cmake --build build
cmake --install build
```

Skip the corresponding apt packages when disabling features:
- `-DUSBIPDCPP_BUILD_EXAMPLES=OFF` → skip `libcxxopts-dev`
- `-DUSBIPDCPP_BUILD_TESTS=OFF` → skip `libgtest-dev`
- `-DUSBIPDCPP_BUILD_LIBUSB_COMPONENTS=OFF` → skip `libusb-1.0-0-dev`
- `-DUSBIPDCPP_BUILD_USBIP=OFF -DUSBIPDCPP_BUILD_USBREDIR=OFF -DUSBIPDCPP_BUILD_DEVICE=OFF` → skip `libasio-dev`

If `libminiaudio-dev` is not available in your repository, download `miniaudio.h` from
[miniaudio](https://miniaudio.app/) and put it on the include path — when the miniaudio
header is not found, the `--audio` option (`AudioFileSource`) of `mock_audio` is skipped
automatically (configure-time warning); the other audio sources are unaffected.
miniaudio lookup tries two ways: direct header search, then pkgconf.
The stb_vorbis layout difference (include root with vcpkg, `include/stb/` on Termux) is
handled by `__has_include` in the source; without stb only OGG decoding is unavailable
(WAV/MP3/FLAC still work).

#### Windows — vcpkg

Install [Visual Studio](https://visualstudio.microsoft.com/) with the "Desktop development with C++" workload, plus [vcpkg](https://github.com/microsoft/vcpkg).

Install dependencies:

```bash
./vcpkg install asio libusb spdlog cxxopts gtest miniaudio
```

Configure and build — no generator specified, so the Visual Studio generator with MSVC is used:

```bash
cmake -B build -DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build --config Release
cmake --install build
```

Notes:

- The Visual Studio generator is multi-config: `cmake --build` and `ctest` need `--config Release` (or Debug).
- Dependencies are DLLs on Windows; `cmake --install` copies them next to the executables automatically.
- Skip the corresponding vcpkg packages when disabling features: tests → `gtest`, examples → `cxxopts`, libusb components → `libusb`, mock_audio audio file playback / mock_speaker local playback → `miniaudio`; disabling USB/IP, usbredir and the virtual-device component together → `asio`.

#### Termux (Android)

Termux uses clang, so the gcc13 minimum version requirement above does not apply.

Install the dependencies:

```bash
pkg update
pkg install clang cmake ninja pkg-config libasio libspdlog googletest libusb libc++ libusbredir
```

`cxxopts` is not available in the Termux repositories. To build the examples, install it manually (here it is installed to `$PREFIX/opt/cxxopts`):

```bash
git clone https://github.com/jarro2783/cxxopts.git
cd cxxopts
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$PREFIX/opt/cxxopts
cmake --build build
cmake --install build
```

Configure and build:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -GNinja \
    -DUSBIPDCPP_USE_PKGCONF_ASIO=ON \
    -Dcxxopts_DIR=$PREFIX/opt/cxxopts/share/cmake/cxxopts
cmake --build build
cmake --install build --prefix $PREFIX
```

Notes:

- `-DUSBIPDCPP_USE_PKGCONF_ASIO=ON` is required: Termux's libasio is built with autotools and only ships `asio.pc`, no CMake config.
- `libc++` is listed explicitly: its headers come from `ndk-sysroot` while the runtime library (`libc++_shared.so`) comes from the `libc++` package. When the repositories bump `ndk-sysroot` without a matching `libc++`, the two fall out of sync and linking fails with an undefined `std::__ndk1::__hash_memory`. Installing it by name keeps both on the same version.
- Installing cxxopts is optional — without it all examples are skipped (with a configure-time warning). You can also build just the libraries with `-DUSBIPDCPP_BUILD_EXAMPLES=OFF -DUSBIPDCPP_BUILD_TESTS=OFF`.
- `libevdev_mouse` and `mock_uvc_ffmpeg` depend on libevdev / FFmpeg, which have no dev packages in Termux. They are skipped automatically during configure — no extra options needed.
- miniaudio is not available in the Termux repositories. The `--audio` option (`AudioFileSource`) of `mock_audio` and the local playback of `mock_speaker` are skipped automatically; install the header manually to enable it. The stb headers live in `include/stb/` on Termux (include root with vcpkg); the source adapts to both layouts via `__has_include`.
- To build the `termux_libusb_server` example, add `-DUSBIPDCPP_BUILD_EXAMPLE_TERMUX_LIBUSB_SERVER=ON`. Running it via `termux-usb` requires `pkg install termux-api`. The usbredir variant is built with `-DUSBIPDCPP_BUILD_EXAMPLE_TERMUX_USBREDIR=ON` (needs the usbredir transport).

#### Use vcpkg as the package manager:

Please install asio libusb libevdev spdlog in advance.
To build examples, also install cxxopts:
```bash
./vcpkg install asio libusb libevdev spdlog cxxopts
```
To build tests, also install gtest:
```bash
./vcpkg install gtest
```
For mock_audio audio file playback (`AudioFileSource`) or mock_speaker local playback, also install miniaudio:
```bash
./vcpkg install miniaudio
```

```bash
cmake -B build \
-DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build
cmake --install build
```

#### Use conan as the package manager:

```bash
conan install . --build=missing -s build_type=Release
cmake --preset conan-release
cmake --build build/Release
cmake --install build/Release
```

### Running Tests

Build with tests enabled (default at top level) and run:

```bash
ctest --test-dir build --output-on-failure
```

The test suite covers the transport-independent core and device stack (protocol,
descriptors, class handlers, channels/scheduler), the loopback and raw-gadget
transports, the usbredir device side, and the libusb backend. The USB/IP network
suite additionally covers:

- Server restart cycles (`start` → `stop` → `start`), including 100-round loops and stop/connect races
- Client disconnects at every protocol phase: idle (before any data), half-received requests, garbage data, right after import, during URB transfer — both graceful (FIN) and abrupt (RST)
- Device lifecycle: repeated import/release, device contention between clients, nonexistent device requests

### Benchmarks

Build the device-side throughput benchmarks (requires cxxopts):

```bash
cmake -B build -DUSBIPDCPP_BUILD_BENCHMARKS=ON
cmake --build build --target bench_transfer bench_pipe bench_cdc bench_ecm bench_rndis \
    bench_msc bench_hid bench_uac bench_uvc
```

All benchmarks drive `DeviceHandler` and the device classes in-process through
`DcdBackend` with a `MockDcd` controller, without USB/IP, libusb, or the kernel
vhci. They measure the device-side data path an MCU actually runs
(DCD → DeviceHandler → device class).

- `bench_transfer`: a dedicated benchmark handler exposing control/bulk/interrupt/iso,
  selected with `--transfer bulk|interrupt|iso|control|all`
- `bench_pipe` / `bench_cdc` / `bench_ecm` / `bench_rndis` / `bench_msc` /
  `bench_hid` / `bench_uac` / `bench_uvc`: concrete device classes (MSC/UAC/UVC
  use in-memory backends or test sources, no disk I/O)

Examples:

```bash
./build/bench_transfer --transfer bulk --both --chunk 16384 --seconds 3
./build/bench_cdc --in --chunk 4096 --seconds 3
```

A zero-heap build (`USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON`) measures the fixed-capacity branches.

### Python Bindings

Python bindings use pybind11 and require `pybind11` installed via vcpkg or pip.
Bindings currently expose the USB/IP server API and the virtual-device handlers;
the other transports are C++-only.

**Build:**
```bash
cmake -B build -DUSBIPDCPP_BUILD_PYTHON_BINDINGS=ON
cmake --build build
```

After build, set PYTHONPATH and test:
```bash
# Windows
set PYTHONPATH=build/python_package
python examples/python/test_absolute_mouse.py
# Linux/macOS
export PYTHONPATH=build/python_package
python examples/python/test_absolute_mouse.py
```

**Dependencies:**
- pybind11 (via vcpkg `./vcpkg install pybind11` or `pip install pybind11`)
- For `.pyi` stub generation (optional): `pip install pybind11-stubgen`

**Usage notes:**
- The bindings use the  device stack: `device.set_device_handler(handler)` attaches a `DeviceHandler` to the URB bridge
- HID subclasses implement `fill_report(max_length) -> bytes` to produce input reports; call `mark_dirty()` after state changes to wake the interrupt IN endpoint
- `on_control()` returns `None` for STALL, `True` for ACK, `bytes` for IN data; return `ControlResult.deferred()` and call `notify_control_ready()` later for delayed responses
- Python can inherit from `HidVirtualInterfaceHandler` for custom HID devices (see `examples/python/flip_left_button.py`)
- `start()` and `stop()` release the Python GIL, safe to call from main thread
- `Session.immediately_stop()` is exposed to Python; normally it is only used internally by the server stop flow

### Python Bindings Status 🚧

Python bindings are **under active development** and may have bugs or crashes.

If you encounter an error:

1. **Report an issue** with the full Python traceback
2. **Get a C++ stack trace** by debugging in CLion:
   - Run → Edit Configurations → Add New → **Native Application**
   - Target: `usbipdcpp_python`
   - Executable: path to `python.exe`
   - Program arguments: path to your script (e.g., `examples/python/flip_left_button.py`)
   - Working directory: project root
   
   CLion will break on crash and show the full C++ call stack.

3. Include:
   - Python version and OS
   - Build configuration used
   - Full error output (both Python and C++ stack trace)
   - Minimal reproduction script

---

## 🧩 Usage

```cmake
find_package(usbipdcpp CONFIG REQUIRED COMPONENTS device)
target_link_libraries(main PRIVATE usbipdcpp::device usbipdcpp::usbipdcpp)

# Physical device over USB/IP (LibusbServer)
find_package(usbipdcpp CONFIG REQUIRED COMPONENTS usbip_libusb)
target_link_libraries(main PRIVATE usbipdcpp::usbipdcpp usbipdcpp::usbip_libusb)

# Physical device over usbredir (LibusbServer, QEMU/SPICE)
find_package(usbipdcpp CONFIG REQUIRED COMPONENTS usbredir_libusb)
target_link_libraries(main PRIVATE usbipdcpp::usbredir_libusb)
```

The library is split by dependency direction: `usbipdcpp::core` (device model and
transfer contracts, no asio), `usbipdcpp::usbipdcpp` (USB/IP transport, links core),
`usbipdcpp::device` (endpoint-first device stack, links only core),
`usbipdcpp::libusb` (transport-independent libusb executor: `LibusbUrbExecutor`
and the physical-device factory `make_host_device`; links core + libusb),
`usbipdcpp::usbip_libusb` (USB/IP's `LibusbServer`, links USB/IP + the
executor) and `usbipdcpp::usbredir_libusb` (usbredir's `LibusbServer`, links
usbredir + the executor).
Optional transports are `usbipdcpp::loopback` (in-process URB submission),
`usbipdcpp::raw_gadget` (Linux userspace UDC), `usbipdcpp::dcd` (MCU device
controller; the integrator implements `dcd::DcdOps` for the hardware) and
`usbipdcpp::usbredir` (device side for SPICE / QEMU usb-redir; requires the
system `usbredirparser` and is skipped when it is not found). Virtual-device
applications link `usbipdcpp::device` plus the transport they use.

Headers follow the same split: `usbipdcpp/usbipdcpp_core.h` is transport-agnostic,
`usbipdcpp/usbipdcpp_device.h` adds the endpoint-first device stack,
`usbipdcpp/usbipdcpp_usbip.h` adds the USB/IP server, and
`usbipdcpp/usbipdcpp_libusb.h` adds the transport-independent libusb executor
(`make_host_device`, `LibusbUrbExecutor`). `transport/usbip/LibusbServer.h`
belongs to `usbip_libusb`; `transport/usbredir/LibusbServer.h` belongs to
`usbredir_libusb`. Transport headers live under `usbipdcpp/transport/<transport>/`.

### 🌐 Transports

| Transport | Where the device appears | Platform | Entry point | Extra dependency |
|-----------|--------------------------|----------|-------------|------------------|
| USB/IP | remote host imports it via `vhci_hcd` / usbip-win2 | all | `usbip::Server` (virtual) / `usbip::LibusbServer` (physical) | asio |
| usbredir | QEMU `-device usb-redir` / SPICE guest | all | `usbredir::Server` (virtual) / `usbredir::LibusbServer` (physical) | asio + usbredirparser |
| raw-gadget | this machine's bus, as a physical USB device | Linux | `raw_gadget::Gadget` (+ `query_endpoints()`) | Linux kernel UAPI headers (`linux/usb/raw_gadget.h`) |
| DCD | this machine's bus, as a physical USB device | MCU | `dcd::DcdBackend` + your `dcd::DcdOps` implementation | none (vendor DCD SDK) |
| loopback | nowhere — URBs are submitted in-process | all | `loopback::Connection` | none |

The device code is identical across transports; only the session/lifecycle API
changes. raw-gadget requires the caller to choose endpoint addresses from
`query_endpoints()` before building the device; DCD is driven by calling
`poll()` in your USB task, with interrupts only posting events; loopback has no
connection concept at all (`start()` = attach, `stop()` = detach). Isochronous
endpoints also keep the same device code: DCD submits one packet per frame,
paced by the controller's SOF, while USB/IP, usbredir and loopback use the
device stack's software pacer (the transport declares this automatically, so a
device can move between backends unchanged). The software pacer is a passive
scheduler driven by an `IsoSchedulerDriver`: PC builds use the built-in
`std::thread` driver; an RTOS application can call
`VirtualDeviceUrbBridge::set_iso_scheduler_driver` with its own timer/task driver
and avoid `std::thread` entirely.

#### DCD interrupt → USB task wakeup

`dcd::DcdBackend` owns no thread: `start()`/`stop()`/`poll()` must be called from
the same USB task, while the controller interrupt only calls `post_*`. Two
optional hooks in `DcdOptions` wake that task:

- `notify_from_isr(context)`: called by `post_*` after the event is queued
  (including queue overflow), in interrupt context. It must be ISR-safe (no
  blocking, no allocation). On FreeRTOS use `xSemaphoreGiveFromISR` /
  `vTaskNotifyGiveFromISR`.
- `notify_task(context)`: called when a device-model completion arrives. It may
  run in the task/thread that submitted the completion, so use the normal
  (non-ISR) `xSemaphoreGive` / `vTaskNotifyGive` there.

`poll()` returns true if it processed at least one event or completion;
`has_pending_work()` tells the task whether more work is queued. Both hooks
share `notify_context`. Typical loop:

```cpp
while (!gadget.stop_requested()) {
    if (!gadget.has_pending_work()) {
        wait_for_notify();
    }
    while (gadget.poll()) {
    }
}
```

The wakeup is latched by a binary semaphore/task notification, so an event
arriving between `has_pending_work()` and the actual sleep is not lost.

### 🧩 Extending Functionality

For a complete guide with both implementation approaches and full code examples, see
[docs/custom-device.md](docs/custom-device.md).

For zero heap allocation at runtime on MCU / DCD, including build options and how to
verify with the heap guard, see [docs/zero-heap.en.md](docs/zero-heap.en.md).

To implement custom USB devices:

1. Define descriptors with `usbipdcpp::UsbDevice`
2. Create the device-level `DeviceHandler` (standard requests, descriptors,
   configuration state) and bind interface handlers to it
3. Handle interface-specific operations with `VirtualInterfaceHandler`, and implement the logic of the endpoints inside
   the interface

For interface definitions, prefer each handler's `make_interface` factory — it creates the interface with the exact
endpoints the handler expects (a hand-written `UsbInterface` can mismatch internal assumptions of the interface handler).
The factory returns a descriptor template only and does NOT bind the handler: interface handlers hold a reference to
their interface, so binding happens after the device-level handler is created (interface in `device->interfaces`,
address stable) via `device_handler->bind_interface<T>(index, ...)`.
`UsbDevice` itself can always be constructed manually for full control.

`DeviceHandler` already implements the standard requests, so a simple device
only needs its interface handlers; there is no separate "simple handler" class.

> **Note**: `VirtualInterfaceHandler::on_connection()` / `on_disconnection()`
> are the per-session hooks. Start workers/timers in the former and stop them in
> the latter; after `on_disconnection()` returns, the interface must not call
> `notify_in_ready()` / `notify_out_ready()` or touch transport buffers.

### 🔤 Customizing USB Strings

Call `change_string_*` on your device handler **before** exporting the device, i.e. before
`setup_interface_handlers()`:

**Device-level strings** (via `DeviceHandler`):
```cpp
device_handler->change_string_manufacturer(L"My Company");
device_handler->change_string_product(L"My USB Device");
device_handler->change_string_serial(L"1234567890");
device_handler->change_string_configuration(L"My Configuration");
```

**Interface string** (iInterface): stored in `UsbInterface::interface_string` and rendered into
the device string pool during `setup_interface_handlers()`. Identical names share one string
index (UVC VC/VS must stay identical; setup rejects mismatched names), and an empty string means
no iInterface. Built-in handler factories fill in default names; customize without subclassing
by changing the interface model before export or via `VirtualDeviceBuilder`:
```cpp
interfaces[0].interface_string = L"My HID Interface";

auto result = VirtualDeviceBuilder("1-1", 0x1234, 0x5678)
                      .add<KeyboardHandler>(0x81)
                      .set_interface_string(0, L"My HID Interface")
                      .build();
```
Interface handlers can allocate extra class-specific strings (e.g. MAC address) in
`on_setup_interface_handlers()` through `get_string_pool()`. Device-level `change_string_*`
methods delegate to the device's internal `StringPool` and will throw if the string index is
invalid.

---

## 🔌 Physical USB device forwarding (libusb)

Besides virtual devices, the library can export **real USB devices attached to
this machine**. The libusb backend is the host-side counterpart of the device
model: instead of generating descriptors and class responses itself, it opens
the physical device, claims its interfaces and forwards every URB to it. The
client sees the real device (VID/PID/descriptors/serial) and talks to it exactly
as if it were plugged in locally.

Unlike the kernel USB/IP server (`usbip_host` / `vhci_hcd`), this runs entirely
in user space: the exporting machine needs no USB/IP kernel module at all, and on
Linux a udev rule (or membership in the `plugdev` group) for `/dev/bus/usb` is
enough — no root is required. This is what makes forwarding possible on Android,
which ships no USB/IP kernel modules (use the termux-usb fd path).

It plugs into the same `Server`, so physical and virtual devices can share one
listening port and one device table.

### 🚀 Minimal example

```cpp
#include <asio.hpp>
#include <libusb-1.0/libusb.h>

#include "usbipdcpp/transport/usbip/LibusbServer.h"

using namespace usbipdcpp;
using namespace usbipdcpp::usbip;

int main() {
    libusb_init(nullptr);

    LibusbServerConfig config;
    config.auto_bind_hotplug = true; // bind devices inserted while the server runs
    LibusbServer server(config);

    asio::ip::tcp::endpoint ep{asio::ip::tcp::v4(), 53240};
    if (auto ec = server.start(ep); ec) {
        return 1;
    }

    server.bind_existing_devices();   // export every device already plugged in
    // Or bind one device by busid:
    // auto dev = LibusbServer::find_by_busid("1-2");
    // if (dev) server.bind_host_device(dev); // takes ownership of the reference

    // On the client: usbip -t 53240 attach -r <this-host> -b 1-2
    std::cin.get();
    server.stop();
    libusb_exit(nullptr);
}
```

`examples/libusb_server` is a ready-made interactive program around this:
`l` lists host devices, `d` shows bound devices, `b <busid>` / `u <busid>`
bind/unbind, `s` shows the session count, `q` stops the server.
`--daemon` binds everything at startup and waits for SIGINT/SIGTERM.

### ⚙️ Behavior details

- **Lazy open**: `bind_host_device()` only reads descriptors and adds the
  device to the available list; the device is opened (and its interfaces
  claimed) when a client imports it. Descriptor failures are reported at bind
  time, interface-claim failures at import time.
- **Hot-plug**: with `config.auto_bind_hotplug = true`, devices inserted while
  the server runs are bound automatically. `set_hotplug_enabled(false)` must be
  called before `start()` on platforms without hot-plug support (Android
  without root).
- **Filtering**: `config.skip_hub` skips hubs (default true);
  `config.device_bind_filter(libusb_device*, descriptor)` adds custom
  VID/PID/class exclusion rules (return true = skip). Both apply to
  hot-plug and `bind_existing_devices()`.
- **Unbind / cleanup**: `unbind_host_device()`, `unbind_host_device_by_fd()` and
  dead-device removal call the executor's idempotent
  `dispose_host_resources()`: it releases claimed interfaces, reattaches the
  kernel driver, closes the handle and releases the `libusb_device` reference.
  `stop()` does the same for all bound devices, so the host gets its devices
  back. The caller-owned fd in fd mode is never closed. A normal session
  `stop()` only releases session resources and keeps the device for reconnect.
- **Removal**: `try_remove_dead_device(busid)` drops a device that disappeared
  (or stops its session if it is in use); `notify_device_removed(busid)` does
  the same when the OS tells you about the removal.
  `UrbExecutor::is_device_removed()` marks the device as permanently gone.

### 🔀 Mixing physical and virtual devices

`LibusbServer::get_server()` returns the underlying `Server`; add virtual
devices to it directly:

```cpp
server.get_server().add_device(virtual_device);
```

Both kinds are then reachable on the same TCP port. Keep busids unique: clients
attach by busid, and a virtual device's default busid (often `"1-1"`) can collide
with a real device's bus path. Give virtual devices a distinct busid before
mixing.

### 🔀 Exporting a physical device over other transports

`usbredir::LibusbServer` wires the libusb executor, event loop and usbredir
transport:

```cpp
libusb_init(nullptr);
usbipdcpp::usbredir::LibusbServer server;
server.set_device_removed_callback([] { /* unplugged */ });

usbipdcpp::libusb::HostDeviceError err;
if (!server.set_device_by_busid("1-2", err)) { /* err: invalid/descriptor/config/... */ }
if (auto ec = server.start({asio::ip::tcp::v4(), 4000}); ec) { /* bind failed */ }

// ... run ...
server.stop();
libusb_exit(nullptr);
```

Android / Termux uses `set_device_by_fd(fd)`. Unplug sends `device_disconnect`
before closing (ack only if the peer advertises it); without hotplug it is
detected on the next `NO_DEVICE`. ISO, bulk receiving, bulk streams and device
filtering are not supported and are answered with an error.

For a custom transport, `make_host_device()` builds the model, the caller runs
`libusb_handle_events`, then passes the device to `raw_gadget::Gadget`,
`loopback::Connection` or `usbredir::Server`. `find_by_busid()` is only a local
selector; usbredir has no busid. See `examples/usbredir_libusb`.

### 🖥️ Platform-specific notes

- **Linux / macOS**: install the libusb development package (Linux also needs
  read/write access to `/dev/bus/usb/...` — usually a udev rule, or run as
  root for testing).
- **Windows**: the device needs the WinUSB driver (e.g. via Zadig) before
  libusb can open it; see [Platform Notes](#platform-notes). For forwarding
  physical devices on Windows, [usbipd-win](https://github.com/dorssel/usbipd-win)
  is usually the better choice — this library's strength on Windows is virtual
  devices.
- **Android / Termux**: use the fd-based API
  `bind_host_device_with_wrapped_fd(fd)` (the fd comes from `termux-usb`), and
  disable hot-plug. See `examples/termux_libusb_server`.
- **ISO transfers**: `LibusbServerConfig::device_handler_config` selects the
  transfer-failure policy; the default disconnects the session on any
  `libusb_submit_transfer` failure (matching the Linux stub driver's pessimistic
  behavior). Devices that occasionally fail ISO submission (some Android
  devices) can switch to the gentler policy.

---

## Examples

Examples 1–22 export their devices over USB/IP. Examples 23–28 demonstrate the
other transports (raw-gadget, loopback, usbredir) with the same device model.

### 🧪 Virtual devices and libusb (USB/IP)

**1. libevdev_mouse**

   Through libevdev library, in an OS which supports evdev, by reading `/dev/input/event*`, simulate a usbip mouse
   to implement forwarding local mouse signals.
**2. mock_mouse**

   A relative mouse example based on `RelativeMouseHandler`. By default, it toggles the left button
   every second. With the `--circle` flag, the cursor traces a circular pattern.
**3. mock_keyboard**

   A keyboard demonstration using the `KeyboardHandler` class which simulates pressing and releasing
   the 'A' key every second. Built-in Consumer Control support (volume, play/pause, etc. media keys).
**4. mock_gamepad**

   A gamepad demonstration using the `GamepadHandler` class. Rotates the D-pad through 8 directions,
   sweeps the left analog stick in a circle, and toggles button 0 on/off.
**5. mock_cdc_acm**

   A virtual serial port (CDC ACM) demonstration. Shows bidirectional data transfer over USB bulk endpoints.
**6. mock_cdc_throttle**

   A virtual serial port (CDC ACM) demonstrating **OUT NAK throttling**: over a fixed `--window-sec`
   window it accepts at most `--limit-bytes` bytes; once the budget is consumed the device stalls
   reception (OUT NAK — the host URB hangs) until the window lapses, then resumes and drains the
   queued requests. The handler also counts received `'1'` characters and reports the running tally
   to the host every half-window as `<count>\n`. Usage: `mock_cdc_throttle -l 64 -w 5`.
**7. multi_devices**

   A demonstration with 10 virtual HID devices. Shows how to create multiple devices using a factory pattern.
**8. absolute_mouse**

   Absolute coordinate mouse virtual device example providing complete mouse operation API:
   - **Screen coordinate API**: Position using pixel coordinates, set screen bounds via `set_screen_bounds()`
   - **HID raw coordinate API**: Methods with `_raw` suffix for direct HID coordinate manipulation (0-32767)
   - **Movement functions**: `move(from, to)` and `humanized_move(from, to)` accept start and end points
   - **Drag functionality**: `drag(from, to)` and `humanized_drag(from, to)` with left button pressed
   - **Button operations**: Left, right, middle button, click, double-click
   
   `set_screen_bounds(x1, y1, x2, y2)` working principle:
   - Defines screen coordinate boundary range, e.g. `bounds(0, 0, 1920, 1080)` means screen range [0, 1920] × [0, 1080]
   - Screen coordinates are linearly mapped to HID coordinates [0, 32767]
   - Coordinates outside bounds are clamped to boundary values
   - Note: Windows host doesn't accept HID (0, 0), avoid screen coordinates at (x1, y1) boundary

**9. libusb_server**

   A usbip server which can forward all local usb devices, has a extremely simple commandline, type `h` for helps
   and can be used to choose which device to forward. Sharing one usbip server with virtual devices:
   `LibusbServer` composes an internal `Server`; physical devices enter its device table via bind, while
   virtual devices are added with `get_server().add_device(...)` into the same `Server` — one listening port
   can then export both kinds (the `Server` is backend-agnostic). When mixing, keep busids unique: clients
   attach by busid, and a virtual device's default busid (often "1-1") may collide with a real device's
   bus number — `add_device` rejects such a collision (returns `AlreadyBound`), so give virtual devices
   a non-conflicting busid.
**10. mock_msc**

   A virtual USB Mass Storage (flash drive) device backed by a disk image file or
   a pure in-memory backend.
   Supports BOT (Bulk-Only Transport) protocol and common SCSI commands (INQUIRY, READ CAPACITY,
   READ(10), WRITE(10), MODE SENSE, etc.). The `StorageBackend` abstraction allows swapping the
   underlying storage — the example uses `RawImageBackend` with memory-mapped file I/O by default
   and `MemoryBackend` with `--memory-mb`, and custom backends (e.g. qcow2) can be plugged in via
   polymorphism.

   Usage: `mock_msc [-i disk.img] [--memory-mb N] [--super] [--transport usbip|raw-gadget]`
   (defaults to `disk.img`, 4096 blocks × 512 bytes = 2 MiB; `--memory-mb` selects a
   RAM-backed device of N MiB and ignores `--image`). With
   `--transport raw-gadget` the same binary enumerates the device on the local
   UDC (`--udc`/`--driver`, default `dummy_udc.0`/`dummy_udc`) with no USB/IP;
   `--super` only applies to USB/IP.

   **Enabling discard/TRIM (punching holes)**:

   The Linux kernel skips VPD queries for USB storage devices by default, so UNMAP commands are never sent.
   Enable it on the client side:

   ```bash
   # Find the device SCSI path
   ls /sys/class/scsi_disk/
   # Write unmap to the path found (replace X:0:0:0 with the actual value)
   echo unmap > /sys/class/scsi_disk/X:0:0:0/provisioning_mode
   ```

   Or make it persistent with a udev rule:
   ```bash
   # /etc/udev/rules.d/50-usb-ssd-trim.rules
   ACTION=="add|change", SUBSYSTEM=="scsi_disk", ATTR{provisioning_mode}="unmap"
   ```

   After enabling, trigger discard manually with `sudo fstrim -v /mountpoint`,
   or schedule it with `sudo systemctl enable fstrim.timer`.

**11. mock_uvc**

   A virtual UVC camera using `ColorBarSource` to output a 320×240 YUY2 color bar test pattern.
   Demonstrates the `UvcVideoControlHandler` + `UvcVideoStreamingHandler` + `VideoSource` combination.
   Functional on both Linux and Windows.

**12. mock_uvc_ffmpeg**

   A virtual UVC camera that reads video files via FFmpeg as the video source. Supports any format
   decodable by FFmpeg (MP4, MKV, AVI, etc.), with optional MJPEG/H264 passthrough mode.

   Usage: `mock_uvc_ffmpeg --video video.mp4` (add `--passthrough` for MJPEG/H264 passthrough)

   Requires FFmpeg libraries (libavformat, libavcodec, libswscale, libavutil).

**13. mock_audio**

   A virtual USB microphone (UAC 1.0). Demonstrates the
   `UacAudioControlHandler` + `UacAudioStreamingSourceHandler` + `AudioSource` combination
   (Feature Unit mute/volume control, sampling rate negotiation, ISO PCM streaming).

   Three audio sources are available:
   - Sine wave test tone (default): `--freq 440 --amp 50`
   - Fourier series synthesis: `--harmonics "440:50,880:25"` (frequency Hz : amplitude % [: phase in radians])
   - Audio file playback: `--audio music.mp3` (WAV/MP3/FLAC/OGG via miniaudio, loops by default;
     requires miniaudio to be installed, skipped automatically when not found)

   Usage: `mock_audio --rates 48000,16000,8000` (the first is the initial rate)

**14. mock_speaker**

   A virtual USB speaker (UAC 1.0, ISO OUT receive direction). Demonstrates the
   `UacAudioControlHandler` + `UacAudioStreamingSinkHandler` + `AudioSink` combination
   (Feature Unit mute/volume control, sampling rate negotiation, ISO OUT PCM consumption).

   Three consumption modes:
   - Local playback (default): via miniaudio, requires miniaudio to be installed,
     skipped automatically when not found
   - WAV recording: `--output out.wav` (writes received PCM to a WAV file, no miniaudio needed)
   - Discard counting (no miniaudio and no `--output`): only counts received bytes

   Usage: `mock_speaker --rates 48000,44100,96000 --channels 2` (the first is the initial
   rate; playback device via `--device <name>`, default = system default)

**15. termux_libusb_server**

   A usbip server which can be used at termux in non-root Android device, execute it by
   `termux-usb -e /path/to/termux_libusb_server /dev/bus/usb/xxx/xxx`

   Since termux-usb only supports passing in one fd, multiple servers can be started on different ports to support multiple devices.
   Use the `USBIPDCPP_LISTEN_PORT` environment variable to specify the listening port.

   For the usage of termux-usb, you can refer to the relevant documentation on the official Termux website.

**16. multi_interface_hid**

   A demonstration of a composite USB device combining **two HID interfaces** (mouse + keyboard) on a single device.
   Shows how to create multi-interface virtual devices using `DeviceHandler` + `bind_interface`.

**17. mock_pipe**

   A generic virtual pipe device (vendor-specific class, bulk IN + bulk OUT). Demonstrates the
   `PipeDevice` API: blocking `read()` / `write()` like a file stream over the virtual
   device's endpoints (FunctionFS-style FIFO semantics; control requests are also delivered
   through `read()` as `PipeXfer` with `setup_req`).

**18. mock_pipe_hid**

   A HID keyboard implemented with the generic `PipeDevice` (no `KeyboardHandler` needed) —
   the tutorial example for "implement any bulk/interrupt device with read/write only".
   The key steps for a HID device:

   ```cpp
   // 1. Create the pipe interface and bind it to the device-level handler
   PipeDevice pipe;
   auto pipe_interface = pipe.add_interface(device->interfaces[0]);
   auto device_handler = device->with_device_handler<DeviceHandler>();
   device_handler->bind_interface(0, pipe_interface);
   device_handler->setup_interface_handlers();
   // 2. HID descriptor (0x21) appended after the interface descriptor — required by drivers
   pipe.set_class_specific_descriptor({0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x3F, 0x00});
   // 3. Report descriptor (0x22) served on GET_DESCRIPTOR
   pipe.set_custom_descriptor(0x22, keyboard_report_descriptor);
   // 4. Data plane: blocking read/write on the endpoint
   pipe.write(PipeXfer{.ep = 0x81, .data = {0x00, 0x00, 0x04, 0, 0, 0, 0, 0}}); // press 'A'
   ```

   Control requests (GET_REPORT / SET_REPORT etc.) arrive through `read()` as `PipeXfer` with
   `setup_req`; answer IN requests with `write(PipeXfer{.ep = 0, .data = ...})`.

**19. mock_ecm**

   A virtual Ethernet adapter (CDC ECM, shows up as a network card on the host). Two backends:

   - Default: user-space `EthernetEchoBackend` — answers ARP/ICMP/TCP echo in pure user
     space (no root needed, works on all platforms)
   - `--tun <ifname>` (Linux/Android only, needs root): `TunBackend` routes the virtual NIC
     into this host's kernel network stack through a TAP interface (e.g. `usbip%d`), so
     ARP/ICMP/TCP and routing are handled by the real kernel

   Usage: `mock_ecm --tun usbip%d` then on the host `ip addr add 192.168.53.2/24 dev usbX`
   and `ping 192.168.53.1`. macOS has no TAP interface (utun is layer-3 only, tuntaposx is
   disabled on new systems), so `--tun` is not built there.

**20. libusb_windows_service**

   A **Windows Service** wrapper for the libusb server (Windows only). Uses the Windows SCM API to run
   `LibusbServer` as a background service with proper lifecycle management (start/stop via `net start`/`net stop`,
   or `sc.exe`). Supports automatic binding of all connected USB devices on startup.

**21. mock_rndis**

   A virtual Ethernet adapter (CDC RNDIS) — **driverless on Windows** ("Remote NDIS Compatible Device"),
   which is the key difference from `mock_ecm` (ECM needs a third-party driver on Windows). Same backends
   and usage as mock_ecm (default user-space echo, or `--tun <ifname>` on Linux/Android). The RNDIS
   control channel (INIT/QUERY/SET via CDC encapsulated commands), OID table and packet encapsulation
   follow the Linux kernel gadget implementation (f_rndis.c / rndis.c).

   Usage: `mock_rndis --tun usbip%d` then on the host `ip addr add 192.168.53.2/24 dev usbX`
   and `ping 192.168.53.1`.

**22. mock_webcam**

   A composite device combining a virtual **UVC camera + UAC microphone** in a single USB device — the
   real-world form of an external webcam, **driverless on Windows** (a "USB camera" and a "microphone"
   enumerate at the same time, like a physical webcam). The UVC group declares an IAD; the camera
   (ISO IN video frames) and the microphone (ISO IN audio) stream from the server simultaneously.

   Usage: `mock_webcam --width 640 --height 480 --fps 30 --rates 48000` (mock_uvc options
   `--width/--height/--fps` combined with mock_audio options `--freq/--rates/--channels/--amp/--harmonics/--audio`).

### 🔀 Other transports

**23. raw_gadget_keyboard**

   Exports the keyboard over the Linux **raw-gadget** transport: the device is enumerated on the
   local UDC (dummy_hcd or a real controller) and appears in `lsusb` / `/dev/input`, with no network
   and no USB/IP. Requires root and `/dev/raw-gadget`; the example first calls
   `raw_gadget::query_endpoints()` to pick endpoint addresses accepted by the UDC.

**24. raw_gadget_pipe**

   Same transport, a vendor-class bulk IN/OUT pipe (VID:PID `1234:5690`) that echoes every OUT
   payload back on IN and sends a periodic counter message. Used by
   `tests/e2e/linux/test_pipe.sh` with `E2E_TRANSPORT=raw-gadget`.

**25. loopback_keyboard**

   Drives the keyboard in-process through `loopback::Connection`: submits GET_DESCRIPTOR and
   interrupt-IN URBs directly to the handler and prints every completion. No server, no sockets,
   works on every platform.

**26. usbredir_pipe**

   Exports a bulk pipe over the **usbredir** protocol (device side) on TCP port 4000, for QEMU
   `-device usb-redir` / SPICE. Requires the usbredir transport to be built (system
   `usbredirparser`).

**27. usbredir_libusb**

   Exports a **physical USB device** over usbredir: `usbipdcpp::usbredir::LibusbServer`
   builds the device model, runs the libusb event loop internally and serves QEMU/SPICE.
   Run `usbredir_libusb --list` to see the local busids, then
   `usbredir_libusb --busid 1-2.3 --port 4000`.

**28. termux_usbredir**

   The Termux variant: `termux-usb` passes the device fd as `argv[1]`, and
   `LibusbServer::set_device_by_fd()` exports that physical device over usbredir.
   Without root there is no hotplug, so unplug is detected on the next transfer error.
   Usage: `termux-usb -e ./termux_usbredir /dev/bus/usb/001/002`; the listen port comes
   from `USBIPDCPP_LISTEN_PORT` (default 4000).

---

## 🏗️ Architecture Overview

The device stack (device model, transfer contracts, virtual-device handlers) is
transport-agnostic: it never includes USB/IP code. A transport layer implements
`TransferResponder` and pushes each request into `receive_urb`; the same device
can therefore be exported over USB/IP, usbredir, raw-gadget, DCD or loopback.

```mermaid
flowchart LR
    subgraph devices["Devices"]
        V["Virtual devices<br/>(HID / MSC / CDC / UAC / UVC)"]
        P["Physical devices<br/>(libusb)"]
    end
    subgraph core["Transport-agnostic core"]
        D["UsbDevice + handlers<br/>EP0 and standard requests"]
        C["Transfer contract<br/>URB in → completion out"]
    end
    subgraph transports["Transports"]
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

USB communication and network I/O are both resource-intensive operations. For the
USB/IP transport the architecture combines:

- **asio** for network I/O — connection acceptance is asynchronous (a coroutine-driven accept loop on the network thread)
- **synchronous blocking socket I/O** inside each session thread — simple to write and easy to reason about
- **libusb**'s async API for USB communications (physical devices)

### 🔄 Why USB/IP Session I/O Is Synchronous

In the USB/IP transport, an earlier version used C++20 coroutines for session data processing, but they were later replaced with synchronous blocking socket I/O for the following reasons:

1. **Architecture mismatch**: This project uses a "per-connection-one-thread" model, where each client connection has its own thread and `io_context`. The core advantage of coroutines is "single-threaded multi-tasking", which cannot be leveraged in this architecture.

2. **Code complexity**: The coroutine and non-coroutine versions had nearly identical logic, but maintaining two sets of code increased maintenance burden.

3. **Compilation overhead**: Coroutine-related template instantiation significantly increased compilation time.

4. **ESP32 considerations**: For embedded platforms, FreeRTOS native tasks are preferred over coroutines, or a single-threaded event loop architecture should be used instead.

The accept loop on the network thread (`Server::do_accept`) still uses a single coroutine — it is simple and self-contained, so none of the concerns above apply to it.

If future requirements demand supporting hundreds or thousands of concurrent connections, refactoring to a single `io_context` + coroutine model could be considered, where coroutine benefits would truly shine.

### 📦 Why USB/IP Bulk OUT Is Not Chunked

The libusb backend used to support bulk OUT chunking (both pipeline and bounded modes); both have been removed. Bulk OUT is always read in full and submitted as a single `libusb_submit_transfer`. Reasons:

1. **No throughput gain.** Measurements show whole-URB submission is on par with or faster than chunking; 1KB chunks split one URB into over a thousand libusb transfers and are clearly slower. Adding network RTT, bandwidth limits, or a slow device produced no reproducible gain either.
2. **It breaks error atomicity.** With separate libusb transfers, when one chunk fails the others may already have been taken by libusb/HCD and be in flight; `libusb_cancel_transfer` is best-effort and cannot stop packets already sent, so the device can observe a byte stream with a hole. A single URB is managed by the kernel as a whole and stops sending after an error; chunking cannot provide that. The aggregated `actual_length` also cannot express the valid prefix before the error.
3. **It does not reduce memory usage.** The pipeline's in-flight chunks grow with the URB and are no smaller than a whole URB. Only bounded mode limits total memory, but it makes the receiver wait for the whole OUT to finish, which deadlocks devices that require host processing of a later IN before the OUT can complete (e.g. J-Link).
4. **Huge URBs are unrealistic anyway.** usbfs is subject to `usbfs_memory_mb` (16MB per user by default), and multi-megabyte bulk OUT URBs are rare in real drivers.

Embedded backends that need small buffers should implement their own `TransferOperator` (allocating from their own storage, e.g. DCD endpoint buffers) instead of splitting URBs in the USB/IP layer.

### 🧱 Dependencies

| Dependency | Required | Description |
|------------|----------|-------------|
| asio | Optional | Network I/O for USB/IP and usbredir; also used by the virtual-device frame scheduler |
| spdlog | ✅ | Logging library |
| libusb-1.0 | Optional | For physical USB device forwarding |
| usbredirparser | Optional | Device-side usbredir transport |
| libevdev | Optional (Linux) | For evdev-based input device forwarding |
| cxxopts | Optional | For building example applications |
| GTest | Optional | For building tests |
| miniaudio + stb | Optional | For mock_audio audio file playback (`--audio`) and mock_speaker local playback (header-only) |

raw-gadget, DCD and loopback require no third-party dependency; raw-gadget only
uses the Linux kernel UAPI (`/dev/raw-gadget`), while DCD gets hardware access
from the integrator's vendor SDK.

### 🖥️ Platform Support

| Platform | Virtual Devices | Physical Devices (libusb) | Transports | Notes |
|----------|-----------------|---------------------------|------------|-------|
| Windows | ✅ | ⚠️ Requires WinUSB driver | USB/IP, usbredir, loopback | Ideal for virtual HID devices |
| Linux | ✅ | ✅ | USB/IP, usbredir, raw-gadget, DCD, loopback | Full support |
| macOS | ✅ | ✅ | USB/IP, usbredir, loopback | Full support |
| Android (Termux) | ✅ | ✅ via termux-usb | USB/IP, usbredir, loopback | Non-root access supported |
| ESP32 | ✅ | ✅ | USB/IP (network) | Use ESP-IDF with asio component |

usbredir additionally needs the platform's `usbredirparser` development package
(on Termux: `pkg install libusbredir`); when it is missing the component defaults
to OFF.

### 🧬 Core Classes

| Class | Description |
|-------|-------------|
| `usbip::Server` | USB/IP server: device list and connection acceptance |
| `usbip::Session` | USB/IP client connection, handles the USB/IP protocol |
| `loopback::Connection` | In-process transport: submit URBs directly to a device |
| `raw_gadget::Gadget` | Linux raw-gadget transport: enumerate a device on the local UDC |
| `dcd::DcdBackend` | MCU device-controller backend: present a device on the MCU's USB device port |
| `dcd::DcdOps` | Hardware interface implemented by the integrator (EP0/endpoint I/O, halt, set_address, ...) |
| `usbredir::Server` | usbredir device side for QEMU / SPICE |
| `UsbDevice` | USB device descriptor and configuration |
| `UrbExecutor` | Transport-side contract implemented by every exported device (`start`/`stop`, URB submission, cancellation) |
| `DeviceHandler` | Device-level model: standard requests, descriptors, configuration state, endpoint routing |
| `VirtualDeviceUrbBridge` | `UrbExecutor` implementation that translates URBs into `DeviceHandler` endpoint calls |
| `LibusbUrbExecutor` | `UrbExecutor` implementation for physical devices via libusb |
| `usbip::LibusbServer` | Server wrapper for physical USB device forwarding via USB/IP |
| `usbredir::LibusbServer` | Server wrapper for physical USB device forwarding via usbredir |
| `StringPool` | Per-device USB string descriptor table (owned by `DeviceHandler`) |

### 🗑️ USB/IP Device Removal Semantics

Once a device is physically removed (`UrbExecutor::is_device_removed()` returns true; a backend calls `notify_device_removed()` when it receives a system removal event):

- **Discarded on release**: when a session disconnects or `stop()` is called, the device is dropped from the "in use" list and **not** returned to the available list—the backend only sweeps the list at the moment the device disappears, so putting it back would leave a zombie that nothing ever cleans up (it would just fail to open on the next import).
- **Imports always fail**: an already-removed device still lingering in the list fails to open on import and is discarded afterwards.
- No background sweeping or session-exit fallback cleanup is therefore needed—zombies never arise in the first place.

### 🚚 Transfer Data Carrier

Transfer data is managed via [`TransferHandle`](include/usbipdcpp/core/transfer/TransferHandle.h), an RAII wrapper that automatically frees the transfer handle on destruction. Supports move semantics for ownership transfer. Note that `release()` gives up ownership and requires manual cleanup.

### 🧰 Utility Classes

| Class | Description |
|-------|-------------|
| `ObjectPool<T, Storage, ThreadSafe, LifeManager, Reset>` | Object pool with pluggable storage: `StaticObjectPool<T, N, ...>` (fixed capacity, no heap allocation) and `DynamicObjectPool<T, ...>` (capacity set at runtime via constructor). Supports custom create/destroy/reset policies. alloc O(1), free O(log n). |

### 🎛️ Virtual Device Classes

| Class | Description |
|-------|-------------|
| `DeviceHandler` | Device-level handler: standard requests, descriptors, configuration state, endpoint routing |
| `VirtualDeviceBuilder` | Multi-function assembly: interface numbering, device-class arbitration, IAD registration |
| `VirtualInterfaceHandler` | Base class for implementing virtual USB interfaces |
| `HidVirtualInterfaceHandler` | Base class for HID devices (mouse, keyboard, etc.) |
| `AbsoluteMouseHandler` | Absolute-coordinate mouse with screen-to-HID mapping and smooth movement |
| `RelativeMouseHandler` | Relative-coordinate mouse with delta accumulation, 5-button + wheel |
| `KeyboardHandler` | USB HID keyboard with media keys (Consumer Control) |
| `GamepadHandler` | USB HID gamepad: 16 buttons, D-pad, 4 analog axes |
| `DigitizerHandler` | USB HID touchscreen with pressure support |
| `MscBulkOnlyHandler` | USB Mass Storage BOT handler with SCSI command support |
| `StorageBackend` | Abstract block storage backend interface for MSC devices |
| `RawImageBackend` | Memory-mapped file storage backend (cross-platform) |
| `MemoryBackend` | In-memory block storage backend for MSC testing |
| `CdcAcmCommunicationInterfaceHandler` | CDC ACM communication interface handler |
| `CdcAcmDataInterfaceHandler` | CDC ACM data interface handler |
| `UvcVideoControlHandler` | UVC VideoControl interface (camera controls, status interrupt) |
| `UvcVideoStreamingHandler` | UVC VideoStreaming interface (PROBE/COMMIT, ISO video streaming) |
| `VideoSource` | Abstract video source interface for UVC devices |
| `ColorBarSource` | Test pattern video source (color bars) |
| `UacAudioControlHandler` | UAC AudioControl interface (Feature Unit mute/volume control) |
| `UacAudioStreamingSourceHandler` | UAC AudioStreaming interface (ISO PCM streaming) |
| `AudioSource` | Abstract PCM audio source interface for UAC devices |
| `UacAudioStreamingSinkHandler` | UAC AudioStreaming interface (ISO OUT PCM consumption, speaker direction) |
| `AudioSink` | Abstract PCM sink interface for the virtual UAC speaker |
| `SineWaveSource` | Sine wave test tone audio source |
| `FourierSource` | Fourier series synthesis audio source (multiple harmonics with per-harmonic phase) |
| `AudioFileSource` | Audio file source for the mock_audio example (WAV/MP3/FLAC/OGG via miniaudio, resampling, looping; in examples/mock_audio/) |
| `EcmCommunicationInterfaceHandler` | CDC ECM communication interface (ethernet link/status notifications) |
| `EcmDataInterfaceHandler` | CDC ECM data interface (ethernet frame I/O) |
| `NetworkBackend` | Abstract network backend for the virtual ethernet adapter (frame RX/TX + statistics) |
| `EthernetEchoBackend` | User-space echo backend for mock_ecm (answers ARP/ICMP/TCP echo, no root) |
| `TunBackend` | Linux TAP backend: routes virtual NIC frames into the host kernel network stack (Linux/Android only, needs root) |
| `RndisCommunicationInterfaceHandler` | CDC RNDIS communication interface (encapsulated command channel, RNDIS state machine + OID table) |
| `RndisDataInterfaceHandler` | CDC RNDIS data interface (RNDIS_MSG_PACKET encapsulation/decapsulation, frame I/O) |

### 🧭 Class Hierarchy

```
UrbExecutor                      (transport-side contract)
├── VirtualDeviceUrbBridge       (virtual devices: URB -> endpoint calls)
└── LibusbUrbExecutor            (physical devices via libusb)

DeviceHandler                    (device-level model)
└── VirtualInterfaceHandler      (per-interface HID/CDC/MSC/UAC/UVC ...)
```

### 🧵 USB/IP Transport Threading Model

Threads used by a USB/IP server instance:

1. **Network I/O thread**: One per `Server` — runs `asio::io_context::run()` with the accept coroutine, waiting for client connections
2. **Session thread**: One per connection — a detached, self-owned thread running synchronous blocking socket I/O and device handler calls
3. **Sender thread**: One per active connection — drains the response queue and writes to the socket
4. **libusb event thread**: `libusb_handle_events()` loop, used by the libusb-backed servers (`usbip::LibusbServer` and `usbredir::LibusbServer`)
5. **Main thread**: Calls `start()` / `stop()` and controls the server

Each connection has its own session and sender threads so that blocking operations on one connection (e.g. device synchronization) never stall
other connections. The session main thread detaches and owns itself; the sender thread is joined during session teardown.

`start()` / `stop()` can be called repeatedly to restart the server. `stop()` closes the listener, interrupts every active session, and waits for
all active sessions to finish teardown and destruction (including joining each sender thread and stopping its device handler) before returning —
safe to destroy the `Server` afterwards. Session main threads are detached, so this waits for session destruction completion rather than
`join`ing those threads.

Data flows through the system without blocking:

```
Client → session thread (read URB) → device handler → sender thread (write response) → Client
```

This architecture achieves high CPU efficiency by minimizing thread contention.

### 🛠️ Virtual Device Implementation

Virtual device handlers should:

- Avoid blocking the transport thread (`on_in` / `on_out` / `on_control` run on
  the transport layer's service context)
- Process requests in worker threads when they cannot complete synchronously,
  then call `notify_in_ready()` / `notify_out_ready()`
- Never submit responses themselves — the executor (USB/IP bridge, DCD backend,
  ...) owns the `TransferResponder` and the URB handles

#### Why IN URBs Are Parked

The client sends URBs and may have several in flight per endpoint. When a
virtual device has no data ready, `on_in` returns `InResult::no_data()` and the
the transport layer parks that URB in a per-endpoint FIFO. When the device calls
`notify_in_ready()`, the parked URBs are retried in order. This reproduces the
"store URBs in order" behaviour of a real controller without exposing queues to
the device class.

#### USB 3.0 (SuperSpeed) support scope

A virtual device exported as `UsbSpeed::Super`/`SuperPlus` enumerates on the
Linux `vhci_hcd` SuperSpeed roothub (verified end to end with `mock_msc
--super`: the device reports 5000 Mb/s and MSC reads/writes work).

The device framework implements the USB 3.0 requirements a device must satisfy:

- Device descriptor: `bcdUSB` is at least 0x0300 and `bMaxPacketSize0` is the
  exponent 9 (512 bytes) whenever the device operates at SuperSpeed.
- Configuration descriptor: a SuperSpeed Endpoint Companion descriptor (§9.6.7)
  follows every non-EP0 endpoint; bulk `wMaxPacketSize` is 1024 and
  interrupt/isochronous endpoints with `bMaxBurst > 0` also report 1024;
  `wBytesPerInterval` covers `(bMaxBurst+1)` packets; `bMaxPower` uses 8-mA
  units instead of 2-mA.
- BOS: the USB 2.0 Extension descriptor sets the LPM bit (§9.6.2.1), and the
  SuperSpeed capability reports non-zero U1/U2 exit latencies (all-zero makes
  Linux disable LPM).
- `SET_SEL` (§9.4.12) and `SET_ISOCH_DELAY` (§9.4.11) are accepted and stored;
  `SET/CLEAR_FEATURE(U1_ENABLE/U2_ENABLE)` are honored in the Configured state
  and reflected in GET_STATUS(Device) bits 2/3.
- Device_Qualifier and OtherSpeedConfiguration are not returned (§9.4.3).

Remaining limits:

- Bulk streams (`MaxStreams`) and isochronous `Mult` are not supported, so the
  companion descriptor always reports 0 for them.
- `LTM_ENABLE` and `FUNCTION_SUSPEND` still STALL: the BOS capability does not
  advertise LTM, and there is no function-suspend state machine.
- SuperSpeedPlus (USB 3.1) BOS capability descriptors are not emitted; the USB
  3.0 specification is the only reference used.
- Burst/stream parameters are not carried by USB/IP; they only affect how the
  host schedules transfers.

## Platform Notes

### 🪟 Windows: libusb requires driver replacement

Using libusb servers on Windows requires driver replacement:

1. Use [Zadig](https://zadig.akeo.ie/) to install WinUSB driver
    - Select target device (enable "List All Devices" if missing)
    - ⚠️ **WARNING**: Replacing mouse/keyboard drivers may cause input loss
2. After use, revert drivers via:
    - `Win+X` → Device Manager → Select device → Roll back driver

Due to this complexity, we recommend [usbipd-win](https://github.com/dorssel/usbipd-win) for physical devices on
Windows.  
This project is ideal for implementing **virtual USB devices** on Windows.

### 📉 USB/IP connection resource limits

The server applies no idle timeout and has no maximum session count: the USB/IP protocol has
no keep-alive, so a connection may legitimately stay idle for a long time. A client that
connects and stops sending keeps its receiver/sender threads until the TCP connection is
closed. Deployments reachable from untrusted networks should cap concurrent connections at
the accept/firewall layer; `set_connection_filter()` can be used for source filtering.

---

## 📖 Background

The project started with a narrow need: forward a local USB device to another
machine over the network **without root and without kernel USB/IP modules**
(`usbip_host` / `vhci_hcd`). Android ships no USB/IP kernel modules, and the
kernel USB/IP server requires root to bind a device, so the kernel route was not
an option there. No ready-to-use library existed, so this project implemented a
user-space server on top of libusb.

Once the data path went over the network, exporting software-defined devices was
the natural next step. Virtual devices kept being added — HID, MSC, CDC ECM /
RNDIS, UAC, UVC, webcam and more — until the library had grown a complete
device-side stack: EP0, the standard requests, descriptors, strings, BOS/MS OS
and class requests.

People then started using it for work that only a device stack can do, which made
the real scope clear: it is not a USB/IP server that happens to have virtual
devices, but a user-space USB device stack, with USB/IP as one transport among
several. usbredir, raw-gadget and loopback followed from that.

## 🤝 Contributing

### Code Note

> 📝 **Language notice**: Public API documentation (doxygen) and runtime messages are in **English**. Internal implementation comments can be in **Chinese or English** — these are the only two languages used in this project. PRs in other languages will not be accepted.

### Branch Workflow

This project uses a single-`main`-branch workflow:

- Bug fixes and small changes go directly to `main`
- Larger or experimental work is done on a separate branch and merged back to `main` when ready
- External contributors: fork this repository and open a PR against `main`
- Releases: bump the version in `CMakeLists.txt`, commit and push, then push a `v*` tag — CI builds and publishes the packages automatically

---

## License

This project is licensed under [LGPLv3](LICENSE).

> **Attribution required**: No matter in what form you use this library — including source code
> reference, dynamic/static linking, derivative works, or redistribution in any product or
> service — you **must** display a clear attribution in a prominent place (e.g. the About /
> Acknowledgements section of your product, or your documentation):
>
> ```text
> This product uses usbipdcpp (https://github.com/yunsmall/usbipdcpp), licensed under LGPLv3.
> ```

usbipdcpp is a personal project, built and maintained as a labor of love in my spare time.
For a library like this, attribution is how most people find out it exists — which is why the
request above matters.

If you modify this library and wish to distribute it closed-source, please contact: yun_small@163.com

---

## 🌟 Who uses usbipdcpp

- [moonlight-qt](https://github.com/qiin2333/moonlight-qt) — macOS USB forwarding helper
  (`moonlight-usbd`), bundled in the macOS builds
- [moonlight-vplus](https://github.com/qiin2333/moonlight-vplus) — Android USB/IP export
  backend (`usbip-backend`)

Building something with usbipdcpp? A PR adding your project to this list is welcome — just
make sure you've displayed the attribution described under [License](#license).

---

## 🙏 Acknowledgements

This project builds upon these foundational works:

- [usbipd-libusb](https://github.com/raydudu/usbipd-libusb)
- [usbip](https://github.com/jiegec/usbip)
