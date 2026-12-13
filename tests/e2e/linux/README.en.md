# e2e End-to-End Tests

The test scripts in this directory run in WSL2 (Ubuntu): start a device →
connect through the system host stack → verify the virtual device's behavior
(network / serial / block device / HID / audio / video).

The default transport is USB/IP (mock server + `usbip attach`).
`test_keyboard.sh` and `test_pipe.sh` can also run with
`E2E_TRANSPORT=raw-gadget`: the device enumerates on the local dummy_hcd
through raw-gadget, with no network and no attach (see below).

> **Recommendation**: If possible, run these tests inside a VM (the physical
> Windows disks appear directly under /dev in WSL2 and can be damaged just the
> same), so that device enumeration, network changes, and block device
> operations do not disturb your daily environment on the physical machine.

## Dependencies

| Dependency | Purpose | Notes |
|---|---|---|
| WSL2 (Ubuntu) | Test environment | Scripts run inside WSL; invoke from Windows via `wsl -e bash` |
| Passwordless `sudo` | Required for usbip attach/detach | vhci writes to /sys as root; without passwordless sudo the scripts hang at password prompts |
| usbip client (`usbip`, must support `-t`) | attach/list/detach | Kernel usbip userspace tool; **must run with sudo** (distro packages may install it under `/usr/sbin`; just use whatever is in PATH) |
| Linux kernel vhci_hcd module | USB bus emulation | Confirm with `lsmod \| grep vhci`; attach fails if not loaded |
| Build artifacts (`build_wsl2/`) | mock server binaries | Build first with `cmake --build build_wsl2 -j6` (built inside WSL, deps via vcpkg) |
| python3 + pyusb (`python3-usb` package) | cdc_acm / pipe data-plane tests | These two scripts fail without it |
| alsa-utils (aplay/arecord) | audio / speaker tests | Scripts SKIP or fail if missing |
| ffmpeg | uvc capture test | SKIP if missing |
| v4l2-ctl (v4l-utils) | uvc format enumeration test | test_uvc_formats skips enumeration if missing (still verifies capture with ffmpeg) |
| mkfs.ext4 (e2fsprogs) | msc mount test | test_msc_mount SKIPs entirely if missing |
| evtest | HID (keyboard/mouse/gamepad) tests | Event stream capture |
| iproute2 / util-linux / coreutils | ss, lsblk, blockdev, truncate, cmp, etc. | Present by default in WSL |

## Before Running

1. **Build**: `cd <project root> && cmake --build build_wsl2 -j6` (run inside
   WSL; build dir per CLAUDE.local.md; never use all cores, max `-j6`)
2. **Confirm the vhci module is loaded**: `lsmod | grep vhci` — attach fails
   immediately if not
3. **Confirm sudo works and is passwordless**: `sudo -n true` should return 0
4. **Clean environment** (the scripts do this automatically at startup, but
   check before running manually):
   - No leftover listener on port 53240 (`ss -tln | grep 53240`)
   - No leftover devices in `/dev/input/by-path/`, `/dev/ttyACM*`,
     `/proc/asound/cards`
5. **Disk safety**: Confirm the device names of physical disks attached to WSL
   (`lsblk`). The mock_msc's new disk is double-confirmed by the script, but
   human interference (see "Forbidden") can defeat that confirmation

## Running

```bash
# Single test
bash tests/e2e/linux/test_msc.sh

# All tests (continues on failure, runs one by one)
bash tests/e2e/linux/run_all.sh
```

- Each script has its own work directory (`/tmp/usbip_e2e/<test name>`), logs
  under `<workdir>/logs/`; servers run in background via `setsid` and are
  cleaned up automatically at script end
- Scripts assume access to port 53240 on localhost (override with the `PORT`
  environment variable)
- mock server binaries are looked up in `build_wsl2/` by default (override
  with `BUILD_DIR`, e.g.
  `BUILD_DIR=/path/to/build_wsl2_asan bash tests/e2e/linux/test_msc.sh`)

## raw-gadget transport

With `E2E_TRANSPORT=raw-gadget`, `test_keyboard.sh` / `test_pipe.sh` prefer the
standalone `raw_gadget_keyboard` / `raw_gadget_pipe` examples, while the other
cases use `mock_<kind> --transport raw-gadget`: the device enumerates on the
local UDC (dummy_hcd) through Linux raw-gadget, with no port and no
`usbip attach`. The helper picks `raw_gadget_<kind>` when that binary exists
and otherwise falls back to `mock_<kind> --transport raw-gadget`.

Scripts with both transports: keyboard, pipe, mouse, gamepad, gamepad_out,
cdc_acm, cdc_throttle, ecm, rndis, multi_interface_hid, msc, msc_mount, and
stress_net.

```bash
sudo modprobe dummy_hcd raw_gadget
ls /sys/class/udc                    # should contain dummy_udc.0
ls -l /dev/raw-gadget                # root-only by default

# Needs root: /dev/raw-gadget is root-only
sudo E2E_TRANSPORT=raw-gadget HID_EVENTS=1 bash tests/e2e/linux/test_keyboard.sh
sudo E2E_TRANSPORT=raw-gadget bash tests/e2e/linux/test_mouse.sh
sudo E2E_TRANSPORT=raw-gadget bash tests/e2e/linux/test_cdc_acm.sh
sudo E2E_TRANSPORT=raw-gadget bash tests/e2e/linux/test_ecm.sh
sudo E2E_TRANSPORT=raw-gadget bash tests/e2e/linux/test_msc.sh
```

- Override the UDC name with `RAW_GADGET_UDC` (default `dummy_udc.0`) and the
  driver name with `RAW_GADGET_DRIVER` (default `dummy_udc`)
- `test_msc_interrupt.sh` and `test_msc_usb3.sh` skip raw-gadget: they depend
  on `usbip detach`/`attach` and on `--super` (SuperSpeed), respectively
- UVC/UAC cannot run this way because dummy_hcd provides no ISO endpoints
- Multi-device, reconnect and repeat-import stay USB/IP-only: they depend on
  usbip session semantics or need several devices on one bus, while a UDC hosts
  one gadget at a time
- In raw-gadget mode `test_pipe.sh` skips the `usbip port` assertion; the data
  plane is still verified by pyusb through usbfs (the host stack enumerates the
  device on the dummy_hcd bus)

## Forbidden During Tests

1. **Never mix querying and writing MSC devices in one command**: The U-disk
   script is strictly stepwise internally (confirm new disk → size check →
   write → read back). Do **not** manually run anything like
   `lsblk && dd if=/dev/sdX ...` — one command chaining a device query with a
   write — after attach. WSL has other physical disks attached; writing the
   wrong device destroys data
2. **Never use `pkill -f mock_xxx`**: `-f` matches the whole command line and
   will kill the shell running the tests (its command line contains
   `mock_xxx`). Use `pkill -x mock_xxx` (executable name; names over 15
   characters are truncated by the kernel — check the real name first with
   `ps -eo comm`)
3. **Never manually attach/detach other usbip devices mid-test**: This pollutes
   new-device discovery (block device comparison, dmesg delta, input device
   enumeration); the scripts may misidentify devices or time out
4. **Never occupy port 53240**: If another program holds the port, the server
   fails to start and attach connects to the *old* server (looks bizarre:
   attach succeeds but the device is stale)
5. **Never plug/unplug physical USB devices during tests**: A newly inserted
   physical disk / input device can be mistaken for a virtual one by the lsblk
   comparison / by-path enumeration — at best the test fails, at worst (a
   physical disk mistaken for the mock_msc disk) data is written to the wrong
   device
6. **Never manually kill a mock server mid-test**: The scripts manage server
   lifecycle; manual kills break their cleanup logic (detach, waiting for port
   release)
7. **Virtual-device e2e must go through the system host stack (`usbip attach`)**:
   e2e verifies that vhci + kernel drivers can actually use the device on a real
   system. Never bypass attach by speaking the USB/IP wire protocol directly
   (CMD_SUBMIT/RET_SUBMIT) — that only exercises protocol parsing, not device
   usability. Direct wire-format requests belong to unit tests of the handler
   data path (`tests/test_*`, whose entry point takes `UsbIpCmdSubmit` anyway),
   and cannot replace e2e

## Risks

- **Data corruption (highest risk)**: The MSC test writes to a block device.
  Script defenses: ① lsblk snapshot comparison before/after attach ② kernel
  dmesg device-name cross-check (both must agree) ③ `blockdev --getsize64`
  must equal the mock image size (2MiB = 2097152) — any mismatch **aborts
  immediately, no write is performed**. Violating the "Forbidden" rules
  bypasses these defenses
- **Leftover servers / stale sessions**: A mock process left over from a
  previous crash holds the port, so a new attach connects to the old device.
  The scripts handle this (sudo-kill the process on the port + wait for port
  release), but be careful when debugging manually
- **Bogus leftover tty nodes**: After detach, commands like `tee` can create
  `/dev/ttyACM0` as a regular file (not a character device); subsequent
  stty/read-write fail mysteriously. `wait_dev` only accepts character devices
  (`-c`) to avoid this; if stty reports "Inappropriate ioctl for device" during
  manual work, check `ls -la /dev/ttyACM*` to see whether it is a regular file
- **Serial canonical-mode trap**: Serial ports default to canonical mode
  (icanon), where reads return per *line* — with no newline, the reader never
  returns. The scripts use python to disable icanon/echo before reading and
  writing; when testing a serial port manually, first run
  `stty -F /dev/ttyACM0 -icanon -echo -icrnl -onlcr`
- **Sound card resources**: WSL2 has no physical sound card; audio/speaker
  depend on the USB sound card enumerated by vhci. The card number changes
  between consecutive tests; scripts fetch the current number live from
  `/proc/asound/cards`
- **ECM test changes networking**: test_ecm adds 192.168.53.2/24 to the enx
  interface and pings; the script cleans up the interface afterwards. Devices
  on the same subnet on the LAN could conflict during the run

## Per-Test Description

| Script | Device | Verification |
|---|---|---|
| test_cdc_acm.sh | Virtual serial port | python(termios) single-fd write/read, echo matches exactly |
| test_ecm.sh | Virtual NIC | enx interface + ping 192.168.53.1 |
| test_msc.sh | USB flash drive | lsblk+dmesg dual confirmation of new disk → size check → sector-100 write/read cmp → O_DIRECT single-sector write/read (exact one-packet OUT data phase); supports `E2E_TRANSPORT=raw-gadget` |
| test_msc_usb3.sh | USB flash drive (SuperSpeed) | mock_msc --super → speed=5000 / bcdUSB=3.00 → size check → read-only 8 sectors |
| test_msc_interrupt.sh | USB drive write interruption | detach while writing the block device; server survives, port stays open, re-attach works |
| test_keyboard.sh | HID keyboard | evtest captures KEY_A events; supports `E2E_TRANSPORT=raw-gadget` |
| test_keyboard_led.sh | HID keyboard LED | host writes capslock brightness → SET_REPORT(Output) → server-side LED state changes |
| test_mouse.sh | HID mouse | evtest captures REL motion events |
| test_absolute_mouse.sh | HID absolute mouse | enum only by default; with `HID_EVENTS=1` sends movement and captures EV_ABS (events stay inside the WSL VM and do not affect Windows; on bare-metal Linux they would move the local cursor) |
| test_gamepad.sh | HID gamepad | evtest captures gamepad events |
| test_gamepad_out.sh | HID gamepad rumble output | host writes hidraw (HID Output report) → kernel sends it over the interrupt OUT endpoint → server-side motor strength changes. The rumble report uses a vendor-defined usage page, so the kernel does not register a force-feedback device; hidraw is the standard system channel for such Output reports |
| test_cdc_throttle.sh | Serial (throttled) | ttyACM count report |
| test_pipe.sh | vendor pipe | pyusb bulk OUT→IN echo + periodic-send logs; supports `E2E_TRANSPORT=raw-gadget` |
| test_audio.sh | UAC microphone | arecord actually records for 2 s |
| test_audio_rates.sh | UAC sample-rate switching | Records at 48k/44.1k back and forth, verifies 440 Hz tone |
| test_speaker.sh | UAC speaker | aplay plays a 440 Hz sine; received WAV compared at content level (frequency / extrema count) |
| test_uvc.sh | UVC camera | ffmpeg actually captures 5 frames |
| test_uvc_formats.sh | UVC 640x480 | v4l2-ctl format/resolution enumeration + capture at the requested size, reopen after close |
| test_webcam.sh | Composite camera + microphone | ffmpeg capture and arecord recording verified together |
| test_rndis.sh | Virtual RNDIS NIC | enx interface + ping + 5 B / 8 KB TCP echo |
| test_stress_net.sh | ECM network stress | loops 8 KB TCP echo for 60 s by default (`STRESS_SECONDS`), checks no failures, process alive, no obvious memory growth |
| test_reconnect.sh | Serial reconnect | detach→attach, stop server→restart→attach, echo verified each time |
| test_repeat_import.sh | Repeated import | a second client import is rejected (NA) while the device is in use; the first session is unaffected and re-import works after detach |
| test_msc_mount.sh | USB drive filesystem | mkfs.ext4 + mount + write text/1 MiB file and read back + remount check; supports `E2E_TRANSPORT=raw-gadget` |
| test_multi_devices.sh | Multi-device server | all three listed, attached together, detaching one leaves the others intact |
| test_multi_interface_hid.sh | Composite HID | keyboard/mouse nodes coexist, concurrent events, no crosstalk |

Python helper scripts: `cdc_acm_test.py` (serial read/write),
`pipe_test.py` (libusb transfer), `speaker_verify.py` (audio content
comparison), `tone_check.py` (single-file tone verification),
`net_echo.py` (large-payload TCP echo verification),
`net_stress.py` (sustained TCP stress).
