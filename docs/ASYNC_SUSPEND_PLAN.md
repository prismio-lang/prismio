# Explicit async, one networking API

**Status: 2027-01-01. Stages 0 to 3, several threads, cancellation and TCP are in the tree (sections 8 to 11 and 13 to 15); the blocking pool is not.** Spellings are sketches and are the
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
2. **Cancellation: decided 2026-12-23, `await` answers an error.** It is visible, and drops run
   on the ordinary return paths, so no destroy edge is needed for a suspended task.
3. **Sending blocking work to the pool:** spelling open.
4. **Declaring a function blocking:** spelling open, decided later. Until then a fixed list
   stands in and foreign functions are not judged.
5. **Order: decided 2026-12-23, sockets on one thread (stage 6) may come before stage 4.**
6. **The name `pause` stays** (2026-12-23).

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

## 9 · Stage 1 so far (2026-12-23)

**Works:** `std.task.runtime` (`Runtime()`, `pause(milliseconds)`), `scope(runtime) { spawn f(x) }`,
`await` of an `async fn` that pauses (nested, with `String` results), `join` of one from plain
code, and an early `return` out of the scope. One worker thread, so tasks run while `main` is
still inside the scope body.

**How:** `src/` marks each `async fn` and each spawn; `coro_lower` in
`runtime/llvm-api-backend.c` gives the ones that reach `pause` (and the spawned ones) a second,
coroutine body and leaves the rest of the module alone. The scheduler is in
`runtime/program_support.c`.

**Refused for now:** `spawn` in `scope(runtime)` takes an `async fn` that returns nothing and gives
no handle, with at most three arguments: numbers, `Bool`s, scalar optionals, and owned values
through `sink` parameters (a `String`, `Vec`, struct or enum with a payload). Not yet other
optionals, arrays, function values, `Channel`s, methods, or generic or overloaded functions. No
blocks or futures there; no `scope(runtime)` inside an `async fn`; more than one thread; Windows.

**One worker for every `Runtime()`.** Creating a second one does not give it a thread of its
own, `slot` is not read, and dropping a `Runtime` stops nothing. Section 1's isolation between
runtimes and shutdown on drop are not built.

**Also refused:** opening a `scope(runtime)` from anything a task calls (a runtime error), and
an `await` with an arena open (a compile error naming the function).

`dyn` and precompiled-package `async fn`s do not pause.

**Fixed on the way:** `join f(x)` of an `async fn` with a number parameter did not link, in the
current release too.

**Checked:** `prismio suite full`, with `tests/test_610_runtime_tasks.psm`,
`neg_611_runtime_scope_refusals`, the `await_in_region_refused` harness test and `test_613_own_pause` new.
`run --jit`, `-g`, the split pipeline and four codegen partitions were run by hand on 610. 100,000 tasks sleeping 1 s finished in 1.36 s
with 12 MB peak. All 475 programs of `tests/` and the hosted benchmarks that build outside the
checkout emit the same IR as before (two that need a `build.ums` did not build for either).
**Not checked:** `prismio gate`, Linux, Windows, `scope(runtime)` on WebAssembly (where a task word
can be wider than a pointer), the LSP with `scope(runtime)`.

**Owned arguments** (`sema/task_args.psm`): the value is sent on a channel of one at the spawn site
(`prismio_task_hand_off` in `std.task.runtime`), a generated wrapper receives it through a named
optional and `await`s the call. A million tasks each given a string take about 0.5 s with memory
flat.

**The `Runtime` thread must register with the allocator** (`prismio_memory_threads_enable` before
it starts, `prismio_memory_thread_enter` on it). The first commit of stage 1 did neither, so the
two threads shared one unlocked free list and a program that allocated in both could crash.

## 10 · Stage 2 (2026-12-23)

**Blocking is refused in what a task can reach** (`sema/task_blocking.psm`): `join`, `await` of a
held future, a plain `scope`, `Channel` `send` and `receive`, `std.time.sleep`, `std.io.input`,
`waitReadable`, and `wait`, `run`, `readAll` and `readSome` of `std.process`. The checker follows
direct calls, generic ones included, from every `spawn` in a `scope(runtime)`. An `async fn` that
no task reaches may block as before, so this narrows rule 4 of section 2: thread-based `async`
code still compiles.

**Not judged:** foreign functions, calls through a function value or `dyn`, file reads and writes,
and output.

**Drops** across an `await` (early `return`, `break`, `continue`, a moved value) are clean under
`--verify` (`test_626_task_drops`). **Arenas:** an arena open across an `await` is a compile error,
as in stage 1.

**WebAssembly:** `scope(runtime)` runs under wasmtime (`wasm32-wasip3`), checked by hand on
test_610, 613, 614 and 616.

**Task costs** are in `benchmarks/net`. What made them:

- The ready queue and timers are the worker's alone, so a switch takes no lock; `pause(0)` puts
  the frame at the back of the queue without reading the clock. Spawns and the clock are looked
  at every 61 resumes and whenever the queue is empty (`test_628_task_fairness`).
- Each scope has its own list of 4 KB blocks of spawns, written by the thread that opened it and
  read by the worker. A spawn locks only to wake a sleeping worker (`test_630_task_scopes`).
- The ready queue is recycled blocks. Timers of one length share one of 16 FIFO lanes; other
  lengths go to the heap.
- An awaited child's frame is part of its caller's (`llvm.coro.alloc` and `coro_elide_safe`),
  except where the two can recurse into each other. Where nothing it can await is on a cycle, it
  also runs on the caller's stack until it first suspends (`test_629_task_recursion`).
- A frame's promise is one tagged word and the result. A spawned or awaited frame hands back
  through its own slot, so the target takes no place of its own in the frame.
- On WebAssembly the coroutine functions are built with `+tail-call`, or deep recursive awaits
  overflow.

Tried and dropped: `coro_only_destroy_when_complete` (no change in time or size) and waking
timers in batches (no change in memory).

**Open for stage 4** (harmless with one worker): a frame is published to the ready queue or a
timer before its suspend index is stored, and an awaited child's parent link is stored after the
child has started. With several workers, either could be resumed too early.

## 11 · `std.net`, TCP on one thread (2026-12-24)

**Surface** (names decided 2026-12-24): `TcpListener.bind/port/accept/close`,
`TcpStream.connect/read/writeAll/clone/close`, `NetError`. Closing is explicit. `accept`,
`connect`, `read` and `writeAll` take `timeout: Duration?`, which covers the whole operation.
Numeric addresses only.

**Seam.** A second suspension point beside `pause`: `prismio_aio_readiness(descriptor, writing,
milliseconds)` of `std.task.runtime`. `std.net` tries the operation, waits, and tries again, so
the runtime only reports readiness (kqueue, epoll). Section 5 asked for an operation-shaped
driver; IOCP will need that or zero-byte reads.

**The poller, after mio and Tokio.** A descriptor is registered once a direction and is
edge-triggered; what arrives with nobody waiting is remembered, so
`prismio_aio_readiness` is for after an operation that said it would block. A short read
waits at once, without the `recv` that would say the same (Tokio does this), except once the
peer has closed. Sockets are made non-blocking in one call where the system can
(`SOCK_NONBLOCK`, `accept4`). A task takes 128 operations that did not wait before it gives
the thread away, which is Tokio's budget.

Against the one-shot registration it replaced, interleaved on one machine: 6 to 7% less
server CPU per request at 1 and 100 connections. **At 10,000 it is a regression**: the new
runtime was slower in all six comparisons, by 2 to 16% (typically about 10%), with a worse
p99 (254 to 440 ms before, 460 to 560 ms after in five of them), at about the same server CPU.
It makes half the `recv` calls and blocks in the poller about twice as often; the load
generator spends about 4% more CPU a request. The cause is not established. Without the
short-read skip about half of the throughput came back in the one run that tried it; budget
32 and 1,024 events a poll did not help. The replaced runtime was never committed; a copy is
in `~/.cache/prismio/notes/program_support.oneshot-2026-12-24.c`.

**Closing under a waiter.** A socket closed through a second handle (`clone()`), from the
plain thread or a task, wakes what waits on it. Each number has a close count; the woken
operation, if it was suspended, sees it moved and fails with `NetError.Other(9)` without
touching the number.

**What it needed from the compiler:**

- `join f(x)` of an `async fn` is now that call, as `await f(x)` is. It used to move the
  arguments (`join server.accept()` took `server`) and leak the result.
- An `async fn` of `std` is emitted by each program from the library's interface, as a generic
  is. Precompiled ones could not suspend.

**Open:**

- A value bound by `if let`, `while let` or `match` cannot be given to a task, so the server
  loop wrote `spawn echo(conn.clone())` until binders of temporaries could go (2026-12-31).
- No DNS, UDP, `limit` on a scope, Windows or WebAssembly sockets.
- A close from the plain thread that lands just before a task's wait, or between its check
  and its retry, can still leave the task using a reused number. It goes with the `clone()`
  question: one owner for a socket would remove both.
- An accept loop in a task cannot be ended from outside: no `clone()` on a listener, no
  cancellation.
- Linux (arm64, glibc 2.43) builds and passes tests 610 and 626 to 636.
- 10,000 connections take about 1.5 KB each against the C++ server's 1.1 KB.

## 12 · Left to build (2026-12-24)

Decided 2026-12-24: finish networking before performance work. Names and syntax that are new
go to the user first.

**Sockets and `std.net`**

- Ownership: a value bound from a temporary (`if let Result.Ok(conn) = join server.accept()`) goes
  to a task as it is (2026-12-31). A binder of a local, a field or an element still views it.
  Whether `TcpStream.clone()` should go, which would close the reused-number case in section 11,
  is open.
- DNS (numeric addresses only today), UDP, Unix sockets.
- Half-close, `TCP_NODELAY` and other options, a stream's local and peer address.
- TLS and HTTP, with their benchmarks in `benchmarks/net`.
- Windows (IOCP, which needs the operation-shaped seam of section 5 or zero-byte reads) and
  WebAssembly sockets. Both answer `Unsupported`.

**Tasks**

- A task returns nothing, takes at most three arguments, and cannot yet own an optional, an
  array or a function.
- A `limit` on how many tasks a scope runs at once. Cancellation is built (section 14).
- A `for` over a `Channel` in a task needs a spelling.
- A pool for blocking work, and how a function says it blocks (spelling open).
- `scope(runtime)` on Windows.

**Docs.** No website page explains `Runtime()`, `scope(runtime)` or task `async fn`;
`language/async-await.md` describes the thread-based form only.

**Deferred: performance.** 10,000 connections are about 10% slower with a worse p99 than
with the replaced poller (section 11), and take more memory than the C++ server.

## 13 · Async channels (2026-12-31)

**Surface** (decided 2026-12-31): `await c.send(x)` and `await c.receive()` in an `async fn`,
`join` in plain code; a bare call is an error. `receive` answers `Result<T, ChannelError>`
(`Closed`, `Cancelled`; nothing raises `Cancelled` yet) and `send` answers `Bool`. `for m in c`
is unchanged in plain code and refused in a task. A task takes a `Channel` through a `sink`
parameter.

**Runtime.** A task that would block parks a two-word record, kept in its frame, on the
channel; a publish, a take or a close queues it again. A waker on another thread leaves it on
a list the worker reads. Only functions a task reaches suspend; elsewhere the operations are
the blocking calls, and a program with no tasks is emitted as before.

**Cost.** `join c.receive()` builds a `Result`, which a `--verify` build counts as one allocation
a plain-data message. Optimised, 50M messages between two threads took 0.179 s against 0.174 s
for `for m in c` (7 runs, medians, loaded machine, 2026-12-31).

**Compiler gap, not from channels:** a plain-data message bound and then wrapped in a `Result` by
a generic function leaks its box, also in 0.4.0. The waits avoid it by receiving into the frame.
A `sink` optional parameter given `c.receive()` as written leaks the same way.

**Open:** `send` and `receive` on several threads per `Runtime` (stage 4); a `receive` answered
`Cancelled`; messages left in a channel at `free` are not released, as before.

## 14 · Cancellation (2026-12-31)

**Surface** (decided 2026-12-31): a named scope and a task's handle, with a time limit on a scope.

```
scope(runtime, timeout = Duration.fromSeconds(5)) as tasks {   // either part alone, too
    let accepting = spawn acceptLoop(server)                   // a `Task`
    spawn watch(tasks.share())                                 // a `TaskScope`
    accepting.cancel()
    tasks.cancel()
}
```

Cancelling is cooperative and stays: the task's wait, and every later one, answers it (`false`
from `pause` and `send`, `ChannelError.Cancelled`, `NetError.Cancelled`). A waiting task is woken.
A task that has not reached a wait runs until it does. The scope's body in plain code is never
cancelled, and neither are threads of a plain `scope`. Only `let t = spawn f(x)` gives a handle;
a `spawn` anywhere else does not.

**How.** A record exists only for a task that has a handle and for a named or limited scope and
its tasks. A wait holds that record, tagged in bit 0, where it would hold the frame, so the
worker knows which task it resumes. A handle is an index and a generation, so it owns nothing
and one that outlives its task names nobody. The parser writes `as`, `timeout` and the handle's
`let` as calls of `std.task.runtime`; the one backend change is the value `pause` answers.

**Cost** (`benchmarks/net`, one machine, 7 runs): a million spawns 9.9 ns each against 8.4
recorded before, a switch 2.7 to 3.0 ns against 2.4 to 2.6, 58 bytes a task as before.
100,000 sleeping tasks of one scope are cancelled in about 20 ms.

**Open.** A timer that was cancelled stays until it is due, and holds its record that long, so
many short-lived scopes with long limits keep a record each. Cancelling walks every record, so
thousands of separate cancels from plain code cost their product. Windows has no tasks, and
`scope(runtime)` with cancellation is not checked on Linux or WebAssembly.

## 15 · Several threads (2027-01-01)

**Decided 2027-01-01: a task that has started stays on its thread; only a spawn that has not
started can be taken by another.** Amended the same day: a channel wake may move a task (the end
of this section). Full stealing, as in Tokio and Go, was the alternative. It
needs a poller and timers that threads share, atomics on the switch, and the publication order
of section 10, which pinning makes moot. It can be added later.

**How.** Each worker is the one-thread scheduler of section 9 with its own queue, timers, poller
and descriptor table. A `Runtime` is a thread count; it is given a group of workers while it has
a scope open, and an idle group goes to the next Runtime of that size, so threads are made once
and never stopped. A scope's spawns are claimed under `aio_lock`: one worker takes them straight
to its queue, several take a share into a list an idle peer can take from. A descriptor notes
which workers registered it, so a close tells only those.

**Cost** (`benchmarks/net`, Apple M5, 10 processors). A switch among 100 tasks on one thread is
1.75 ns, 7.7 cycles and 62 instructions; before threads it was 2.66 ns, 11.7 and 79, and the
first threaded scheduler took 3.0 to 3.3 ns. Spawn is as before: about 10 ns on one thread and
30 to 60 on several, where a frame is made on one core and freed on another. TCP echo at 100
and 10,000 connections was the same as the old scheduler in an interleaved run.

What made the switch:

- A task that yields remembers its worker (`prismio_aio_here`, asked again wherever it may
  have moved), and `pause(0)` is `prismio_aio_yield`, inlined into the task. `going_on` is inlined too. The
  runtime functions that read a thread-local are `noinline`, so neither reads one.
- The worker resumes a run of ready tasks in one loop and looks around after 61.
- The queue block's `begin` and `end` are not adjacent. Side by side one 16-byte load read both,
  just after separate stores wrote them, and the store forwarding failure made a switch 19
  cycles.

Tried for spawn on several threads and dropped, none faster than the simple claim: a searching
worker that stays awake, a spinlock for claims, claiming a full list, stealing half, and
telling a scope of finished tasks in batches (slower on two threads).

**Passing messages between threads** (2027-01-01). Tasks that hand messages over a small channel
from different threads paid for the scheduler, not the transfer. What changed, with no task
moving between workers:

- A worker watches for a wake for 20 µs before it sleeps (`aio_linger`). Without it an
  8-thread pipeline takes 2.5 s where it takes 0.25 s.
- A wake from another thread pushes the parked task's own node onto the owner's `woken` stack.
  It takes `aio_lock` only when the owner is asleep; before, both sides took it for every wake.
- A worker looks for spawns, under the lock, only after one has set the group's `spawns` flag.
- A channel's mutex, held for a few instructions, is tried 200 times before sleeping on it.

Medians of 40 interleaved runs, 8 threads, before and after the last three: the channel test
0.23 s to 0.10 s (one thread 0.11 s to 0.06 s), a fan-out to eight busy consumers unchanged
within its noise. A three-task pipeline is 0.03 to 0.25 s with eight threads and 0.02 s with
one, by which threads its tasks start on: a hand-off between cores costs a few hundred
nanoseconds against about 30 on one. Closing that means moving a started task to the thread
that wakes it, which the next part does.

Tried and dropped: watching for spawns while waiting, which made spawn and the pipeline worse.

Uneven load, wall time in ms, median of 15 (`balance.py`, 2027-01-01, load average 4.7, before
the switch work):

| Workload | Threads | Prismio | Go | Tokio |
| --- | --- | --- | --- | --- |
| 10,000 tasks, every 100th 1,000 times heavier | 8 | 53 | 52 | 55 |
| 64 yielding tasks, every 8th 100 times heavier | 8 | 88 | 81 | 84 |

The second is the case pinning loses, by 4 to 9% here.

**A woken task may move** (2027-01-01). A task parked on a channel can go on with the thread
that woke it. Nothing else moves a started task, so a switch between ready tasks still takes no
lock.

- *The rule.* A thread holds one woken task to run when its own suspends. The compiler marks each
  channel operation that has a loop before the task's next wait (`coro_work_follows`). A woken
  task with such work is handed to a free thread; one without it, woken by a task with work,
  stays where it was; with work on neither side it is held. An idle thread takes a held task if
  the holder stays on one task for 3 µs.
- *Who watches.* One idle thread at a time, napping 30 µs between looks. Signalling a sleeper at
  each hand-off instead took the light pipeline from 0.025 s to 0.04 s and ten times the CPU.
- *What stays put.* A task with a handle, or in a scope that can be cancelled: cancellation is
  sent to its thread. Every task on WebAssembly. Arenas cannot be open across an `await`, and
  socket registrations and timers are made where the wait is, so neither ties a task down.
- *Safety.* A waker can see a task before its thread has returned from suspending it, so the
  parked node says so and another thread waits before resuming. LLVM already re-reads
  thread-local addresses after a suspension, which the inlined allocator relies on.

| 8 threads, median of 20 | Pinned | Moving |
| --- | --- | --- |
| Three-task pipeline | 0.026 to 0.20 s | 0.029 to 0.067 s |
| The same with work in each stage | 0.41 to 1.06 s | 0.22 to 0.44 s |
| Fan-out to eight busy consumers | 0.48 to 1.36 s | 0.22 to 0.57 s |

On one thread the pipeline is 0.025 to 0.059 s. The ranges are rounds on one machine, the slower end
under a load average above 18. Switch, await, spawn and the uneven-load runs are unchanged. Left: the hint
sees only loops, in the task or what it calls three deep, before the next wait; a loop it does
not see costs the 3 µs grace, and a trivial loop costs a hand-off between cores.

**Checked:** the task, channel, socket and cancellation fixtures at 2, 4 and 8 threads with
`--verify`, `tests/test_875_runtime_threads`, ThreadSanitizer over the runtime (compiled task
bodies are not instrumented), and WebAssembly under wasmtime. Not Linux or Windows.

**Open.** A cancel wakes every worker, and each reads every record. A worker's spare queue
blocks and timer storage are kept while its group is idle.
