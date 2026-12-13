# URB Executor Layering

This document records the final layering of "transport adapter -> URB executor ->
device". The design is implemented: `UrbExecutor` is the only data-plane
interface; `LibusbUrbExecutor` and `VirtualDeviceUrbBridge` implement the
real-device and virtual-device paths; DCD talks to the device stack directly.

## Target structure

```text
USB/IP / usbredir / loopback
        |  build URB, obtain storage buffer from the next layer
        v
    UrbExecutor
        |-- LibusbUrbExecutor      -> libusb_transfer->buffer -> real USB device
        |-- VirtualDeviceUrbBridge -> split into endpoint transfers -> DeviceHandler
        `-- other host executors   -> ESP32 USB Host, etc.
DCD ---------------------------------> DeviceHandler (bypasses the URB interface)
```

URBs always flow down and completions always flow up. Real-device and
virtual-device executors are two implementations of the same interface; neither is
"the opposite direction".

## Interface

```cpp
class UrbExecutor {
public:
    virtual ~UrbExecutor() = default;

    // Session start: registers the responder; libusb also opens/claims the
    // device, the virtual executor notifies DeviceHandler.
    virtual void start(TransferResponder &responder, IsoPacing pacing, error_code &ec) {
        ec.clear();
        register_responder(responder);
    }

    // Session end: subclasses finish in-flight work first, then call the base
    // implementation to drop the responder registration.
    virtual void stop(error_code &ec) {
        ec.clear();
        remove_responder();
    }

    // URB storage is provided by the executor: the per-endpoint operator
    // allocates the buffer and supports direct socket/file ingress.
    virtual TransferOperator *transfer_operator() = 0;

    // Submit a URB built by the upper layer.
    virtual void receive_urb(const TransferRequest &request, TransferHandle transfer,
                             UsbEndpoint ep, error_code &ec) = 0;

    // Cancel; same CancelResult semantics as today
    // (NotFound / Cancelled / CancelPending).
    virtual CancelResult cancel_transfer(std::uint32_t id, std::uint32_t token) = 0;

    // Device status from below: true after unplug or an unrecoverable error.
    virtual bool is_device_removed() const {
        return device_removed_.load(std::memory_order_acquire);
    }

    // The device was physically removed: set the flag and stop the session.
    virtual void notify_device_removed();
};
```

The base class provides the minimal `start`/`stop` implementation (register or
drop the responder); subclasses add device opening, pacing and so on.
`receive_urb`/`cancel_transfer` are implemented by each concrete executor. The
interface knows only URBs and `TransferOperator`; it does not know
`DeviceHandler`, endpoint callbacks, or any device class.

## Lifecycle semantics

- `start(responder, pacing, ec)` and `stop(ec)` must support repeated use of the
  same device: a USB/IP client imports, disconnects, and imports again.
  - Each session uses a new responder; `stop` unregisters the old one and
    `start` registers the new one.
  - The bridge clears `pending_control_`, `in_parked_`, and `out_parked_`, and
    stops the IsoPacer in `stop`; URBs parked by the previous session must not
    leak into the next one.
- `stop(ec)` is synchronous and blocking; it must wait for in-flight work:
  - libusb: cancel all transfers, wait for `pending_count_ == 0`, then release
    interfaces and close the device;
  - virtual device: stop the IsoPacer, clear parked URBs, then
    `core.notify_connection(false)` to run every interface handler's
    `on_disconnection()` synchronously;
  - after it returns the transport must not call the responder, and the device
    may be destroyed safely.
- If `start` fails it must roll back the partial state it created (responder
  registration, threads, interfaces).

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

- The upper layer (USB/IP, usbredir) obtains the endpoint operator through
  `executor->transfer_operator()->get_operator_for_ep(ep)`.
- `alloc_transfer_handle(request)` returns storage from the executor's own
  pool/buffer.
- An endpoint may register a dedicated operator (for example MSC's
  `MscTransferOperator`) that connects device-provided direct I/O to the
  transport:
  - OUT: `operator->receive_direct(...)` asks the device for a `DirectIoSink`
    and writes socket data straight into the device mmap/buffer;
  - IN: the bridge binds the device's `DirectIoSource` into the transfer through
    `bind_direct_in`; the transport later calls `operator->send_direct(...)` to
    send directly from device memory/file to the socket.
- Without direct support the path falls back to `transfer_buffer` plus
  `on_out/on_in`.
- Windows OUT uses `recv` into the mapped file memory; IN uses `TransmitFile`.
  Linux uses `splice` in both directions; macOS uses `sendfile`.

## The two implementations

### LibusbUrbExecutor

- Owns the libusb device handle, event thread, object pool, and in-flight table;
  it does not inherit from a device handler.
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
- `receive_urb` splits a URB into `core.control`, `core.read_in`, `core.write_out`,
  `core.read_iso_in`, and `core.write_iso_out`.
- When the device has no data for the moment, the bridge parks the URB; device
  classes call `notify_in_ready/notify_out_ready` and the bridge re-services it.
- `start/stop` manage `notify_connection(true/false)`, the IsoPacer lifetime, and
  parked-URB cleanup.
- Completions go up through `responder`.

The DCD backend does not implement `UrbExecutor`; hardware events call the
`DeviceHandler` endpoint API directly.

## Completed migration

1. Removed the old device layer; the device stack is now `usbipdcpp::device`.
2. Renamed `UrbTransportHandler` to `UrbExecutor`; lifecycle is `start/stop`.
3. Renamed `LibusbUrbTransport` to `LibusbUrbExecutor`; it no longer carries
   device-handler semantics.
4. USB/IP, usbredir, loopback, and raw-gadget all drive devices through
   `UrbExecutor`.
5. Unplug notification is unified as `notify_device_removed()`: the executor
   sets the flag and calls `responder->stop_transfer()`; upper layers no longer
   notify in two steps.
6. Repeated `start/stop`, stop during a transfer, and zero-copy OUT/IN all have
   regression tests.

## Constraints

- The device stack depends only on endpoint callbacks; it never touches URBs,
  `TransferHandle`, or a concrete transport.
- The executor depends only on URBs and `TransferOperator`; it never touches
  device classes.
- DCD talks to the device stack directly; this second path is intentional and is
  not forced through the URB interface.
- Do not describe libusb and virtual-device backends as "opposite directions":
  both execute URBs downwards.
