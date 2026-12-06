# raw-gadget end-to-end (real UDC)

Presents `usbipdcpp` virtual devices on the local UDC through Linux raw-gadget,
exercising the whole path: query UDC endpoints → build the device → enumerate →
data plane.

Not registered in ctest: it needs kernel modules and root privileges, so it is
a manual check.

## Prerequisites

- Kernel built with `CONFIG_USB_RAW_GADGET=m` and `CONFIG_USB_DUMMY_HCD=m`
  (the self-built WSL kernel has both)
- `/dev/raw-gadget` is root-only by default; the commands below need root

```bash
sudo modprobe dummy_hcd
sudo modprobe raw_gadget
ls /sys/class/udc          # should contain dummy_udc.0
```

## Build

```bash
cmake --build build_wsl2 -j6 --target raw_gadget_keyboard raw_gadget_pipe
```

The binaries land in the build directory root: `build_wsl2/raw_gadget_keyboard`,
`build_wsl2/raw_gadget_pipe`.

## Manual check (keyboard)

```bash
# args: --udc UDC name (default dummy_udc.0), --driver UDC driver name
# (default dummy_udc); --no-demo only enumerates, no injected keys
sudo ./build_wsl2/raw_gadget_keyboard --udc dummy_udc.0
```

The program calls `query_endpoints()` first, picks an interrupt IN endpoint with
`EndpointPool` (`ep5in-int`, address 0x85 on dummy_hcd), enumerates the keyboard
on the local bus, then presses/releases the `a` key every 500 ms. `Ctrl+C` /
`SIGTERM` removes the device.

In another terminal:

```bash
# 1. device enumerated (USB ID is 1234:5679 from the program)
lsusb | grep 1234:5679

# 2. key events: locate the node through by-path (eventX numbers are unreliable)
ls /dev/input/by-path/
sudo evtest /dev/input/by-path/<keyboard event node>
# EVENT_KEY ... KEY_A press/release should keep appearing
```

When the program exits the device disappears from the bus:

```bash
lsusb | grep 1234:5679   # no output
```

## Automated e2e

The keyboard and the generic pipe are wired into the transport-parameterized
`tests/e2e/linux` scripts, reusing the same verification scripts:

```bash
sudo E2E_TRANSPORT=raw-gadget HID_EVENTS=1 bash tests/e2e/linux/test_keyboard.sh
sudo E2E_TRANSPORT=raw-gadget bash tests/e2e/linux/test_pipe.sh
```

See the "raw-gadget transport" section of `tests/e2e/linux/README.en.md`. The
default `E2E_TRANSPORT=usbip` behavior is unchanged.

## Troubleshooting

- `打开 /dev/raw-gadget 失败`: module not loaded, or not running as root.
- `USB_RAW_IOCTL_RUN 失败（UDC ... 不存在或被占用）`: no such UDC under
  `/sys/class/udc`, or another gadget is already bound to it.
- `UDC ... 上没有能承载端点 0x.. 的端点`: the device uses a fixed endpoint
  number the UDC does not provide. Call `query_endpoints()` first and build
  the device with the returned addresses; the examples already do that.
- Isochronous endpoints are unsupported: raw-gadget cannot express isochronous
  packet descriptors, and dummy_hcd does not provide ISO endpoints at all.
