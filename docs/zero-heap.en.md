# Runtime Zero Heap Allocation (MCU / DCD)

[中文版本](zero-heap.md)

This document explains how to make the device stack stop allocating heap memory
at runtime (after the session is established), and how to verify it with the
heap guard. It applies to the DCD and virtual-device path only; PC transports
(USB/IP, usbredir, asio) are unaffected and default builds keep their behavior.
For implementing custom devices see [custom-device.md](custom-device.md).

## Principles

- Allocation during initialization and connection setup is allowed; host
  traffic handling must not allocate.
- Capacities are configured through CMake cache variables and exposed as PUBLIC
  macros on `usbipdcpp_core`; every target using the library must see the same
  values (linking the exported CMake targets guarantees this). Downstream users
  do not modify library sources.
- Counting/structural containers use `FixedVector` (explicit failure when full);
  byte buffers use budgets plus boundary checks; both are proven by the heap
  guard.

## Build options

| Variable | Default | Purpose |
|---|---|---|
| `USBIPDCPP_TRANSFER_DATA_BYTES` | 0 | Payload budget per transfer; when >0 every pool slot is reserved at construction, no runtime allocation |
| `USBIPDCPP_TRANSFER_MAX_ISO_PACKETS` | 0 | ISO descriptor budget per transfer |
| `USBIPDCPP_TRANSFER_POOL_HEAP_FALLBACK` | 1 | 0 = reject when the transfer pool is exhausted (`no_buffer_space`), no `new` fallback |
| `USBIPDCPP_DCD_BUFFER_BYTES` | 0 | Per-endpoint / EP0 DCD buffer budget; validated and reserved at `start()` / endpoint enable |
| `USBIPDCPP_IN_PENDING_REQUESTS` | 0 | Suspended IN requests allowed per endpoint; inline storage is this value x `USBIPDCPP_MAX_ENDPOINTS` (capacity is independent per endpoint) |
| `USBIPDCPP_IN_MESSAGE_SLOTS` / `USBIPDCPP_IN_MESSAGE_BYTES` | 0 | Fixed message slots / inline bytes per slot |
| `USBIPDCPP_IN_STREAM_SCRATCH_BYTES` | 0 | Inline scratch for byte-stream IN responses; shorter reads when insufficient |
| `USBIPDCPP_MAX_ENDPOINTS` / `USBIPDCPP_MAX_IADS` / `USBIPDCPP_MAX_RNDIS_FRAMES` | 32 / 8 / 16 | Fixed-capacity container limits |

Typical MCU configuration (adjust to the actual device):

```bash
cmake -B build_mcu -G Ninja \
  -DUSBIPDCPP_TRANSFER_DATA_BYTES=4096 \
  -DUSBIPDCPP_TRANSFER_MAX_ISO_PACKETS=8 \
  -DUSBIPDCPP_TRANSFER_POOL_HEAP_FALLBACK=0 \
  -DUSBIPDCPP_DCD_BUFFER_BYTES=4096 \
  -DUSBIPDCPP_IN_PENDING_REQUESTS=8 \
  -DUSBIPDCPP_IN_MESSAGE_SLOTS=8 \
  -DUSBIPDCPP_IN_MESSAGE_BYTES=64 \
  -DUSBIPDCPP_IN_STREAM_SCRATCH_BYTES=256 \
  -DUSBIPDCPP_MAX_ENDPOINTS=8
```

## Overflow semantics

- Transfer length / ISO packet count over budget: `alloc_transfer_handle`
  returns nullptr and the device layer ends the session with
  `no_buffer_space` (a DCD control request turns into STALL).
- A DCD control OUT length is host-controlled; over budget it is an
  unsupported request and gets STALL.
- A DCD endpoint transfer length is derived from `DcdGadgetOptions`
  (`in_request_length`, `max_out_request_length`) and the descriptors; values
  above the budget are clamped. Only an MPS that alone exceeds the budget
  (not even one packet fits) is a configuration error and stops the device.
- More suspended IN requests than the **per-endpoint** depth: NAK backpressure
  (evict the oldest of that endpoint only, reply with an empty completion).
  Capacity is independent per endpoint, so a busy endpoint never evicts another
  endpoint's URB. Only exceeding `USBIPDCPP_MAX_ENDPOINTS` (a configuration
  error) rejects the new request; already suspended URBs are never touched.

## Verification: heap guard

Configure with `-DUSBIPDCPP_BUILD_HEAP_GUARD=ON` and link
`usbipdcpp_heap_guard`:

```cpp
#include "usbipdcpp/debug/HeapGuard.h"

// after initialization and connection setup
usbipdcpp::debug::arm_heap_guard();   // arm_heap_guard(true) aborts on the first allocation
// run the worst-case workload
usbipdcpp::debug::disarm_heap_guard();
assert(usbipdcpp::debug::heap_allocation_count() == 0);
```

The guard replaces the process-wide global `new/delete`; link it only once and
do not combine it with another allocator replacement. `tests/test_zero_heap.cpp`
is the minimal example; cases are skipped in builds without the zero-heap
options enabled.
