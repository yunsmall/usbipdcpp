# URB Executor Layering

This document describes the layering between transport layers, URB executors
and device implementations. `UrbExecutor` is the only data-plane interface;
`LibusbUrbExecutor` and `VirtualDeviceUrbBridge` implement the real-device and
virtual-device paths; DCD talks to the device stack directly.

## Structure

```text
USB/IP / usbredir / loopback
        |  build URB, obtain storage buffer from the next layer
        v
    UrbExecutor
        |-- LibusbUrbExecutor      -> libusb_transfer->buffer -> real USB device
        |-- VirtualDeviceUrbBridge -> split into endpoint transfers -> DeviceHandler
        `-- other host executors   -> ESP32 USB Host, etc.
raw-gadget (native EP_READ/EP_WRITE)
        `-- wraps each transfer into an internal TransferRequest -> VirtualDeviceUrbBridge
DCD ---------------------------------> DeviceHandler (bypasses the URB interface)
```

URBs always flow down and completions always flow up. Real-device and
virtual-device executors are two implementations of the same interface; neither is
"the opposite direction".

## Interface (excerpt)

```cpp
class UrbExecutor {
public:
    explicit UrbExecutor(UsbDevice &handle_device,
                         std::unique_ptr<TransferOperator> op = nullptr);

    // Non-virtual NVI entry: register responder then call do_start; failures
    // automatically unregister the responder.
    std::error_code start(TransferResponder &responder, IsoPacing pacing);

    // Non-virtual NVI entry: call do_stop then unregister the responder.
    std::error_code stop();

    // Submit a URB built by the upper layer; transfer ownership moves to the
    // executor, which consumes/releases it on both success and failure.
    virtual std::error_code receive_urb(const TransferRequest &request, TransferHandle transfer,
                                        UsbEndpoint ep) = 0;

    // Convenience entry: allocate a transfer, fill payload/iso descriptors,
    // then call receive_urb.
    std::error_code submit_urb(const TransferRequest &request, UsbEndpoint ep,
                               std::span<std::byte> storage,
                               std::span<const std::byte> payload, bool payload_preplaced,
                               std::span<const IsoPacketDescriptor> iso_descriptors);

    // Cancel; CancelResult semantics (NotFound / Cancelled / CancelPending).
    virtual CancelResult cancel_transfer(std::uint32_t id, std::uint32_t token) = 0;

    // Device status: true after unplug or an unrecoverable error.
    virtual bool is_device_removed() const;

    // The device was physically removed: set the flag and stop the session.
    virtual void notify_device_removed();

    // Endpoint operator: GenericTransferOperator by default;
    // the virtual bridge queries DeviceHandler's endpoint bindings instead.
    TransferOperator *transfer_operator() const;
    TransferOperator *operator_for_endpoint(std::uint8_t endpoint) const;
protected:
    virtual std::error_code do_start(TransferResponder &responder, IsoPacing pacing);
    virtual std::error_code do_stop();
};
```

`start`/`stop` are non-virtual NVI entry points: the base class owns responder
registration and failure rollback, while subclasses implement only `do_start` /
`do_stop` (device open/claim, pacing, parked-URB cleanup). `receive_urb` /
`cancel_transfer` are implemented by each concrete executor. The interface knows
only URBs and `TransferOperator`; it does not know `DeviceHandler`, endpoint
callbacks, or any device class. `submit_urb` is a convenience for transport layers;
a transport layer that needs control over allocation must first obtain the
endpoint leaf operator with `operator_for_endpoint(ep)`, then call
`alloc_transfer_handle`, `transfer_buffer`, `payload_offset` and the other data
methods on that same leaf operator before submitting through `receive_urb`.

## Lifecycle semantics

- `start(responder, pacing)` and `stop()` return `std::error_code` and must support
  repeated use of the same device: a USB/IP client imports, disconnects, and imports again.
  - Each session uses a new responder; `stop` unregisters the old one and
    `start` registers the new one.
  - The bridge clears `pending_control_`, `in_parked_`, and `out_parked_`, and
    stops the IsoPacer in `stop`; URBs parked by the previous session must not
    leak into the next one.
- `stop()` is synchronous and blocking; it must wait for in-flight work:
  - libusb: cancel all transfers, wait for `pending_count_ == 0`, then release
    interfaces and close the device;
  - virtual device: stop the IsoPacer, clear parked URBs, then
    `DeviceHandler::notify_connection(false)` to run every interface handler's
    `on_disconnection()` synchronously;
  - after it returns the transport must not call the responder, and the device
    may be destroyed safely.
- On `start` failure the base class rolls back responder registration; subclasses
  must clear their own partial state (threads, interfaces). The virtual-device
  bridge returns `NO_DEVICE` from `do_start` if the device is already removed, so
  import fails the same way as "device could not be opened".

## Device session notifications

- Upper layer -> device: `start` maps to the virtual device's
  `notify_connection(true)` and libusb's open/claim; `stop` maps to
  `notify_connection(false)` and release/close. Interface handlers may block in
  `on_disconnection()` to finish their own cleanup.
- Lower layer -> upper layer: `notify_device_removed()` sets
  `is_device_removed()` and calls `responder->stop_transfer()`. USB/IP's
  `SessionResponder::stop_transfer` interrupts the socket so receiver/sender
  unwind; usbredir, loopback, and raw-gadget provide their own stop behaviour.
  External hotplug and libusb `NO_DEVICE` errors use the same entry point.

## Storage and zero-copy

- USB/IP and usbredir obtain the endpoint operator through
  `executor->operator_for_endpoint(ep)`; the default delegates to
  `transfer_operator()->get_operator_for_ep(ep)`, and the virtual bridge queries
  `DeviceHandler::endpoint_transfer_operator(ep)` directly to avoid a duplicate
  routing table. raw-gadget's native interface is `EP_READ`/`EP_WRITE`: it wraps
  each transfer into an internal `TransferRequest` and submits it through the
  bridge's `submit_urb`, which allocates from the same operator.
- `alloc_transfer_handle(request, storage?)` returns storage from the executor's
  own pool/buffer; `storage` is the caller's suggested location (for example
  raw-gadget's ioctl buffer), which the operator may accept or ignore.
- An interface handler may supply a dedicated operator through
  `VirtualInterfaceHandler::get_transfer_operator()` (for example MSC's
  `MscTransferOperator`); `setup_interface_handlers()` binds it to every
  endpoint of all alt settings, and interfaces that return `nullptr` get a
  DeviceHandler-allocated `GenericTransferOperator`. That operator connects
  device-provided direct I/O to the transport:
  - OUT: `operator->receive_direct(...)` asks the device for a `DirectIoSink`
    and writes socket data straight into the device mmap/buffer;
  - IN: the bridge binds the device's `DirectIoSource` into the transfer through
    `bind_direct_in`; the transport later calls `operator->send_direct(...)` to
    send directly from device memory/file to the socket.
- Without direct support the path falls back to `transfer_buffer` plus
  `on_out/on_in`.
- Windows OUT uses `recv` into the mapped file memory; IN uses `TransmitFile`.
  Linux uses `splice` in both directions; macOS OUT uses `recv` into the mapped
  file memory and IN uses `sendfile`.

## The two URB executor implementations

### LibusbUrbExecutor

- Holds the `libusb_device` reference, the current session's
  `libusb_device_handle`, interface-claim state, the external fd in fd mode (not
  owned and never closed), the object pool, and the in-flight table; it does not
  inherit from a device handler. The libusb event loop thread belongs to
  `LibusbServer`.
- `do_start` opens the device in normal mode, or wraps the fd and claims
  interfaces in fd mode; `do_stop` cancels all in-flight transfers, waits for
  `pending_count_ == 0`, releases interfaces, reattaches the kernel driver, and
  closes the handle while keeping the `libusb_device` reference for reconnect.
- `dispose_host_resources()` is the idempotent cleanup for permanent removal:
  it releases any remaining session resources and then calls
  `libusb_unref_device`. `LibusbServer` calls it from unbind, device-removal, and
  `stop()` paths; the destructor uses it as a fallback. The external fd is not
  closed.
- `wrapped_fd()` returns the external fd bound in fd mode (-1 in normal mode);
  `LibusbServer` manages the device through `dispose_host_resources()` and
  `wrapped_fd()` instead of accessing the executor's private fields.
- `receive_urb` fills `libusb_fill_control/bulk/interrupt/iso_transfer` according
  to the endpoint and submits it.
- The completion callback builds a `TransferCompletion` and calls
  `responder->submit`.
- Cancel stores a cancel token and calls `libusb_cancel_transfer`; the token is
  returned in the completion.
- `LIBUSB_TRANSFER_NO_DEVICE`, or a submit returning
  `LIBUSB_ERROR_NO_DEVICE`, calls `notify_device_removed()` so the transport
  stops the session immediately.

### VirtualDeviceUrbBridge

- Implements the same `UrbExecutor` and owns a `device::DeviceHandler`.
- `receive_urb` splits a URB into `DeviceHandler::control`, `DeviceHandler::read_in`, `DeviceHandler::write_out`,
  `DeviceHandler::read_iso_in`, and `DeviceHandler::write_iso_out`.
- When the device has no data for the moment, the bridge parks the URB; device
  classes call `notify_in_ready/notify_out_ready` and the bridge re-services it.
- `start/stop` manage `notify_connection(true/false)`, the IsoPacer lifetime, and
  parked-URB cleanup.
- Completions go up through `responder`.

The DCD backend does not implement `UrbExecutor`; hardware events call the
`DeviceHandler` endpoint API directly.

## Constraints

- The device stack depends only on endpoint callbacks; it never touches URBs,
  `TransferHandle`, or a concrete transport.
- The executor depends only on URBs and `TransferOperator`; it never touches
  device classes.
- DCD talks to the device stack directly; this second path is intentional and is
  not forced through the URB interface.
- Do not describe libusb and virtual-device URB executors as "opposite directions":
  both execute URBs downwards.
