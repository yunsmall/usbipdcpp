# usbredir isochronous QEMU e2e

This flow verifies the **ISO stream** support on the usbredir device side:
virtual ISO device → usbredir (TCP) → QEMU `usb-redir` → QEMU xHCI →
Alpine guest → static usbfs client. It is run manually and is not
registered with ctest.

## Topology

```
e2e_qemu_iso_device (project virtual ISO device, listens on 127.0.0.1:<port>)
  └─ usbredir → QEMU -device usb-redir,chardev=socket,...
       └─ qemu-xhci → Alpine live (guest)
            └─ /mnt/iso_client (static usbfs program)
```

- Device: `1209:0001`, vendor-class interface, ISO IN `0x81` / ISO OUT `0x02`, mps 64.
- IN: the device fills each packet with `{seq, seq ^ magic, ...}`; the client
  validates the payload and that sequence numbers increase.
- OUT: the client sends 16 single-packet URBs; the device batches them into
  URBs using QEMU's `pkts_per_urb` and validates every packet. The client then
  issues vendor control request `0xF1` to read back device-side counters,
  proving the packets actually arrived.
- The first IN URB may complete with a successful zero-length packet (QEMU's
  60 ms buffer is not filled yet — isochronous underrun). The client skips
  those, as the protocol allows.

## Prerequisites

- `qemu-system-x86_64`, `xorriso`, `cc` in WSL (all verified here).
- QEMU image: `tmp/alpine-virt-3.25.0-x86_64.iso` (override with `--iso`).
- Build the device binary first:
  `cmake --build build_wsl2 --target e2e_qemu_iso_device -j6`.

## Running

```bash
cd <project root>
python3 tests/e2e/usbredir/run_qemu_iso.py
# options: --build-dir <dir>  --iso <Alpine ISO>  --timeout <seconds>
```

Success prints `QEMU ISO e2e passed`; the QEMU serial log is written to
`tmp/qemu_iso_e2e/qemu.log`.

## Notes

- The client uses usbfs ioctls to submit ISO URBs and needs no libusb/udev, so
  nothing has to be installed in Alpine; the static binary is exposed through a
  second CD-ROM and run from `/mnt`.
- The guest's main ISO IN/OUT loops submit single-packet URBs; one additional
  4-packet OUT URB verifies multi-packet mapping. With QEMU 8.2 xHCI the packets
  are delivered to the device side one by one (the counter delta is 10,
  including the 6 packets buffered earlier); multi-packet URB assembly and
  per-packet status on the device side are covered by `test_usbredir`.
- Manual device assembly (`UsbDevice::make` + `bind_interface`) must call
  `assign_interface_numbers()` and check the return value of
  `setup_interface_handlers()`; otherwise all three `bInterfaceNumber`s stay 0
  and the guest can only claim interface 0.
- The script checks the exit code and the `QEMU_ISO_E2E_OK` marker; packet
  validation failures on the device side are printed to stderr and reflected in
  the vendor `out_errors` counter.
