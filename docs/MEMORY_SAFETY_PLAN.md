# Memory: safety, and what comes after

Safety (§1-§5): started 2026-10-16. Decisions are the user's, made after measuring what the compiler did; each
section says what was measured, what was decided and where it lands. The `Ptr<T>` design is PTR_PLAN (removed;
in git history). The rule is **no known way to corrupt memory in a program that compiles**: a documented leak is
acceptable, a violation is not. It is not met today; the open cases are in
[KNOWN_ISSUES.md](KNOWN_ISSUES.md#memory-safety). §6 is the memory work beyond safety.

**Scope of "safe".** Code that has not written `import std.raw`, `@unchecked` or `unsafe { }` cannot corrupt memory
(`@unchecked` above a function or in front of a loop, and `unsafe { }`, leave the bounds check off an array or `[T]` index
inside; 2026-12-09): what it
does is accepted and correct, refused at compile time, or stopped at run time with a message.
`std.raw` is the one door to promises the compiler cannot check (`cast`, `atUnchecked`,
pointer stepping), and a foreign function's pointer is its author's promise.

## 1 · Writes through a pointer

| Rule | Measured 2026-10-16 | Decision |
|---|---|---|
| A compatible value may be written | `p.store(v)`, `p.field = v`; a literal takes the pointee's width and is range-checked | Holds |
| A convertible value needs an explicit conversion | `U8`→`Int`, `Int`→`U8`, `Float`→`Int`, `Bool`→`Int` all refused without `as` | Holds. Dropping `mut` from a pointer (`Ptr<mut S>` into a `Ptr<S>?` field) stays implicit: the value is the same, only the rights shrink |
| A larger type through an incompatible pointer is invalid unless every requirement holds | `Ptr<mut U64>.cast(bytePtr)` accepted unchecked; `p.byteOffset(1)` made a misaligned `Ptr<mut Int>` without `std.raw` | `cast` refuses a stricter-aligned target (names `castAligned` and the new `castUnchecked`); `offset`, `byteOffset`, `wrappingOffset` need `import std.raw`; `advance(n, limit)` stays safe |
| Assignment never changes an allocation's size | `Array<T, 3> = [4 elements]` and `= [2 elements]` refused; a `String` is a handle, so `s = "longer"` replaces it and never writes into the old storage; `Ptr<String>` is refused; `Buffer` writes are bounds-checked | Holds. The C `strcpy(char[4], "longer")` has no spelling except an out-of-range index or pointer step (§2) |
| A larger region than the object is never touched | `Array<T, N>` / `[T]` indexing unchecked (writes the neighbouring stack, even `a[3]` on three elements); `Vec` out of range reads `0` and ignores a write; `Slice` and `Buffer` trap | §2 |

## 2 · Bounds

Decided: **a constant index out of range is a compile error; any other index is checked at run
time and stops the program with a bounds error, except where the range prover already proves it
in range.**

**Built** for `Vec` and `Array<T, N>` (runtime `list_index_fail` and `array_index_fail`, codegen's inline paths
`list_bounds_or_fail` and `bounds_or_fail`; a freestanding program reaches `prismio_panic_hook`), and since
2026-12-04 for `[T]`. The check is a compare and a cold branch; an unproven index in a hot loop is a
range-prover gap to close, not a reason to drop the check.

**A `[T]` with no stated length is a fat view, `{ pointer, length }`** (decided 2026-10-16, built 2026-12-04;
`src/ir/array_view.psm`, test_531, test_532, neg_533). Not only parameters: what is bound from one, a `-> [T]`
result, a captured array, and each row of an array of arrays (a row's length is in no parameter's type). One
compiled copy per function, and every index is checked against the real length; `xs.length`, `for x in xs` and the
array methods work on it. This replaces COLLECTIONS.md step 3's per-length instantiation. `extern fn` and
`export fn` refuse it (P4133). Arrays whose type states a length stay a bare address.

Not done: the range prover knows nothing of a view's length, so a view index is never proved away. std's
`(items: [T], count: Int)` functions are bounded by `count` and pay both; their signatures wait for a seed.

## 3 · Lifetimes

| Operation | Measured 2026-10-16 | Decision |
|---|---|---|
| Read a live pointer | allowed | allowed |
| Read or write after `free(p)` | compiles, no trap (read `0` from recycled memory) | rejected (§3.1), else trapped in a debug build (§3.2) |
| `free(p)` twice | compiles, silent; only `--verify` reports "release of a pointer that is not live" | rejected (§3.1), else trapped (§3.2) |
| A slice after its `Vec` is cleared | traps: "outside view [0..2] of collection length 0" | unchanged: `clear` keeps the storage, and the bound catches it |
| A slice after its `Vec` is reassigned | reads the freed header (`--verify` showed the poison length `-572662307`) | rejected (§3.3) |
| A slice of a local `Vec` returned from a function | compiles; the `Vec` was placed in the frame (0 heap allocations), so the slice points into a dead frame | rejected (§3.3) |

### 3.1 · An owning `Block<T>`

`allocOf<T>(count)` (and `allocZeroedOf`, `reallocOf`) answer a move-only `Block<T>` that owns
the memory. `free(block)` consumes it, so a second `free` or a use after it is *use of moved
value*; a block never freed is released at scope end like any owned value. Pointers into it
(`block.pointer`, `block.at(i)`) are views, and the ownership analysis (AIF) refuses one that is
used after the block it came from is freed, moved or out of scope, where it can see both.
`Ptr<T>` itself stays a copyable, non-owning word; a `Ptr<T>` from `std.raw` or a foreign
function is its author's promise.

**Built.** `Block<T>` is a struct over a `Vec<U8>` (`std/mem.psm`), so the ordinary release walk frees it.
`free(block)` is lowered to `drop(block)` at the call site (`@lang("block_free")`), because a `sink` parameter
is not by itself released by the callee. Pointers taken from a block are followed by `src/sema/slices.psm`
(neg_528, test_527). The memory starts zeroed.

### 3.2 · A debug-build trap

**Built for `--verify`**: released blocks are held back (64 MiB) and every load and store through a typed
pointer is checked against them; `free` and `realloc` of an address that is not live stop the program
(`run_mem_trap_test`).

What the analysis cannot see -- a raw pointer, a view that crossed functions -- a debug or
`--verify` build checks at run time: freed blocks are quarantined and poisoned, and every access
through a typed pointer and every release is checked against the live set, stopping the program
on a use after free or a double free. Release builds do not pay for it.

### 3.3 · A slice dies with what it views

Decided: once the `Array` or `Vec` a slice views is dropped -- reassigned, moved, or out of
scope -- any later use of the slice is a compile error, named at the use and pointing at the
drop. A slice of a local cannot be returned or stored past its owner's scope. Growing the `Vec`
(`push`) is not a drop: the slice finds the block again, as it does today. Zero run-time cost.

**Built** (`src/sema/slices.psm`, P4129 to P4131; neg_523, neg_524, test_522). It is checked in sema, one
function at a time:

- A slice is followed through bindings, slices of slices, field paths, struct and enum values that hold
  one, rows borrowed from a `Vec`, and calls: a result views at most what the arguments view or own.
- A drop on any branch counts. A drop inside a loop of what a slice declared outside it views is refused.
- A `Vec` passed `inout` is not itself dropped: the callee cannot rebind it, and the slice finds the
  block again. What is *inside* the `inout` argument is (a field, a row). A method that removes elements
  drops the slices of what the elements own.
- A global, a `Vec`, a channel and a trait object cannot hold a value that holds a slice.
- Not followed: a callee that reassigns a global, and a row borrowed from a `Vec` of `Vec`s read as a row
  rather than sliced (both in [KNOWN_ISSUES.md](KNOWN_ISSUES.md#memory-safety)).

## 4 · Two mutable pointers to one place

Measured: allowed. Since the soundness pass (PTR_PLAN) a pointer access carries no TBAA tag and no
`noalias`, so the optimiser assumes any two may overlap: always correct, sometimes slower (a
loop writing through one and reading through the other gets a run-time overlap check or no
vectorisation).

Decided: **may-overlap stays the default; `unique p: Ptr<mut T>` is the opt-in.** It gives LLVM
`noalias`. Sema refuses passing the same pointer to two `unique` parameters of one call (the rule
`unique` already has), and a debug build checks at entry that a `unique` pointer's pointee does
not overlap another pointer argument's.

## 5 · Order

| Step | State (2026-11-29) |
|---|---|
| §1's `std.raw` gate and `cast` rule | built |
| §2 bounds for `Vec` and `Array<T, N>` | built |
| §2 the `[T]` view `{ pointer, length }`, then `[T]` indexing checks, `xs.length`, `for x in xs` | built (2026-12-04) |
| §3.3 slice invalidation, the returned slice included | built (2026-12-03) |
| §4 `unique` on pointer parameters | partly: one name passed to two `unique` parameters is refused; the debug-build overlap check was not found |
| §3.1 `Block<T>` | built (2026-12-03) |
| §3.2 the debug-build trap | built for `--verify` builds (2026-12-03); a `-g` build without it is not checked |

Each step: the suite, `--verify` on the new fixtures, a two-generation IR fixpoint, the AIF differential, both
docs apps' example gates, and for §2 the benchmark matrix before and after.

## 6 · Memory work beyond safety

Carried from `MEMORY_PLAN.md` (in git history), whose statuses date from 2026-09-25. Only the rows marked
*checked* were looked at again on 2026-11-29. The allocator is [ALLOCATOR_PLAN.md](ALLOCATOR_PLAN.md);
performance levers are [PERFORMANCE_PLAN.md](PERFORMANCE_PLAN.md).

### 6.0 · `sink` transfers ownership

Today the caller keeps owning what it passes to a `sink` parameter, and releases it unless the analysis sees the
callee keep it (a `drop` in the callee counts, since 2026-12-03). Making the callee own it, releasing it at its own
scope end unless it moves it on, would remove the leaks that come from joining callees (a `drop` on only some paths,
one `dyn` implementation keeping what another does not) and probably the spawned-task ones. It changes every `sink`
call, so it is its own piece of work.

### 6.1 · Observability first

Every later item needs this to pick a target.

- **MEM-001, allocation telemetry: partial.** `--verify` prints a count ledger, peak live bytes, a size histogram
  and arena objects. Not done: allocation-site identity, and a report `benchmarks/run.py` can collect.
- **MEM-017, compiler phase time and memory: open.** Compile time is measured by timing a whole build.

### 6.2 · The runtime

- **MEM-015, cycle collector hardening: open** (*checked*). `cyc_mark_grey` and `cyc_collect_white` still recurse,
  so a deep cyclic structure can overflow the C stack. First slice: explicit worklists, with the same policy.

### 6.3 · Facts across calls

[PIR_PLAN.md](PIR_PLAN.md) is the middle IR these were waiting for (MEM-004), and its §24 says where each item
lands: effect signatures (MEM-005), destination passing and reuse (MEM-007), stack lifetime markers (MEM-008;
the backend emits none, *checked*), result slots for fresh struct returns (MEM-009), an explicit allocation
context (MEM-012), and arena capacity (MEM-013). Context-sensitive sites for library producers belong here too
(KNOWN_ISSUES, the entry on `concat`).

### 6.4 · Representation

- **MEM-026**, a payload enum is a tagged product, not a union; overlapping variants needs the size of the widest
  (`src/sema/enums.psm`'s header).
- **MEM-027**, every struct is passed by pointer; small value structs could use a register ABI.
- **MEM-018**, niches beyond the null-pointer one for boxed recursive binary enums.
- **MEM-010**, a borrowed `{ptr, len}` string view at `extern` boundaries.
- **MEM-016**, typed task frames: a task's arguments are limited ([CHANNELS_PLAN.md](CHANNELS_PLAN.md) §9).

### 6.5 · Only if telemetry asks

A per-thread slab for a dominant size class beyond the one built, an immutable shared buffer, 32-bit
arena-relative pointers and prefetching. Replacing the general allocator with mimalloc or rpmalloc was measured
and rejected (1.02x and 1.00x time, 1.24x and 1.63x memory).

### What still holds

- The dominant allocation cost was a representation decision, not `malloc`: price the container a layout ends up
  in, not the record alone.
- LLVM stays the optimiser. The job is to hand it facts: `noalias`, lifetimes, `dereferenceable`, contiguity.
