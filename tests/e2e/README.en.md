# e2e Tests

End-to-end tests are split by platform:

| Directory | Platform | Description |
|---|---|---|
| `linux/` | WSL2 / Linux | Start a mock server → attach with the local usbip client → verify the device data plane; see `linux/README.md` |
| `windows/` | Windows | Import devices with usbip-win2 under an administrator account and verify the data plane; see `windows/README.md` |
| `libusb/` | WSL2 / Linux | libusb backend e2e (FunctionFS devices + virtual iso device), run manually and not registered in ctest; see `libusb/README.md` |
| `usbredir/` | WSL2 / Linux | usbredir device-side isochronous e2e (virtual ISO device → QEMU usb-redir → Alpine guest), run manually and not registered in ctest; see `usbredir/README.md` |
| `raw_gadget/` | WSL2 / Linux | raw-gadget transport notes; the tests still live in `linux/` and run keyboard/pipe/mouse/gamepad/CDC/ECM/RNDIS/composite HID/MSC/MSC mount/network stress with `E2E_TRANSPORT=raw-gadget`, run manually and not registered in ctest; see `raw_gadget/README.md` |

The sets are independent: `linux/` and `libusb/` have `run_all` entry points,
`raw_gadget/` reuses the `linux/` scripts, and `usbredir/` has a single-script
entry point.
