# e2e Tests

End-to-end tests are split by platform:

| Directory | Platform | Description |
|---|---|---|
| `linux/` | WSL2 / Linux | Start a mock server → attach with the local usbip client → verify the device data plane; see `linux/README.md` |
| `windows/` | Windows | Import devices with usbip-win2 under an administrator account and verify the data plane; see `windows/README.md` |
| `libusb/` | WSL2 / Linux | libusb backend e2e (FunctionFS devices + virtual iso device), run manually and not registered in ctest; see `libusb/README.md` |
| `usbredir/` | WSL2 / Linux | usbredir device-side isochronous e2e (virtual ISO device → QEMU usb-redir → Alpine guest), run manually and not registered in ctest; see `usbredir/README.md` |

The sets are independent; each has its own `run_all` (or single-script) entry point.
