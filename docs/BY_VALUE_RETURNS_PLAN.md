# Returning small structs by value

A function that returns a struct allocates a box and returns the pointer. This removes the allocation
where nothing needs it. It covers the part of MEM-009 (result slots for fresh struct returns) that
costs memory, and none of MEM-027 (every struct is still passed by pointer).

## Why the optimiser did not already do it

`rt_base_alloc` and `rt_free` are tagged as an allocator pair, so LLVM removes an allocation it can see
both ends of. With two `return`s, inlining leaves the caller with a phi of two allocations and one
release, and neither is removed. In the COBS port that was 2 allocations for every encode and decode.

## Stage 1: split in the backend (`split_box_returns`, runtime/llvm-api-backend.c)

Before the pipeline, on the merged module, a function is split into `name.value`, which holds the body
and returns the fields, and `name`, an `alwaysinline` wrapper that calls it and boxes them. Inlined,
the wrapper is one allocation beside one release.

A function qualifies when every `return` hands back a box that nothing else can hold: allocated here
with `rt_base_alloc`, or returned by another qualifying function, and otherwise only read, written or
released. The struct has at most 8 scalar fields and 64 bytes. Anything not provable keeps today's code.

- No front end, ownership or ABI change: callers, function values and trait tables see the same function.
- `--verify` builds allocate through the ledger's pair, so nothing splits there and ledger counts are
  unchanged. `--verify` therefore does not exercise this path.
- Skipped: debug info, coroutines, varargs, `-O0`.
- `PRISMIO_BOX_RETURNS=0` turns it off, to measure against.

## What is left

- A callee that lends its result to a function before returning it does not qualify.
- A caller that keeps the result (stores it, pushes it into a `Vec`) still allocates, as it must.
- Arrays as fields, and structs over 64 bytes.
- Passing small structs in registers (MEM-027).
- Building the box in the caller's frame when the caller is not inlined (the rest of MEM-009).

## Verified

`suite full` 1258/1258 in a copy (2027-01-01); the compiler builds itself to identical IR with it; the fixture
and COBS ran clean under Guard Malloc with the slab off. COBS: 2 allocations per encode+decode to 0,
3,783M to 3,276M instructions (C: 2,882M), code 7,704 to 7,128 bytes. Not run: Linux, the gate.
