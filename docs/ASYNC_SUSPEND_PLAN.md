# Suspendable `await`

**Status: proposed 2026-12-23. Nothing here is built.** The model (section 2) and every
spelling (section 7) are the user's to decide.

[ASYNC_PLAN.md](ASYNC_PLAN.md) describes what exists: `await` of a held future runs it
inline or joins its thread, and `spawn` is one OS thread. This plan makes a waiting task give
its thread back, so that a server can hold many connections. It comes before `std.net`
because it decides the shape of that library.

## 1 · What it costs today, and what it could

Apple M5, 16 KiB pages, 2026-12-23. C and C++20 probes, not Prismio programs.

| | Measured |
|---|---|
| `pthread_create` + `pthread_join` | 19.8 us |
| A parked thread | 16.3 KiB |
| Threads one process could hold | 4,095 (`kern.num_taskthreads` = 4096) |
| A separate 64 KiB task stack with one page touched | 16.0 KiB |
| Two nested LLVM coroutine frames, total (system `clang++`) | 96 bytes, 2 allocations |
| Creating and suspending that pair | 50 ns |
| Resuming and finishing it | 21 ns |

The coroutine rows are a lower bound: no scheduler, no locks, no real I/O. The outer function
declares a 64-byte buffer that the optimiser evidently removed; a real handler also pays for
every I/O buffer live across a suspension. The thread figure is the process footprint and may
leave out kernel memory.

## 2 · The model

| | Stackless coroutines (proposed) | Stackful tasks (Go, fibers) |
|---|---|---|
| Waiting task costs | its live values | at least one page, 16 KiB here |
| Language | only `async fn` can suspend | any function can |
| Compiler | emit `llvm.coro.*`; a suspension effect | nearly nothing |
| Runtime | scheduler, I/O driver | the same, plus a context switch per architecture and stack sizing |
| WebAssembly, freestanding | works, single-threaded | needs its own mechanism |
| Foreign calls | a blocking one holds a worker | the same, and deep C frames need stack room |

**Proposed: stackless, through LLVM's switched-resume coroutines.** The language already has
`async fn` and `await`, so the colouring cost is mostly paid, and ASYNC_PLAN's stage 2 assumed
a state machine. LLVM splits the function *after* optimising it and lays out the frame, so the
compiler does not compute live sets and drops are emitted as they are today.

Checked: the pinned `opt` splits a hand-written `presplitcoroutine` function into resume,
destroy and cleanup parts under both `default<O0>` and `default<O2>`. The C API runs the same
named pipelines; that path is not yet exercised.

Stackful is the alternative if "no function colouring" matters more than memory per task.

## 3 · Semantics

What decides where work runs is whether it **can suspend** (below), not whether it says
`async`.

| Source | Today | Proposed |
|---|---|---|
| `spawn f(x)`, `spawn { }`, cannot suspend (every `async fn` without the effect included) | a thread | a thread |
| `spawn f(x)`, `spawn { }`, can suspend | a thread | a scheduler task |
| `await f(x)`, `f` cannot suspend | a call | a call |
| `await f(x)`, `f` can suspend | a call | a child coroutine; the parent suspends until it finishes |
| `join fut` in a plain function | runs or joins | drives it, blocking this thread |
| end of `scope { }` in an `async fn` | blocks | suspends |

**The suspension effect.** A function *can suspend* if it awaits something that can: a timer,
I/O, a channel, a task, or a function that can suspend. The compiler infers it over the call
graph. An `async fn` without the effect stays an ordinary function, so today's "a direct
`await` costs a call" holds. Whether the effect is visible for `std` functions that arrive as
bitcode, and through function values and trait methods, has to be checked first; an indirect
call assumes it can suspend.

**This is not free for existing programs.** An `async fn` that today receives on a channel or
joins a task would become one that suspends, and the blocking refusal below would reject some
that compile now. That is a source-breaking change and needs a migration (section 7 decides
the spelling). A suspending task on the single-worker scheduler also shares one core where it
had its own thread, so **the scheduler stays opt-in until stage 4** brings the worker pool.

**The blocking effect.** Its mirror: a plain function that blocks (channel receive, `join`,
a blocking read) holds a worker when a task calls it, and enough of those deadlock the pool.
The compiler infers this too and refuses such a call in an `async fn`, with an explicit way
to send it to a blocking pool. A foreign function cannot be inferred and has to be declared.

**The task.** The task header (state, waiter, result, reference count) lives in the coroutine
frame, so a spawned task is one allocation and the three-argument limit goes away for
scheduler tasks. Do not count on LLVM eliding a child frame.

## 4 · What the memory model needs

| Concern | Why | Rule |
|---|---|---|
| Arenas and `rt_arena_hint` are per-thread push/pop state | a suspended task may resume on another worker, or another task may run while its arena is open | **first: no arena may span a suspension.** Automatic placement (LAYOUT 7.1) skips such a block; an explicit `region` containing one is refused. Arena sites are lexical, so this is a static check. A `scope { }` lowers to the same statement (`REGION_STATEMENT`, `i3 = 1`) and is exempt. It rules out a per-request arena: section 7 |
| Stack-placed values (T0) live across `await` | the stack frame is gone | LLVM moves them into the coroutine frame; needs a test, not an assumption |
| Thread-local addresses cached across a suspension | a known coroutine hazard once runtime code is inlined into the program | test with `PRISMIO_INLINE_RUNTIME` on and off, under work stealing |
| Allocator caches are per thread | workers live long | a worker enters once; cross-thread frees already migrate |
| Non-atomic counts | a task can migrate | sound only while one task owns the value and the queue hand-off synchronises; audit every place that says "one thread" |
| `prismio_task_release` does a plain `--t->refs` | with the header in the frame, a worker completing the task races the handle's drop | an atomic count, or a defined completion hand-off |
| A borrow held across `await` | the owner may be another task | `scope` already bounds lifetimes; a `spawn { }` still takes rather than borrows |
| Destroying a suspended task | cancellation | the destroy edge must run the same drops and scope ends as a return |
| PIR interpreter, `--verify` | both assume `await` is a call | a deterministic single-worker scheduler keeps them comparable |

## 5 · Runtime

- **Scheduler.** A worker per core with a local queue and stealing. Build the single-worker
  one first: it is the whole of the WebAssembly target and the deterministic test mode.
- **I/O driver.** An operation-shaped interface, "start this read, wake me when it is done":
  native for IOCP (and io_uring later), emulated on kqueue and epoll. A readiness-shaped
  interface would have to be reworked for Windows. The buffer belongs to the operation until
  it completes, including a cancelled one.
- **Timers**, then **channels**: today a full or empty channel parks the thread on a condition
  variable. It needs a waiter list that holds either a thread or a task.
- **Child await** hands control straight to the child and back (symmetric transfer), so a
  long chain does not grow the stack. On WebAssembly this may need a trampoline.

## 6 · Stages

| Stage | Builds | Done when |
|---|---|---|
| 0 | A spike: one `async fn` emitted as a coroutine through `llvm-api-backend.c`, resumed by hand | frame size and resume cost in Prismio are measured; a T0 value and a `Vec` survive an `await`; a deep chain of child awaits at `-O0` does not overflow the stack; `--verify` is clean |
| 1 | Effect inference, lowering, single-worker scheduler, `sleep` | 100,000 sleeping tasks; a program with no suspension emits byte-identical IR |
| 2 | Arena rule, blocking-effect diagnostics, drops on every edge | the negative tests; `prismio verify` |
| 3 | Async channels | a pipeline of tasks on one worker completes |
| 4 | Worker pool with stealing, blocking pool | ThreadSanitizer stress; throughput against Tokio and Go |
| 5 | Cancellation and timeouts | a cancelled task releases everything it holds |
| 6 | I/O driver (kqueue, epoll, then IOCP), then `std.net` | an echo server with 10,000 connections, memory and p99 measured |

`src/` must not use any of this before a seed understands it (CLAUDE.md).

## 7 · Decisions for the user

1. **The model:** stackless (proposed) or stackful.
2. **A suspending call inside an `async fn`** such as a channel receive. Sketches, not syntax:
   - `await c.receive()`: every suspension is visible. Proposed.
   - `c.receive()`, suspending implicitly: less to write, suspension points are hidden.
   - a separate `c.receiveAsync()`: two names for each operation.
3. **`spawn` of a plain function:** stays a thread (proposed), or goes to the blocking pool.
4. **Default executor:** work stealing on every core (proposed), or one thread unless the
   program asks. The second keeps tasks from needing to be movable between threads.
5. **Cancellation:** how a task learns of it. `await` returning an error, or the task being
   destroyed at its suspension point. Timeouts in `std.net` depend on the answer.
6. **Arenas across `await`:** refuse them (proposed for the first version, and it can be lifted
   later), or give each task its own arena state, created on first use and switched in on
   resume. The second keeps the per-request arena, a natural pattern for a fast server.
7. **Sending a blocking call to the blocking pool** from an `async fn`. Spelling open;
   sketches: `await blocking(f(x))`, `await blocking { ... }`, or `spawn blocking f(x)`.
8. **Declaring that a foreign function blocks.** Spelling open; sketches: a modifier on
   `extern fn`, an attribute above it, or treating every foreign function as blocking unless
   it is declared not to be.
