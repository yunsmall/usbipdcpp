# Device-Model Runtime Zero Heap Allocation (MCU / DCD)

[中文版本](zero-heap.md)

**Contract: only the DCD-driven `DeviceHandler` and the device classes are
covered. Initialization/connection setup may allocate; once host traffic starts,
their data path does not allocate.**

This is not "the library never touches the heap": device assembly, connection
setup, strings/descriptors and thread creation still allocate. USB/IP, usbredir,
raw-gadget, loopback and their URB bridge (including `VirtualDeviceUrbBridge`'s
parked-URB queues and raw-gadget's pending table/ioctl buffers) are **outside
this contract**: raw-gadget reaches the same device classes through the bridge,
so the classes keep their zero-heap behavior, but the full raw-gadget path is not
zero heap. MCU/DCD builds do not use these transports; do not apply this profile
to PC transports expecting zero heap.

Default (PC) builds impose no limits; budgets exist only when configured
explicitly or when the profile is enabled. **Normal builds must fully exploit the
heap**: every corresponding container is unbounded and grows on demand; fixed
capacities exist only with `USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON`.

## Three ways to use it

```bash
# PC: no configuration, behaves like a normal build
cmake -B build -G Ninja ...

# MCU: one switch enables the profile (unset budgets take the defaults below)
cmake -B build_mcu -G Ninja -DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON ...

# Tune a single item: explicit numbers always win, 0 means "no limit"
cmake -B build_mcu -G Ninja -DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON \
      -DUSBIPDCPP_IN_MESSAGE_BYTES=512
```

Priority: **explicit item > profile > 0 (unlimited)**. Every budget uses the
same convention: `0 = unlimited / allocate on demand`, non-zero = budget.

## Passing options on the CMake command line

```bash
# first configure
cmake -B build_mcu -G Ninja \
  -DUSBIPDCPP_DEVICE_RUNTIME_NO_HEAP=ON \
  -DUSBIPDCPP_IN_MESSAGE_BYTES=512

# adjust an existing build directory (-D updates the cache, then regenerates)
cmake -B build_mcu -DUSBIPDCPP_IN_MESSAGE_BYTES=256

# inspect the resolved values
cmake -LA -N build_mcu | grep USBIPDCPP_
```

Notes:

- `-D` only takes effect at configure time; run `cmake --build` afterwards.
- Cache variables are not reset when switching profiles: `auto` items are
  re-resolved against the new `DEVICE_RUNTIME_NO_HEAP` value on the next configure;
  numbers you set explicitly stay as they are.
- Set an item back to `auto` to return it to the profile default:
  `-DUSBIPDCPP_XXX=auto`.
- CMake validates the values (non-numeric input, endpoint count outside 1..32,
  message slot/bytes mismatch) and fails at configure time.

## Builds without the library's CMake (ESP-IDF and similar)

The headers only consume compile definitions, not the cache. Without CMake,
define macros manually following the same priority. **Every translation unit
must see the same set of values** (`FixedVector` capacities and `inline
constexpr` constants participate in types/layout; mixing values is an ODR
violation).

Define only the profile and let the header fill the defaults:

```cmake
# ESP-IDF component CMakeLists.txt
idf_component_register(SRCS ${srcs} INCLUDE_DIRS include)
target_compile_definitions(${COMPONENT_LIB} PUBLIC
        USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=1)
```

Override individual items by adding the macro:

```cmake
target_compile_definitions(${COMPONENT_LIB} PUBLIC
        USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=2048
        USBIPDCPP_IN_MESSAGE_BYTES=64)
```

If the framework only offers global compile options (IDF's
`add_compile_definitions`, `CXXFLAGS`, ...), put the same set at the top level:

```cmake
add_compile_definitions(
        USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=4096
        USBIPDCPP_IN_REQUESTS_PER_ENDPOINT=4)
```

If you add sources to the project manually, use the library `CMakeLists.txt`
lists (`CORE_SRC_FILES`, `CORE_TRANSFER_SRC_FILES`, `CORE_HANDLER_SRC_FILES`,
`UTILS_SRC_FILES`, and the `*_SRC_FILES` of the components you use) rather than
picking files by hand — the constants live in a header that all of them
include.

Without CMake there is no `auto` resolution: undefined items are filled by
`BuildConfig.h` according to `USBIPDCPP_DEVICE_RUNTIME_NO_HEAP`; defined items are used
verbatim.

## Budgets

| Variable | Scope and unit | Meaning of 0 | MCU default | On overflow |
|---|---|---|---|---|
| `USBIPDCPP_TRANSFER_PAYLOAD_BYTES` | Data buffer per transfer (bytes; the URB's `transfer_buffer_length`) | allocate on demand | 4096 | transfer handle allocation fails → session `no_buffer_space` / DCD control STALL |
| `USBIPDCPP_TRANSFER_ISO_PACKETS` | ISO packet descriptors per ISO transfer (count) | allocate on demand | 8 | same |
| `USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP` | Pool-exhaustion policy switch (0/1) | — (0/1 switch) | 0 | 1 = fall back to `new` when the pool is empty; 0 = reject the transfer |
| `USBIPDCPP_DCD_ENDPOINT_BYTES` | Model-transfer buffer per enabled endpoint (bytes; EP0 uses the control budget) | allocate on demand | 4096 | hints are clamped to the budget; a packet MPS above it stops the device (configuration error) |
| `USBIPDCPP_DCD_CONTROL_BYTES` | Setup/data buffer per EP0 control transfer (bytes) | allocate on demand | 4096 | control OUT above budget → STALL; control IN response above budget → STALL |
| `USBIPDCPP_IN_REQUESTS_PER_ENDPOINT` | Suspended IN URB residency depth per endpoint (count; URB bridge paths such as USB/IP, usbredir and raw-gadget — DCD bypasses it) | unbounded | 8 | evict the oldest of that endpoint only, empty completion (NAK backpressure); capacity is per endpoint |
| `USBIPDCPP_IN_MESSAGE_SLOTS` | Queue slots per message-mode IN endpoint (count; HID reports, ECM notifications, RNDIS notifications) | unbounded | 8 | drop the oldest per `drop_oldest`, or return false |
| `USBIPDCPP_IN_MESSAGE_BYTES` | Maximum message size per slot (bytes) | — | 1024 | oversize messages cannot be queued; a pending request can still be served directly (truncated) |
| `USBIPDCPP_IN_STREAM_SCRATCH_BYTES` | Ring buffer per byte-stream IN endpoint (bytes; CDC TX, Pipe IN, ECM/RNDIS TX frames) | reusable heap buffer | 256 | short read; remaining data stays buffered; writers are truncated to the free space |
| `USBIPDCPP_OUT_MESSAGE_SLOTS` | Queue slots per message-mode OUT endpoint (count; ECM/RNDIS receive frames, Pipe OUT; MSC staging is bounded by the transfer budget) | unbounded | 8 | when full, `can_receive` returns false and the transport layer NAKs/parks the URB per USB 2.0 §8.5.1 |
| `USBIPDCPP_OUT_MESSAGE_BYTES` | Byte capacity per OUT message slot; Pipe splits a larger transfer into chunks | allocate on demand | `TRANSFER_PAYLOAD_BYTES` | oversize frames are dropped whole at the protocol boundary; never truncated |
| `USBIPDCPP_OUT_STREAM_BYTES` | Ring buffer for byte-stream OUT endpoints (CDC RX) | allocate on demand | `TRANSFER_PAYLOAD_BYTES` | when the whole transfer does not fit, `can_receive` returns false (NAK); no truncation |

In the profile, `OUT_MESSAGE_BYTES`/`OUT_STREAM_BYTES` follow
`TRANSFER_PAYLOAD_BYTES` (the zero-heap transfer pool already rejects larger
URBs). Static assertions prevent configurations where a buffer can never fit a
single transfer (a permanent URB park).

`IN_MESSAGE_BYTES` must be > 0 when `IN_MESSAGE_SLOTS > 0`, and
`OUT_MESSAGE_BYTES` must be > 0 when `OUT_MESSAGE_SLOTS > 0` (CMake errors out).

## Hard limits and derived values

| Variable | Scope and unit | Default | Notes |
|---|---|---|---|
| `USBIPDCPP_MAX_ENDPOINTS` | Endpoint table entries per device (count, 1..32) | 32 | USB specification limit, not a zero-heap budget |
| `USBIPDCPP_MAX_RNDIS_FRAMES` | Inline frame-table capacity per RNDIS interface (frames) | 0 | 0 = dynamic; in the zero-heap profile the inline capacity is derived as `TRANSFER_PAYLOAD_BYTES / 44 + 1`; can be overridden |

IADs no longer have a fixed limit: they are registered during device assembly
only and use `SmallVector<InterfaceAssociation, 4>`, spilling to the heap in
that phase when needed.

## Overflow semantics

- Transfer length / ISO packets over budget: allocation is refused; USB/IP ends
  the session with `no_buffer_space`, DCD control requests STALL.
- Transfer pool exhausted with `ALLOW_HEAP=0`: reject the transfer, no hidden
  heap growth.
- Suspended IN requests beyond the per-endpoint depth: evict that endpoint's
  oldest with an empty completion; other endpoints are untouched. Only
  exceeding `MAX_ENDPOINTS` (configuration error) rejects a new request, and it
  never touches already suspended URBs.
- Message slots full: drop oldest or return false; oversize messages cannot be
  queued but can be sent directly to a pending request.
- Byte-stream scratch too small: short read, remaining data stays buffered.
- **OUT admission (USB 2.0 §8.5.1)**: `can_receive(address, length)` returns
  true only when the whole transfer fits. false means the endpoint has no space;
  the transport layer parks the URB (data stays in the transfer buffer) and the host sees
  NAK and retries. Device classes never truncate or accept half a transfer.
- **ECM (ECM 1.2 §3.3.1)**: segment boundaries are short packets/ZLPs. A segment
  over the assembly budget is dropped whole until the next boundary, then the
  stream resynchronizes; no half frame ever reaches the upper layer.
- **RNDIS ([MS-RNDIS] §2.2.14)**: message boundaries come from `MessageLength`;
  an over-budget message is dropped whole and the stream resynchronizes.
- **Isochronous (USB 2.0 §5.6.5)**: no handshake, so no backpressure; buffers
  are sized for one maximum transfer. UAC drops an over-budget frame; UVC
  references the video source buffer directly.
- **MSC (BOT 1.0 §5.3.2/§6.7)**: when staging cannot hold a whole
  WRITE/READ/UNMAP, the command fails before the data stage with Command Failed
  and a bulk STALL; staging is never overrun.
- DCD endpoint MPS above the endpoint budget: configuration error, stop the device.

## Zero-copy paths

URB transports create the URB themselves: obtain the endpoint operator with the
executor's `operator_for_endpoint(ep)`, allocate a transfer with
`alloc_transfer_handle(request, storage)`, fill it, then hand it to the device
model via `receive_urb(request, std::move(transfer), ep)` (returns `std::error_code`;
transfer ownership moves to the executor). Device models only touch the data
through the operator — there is no
`TransferSource`. DCD bypasses URBs and calls the endpoint callbacks directly:

- **DCD**: every endpoint keeps a runtime buffer sized from `DCD_ENDPOINT_BYTES`
  (or the integrator's OUT request limit). IN calls `read_in` on that buffer and
  submits the returned bytes to the controller through `ep_xfer`; OUT fills the
  same buffer and passes it to `on_out` as `data`. There is no `TransferHandle`,
  operator, or extra copy. The buffer is not reused for the next mount until the
  controller has completed it.
- **raw-gadget**: IN passes the ioctl data area as `storage` and, on completion,
  compares whether `transfer_buffer` still points at that ioctl buffer — if so it is
  written with EP_WRITE directly. OUT uses the ioctl data area as the transfer
  storage. Operators that reject external storage fall back to a copy.
- **USB/IP**: the socket reads straight into the transfer buffer and RET_SUBMIT
  writes back from the same buffer (already zero-copy). MSC OUT/IN use the
  operator's `receive_direct`/`send_direct` to move data between socket and file
  with splice/sendfile, without an intermediate buffer.
- **usbredir**: completion data is passed to usbredirparser as a read-only span
  of `transfer_buffer` with no intermediate buffer; usbredirparser still copies
  it into its own packet buffers, so that single queued copy remains.
- **UVC**: the pointer returned by `VideoSource::get_frame` stays valid until the
  next frame; the handler chunks that buffer directly instead of copying the
  whole frame (no large allocation in either build).
- **UAC**: an isochronous OUT frame is copied into fixed scratch before applying
  volume/mute; isochronous transfers have no handshake, so an over-budget frame
  is dropped (USB 2.0 §5.6.5).
- **OUT direction**: device classes copy each whole OUT transfer into fixed ring
  buffers/message slots so the NAK contract holds; MSC's mmap/splice direct path
  bypasses these buffers.
- **Not covered**: EP0 control transfers still use the copy path, because their
  handlers access the transfer's internal buffer and setup data directly.

A custom transport executor implements `UrbExecutor::receive_urb(const TransferRequest &,
TransferHandle, UsbEndpoint)` (returns `std::error_code`; transfer is consumed by value)
and accesses data through the endpoint
operator's `transfer_buffer`/`payload_offset`; for zero-copy, implement the operator's
`send_direct`/`receive_direct`. Device classes never see these objects: an endpoint
that wants direct I/O implements `start_direct_in`/`start_direct_out` and returns a
`DirectIoSource`/`DirectIoSink` (see section 6 of
`docs/architecture/device-core.en.md`).

## Verification: heap guard

Configure with `-DUSBIPDCPP_BUILD_HEAP_GUARD=ON` and link `usbipdcpp_heap_guard`:

```cpp
#include "usbipdcpp/debug/HeapGuard.h"

// after device assembly and connection setup
usbipdcpp::debug::arm_heap_guard();   // arm_heap_guard(true) aborts on the first allocation
// run the worst-case workload
usbipdcpp::debug::disarm_heap_guard();
assert(usbipdcpp::debug::heap_allocation_count() == 0);
```

The guard replaces the process-wide global `new/delete`; link it only once.
`tests/test_zero_heap.cpp` is the verification suite; cases are skipped in
builds without the zero-heap options.

Covered device-model runtime scenarios:

- IN: HID report queue, CDC TX byte stream, ECM/RNDIS TX frames, Pipe IN FIFO;
- OUT: CDC receive ring (including repeated wrap), ECM single/multi-transfer
  frame assembly, RNDIS single/partial message reassembly, Pipe OUT
  single/multi-chunk;
- control/config: CDC `SET_LINE_CODING`, MSC `INQUIRY`, Pipe standard-request
  hooks, DCD endpoint-buffer enable on `SET_CONFIGURATION`;
- generic transfer pool steady state.

**Scope note**: host requests during enumeration are runtime, but descriptor
replies now use the span path (`copy_descriptor`/`copy_*_descriptor` write
directly into the caller's buffer and return the full required length); they no
longer build `data_type`, `vector` or `wstring`, so zero-heap builds do
not allocate there. Thread creation and `StringPool` contents still belong to
device/connection setup and are outside the runtime zero-allocation promise; the
RNDIS OID response queue uses fixed-capacity message slots.

**Both builds are verified**: the normal build runs the same device-class tests
to prove the dynamic containers are unbounded and no fixed capacity leaked out;
the zero-heap build tightens every container at compile time and asserts with
the heap guard.
