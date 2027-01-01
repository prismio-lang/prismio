# Task and socket costs

What starting, switching and keeping a task costs on a `Runtime`, and what a TCP
echo server costs, against C++20 coroutines, Go and Tokio. HTTP comes later
(docs/ASYNC_SUSPEND_PLAN.md).

```bash
python3 benchmarks/net/run.py
```

`--compiler` names the Prismio to measure, `--runs` the runs per row (7). An arm
whose toolchain is missing is reported as skipped. Tokio is built with
`cargo --offline`, so fetch it once first (`cargo fetch` in `rust/`). Results go
to `results.json` here, and appear in the Tasks tab of `benchmarks/results/report.html`.

## Workloads

| Row | One operation | What differs between the arms |
| --- | --- | --- |
| spawn | start a task that does nothing, and finish it | tasks start on a second thread in Prismio, C++ and Tokio (one worker); Go runs with `GOMAXPROCS=1` unless set |
| switch | a task gives the thread away and gets it back | Prismio's `pause(0)`, Go's `Gosched` and Tokio's `yield_now` are yields; the C++ arm sleeps zero, through the clock, the timer heap and a lock |
| await a child | call an `async fn` that could pause and does not; nothing suspends | Go has no such call: the arm is a plain function call |
| bytes/task | the slope of peak memory over 100k, 200k and 400k sleeping tasks, all asleep equally long | includes the scheduler's queue and timer storage |

The C++ arm is a hand-written scheduler of the plain shape (one
worker, a mutex and condition variable, a timer min-heap), so it shows what the
coroutine lowering costs rather than what a C++ library does.

Times are measured inside the program. CPU is the whole process divided by the
operations, so on the short rows it is mostly process start.

## Measured

Apple M5, 10 processors, load average 1.5, 7 runs, median ns per operation
(2026-12-24). Go 1.27.5, Tokio 1.53.1.

| Workload | Prismio | C++ | Go | Tokio |
| --- | --- | --- | --- | --- |
| spawn 100,000 | 9.7 | 60.7 | 432 | 281 |
| spawn 1,000,000 | 8.7 | 60.2 | 298 | 275 |
| switch, 1 task | 2.6 | 39.4 | 30.4 | 133 |
| switch, 100 tasks | 2.5 | 38.9 | 29.4 | 16.3 |
| switch, 10,000 tasks | 2.5 | 39.6 | 46.8 | 24.9 |
| await a child | 0.5 | 15.9 | 1.0 | 1.6 |
| bytes per sleeping task | 58 | 72 | 2720 | 321 |

Read them with the differences above in mind:

- Tokio's spawn goes through a `JoinSet`, which keeps a handle per task and does
  work a Prismio scope does not.
- The C++ arm is not tuned: it takes a lock to switch and allocates a frame per
  awaited child, as Prismio's runtime once did.
- Go's awaited child is a plain, non-inlined call, and Tokio's future is part of
  its caller's. Prismio's ready child runs on its caller's stack; one that does
  suspend costs about 3.6 ns (measured apart, one `pause(0)` in the child).
- Equal sleeps are the best case for Prismio's memory: they queue in order. With
  1,000 different lengths a task takes about 65 bytes.
- `spawn 10,000` varies too much between runs to compare.

## Uneven load on several threads

```bash
python3 benchmarks/net/balance.py
```

`burst` starts 10,000 tasks of which every 100th does 1,000 times the work. `skewed` starts 64
tasks that each work and yield 200 times, every 8th 100 times heavier: a task that has started
cannot be moved in Prismio, so this is its bad case. Each runs on 1 and 8 threads against Go and
Tokio. Results are in docs/ASYNC_SUSPEND_PLAN.md section 15.

## TCP echo

```bash
python3 benchmarks/net/echo.py
```

Each server does its echoing on one thread (Prismio's `main` accepts on a second) and echoes 64-byte messages from one shared load
generator (`go/load`), over loopback. In Prismio and C++ a buffer is 1 KiB a
connection, as in the others. The C++ server is written for this benchmark:
coroutines straight over kqueue, so it is macOS only, and it has no timeouts,
errors or fairness.

Apple M5, 5 runs of 3 s, medians, load average 3.3 (2026-12-24). CPU is the server's per
request.

| Connections | Measure | Prismio | C++ | Go | Tokio |
| --- | --- | --- | --- | --- | --- |
| 1 | requests/s | 66,575 | 67,315 | 68,417 | 64,490 |
| 1 | CPU us | 4.01 | 4.21 | 5.31 | 4.29 |
| 100 | requests/s | 204,014 | 190,252 | 188,710 | 197,922 |
| 100 | CPU us | 4.57 | 4.91 | 4.93 | 4.65 |
| 10,000 | requests/s | 149,000 | 156,491 | 139,765 | 144,167 |
| 10,000 | CPU us | 5.35 | 5.22 | 6.13 | 5.34 |
| 10,000 | p99 ms | 443 | 322 | 451 | 473 |
| 10,000 | resident MB | 17.3 | 12.4 | 51.8 | 18.1 |

At 10,000 connections throughput moves by 15% between sessions; compare arms within one
run only.

Resident memory is read once, under load. At 100 connections each server is about
93% of a core, so requests per second is close to the server's own limit; at 1 and
10,000 it is about 30% and 78%, and the load generator or the wire sets the pace.
Compare CPU per request there.
