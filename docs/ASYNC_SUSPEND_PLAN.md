# Explicit async, one networking API

**Status: proposed 2026-12-23. Stage 0 passed (section 8); the first part of stage 1 is in the tree (section 9).** Spellings are sketches and are the
user's to decide (section 7), except `scope(runtime) { }`, which the user chose.

[ASYNC_PLAN.md](ASYNC_PLAN.md) describes what exists: `await` of a held future runs it
inline or joins its thread, and `spawn` is one OS thread. This plan lets a waiting task give
its thread back, so that a server can hold many connections, **without a second style of
code**. It comes before `std.net` because it decides the shape of that library.

Set by the user on 2026-12-23: networking is critical, so **nothing about it is inferred**.
Waits are written, where a task runs is written, and the program keeps control. The work is to
make those abstractions small and clean. (An earlier draft had the compiler infer what
suspends and pick a thread or a task; that is dropped.)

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

## 2 · The rules

1. **A wait is visible.** Only an `async fn` suspends, and every place it can is an `await`.
2. **One name per operation.** `read` is async. Plain code writes `join conn.read(...)`, which
   is today's synchronous `await` and blocks the thread. There is no `readSync`.
3. **Where tasks run is written.** A plain `scope` uses threads, as today. A runtime is a value
   the program creates, with its thread count, and tasks go on it only when the code says so.
4. **No silent fallback.** A blocking call inside an `async fn` is a compile error; blocking
   work is sent to a pool explicitly.
5. **The caller owns the limits:** buffers, timeouts, concurrent tasks, backlog, socket
   options. The raw descriptor stays reachable.
6. **Failure is a value.** Operations answer `Result<T, NetError>`.

```
// Sketch: only `scope(runtime)` is decided, and std.net does not exist.
import std.net

async fn echo(sink conn: Connection) {
    let mut buffer = Buffer(4096)
    while let Result.Ok(n) = await conn.read(buffer, timeout = seconds(30)) {
        if (n == 0) { return }                       // the client closed
        if let Result.Err(_) = await conn.writeAll(buffer, n) { return }
    }
}

fn main() {
    let runtime = Runtime(threads = 8)
    let server = expect(Listener.bind("127.0.0.1", 8080))
    scope(runtime, limit = 10_000) {                 // the spelling of `limit` is open
        while let Result.Ok(conn) = join server.accept() {
            spawn echo(conn)
        }
    }
}
```

The same `echo` runs one client with `join echo(conn)`, a thread per client under a plain
`scope`, or a pool under a runtime with a limit.

## 3 · The layers

| Layer | Holds | The program controls |
|---|---|---|
| `std.net` | `Listener`, `Connection`, `UdpSocket`, `Address` | buffers, timeouts, socket options |
| `std.task` | `scope`, `spawn`, `Runtime` | where tasks run, how many, how they stop |
| runtime | scheduler, I/O driver (section 5) | nothing directly |

| Source | Today | Proposed |
|---|---|---|
| `await f(x)` | a call, or runs or joins the future | the same, and the caller suspends if `f` does |
| `join fut` | runs or joins | the same; blocks this thread until it is done |
| `spawn f(x)` in a plain `scope` | a thread | a thread |
| `spawn f(x)` in a scope on a runtime | | a task on that runtime |
| end of a runtime's `scope` | | suspends in an `async fn`, blocks elsewhere |

- **What counts as blocking is declared**, on the `std` functions that block and on foreign
  ones. The compiler follows calls so that a plain function cannot hide one. This only
  refuses code; it never changes how code runs.
- **That refusal is source-breaking:** an `async fn` that receives on a channel or joins a
  task compiles today. It needs a migration.
- **The mechanism is stackless coroutines** through LLVM: a waiting task costs its live
  values, and it works on WebAssembly. Stage 0 built them through the C API
  (section 8).
- **The task** (state, waiter, result, reference count) lives in the coroutine frame, so a
  spawned task is one allocation and the three-argument limit goes away for it.

## 4 · What the memory model needs

| Concern | Why | Rule |
|---|---|---|
| Arenas and `rt_arena_hint` are per-thread push/pop state | a suspended task may resume on another worker, or another task may run while its arena is open | first, an `await` inside a `region` is a compile error and arenas the compiler inserts itself must not span one; the target is arena state owned by the task. `scope { }` also lowers to `REGION_STATEMENT` (`i3 = 1`) and is exempt |
| Stack-placed values (T0) live across a suspension | the stack frame is gone | LLVM moves them into the coroutine frame; needs a test, not an assumption |
| Thread-local addresses cached across a suspension | a known coroutine hazard once runtime code is inlined into the program | test with `PRISMIO_INLINE_RUNTIME` on and off, under work stealing |
| Allocator caches are per thread | workers live long | a worker enters once; cross-thread frees already migrate |
| Non-atomic counts | a task can migrate | sound only while one task owns the value and the queue hand-off synchronises; audit every place that says "one thread" |
| `prismio_task_release` does a plain `--t->refs` | with the header in the frame, a worker completing the task races the handle's drop | an atomic count, or a defined completion hand-off |
| A borrow held across a suspension | the owner may be another task | `scope` already bounds lifetimes; a `spawn { }` still takes rather than borrows |
| Destroying a suspended task | cancellation | the destroy edge must run the same drops and scope ends as a return |
| PIR interpreter, `--verify` | both assume a wait never suspends | a deterministic single-worker scheduler keeps them comparable |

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
| 0 (done) | A spike: one `async fn` emitted as a coroutine through `llvm-api-backend.c`, resumed by hand | frame size and resume cost in Prismio are measured; a T0 value and a `Vec` survive an `await`; a deep chain at `-O0` does not overflow the stack; `--verify` is clean |
| 1 | Coroutine lowering, a single-threaded `Runtime`, `sleep` | 100,000 sleeping tasks; a program with no `async` emits byte-identical IR |
| 2 | The arena rule, the blocking refusal, drops on every edge | the negative tests; `prismio verify` |
| 3 | Async channels | a pipeline of tasks on one thread completes |
| 4 | Several threads per `Runtime` with stealing, the blocking pool | ThreadSanitizer stress; throughput against Tokio and Go |
| 5 | Cancellation and timeouts | a cancelled task releases everything it holds |
| 6 | I/O driver (kqueue, epoll, then IOCP), then `std.net` | an echo server with 10,000 connections, memory and p99 measured |

`src/` must not use any of this before a seed understands it (CLAUDE.md).

## 7 · Decisions for the user

1. **Putting a task on a runtime: decided 2026-12-23, `scope(runtime) { spawn f(x) }`.**
   Tasks finish before the block ends; there is no form that lets one outlive it.
   The runtime is an ordinary value: `let runtime = Runtime(threads = 8)` is all it takes,
   with no separate start call, and `Runtime()` means one thread (decided 2026-12-23). An `async fn` that opens a task scope takes it as a parameter.
   There is no `Runtime.current` and no built-in name for it, and since it is a value a program
   may create more than one.
2. **Cancellation:** `await` answers an error (proposed, since it is visible), or the task is
   destroyed where it waits.
3. **Sending blocking work to the pool:** spelling open.
4. **Declaring a function blocking:** spelling open.

## 8 · Stage 0 results (2026-12-23)

A throwaway pass in a scratch copy of `llvm-api-backend.c`, gated by an environment variable,
turned the emitted IR of every `co_*` function returning `I64` into an LLVM switched-resume
coroutine. No syntax, sema, scheduler or I/O. macOS arm64 only.

**Passed:**

- A stack-placed struct and a `Vec` survive suspensions, including `push` after a resume (`-O0`, default, `-O3`).
- A chain of 5,000,000 awaits runs on a 512 KiB stack (`-O0` and default), by symmetric
  transfer.
- Two coroutines interleaved on one thread answer correctly (`-O0`, default, `-O3`).
- `--verify` reports 0 leaked, 0 violations (the deep and `Vec` program at the default level,
  the interleaved ones also at `-O0` and `-O3`). Skipping the frame release makes it report the
  leaked frames, so the check is live.

**Cost**, per operation, with another test run loading the machine (load about 13), so rough:

| | default | `-O0` |
|---|---|---|
| Frame of a small function | 64–72 bytes | 72 bytes |
| Create, suspended at entry | 4–12 ns | 12–22 ns |
| First resume, to a suspension | 2 ns | 7–14 ns |
| Finish, read, destroy | 4–7 ns | 22–36 ns |
| Await a child (allocate, transfer, return, destroy) | 12–13 ns, one round 23 | 24–44 ns |

The `-O0` await figure comes from a chain ten deep, like the default one, on its second run.
A handler holding buffers across an `await` pays for them on top of the frame.

**What stage 1 has to handle:**

- **The compiler puts arenas across an await.** It inserts them itself, with no `region` in
  the source. When an awaited child allocates and looks like an ordinary function, the caller
  gets `arena_push`, the suspension, then `arena_pop`. Arenas are a per-thread stack, so two
  interleaved tasks would pop each other's. No corruption was reproduced (one coroutine ran at
  a time, `--verify` clean), but arena placement must stop at an await. Refusing `await` in
  `region` is not enough.
- **`--verify` uses its own allocator** (`aif_verify_alloc`/`aif_verify_release`); the frame
  has to follow it.
- **Attributes** computed for the plain function (`range`, `memory`, `willreturn`) must not
  stay on the coroutine ramp.

**Not tested:** destroying a suspended task (stage 2), results other than `I64`, several
threads, the split and partitioned pipeline that large programs take, `run --jit`,
WebAssembly, Linux and Windows.

## 9 · Stage 1 so far (2026-12-23, in the tree, uncommitted)

**Works:** `std.task.runtime` (`Runtime()`, `pause(milliseconds)`), `scope(runtime) { spawn f(x) }`,
`await` of an `async fn` that pauses (nested, with `String` results), `join` of one from plain
code, and an early `return` out of the scope. One worker thread, so tasks run while `main` is
still inside the scope body.

**How:** `src/` marks each `async fn` and each spawn; `coro_lower` in
`runtime/llvm-api-backend.c` gives the ones that reach `pause` (and the spawned ones) a second,
coroutine body and leaves the rest of the module alone. The scheduler is in
`runtime/program_support.c`.

**Refused for now:** `spawn` in `scope(runtime)` takes an `async fn` of numbers and `Bool`s that
returns nothing and gives no handle; no blocks or futures there; no `scope(runtime)` inside an
`async fn`; more than one thread; Windows.

**One worker for every `Runtime()`.** Creating a second one does not give it a thread of its
own, `slot` is not read, and dropping a `Runtime` stops nothing. Section 1's isolation between
runtimes and shutdown on drop are not built.

**Also refused:** opening a `scope(runtime)` from anything a task calls (a runtime error), and
an `await` with an arena open (a compile error naming the function).

**Not yet refused, and should be (stage 2):** `join`, a plain `scope` or a blocking call inside a
task blocks the worker; awaiting a future held in a variable runs it on the worker.
`dyn` and precompiled-package `async fn`s do not pause.

**Fixed on the way:** `join f(x)` of an `async fn` with a number parameter did not link, in the
current release too.

**The name `pause` is provisional** and the user's to choose.

**Checked:** `prismio suite full`, with `tests/test_610_runtime_tasks.psm`,
`neg_611_runtime_scope_refusals`, the `await_in_region_refused` harness test and `test_613_own_pause` new.
`run --jit`, `-g`, the split pipeline and four codegen partitions were run by hand on 610. 100,000 tasks sleeping 1 s finished in 1.36 s
with 12 MB peak. All 475 programs of `tests/` and the hosted benchmarks that build outside the
checkout emit the same IR as before (two that need a `build.ums` did not build for either).
**Not checked:** `prismio gate`, Linux, WebAssembly, the LSP with `scope(runtime)`.

**Owned arguments: tried 2026-12-23, not in the tree.** Allowing a `sink` parameter in the sema
check is enough to run such tasks, with no crash or violation in the ledger, but the argument is
never freed (see KNOWN_ISSUES). **A shape that releases it, found 2026-12-23:** send the value on a channel of one at the spawn
site, receive it in a generated wrapper through a named optional, and `await` the call there. 25
of 25 blocks released over strings, a `Vec`, structs, two owned arguments, `drop` and an early
return, with no change to the analysis. Built that way in `sema/task_args.psm`, with `handOff` in `std.task.runtime`, after fixing the
use-after-free it was blocked on (a callee that sends its `sink` parameter). A million tasks each
given a string take about 0.5 s with memory flat.

**The `Runtime` thread must register with the allocator** (`prismio_memory_threads_enable` before
it starts, `prismio_memory_thread_enter` on it). The first commit of stage 1 did neither, so the
two threads shared one unlocked free list and a program that allocated in both could crash.
