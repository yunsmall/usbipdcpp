# Runtime Zero Heap Allocation (MCU / DCD)

[中文版本](zero-heap.md)

**Contract: allocation is allowed during initialization/connection setup;
the host-traffic path must not allocate at runtime.**
This is not "the library never touches the heap": device assembly, connection
setup, strings/descriptors and thread creation still allocate. What becomes
fixed is the runtime data path.

Default (PC) builds impose no limits; budgets exist only when configured
explicitly or when the MCU profile is enabled. PC transports (USB/IP,
usbredir, asio, usbredirparser) are unaffected.

## Three ways to use it

```bash
# PC: no configuration, behaves like a normal build
cmake -B build -G Ninja ...

# MCU: one switch enables the profile (unset budgets take the defaults below)
cmake -B build_mcu -G Ninja -DUSBIPDCPP_RUNTIME_NO_HEAP=ON ...

# Tune a single item: explicit numbers always win, 0 means "no limit"
cmake -B build_mcu -G Ninja -DUSBIPDCPP_RUNTIME_NO_HEAP=ON \
      -DUSBIPDCPP_IN_MESSAGE_BYTES=512
```

Priority: **explicit item > profile > 0 (unlimited)**. Every budget uses the
same convention: `0 = unlimited / allocate on demand`, non-zero = budget.

## Passing options on the CMake command line

```bash
# first configure
cmake -B build_mcu -G Ninja \
  -DUSBIPDCPP_RUNTIME_NO_HEAP=ON \
  -DUSBIPDCPP_IN_MESSAGE_BYTES=512

# adjust an existing build directory (-D updates the cache, then regenerates)
cmake -B build_mcu -DUSBIPDCPP_IN_MESSAGE_BYTES=256

# inspect the resolved values
cmake -LA -N build_mcu | grep USBIPDCPP_
```

Notes:

- `-D` only takes effect at configure time; run `cmake --build` afterwards.
- Cache variables are not reset when switching profiles: `auto` items are
  re-resolved against the new `RUNTIME_NO_HEAP` value on the next configure;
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
        USBIPDCPP_RUNTIME_NO_HEAP=1)
```

Override individual items by adding the macro:

```cmake
target_compile_definitions(${COMPONENT_LIB} PUBLIC
        USBIPDCPP_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=2048
        USBIPDCPP_IN_MESSAGE_BYTES=64)
```

If the framework only offers global compile options (IDF's
`add_compile_definitions`, `CXXFLAGS`, ...), put the same set at the top level:

```cmake
add_compile_definitions(
        USBIPDCPP_RUNTIME_NO_HEAP=1
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=4096
        USBIPDCPP_IN_REQUESTS_PER_ENDPOINT=4)
```

If you add sources to the project manually, use the library `CMakeLists.txt`
lists (`CORE_SRC_FILES`, `CORE_TRANSFER_SRC_FILES`, `CORE_HANDLER_SRC_FILES`,
`UTILS_SRC_FILES`, and the `*_SRC_FILES` of the components you use) rather than
picking files by hand — the constants live in a header that all of them
include.

Without CMake there is no `auto` resolution: undefined items are filled by
`BuildConfig.h` according to `USBIPDCPP_RUNTIME_NO_HEAP`; defined items are used
verbatim.

## Budgets

| Variable | Scope and unit | Meaning of 0 | MCU default | On overflow |
|---|---|---|---|---|
| `USBIPDCPP_TRANSFER_PAYLOAD_BYTES` | Data buffer per transfer (bytes; the URB's `transfer_buffer_length`) | allocate on demand | 4096 | transfer handle allocation fails → session `no_buffer_space` / DCD control STALL |
| `USBIPDCPP_TRANSFER_ISO_PACKETS` | ISO packet descriptors per ISO transfer (count) | allocate on demand | 8 | same |
| `USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP` | Pool-exhaustion policy switch (0/1) | — (0/1 switch) | 0 | 1 = fall back to `new` when the pool is empty; 0 = reject the transfer |
| `USBIPDCPP_DCD_ENDPOINT_BYTES` | Model-transfer buffer per enabled endpoint (bytes; EP0 uses the control budget) | allocate on demand | 4096 | hints are clamped to the budget; a packet MPS above it stops the device (configuration error) |
| `USBIPDCPP_DCD_CONTROL_BYTES` | Setup/data buffer per EP0 control transfer (bytes) | allocate on demand | 4096 | control OUT above budget → STALL; control IN response above budget → STALL |
| `USBIPDCPP_IN_REQUESTS_PER_ENDPOINT` | Suspended IN request queue depth per endpoint (count; endpoints are independent) | unbounded | 8 | evict the oldest of that endpoint only, empty completion (NAK backpressure); capacity is per endpoint |
| `USBIPDCPP_IN_MESSAGE_SLOTS` | Queue slots per message-mode IN channel (count) | unbounded | 8 | drop the oldest per `drop_oldest`, or return false |
| `USBIPDCPP_IN_MESSAGE_BYTES` | Maximum message size per slot (bytes) | — | 1024 | oversize messages cannot be queued; a pending request can still be served directly (truncated) |
| `USBIPDCPP_IN_STREAM_SCRATCH_BYTES` | Packet-assembly scratch buffer per byte-stream IN channel (bytes) | reusable heap buffer | 256 | short read; remaining data stays buffered |

`IN_MESSAGE_BYTES` must be > 0 when `IN_MESSAGE_SLOTS > 0` (CMake errors out).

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
- DCD endpoint MPS above the endpoint budget: configuration error, stop the device.

## Zero-copy paths

Transports create the URB themselves: allocate a transfer with the device handler's
`TransferOperator::alloc_transfer_handle(request, storage)`, fill it, then hand it
to the device model via `receive_urb(request, std::move(transfer), ep, ec)`. Device
models only touch the data through the operator — there is no `TransferSource`:

- **DCD**: OUT passes the endpoint buffer as `storage`; when the operator accepts it,
  the transfer points straight at the endpoint buffer with no copy. IN data written
  by the model through `transfer_buffer` is submitted to the controller as-is; the
  completion callback keeps the in-flight `TransferHandle` alive until the controller
  is done with it.
- **raw-gadget**: IN passes the ioctl data area as `storage` and, on completion,
  compares whether `transfer_buffer` still points at that ioctl buffer — if so it is
  written with EP_WRITE directly. OUT uses the ioctl data area as the transfer
  storage. Operators that reject external storage fall back to a copy.
- **USB/IP**: the socket reads straight into the transfer buffer and RET_SUBMIT
  writes back from the same buffer (already zero-copy). MSC OUT/IN use the
  operator's `receive_direct`/`send_direct` to move data between socket and file
  with splice/sendfile, without an intermediate buffer.
- **usbredir**: usbredirparser owns its packet buffers, so one copy remains.
- **Not covered**: isochronous endpoints and EP0 control transfers still use the
  copy path, since their handlers access the transfer's internal buffer and ISO
  descriptors directly.

A custom `AbstDeviceHandler` implements `receive_urb(const TransferRequest &,
TransferHandle, UsbEndpoint, error_code &)` and accesses data through
`transfer_buffer`/`payload_offset`/`set_actual_length`; bind the `storage` argument
of `alloc_transfer_handle` to get zero-copy.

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
`tests/test_zero_heap.cpp` is the minimal example; cases are skipped in builds
without the zero-heap options.

**Scope note**: the zero-allocation verification currently covers the transfer,
IN-channel and DCD budget paths. Control-plane descriptor construction during
enumeration, thread creation and string pools belong to initialization /
connection setup and are outside the runtime zero-allocation promise.
