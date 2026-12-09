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
        Src["TransferSource"]
        Sink["TransferDataSink"]
        Resp["TransferResponder"]
    end

    subgraph device["device: virtual device stack"]
        VDH["VirtualDeviceHandler"]
        VIH["VirtualInterfaceHandler"]
        Ch["In/OutTransferChannel"]
        Sch["TransferScheduler"]
    end

    subgraph transport["transport: adapters"]
        UsbIp["USB/IP (implemented)<br/>Server / Session / protocol"]
        Redir["usbredir (implemented)"]
        Loop["loopback (implemented)"]
        Raw["raw-gadget (implemented, Linux)"]
    end

    subgraph host["host: host-side executors"]
        LibUsb["libusb DeviceHandler"]
    end

    UsbIp --> Req
    Redir --> Req
    Loop --> Req
    Raw --> Req
    Req --> VDH
    VDH --> VIH
    VIH --> Ch
    VIH --> Sch
    LibUsb --> Comp
    Ch --> Comp
    Sch --> Comp
    VDH --> Comp
    Comp --> Resp
    Resp --> UsbIp
    Resp --> Redir
    Resp --> Loop
    Resp --> Raw

    Src -.-> VDH
    Sink -.-> Comp
    TH -.-> Comp
    Dev -.-> VDH
```

Dependencies are strictly one-way:

- `core` depends only on the standard library and generic utilities. It knows
  neither USB/IP nor libusb.
- `device` depends on `core` only.
- `transport` depends on `core` and may drive `device` or `host`.
- `host/libusb` depends on `core` only. It submits URBs to real hardware and
  never sees a wire format.

Current paths before the directory reorganization:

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
| transport/usbredir | `include/usbipdcpp/transport/usbredir/` (namespace `usbipdcpp::usbredir`) |
| host/libusb | `include/usbipdcpp/host/libusb/` |

## 2. One URB's path

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session
    participant Handler
    participant Op
    participant Chan
    participant Resp
    participant Sock

    Client->>Session: CMD_SUBMIT(seqnum, ep, direction, length, setup)
    Session->>Session: parse fixed header, build TransferRequest
    Session->>Session: build SocketTransferSource(payload + iso descriptors)
    Session->>Handler: receive_urb(request, source, ep, interface)
    Handler->>Op: alloc_transfer_handle(request)
    Note right of Op: buffers owned by the executor<br/>Generic / libusb_transfer / mmap slot
    Handler->>Op: recv_transfer_data(handle, source)
    alt data available immediately
        Handler->>Chan: dispatch to control/bulk/interrupt/iso
        Chan->>Resp: submit(TransferCompletion)
        Resp->>Resp: convert to RET_SUBMIT (or RET_UNLINK if cancelled)
        Resp->>Sock: enqueue, sender thread writes
        Sock->>Op: write_transfer_data(handle, SocketDataSink)
        Op->>Sock: writev(packet data + iso descriptors)
    else must wait
        Chan-->>Handler: parked, completed later by channel or scheduler
        Note right of Chan: completion also goes submit -> RET_SUBMIT
    end
```

Key points:

- **One request representation**: `TransferRequest` holds only id, endpoint,
  direction, flags, length, setup and iso packet count. USB/IP-only fields such
  as `devid`/`busid` stay in the adapter.
- **Payload is read on demand**: the device side can read the `TransferSource`
  in chunks (embedded backends) or in one go (default). Unread bytes are
  drained by the adapter, keeping the next command aligned.
- **Buffer ownership stays in `TransferOperator`**: `TransferCompletion` only
  carries a `TransferHandle`; the adapter calls `write_transfer_data` to let
  the operator write its buffer to a `TransferDataSink`. No extra copy is
  introduced.
- **Same number of virtual calls as before**: one for `receive_urb`, one for
  `submit`, one for `write_transfer_data`.

## 3. Cancellation (UNLINK)

```mermaid
sequenceDiagram
    autonumber
    participant Client
    participant Session as Session (adapter)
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
  "-ECONNRESET when cancelled") live entirely in the `Session` adapter.
- There is no `id -> cmd_seqnum` map. The token sits on the executor's existing
  in-flight record (libusb's `callback_args`); it is 0 on normal completion,
  with no extra lookup.

## 4. Zero-copy capability

```mermaid
flowchart TD
    A["storage backend sends/receives IN/OUT data"] --> B{"sink/source.direct_io().handle >= 0 ?"}
    B -- no (memory source / usbredir / raw-gadget) --> C["plain append+flush / read"]
    B -- yes (USB/IP socket) --> D["sendfile / TransmitFile / splice"]
    D -- success --> E["done, bypasses user-space buffer"]
    D -- unsupported (ec empty) --> C
    D -- failed midway (ec set) --> F["report error, do not resend (avoid duplicate bytes)"]
```

`direct_io()` is a single virtual call returning a POD:

```cpp
struct DirectTransferIo {
    std::intptr_t handle = -1;
    void *context = nullptr;
    void (*mark_consumed)(void *, std::size_t) noexcept = nullptr;
};
```

Only `SocketTransferSource` / `SocketDataSink` override it. No RTTI is used and
the byte-stream base classes carry no fd semantics; backends that cannot do
zero-copy do not implement anything.

## 5. Threading

| Thread | Responsibility | Safety boundary |
|---|---|---|
| Session receiver | parse commands, call `receive_urb`, handle cancellation | serialized per connection; device state guarded by each handler's own locks |
| Session sender | dequeue RET_SUBMIT/RET_UNLINK and write the socket | queue is locked; write failure interrupts the receiver |
| Device send threads (HID/UAC) | produce data and push into channels | channels are internally locked; `submit` is callable from any thread |
| TransferScheduler | emulate frame pacing for parked URBs | passive queue/deadline logic (no asio, no thread); an `IsoSchedulerDriver` calls `poll()` when due — thread driver by default, RTOS timer driver can be injected; callbacks must return quickly |
| libusb event thread | libusb completion callbacks | in-flight table uses `shared_mutex`; enqueue then wake the sender |

`TransferResponder::submit` is safe from any thread (the implementation owns the
queue and wakeup). The device side must not submit after `on_disconnection`
returns.

## 6. Adding a transport

1. Implement `TransferResponder`: translate a `TransferCompletion` into your
   own wire response, and the completion's `cancel_token` into your own
   cancellation response (RET_UNLINK for USB/IP);
2. Implement `TransferSource` (payload + iso descriptors); override
   `direct_io()` if the transport can do zero-copy.
3. Call `handler->on_new_connection(responder, ec)` when a connection is
   established and `on_disconnection` when it ends.
4. On a request, build a `TransferRequest`, call `handler->receive_urb`, then
   `source.drain(ec)`.
5. On cancellation, call `handler->cancel_transfer(id, token)` and answer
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

With raw-gadget the caller must first call `query_endpoints()` and build the
device with the returned addresses (UDCs with fixed numbering such as dummy_hcd
only accept their own numbers), then hand it to `raw_gadget::Gadget`; the
transport never remaps addresses. Isochronous endpoints are not supported yet
(the kernel raw-gadget API cannot express isochronous packet descriptors).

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
