# Device Core: An Endpoint-First Device Stack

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
inside transport adapters and the bridge.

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
- "No data" and "zero-length packet" are distinct results so the adapter can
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
  optional endpoint capability in section 6, and every adapter chooses direct
  or fallback according to its own capabilities.

## 3. Layering

There are three layers. Layer 1 contains only URB-producing transport adapters.
DCD and raw-gadget do not belong there: they are UDC backends of the virtual
device stack, produce endpoint events, and feed `DeviceHandler` directly.

```mermaid
flowchart TD
    subgraph L1["1. Transport adapters (URB)"]
        UsbIp["USB/IP"]
        Redir["usbredir"]
        Loop["loopback"]
    end

    subgraph L2["2. Device access layer"]
        subgraph HostExec["Host executors (URB semantics)"]
            LibUsb["LibusbUrbExecutor"]
            EspHost["ESP32 USB Host"]
            VBox["VBox / other host backends"]
        end

        subgraph VirtMid["Virtual device stack"]
            Bridge["VirtualDeviceUrbBridge<br/>URB to endpoint requests"]
            Udc["UDC backends<br/>DCD<br/>endpoint events"]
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
    HostExec --> RealDev
    Udc --> Core
    Bridge --> Core
    Core --> Iface
```

- **Layer 1: transport adapters**
  Only adapters that speak a host URB protocol: USB/IP, usbredir, and
  loopback. They translate wire protocols into URBs and can export either a
  real device or a virtual device.

- **Layer 2: device access layer**
  - **Host executors** receive URBs and turn them into operations on a real
    device. The `libusb HostDevice`/`LibusbUrbExecutor` pair belongs to this
    layer; ESP32 USB Host and VBox are sibling implementations. They share the
    `UrbExecutor` interface, do not know virtual devices exist, and are not
    device-level `DeviceHandler`s.
  - **Virtual device stack**:
    - `VirtualDeviceUrbBridge` implements `UrbExecutor` and translates
      URBs into endpoint operations;
    - UDC backends such as `DcdBackend` produce endpoint events directly,
      without URBs; raw-gadget currently reuses `VirtualDeviceUrbBridge`
      (the URB path);
    - both depend only on the device-level `DeviceHandler`;
    - `DeviceHandler` is the single device-level class: it is both the contract
      seen by transports/UDC backends and the default implementation, owning
      standard requests, configuration/alt/halt state, descriptors, string pool,
      IADs, and endpoint routing, then dispatching to `VirtualInterfaceHandler`.

- **Layer 3: targets**
  A real USB device driven by a host executor, or virtual device interfaces
  dispatched by `DeviceHandler`.

Dependency direction:

- `DeviceHandler` and `VirtualInterfaceHandler` do not depend
  on any transport and do not know about URBs, seqnums, sockets, USB/IP
  headers, or DCD/raw-gadget APIs;
- `VirtualDeviceUrbBridge` implements `UrbExecutor`; it and UDC
  backends depend only on `DeviceHandler` and are siblings;
- host executors and the virtual device stack are two branches of layer 2 and
  do not depend on each other;
- URBs, `TransferHandle`, and object pools exist only inside transport
  adapters, host executors, and `VirtualDeviceUrbBridge`; UDC backends have no
  URB concept.

### 3.1 Transport contract and device-level abstraction

- `UrbExecutor` is the transport-side contract:
  `submit_urb`/`receive_urb`, `cancel_transfer`, session
  establishment/teardown, and isochronous pacing. One implementation exists per
  exported device.
- `DeviceHandler` is the single device-level class: descriptors/string pool,
  control requests, endpoint I/O/isochronous transfers, and connection/reset
  lifecycle. It is both the contract used by transport adapters and UDC
  backends and the default implementation, handling standard requests,
  configuration state, descriptors, and interface-handler composition.
- `LibusbUrbExecutor` lives in the host-executor layer: it implements
  `UrbExecutor` as a URB-to-real-hardware adapter, not a device-level
  `DeviceHandler`.

Therefore:

- transport adapters know only the URB contract or a UDC backend interface;
- virtual device classes know only `VirtualInterfaceHandler` endpoint callbacks,
  organized by the device-level handler;
- no layer has to understand both USB/IP and UDC.

## 4. Device-Side Contract

### 4.1 Endpoint Callbacks

Device classes implement endpoint callbacks, not "URB callbacks".

```cpp
// IN: the adapter provides a writable buffer; the class decides whether this
// transfer has data.
InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer);

// OUT: the adapter has already received data; the class consumes it
// synchronously.
void on_out(std::uint8_t address, std::span<const std::uint8_t> data);

// The adapter asks before submitting an OUT transfer whether the whole transfer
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

| Result | Meaning | DCD/raw-gadget backend | USB/IP adapter |
|---|---|---|---|
| `NoData` | no data yet | do not arm, hardware NAKs | park the URB until ready |
| `ZeroLength` | explicitly send a zero-length packet | send ZLP | `RET_SUBMIT(actual=0)` |
| `Data(n)` | n bytes are ready | send n bytes | `RET_SUBMIT(actual=n)` |

`ZeroLength` must be a separate state: a USB/IP zero-length completion and
"no data yet" are different things and cannot share one empty return value.

`Data(n)` may carry a `zero_packet` flag meaning a ZLP is required after a
full packet; the adapter applies its own bus rules.

### 4.2 Flow Control and Readiness Notifications

A device class may produce data from any thread, but callbacks always run on
the adapter's service context. The core forwards two notifications to the
adapter:

```cpp
// The class has new IN data, or the OUT side changed from "cannot receive"
// to "can receive".
void notify_in_ready(std::uint8_t address);
void notify_out_ready(std::uint8_t address);
```

- **DCD/raw-gadget backends**: `notify_in_ready` only wakes the USB task. The
  task calls `on_in` at the next IN token/SOF. `NoData` leaves the endpoint
  unarmed, so hardware NAKs automatically.
- **USB/IP**: the adapter keeps URBs parked after `NoData`; when
  `notify_in_ready` arrives it retries the parked URBs in order and completes
  the ones that now have data.
- **OUT backpressure**: the DCD backend does not arm an OUT request while
  `can_receive(address, length) == false`, so hardware NAKs. raw-gadget and
  USB/IP do not control hardware buffers directly: raw-gadget reads one packet
  at a time (the next packet is not submitted until the previous one is
  processed), and the bridge parks the whole URB when `can_receive` is false,
  retrying after `notify_out_ready`; USB/IP keeps the URB in the adapter queue.
  The length argument makes the check exact: returning true means the class can
  consume the whole transfer, without truncation or dropping half of it. Data
  already handed to `on_out` cannot be taken back; the class must consume it
  synchronously or copy it.

`notify_*_ready` must be callable from any thread; the adapter turns it into
its own wakeup or queue operation.

### 4.3 Buffer Ownership

- The IN `buffer` is provided by the adapter. The class writes into it only
  during the callback and must not retain the pointer.
- OUT/ISO-OUT `data` is provided by the adapter and valid only during the
  callback. A class that needs asynchronous processing must copy it.
- After the callback returns, the adapter may reuse or release the buffer
  immediately.
- The class no longer holds a `TransferHandle` and no longer manages transfer
  objects through `resize`/`assign`.

When zero-copy is needed (MSC READ/WRITE), use the optional
`DirectIoSource` / `DirectIoSink` capability in section 6. The class still does
not own transfer objects; it only provides the source/target and advances its
own state machine in `complete`.

### 4.4 Threads and Blocking

- Every `on_*` callback runs on the adapter's service context (USB/IP receive
  thread, DCD USB task, raw-gadget event thread).
- Callbacks must return quickly. Sleeping, waiting on condition variables, or
  long-blocking I/O is forbidden.
- Device logic that must wait belongs in the class's own worker; when data is
  ready it calls `notify_in_ready` / `notify_out_ready`.
- The core creates no threads and provides no scheduler; isochronous pacing is
  driven by the adapter.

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
  microframe, and whatever the adapter can provide;
- USB/IP has no real SOF; its adapter calls the class per packet according to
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
| `Stall` | STALL the control transfer |

Control transfers cannot be completed later: the adapter advances
DATA/STATUS immediately after `ControlResult`. A class request that wants to
"reply later" does not fit USB control-transfer semantics anyway.

`SET_CONFIGURATION` / `SET_INTERFACE` are handled by the core, which updates
state and notifies the class. `GET/SET_STATUS` and
`CLEAR/SET_FEATURE(ENDPOINT_HALT)` are maintained by the core; the class
receives `on_endpoint_halt`.

`GET_DESCRIPTOR` now covers the device descriptor, the configuration
descriptor, LangID, and interface-provided strings
(`VirtualInterfaceHandler::string_descriptor(index)`). The configuration descriptor
appends `copy_class_specific_descriptor(out)` /
`copy_class_specific_endpoint_descriptor(ep, out)` after the standard
interface/endpoint descriptors and supports `interface_association()`.
Class-specific descriptors (CS_INTERFACE / CS_ENDPOINT) are answered by
`class_specific_descriptor_data()`; UAC/UVC use this path for AS/VC/VS
descriptors. The core supplies the output buffer and handlers copy into it
under their lock, so internal cache pointers are not exposed and no heap
allocation is required.

## 5. Adapter Contract

### 5.1 USB/IP

The USB/IP adapter knows only one URB entry point. It can be either:

- `UrbExecutor`: export a real device (libusb / ESP32 USB Host / VBox);
- `VirtualDeviceUrbBridge`: export a virtual device, translating into
  `DeviceHandler` endpoint operations.

Both look the same to the USB/IP adapter: receive `TransferRequest` +
`TransferHandle`, return a `TransferCompletion`. The adapter does not know
whether the target is real or virtual.

```mermaid
sequenceDiagram
    participant Client
    participant Adapter as USB/IP Adapter
    participant Core as DeviceHandler
    participant Cls as VirtualInterfaceHandler

    Client->>Adapter: CMD_SUBMIT(seqnum, ep, IN, len)
    Adapter->>Core: read_in(ep, buffer[len])
    alt Data/ZeroLength
        Core->>Cls: on_in(ep, buffer)
        Cls-->>Core: Data(n) / ZeroLength
        Core-->>Adapter: InResult
        Adapter->>Client: RET_SUBMIT(seqnum, actual=n)
    else NoData
        Core-->>Adapter: NoData
        Adapter->>Adapter: park URB(seqnum, ep, len)
        Note over Adapter: wait for notify_in_ready
        Cls->>Core: notify_in_ready(ep)
        Core->>Adapter: in_ready(ep)
        Adapter->>Core: retry parked URB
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
- USB/IP's `zero_packet` is derived by the adapter from
  `InResult::zero_packet` and endpoint rules; classes never touch wire format.

The adapter may still contain URB structures, seqnum mappings, object pools,
and completion queues; none of them enter `DeviceHandler`.

### 5.2 DCD / raw-gadget (UDC backends)

DCD and raw-gadget do not implement a URB entry point; they hand controller
endpoint events directly to `DeviceHandler`:

- Endpoint enable opens the hardware endpoint according to the active
  configuration;
- IN: on an IN token/SOF, if no buffer is armed, call `on_in` with a buffer of
  `max_packet_size` (or the adapter's batch size). `NoData` leaves the endpoint
  unarmed (hardware NAK); `Data/ZeroLength` arms it;
- OUT: arm a receive buffer while `can_receive` is true; after completion call
  `on_out` and re-arm. By default each endpoint parks only one
  `max_packet_size` request; large-frame protocols raise
  `DcdOptions::max_out_request_length` explicitly at assembly time (the buffer
  is resident per OUT endpoint, so small-memory MCUs must not keep a 64 KB
  default);
- Control: the adapter runs SETUP/DATA/STATUS, assembles setup + OUT data, and
  calls `core.control(...)`, then advances according to the result;
- ISO: SOF/frame interrupts drive `on_iso_in` / `on_iso_out`; no NAK;
- Halt: stop arming that endpoint, notify the class, re-arm after
  CLEAR_FEATURE;
- Bus reset/disconnect: call `core.bus_reset()`, close all endpoints, and
  notify classes of the configuration reset.

The DCD/raw-gadget backends do not need `PendingTransfer`, `next_id_`, or
`async_completions_`: they only process endpoint events.

### 5.3 Device Assembly

Assembly: `UsbDevice::with_device_handler<T>()` creates
the  device-level handler and registers `VirtualDeviceUrbBridge` as
`UsbDevice::handler`; `bind_interface` attaches interface handlers and
`setup_interface_handlers` completes initialization. USB/IP, usbredir, and
loopback receive a plain `UsbDevice` and never see `DeviceHandler`:

```cpp
auto device = UsbDevice::make(busid, vid, pid, {KeyboardHandler::make_interface(0x81)});
auto device_handler = device->with_device_handler<DeviceHandler>();
auto keyboard = device_handler->bind_interface<KeyboardHandler>(0);
device_handler->setup_interface_handlers();
server.add_device(device);
```

Composite devices use `VirtualDeviceBuilder` with `VirtualFunction`
(`make_cdc_acm_function`, `make_ecm_function`, `make_rndis_function`,
`make_uac_*_function`, `make_uvc_camera_function`); the builder numbers
interfaces, arbitrates the device class, records IADs, and `build()` returns a
`UsbDevice` ready for the server.

Endpoints that need a specialized data path (MSC zero-copy) recover the bridge
from `UsbDevice::handler` (`std::dynamic_pointer_cast<VirtualDeviceUrbBridge>`)
and call `register_endpoint_operator(ep, &op)`: the bridge owns an
`EndpointTransferRouter`, unregistered endpoints (including EP0) use the
generic buffered operator, and registered endpoints use the class-provided
operator.

### 5.4 Other Transports / Backends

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
socket", U-disk throughput suffers badly.  lets a device class hand an
endpoint's data path to the adapter, which decides whether to use
sendfile/splice, DMA, or an ordinary copy.

### 6.1 Endpoint Capabilities

A device class may implement these optional callbacks; when it does not, the
adapter uses ordinary `on_in`/`on_out`:

```cpp
// IN: the class provides a source that can be sent directly.
bool start_direct_in(std::uint8_t address, std::size_t max_length,
                     DirectIoSource &source);

// OUT: the class provides a target that can be written directly.
bool start_direct_out(std::uint8_t address, std::size_t length,
                      DirectIoSink &sink);
```

`DirectIoSource` means the device-to-host data is already somewhere:

- `memory`: contiguous memory (mmap file, fixed buffer) the adapter can read;
- `handle` + `offset`: a platform file/mapping handle; the USB/IP adapter may
  use sendfile/splice/TransmitFile;
- `length`: maximum bytes for this transfer;
- `complete(context, actual, status)`: called exactly once on completion,
  failure, or cancellation; the class advances the file offset, updates the
  MSC state machine, and builds the CSW;
- after `complete`, the class must not assume the source is still valid, and
  the adapter must not touch it again.

`DirectIoSink` is symmetric:

- `memory`: contiguous writable memory;
- `handle` + `offset`: a directly writable file/mapping;
- `capacity`: maximum bytes for this transfer;
- `complete(context, actual, status)`: called exactly once.

### 6.2 Adapter Capabilities and Fallback

Adapters declare their capabilities; classes never assume support:

| Adapter | IN direct source | OUT direct target | Fallback |
|---|---|---|---|
| USB/IP (socket) | sendfile/splice/TransmitFile | splice/recv straight into file/mapping | ordinary `on_in`/`on_out` |
| DCD (endpoint buffer) | contiguous memory to endpoint buffer/DMA | endpoint buffer to contiguous memory/backend | ordinary spans |
| raw-gadget | ioctl data area; usually contiguous memory only | same | ordinary spans |
| usbredir | socket direct write or contiguous memory | socket/queue direct read | ordinary spans |
| loopback | contiguous memory | contiguous memory | ordinary spans |

The actual wiring is:

- On IN, the bridge first asks `DeviceHandler::start_direct_in()`. If it returns a
  `DirectIoSource`, the bridge calls the leaf operator's `bind_direct_in()` to
  attach the mmap memory and absolute file offset to the transfer, then calls
  `complete()` to advance the class state. The USB/IP sender later uses the
  operator's `send_direct()` for sendfile/splice.
- On OUT, the bridge checks whether the leaf operator's `receive_direct()`
  already consumed the data (marked by `direct_out_received()`). If so it does
  not call `on_out()` and only completes the URB.
- The bridge never sees a socket fd or USB/IP; the zero-copy capability lives
  in `EndpointTransferRouter` and the concrete operator
  (`MscTransferOperator`).

Rules:

1. The adapter calls `start_direct_*` only when the endpoint declares support
   and the platform capability matches;
2. `start_direct_*` returning false means "not direct this time"; the adapter
   must fall back to `on_in`/`on_out` rather than fail;
3. A missing `handle`, non-contiguous memory, or a length exceeding the
   capability also falls back;
4. `complete` is called exactly once, including cancellation;
5. Host-provided lengths are untrusted; the class validates them against the
   storage backend, and the adapter must not read or write out of bounds based
   on the length alone.

### 6.3 MSC Direct Path

READ(10):

```text
host READ(10) -> MSC determines LBA/length
              -> start_direct_in(ep, length, source)
              -> source = {mmap memory or file fd + offset, length}
USB/IP adapter: sendfile/splice straight into the socket; complete(actual)
DCD/raw-gadget backend: copy from contiguous mmap into the endpoint buffer (or DMA);
                complete(actual)
MSC           : build the CSW from actual, move to Status
```

WRITE(10):

```text
host WRITE(10) -> MSC determines LBA/length
               -> start_direct_out(ep, length, sink)
               -> sink = {mmap memory or file fd + offset, capacity}
USB/IP adapter: splice/recv from the socket straight into file/mapping;
                complete(actual)
DCD/raw-gadget backend: receive into endpoint buffer, write to mmap/backend;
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
- No device-model callback path allocates heap memory; construction-time warm-up
  is still allowed;
- `notify_*_ready` must be a lightweight operation callable from an ISR; the
  adapter decides whether a critical section is needed;
- The contract covers only the DCD-driven `DeviceHandler` and device classes.
  USB/IP, usbredir, raw-gadget, loopback adapters and their URB bridge are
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
| `VirtualInterfaceHandler` | same class name, but interface templates and endpoint callback signatures changed; data queues use `DeviceQueues` |
| `InChannel` holding a `TransferHandle` | classes keep only data queues and advance with `notify_in_ready`/`notify_out_ready` |
| `TransferHandle` / `TransferOperator` | not visible to device classes; used only inside adapters and host executors |
| `LibusbDeviceHandler` | `LibusbUrbExecutor` (host-side `UrbExecutor`) |
| `IsoPacer` / `IsoPacing` | the adapter drives `on_iso_*`; classes do not own pacing |
| `TransferRequest` / `TransferCompletion` | transport-side types; classes no longer receive or return them |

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
