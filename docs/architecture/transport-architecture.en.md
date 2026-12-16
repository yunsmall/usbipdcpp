# Transport-Agnostic Device Stack Architecture

This document describes the code as it exists today: how the device stack is
decoupled from USB/IP, how one URB travels through the stack, and who owns
cancellation and zero-copy. Modules and their current paths are listed together.

## 1. Layers

```mermaid
flowchart TD
    subgraph core["core: transport-agnostic"]
        Dev["Device / Interface / Endpoint / descriptors"]
        Req["TransferRequest"]
        Comp["TransferCompletion"]
        TH["TransferHandle / TransferOperator"]
        Resp["TransferResponder"]
    end

    subgraph device["device: virtual device stack"]
        Bridge["VirtualDeviceUrbBridge"]
        Dcd["`DcdBackend` (DCD backend, MCU)"]
        Core["DeviceHandler"]
        VIH["VirtualInterfaceHandler"]
        Sch["TransferScheduler"]
    end

    subgraph transport["transport: transport layers"]
        UsbIp["USB/IP (implemented)<br/>Server / Session / protocol"]
        Redir["usbredir (implemented)"]
        Loop["loopback (implemented)"]
        Raw["raw-gadget (implemented, Linux)"]
    end

    subgraph host["host: host-side executors"]
        LibUsb["LibusbUrbExecutor"]
    end

    UsbIp --> Req
    Redir --> Req
    Loop --> Req
    Raw --> Req
    UsbIp -.-> TH
    Redir -.-> TH
    Loop -.-> TH
    Raw -.-> TH
    Dcd -.-> Core
    Req --> Bridge
    Bridge --> Core
    Core --> VIH
    Bridge --> Sch
    LibUsb --> Comp
    Bridge --> Comp
    Comp --> Resp
    Resp --> UsbIp
    Resp --> Redir
    Resp --> Loop
    Resp --> Raw

    TH -.-> Comp
    Dev -.-> Core
```

Dependencies are strictly one-way:

- `core` depends only on the standard library and generic utilities. It knows
  neither USB/IP nor libusb.
- `device` depends on `core` only.
- `transport` depends on `core` and may drive `device` or `host`.
- `host/libusb` depends on `core` only. It submits URBs to real hardware and
  never sees a wire format.

Current paths:

| Module | Current paths |
|---|---|
| core descriptors/device model | `include/usbipdcpp/core/{Device,Interface,Endpoint,SetupPacket}.h` |
| core transfer contract | `include/usbipdcpp/core/transfer/` |
| core abstract handlers | `include/usbipdcpp/core/handler/` |
| device | `include/usbipdcpp/device/` (namespace `usbipdcpp::device`) |
| transport helpers | `include/usbipdcpp/transport/network.h` |
| transport/usbip | `include/usbipdcpp/transport/usbip/` (namespace `usbipdcpp::usbip`) |
| transport/loopback | `include/usbipdcpp/transport/loopback/` (namespace `usbipdcpp::loopback`) |
| transport/raw_gadget | `include/usbipdcpp/transport/raw_gadget/` (namespace `usbipdcpp::raw_gadget`, Linux only) |
| transport/dcd | `include/usbipdcpp/transport/dcd/` (namespace `usbipdcpp::dcd`, MCU DCD backend) |
| transport/usbredir | `include/usbipdcpp/transport/usbredir/` (namespace `usbipdcpp::usbredir`) |
| host/libusb | `include/usbipdcpp/host/libusb/` |

## 2. One URB's path

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session
    participant Bridge as UrbExecutor
    participant Op
    participant Core as DeviceHandler
    participant Iface as VirtualInterfaceHandler
    participant Resp
    participant Sock

    Client->>Session: CMD_SUBMIT(seqnum, ep, direction, length, setup)
    Session->>Session: parse fixed header, build TransferRequest
    Session->>Bridge: operator_for_endpoint(real_ep)
    Bridge-->>Session: TransferOperator for the endpoint
    Session->>Op: alloc_transfer_handle(request, storage?)
    Note right of Op: buffer layout chosen by the executor<br/>Generic / libusb_transfer / endpoint buffer
    Session->>Op: OUT: read socket into transfer_buffer / receive_direct
    Session->>Bridge: receive_urb(request, std::move(transfer), ep)
    Bridge-->>Session: error_code (transfer already consumed)
    alt data available immediately
        Bridge->>Core: control / on_in / on_out / on_iso_*
        Core->>Iface: interface callbacks
        Iface-->>Core: InResult / ControlResult
        Core-->>Bridge: endpoint result
        Bridge->>Resp: submit(TransferCompletion)
        Resp->>Resp: convert to RET_SUBMIT (or RET_UNLINK if cancelled)
        Resp->>Sock: enqueue, sender thread writes
        Sock->>Op: send_direct or write payload from transfer_buffer
        Op->>Sock: writev(packet data + iso descriptors)
    else must wait
        Bridge-->>Session: parked (NoData / backpressure), wake on notify_in_ready / notify_out_ready
        Note right of Bridge: retried when notified; completion also goes submit -> RET_SUBMIT
    end
```

Key points:

- **One request representation**: `TransferRequest` holds only id, endpoint,
  direction, flags, length, setup and iso packet count. USB/IP-only fields such
  as `devid`/`busid` stay in the transport layer.
- **The transport creates the URB (USB/IP, usbredir, loopback)**: the transport
  layer asks the executor (bridge or host executor) for the endpoint operator via
  `operator_for_endpoint(ep)`, decides itself how payload is placed into it
  (socket read, memcpy, DMA/endpoint buffer), then hands the prepared
  `TransferHandle` to `receive_urb`. Ownership of `transfer` transfers with the
  call; whether it returns success or an error, the executor has already consumed
  or released it. Device models no longer read back from the transport.
  raw-gadget has no native URB; it wraps each `EP_READ`/`EP_WRITE` transfer into
  an internal `TransferRequest` and uses the bridge's `submit_urb` under the same
  operator/allocation contract.
- **Buffer ownership stays in `TransferOperator`**: besides the
  `TransferHandle`, `TransferCompletion` carries the status, actual length and
  an optional next-OUT length hint; the transport layer writes it to the wire from
  `transfer_buffer`/`payload_offset` or through `send_direct`, with no extra
  copy.
- **Zero-copy is optional**: `alloc_transfer_handle` accepts an optional
  `storage`; when the operator accepts it the transfer points at that memory.
  Paths such as MSC that need file-to-socket streaming use the operator's
  `receive_direct`/`send_direct`.

## 3. Cancellation (UNLINK)

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session as Session (transport layer)
    participant Handler / executor
    participant Resp

    Client->>Session: CMD_UNLINK(unlink_seqnum, cmd_seqnum)
    Session->>Handler: cancel_transfer(unlink_seqnum, cmd_seqnum)
    alt synchronous cancel (virtual device queues/scheduler)
        Handler-->>Session: Cancelled
        Session->>Resp: cancellation response RET_UNLINK(cmd_seqnum, -ECONNRESET)
    else already completed or unknown
        Handler-->>Session: NotFound
        Session->>Resp: cancellation response RET_UNLINK(cmd_seqnum, 0)
    else asynchronous cancel (libusb)
        Handler-->>Session: CancelPending
        Note right of Handler: stores cmd_seqnum as the token<br/>on the in-flight record
        Handler-->>Resp: submit(completion{cancel_token})
        Resp->>Resp: token != 0 -> RET_UNLINK(token, status)
        Note right of Resp: the cancelled URB gets no RET_SUBMIT
    end
```

- core has only `CancelResult { NotFound, Cancelled, CancelPending }` and a
  `cancel_token` field on the completion. It has no notion of `RET_UNLINK`.
- USB/IP semantics ("submit before unlink", "0 when already complete",
  "-ECONNRESET when cancelled") live entirely in the `Session` transport layer.
- There is no `id -> cmd_seqnum` map. The token sits on the executor's existing
  in-flight record (libusb's `callback_args`); it is 0 on normal completion,
  with no extra lookup.

## 4. Zero-copy capability

```mermaid
flowchart TD
    A["storage backend sends/receives IN/OUT data"] --> B{"operator implements receive_direct/send_direct ?"}
    B -- no (Generic / libusb / endpoint buffer) --> C["plain transfer_buffer read/write"]
    B -- yes (USB/IP MSC backend) --> D["sendfile / TransmitFile / splice"]
    D -- success --> E["done, bypasses user-space buffer"]
    D -- unsupported (returns false) --> C
    D -- failed midway (ec set) --> F["report error, do not resend (avoid duplicate bytes)"]
```

The direct-I/O entry point is a POD supplied by the transport to the operator:

```cpp
struct DirectTransferIo {
    std::intptr_t handle = -1;
    void *context = nullptr;
    void (*mark_consumed)(void *, std::size_t) noexcept = nullptr;
};
```

`MscTransferOperator` (the dedicated operator for MSC endpoints) overrides
`receive_direct`/`send_direct` to use it (splice/sendfile between a socket fd
and a file); the device class plugs in through `start_direct_in`/
`start_direct_out`, which return `DirectIoSource`/`DirectIoSink`. No RTTI is
used and byte-stream base classes carry no fd semantics; transport layers that cannot
do zero-copy do not implement these methods. After allocating a transfer
handle, the transport layer asks `supports_direct_memory(handle)` **per handle**:
one operator may hand out different handle kinds and only some of them can
consume device-class memory directly. The second zero-copy path is `alloc_transfer_handle`
accepting caller `storage` (raw-gadget ioctl buffers, etc.):
when the operator accepts it, the transfer uses that memory directly and one
copy is skipped.

The DCD backend reuses the same direct-I/O contract: when
`DcdOps::supports_direct_memory()` is true, non-isochronous IN/OUT first try
`start_direct_*` and hand the device-class memory straight to `ep_xfer`. If the
memory is empty or an OUT sink is smaller than the armed length, the transport
layer calls `complete(..., DIRECT_IO_NOT_CONSUMED)`, the device class keeps its state,
and the endpoint buffer path takes over. A successful `start_direct_*` does not
advance state by itself; only `complete()` does. Endpoint disable, bus reset,
and stop must complete every in-flight direct transfer exactly once.
Isochronous endpoints never use direct I/O.

## 5. Threading

| Thread | Responsibility | Safety boundary |
|---|---|---|
| Session receiver (main thread) | parse commands, call `receive_urb`, handle cancellation | serialized per connection; device state guarded by each handler's own locks |
| Session sender | dequeue RET_SUBMIT/RET_UNLINK and write the socket | one per connection; queue is locked; write failure interrupts the receiver |
| Device worker threads (HID/UAC) | produce data and call `notify_in_ready` / `notify_out_ready` | notifications may come from any thread; the bridge retries parked URBs on its service thread |
| raw-gadget event thread / endpoint workers | EP0 control and bus events; each data endpoint has its own reader/writer | callbacks run on that thread; the bridge parks the URB on `NoData` and the worker issues no `EP_WRITE` |
| DCD USB task (MCU) | endpoint events, IN/OUT buffer arming, SOF | callbacks run on the USB task; `notify_*` only wakes/sets flags, never touches hardware directly |
| TransferScheduler | emulate frame pacing for parked URBs | passive queue/deadline logic (no asio, no thread); an `IsoSchedulerDriver` calls `poll()` when due — thread driver by default, RTOS timer driver can be injected; callbacks must return quickly |
| libusb event thread | libusb completion callbacks | in-flight table uses `shared_mutex`; enqueue then wake the sender |

`TransferResponder::submit` is safe from any thread (the implementation owns the
queue and wakeup). An interface must not call `notify_in_ready` /
`notify_out_ready` after `on_disconnection` returns; the bridge's `stop` clears
parked URBs and rejects new requests.

Each USB/IP connection uses two threads: the session main thread handles protocol
parsing and the receiver calls (it is detached and self-owned, and notifies the
Server when the session object is destroyed), while the sender thread is created
per connection and joined during session teardown. `Server::stop()` waits until
all active sessions have finished teardown and destruction (`active_sessions`
reaches zero); the detached session main threads are not joined.

## 6. Adding a transport

1. Implement `TransferResponder`: translate a `TransferCompletion` into your
   own wire response, and the completion's `cancel_token` into your own
   cancellation response (RET_UNLINK for USB/IP).
2. Call `handler->start(responder, pacing)` when a connection is established
   and `handler->stop()` when it ends; both return `std::error_code` and must be
   callable repeatedly as a pair.
3. On a request, build a `TransferRequest`, find the endpoint operator with
   `handler->operator_for_endpoint(ep)`, allocate with
   `alloc_transfer_handle(request, storage?)`, fill the payload yourself
   (socket read, memcpy, or binding an external buffer), then call
   `handler->receive_urb(request, std::move(transfer), ep)` (returns `std::error_code`;
   ownership of transfer has been consumed).
4. On cancellation, call `handler->cancel_transfer(id, token)` and answer
   according to the result/token.

No device stack, class handler or USB/IP code needs to change. Host-side
executors (e.g. libusb) follow the same rule: implement `receive_urb` /
`cancel_transfer` and report results with `TransferCompletion`.

## 7. Transport status

| Transport | Use | Status |
|---|---|---|
| USB/IP | existing network export, compatible with Linux vhci / usbip-win2 | implemented |
| loopback | drive devices in-process for tests/embedded, no Server | implemented |
| usbredir | QEMU usb-redir, spice and similar virtualization setups | implemented (device side; system `usbredirparser` required) |
| raw-gadget | Linux userspace UDC, enumerate virtual devices on the local bus | implemented (Linux) |
| DCD | MCU device controller (implement `dcd::DcdOps`); endpoint events drive `DeviceHandler` directly, without URBs | implemented |

DCD is the second path kept on purpose: it does not implement `UrbExecutor`;
hardware events call the `DeviceHandler` endpoint interface directly, and only
MCU builds use it.

With raw-gadget the caller must first call `query_endpoints()` and build the
device with the returned addresses (UDCs with fixed numbering such as dummy_hcd
only accept their own numbers), then hand it to `raw_gadget::Gadget`; the
transport never remaps addresses. The IN request length is controlled by
`GadgetOptions::in_request_length` (16KB by default; larger values are rejected
by dummy_hcd). For OUT, when the device class provides a
`next_out_transfer_length()` hint the worker queues up to
`max_out_request_length` (64KB by default); without a hint it queues one MPS at
a time. Isochronous endpoints are not supported yet (the kernel raw-gadget API
cannot express isochronous packet descriptors).

The usbredir component depends only on the system `usbredirparser` (not
usbredirhost) and is skipped when it is not found (`USBIPDCPP_BUILD_USBREDIR`).
The current implementation is the device side: after the handshake it announces
the device/interface/endpoint information, handles control/bulk/interrupt
requests, configuration and alt settings, and interrupt IN streams. Isochronous
transfers follow the protocol's `start_iso_stream` / `stop_iso_stream` stream
model (IN keeps submitting URBs and reports each packet with its own status;
OUT batches packets into `pkts_per_urb` URBs, dropping stale isochronous packets
when the write queue backs up). Bulk streams, buffered bulk receiving and
host-side filtering are not supported yet.

They are siblings of USB/IP in the same layer; the device stack does not care.
USB/IP itself can be disabled with `USBIPDCPP_BUILD_USBIP=OFF`; asio is only
looked up when USB/IP or usbredir is enabled (the virtual-device frame scheduler
no longer depends on asio).
