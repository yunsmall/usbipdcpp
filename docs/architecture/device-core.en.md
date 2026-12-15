# DeviceHandler: An Endpoint-First Device Stack

> Status: complete. The device stack, transport executors, and tests all use
> this architecture.
>
> This document covers the device side. Host-side URB executor layering is in
> `docs/architecture/urb-executor.en.md`.
>
> Code:
> - implementation:
>   `include/usbipdcpp/device/{EndpointTypes,VirtualInterfaceHandler,DeviceHandler}.h`,
>   `src/device/DeviceHandler.cpp`;
> - contract tests: `tests/device/`;
> - host-side layering: `docs/architecture/urb-executor.en.md`.
>
> The namespace is `usbipdcpp::device`.

## 1. Design Constraints

The USB/IP host side speaks URBs: the transport builds a `TransferRequest`, a
device handler receives a URB, and completion goes back through
`TransferResponder` as a `TransferCompletion`. That model is accurate for
USB/IP.

A UDC/DCD has no URB concept at all. It has:

- endpoint enable/disable;
- one buffer per endpoint, with NAK when no buffer is armed;
- SETUP/DATA/STATUS phases for control transfers;
- completion interrupts, short packets, ZLP, STALL, SOF/frames.

Applying the URB model directly to DCD emulates a host controller inside the
MCU: it allocates `PendingTransfer`, generates an `id`, routes completions by
`id`, and maintains a completion queue. It works, but it inherits several
USB/IP assumptions that do not match a UDC:

| URB-model assumption | USB/IP | DCD |
|---|---|---|
| A transfer may complete later when data is ready | valid | must NAK, cannot reply later |
| One URB maps to one transfer object | natural | must be emulated |
| A handler may block waiting for data | one thread per connection, acceptable | blocks the whole USB task |
| Isochronous has no deadline | valid | must be delivered per frame |
| The handler owns the buffer | natural | the controller supplies endpoint buffers |

The device stack is therefore built around endpoint semantics; URBs stay
inside transport layers and the bridge.

## 2. Goals and Non-Goals

### Goals

- Device classes see only endpoint semantics: no URB, seqnum, completion
  queue, or transfer object;
- One device-class implementation runs on USB/IP, DCD, usbredir, raw-gadget,
  and loopback;
- Host executors (libusb / ESP32 USB Host / VBox) are siblings of the virtual
  device middle layer; a transport selects one of them;
- DCD no longer synthesizes URBs and no longer needs
  `PendingTransfer`/`next_id_`;
- "No data" and "zero-length packet" are distinct results so the transport layer can
  choose NAK, park the URB, or complete it;
- The contract explicitly forbids blocking in device callbacks; asynchronous
  data is advanced through explicit readiness notifications;
- Runtime zero-heap operation remains configurable;
- The host side (libusb) keeps the URB model.

### Non-Goals (initial version)

- No change to the USB/IP wire format or host-side semantics;
- No bulk streams, buffered bulk receive, or multiple configurations in the
  first version;
- No private sendfile/splice shortcut that only USB/IP can use; it is the
  optional endpoint capability in section 6, and every transport layer chooses direct
  or fallback according to its own capabilities.

## 3. Layering

There are three layers. Layer 1 is the transport layer; `DcdBackend` is the DCD
backend of the virtual device stack: it is not in this layer and produces no
URBs. raw-gadget is the Linux gadget-side endpoint transport layer; it has no
URB of its own and wraps EP_READ/EP_WRITE into internal `TransferRequest`
objects reusing `VirtualDeviceUrbBridge`.

```mermaid
flowchart TD
    subgraph L1["1. Transport layer"]
        UsbIp["USB/IP"]
        Redir["usbredir"]
        Loop["loopback"]
        Raw["raw-gadget (wrapped as URB)"]
    end

    subgraph L2["2. Device access layer"]
        subgraph HostExec["Host executors (URB semantics)"]
            LibUsb["LibusbUrbExecutor"]
            EspHost["ESP32 USB Host"]
            VBox["VBox / other host-side executors"]
        end

        subgraph VirtMid["Virtual device stack"]
            Bridge["VirtualDeviceUrbBridge<br/>URB to endpoint requests"]
            Udc["`DcdBackend`<br/>DCD backend<br/>endpoint events call DeviceHandler directly"]
            Core["DeviceHandler<br/>the single device-level implementation:<br/>endpoints, descriptors, standard requests"]
            Iface["VirtualInterfaceHandler<br/>HID/CDC/MSC/UAC/UVC"]
        end
    end

    subgraph L3["3. Target layer"]
        RealDev["Real USB device"]
        VirtualDev["Virtual device classes<br/>HID / CDC / MSC / UAC / UVC ..."]
    end

    UsbIp --> HostExec
    UsbIp --> Bridge
    Redir --> HostExec
    Redir --> Bridge
    Loop --> HostExec
    Loop --> Bridge
    Raw --> Bridge
    HostExec --> RealDev
    Udc --> Core
    Bridge --> Core
    Core --> Iface
```

- **Layer 1: transport layer**
  USB/IP, usbredir and loopback speak a host URB protocol; raw-gadget natively
  exposes gadget-side `EP_READ`/`EP_WRITE` and wraps them into internal URB
  requests. All drive the device side through an URB executor
  (`VirtualDeviceUrbBridge`) and can export either a real device or a virtual
  device.

- **Layer 2: device access layer**
  - **Host executors** receive URBs and turn them into operations on a real
    device. The `libusb HostDevice`/`LibusbUrbExecutor` pair belongs to this
    layer; ESP32 USB Host and VBox are sibling implementations. They share the
    `UrbExecutor` interface, do not know virtual devices exist, and are not
    device-level `DeviceHandler`s.
  - **Virtual device stack**:
    - `VirtualDeviceUrbBridge` implements `UrbExecutor` and translates
      URBs into endpoint operations; raw-gadget uses this path;
    - `DcdBackend` produces endpoint events directly, without URBs;
    - both depend only on the device-level `DeviceHandler`;
    - `DeviceHandler` is the single device-level class: it is both the contract
      seen by transports/`DcdBackend` and the default implementation, owning
      standard requests, configuration/alt/halt state, descriptors, string pool,
      IADs, and endpoint routing, then dispatching to `VirtualInterfaceHandler`.

- **Layer 3: targets**
  A real USB device driven by a host executor, or virtual device interfaces
  dispatched by `DeviceHandler`.

Dependency direction:

- `DeviceHandler` and `VirtualInterfaceHandler` do not depend
  on any transport and do not know about URBs, seqnums, sockets, USB/IP
  headers, or `DcdOps` controller-driver or raw-gadget ioctl APIs;
- `VirtualDeviceUrbBridge` implements `UrbExecutor`; `DcdBackend` calls
  `DeviceHandler` directly. Both depend only on `DeviceHandler`, but they are
  different layers;
- host executors and the virtual device stack are two branches of layer 2 and
  do not depend on each other;
- URBs, `TransferHandle`, and object pools exist only inside URB transport
  layers, host executors, and `VirtualDeviceUrbBridge`; raw-gadget has no URB of
  its own and reuses it through `UrbExecutor`; `DcdBackend` has no
  URB concept.

### 3.1 Transport contract and device-level abstraction

- `UrbExecutor` is the transport-side contract:
  `submit_urb`/`receive_urb`, `cancel_transfer`, session
  establishment/teardown, and isochronous pacing. One implementation exists per
  exported device.
- `DeviceHandler` is the single device-level class: descriptors/string pool,
  control requests, endpoint I/O/isochronous transfers, and connection/reset
  lifecycle. It is both the contract used by transport layers and UDC
  DCD backends and the default implementation, handling standard requests,
  configuration state, descriptors, and interface-handler composition.
- `LibusbUrbExecutor` lives in the host-executor layer: it implements
  `UrbExecutor` as a URB-to-real-hardware executor, not a device-level
  `DeviceHandler`.

Therefore:

- transport layers know only the URB contract; `DcdBackend` knows only the `DcdOps` controller-driver interface;
- virtual device classes know only `VirtualInterfaceHandler` endpoint callbacks,
  organized by the device-level handler;
- no layer has to understand both USB/IP and UDC.

## 4. Device-Side Contract

### 4.1 Endpoint Callbacks

Device classes implement endpoint callbacks, not "URB callbacks".

```cpp
// IN: the transport layer provides a writable buffer; the class decides whether this
// transfer has data.
InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer);

// OUT: the transport layer has already received data; the class consumes it
// synchronously.
void on_out(std::uint8_t address, std::span<const std::uint8_t> data);

// The transport layer asks before submitting an OUT transfer whether the whole transfer
// fits (USB 2.0 §8.5.1 NAK semantics).
bool can_receive(std::uint8_t address, std::size_t length) const;

// ISO IN/OUT are called per frame; there is no NoData.
IsoInResult on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                      const IsoFrameInfo &frame);
// Returns this packet's status (UrbStatusType, 0 = success); isochronous has no
// STALL, so packet-level errors can only be reported this way.
std::uint32_t on_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                         const IsoFrameInfo &frame);
```

`InResult` has three states:

| Result | Meaning | DCD backend | USB/IP and other URB transport layers |
|---|---|---|---|
| `NoData` | no data yet | do not arm, hardware NAKs | park the URB until ready |
| `ZeroLength` | explicitly send a zero-length packet | send ZLP | `RET_SUBMIT(actual=0)` |
| `Data(n)` | n bytes are ready | send n bytes | `RET_SUBMIT(actual=n)` |

raw-gadget goes through `VirtualDeviceUrbBridge`'s URB path: `NoData` parks the
request in the bridge, the worker issues no `EP_WRITE`, and the host sees NAK;
`Data` writes to the UDC.

`ZeroLength` must be a separate state: a USB/IP zero-length completion and
"no data yet" are different things and cannot share one empty return value.

`Data(n)` may carry a `zero_packet` flag meaning a ZLP is required after a
full packet; the transport layer applies its own bus rules.

### 4.2 Flow Control and Readiness Notifications

A device class may produce data from any thread, but callbacks always run on
the transport layer's service context. `DeviceHandler` forwards two notifications to the
transport layer:

```cpp
// The class has new IN data, or the OUT side changed from "cannot receive"
// to "can receive".
void notify_in_ready(std::uint8_t address);
void notify_out_ready(std::uint8_t address);
```

- **DCD**: `notify_in_ready` only wakes the USB task. The task calls `on_in` at
  the next IN token/SOF. `NoData` leaves the endpoint unarmed, so hardware NAKs
  automatically.
- **raw-gadget**: the bridge parks the IN URB; `notify_in_ready` retries and
  completes it, and only then does the worker issue `EP_WRITE`. With no data
  there is no pending `EP_WRITE`, so the host sees NAK.
- **USB/IP**: the transport layer keeps URBs parked after `NoData`; when
  `notify_in_ready` arrives it retries the parked URBs in order and completes
  the ones that now have data.
- **OUT backpressure**: the DCD backend does not arm an OUT request while
  `can_receive(address, length) == false`, so hardware NAKs. raw-gadget and
  USB/IP do not control hardware buffers directly: raw-gadget reads one packet
  at a time (the next packet is not submitted until the previous one is
  processed), and the bridge parks the whole URB when `can_receive` is false,
  retrying after `notify_out_ready`; USB/IP keeps the URB in the transport layer queue.
  The length argument makes the check exact: returning true means the class can
  consume the whole transfer, without truncation or dropping half of it. Data
  already handed to `on_out` cannot be taken back; the class must consume it
  synchronously or copy it.

`notify_*_ready` must be callable from any thread; the transport layer turns it into
its own wakeup or queue operation.

### 4.3 Buffer Ownership

- The IN `buffer` is provided by the transport layer. The class writes into it only
  during the callback and must not retain the pointer.
- OUT/ISO-OUT `data` is provided by the transport layer and valid only during the
  callback. A class that needs asynchronous processing must copy it.
- After the callback returns, the transport layer may reuse or release the buffer
  immediately.
- The class no longer holds a `TransferHandle` and no longer manages transfer
  objects through `resize`/`assign`.

When zero-copy is needed (MSC READ/WRITE), use the optional
`DirectIoSource` / `DirectIoSink` capability in section 6. The class still does
not own transfer objects; it only provides the source/target and advances its
own state machine in `complete`.

### 4.4 Threads and Blocking

- Every `on_*` callback runs on the transport layer's service context (USB/IP receive
  thread, DCD USB task, raw-gadget endpoint worker/event thread).
- Callbacks must return quickly. Sleeping, waiting on condition variables, or
  long-blocking I/O is forbidden.
- Device logic that must wait belongs in the class's own worker; when data is
  ready it calls `notify_in_ready` / `notify_out_ready`.
- `DeviceHandler` creates no threads and provides no scheduler; isochronous pacing is
  driven by the transport layer.

This constraint is part of the contract and will be tested: a deliberately
slow test handler verifies that DCD does not stop other endpoints when one
endpoint would block (slow work is allowed only in a worker).

### 4.5 Isochronous Transfers

Isochronous has no NAK and must produce a result every frame:

- `on_iso_in` returns `0..buffer.size()`; zero is a valid zero-length frame;
- `on_iso_out` is called once per frame and returns that packet's status; a
  non-zero status is copied into the host's per-packet descriptor and the
  failed packet reports an actual length of 0;
- `IsoFrameInfo` carries frame number, packet index, packet offset/length,
  microframe, and whatever the transport layer can provide;
- USB/IP has no real SOF; its transport layer calls the class per packet according to
  the URB descriptors and may use a software clock;
- DCD drives it from SOF/frame interrupts, once per frame;
- There is no global `IsoPacer` asking device classes whether pacing is
  "hardware" or "software".

UAC/UVC sample-rate/frame-rate production belongs inside the class, driven by
frame callbacks, not by an `IsoPacing` special case.

### 4.6 Control Transfers

`DeviceHandler` handles standard requests; classes handle class/vendor requests:

```cpp
ControlResult on_control(const SetupPacket &setup,
                         std::span<const std::uint8_t> out_data,
                         std::span<std::uint8_t> in_buffer);
```

Results:

| Result | Meaning |
|---|---|
| `Handled` | success, no data stage (or OUT already consumed) |
| `DataIn(n)` | IN data stage returns n bytes |
| `Deferred` | no IN data yet; keep EP0 pending (the device NAKs) |
| `Stall` | STALL the control transfer |

`Deferred` is valid only for IN requests: when data is ready the class calls
`notify_control_ready()`, and the transport layer re-asks `on_control` with the same
setup and IN buffer. OUT/no-data requests have already received their data and
must be finished in place. `Deferred` is the device NAKing the IN data stage,
which keeps the device in control as described by USB 2.0 §9.2.6.

`SET_CONFIGURATION` / `SET_INTERFACE` are handled by `DeviceHandler`, which updates
state and notifies the class. `GET/SET_STATUS` and
`CLEAR/SET_FEATURE(ENDPOINT_HALT)` are maintained by `DeviceHandler`; the class
receives `on_endpoint_halt`.

`GET_DESCRIPTOR` now covers the device descriptor, the configuration
descriptor, LangID, and strings
(`copy_string_descriptor(index, langid, out, &status)`, which writes directly
into the caller's buffer). The configuration descriptor
appends `copy_class_specific_descriptor(out)` /
`copy_class_specific_endpoint_descriptor(ep, out)` after the standard
interface/endpoint descriptors and supports `interface_association()`.
Class-specific descriptors (CS_INTERFACE / CS_ENDPOINT) are answered by
`class_specific_descriptor_data()`; UAC/UVC use this path for AS/VC/VS
descriptors. `DeviceHandler` supplies the output buffer and handlers copy into it
under their lock, so internal cache pointers are not exposed and no heap
allocation is required.

## 5. Transport layer Contract

### 5.1 USB/IP

The USB/IP transport layer knows only one URB entry point. It can be either:

- `UrbExecutor`: export a real device (libusb / ESP32 USB Host / VBox);
- `VirtualDeviceUrbBridge`: export a virtual device, translating into
  `DeviceHandler` endpoint operations.

Both look the same to the USB/IP transport layer: receive `TransferRequest` +
`TransferHandle`, return a `TransferCompletion`. The transport layer does not know
whether the target is real or virtual.

```mermaid
sequenceDiagram
    participant Client
    participant Session as USB/IP Session
    participant Core as DeviceHandler
    participant Cls as VirtualInterfaceHandler

    Client->>Session: CMD_SUBMIT(seqnum, ep, IN, len)
    Session->>Core: read_in(ep, buffer[len])
    alt Data/ZeroLength
        Core->>Cls: on_in(ep, buffer)
        Cls-->>Core: Data(n) / ZeroLength
        Core-->>Session: InResult
        Session->>Client: RET_SUBMIT(seqnum, actual=n)
    else NoData
        Core-->>Session: NoData
        Session->>Session: park URB(seqnum, ep, len)
        Note over Session: wait for notify_in_ready
        Cls->>Core: notify_in_ready(ep)
        Core->>Session: in_ready(ep)
        Session->>Core: retry parked URB
    end
```

- Each endpoint keeps its own parked-URB queue; the receive thread never
  blocks;
- `CMD_UNLINK` removes parked URBs; a URB that already returned `RET_SUBMIT`
  cannot be revoked;
- OUT: while `can_receive` is false the URB stays parked; otherwise the socket
  payload is delivered to `on_out`, and `RET_SUBMIT` is sent when the callback
  returns;
- ISO: call `on_iso_in` / `on_iso_out` per packet descriptor and assemble the
  `RET_SUBMIT` descriptors. Under the software clock the bridge hands the whole
  URB to `TransferScheduler`, with the delay taken from
  `VirtualInterfaceHandler::iso_service_duration()` (audio/video classes convert it
  from their bitrate), so the host's completion/resubmit loop stays paced;
- USB/IP's `zero_packet` is derived by the transport layer from
  `InResult::zero_packet` and endpoint rules; classes never touch wire format.

The transport layer may still contain URB structures, seqnum mappings, object pools,
and completion queues; none of them enter `DeviceHandler`.

### 5.2 `DcdBackend` (DCD backend)

DCD does not implement a URB entry point; it hands controller endpoint events
directly to `DeviceHandler`:

- Endpoint enable opens the hardware endpoint according to the active
  configuration;
- IN: on an IN token/SOF, if no buffer is armed, call `on_in` with a buffer of
  `max_packet_size` (or the transport layer's batch size). `NoData` leaves the endpoint
  unarmed (hardware NAK); `Data/ZeroLength` arms it;
- OUT: arm a receive buffer while `can_receive` is true; after completion call
  `on_out` and re-arm. By default each endpoint parks only one
  `max_packet_size` request; a non-zero `DcdOptions::max_out_request_length`
  pre-arms that larger limit (the buffer is resident per OUT endpoint, so
  small-memory MCUs must not keep a 64 KB default);
- Control: the transport layer runs SETUP/DATA/STATUS, assembles setup + OUT data, and
  calls `DeviceHandler::control(...)`, then advances according to the result;
- ISO: SOF/frame interrupts drive `on_iso_in` / `on_iso_out`; no NAK;
- Halt: stop arming that endpoint, notify the class, re-arm after
  CLEAR_FEATURE;
- Bus reset/disconnect: call `DeviceHandler::bus_reset()`, close all endpoints, and
  notify classes of the configuration reset.

The DCD backend does not need `PendingTransfer`, `next_id_`, or
`async_completions_`: it only processes endpoint events.

### 5.3 raw-gadget (gadget-side endpoint transport)

raw-gadget is the Linux gadget-side endpoint transport API and has no URB of
its own. This implementation wraps `EP_READ`/`EP_WRITE` and events into internal
`TransferRequest` objects and reuses the device-side logic in
`VirtualDeviceUrbBridge`:

- The event thread handles EP0 control requests and bus events; each configured
  data endpoint has one worker;
- The IN worker synthesizes a URB for the bridge. When the class returns
  `NoData`, the bridge parks it and no `EP_WRITE` is pending, so the host sees
  NAK;
- The OUT worker reads one UDC request at a time. When the class provides the
  remaining length for the current protocol phase via
  `next_out_transfer_length()`, the bridge puts that hint in the completion and
  the worker arms multiple packets at once (capped by
  `GadgetOptions::max_out_request_length`, default 64 KB). Without a hint it
  stays at one MPS so an exact multiple of the packet size cannot wait forever
  for a short packet;
- The IN request length comes from `GadgetOptions::in_request_length` (default
  16 KB). UDCs such as dummy_hcd reject excessively large requests; keep the
  value a multiple of the endpoint packet size when tuning;
- raw-gadget cannot express ISO packet descriptors and rejects isochronous
  endpoints.

### 5.4 Device Assembly

Assembly: `UsbDevice::with_device_handler<T>()` creates
the  device-level handler and registers `VirtualDeviceUrbBridge` as
`UsbDevice::handler`; `bind_interface` attaches interface handlers and
`setup_interface_handlers` completes initialization. USB/IP, usbredir, loopback,
and raw-gadget receive a plain `UsbDevice` and never see `DeviceHandler`:

```cpp
auto device = UsbDevice::make(busid, vid, pid, {KeyboardHandler::make_interface(0x81)});
auto device_handler = device->with_device_handler<DeviceHandler>();
auto keyboard = device_handler->bind_interface<KeyboardHandler>(0);
device_handler->setup_interface_handlers();
server.add_device(device);
```

Composite devices use `VirtualDeviceBuilder` with `VirtualFunction`
(`make_cdc_acm_function`, `make_ecm_function`, `make_rndis_function`,
`make_uac_*_function`, `make_uvc_camera_function`); the builder numbers interfaces, arbitrates the
device class, records IADs, validates device-level capabilities required by
each function, and `build()` returns a `UsbDevice` ready for the server.

Endpoints that need a specialized data path (MSC zero-copy) get it from the
interface handler's `get_transfer_operator()` override:
`setup_interface_handlers()` binds the returned operator to every endpoint of
all alt settings; interfaces that return `nullptr` get a DeviceHandler-allocated
`GenericTransferOperator` when needed. DeviceHandler's endpoint binding table stores
the handler and operator together; the bridge queries it through
`endpoint_transfer_operator()`. Only the URB bridge sets
`DeviceHooks::needs_transfer_operators`, so DCD never allocates operators. EP0 always
uses the generic buffered operator. Callers neither need nor are allowed to register
endpoint operators manually.

OS-specific device descriptors are pluggable through `OsDescriptorProvider`:
a provider declares the special string indexes it owns and the vendor control
requests it handles; register it with
`DeviceHandler::add_os_descriptor_provider` and `DeviceHandler` dispatches to it.
`set_ms_os_descriptor` merely installs the built-in MS OS provider. Two
providers claiming the same special string index make registration fail with
`OS_DESCRIPTOR_CONFLICT`; vendor requests cannot be enumerated at registration
time, so the first provider whose `claims_control` matches handles them, in
registration order.

### 5.5 Other Transports / Backends

| Transport | IN `NoData` | OUT backpressure | ISO |
|---|---|---|---|
| USB/IP | park URB until `in_ready` | park URB | per packet descriptor |
| DCD | leave unarmed, hardware NAK | leave unarmed, hardware NAK | every SOF frame |
| usbredir | do not push, wait for `in_ready` | queue/drop per stream rules | per stream packet |
| raw-gadget | leave endpoint buffer unarmed | read one packet at a time; bridge parks the whole URB | not supported |
| loopback | park the caller's URB | park the caller's URB | caller's packets |

## 6. Zero-Copy and Direct I/O

Direct I/O is a first-class endpoint capability, not a later add-on. If MSC
READ/WRITE has to go through "socket to vector to file" or "file to vector to
socket", U-disk throughput suffers badly. The endpoint contract lets a device
class hand an endpoint's data path to the transport layer, which decides whether to use
sendfile/splice, DMA, or an ordinary copy.

### 6.1 Endpoint Capabilities

A device class may implement these optional callbacks; when it does not, the
transport layer uses ordinary `on_in`/`on_out`:

```cpp
// IN: the class provides a source that can be sent directly.
bool start_direct_in(std::uint8_t address, std::size_t max_length,
                     DirectIoSource &source);

// OUT: the class provides a target that can be written directly.
bool start_direct_out(std::uint8_t address, std::size_t length,
                      DirectIoSink &sink);
```

`DirectIoSource` means the device-to-host data is already somewhere:

- `memory`: contiguous memory (mmap file, fixed buffer) the transport layer can read;
- `offset`: start offset in the owning file/backend; the USB/IP operator may use
  sendfile/splice/TransmitFile with it;
- `length`: maximum bytes for this transfer;
- `complete(context, actual, status)`: called exactly once when the transport layer
  stops referencing `memory` (DCD after the hardware transfer, URB bridge after the
  send finishes or the transfer is released); the class advances the file offset,
  updates the MSC state machine, and builds the CSW;
- after `complete`, the class must not assume the source is still valid, and
  the transport layer must not touch it again.

`DirectIoSink` is symmetric:

- `memory`: contiguous writable memory;
- `offset`: start offset in the owning file/backend (used by `recv_direct`);
- `capacity`: maximum bytes for this transfer;
- `complete(context, actual, status)`: called exactly once when the transfer finishes
  or is released.

### 6.2 Transport layer Capabilities and Fallback

Transport layers declare their capabilities; classes never assume support:

| Transport layer | IN direct source | OUT direct target | Fallback |
|---|---|---|---|
| USB/IP (socket) | sendfile/splice/TransmitFile | splice/recv straight into file/mapping | ordinary `on_in`/`on_out` |
| DCD (endpoint buffer) | contiguous memory to endpoint buffer/DMA | endpoint buffer to contiguous memory/`StorageBackend` | ordinary spans |
| raw-gadget | ioctl data area; usually contiguous memory only | same | ordinary spans |
| usbredir | socket direct write or contiguous memory | socket/queue direct read | ordinary spans |
| loopback | contiguous memory | contiguous memory | ordinary spans |

The actual wiring is:

- On IN, the bridge first asks `DeviceHandler::start_direct_in()`. If it returns a
  `DirectIoSource`, the bridge calls the leaf operator's `bind_direct_in()` to
  attach the mmap memory and absolute file offset to the transfer, then hands the
  `complete` callback to the operator via `set_direct_in_complete()` so it fires
  when the transfer is released/sent, without advancing class state early. The
  USB/IP sender later uses the operator's `send_direct()` for sendfile/splice.
- On OUT, the bridge checks whether the leaf operator's `receive_direct()`
  already consumed the data (marked by `direct_out_received()`). If so it does
  not call `on_out()` and only completes the URB.
- The bridge never sees a socket fd or USB/IP; the zero-copy capability lives
  in DeviceHandler's endpoint binding table and the concrete operator
  (`MscTransferOperator`).

Rules:

1. The transport layer calls `start_direct_*` only when the endpoint declares support
   and the platform capability matches;
2. `start_direct_*` returning false means "not direct this time"; the transport layer
   must fall back to `on_in`/`on_out` rather than fail;
3. Empty memory, non-contiguous memory, or a length exceeding the capability also
   falls back;
4. `complete` is called exactly once, including cancellation;
5. Host-provided lengths are untrusted; the class validates them against the
   storage backend, and the transport layer must not read or write out of bounds based
   on the length alone.

### 6.3 MSC Direct Path

READ(10):

```text
host READ(10) -> MSC determines LBA/length
              -> start_direct_in(ep, length, source)
              -> source = {mmap memory or file fd + offset, length}
USB/IP transport layer: sendfile/splice straight into the socket; complete(actual)
raw-gadget: go through `VirtualDeviceUrbBridge`'s URB path, with external memory
as the `EP_WRITE` payload
`DcdBackend`: copy from contiguous mmap into the endpoint buffer (or DMA);
                complete(actual)
MSC           : build the CSW from actual, move to Status
```

WRITE(10):

```text
host WRITE(10) -> MSC determines LBA/length
               -> start_direct_out(ep, length, sink)
               -> sink = {mmap memory or file fd + offset, capacity}
USB/IP transport layer: splice/recv from the socket straight into file/mapping;
                complete(actual)
raw-gadget: go through `VirtualDeviceUrbBridge`'s URB path into the ioctl buffer
`DcdBackend`: receive into endpoint buffer, write to mmap/backend;
                complete(actual)
MSC           : update residue from actual, build the CSW
```

CBW/CSW are small transfers and stay on ordinary `on_in`/`on_out`; they do not
need a direct branch.

## 7. Zero Heap and MCU

These constraints hold only with `USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON`; normal
builds use unbounded containers that grow on demand (see `docs/zero-heap.en.md`).

- `DeviceHandler` uses a fixed endpoint table (at most 32 data endpoints) and
  fixed configuration state;
- Device classes create no transfer objects and allocate nothing per URB;
- The class/DCD data plane uses the fixed-capacity containers from
  `DeviceQueues.h`; when full, follow transport rules rather than growing;
- No device-model callback path allocates heap memory; warm-up during device
  construction and assembly is still allowed;
- `notify_*_ready` must be a lightweight operation callable from an ISR; the
  transport layer decides whether a critical section is needed;
- The contract covers only the DCD-driven `DeviceHandler` and device classes.
  USB/IP, usbredir, raw-gadget, loopback transport layers and their URB bridge are
  outside it: raw-gadget's pending table, ioctl buffers and the bridge's OUT
  parked queue still use the heap.

## 8. Compatibility and Migrating 1.x Device Code

2.x does not guarantee source compatibility for the 1.x device-side API; the
host side (`host/libusb`), the USB/IP wire protocol, and the usbredir protocol
do not change.

Public API mapping:

| 1.x | 2.x |
|---|---|
| `VirtualDeviceHandler` | `DeviceHandler`: endpoint callbacks `on_in`/`on_out`; IN returns `InResult` |
| `UsbDevice::with_handler<VirtualDeviceHandler>` | `with_device_handler<DeviceHandler>`; `with_handler` now installs only a transport handler (e.g. `LibusbUrbExecutor`) |
| `VirtualInterfaceHandler` | same class name, but interface templates and endpoint callback signatures changed; data queues use `DeviceQueues` |
| `UsbInterface::with_handler<T>()` | `DeviceHandler::bind_interface<T>(interface number or index)`; the device-level handler owns interface handlers |
| `unique_ptr<TransferOperator>` passed to the interface constructor | override `get_transfer_operator()` and return a non-owning pointer (may `return this`); `setup_interface_handlers()` binds it automatically; manual registration is forbidden |
| `InChannel` holding a `TransferHandle` | classes keep only data queues and advance with `notify_in_ready`/`notify_out_ready` |
| `InEndpointChannel` / `OutEndpointChannel` / `TransferSource` / `StorageIoTransfer` | `DeviceQueues.h`: `ByteQueue`, `MessageQueue`, `ByteAccumulator`; zero-copy uses `start_direct_in`/`start_direct_out` returning `DirectIoSource`/`DirectIoSink` |
| `TransferHandle` / `TransferOperator` / `TransferResponder` | device classes no longer touch `TransferHandle` or `TransferResponder`; `TransferOperator` is supplied only through the interface handler's `get_transfer_operator()`, while data transfer still uses endpoint callbacks |
| `TransferResponder::enqueue_ret_submit` / `enqueue_ret_unlink` / `wakeup_sender` | `TransferResponder::submit(TransferCompletion)`; one call both queues and wakes |
| `send_input_report(asio::const_buffer)` | HID subclasses mutate state and call `mark_dirty()`; report generation uses `fill_report(span)`, `on_output_report(span)`, `on_get_report(span)` |
| `request_get_descriptor` and other `request_*` overrides returning `data_type` via `p_status` | `copy_descriptor`/`copy_*_descriptor` write directly into a span and return the full length; other class requests return `ControlResult` from `on_control` |
| Control request answers immediately | `on_control` may return `ControlResult::deferred()` (IN only), then call `notify_control_ready()` when data is ready; the transport layer re-asks with the same setup |
| `UsbDevice::to_bytes_with_interfaces()` / `UsbInterface::to_bytes()` (return vectors) | descriptors use `DeviceHandler::copy_descriptor`/`copy_configuration_descriptor` (span); USB/IP wire format is handled by `transport/usbip/DeviceWire.h` |
| 1.x `TransferScheduler` (owned asio thread and timer) | `device::TransferScheduler` (pure queue/deadline logic) + `IsoSchedulerDriver` (default `ThreadIsoSchedulerDriver`; RTOS injects its own) |
| `VirtualDeviceHandler::get_transfer_scheduler()` + `TransferScheduler::submit`/`on_urb_done` | classes implement `on_iso_in`/`on_iso_out` and `iso_service_duration`; the transport layer drives pacing |
| `LibusbDeviceHandler` | `LibusbUrbExecutor` (host-side `UrbExecutor`) |
| `IsoPacer` / `IsoPacing` | the transport layer drives `on_iso_*`; classes do not own pacing |
| `TransferRequest` / `TransferCompletion` | transport-side types; classes no longer receive or return them |
| `AbstInterfaceHandler` / `InterfaceHandler.h` | removed; interface handlers derive from `VirtualInterfaceHandler` |
| `SimpleDeviceHandler` / `MSOSSimpleDeviceHandler` / `RndisMsOsDeviceHandler` | removed; use `DeviceHandler` directly and configure MS OS descriptors through `set_ms_os_descriptor` (RNDIS functions install the preset automatically) |
| `VirtualInterfaceHandler::on_standard_request` | removed; use typed hooks `request_get_status` / `request_set_feature` / `request_clear_feature` / `request_get_interface` / `request_set_interface` / `request_endpoint_*` and `copy_descriptor`; return `nullopt` for default handling |
| `UrbExecutor::start/stop/submit_urb(..., ec)` and `receive_urb(..., ec)` | return `std::error_code` directly; `start/stop` are non-virtual NVI entry points with derived `do_start/do_stop`; `receive_urb` takes and consumes `TransferHandle` by value |
| `DcdBackend::start(ec)` / `raw_gadget::Gadget::start(ec)` / `loopback::Connection::start(ec)` | return `std::error_code` directly |
| `Server::get_available_devices()` / `get_using_devices()` / `get_devices_mutex()` | removed; use locked callbacks `with_devices(fn)` (shared lock) / `with_devices_mut(fn)` (unique lock) |
| `UsbInterface::current_endpoints()` returning a mutable container | returns `std::span<const UsbEndpoint>`; `UsbInterface::operator==` compares descriptor definition fields (ignoring current alt) |
| CMake component/target `virtual_device`, option `USBIPDCPP_BUILD_VIRTUAL_DEVICE` | renamed to `device` / `USBIPDCPP_BUILD_DEVICE`; this release keeps aliases for the old names |

Migration steps:

1. Derive the device handler from `DeviceHandler`; standard requests and
   configuration state are handled by the base class.
2. Convert interface handlers to endpoint callbacks: IN returns
   `InResult::no_data()` / `zero_length()` / `data(n)`, OUT consumes
   synchronously in `on_out`, and `can_receive(address, length)` returns false
   when the class cannot take the whole transfer.
3. Use `notify_in_ready` / `notify_out_ready` for readiness; never block in
   callbacks.
4. Assemble complex devices with `VirtualFunction` + `VirtualDeviceBuilder`
   instead of registering IADs and interface numbers by hand.
5. For direct I/O, implement `start_direct_in`/`start_direct_out` and return
   `DirectIoSource`/`DirectIoSink`; do not depend on `TransferHandle`.
6. If an interface needs a specialized data path, override
   `get_transfer_operator()` to return an operator it owns; do not pass it
   through the constructor or register it manually as in 1.x.
