# PIR: Prismio's middle IR, a layered hybrid

**Status (2026-12-08):** 0.3 ships stages P0–P4, five slices of P5 (§20.3b), the counted-holder slices of P6
(§20.3c) and P6's signatures as a report; the rest of P6, P8 and the compile-cost cut are planned for 0.4 (§20.5).
P7, AIF reading PIR, is the default since 2026-12-22 (§20.5). PIR is a stage of the compiler: its plan runs on every build, `aif` and `dump-ast`. `--pir=off` and
the AST walk were removed on 2026-12-22; `--pir=off` in the records below was the comparison arm until then. It covers all 5,578 functions of the compiler's own build (2026-12-08), and its interpreter disagrees with
one program of `tests/` (`test_287`).
§2–§19 are the design; what is built is §14 ("As built") and §20.1–§20.3c. What 0.3 measured is §20.4, and
**what to do next is §20.5**. The design was revised
2026-11-27: the first version (2026-11-22) proposed a pure affine RVSDG. This revision keeps its
goals, its measured motivation and its migration discipline, and changes the structure: PIR is now
**several representations layered on one node set**, each taken from the IR family that is best at
one of Prismio's problems.

**PIR** (Prismio Intermediate Representation) sits between the checked AST and LLVM IR. It is
written in Prismio, in `src/pir/`, deterministic by construction, and it is the place where
ownership, storage, views, loop facts and layout stop being re-derived from the shape of the AST.

The name is reserved twice. [`aif/spec/PIR.md`](aif/spec/PIR.md) designs PIR as "the compiler's
own IR and package-distribution format". This plan builds the compiler-IR half and designs the
upper level (PIR-H, §12) so that it *is* the distribution format later (§20, P10).

---

## 0 · Decisions in one screen

1. **One middle layer:** AST → sema → **PIR-H** → **PIR-L** → LLVM IR. AIF, layout, drop
   elaboration and the loop-fact passes become passes over PIR. No MLIR.
2. **PIR is a hybrid, not one textbook form.** Each layer answers one question, and each is
   borrowed from the IR family that answers it best:

   | Layer | Question it answers | Borrowed from |
   |---|---|---|
   | **Skeleton** (§4) | where control goes | RVSDG's nested regions + join points with arguments (Lean 4, *Compiling without continuations*) |
   | **Spine** (§4.3) | in what order effects happen | an instruction list per region, as in SIL / MIR / Cranelift's side-effect skeleton |
   | **Pure graph** (§5) | which values are equal and what they compute | a sea of nodes, floating and hash-consed, as Cranelift's aegraph does for pure instructions |
   | **Places and state** (§6) | which memory a write can affect | RVSDG state edges, split per place as LLVM's MemorySSA partitions them |
   | **Ownership** (§7) | who releases what, where, and how a view stays valid | OSSA (Swift SIL), Rust MIR drop elaboration, Perceus, Hylo's value `inout` |
   | **Heap model** (§8) | which allocations can reach which, and their tier | AIF as it is, made flow-, field- and context-sensitive by the layers above |
   | **Facts** (§9) | what is known about every value | a sparse abstract interpreter (SCCP's shape), e-SSA refinements (ABCD), Polonius-style relations with provenance |
   | **Levels** (§12) | what the program means versus how it is laid out | progressive lowering (MLIR's idea), done as two levels of one node set |

3. **Ownership is read off the graph, and every decision is a node.** A move-only value has
   exactly one consumer. Drops, delayed drops, delegated drops, run-time-settled drops and
   **leaks** are all explicit nodes, so a leak is something the compiler wrote down and can
   report, not something it forgot (§7.7).
4. **Prismio never rejects a view; it repairs it.** Where Rust's borrow checker would refuse a
   program, PIR chooses the cheapest repair: delay a drop, park, materialise a copy, raise the
   base's storage, or settle at run time (§7.4). This is SPEC §8.4's stance made mechanical.
5. **Static first, run-time witness second.** When a fact can only be known at run time (which
   argument `pick` returned, whether a slot holds a literal, whether a binding holds a frame value
   or a heap one), PIR carries an ownership claim conditioned on a **witness** value, and lowering
   picks the cheapest witness: a tag bit, a pointer compare, a carried flag, or the slab's span
   class (§7.5).
6. **Values are handles; contents are places.** An aggregate has identity (a struct in two Vecs is
   one struct, `RESEARCH_ROUND4.md` §4), so a struct or Vec value is an affine *handle*, and its
   fields and elements are places with state. Fields become SSA only when a fact proves the object
   identity-free (§6.4).
7. **Effect signatures are the one summary.** Every lambda carries a signature: parameter modes,
   result provenance, place effects, allocation context, failure. It is MEM-005, computed once and
   read by every caller, AIF and codegen alike (§10).
8. **Two levels.** PIR-H is target-neutral and layout-neutral: abstract fields, handles and views.
   PIR-L has storage, layout and runtime calls chosen. PIR-H is what a `.plib` will ship (§12,
   P10).
9. **A PIR interpreter checks ownership semantically**, independent of the allocator: drop
   poisons, a use of a poisoned object is reported with its span, and live objects at exit are the
   leak list. It is the read-after-free detector the slab hid from ASan, and a differential oracle
   for every pass (§14).
10. **It migrates one function at a time**, first as a planning IR whose decisions the existing
    AST codegen reads (byte-identical where no fix applies), later as the emission IR (§20).

## 1 · What PIR has to solve

### 1.1 · Prismio's memory model is not Rust's, C++'s or Swift's

A middle IR for Rust checks borrows, and one for Swift balances retains. Prismio's problems are
different, and PIR's design starts from them:

| # | Property of Prismio | What it demands of the IR |
|---|---|---|
| R1 | **No lifetimes, no borrow annotations.** A view is inferred, never written. | View extents are computed, not checked against user intent; a conflict is repaired, never an error (§7.4). |
| R2 | **Tiers T0–T4 with monotone fallback.** Every tier is sufficient for every value. | Storage class is an attribute ordered by a lattice, separate from the affine discipline; raising it is always a legal transformation (§7.1). |
| R3 | **A leak is acceptable; a violation is not.** | Every transformation has a stated failure direction; the default for "unknown" is an explicit leak node (§7.7). |
| R4 | **The compiler owns layout; views are `(handle, offset, length)`.** | The upper level never sees an address or an offset (§12). |
| R5 | **Parameters are borrows** (`@guaranteed`); `sink` consumes; `inout` is a mutable borrow; `unique` is an optional assertion. | A callee never consumes an ordinary parameter, so the caller's drop placement is local (§7.3, A8). |
| R6 | **Aggregates have identity.** Storing an element read shares; storing a String view copies. | Handles and places (decision 6); clone is an explicit node (A9). |
| R7 | **Ambient, dynamically scoped arenas**, automatic placement, call-site bracketing. | The allocation context is a value that flows into calls (§10.3). |
| R8 | **Whole-program analysis, and separate compilation through `.plib`.** | Summaries are a cache over bodies; bodies ship at the upper level (§12.3). |
| R9 | **Self-hosted, seed-bootstrapped, two-generation fixpoint read in the IR.** | Deterministic ids, canonical dumps, no hash-order iteration, no new syntax (§16). |
| R10 | **Structured control flow only** (no `goto`), labelled `break` / `continue`, early `return`. | Keep the structure (regions), and make early exits cheap (join-point exits, §4.4). |
| R11 | **Tasks, scopes, typed channels; copyable task handles.** | Capture is a move; a scope's join is an exit action; a shared handle's result is holder-owned (§13). |
| R12 | **Performance decides; LLVM stays the optimiser.** | Lowering is where facts become LLVM attributes and metadata (§12.4); PIR does no scalar optimisation LLVM already does. |

### 1.2 · What the research measured

The recurring bug is **the analysis and codegen disagreeing about who owns a value**. Codegen
re-derives ownership from the shape of the AST: 30 distinct AIF queries at 69 call sites, at least
24 ownership-guard helpers in `src/ir`, 1,349 lines in `overwrites.psm` and `columns.psm`, 50 guard
references in `expr.psm`, and 67 commits to those files since 2026-09-01
(`aif/RESEARCH_ROUND3.md` §6). Beside it sit nine loop-fact passes (`ranges`, `relations`/`dbm`,
`nowrap`, `counters`, `contents`, `residues`, `strides`, `reductions`, `tiling`, together over
7,000 lines) that each re-discover induction variables, assignments and loop structure from the
AST with their own walk.

| Shape (research doc) | Measured | Why the AST makes it hard | PIR mechanism |
|---|---|---|---|
| a field or payload taken out of a dying binding (`RESEARCH_BUILD_LIST.md` §2.2; `test_273`) | 900 of 907; 300 of 400 | "dead after this statement" is a liveness question | `take` at last use, typed remainder (A6) |
| a temporary on the right of `and`/`or` | leaks | a hoist runs it always | it lives in one arm of a branch and is dropped there (A3) |
| a binding returned on some paths (`test_205`) | 10 | the drop list is per scope, not per path | exit-edge elaboration (§4.4) |
| one of two parameters returned (`test_269`) | 9 | which one is dynamic | `settle` with a pointer-compare witness (§7.5) |
| frame and heap values in one binding (`test_58`) | 50 / 50 | codegen cannot tell which it holds | a storage witness or storage agreement, chosen by cost (§7.5) |
| a factory element shared once (§2.1 of the build list) | 200 / 410 | field keys are per type | holder-owned fields, per-object field keys (§7.6, §8.2) |
| parked elements; the closed-column proof | 8–32× RSS before the fixes | a whole-module syntactic walk | a delayed drop ordered on the place's state chain (§6.3, §7.4) |
| no `llvm.lifetime`, no result slots (MEM-008, MEM-009) | not started | moves are gone before LLVM | extents and destinations are explicit (§12.4) |
| nine loop walks over the AST | 7,000+ lines | each rebuilds induction variables | loop-carried ports and one fact engine (§9) |

What PIR does **not** fix: the engine rules that are independent of any IR (owned by its counted
holder, storage agreement, a global slot as one owner, the extern summary rule, copies as owned
allocations) and the runtime work (the slab, the sanitizer gate, a count for Vec). They land first,
on the AST (`RESEARCH_BUILD_LIST.md`), and PIR later re-expresses them (§19).

## 2 · Where PIR sits

```
source ─▶ parse ─▶ AST ─▶ sema (types, legality, rewrites, monomorphisation)
                               │
                               ▼
                 ┌──────── PIR builder (per function) ───────┐
                 ▼                                            │
   PIR-H passes: verify · signatures · AIF (heap model, tiers) · facts · drop elaboration
                 │           · view repair · witnesses · specialisation
                 │
     stage A     ├─▶ plan side table, keyed by AST node ──▶ existing AST codegen ──▶ LLVM IR
                 │
     stage B     └─▶ lower: storage + layout + representation ─▶ PIR-L ─▶ LLVM IR
                                                                    ▲
                                       PIR interpreter (§14) runs either level
```

- **Sema stays the legality authority.** Move errors, borrow errors and their diagnostics keep
  coming from `src/sema/ownership.psm`. PIR's verifier is an **assertion**: a function sema accepted
  that PIR rejects is a compiler bug, reported with the function's name. Whether sema's move checker
  later runs on PIR, for non-lexical diagnostics, is an open question (§22).
- **The existing loop passes keep running on the AST** until the fact engine (§9) reproduces each
  one's decisions byte for byte (P8).

## 3 · The layers at a glance

```
 lambda  fn itemsOf(i: copy Int) -> own Vec<String>            ← signature (§10)
 ├─ skeleton:  region tree   fn ─┬─ branch ─┬─ arm ─ …          ← §4: nesting, ports, exits
 │                               │          └─ arm
 │                               └─ loop ─── body
 ├─ spine (per region):  e0 → e1 → e2 → exit                    ← §4.3: total order of effects
 ├─ pure graph:  %a = add %i 1   %b = icmp lt %a %n             ← §5: floating, hash-consed
 ├─ places/state:  v.elems: s0 → s1 → s2   bag.label: s0        ← §6: per-place versions
 ├─ ownership:  %s own String  ·  %n view of v.elems@s1          ← §7: modes, drops, witnesses
 ├─ heap model:  site 14·ctx2 → held-by v.elems                  ← §8: AIF
 └─ facts:  %i ∈ [0, 99]  %i ≡ 0 mod 1  check#3 discharged       ← §9: sparse, with provenance
```

One node set carries all of them. A node is a record; the layers are views over it, kept consistent
by the verifier (§16.3).

## 4 · The skeleton: regions, spines, ports and exits

### 4.1 · Region kinds

| Region | Source | Ports in | Ports out | Exit ports it offers |
|---|---|---|---|---|
| `fn` | a `fn`, a method, a lifted closure body, a lifted `spawn {}` | parameters, the allocation context (§10.3) | — | `return(values)` |
| `branch` | `if`/`else`, `match`, `and`/`or`, `??`, `if let`, `while let`'s test | the predicate or scrutinee; the owned values the arms consume | the merge values | `merge(values)` (one per arm path) |
| `loop` | `while`, `for`, `loop`, `repeat`, `while let` | the loop-carried values | the values carried out | `next(carried)`, `break(values)`, plus a label |
| `arena` | `region name {}` and every automatically placed arena | the region token | values that may leave (never arena-stored ones) | `out(values)` |
| `taskscope` | `scope {}` | — | — | `out(values)` |
| `block` | a lexical block, **debug information only** | — | — | — |

`expect` is **not** a branch: it is one checked node on the spine (`may_trap`) with its failure
edge implicit, like `check_index` (§9.2). A branch would have to port the operand in and hand it
back (decided at P0b).

A `group` (one per strongly connected component of the call graph) holds mutually recursive
lambdas so signatures (§10) reach a fixed point over it. A `global` holds a module-level `let` or an
`extern let`.

`block` exists only so debug information keeps its lexical scopes. Drops do not follow blocks: they
follow liveness (§7.3).

### 4.2 · Why regions at all

Prismio's control flow is already structured. A CFG would throw that structure away and then
rediscover it, and four things in Prismio need it whole:

- an **arena** or **task scope** has one boundary that every path out crosses, and that is where its
  close action goes;
- the loop-fact passes are interpretations **of a loop**: the loop-carried ports are the induction
  variables, with no discovery step;
- liveness and last use on a region tree are one backward pass per region, plus one extra pass per
  loop for its carried values; no iterative dataflow is needed;
- lowering to LLVM's canonical loop form (preheader, header, one latch, dedicated exits) is direct.

### 4.3 · The spine

Inside a region, **effects form a spine**: a list in source order of the nodes that touch a place,
the world, the allocation context, or control (calls, stores, allocations, drops, nested regions,
and the terminating exit). Pure nodes are not on the spine (§5).

The spine is a deliberate departure from pure RVSDG, where order comes only from state edges:

- **Stage A needs it.** The plan side table is keyed by AST node and read in source order by the
  existing codegen. A total order that is source order maps one to one.
- **Determinism is free.** The emission order is the spine order; no scheduler has to break ties.
- **Analyses still get the partial order.** Place state edges (§6) say which spine entries actually
  depend on each other, and a pass that moves an effect (a drop sinking or rising, a store
  forwarded) checks the move against the state edges, then re-threads the spine.

### 4.4 · Exits are join-point jumps, and drops live on exit edges

A region body is straight-line: it diverges only by nesting a region, and it leaves only through an
**exit**. An exit is a terminator that names an exit port of the region itself or **of any
enclosing region**, with arguments that match that port:

```
exit @L1.break(%acc)       // leave the labelled loop L1, carrying %acc out
exit @fn.return(%v)        // an early return from any depth
exit @L1.next(%i1, %acc1)  // continue L1
exit fail                  // panic, a failed expect, a bounds failure, exit(): never returns
```

This replaces the first plan's exit predicates. RVSDG's single-exit rule made a deep `return` a
small enum threaded through every enclosing region and tested after each one; a join-point exit is a
direct jump with arguments (Maurer et al., PLDI 2017; Lean 4's `jp`/`jmp`), and the structure stays:
an exit can only target an *ancestor*, so the region tree remains a tree and lowering remains direct.

**Drop elaboration runs on exit edges.** An exit that leaves regions R1 … Rk (innermost first)
ends, on that path, every owned value that is live there, defined in or ported into R1 … Rk, and
not passed as an argument. Elaboration (§7.3) puts their drops right before the exit, in reverse
definition order. Then, innermost first, each crossed `arena` contributes its pop and each crossed
`taskscope` its `scope_end`. So:

- `test_205`'s binding is consumed by the return on one path and dropped before the exit on the
  others, with no `E_held` / `ret_key` machinery;
- an arena is closed on every path out, by construction rather than by `ir_drop_barrier_push`;
- `exit fail` gets no drops: the process ends, as today.

### 4.5 · Owned values cross region boundaries only through ports

A pure or `copy` value defined outside a region may be used inside it directly (implicit capture,
as MLIR allows for regions that are not isolated). An **owned** value may enter a region only as an
input port and leave only as an output port or exit argument. This makes the affine rule local: the
verifier checks one region at a time, and per-arm consumption (A3) is a property of each arm's
ports, not of a whole-function search.

## 5 · The pure graph

Pure nodes (arithmetic, comparisons, casts, literals, address-free projections of copy values,
`select`) float: they have operands and no spine position. Within a function they are
**hash-consed** on (op, operands, type, flags), so equal computations are one node, and every pass
sees value numbering for free. They are scheduled only when lowering:

- **at the latest point that dominates every use, but never into a loop deeper than its operands**,
  which is loop-invariant code motion by construction;
- with ties broken by node id, which is builder order, which is source order.

**A pure node may still trap.** Integer `/` and `%`, and checked `+ - *` under
`--overflow-checks`, are pure in that they touch no place, but evaluating one can end the program.
Such a node carries a `may_trap` flag and the region it was built in, is shared only within that
region, and **scheduling never moves it above the branch arm, loop or guard it sits in**: no
speculation. The verifier rejects a use that would require it.

This is the part of sea of nodes that pays, without the part that does not. V8 moved its optimising
compiler away from a full sea of nodes, citing the cost of scheduling everything and of effect
chains on every node (from memory: the Turboshaft work, 2023–2025). Cranelift keeps a side-effect
skeleton and lets only pure instructions float in its aegraph. PIR does the same, without the
e-graph (§21).

Copy values never need ownership tracking. A `Copy` type (scalars, fieldless enums, `Ptr`) is a pure
value, even when it came from a load, once the load's state has been read.

## 6 · Places and state

### 6.1 · What a place is

Locals are not places. A `let mut x` of any type becomes SSA at build time: an assignment is a new
SSA value, and for an owned type the old value is consumed (dropped, or displaced into a delayed
drop). Only **memory** is made of places:

| Place | Written by |
|---|---|
| `o.f` — field `f` of the object a handle `o` names, per field path | field assignment, `take`/`put`, an `inout` callee |
| `o.elems` — the elements of a container, one place for all indices | `v[i] = x`, `push`, `remove`, `insert`, `clear`, sort |
| `o.hdr` — a container's length and capacity | `push`, `pop`, `clear`, growth |
| `g` — a global slot | assignment to a module-level `let mut` |
| `world` — I/O, externs without contracts, `std.raw` | every call that might touch the outside |

A place is identified by an abstract object (§8) and a path, so `a.items` and `b.items` are
different places when the heap model can tell `a` and `b` apart, and one place when it cannot. The
coarser answer is always sound.

**Until the heap model and signatures exist** (decided at P0b), a place is keyed by its static
type (`Bag.items`, `elems<T>` for Vec, array and slice alike, `hdr<T>`, a global, `world`), and
**every call clobbers every place**: it writes `world`, and each place gives its own version up to
it. Signatures refine this at P6.

### 6.2 · State versions

Every place has a chain of versions, `s0 → s1 → s2 …`, one per write. A write consumes one version
and produces the next. A read is pinned to one version. A call's effect signature (§10) names the
places it reads and writes, so a call is a write to exactly those places and no others; a call
with an opaque signature writes `world` and every place reachable from its arguments.

State is split per place, as LLVM's MemorySSA partitions memory. Two different places give two
independent chains, which is what later becomes LLVM alias scopes (§12.4).

### 6.3 · Ordering questions are reachability on one chain

"May the value displaced by `v[i] = x` be released now?" becomes: is any view taken from a version
`≤ sk` of `v.elems` used at a spine position after the store? That is a scan over the uses of the
views of one place in one function, bounded by the function's size. Across calls, a callee that
might keep or read such a view is visible in its signature (it reads `v.elems`, or retains a view of
it), so it counts as a later use. The same check covers what `overwritesMark`, `semaRemovalVerdict`
and the closed-column walk (`src/ir/columns.psm`) decide today, for any place in one function, and
crosses calls through signatures.

### 6.4 · Promoting a place to SSA

An object whose handle never escapes, is never viewed by a stored view and never reaches a call that
retains it is **identity-free**. Its fields can become SSA values (scalar replacement at the PIR
level), its storage becomes `frame`, and the struct may be passed in registers to a specialised
callee (MEM-008's second half, MEM-027). Identity-freedom is a fact (§9), so a later fact that
disproves it simply leaves the object as a handle.

## 7 · Ownership

### 7.1 · Modes and storage are two different things

Every value has a **mode**, which is part of its PIR type and is fixed by the builder from sema's
answer:

| Mode | Rule | Examples |
|---|---|---|
| `copy` | any number of uses | `Int`, `Bool`, fieldless enums, `Ptr` |
| `own` | **exactly one consumer** | a fresh `String`, `Vec<T>`, struct, payload enum, a `sink` argument |
| `view` | any number of uses; pinned to a **base** (§7.4) | a parameter, `v[i]` of an owning element, `x.f`, a match binder, an `alias` result |

Separately, every owned value carries a **storage class**, an attribute that AIF computes (§8) and
lowering reads:

```
frame  ⊑  arena(r)  ⊑  heap  ⊑  counted  ⊑  atomic
                      static      foreign(f)      mixed{…, witness}
```

The order is SPEC's monotone fallback: raising a value's storage class is always legal. The **drop
kind** (free, `list_release`, a typed release, an RC decrement, an arena no-op, `foreign(f)`'s
deallocator, nothing for `static`) is a function of the storage class and the type, so PIR decides
*where* a value ends and the storage class decides *how*. That is the division the first plan stated
as "PIR decides where, AIF decides how", kept.

### 7.2 · The affine rules

`pir_verify` checks these after the builder and after every pass.

- **A1 · One consumer.** Every `own` value has exactly one consumer: a `sink` argument, a store into
  a place, a push, a return or other exit argument, a region input port, a `take` (A6), a `drop`,
  or one of the ownership nodes below (`settle`, `delegate`, `leak`).
- **A2 · A drop is a missing consumer.** After the builder, an owned value with no consumer gets a
  drop at its last use (§7.3).
- **A3 · A branch consumes per arm.** An owned value entering a branch is an input port of every
  arm. An arm that does not consume it drops it on each of its exits. The `and`/`or` temporary built
  in the right arm is created, used and dropped in the right arm only.
- **A4 · A loop threads its owned values.** An owned value entering a loop is a carried port, and
  each `next` exit must supply a replacement. Consuming it in the body without one fails
  verification. Sema already refuses this ("moved inside a loop"), so here it is an assertion.
- **A5 · A view keeps its base.** A view's base must not be consumed before the view's last use.
  When the builder's first placement would break that, view repair (§7.4) moves something, and the
  verifier checks the result.
- **A6 · Take and put.** `%f, %rest = take %x.f` consumes the owned handle `%x` and produces the
  field's value and a **remainder** of type `Bag∖{items}`. The remainder's drop releases the other
  fields and the box, not `.f`. `put %rest.f, %v` restores a full value. A match arm that binds a
  payload of a scrutinee with no later use is a `take` of the payload; the shell is the remainder.
  Remainder types are interned per hole set, and each gets a generated release, memoised.
- **A7 · Containers.** `push %v, %x` consumes `%x` and writes `v.elems` and `v.hdr`. `v[i]` of an
  owning element type is a view pinned to the current version of `v.elems`; of a copy type, it is a
  copy. `%d = set %v[i], %x` consumes `%x` and produces the **displaced** element as an owned value,
  which elaboration ends where §6.3 allows (§7.4).
- **A8 · Calls.** A borrow parameter takes a view, a `sink` parameter consumes, an `inout`
  parameter takes the caller's place and gives it back written (Hylo's `inout`: as a value, an
  in/out pair; at PIR-L, an address). A local passed `inout` therefore **comes back as an extra
  result of the call**, and the local names that result from then on; a field, element or global
  passed `inout` is written through, and the call's clobber is the write. The result is fresh
  `own`, a `view` of the bases the signature names, or `copy`. Until signatures exist (decided at
  P0b), "may be a view" is a **least fixed point over the call graph**: a function is
  view-returning if it returns a view or an `own ?w` value, or is not covered; a call to one is a
  view with base `unknown{borrowed arguments}`, any other Prismio call is `own`, and a builtin or
  extern is `own` only when its contract says it produces.
- **A9 · Copies are owned allocations.** `clone` is a node and produces a fresh `own` value. So is
  every copying conversion: a literal converted to `String?`, a String view copied on keep. That is
  `RESEARCH_ROUND4.md` §2's fix, as structure.

### 7.3 · Drop elaboration

After AIF has given storage classes, elaboration places every drop:

1. **Last use, per path.** On each path, an owned value with no consumer is dropped right after its
   last use on that path, or on the exit edge that leaves its region (§4.4). On a region tree this
   is one backward pass, plus one per loop. It is the F1 query of the build list, answered by
   structure.
2. **Policies.** The default is *release at last use*, which lowers peak memory (`RESEARCH_P9_LEVERS.md`
   §2, 1b). Two other policies are expressible on the same graph: *release at scope end* (today's
   placement, used by stage A wherever the plan must reproduce today's IR), and *elide at exit* on
   `main`'s return edge (lever 1, teardown elision), which turns those drops into
   `leak(exit)` nodes, except under `--verify`, with the slab off, and on freestanding targets.
3. **Drop kinds.** Each drop gets its kind from the storage class. A drop of an `arena(r)` value is
   removed (the arena frees it in bulk). A drop of a `frame` value becomes a `lifetime.end` (§12.4).
4. **Batching and reuse.** Two drops of `heap` values of the same size class next to an allocation
   of that class in the same region may become a **reuse** (Perceus's reset/reuse, MEM-007): the
   drop is replaced by a `reset` that keeps the block, and the allocation takes it. Only where the
   type's generated release can run its field releases first.

### 7.4 · Views and view repair

A view has a **base**: the owned value or place version it was read from. A5 requires the base to
outlive the view. Where Rust would reject a program, Prismio repairs it, choosing by cost:

| Repair | When it applies | Cost | Today's equivalent |
|---|---|---|---|
| **delay** the base's drop past the view's last use | the base is dropped (not moved) in this function | nothing | none: scope-end drops do this by accident |
| **delay** a displaced value's drop past the last use of any view of its old version | `set` or `remove` while a view is live, all in one function | nothing | parking until the Vec dies |
| **transfer** the dependency to the new holder | the base is moved into a place while the view is live | nothing; the view now pins that place's version | none |
| **park** the displaced value with its container | a view of the old version escapes the function, or crosses a call whose signature may retain it | memory until the container dies | parking |
| **materialise** the view (`clone`, copy-on-escape) | a view leaves its base's extent (returned, stored in a field, carried out of a loop) and the base cannot follow | one copy | F18; `String` only, until PIR does it: an element's copy is written by sema (`semaMaterialised`), the rest by codegen (`irKeptString`), whose copy has no owner |
| **raise** the base's storage to the view's destination | as above, when the copy is dearer than the base | the base sinks a tier | `E-VIEW`, today's only answer |
| **settle** at run time | the view's base is one of several values, decided at run time | one compare per candidate | the `test_269` proposal |

Delay is the common case and costs nothing: a displaced element can be released right after its
last view instead of when its Vec dies, which is a precise answer where today's is "park" or "prove
no view exists". Parking stays for views that escape or cross a retaining call.

A view stored into a field (an enum payload view held by a struct, KNOWN_ISSUES) is a view consumed
by a store into a place: from then on that place's state pins the base, and the base's drop is
delayed past the holder's last use, or the view is materialised at the store. The choice is the same
cost question.

### 7.5 · Witnesses: ownership settled at run time

Some ownership facts cannot exist statically. PIR represents them as an **owned value conditioned
on a witness**: `own T ?w`, meaning "this value is owned, and must be released, exactly when the
witness says so". The verifier treats a conditioned value as owned on both sides of the witness.
Lowering chooses the witness's form:

| Witness | Cost | Case it fits |
|---|---|---|
| `static true/false` | nothing | the fact was proved after all |
| `tag(bit)` in the value | a test of a bit already loaded | literal versus owned String (bit 34 already is one) |
| `eq(%r, %a)` | a pointer compare | `pick(a, b)` returned one of its arguments |
| `flag` | one `i1` carried through the same ports as the value | a binding that holds a frame value on one path and a heap value on another (`test_58`) |
| `span` | one load from the slab's span table | arena memory versus heap memory in one body (`RESEARCH_ROUND3.md` §3), on targets with the slab |

Two nodes use witnesses:

- `settle %r from {%a, %b}`: `%r` is a view whose base is one of `%a`, `%b`. Settling transfers
  ownership of that one to `%r` and drops the others, through `eq` witnesses. `test_269` becomes a
  compare and a branch per call of the pass-through function, and leaks nothing.
- `mixed` storage: when a binding's sites are both `frame` and `heap`, AIF either raises the frame
  sites to `heap` (storage agreement: one allocation for the initial value) or keeps them and adds a
  `flag` witness (one register, one branch at each drop). Both are legal; the cost model picks per
  binding. Storage agreement lands first on the AST and is the default; the witness is the option
  PIR adds.

A merge of an owned and a borrowed value is `own ?w` (decided at P0b): the verifier treats it as
owned on both sides, and elaboration chooses its witness.

A witness is never an excuse to skip a proof: elaboration tries `static` first, and the manifest
counts witnesses per function as a cost, as it counts tiers.

### 7.6 · Delegated drops: owned by the holder

A store of an `own` value into a field of a `counted` object delegates the value's end to that
object: `delegate %x → o.f`. The object's generated release frees it when the count reaches zero.
This is build item 3 (owned by its counted holder, `RESEARCH_P1_RESIDUE.md` §4 C1) as a node: the
value has one holder, the holder is counted, and the drop is the holder's. The obligations of C1
(one holder, agreement over the field's points-to set, no move out of a counted holder's field)
become verifier checks on `delegate` nodes. A copyable task handle's result is the same shape: the
task object is counted, and its result field is holder-owned (§13).

### 7.7 · Leaks are explicit

When nothing can prove a release (an `rc:none` site, an opaque extern's result, a view that pins a
base past every consumer), elaboration writes `leak %x (reason)`. A leak is a consumer for A1, so
the verifier is satisfied, and:

- `prismio aif --leaks` lists every static leak with its reason and the source span, before the
  program runs. Today the only way to find one is `--verify` and a run;
- the manifest counts them per function, as a cost;
- every fix to the leak residue is visible as a `leak` node turning into a `drop`, `delegate` or
  `settle`, which makes each fix's effect checkable without a run.

## 8 · The heap model and AIF over PIR

### 8.1 · Sites with contexts

Every `alloc` node is a site. A site's identity is **(node, lambda instance)**, where a lambda
instance is one specialisation context of its function (§10.2). The default is one instance per
function, which is today's context-insensitive site. A library producer (`concat`, a factory)
specialised per caller context has one site per instance, which is selective context sensitivity
with a budget, chosen deterministically.

### 8.2 · Objects, holders and field keys

The heap model has abstract objects (sites), and **holder edges** from the places that may hold
them: `o.f`, `o.elems`, a global, a task's result. A field key is **(object, field)**, not
(type, field), so `Bag.items` in one function does not change `Bag.items` in another unless the same
abstract object reaches both. That is object sensitivity at site granularity (heap cloning with
k = 1), which is the per-site field keys (`--theta-fields`) of the build list, with the IR to read
them.

### 8.3 · The lattices do not change

AIF's lattices (E, A, T, C, L) and the tier ladder stay as SPEC and INFERENCE define them. What
changes is where constraints come from:

- **flow sensitivity** comes from SSA: a fact attaches to a value, not to a binding name, so two
  bindings called `a` are two values, and a store affects only the versions after it;
- **per-call result questions become local**: "is this call's result held" (`callResultHeld`) is
  where the result's consumer is;
- **the oracle reads PIR text.** `tools/aif_oracle/aif.py` gets a reader for `--emit-pir` (§15), so
  the oracle stops mirroring an AST walk and checks the engine against the IR both of them see. The
  first step keeps the walk emitting the same constraints from PIR that it emits from the AST, so
  `tools/aif_differential.py` stays unchanged until the oracle reader lands.

**Take sites (decided at P2).** Which reads take is PIR's choice, made by a pre-pass before the
analysis from liveness and not by AIF. The pass writes one side table keyed by AST node
(`pir/plan.psm`), and the walk, codegen and `prismio dump-ast` (`"take": true` on the
member read or payload binder) all read it. The oracle neither re-derives liveness nor reads
`--emit-pir`: `aif.py` applies the AIF rule alone (a taken read is no view of its object, so no
E-VIEW lift), and `tools/aif_differential.py` compares the two on identical take sites.
The choice is therefore checked elsewhere, independently of the pass that makes it: `pir_verify`
requires that after a `take`, on every path, neither the consumed local nor any view of it is used
(`pir/verify_take.psm`), and `--pir-run` stops at a read of a dropped remainder or an emptied
field. A violation is a compiler bug naming the function.

## 9 · Facts

### 9.1 · One sparse engine, many domains

Today each loop pass walks the AST with its own notion of assignment and loop. On PIR they become
**domains** of one sparse solver over SSA values (SCCP's shape: a worklist of values, a transfer per
node, a join at merge ports, widening at loop ports):

| Domain | Replaces | Read where |
|---|---|---|
| interval × congruence (reduced product) | `ranges`, `strides`, `nowrap`'s interval walk, `param_ranges` | `nsw`, bounds checks, `range` attributes |
| difference bounds per loop (DBM over the loop's carried ports) | `relations`, `dbm` | bisection, `low <= mid <= high` |
| counted-loop facts | `counters` | read straight from a loop's carried port and its `next` argument |
| residues | `residues` | `%` replaced by a conditional add |
| array contents per lifetime | `contents` | element arithmetic that cannot wrap |
| reductions | `reductions` | `reassoc` on a reduction's adds |
| nonnull, dereferenceable, identity-free | scattered | LLVM attributes, scalar replacement (§6.4) |
| place disjointness | header/element alias scopes | `!alias.scope` / `!noalias` |
| implementor sets for `dyn` | not built | devirtualisation (lever 5) |
| lengths and capacities | not built | capacity inference (MEM-013) |

Induction variables are not discovered: a loop's carried ports and the arguments of its `next` exits
*are* the update equations. That is why `counters`, `residues` and the induction part of `ranges`
shrink to transfer functions.

### 9.2 · Refinements at branch arms

A branch arm refines the values its predicate tests: on entry to the arm where `i < n` holds, uses of
`i` see a `refine %i (< %n)` node (e-SSA, as ABCD uses π-nodes). The node is pure and lowers to
nothing. A bounds check is an explicit `check_index %v, %i` node on the spine, and the solver
discharges it or leaves it.

### 9.3 · Guarded facts and versioning

A fact that holds only under a run-time condition is a **guarded fact**. Loop versioning, which
`ranges` does today on the AST, is a structural rewrite: a loop becomes
`branch (guard) { loop with the guarded facts assumed } else { the loop as written }`. Tiling and
the flat-list guard are rewrites of the same kind. Because the guard is a node, its cost (paid per
loop entry, `prismio-guard-cost-is-per-entry`) is visible to the cost model.

### 9.4 · Provenance

Each fact can record the rule that produced it and the facts it rests on. With `--why` on, the solver
keeps that record, and `prismio aif --why` answers for any fact, not only a tier: why a bounds check
stayed, why an element parked, why a value leaked. Off by default, so it costs nothing in an
ordinary build. Every removed `check_index` and every `nsw` must cite a fact; the verifier checks
that the citation exists, which keeps "removed a check without a reason" from being silent.

## 10 · Effect signatures, specialisation and the allocation context

### 10.1 · The signature

Every lambda has one record that every caller reads, replacing `param_returns`, `fn_ret_partial`,
`fn_may_return_view_of_param`, the extern contract tables and the guards that re-derive them:

```
sig pick(a: borrow Cmd, b: borrow Cmd) -> view {a | b}
sig concat(a: borrow String, b: borrow String) -> own String fresh  alloc: ambient
sig push<T>(self: inout Vec<T>, x: sink T)  writes self.elems self.hdr
sig keepInto(i: copy Int, keep: inout Vec<Vec<String>>)  writes keep.elems keep.hdr  alloc: ambient
sig fatal(msg: borrow String) -> never
```

| Part | Values |
|---|---|
| per parameter | `borrow` · `inout` · `sink` · `retain_in(place)` (FFI's `retain_in`) · `capture(task)` |
| result | `copy` · `own fresh` · `own partial(path)` · `view {params, paths}` · `static` · `opaque` |
| place effects | the places read and written, by parameter path, plus globals and `world` |
| allocation | `none` · `ambient` (polymorphic over the caller's regime) · `heap` · `arena(param)` |
| control | `returns` · `may fail` · `never` |

Signatures are computed bottom-up over `group` nodes (call-graph SCCs) to a monotone fixed point, in
id order. An extern's signature is its FFI contract, with the build list's extern summary rule (a
scalar or void return needs no contract). A sealed function's signature is its published contract
(`aif/spec/PIR.md` §5.1). A `.plib` ships signatures as a **cache** over the bodies, never as
content: deleting them changes compile time only.

### 10.1a · The signature P6 builds (design, 2026-12-07)

Only what a P6 decision reads. `pir/signatures.psm`, one record a function, in the order of `program.funcs`:

| Field | Meaning | Read by |
|---|---|---|
| `keeps[i]` | parameter `i`, or a view of it, may be reachable after the call other than through the result | takes at calls, `settle`, `delegate` |
| `answers[i]` | the result may be parameter `i` or a view of it | `settle`, takes |
| `exact` | every `return` answers a whole parameter, and nothing else | `settle` |

Parked stores need the other direction (does any caller hold a view of the Vec's elements across the call), which is
designed with that slice.

**Computed** after the view fixed point and before `pirFindFresh` and the takes, over the built PIR, as a least fixed
point: every field starts false (`exact` starts true), a function is re-read when a callee's record changes, and bits
only ever turn on (`exact` only off). No function is rebuilt.

**Unknown** is every bit set and not exact: a function not covered, an extern, and a builtin not listed. The listed
builtins that keep an argument are `list_push`, `list_set` and `list_insert` (their element). A call of a function
value is a call of the generated `call`, which has a body and gets its record from the closures it dispatches to.

A parameter is **kept** where it, or a view derived from it, is stored into a field, element, global, literal or
payload; passed to a `sink`; passed to a callee that keeps that argument; or returned inside a new value. It is
**answered** where it or a view of it is returned, directly or through a callee that answers it.

**First consumer: `settle` (§7.5), a PIR node** with an `eq` witness, so the verifier counts the consume and the
interpreter and differential see it. A call of an `exact`, nothing-`keeps` function whose struct arguments are locals
built in this function, distinct and dead after the call (`pirBaseDecline`'s alias and view walk): after the call each
argument that is not the result is released with the site's own disposition. Declined: counted sites (`rc_release`
at zero does nothing), and any shape where a store also ends the replaced value (P4/P5), so one of the two owns the
release. Tested as `test_269`'s four shapes, `pick(a, a)`, a callee returning a field of a parameter, and a result
stored into a counted holder, under AddressSanitizer at release, `--pir=off` and `--debug`.
Expected compile cost: under 0.5% instructions.

**Built 2026-12-08, with no consumer** (`pir/signatures.psm`, printed by `--pir-coverage`; `pir_signatures`). Computed
only for the report, so a build costs nothing. A parameter put somewhere and read back from there is `keeps`, not
`answers`. Over the compiler's 5,068 functions, 4 have neither bit for any parameter where the analysis says a
parameter may be handed back (`fnAttrRecord`, `nodeFnSection`, `nodeLangMark`, `semaOwningTrait`): all four answer
text out of a global table, so the analysis is the imprecise one.

**Tried as a consumer, 2026-12-08, and not landed.** Allowing a take whose base was passed only to calls that neither
keep nor answer it (`pirIsFresh`, `pirBaseDecline`) moved nothing more: the compiler's 7 "may be held somewhere else"
declines stand, and the IR of 451 programs was identical. Moving a field through a call that hands it back
(`return same(c.item)`) also needs the verifier's provenance rule, the base decline and the interpreter changed, for a
shape no program here has.

**First consumer built: `settle` (2026-12-19, `src/pir/settle.psm`, `PirOp.SETTLE`).** `pirSettleCalls` runs
`pirSignaturesOf` inside `pirBuildProgram` and inserts `settle eq` after eligible calls of `exact`, nothing-`keeps`
functions whose distinct local `STRUCT` arguments are built in the call's region, dead after the call, and untouched
by `f.stores`. Codegen (`src/ir/expr.psm`) emits conditional pointer-equality releases (`generateDisplacedRelease`) for
settled calls only when every candidate origin is `T2` (unique heap), not `rc`, not arena, and not owned by a drop
slot. The interpreter drops losing candidate objects and stops on any later use.

| Measure (2026-12-19, `settle-g2`) | Result |
|---|---|
| `tests/test_269_struct_pass_through_escapes.psm` | `13 allocated, 6 released, 7 leaked, 0 violation(s)` (`--pir=off`: `4 released, 9 leaked`); `returned` and `outer` settle, `pickLoop` (`own ?w`) and `pickPushed` (counted, and threaded into the trailing `if` branch) decline |
| `owned_fields` (struct with owned `String` field) | `8 allocated, 8 released, 0 leaked, 0 violation(s)` (`--pir=off`: `4 released, 4 leaked`) |
| Edge cases (`same_arg`, `field_of_param`, `counted_holder`, `unique_holder`, `with_bool_param`, `local_bound_field`) | 0 violations at `plan`, `--pir=off`, `--debug`, and `--pir-run` |
| AddressSanitizer (`tools/sanitizer_smoke.py`) | 6/6 clean at `plan`, `--pir=off`, and `--debug` |
| Two-generation fixpoint (`settle-g1` vs `settle-g2` on `src/main.psm`) | byte-identical LLVM IR; 5,820/5,820 functions covered, 0 verifier findings |
| IR diff vs previous host on `src/main.psm` | 0 non-path differing lines across 1,007,125 lines (only the `option.plib` toolchain path) |
| Leak ledger (`audit.py`, 957 programs, 454 with ledger) | 9,252 leaked (`--pir=off`: 13,360), 0 violations in both |
| Interpreter & AIF differentials | `pir_differential.py`: 416/417 in `tests/` (`test_287` known), 1/1 benchmarks, 0 crashes; `aif_differential.py`: 24/24 agree |
| Compile wall time (`src/main.psm`, median of 5, `-O2` `settle-g2`) | 6.492 s plan vs 5.876 s `--pir=off` (+10.5%; prior `-O3` host 4.744 s) |

**Rest of P6 built (2026-12-19, `p6-g2`):**

- **Storage agreement for mixed frame/heap bindings (`src/ir/context.psm`, `src/ir/expr.psm`, `src/ir/stmt.psm`, §7.5):**
  `mixedFrameHeapAgreement` raises a `T0` struct literal initialiser (with no released fields, no arena/RC/cycle, single
  binding, not returned or dropped) to heap when its local binding is an owning accumulator reassigned owned heap
  values. `irRaisedFrameSites` keeps `structPlacedOnFrame` and `irFrameStructSlots` consistent.
  `docs/pir_impact/probes/mixed_frame_heap_binding.psm`: `50` leaked → **`51 allocated, 51 released, 0 leaked, 0 violation(s)`**.
  `tests/test_58_region_serves.psm`: `100` leaked → **`103 allocated, 103 released, 0 leaked, 0 violation(s)`**
  (`shared_body_in_one_region`'s `served == 51` unchanged).
- **Signature-driven `pir.parts` (`src/pir/parts.psm`, §20.5):**
  For every covered program function, computes whether a released part (`FIELD`, `ELEM`, `SLICE`) of a local binding
  leaves it, reading `pir.signatures` and allowing in-place mutations (`FIELD_SET`/`ELEM_SET`/`PUSH` on operand 0).
  `irPartLeaves` trusts `pir.parts` when it proves no part leaves, and falls back to `chainLetsPartLeave` when
  `pir.signatures` is conservative on library/builtin calls (avoiding false positives on `test_382_nested_structs_owned`
  and `test_map_in_struct`). Reduced `test_543_counted_element_stored` (`102 → 60`), `test_544_counted_field_stored`
  (`95 → 55`), and `test_546_optional_element_held` (`28 → 27`).
- **`PirOp.DELEGATE` (`src/pir/delegate.psm`, §7.6):**
  Identifies unmutated program struct `String` fields (non-`borrow`) that only ever receive literal or uniquely-owned
  unbound call results across a fully covered program, and whose reads never escape or reach a keeping/answering
  callee. Inserts explicit `delegate Type.field (%holder, %value)` nodes (verified by `pirVerifyDelegate`, interpreted
  with `PirObjectState.DELEGATED`, and emitted in `generatedFieldRelease` / `__aif_release_T`). On `src/main.psm`,
  3 fields are delegated with `0` verifier findings.
  *Remaining runtime gap:* `factory_shared_once.psm` stays `200` leaked (`410 allocated, 210 released`) because `Item`
  is `T3` (`rc_alloc`) and `rc_release` in `runtime/lang_runtime.c` frees `Item` directly without invoking
  `__aif_release_Item` (`RC_HDR` holds count + cold offset only).

| Measure (2026-12-19, `p6-g2`) | Result |
|---|---|
| Two-generation fixpoint (`p6-g1` vs `p6-g2` on `src/main.psm`) | byte-identical LLVM IR; **5,839/5,839** functions covered, `0` verifier findings, `3` fields delegated |
| Leak ledger (`audit.py`, 957 programs, 454 with ledger) | **9,018 leaked** in 55 programs (down from 9,252 in 58; `-234` blocks), **0 violations** |
| AddressSanitizer (`tools/sanitizer_smoke.py`) | **66/66 clean** (including `mixed_frame_heap_binding`, `factory_shared_once`, `test_58_region_serves`, `test_269`) |
| Escape matrix (`tools/escape_matrix.py`, prior `pir.parts` pass) | **960 programs, 0 sanitizer reports** (`96` refused by sema) |
| Interpreter & AIF differentials | `pir_differential.py`: `416/417` in `tests/` (`test_287` known), `1/1` benchmarks, `0` crashes; `aif_differential.py`: **24/24 agree** |
| No regressions | `test_382` `200/200` (`0` leaked), `test_map_in_struct` `3,251/3,251` (`0` leaked), `test_269` `13/6` (`7` leaked vs `9` off) |

### 10.2 · Specialisation contexts

A lambda instance is a function compiled for one **context**: per parameter, its storage class and
uniqueness; for the result, its destination (a caller's frame slot, the caller's arena, the heap).
The default instance is `⊤` and is today's behaviour. Instances are created where a pass shows a
profit (a library producer whose sites would otherwise merge across callers; a struct parameter that
could arrive in registers; a result that could be written in place), under a per-function budget,
in deterministic order. This is INFERENCE §6–7's ownership-context specialisation, given a place to
live.

### 10.3 · The allocation context is a value

The ambient arena is dynamically scoped at run time (`rt_arena_hint_push`). In PIR it is explicit:
every lambda takes an implicit **allocation context** input, every `alloc` reads it, and an `arena`
region gives its body a new one. Call-site bracketing becomes dataflow: a callee's allocations are
served by the caller's arena when the context reaching every one of its calls is that arena. Two
lowerings are available for the same graph:

- **ambient** (today's): the context lowers to the thread-local hint, and a body that runs under two
  regimes needs the arena-aware `rt_free` (a `span` witness) to stay sound;
- **explicit** (MEM-012): a specialised instance takes the arena as a parameter, which is MLKit's
  region parameter, and its drops of arena memory are removed statically.

## 11 · Representation of values: types in PIR

PIR has its own interned type table, built from sema's `TypeInfo` when a function is built, so no
pass after the builder reads a punned `Ptr`. A PIR type is one of: integer and float widths, `Bool`,
`Ptr`, a struct (fields in declaration order), a payload enum (variants and payloads), `Vec<T>`,
`HashMap`, arrays `Array<T, N>`, slices, `String`, `T?`, a function type, a `dyn` object, a task
handle, a channel, and a remainder `T∖{paths}`. Types carry no sizes at PIR-H (decision 8).

## 12 · Two levels

### 12.1 · PIR-H

The level the builder produces and AIF, facts, elaboration and repair run on. It has handles and
places, abstract container operations (`push`, `set`, `remove`, `len`), abstract field access, views
as `(base, index)` or `(base, start, length)`, `alloc T` with no size, `drop` with no kind, and no
runtime function names. It is **target-neutral**: nothing in it depends on pointer width, field
offsets, or a representation choice.

### 12.2 · Lowering to PIR-L

One pass per concern, in order:

1. **storage**: `alloc` becomes `frame.slot`, `arena.alloc`, `heap.alloc(class)` or `rc.alloc`,
   from the storage class; `drop` becomes its kind; witnesses get their form;
2. **layout**: field order, hot/cold split and the AoS/SoA choice (`LAYOUT.md`) turn abstract field
   access into offsets, and element views into `(handle, index)` resolution;
3. **representation**: container operations become runtime entry points or inline sequences (inline
   elements, the fused small Vec, German strings, inline short strings), so a later change of
   representation is a change to this pass only;
4. **calling convention**: `inout` becomes an address, a fresh struct result with a frame destination
   becomes a caller-provided slot (MEM-009), an identity-free small struct becomes scalars (MEM-027).

PIR-L is still structured (regions, spine, exits), so the interpreter and verifier run on it too.

### 12.3 · Distribution

PIR-H is what `aif/spec/PIR.md` asks a sealed-library format to carry: bodies, not summaries;
contracts that survive; target neutrality; published contracts on sealed functions. Today a `.plib`
ships bitcode per target triple, which hides std's bodies from whole-program AIF. Shipping PIR-H
instead lets the consuming compiler analyse std as it analyses the program, and removes the per-triple
sections. This is P10 and needs its own encoding and versioning design.

### 12.4 · From PIR-L to LLVM

- a `branch` becomes blocks and a `phi` (or the stack slot `generateShortCircuit` joins through
  today);
- a `loop` becomes LLVM's canonical form: preheader, header, one latch, dedicated exits, so
  `LoopSimplify` has nothing to repair and the vectoriser sees what it expects;
- an exit becomes a branch to the target's block, through the blocks its drops and close actions
  occupy;
- every `frame` value's extent becomes `llvm.lifetime.start` / `end` (MEM-008);
- place disjointness becomes `!alias.scope` / `!noalias`; facts become `nsw`, `range`, `nonnull`,
  `dereferenceable`, `noundef`; reductions become `reassoc`; `exit fail` paths get cold branch
  weights;
- pure nodes are scheduled as §5 says.

## 13 · Tasks, scopes and futures

- `spawn f(x)` and a lifted `spawn {}` consume the owned values they capture; those values' T fact
  becomes Transferred. A task's arguments are its ports, at most three words today (F17 is a runtime
  limit, not a PIR one).
- A `taskscope` region's close action is `scope_end` on every exit, from §4.4, as `ir_region_enter`
  arranges it today.
- A task handle is a `counted` object. `join` reads its result field. When the handle is never
  copied (a fact), the handle is unique and `join` takes the result as `own`. When it is copied,
  the result is holder-owned by the task object (§7.6) and released with it. That closes `test_69`
  without making handles affine in the language.
- Futures are tasks that have not started (`ASYNC_PLAN.md` §2), so they need nothing new. If
  futures ever become state machines, the skeleton is what makes the split tractable: a `suspend`
  node on a spine, the owned values live across it (read off liveness) become the frame's fields,
  and dropping an unstarted future drops exactly those.

## 14 · The PIR interpreter

An abstract machine for both levels, in `src/pir/interp.psm`:

- **objects, not bytes**: every allocation is an object with a site, a storage class and a state
  (live, dropped, delegated, leaked). A drop poisons the object; any later read, write or drop of
  it stops the run with the value id and the AST span of both the use and the drop;
- **the leak list** at exit: every live object, grouped by site, the same table `--verify` prints,
  but with site identity (part of MEM-001) and without depending on the allocator;
- **builtins**: the string and container builtins are modelled in the interpreter; std's Prismio
  code (maps, sets, most of `std.string`) runs as PIR; an extern with no model makes the program
  ineligible, and the harness skips it.

**As built (P1).** `prismio build x.psm --pir-run` interprets `main` over PIR-H
(`src/pir/interp*.psm`). A value is one word: a number, float bits, or a handle to an object; a
`Vec` or struct slot holds handles, so identity is the language's. A `Vec` that stores its elements
inline (a struct of plain data that nothing counts) is the exception: it keeps one object per index and
a write changes that object, so a view of an element reads what is at its index now and an index past
the end stops the run (SPEC §8.4, `pir/interp_views.psm`). That reverses P1's decision that a view
holds the version it was read at. For everything stored by handle, each object has a content version
and per-field versions, and a view carries a pin (object, slot, version, the pinning node, and the pin it
was read through). A pin on a binding of a boxed struct element also carries the Vec and index, and is read
again before a use once the Vec is written (§20.3b). Any other read through a pin whose place has since been
written is a **hazard**, reported after the run with both source positions: the view still reads what it was
taken from. For a `String` element, a slice or a field of a boxed element, and a view that crossed a call into a
parameter that is not the Vec and the index (§20.3b), that
is where the compiled program still differs from SPEC §8.4 (KNOWN_ISSUES, "Element views"). A fixed array is held by handle and
copied when stored or returned. Failures print the runtime's message and exit with its status.
What it does not model ends the run with `pir ineligible: <what>` (status 125) when it is reached:
foreign functions other than the console, `exit` and the argument vector, `std.sys.raw`'s
compile-time intrinsics, uncovered functions, floats other than `F64`, integers wider than 64
bits. An integer division by zero, `MIN / -1` and an over-wide shift answer what AArch64 answers.
Every object keeps its allocation site and a state. The plan's drops are of what a `take` leaves behind (P2,
which empties the field and marks the remainder `dropped`), of a temporary at the end of an arm and a binding
on the paths that do not return it (P3), and of the value an assignment replaces, at the store (P4) or at the end
of the store's block (P5). A read or write of a dropped object stops the run with both positions (status 126).
With the plan (not `--pir=off`) the objects still `live` when the run ends are listed by site; delegate and leak
nodes do not exist yet. `tools/pir_differential.py` is the harness.

What it is for:

1. **Testing the builder.** Every `tests/` program with an expected output that the interpreter can
   run is run, and its output compared. This tests PIR's semantics before any emission exists.
2. **A read-after-free detector that the slab cannot hide** (`RESEARCH_ROUND4.md` §1). It works on
   macOS and Linux alike and needs no sanitizer build.
3. **Translation validation by testing.** Run a function before and after a pass on the same
   inputs; the output and the leak list must agree, except where the pass is meant to fix a leak.
4. Later, a host for `const` evaluation (`src/sema/const_eval.psm`) and an oracle for `run --jit`.

## 15 · The text format

`--emit-pir` (and `--emit-pir=l` for PIR-L) writes a canonical dump: ids in builder order, one node
per line, regions indented, types and modes on every value, state versions on every place access,
sites on every allocation. It is a fixpoint across two generations, like the IR. Three of the
research probes, as PIR-H after elaboration:

**`return bag.items` from a local `Bag`** (`RESEARCH_BUILD_LIST.md` §2.2: 500 of 501 leaked today):

```
fn itemsOf(%i: copy Int) -> own Vec<String> {
  %v0   = vec.new<String>                          : own Vec<String>   site 12  heap
  %s1   = call toString(%i)                        : own String        site 13  heap
  %s2   = call concat("an-element-…", %s1)         : own String        site 14  heap
          drop %s1                                 ; last use: concat
          push %v0, %s2                            ; v0.elems s0→s1, v0.hdr s0→s1
  %l1   = call toString(%i)                        : own String        site 15  heap
  %l2   = call concat("a-label-…", %l1)            : own String        site 16  heap
          drop %l1
  %b    = struct.new Bag { label: %l2, items: %v0 }  : own Bag         site 17  frame
  %it, %rest = take %b.items                       : own Vec<String>, own Bag∖{items}
          drop %rest                               ; releases label; frame: lifetime.end
  exit @fn.return(%it)
}
```

**A temporary on the right of `or`**:

```
  %c = branch %a -> copy Bool {
    true:  exit @merge(true)
    false: %t = call sorted(%v)                    : own Vec<Int>      heap
           %x = get %t[0]                          : copy Int          ; t.elems s0
           %r = icmp gt %x, 3
           drop %t                                 ; A3: in this arm only
           exit @merge(%r)
  }
```

**One of two parameters returned** (`test_269`):

```
  %r = call pick(%best, %cand)                     : view {best | cand}
  %o = settle %r from {%best, %cand}               : own Cmd           ; eq witnesses
  ...                                              ; %best and %cand are consumed here
```

## 16 · Building it in Prismio

### 16.1 · Data structures

Flat columns indexed by `Int` ids, the shape the compiler already uses for its engine tables, with
no `Ptr` puns:

```prismio
struct PirFunc {
    // nodes
    op: Vec<U16>, flags: Vec<U16>, region: Vec<Int>, spine: Vec<Int>, ast: Vec<Int>, site: Vec<Int>,
    opStart: Vec<Int>, opCount: Vec<Int>,          // operands live in `operands`
    resStart: Vec<Int>, resCount: Vec<Int>,        // results live in `values`
    operands: Vec<Int>,
    // values
    valDef: Vec<Int>, valType: Vec<Int>, valMode: Vec<U8>, valStorage: Vec<Int>,
    // regions
    regKind: Vec<U8>, regParent: Vec<Int>, regSpineStart: Vec<Int>, regSpineLen: Vec<Int>,
    regPortsIn: Vec<Int>, regPortsOut: Vec<Int>,
    // places and state
    placeObject: Vec<Int>, placePath: Vec<Int>, stateOf: Vec<Int>, statePrev: Vec<Int>,
}
```

Def-use lists are built on demand, per pass, in compressed-row form, and dropped after. A whole
program keeps every function's PIR-H for AIF's fixed point (about 4,000 functions for the compiler
itself), and PIR-L is built and lowered one function at a time, then discarded.

### 16.2 · Determinism

- Node, value, region and place ids are assigned in builder order, which is source order.
- Passes iterate by id. A `HashMap` may intern (the pure graph, the type table) but is never
  iterated for output.
- Dumps are canonical. The two-generation fixpoint is read in the IR and in `--emit-pir`.
- Each lambda gets a structural hash of its canonical PIR-H. It keys signature caching (§10.1)
  and, later, incremental compilation.

### 16.3 · The verifier

`pir_verify` checks, after the builder and every pass: the region tree (an exit targets an ancestor
port with matching arguments); the spine (a total order consistent with state edges); A1–A9;
ports for owned values (§4.5); state chains (one write per version, every read pinned); level
legality (no PIR-L op at PIR-H); witness and `delegate` obligations; and fact citations (§9.4). A
failure is a compiler bug with the function's name and the node's span.

### 16.4 · Bootstrapping and compile time

PIR needs no new syntax, so no seed cut before `src/` can contain it. `src/pir/` must join every
source list `tools/check_source_lists.py` checks. The budget: AIF is about 1 s on the compiler's own
build; PIR's build, verification and passes get no more than that again. Everything is linear per
function except view ordering (§6.3, bounded by one function) and the fact solver's loops (bounded
by widening).

## 17 · The pass pipeline

P0b decided on sema → AIF → PIR. Since P7 (2026-12-22) AIF takes its constraints from the PIR the
plan built, so PIR is built first; PIR still writes nothing back into the analysis.

```
build (per fn)  → verify
signatures      → fixed point over call-graph SCCs
AIF             → heap model, contexts, tiers, storage classes
facts           → sparse solver; refinements; guarded facts
specialise      → instances where profitable; re-run the three above on new instances
elaborate       → drops at last use; exit-edge drops; policies
view repair     → delay · transfer · park · materialise · raise · settle
witnesses       → choose forms; storage agreement or flag
reuse           → reset/reuse pairs
                   ── stage A: write the plan side table, stop here ──
lower           → storage · layout · representation · calling convention   (PIR-L)
verify          → level L
emit            → LLVM IR
```

## 18 · What the clusters of the research brief become

| Cluster (`RESEARCH_BRIEF.md` §5) | PIR mechanism | Section |
|---|---|---|
| A · context-insensitive sites | sites per lambda instance; selective specialisation | §8.1, §10.2 |
| B · per-type field keys | field keys per abstract object | §8.2 |
| C · views without lifetimes | view repair, most often a free delay | §7.4 |
| D · run-time-only facts | witnesses; `settle` | §7.5 |
| E · literal storage mixed with owned | `static` storage, `tag` witnesses; copies as owned (A9) | §7.1, §7.5 |
| F · the `rc:none` residue | holder-owned fields; explicit leaks make the rest countable | §7.6, §7.7 |
| G · no middle IR | this plan | all |
| H · concurrency | moves into tasks; holder-owned results; scope exits | §13 |
| I · allocator | the `span` witness is what makes the arena-aware `rt_free` usable by codegen | §7.5, §10.3 |
| J · representation | the representation pass at PIR-L; remainder types; scalar replacement | §6.4, §12.2 |
| K · observability | site identity in the interpreter's ledger; `--leaks`; provenance for every fact | §7.7, §9.4, §14 |

## 19 · The build list, on PIR

The build list lands first, on the AST (decided 2026-11-22). Each item has a PIR form that later
replaces its AST implementation and must reproduce its decisions byte for byte:

| Build list item | On the AST | On PIR |
|---|---|---|
| 2 · move at last use (F1, F14) | a liveness query and slot nulling | `take` at last use (A6), elaboration (§7.3) |
| 3 · owned by its counted holder | a disposition in the engine | `delegate` (§7.6) |
| 5 · a global slot is one owner | the column proof widened to globals | place ordering on the global's chain (§6.3) |
| storage agreement | raise frame sites | `mixed` with the choice of raise or `flag` (§7.5) |
| copies are owned allocations | a fact in the engine | `clone` nodes (A9) |
| extern summary rule | `contracts.psm` | extern signatures (§10.1) |
| 4 · teardown elision | skip `main`'s drops | the *elide at exit* policy (§7.3) |
| 9 · pass-through release, copy-on-escape | not built | `settle`, *materialise* (§7.4–7.5) |

## 20 · Migration

Stage A's decisions are the **plan**, on by default since 0.3 and, since 2026-12-22, with no switch to leave
it out. A later stage's decisions join the plan only when the
whole suite is byte-identical except for measured fixes, each with a fixture. Stage B's emission is
the default since 2026-12-26 for every function lowering covers (§20.6).

| Stage | Scope | Exit criterion | What it retires |
|---|---|---|---|
| **P0** | `src/pir/`: types, the node set, the builder for straight-line code and `branch` in leaf functions, `pir_verify`, `--emit-pir`, a coverage count (`--pir-coverage`: how many functions built) | the dump is a fixpoint across two generations; the verifier accepts every leaf function in `tests/` that sema accepts | nothing |
| **P1** | the interpreter (§14) for P0's subset | every eligible test's output matches; the interpreter's leak list matches `--verify`'s on the ownership probes | nothing; it is the gate for every later stage |
| **P2** | elaboration for P0's functions (A1–A3, A6), stage A plan | the first two §15 probes and `test_273` at 0 leaked; byte-identical elsewhere; the sanitizer gate clean | `irHoistBorrowedTemporaries`, `irFindBorrowedTemporary` for covered functions |
| **P3** | `match`, `and`/`or`, `??`, `expect`; exits for `return` | the `and`/`or` temporary, `test_205` and the binder probes at 0 | `nodeReturnsAliasBeyondBare`, `E_held`/`ret_key` in codegen |
| **P4** | loops; `break`, `continue`, labels; what an assignment replaces (§20.3a) | every loop in `tests/` builds and verifies (**met**) | nothing before P9 (§20.3a) |
| **P5** | places, state chains, view repair (A7, §6, §7.4); **four slices built** (§20.3b) | `test_317`–`321`, `test_388`, `test_389` give the same verdicts or better; delays measured on `graph_churn` peak RSS | `overwritesMark`, `semaRemovalVerdict`, `columnsMark` |
| **P6** | signatures for every function; witnesses; `delegate` | PIR builds every function of the compiler; the IR fixpoint holds with the signatures in the plan; `test_269` at 0 | `chainRetainsAliasOf`, `chainAssignsAliasOf`, `irValueAliasesName` |
| **P7** | AIF's constraints from PIR (`src/aif/pir_emit.psm`); **default since 2026-12-22** | same IR as the AST walk on every program; `tools/aif_differential.py` agrees on every default source (see §20.5) | the AST walk in `src/aif/walk.psm` (kept for refused functions and `--pir=off`) |
| **P8** | the fact engine, one domain at a time | each domain reproduces its AST pass's marks byte for byte before that pass is deleted | `ranges`, `relations`, `nowrap`, `counters`, `contents`, `residues`, `strides`, `reductions`, `tiling`, as each lands |
| **P9** | stage B: PIR-L and emission, node kind by node kind; then lifetime markers, alias scopes, result slots, specialisation, reuse | see §22: the gate for a change that is meant to change the IR | the AST statement emitters, as each node kind moves |
| **P10** | PIR-H in `.plib` (`aif/spec/PIR.md` §1–§5) | a library's bodies and contracts ship and are read back; std is analysed as source | per-triple bitcode sections |

**Before P0:** build item 0 (the sanitizer gate) and the small engine items. They make each stage's
checks trustworthy, and none depends on PIR. **Decided 2026-11-22, unchanged:** move at last use is
built on the AST first (item 2); its probes and fixtures become P2's acceptance tests.

The order puts the interpreter (P1) before any decision is taken from PIR, and AIF and the facts
(P7, P8) before emission (P9), because the leak and range wins come from the analyses and the plan
table, and emission's wins (lifetime markers, alias scopes, result slots) are measured separately.

### 20.1 · Decisions taken at P0 and P0b

| Decision | Where |
|---|---|
| "May be a view" is a least fixed point over the call graph (`pir/summaries.psm`) | §7.2 (A8) |
| A merge of an owned and a borrowed value is `own ?w` | §7.5 |
| `expect` is one checked spine node, not a branch | §4.1 |
| A `may_trap` node is never speculated | §5 |
| A local passed `inout` comes back as an extra call result | §7.2 (A8) |
| Places are keyed by static type and every call clobbers every place; coarse, refined by signatures at P6 | §6.1 |
| PIR is built **after** AIF, so its passes can read the analysis | §17 |
| A view of an inline element resolves at each read (SPEC §8.4); reversed from "pinned to a version" on 2026-11-28 | §14 |

### 20.2 · P2's first slice, as built

The plan moves a field or payload out of a dead local (`take`, A6). A read takes
when all of these hold, and otherwise stays a view:

- the base is a struct or enum this function owns (not a parameter, not `own ?w`), defined in the
  read's region, built here or by a function whose every result is built so (**fresh**), and **never
  passed to a call**: a reference kept behind a raw pointer shows in no mode, and the compiler's own
  AST nodes are held that way;
- neither the base nor a view of it is used after the read, and no view of it was stored earlier;
- the value goes straight to the return, a `push`, a stored element, field or global, or a struct
  literal, on every path; a `String` only to the return, since a stored one is copied;
- the field has a slot: not a plain-data struct stored inside its owner;
- a base built by a literal on the way here is built in a region that encloses the read, and the
  field is not assigned again (a stack literal's temporary has a second owner, a hidden binding,
  which the take empties too);
- the function is the program's own (a library function's code may not be this build's).

In the analysis a taken read is no view of its object and reads through a location of its own; the
flow questions codegen asks of a call result stop at that location (`aifcore/call_results.psm`).
A move at a `let` that is only used later, and a drop anywhere but the remainder, are P3 onwards:
`binder_rewrap_probe` (a binder of a parameter) goes to P6, `binder_return_probe` (a literal copied
into a `String?`, A9) to a slice of its own.

### 20.3 · P3's first slice, as built

The plan also adds drops (`pir/drops.psm`), a `DROP` node the interpreter runs as the end of the object, and codegen releases
only where it released nothing before, asking the analysis the same ownership question it asks of a binding or a temporary.

- **Arm** (A3): a call's owned result on the right of `and`/`or`, consumed by nothing, none of its views leaving the arm. Codegen
  releases it at the end of the arm in the two shapes the statement hoist handles and stops at: an element read off it, and a callee
  that may hand it back.
- **Path** (§4.4): a call's result bound by `let` that some `return` carries out, where every consumer of every name is a return or
  a rename between ports, and no view of it is returned, stored or consumed. Codegen's two name-based guards (`return` of an alias,
  the name bound twice) are answered by PIR; its other guards stand.

Left, by what the analysis answers for the value: a site counted as shared or a result it says is held (most of the compiler's own
disagreements: another holder may exist, which PIR cannot disprove while AST nodes are held by raw pointer), a result with no
allocation site behind it (nothing to release), and a container whose element release is unknown. Also left: a local allocation
returned under another name (the engine's per-name `ret_key`), a field read off a temporary in an arm, and a temporary `Vec` literal
in an arm.

### 20.3a · P4: loops, and what a store replaces (2026-12-04)

P4's build criterion was already met by the loop regions P0–P3 built: at `1252e51` no function of `tests/`
or the compiler is refused for a loop shape, with 0 verifier findings. `ir_loop_drop_floor` stays, as the
guards P2 and P3 name do: `--pir=off` and refused functions use it, and no PIR drop list replaces it before
emission (P9).

What P4 adds is a decision about assignments to locals (`pir/rebind.psm`), read from the loop's carried ports
and the spine after the store:

- **A store ends what it replaces** when the old value and every view of the local's values are unread after the
  store, round loops, and no such view is stored, consumed or carried out of a region. Codegen's name-based guard
  (a later `let` takes the value and an assignment follows) is answered by it; its other guards stand. The
  interpreter ends the object at a `drop store`.
- **A store keeps what it replaces** when a field, element or slice read out of the old value is read after it.
  This is a refusal codegen had no guard for: `let label = node.label; node = other()` released the struct under
  `label` (use-after-free, with or without PIR, found by P4's own decline cases). Where PIR did not look (a
  function it refuses, and `--pir=off`), codegen now releases no value of a local that a view is read out of
  before an assignment (`chainReadsViewOf`, `src/ir/expr.psm`); so `--pir=off` is no longer byte for byte what
  the compiler emitted before PIR for such a function.

Measured against `1252e51`: `tests/test_536` 63 -> 33 leaked blocks under `--verify` (the 33 are its decline
cases), and a `let mut` String handed to a `let` and reassigned in a loop 4 -> 0. No other program of the ledger
moves, and neither the compiler's own IR nor any program's under `--pir=off`.

Left: a reassigned enum whose first value is on the frame and later ones on the heap (P6, witnesses).

### 20.3b · P5: places and view repair, so far (2026-12-05)

**First slice: the delay repair for locals.** A store that cannot end its old value where it stands, and after
which nothing reads that value, another name for it or a view of it once the store's block has been left, ends it
there: codegen puts it in a hidden binding of the block, so the ordinary scope drops release it, and the
interpreter gets a `drop delay` before the block's exit. Declined: a bare `{ }` block (a scope to codegen, no
region to PIR), a block left from a region further in after the store (the drop would need the value passed in),
and a store where another of the value's names is a binding codegen releases. `tests/test_536` releases 59 more
blocks, all it newly allocates, and 2 it leaked; no other program moves.

**Second slice: boxed elements resolve at each read.** A binding of `v[i]` is tracked as an inline view is
(`src/ir/views.psm`), refilled by the boxed element load; `list_set` and `list_swap` count as writes for it, which
they do not for an inline element. The interpreter pins the Vec and index and reads again before a use once the
Vec is written; a view handed to or back from a call keeps its object, as the compiled program does. Sema refuses
`v[j] = held`, so a followed binding cannot put one element in two slots. A followed binding read past the end
stops the program (`tests/test_538`).

| Measure | Result |
|---|---|
| Bindings that changed shape | 84 in the `src/main.psm` build, 5 in the hosted benchmarks (all `for` binders in `graph_churn`), 25 in `tests/` |
| Interpreter view hazards over `tests/` | 29 site pairs in 8 programs before, 13 in 6 after, none of them a struct element |
| Two-generation fixpoint | holds |
| Hosted benchmarks, baseline, new, baseline | geomean 0.994, the baselines 0.998 apart; `graph_churn` within 1%, identical peak RSS |
| Noise floor (one compiler twice) | geomean 1.0002, 90% of 73 workloads within 2.4% |

**Third slice: a counted element is held across a call.** Where the analysis counts an element type, `list_set`
and a removal drop the `Vec`'s count at once, and a parameter had none of its own: a callee that took the element
out of the `Vec` freed what its parameter named, a use-after-free `--verify` cannot see. A call argument that is
such an element (a read, a read through another, a binding of one, or a field held inline in one) now takes a count
before the call (`list_elem_hold`, which asks the `Vec` whether it counts) and lets it go after
(`list_elem_drop`), through a direct call, a function value or a trait object, and for a `spawn`. The count is kept,
and one struct per such call never released, for a `spawn`; where the callee returns the element or may return a view
into what it was passed; and where the analysis says it may keep it: stored in a field, a container or a global, by it
or a function it passes it to (`aif_call_arg_escapes`). The first version let go in that last case and freed the
element under the field, and did not hold a `spawn`'s. This is the backstop the `(Vec, index)` form needs
wherever it cannot be used; it does not change what the parameter reads.

| Measure | Result |
|---|---|
| Calls that take a hold | 13 in the `src/main.psm` build, all of which let go after; none in the hosted benchmarks; the fixtures `test_100`, `test_129`, `test_511`, `test_539`, `test_540` |
| IR of every other program of `tests/` and the hosted benchmarks | identical |
| Two-generation fixpoint | holds |
| Ledger | no program that existed before moves, 0 violations |
| Interpreter | `test_287` is still the one mismatch; `test_539` matches, with 24 view hazards (a parameter keeps its element, which `(handle, index)` removes). `test_540` holds the calls it refuses |

**Fourth slice: a struct parameter that is the Vec and the index.** A parameter that takes the form has two hidden
parameters after the ordinary ones, the Vec and the index, with a null Vec for a value that is no view; it is tracked
as a binding of an element is, so each read after a write goes to the index again. `src/aifcore/param_views.psm`
decides it once for codegen and the interpreter. Because it changes what a program prints, every condition is read off
the checked program and none off the analysis, whose facts differ between `--debug` and release (SPEC 7.1): the first
version used them, and `no_inference` caught `test_539` answering differently.

A parameter takes it when it is a plain borrow of a struct some Vec read answers; its function is reached only by
direct calls (a function value is dispatched by direct calls; a trait object's method, a `spawn` target, an export and
library code are not), returns nothing, a number, a `Bool` or a `Char`, only reads fields of it or passes it to a
function of the program, and reads no field that lives inside the element (an element read again is held by its Vec
alone, and a counted one is freed by the next store); the function or one it calls may store over an element of that
type; and some call passes it a view. Every other parameter keeps the element it was passed, and the third slice's
hold stays at every call.

| Measure | Result |
|---|---|
| `src/main.psm` | of 4,486 struct parameters, 337 are plain borrows of an element type in directly called functions, 247 pass the conditions on the function, 4 of those may see a store over their type, 3 are passed a view (6 call sites), all in `ums`. The one store over a `Vec<UmsTarget>` element in `src/` and `ums/` is the planner filling a project as it is loaded (`ums/builder/build_plan.psm`), so nothing replaces the target these view; they take the form because the summary is by type |
| Hosted benchmarks | no parameter takes the form; IR identical |
| The upper bound: the same with "may store over its type" skipped, which is safe and only costs reads | 115 parameters of the compiler's build (475 call sites) and one of the benchmarks, `churnFragSum` in `graph_churn` (5 sites). Base, forced, base, median of 7: `graph_churn_alloc` retires 2.2% more instructions and `_full` 1.1% more, `_single` and `_transfer` no more; time within 0.8% on all four, the two baselines within 0.9%; same results and peak memory |
| IR of `tests/` and the benchmarks | 428 identical; `src/main.psm`, `test_538`, `test_539`, `test_540` differ |
| Same parameters at release, `--debug` and `--pir=off` | all 432 programs |
| Two-generation fixpoint | holds |
| Ledger | 5,545 blocks, 0 violations; the 5 new are a case added to `test_539` |
| Interpreter | `test_287` is still the one mismatch; view hazards over `tests/` fall from 37 site pairs to 22, in the same 7 programs |
| Compile cost, the compiler building itself | +0.7% instructions, +31 MiB (+1.5%) peak footprint, left for the compile-cost step (§20.5) |

**Not built: the delay repair for displaced elements (measured 2026-12-05).** §7.4 delays a displaced element's
drop past the last view of it, for views that stay in one function. Every `v[i] = x` of an owning value was
classified by what `src/ir/overwrites.psm` says of it, with a temporary trace, one store per function and line:

| Why the store releases at once or parks | Compiler (`src/main.psm`) | Hosted benchmarks | `tests/` |
|---|---|---|---|
| releases at once already | 1 | 2 | 19 |
| parks: the container is a global, or reached through a parameter or `self` | 34 | 0 | 39 |
| parks: a view of an element leaves the function's bindings | 8 | 0 | 9 |
| parks: the `Vec`, or the struct holding it, was not made fresh here | 2 | 0 | 9 |
| parks: a view is still live at the store, and nothing else is in the way | 0 | 0 | 3 |
| total | 45 | 2 | 79 |

The last parking row is the delay's whole reach: three stores in `tests/` (`test_317` lines 73 and 86, `test_411`
line 126). In each the live view is a binding of a struct element, which since the second slice reads the index
again, so the store could release at once with no delay at all; that needs the overwrite proof to agree with what
codegen follows (`viewsDeclNeeds`, and a binding that may also hold a plain value does not), and was not done for
three test stores. The other parks are about views that can live in another function. Not every store of the global-or-parameter
row parks in the binary: a closed column (`src/ir/columns.psm`) releases some, which this count did not subtract.
Field stores were not measured.

**Fifth slice: a part of an element, and an element read through a slice.** A struct held inside a boxed element
(`v[i].pos`, `e.pos` of a binding) is part of the element, and `s[i]` of a slice is an element, so a binding of either
is the Vec and the index too, with the offset an inline element's field already had. Both kept an address before,
which a store over the index freed where the type is counted: a use-after-free at `1252e51` and under `--pir=off`,
in a `let`, a `for` over a Vec or a slice, and a call passed such a binding (which took no hold, because the binding's
type is not the element's; it now asks the Vec at run time). A binding holding such a part is passed without its Vec,
asked by its offset. A binding that is assigned and may hold a part can take one from a Vec that stores inline and
one that stores boxed, which the analysis decides and so differs with `--debug`: it is read through `list_get_inline`,
which answers for both, and is not passed with a Vec. The interpreter follows a part where the field's struct is plain
data whatever the analysis counts, as codegen lays it out. Both of those last two were found by probes after the
fixtures passed. A slice element passed to a call is the view wherever `v[i]` would be.

| Measure (2026-12-05) | Result |
|---|---|
| Bindings of these shapes before the change | none in the `src/main.psm` build, the hosted benchmarks or `tests/` |
| IR of `tests/`, the probes and the hosted benchmarks, at release, `--debug` and `--pir=off` | only `test_541` and `test_542` move (new) |
| IR of the compiler, built by the compiler before and after | identical but for the toolchain's path |
| Two-generation fixpoint | holds |
| AddressSanitizer, release and `--pir=off` | every probe of these shapes clean; `test_541`, `test_542` clean, the first added to `tools/sanitizer_smoke.py` |
| Interpreter | matches on both fixtures and on the probes; `test_287` is still the one mismatch; view hazards over `tests/` are 26 site pairs in 8 programs, 4 of them new with `test_541` |
| Leak ledger | no program that existed before moves, 0 violations, plan and off. 5,555 -> 5,789 blocks, the new ones all `test_541`'s: counted elements never release their fields, nor a global its old value. Each call hold lets go: a probe of one leaks what a plain store does |
| Compile cost, the compiler building itself, median of 5 | +0.12% instructions, +0.08% peak footprint |
| `prismio suite full` | 987 of 987 |

**Measured and not built (2026-12-05).** Bindings the compiler could be asked to follow or delay, counted by a trace
in a scratch build:

| Shape | Compiler | `tests/` | Hosted benchmarks | Why left |
|---|---:|---:|---:|---|
| a `String`, `Vec` or struct a boxed element points to | 3 (1 counted type) | 3 | 0 | an object of its own, not part of the element. Safe: the element is parked, or counted and never releasing its fields. The delay would only turn that into a release, and the displaced-element count below found no store that waits on it |
| a `String` element (`let s = names[i]`) | 178 | 27 | 7 | safe, parked; following the index would change what this much code reads |
| an element held inline, passed to a call as a copy: whole elements / fields | 0 / 0 | 5 sites and 1 in `std` / 6 | 0 / 0 | the copy differs from the view only if the element is written after it crossed |

**Left in P5:**

- the releases for the counts §20.3c takes (P6, `delegate`);
- what a boxed element points to, and `String` element views (measured above). Both lean on a leak: a counted element
  that released its fields would free them under such a binding, so that fix needs the delay repair (§7.4) first. The
  delay would also turn P4's "keep" from a leak into a drop;
- an inline element across a call (measured above);
- the parameters the fourth slice leaves: those of a function that stores, returns or may hand back part of them;
- the exit criterion of §20's table. The AST passes it names (`overwritesMark`, `semaRemovalVerdict`,
  `columnsMark`) are all still there.

### 20.3c · P6, first slice: a store of a counted element takes a count (2026-12-05)

Found by P6's reproducer table, and worse than what was on file: a struct field's release gives back a count that no
store ever took. `return Box { item: v[0] }`, an enum payload built the same way, or `box.item = v[0]`, and `v[0]`
was freed when the `Box` died, with nothing stored over the index; at `1252e51` and under `--pir=off` too. A global
and a function's result took none either, and freed the element under them once the index was stored over.

An element read out of a counted `Vec`, or a binding of one, that is put into a struct or enum field, a module-level
value or a result now takes a count from its Vec (`irGenerateStoredValue`, the third slice's hold with no matching
drop); either side of a `??` stored that way does too. A binding put into a literal or returned is tracked for it, where the type is counted. The interpreter needs
nothing: it keeps the object.

| Measure (2026-12-05) | Result |
|---|---|
| Reproducers under AddressSanitizer, release and `--pir=off`: element into a field literal, a field assignment, an enum payload, a module-level value, a result (direct, through a parameter, through a binding), and chosen by `??`, `if` or `match` | use-after-free before, clean after, at release, `--pir=off` and `--debug`. A `Vec<N?>` is not covered: its elements are no element views at all (`docs/KNOWN_ISSUES.md`) |
| Still use-after-free, and no element hold: a field pushed into a `Vec`; a field of an element copied into a global; a field moved out of an element view | unchanged (a field given two owners; §7.6, and a language decision for the third) |
| IR of `tests/` and the hosted benchmarks | only the new `test_543` has these shapes |
| The compiler's own build | 4 more holds (`testingCase`, `UmsParser.current` and `.next`, `UmsWorkspace.target`), each a returned element, never released |
| IR of `tests/` and the benchmarks at `--pir=off` and `--debug` | only `test_543`, which is new |
| Interpreter, AIF oracle, sanitizer gate | `test_287` still the one mismatch; 24 of 24 sources agree, plan and off; 49 programs clean, plan and off |
| Leak ledger | 5,789 -> 5,877 blocks, all `test_543`'s; 0 violations, plan and off |
| Two-generation fixpoint, `prismio suite full` | holds; 988 of 988 |

The new trigger in `viewsDeclNeeds` reads the analysis (is the type counted), which the rule for anything a program
prints forbids. It cannot change what one prints: it only tracks a binding that no hazard separates from its reads,
so each re-read answers the address it would have kept. A global store of an element makes its type counted, and a
returned element is released by no caller (100 calls leave one block). Compiling the compiler: instructions and peak
memory unchanged (median of 5).

What it costs is a release the next slice has to place: the count is never given back where the holder releases
nothing (`docs/KNOWN_ISSUES.md`).

**A field read into a second holder pins it** (second slice, 2026-12-05). `shared.push(b.node)` then
`shared.clear()` freed the struct `b.node` still named, and so did the same read put into a field, a module-level value
or a result. `irCountedFieldRead` (`ir/expr.psm`) finds a read of a field that is released with `rc_release`, put into
one of those, or passed to a call that may keep or return it, and codegen pins the value (`rc_pin`). A field PIR moves
out of a dead value hands its own count over and is left alone.

Counting it instead was built first and rejected on measurement. At zero `rc_release` does nothing, and that is all
that keeps a holder that never took a count safe, so any count taken makes every such release real: a parameter stored
into two literals, a callee storing its argument called twice, and a binding of a field stored twice were safe at
`c95e063` and freed under their owner with two counts taken per store. A pin only ever removes frees.

| Measure (2026-12-05) | Result |
|---|---|
| 95 probes (a field into a `Vec` by push, store and insert; into a local, global, parameter or field `Vec`; a field, global or result; through calls, closures and methods) under AddressSanitizer at release, `--pir=off` and `--debug` | every one that builds is clean, except the open shapes below |
| IR of `tests/` and the hosted benchmarks against `c95e063` | only the new `test_544` |
| The compiler's own build | no such read: no retain or pin in its IR |
| Leak ledger | 5,891 -> 6,025 blocks at release, 9,997 -> 10,131 at `--pir=off`, all `test_544`'s; 0 violations |
| Interpreter, AIF oracle, sanitizer gate | `test_287` still the one mismatch; 24 of 24 sources agree; 50 programs clean, plan and off |
| Two-generation fixpoint, `prismio suite full` | holds; 989 of 989 |
| Compiling the compiler | 83.57G -> 83.63G instructions (+0.08%), peak memory unchanged (median of 5, both compilers on the `c95e063` sources) |

Still freed under a holder: an element, or a binding of a field, stored again by holders that took nothing, and a
field read that reaches a result through a binding or the value of an `if` or `match` (`docs/KNOWN_ISSUES.md`; all
of these also at `1252e51`); a `String` field copied into a global; a field moved out of an element view; a `Vec<N?>`.
A direct read, either side of a `??`, and an optional or enum field are pinned.

**Third slice (2026-12-07).**

- A `String` something else owns, put into a module-level value, is copied at the store (`irDetachedString`,
  `str_detach`): a field, an element, a borrowed parameter or a binding of one. The compiler's build has 4 such
  stores. One chosen by `??`, `if` or `match`, or handed back by a call, is not seen.
- A counted element of a `Vec<N?>` is held by whoever keeps it. SPEC §8.4 would have it follow the index like any
  element reference; that is not built.
- Coverage of the compiler's build is complete, 5,500 of 5,500 (`7a5adf6`). Its 11 refusals were never indirect
  calls: sema rewrites a call of a function value into `call(value, ...)`, whose generated body PIR builds like any
  other, and the builder took a method named like a local for one. The "unplanned" support first built for them
  (`a01c218`) is removed. The compiler's emitted code is identical function for function.

| Measure (2026-12-07, against `7981c4a`) | Result |
|---|---|
| 151 probes under AddressSanitizer at release, `--pir=off` and `--debug` | 14 that read freed memory are clean; 3 still do (two open shapes above and the moved field); none newly fails |
| IR of `tests/` and the hosted benchmarks | only `test_545` and `test_546` (at `--debug`, only `test_545`) |
| Leak ledger, plan and off | only those two move; 0 violations |
| Interpreter, AIF oracle, sanitizer gate | `test_287` still the one mismatch; 24 of 24 agree; clean at plan, off and debug |
| Two-generation fixpoint, `prismio gate` | holds; 1010 of 1010 |
| Compiling `7981c4a` | 83.76 G -> 83.72 G instructions; plan against `--pir=off`: +8.0% instructions, +15.5% peak |

### 20.4 · What 0.3 measured

When this was measured (2026-11-28), PIR was P0–P3: the builder and verifier, the interpreter (`--pir-run`) with its differential
(`tools/pir_differential.py`), the sanitizer gate, and the plan: `take` at last use and exit-edge
drops, applied by default. The maintainer decided on 2026-11-28 to ship it on and accept its compile
cost, above the +5% bar set for it: PIR is a stage of the compiler like the AST and LLVM IR, not an
optional check. Under `--pir=off` the emitted program is what it was without PIR; the benchmark IR
and the compiler's own are byte-identical with the plan off and on.

| Measure | Before PIR (`c6d7432`) | 0.3 |
|---|---:|---:|
| `tests/` + the PIR probes, leaked blocks under `--verify` | 3,635 (with the 0.3 fixtures) | **785** with the plan, 0 violations ¹ |
| `field_out_of_dying_struct` / `test_273` / `test_205` / `test_399` | 900 / 300 / 10 / 1,640 | 0 / 0 / 0 / 0 (plan) |
| PIR coverage of `src/main.psm` | — | 4,373 / 4,383 functions; std 985 / 985 |
| Interpreter differential over `tests/` | — | 329 / 330 (`test_287`, known) |
| Compile cost of `src/main.psm`, plan against `--pir=off` ² | — | +11.7% wall, **+8.7% instructions**, +16.2% peak RSS |

¹ Without `test_406` and `test_407`, the fixtures of the drops themselves, and before the safety fixes
below. On the tree that turned the plan on: 942 with the plan and 4,942 under `--pir=off`, 0
violations in both; the 942 is the 785, `test_407`'s 146 (shapes the plan must decline) and 11 from
fixtures the safety fixes added or changed (`test_411`, `test_414`, `test_415`, `test_53`). In
`tests/` and `benchmarks/hosted/prismio/` the plan moves the IR of five programs, all its fixtures:
`test_205`, `test_273`, `test_399`, `test_406`, `test_407`.

² `build src/main.psm -o x.ll`, median of 5, 2026-11-28: 2.97 s against 2.66 s, 62.90 G against
57.87 G instructions, 1,707 MiB against 1,470 MiB.

Bugs PIR surfaced, each reproduced outside PIR and fixed in 0.3:

| Bug | Found by | Fixed in |
|---|---|---|
| A view of a plain-struct `Vec` element dangled after the Vec grew (use-after-free in safe code, invisible to `--verify`) | the aliasing probes for P0's `inout` model | `8563989` (SPEC §8.4: Vec and index, resolved at each read) |
| Division by zero gave 0, `Int.MIN / -1` trapped, shifts by the width or more were undefined | the interpreter having to pick a meaning | `d62db5d`, `28e840c` |
| `as F32` in `src/` broke the bootstrap link | interpreter work | `bd44f5f` |
| The AIF oracle lagged the engine (T2 against T3 on one factory site) | the AIF differential failing on PIR's code | `e42f134` (the oracle was wrong) |
| A value handed back by a pass-through function and stored twice was freed twice | checking the engine's rule while settling the drift | `ddf2ed1` |
| A plain struct moved out of a field or payload had two owners (wrong values, bad frees) | P3's check of the view rules | `33e421c` (P4116; `Copy` types are copied) |

The leak ledger is `python3 docs/pir_impact/audit.py --compiler <c> --out <file>.json`, over
`tests/` and `docs/pir_impact/probes/`.

### 20.5 · Continuing: where to start

#### Handoff checklist (updated 2026-12-22)

**Done:**
- [x] **P6 complete (default on):** `PirOp.SETTLE` (`src/pir/settle.psm`), mixed frame/heap storage agreement (`irRaisedFrameSites`), signature-driven `pir.parts` (`src/pir/parts.psm`, with conservative fallback to `chainLetsPartLeave`), `PirOp.DELEGATE` (`src/pir/delegate.psm`), and `run_pir_p6_test` in `tests/harness/pir.py`.
- [x] **P7, the default.** The plan's `PirProgram` is handed to the analysis (`pirAifBuild`), so PIR is
  built once. `--pir=off` and the walk are gone (2026-12-22); `src/aif/rules.psm` keeps what the two shared. See
  "P7 as made the default" below.

**Next up (start here):**
- [ ] **P8 — Fact engine on PIR:** migrate one domain at a time (`ranges`, `relations`, `nowrap`, `counters`, `contents`, `residues`, `strides`, `reductions`, `tiling`), matching each AST pass's marks byte-for-byte before deleting it.
- [ ] **Compile-cost cut:** bring default compile instructions under +5% over the 0.3 build without PIR, +10% when last measured (see item 5 below).
- [ ] **P9 / P10:** PIR-L emission and PIR-H in `.plib`.

**Reminder / guardrails for next turn:**
- Known pre-existing mismatch: `tests/test_287_multi_statement_fill.psm` in `tools/pir_differential.py`.
- Do **not** overwrite `.prismio/build/release/prismio` or modify `runtime/lang_runtime.c` C ABI without approval.
- Keep `PRISMIO_INTERNAL_HOSTED=1` for self-hosted builds; bootstrap test compilers into `build/` via `python3 tools/bootstrap.py`.
- Refresh `graphify-out/` via `graphify update .` after code changes.

### What 0.3 ships (2026-12-08)

This replaces the decision of 2026-12-04 that P4–P8 ship with 0.3. The rule: what is on by default, gated and has
fixtures is in; the rest is 0.4.

| In 0.3 | Planned for 0.4 |
|---|---|
| P0–P3: builder, verifier, interpreter, `take` at last use, exit-edge and arm drops | The rest of P5: delaying a displaced element or field, *materialise* as a node |
| P4: loops, and what a reassigned local replaces | The rest of P6: `settle`, witnesses, parked stores, `delegate`, a reader for the signatures, retiring the AST helpers |
| P5, five slices: places and element view repair | P7: AIF's constraints from PIR (default 2026-12-22) |
| P6, counted holders (§20.3c) | P8: the fact engine |
| P6 signatures, printed by `--pir-coverage`; no build reads them | Compile cost under +5% instructions |

P9 (emission) and P10 (distribution) come after those. The P6 exit criteria in §20's table, one by one: PIR builds
every function of the compiler (**met**, 5,820 of 5,820 on 2026-12-19); the IR fixpoint holds with signatures in the plan (**met** on 2026-12-19, `settle` reads `pirSignaturesOf`); `test_269` at 0 (**not met**, 7 — down from 9).

Measured for 0.3 on 2026-12-08:

| Measure | |
|---|---|
| `tests/` + the PIR probes, leaked blocks under `--verify` | 9,249 with the plan, 13,355 under `--pir=off`, 0 violations in both ¹ |
| Compile cost of `src/main.psm`, plan against `--pir=off`, median of 5 | +7.9% instructions (86.52 G / 80.17 G), +15.4% peak (2,212 / 1,917 MiB), +13.0% wall (4.09 / 3.62 s) |
| `--pir-coverage` on `src/main.psm` | 11,584 allocations, PIR would drop 6,310; released today 1,154, not released 5,156 |

¹ 6,262 on 2026-12-07; almost all of the difference is `test_560` (2,820) and `test_559` (250), added since, which pin
shapes that now leak where they read freed memory.

### Order of work for 0.4

Work goes on `main`, one writer at a time, and a stage's numbers are checked rather than taken from its report: the
ledger (`audit.py`, plan off and on), the interpreter differential, the AIF differential, the sanitizer gate,
`prismio verify`, and the benchmark IR. One thing to try with P6: ask "did a part of this value leave it" once, as a
dataflow over PIR, in place of codegen's AST walk (`chainLetsPartLeave`).

In order:

1. **The rest of P5** (§20.3b): parts of an element and slice elements are built (fifth slice). What a boxed element
   points to, `String` element views and inline elements across calls are safe today and were measured, not built; the
   delay repair on the first comes with the fix that lets a counted element release its fields. A global
   `Vec` element held across a growth was unsound for a second reason, fixed in the analysis on 2026-12-03: a
   module-level `let` had a location per function, so a push in one never reached the Vec another assigned. P7's
   constraints from PIR have to keep one location per global (`aifNameKey` in `src/aif/walk.psm`).
2. **P6, signatures, witnesses and `delegate`.** It owns the stores into a global's `Vec`, or one reached through a
   parameter, that park (§20.3b: 34 of the compiler's 45 element stores), which need to know what callers still
   view. It owns counting every holder: a struct field's store takes no count while its release gives one back
   (§20.3c). The use-after-free from that is closed since 2026-12-08: storing a borrowed value is refused (`P4134`), and
   a value a part of which leaves it is not released (`chainLetsPartLeave`); what is left is the leak. It unblocks the probes `factory_shared_once` and
   `mixed_frame_heap_binding`, `test_269`, `test_58`, `binder_rewrap_probe`, and the takes P2 refused
   because the base is passed to a call (a signature can say the call does not retain it). It is also
   what lets the compiler's own code take part: of the 6,069 allocations PIR would drop in `src/main.psm`'s build,
   today's code does not release 4,973 (4,968 in the program; 2026-12-05), mostly because the analysis says another
   holder may exist, which PIR cannot disprove while AST nodes are held by raw pointer.

   **Measured before designing the signatures (2026-12-07, `be248ee`).** Of the 5,092 allocations of the compiler's
   own functions that PIR would drop and nothing releases, by the analysis's answer for each:

   | Allocations | Why not released | Could a signature change it? |
   |---:|---|---|
   | 3,445 | the site is tier 3, counted as shared | no: the tier is the analysis's, and joins every caller (SPEC, context) |
   | 1,333 | held: reaches a holder after being bound or passed | in part, not yet separated |
   | 192 | no allocation site (an opaque result) | no |
   | 90 | no call record (`ir_get_temp_name`, `list_new`, `compiler_plib_*`) | no |
   | 25 | the callee's result has another holder | no |
   | 7 | struct literal, or no disposition | no |

   Takes declined with "may be held somewhere else (not built fresh, or passed to a call)": 7 in the compiler, none in
   `tests/`, the probes or the hosted benchmarks. So signatures as written in §10.1 reach little; what holds the
   releases back is the analysis's precision, mostly its tier.
3. **P7, AIF on PIR** (`src/aif/pir_emit.psm`, default since 2026-12-22). Covers every PIR op and keeps one
   location per global (`aifNameKey`); falls back to `aifBuildFunction` for refused functions. `src/aif/walk.psm`
   stays for those and for `--pir=off`.

   **Coverage (2026-12-22).** PIR now builds `dyn make` (a view of its value), `dyn call` (a call of the dispatcher
   that may write anything and view any argument), `region` (a block to PIR; the emitter opens the arena's scope for
   the nodes written in it), untyped struct literals (closure captures), `match` against a value that is not a
   constant, and `let _` of a call that answers nothing. Reports are unchanged; `test_536` releases four more
   blocks. `spawn`, `join`, `scope { }`, `async fn`,
   the address of a place, an argument passed `inout` and named again, and `DataView` rows are built as *facts only*:
   the analysis reads the graph, but the plan, verifier and signatures treat the function as refused, so its release
   behaviour is what it was. No program in `tests/` or the hosted benchmarks that compiles has a function PIR
   refuses, so there the AST walk now runs only under `--pir=off`. Making release plans for the facts-only functions is its
   own piece of work.

   **Plans for three of them (2026-12-22).** The address of a place, an `inout` argument named again and `DataView`
   rows have release plans now. No program of `tests/` or the benchmarks changed its IR; a probe taking the address
   of a field went from 15 leaked blocks to none. Two shapes read freed memory with and without the plan, a pointer
   into a local read after the local was assigned again (a struct and a `Vec`), so codegen keeps what such a local
   held (`test_607`).

   **And the rest (2026-12-22).** `spawn`, `join`, `scope { }` and `async fn` have plans, so no function is built
   as facts only and that mode is gone. Only `test_69` changed its IR (a joined struct is released). What a task or a
   future holds is released by nobody unless the task is known to be joined first: the analysis takes it to
   have escaped (`test_608`). Joins it knows: of a local task on every path (`if` and `match` headers count, the
   right of `and`, `or`, `??` no longer does, which had freed memory in use), and now a `spawn` directly in a
   `scope` (`test_609`). The AST fallback in `irOwningAccumulator` is gone: a body with no plan releases
   nothing there.

   **P7 as made the default.** The bar was the same LLVM IR as the walk on every program of `tests/` (positive),
   `benchmarks/hosted/prismio/`, the PIR probes and `src/main.psm`, and the same `aif --manifest` report on every one of them, site numbers included (a literal is
   numbered before the sites inside it, `aif_site_precede`; the solver's round count may differ). The opt-in numbers of 2026-12-19 (ledger parity,
   42/48 differential) had passed with these still wrong, so parity is read in the IR:
   - **Three faults that free or lose too much.** `??` was modelled as a bare branch, so the left operand was released while the result
     held it (`test_602`); a `Slice` parameter had no value, so a struct stored through it was put in the callee's
     frame (`test_603`). A `??` whose branch also merged a local (`work.pop() ?? 0`) took the local for the
     branch's value, leaving the real result untracked: a merge carries the locals first and the value last.
   - **Release and placement differences**, each a rule of the walk the emitter lacked: a use of a parameter reads
     its binding, not its parameter key; what a call writes back through `inout`, and the version a branch or loop
     leaves, do not extend a lifetime again; an element bound by `let x = list_get(..)` is a traversal, a `while`
     condition is outside its loop, and only source field accesses count in the layout profile.
   - **One imprecision copied from the walk:** a payload pattern (`Ok(x) =>`) is recorded as an opaque call, which
     keeps a caller's region from serving a call around it. Removing it from both is a separate change, with its own
     measurements: without it, `test_498` and `test_dsl_calls` place closures in the caller's arena.

   **Cost of the flip** (2026-12-22, `build src/main.psm` to LLVM IR, median of 3): 140.55 G instructions with the
   walk, 144.07 G reading PIR (+2.5%), peak 2,604 to 2,618 MB. `--pir=off` is 131.00 G, so the default is now
   +10.0% over it; item 5 is further off, and `pirAifBuildStmtIndex` (a fresh index per region) is the first place
   to look, unmeasured.

   **`.plib` and bracketing.** Without `expect`'s opacity, the opt-in emitter once bracketed precompiled
   `Rng.seeded`. Probed on 2026-12-22: precompiled code allocates through `rt_alloc`, which honours the caller's
   arena hint, and the ledger shows no violation; the two paths behave alike. No guard was added.
4. **P8, the fact engine**, and **P9, emission from PIR**: in progress together since 2026-12-24, first on a
   branch behind `--pir-emit` and the default since 2026-12-26 (§20.6). The byte-for-byte bar below was replaced for
   both: the change is measured against the walk, `--no-pir-emit` (§20.6, how it is checked).
5. **Compile cost, last:** bring the default under +5% compile instructions over `--pir=off` (+7.9% on
   2026-12-08). It shipped at +8.7% (§20.4). A measured change, gated like any codegen change. In 0.3's profile the PIR build alone (138 ms) was
   over budget, so tuning the passes cannot do it; build PIR for fewer functions:
   - pick candidates from the AST (a field read of a local built here, a `let` of a call that a
     `return` may carry, a call on the right of `and`/`or`, and since P4 and P5 an assignment to a local) and build
     only those; "may answer a view" then becomes a summary computed over the call graph from sema, which also
     removes the view fixed point (71 ms);
   - verify only the functions the plan changed (22 ms);
   - free the PIR program before AIF and codegen (+235 MiB, probably most of the unattributed 65 ms);
   - if that is not enough, build callees first so no caller is rebuilt.

   P6 onwards reads signatures for every function, so the candidate list has to be drawn again from what the stages
   before this one ended up needing.

   **Re-measured 2026-12-24.** `--pir=off` is gone, so the 5% budget has nothing to be read against, and the candidate
   list above cannot be built: the analysis reads every function from its graph. A sample of the compiler building
   itself (with frame pointers) puts `pirMakePlan` at 9% of samples (building the graphs 8%) and writing the
   analysis marks, which replaced the AST walk, at 2%. The "may answer a view" fixed point rebuilt 1,834 functions
   of 6,128 in 8 rounds (1,329 distinct) and 214 changed their own answer. A caller whose result cannot view anything
   (1,040 of the rebuilds, 782 functions) is now built again once, after the set settles, and signatures are computed
   again only when a call settled: 1.1% fewer instructions for the whole build between them. The rest of PIR's own
   time is spread thinly, with no single hot spot.

   Outside PIR, the largest block was the analysis solver (26% of samples), which applied every constraint in
   every round. It now applies one again only when a key it reads or an owner's fact has grown since that
   constraint last ran (`src/aifcore/solver.psm`): 24% fewer instructions for the whole build. A figure first
   recorded here, that 72% of set reads were of unchanged sets, was wrong: it compared reads through shared
   scratch sets, not one rule's read with its last one.

Both faults found by re-running KNOWN_ISSUES on 2026-12-05 are closed: a `Result` payload released twice no longer
reproduces (`tests/test_561_payload_into_outer_name.psm`), and moving a field out of a `Vec` element is refused
(`P4140`, 2026-12-08). The refusal is narrower than the full Rust rule below: fields of elements only, 0 shipped sites.
Open, for a reader of the signatures in 0.4: the same field handed back by a function.

Decided in 0.3 and not to be reopened without a measurement:

- An element view is the Vec and an index, resolved at each read (SPEC §8.4); reversed from "keeps the
  element it read" on 2026-11-28.
- Integer edges: `/ 0` and `% 0` fail at run time (a literal zero is a compile error); `MIN / -1` is
  `MIN` and `MIN % -1` is 0; a shift amount is taken modulo the width.
- Moving out of a borrow is refused only for a plain struct going into longer-lived storage (P4116).
  Rust's full rule (every non-`Copy` move out of a borrow) was measured at 188 places in `src/`, `std/`
  and `ums/`, 56 in `tests/` and 5 website examples, and deferred; revisit it with P6's signatures,
  which can say which of those are a view handed back rather than a move.
- The narrower rule for P6 (a borrowed parameter, or a field of one, stored: P6's alternative to `delegate`) was
  swept 2026-12-07 and not landed: 16 shipped lines, among them structs that hold a caller's accumulator
  (`ums`), which neither `sink` nor a clone expresses. Landed 2026-12-08 as `P4134`, after `borrow` fields gave those
  sites a spelling (`docs/BORROW_FIELDS_PLAN.md`).
- `settle` (§10.1a), measured 2026-12-07: `src/` has 3 functions that answer only whole parameters, one of them with
  two to choose from, and `std`, `ums`, the hosted benchmarks and the website examples none. Of `test_269`'s 9
  leaks it would reach the losers of three shapes; the winners of the loop and outer shapes need the binding to own
  its result, and the pushed shape's loser is a counted site, which only P7 can change.
- Leaks left by 0.3's drops, by what the analysis answers: a site counted as shared or a result it
  says is held (another holder may exist), a result with no allocation site, a container whose
  element release is unknown, a local allocation returned under another name, and a field read off a
  temporary or a `Vec` literal in an arm.

### 20.6 · P8 and P9: emitting from PIR (2026-12-25)

**Since 2026-12-26 this is the default**, in file and project builds alike: every function `src/pir/lower*.psm`
covers is emitted from its graph and the rest by the statements' walk, one function at a time. `--no-pir-emit` gives
the walk for everything (a project build has no switch), and `--pir-coverage` says why each refused function was.

| | Lowered | Refused |
|---|---:|---:|
| `src/main.psm` | 6,675 | 15 |
| `tests/`, the hosted benchmarks and the probes (632 programs; two that need their own flags are not counted) | 16,167 | 137, of 57 kinds |

The other bodies, counted for the first time at the same commit (2026-12-26). A program that does not build alone is not
counted:

| | Lowered | Refused |
|---|---:|---:|
| the same programs under `-g` | 16,168 | 136 |
| the same, with `std` compiled from source | 16,167 | 137 |
| the same, for `x86_64-unknown-linux-gnu` (634 programs) | 16,172 | 137 |
| the five freestanding benchmarks, AArch64 Linux | 71 | 4 (a loop's local of type `[U32; 2048]`) |
| `data_placement_probe`, `module_asm_probe`, AArch64 Linux | 3 | 0 |
| project and harness fixture files (29 of 39 build alone) | 439 | 0 |

Sources written inline in the harness have not been counted. Each function reports only its first refusal.

**Then 193 to 137.** A number read out of a temporary list releases it (a lent element does not: releasing there was a
use-after-free); an array literal's elements and a trait object's value are taken over where they are written; an
element assigned into a local is read by the assignment; nested array rows and temporary arrays; a `dyn` call handed an
owned local; a `sink` parameter's payload `match`; a push that takes a temporary optional reference; a struct a
constructor just returned is nobody else's to write; a number array stays under its name.

**Lifted since (2026-12-26): 295 to 193.** A field moved out by a take, and the drop of what it left; a returned value two
names hold (lowering releases every binding, emission skips the slot `returnKeptSlot` names, and `irPirCheckReleases`
still checks the exit); array and view results and array-returning calls; a returned element; a `none` a declaration
writes; a settle; a replaced value released when its block ends (its `replaced.` binding is one the walk declares on its
own account); a payload moved into a binder; a computed `assert` message where names are kept; a `DataView` parameter and
`data_len`; a literal read through a field; what a `for` walks; an array copy; a view the next step takes or returns; an
optional element read where it lies; a sized array as a struct field.

**Earlier the same day: 515 to 295.** The builtins that only evaluate their arguments (the system call, inline
assembly, a raw store, the atomics, `list_insert` of a number, `list_shrink_to_fit`, `drop`); a counted element a push
or an element store takes, read by that emitter; a field read or written through a `Ptr<T>`; a `let` of a view, which the walk declares; an owned local declared
as `none`; an array or collection read after an `inout` parameter wrote it; a literal pushed or stored into an inline
`Vec` with computed number fields; a struct a call made, pushed inline; a wrap nothing writes; an
element of a temporary list; a `Vec` of number optionals; `list_insert` of what a push would take; a counted element
under a subscript a call made.

**Still refused, and what each needs.** The largest:

| Refused | Needs |
|---|---|
| `&` on a local (18) | the graph has no notion of a local in memory: `&x` is built as a read of `x`. It has to version the local across every write through a pointer, and every fact source has to leave it alone, before the refusal can go |
| a counted element the walk reads again (18), an element view (7) | the walk's emitter runs the source a second time. The index has to run once and the element stay alive if the callee replaces it |
| a field computed after a copied struct (9), a nested literal with one (4) | the copy as a step at its source position, and the walk's literal told not to copy again |
| an owned call result nothing releases (6) | a String, struct or Vec lent out of a temporary list: the list has to live as long as what takes the element |
| a field of a pointer's struct (4), a borrowed argument (4), assignments and declarations of views (4), optionals made by `??` or parsing, stores of literals into slices, `DataView` elements and `soa`, `join` handles, frame struct fields | each its own rule |

A literal that reads the pushed Vec's length stays refused too: the walk reads it after the push took its slot
(`KNOWN_ISSUES.md`). None of these was lowered by calling the walk's statement traversal under another name.

**How it works.**

- Lowering turns a graph into flat steps (`PirLowOp`, `src/pir/plan.psm`), which `src/ir/pir_body.psm` runs. It
  happens inside `generateModule`, after borrowed temporaries are given their bindings, so it reads what codegen will
  emit.
- A step may *hand over* a computed value (`src/ir/handed.psm`): the walk's emitter for a call, a store or a literal
  then finds its operand already made. That is how most forms are covered without a second emitter.
- `pirHolds` is the one place that says which types a value may have in each position, and `pirIsOwnedType` which of
  them are owed a release.
- A function that owns memory, or reads a collection in a loop, keeps its source scopes and names. Its `let`s are
  declared by the walk's own code, each exit has explicit releases, and `irPirCheckReleases` fails the build when they
  are not exactly the scope's drop list.
- In such a function the walk emits each loop (guards, versions, kept lists) and takes every copy's body from PIR's
  steps.
- `region`, `scope`, placed arenas and unchecked blocks have no node in the graph. `src/pir/lower_regions.psm`
  rebuilds them from the source; a region node in PIR-H would remove that.

- One `PirLowering` and one `PirEmission` serve every function, emptied between them. A new field needs a line in
  `pirLoweringStart` or `pirEmissionReset`; one left out keeps the last function's state.
- A global or a field is *lent* (`PirHeldAs.LENT`): read where it lies, released by nobody, and taken by no store.
- A second name (`let b = a`) is the walk's own declaration. Lowering releases every binding in scope but the one a
  `return` hands out, and refuses a returned value that two names hold.
- Every build mode emits from PIR. Under `-g` a function is lowered with its names or not at all,
  and `src/ir/pir_debug.psm` gives each step the line of the statement it is written in.

**P8.** Interval facts are computed over the steps, not the graph (`src/pir/facts_ranges.psm`): steps are what is
emitted, in order. The transfer rules are in `src/pir/facts_rules.psm`, shared with `nowrap`, and
`tests/probes/facts_rules_check.psm` checks each one exhaustively over small intervals. A named local has a cell of
the state (`src/pir/facts_locals.psm`), and the condition and bounds of a loop the walk emits are read from syntax.

**The facts are PIR's own (2026-12-26).** A function emitted from PIR takes no mark from the walk: `nowrap`'s marking
pass runs only for the refused functions. It still asks the walk for three things, which seed its facts: what every
caller passes, what every call answers, and, where the function declares integer arrays, what `src/ir/contents.psm`
bounds each one's elements to (`nowrapArrayBounds`).
What made that possible:

- `src/pir/facts_contents.psm`: what a local list or array holds and how long it is, two cells of the state. A
  store joins the contents; a `push` adds one to the length. Followed only where the name is bound once and
  every mention is an element access, a `push` or a length, and every store is an instruction.
- An index in range is a question of its own (`pirFactsInRange`), asked before the access narrows anything.
- A test on `y = a / c` or `a % c` narrows `a`; a test on `x + k` narrows `x` where the sum cannot wrap; an
  element a `let` reads narrows its subscript; a range `for` leaves its end out whichever way it counts; a
  length is a widening threshold, since a container can only be widened.

Measured before the walk's marks went (2026-12-26), the walk answered 461 questions better than PIR, then 72. Six
more rules since (under "Left" below) closed the ones that showed in a benchmark; the corpus has not been counted
again.

**What a claim here has to respect.** The first four were wrong and dropped a needed check; the fifth was closed
by inspection, with no program that shows it:

- A list's capacity is not its length.
- What a test says of `y = a / d` it says of `a` only where neither is ever changed.
- A value cut from a wider type and found in range was not itself in range. The walk had this one too.
- A local that shadows a global shares its name with mentions that are the global's.
- A `match` binder is a second binding of its name.

The hosted benchmarks, best of five: `--pir-emit` is 6% faster than the walk in geometric mean over 73. One
build timed against itself differed by up to 11% on single benchmarks, so smaller differences are noise.
Building `src/main.psm` with the flag takes 2.3% more instructions and 7% more peak memory than without (103.3
against 100.9 G, 2.67 against 2.49 GB). Seeding a list's contents from a literal of thousands was quadratic
and cost 6% by itself.

The walk and the AST range passes cannot go yet: PIR's ceiling on an array comes from `nowrap`'s record walk and
`contents.psm`, which would have to be ported first; the refused functions use the walk, parameter and result ranges
are collected by its record walk, which has to see every call, and the guarded loop versions are the AST passes'.

**What a new form has to respect.** Each of these was a bug first:

- Where the walk adds a release or picks an allocation that no step knows of (a temporary field of a frame struct, a
  release at the end of a block, a literal its `let` raises to the heap), refuse or leave the statement to the walk.
- A `let` the walk builds itself, such as an element read or a loop's kept `[]`, takes no value from PIR.
- A struct pushed into a `Vec` that stores its elements inline must not be built first.
- An arena around a whole block opens before the block's scope and closes after it.
- A nested literal's arguments wait for the outermost literal: a call step between them clears what was handed over.
- The first result of a call may be an `inout` argument given back rather than its answer, and a struct from an
  `alias` extern is lent, not owned.
- A `while` left by a `break` keeps names, or LLVM loses its closed form.
- A name given as an argument is read from its slot, except a global's: a later argument's call may replace it.
- The walk reads a counted element, or an element passed to a callee that follows views, again from the source. Handing
  it a value would run the index twice (`irPirRereadsElement`, `irPirPassesElementView`).
- A `region` or `scope` block that declares something has its own name scope (`pirBracketScoped`). A number's write has
  no node, so it opens and closes that bracket itself.
- A handed member chain must restore `irMemberRootValue`, which the release after it reads.

**How it is checked.** `tools/pir_emit_compare.py` compares the walk's IR with PIR's after `-O3` per function,
`--against <old>` compares both with an older compiler, `pir_impact/audit.py`, run with `--build-flag=--no-pir-emit` and without, compares the ledgers, and
`tools/sanitizer_smoke.py --build-flag=--pir-emit` runs AddressSanitizer. On the branch at this date: 0 violations and
equal leaks with and without the flag, program by program (1,094 programs), 0 sanitizer failures, and a compiler built
through `--pir-emit` emits the same IR for `src/main.psm`, with the flag and without it. 93 programs hold a function
that differs beyond order.

The hosted benchmarks, best of four runs of one `-O3` build each way: 2.7% faster in geometric mean over 73, most of it
`fibonacci` (3.9x) and `gcd_lcm` (1.2x). The largest losses, `graph_bfs` (8%) and `lz4_compress` (7%), last 0.35 ms and
move as much between runs. Building `src/main.psm` with the flag takes **3.0% more
instructions and 7% more peak memory** (76.4 against 74.1 G, 2.62 against 2.45 GB). It was 11% and 30% with every
function lowered, most of it the range analysis: a state is now a number in storage every function's walk uses again,
with a place only for an instruction that makes a tracked integer, and a function with no `+ - / %` has no walk.
Clearing the graphs before code generation gives back nothing, since a cleared `Vec` keeps what its elements own.
(These figures are from
before the facts were PIR's own.)

**Left, in order.**

1. Done (2026-12-26): a function emitted from PIR takes no mark from the walk's range pass.
2. The refusals in the compiler: 201 on 2026-12-26, then 43, then 18, with 6,663 functions built from PIR.
   `--pir-coverage` prints where each one was refused. What lifted the last 25:
   - A counted element that is only returned or passed, with nothing between that writes, takes no step: the walk's
     emitter reads it there, once (`pirReaderTakesElement`, `pirElementsNeedNames` where that needs names).
   - A literal pushed into an element the Vec holds inline, its fields numbers the walk can read, takes none either
     (`pirLeftToPush`).
   - An owned local declared with no value (a value `if`'s temporary, `let v: String`) is bound like any other.
   - `__builtin_cstring`, and an array literal of named Strings.

   Then 17, then 15 with 6,675 built from PIR. Left, each its own rule:

   | Refused | Why it is not done |
   |---|---|
   | a field computed after a struct that is copied (4) | computing the later field first moves its call before the copy; leaving the call to the walk hides its writes from the range facts, which could then drop a needed check |
   | an owned store into a frame struct's field (3), an owned call result nothing releases (2), an assignment to something but an owned local (2), a merged value that is not one outer local (2), an owned value no `let` binds (1) | each is a release the walk decides and no step records |
   | a runtime callee (`list_modules`, 1) | |

   A literal that reads the pushed Vec's length stays refused too: the walk reads it after the push took its slot
   (`KNOWN_ISSUES.md`).

   Loops and their versions as steps of their own (§20.7) are not started; the scope step for `region` and `scope` blocks is
   built. In a function that keeps names the walk still emits every loop (`WALK_LOOP`), with its guards, hoists,
   reductions, tiling and kept lists, and each of those has to be split into what is decided and what is emitted.

   One miscompile came out of it, there since the flag could emit owned memory: where a function keeps names, a
   number a `??` made was read from a step that yields nothing, so it read 0. No test had the shape; the compiler
   from before this round printed it wrong too.
3. Done (2026-12-26): PIR emission is the default. It needed one thing of the interpreter: a struct stored by
   value, filled from a read or a call, is copied where that runs (`PirStep.SNAPSHOT`), as the compiled program does.
   Four freestanding benchmarks then ran more instructions than from the walk, up to 1.8x. Six rules closed it:
   what a container holds is widened after what it follows, and dropped later; a name is widened first to the
   literals it is compared with; a give-up keeps the length of what nothing pushes to; a literal table read at a
   power-of-two stride is that column; an array's or a view's access that ran was in range, `@unchecked` or not;
   and the walk's own array analysis (`src/ir/contents.psm`) is a ceiling on an array's hull. 19 of the 20 now
   execute what the walk does, and `bytecode_interpreter` 1.04x with the same checks and marks. Still to do: delete the statements' walk and the
   AST range passes, which needs the refusals and the loop steps above first.
4. P10, PIR in `.plib`: **put off (decided 2026-12-28)**. Nothing is broken without it: a `.plib` already ships the
   module's source, which generics are built from. Take it up when a library has to ship without its full source, or
   for many targets; the suggestion for §22 question 4 is then to keep generic bodies as source.

### 20.7 · Loops and their versions as PIR steps (plan, 2026-12-26; not built)

**Today.** A function that keeps names hands each loop back to the walk (`PirLowOp.WALK_LOOP`), which decides and
emits in one pass: stride tiling, bulk zero fill and bulk copy, the push guard, the flat guard, the range guard and
its proof, header bounds, hoisted base and length, the `for` direction split, loop hints, and one copy of the body per
version. Each copy takes the body from PIR's steps. A function with no names already has its own loop steps
(`LOOP_BEGIN` to `LOOP_END`, `FOR_*`), with no guards and no versions.

**The split.** Each transformation becomes a *decision*, which reads syntax and facts and returns data, and an
*emission*, which reads only that data. A loop is then described by one record:

```
LoopPlan { direction, hints, tiling, bulk, pushGuard, flatGuard, rangeGuard,
           versions: [ { guard, flat, proof } ] }
```

and lowering writes it as steps: preheader, one `VERSION` branch per guard, the body's steps once per version under
that version's facts, latch, end.

| Slice | What | Bar |
|---|---|---|
| L1 | A loop with none of the transformations, in a function that keeps names, is emitted from PIR's loop steps | the same `-O3` IR as `WALK_LOOP` on every program; count the loops that qualify |
| L2 | Split decide from emit inside the walk, one transformation at a time: push guard, flat guard, hoists, range guard, bulk, tiling | byte-identical IR after each, since the walk is still the only caller |
| L3 | Lowering asks for the `LoopPlan` and emits its versions as steps; `WALK_LOOP` goes | the same `-O3` IR, `audit.py` equal, benchmarks within noise |
| L4 | Move the decisions from syntax to PIR facts, starting with the range proof (`ranges.psm`, `relations.psm`) | measured change, per §20.6 |

L1 to L3 move who emits without changing what is decided. L4 changes decisions and is most of the work: the AST
passes behind it are about 7,000 lines (`ranges`, `relations`, `nowrap`, `contents`, `residues`, `strides`,
`tiling`).

**L3 is built, at emission time (2026-12-27).** `WALK_LOOP` no longer hands a loop back to the walk's statements:
`irPirLoop` (ir.pir_body) builds it from the pieces ir.stmt's own loops are now made of (`irWhileOpen`, `irForOpen`,
`irForPass`, `irRepeatOpen`, then `irCopyOpen`, the body, `irCopyClose` for each copy), and runs the body's steps in
each. The IR is byte-identical to that of the compiler before L1, over 1,116 programs, with and without `-g`. L1's
separate path for plain loops is gone with it (it had changed more than local names on 26 of them).

Not as the table says: **lowering does not list a loop's versions.** The decisions read the declared types and slots
of locals, which exist only as code is built, and a nested loop's copies depend on the copy of the outer loop it is
in. Moving them to lowering means deciding from PIR's facts, which is L4.

**L2.** The push guard (`PushPlan`), the flat guard with its hoisted base and header bound (`FlatPlan`), the bulk
zero fill and copy (`BulkPlan`) and the range guard (`RangeDecision`, its instructions recorded by `ir.range_ops`)
decide first and emit from what they decided. Stride tiling is not split. L4 is not started.

**L4, first slice (2026-12-27): a shadow that changes nothing.** `pir/facts_guards.psm` asks the graph, for a
range `for` in which no call, push, spawn, join or inner loop can change a length, which accesses `v[i]` (`i` the
counter, `v` the same value every turn) one preheader guard would prove. `--pir-coverage` prints it. Set beside
`ir/ranges.psm`'s decisions over `tests/` and the hosted benchmarks, by loop:

| | Loops |
|---|---:|
| Both prove every access | 139 |
| Same number proved, different total | 6 |
| The graph proves fewer | 11 |
| The graph proves more | 0 |
| Only the graph reports (the syntax pass does not version the loop, or does not report it) | 50 |
| The graph proves nothing | 287 |
| Only the syntax pass proves (`while` loops, other indexes, loops that call) | 117 |

**No decision has moved.** The syntax passes still make every one. What is left for L4, in order: emit the guard
from the graph's answer for this class (the same `RangeDecision` as `irDecideForRange`); indexes beside the
counter; calls that cannot resize; `while` loops and relations; then the push, flat and bulk guards, and tiling.

**L4 does not gate deleting the walk.** The guards are asked by the loop pieces both emitters share
(`irForOpen`, `irWhileOpen`), and read syntax, not the walk. They outlive it as they are. `ir/nowrap.psm` outlives
it too, whatever L4 does: `ir/param_ranges.psm` uses it for the ranges that seed the graph's own facts.

**Two things this plan does not solve, which block deleting the walk (§20.6, "what a claim here has to respect"):**

1. *Every refused function is emitted by the walk.* The compiler has 18. Across `tests/`, the hosted benchmarks and
   the probes there are 515 refusals of 120 kinds (2026-12-26, `tools/pir_emit_compare.py --why` without its cut at
   60, 15,768 lowered). The largest: a counted element the walk reads again (48), a borrowed argument that is no
   parameter or field (47), a `let` no call or literal initialises in a function that keeps names (31), the builtin
   `drop` (30), a collection that is no borrowed one (23), an address taken with `&` (18). The walk can go only when
   the total is zero. Refusing to compile instead is not an option.
2. *PIR hands values to the walk's expression emitters* (`ir/handed.psm`). What goes is the statement walk's order
   and its loop logic, not those emitters.

And when the walk is gone, `--no-pir-emit` goes with it. Its replacements are `pir_emit_compare.py --against` a
compiler from before the change, the interpreter differential and `audit.py`.

### 20.8 · The three large refused shapes (design, 2026-12-26; not built)

At `558c0fdd`: `&` (18), an element the walk reads again (18 counted elements, 7 views), a field computed after a
struct that is copied (9, and 4 nested). Together 56 of 137.

Two of the three have one cause. A walk emitter evaluates an operand and consumes it in one go, and PIR needs the two
apart: **prepare** where the source writes the operand, **consume** where the step for the operation runs. `ir/handed.psm`
already does this for a plain value. The same table is needed for what is more than a value.

#### A. A struct field that is copied

`generateStructLiteralFields` evaluates a field and stores it before it looks at the next. PIR runs every field's steps
first, so a later field's call can write to what an earlier field copies.

- Split that function's loop body into `prepare(field) -> value` and `store(field, value)`. The walk calls them back to
  back, so its IR is unchanged, byte for byte: that is the first commit's bar.
- `prepare` is everything that reads the source: the copy of an inline struct into a scratch slot (`ir_copy_struct`),
  or `irGenerateStoredValue` (which takes the count of a counted element) for the rest.
- A new step `STAGE` (the literal, the field) runs `prepare` at the field's source position and records the result under
  the field's node. The literal's emitter takes a staged value instead of evaluating.
- Lowering emits `STAGE` only for a field that is copied and followed by one that may write (`pirWritesNothing`).
- A nested literal's fields stage the same way; the record is keyed by the field, not the literal.
- A staged counted value holds a count until the store. Nothing between may leave the function: a `??` or a trapping
  call between ends the process, so only that needs checking, not an unwind.

Traps to test: the source is replaced by the later field (test_648 `copiedThenWritten`, test_766), the copied struct
owns a String, the source is a call that is not fresh, the literal is on the frame (`spillOwnedFieldTemporary` runs in
`store`), and a literal pushed inline.

#### B. An element the walk reads again

The walk reads a counted element where it is consumed: `irGenerateViewRoot` takes the Vec's handle and index,
`list_elem_hold` counts it, and the call releases it after. It refuses today where the read cannot be left to the
consumer: something between writes, the index is not quiet, or a field of the element is taken (`held[0].pos`).

- A new step `HOLD` (the argument node) runs `irGenerateViewRoot` and `irHoldArgument` at the argument's source position,
  and records the `ViewOrigin`, the value and the hold mode under that node.
- The three argument loops (direct call, `dyn` call, `spawn`) and `irGenerateStoredValue` ask for a recorded hold before
  generating one. A recorded hold joins `holds`, so the release stays where it is.
- The index and base are handed to `HOLD` as values, so each runs once.
- `let p = held[0].pos`: the walk's declaration reads the whole chain from the source. Extend `pirBindsElement` to an
  inline member chain over an element read (`irCountedViewRoot`'s shape); its `ELEM` and `FIELD` nodes emit nothing.
  This needs no new step and is the larger part of the 18, so it goes first.
- Views passed on (`irPassesView`, `aifParamViewFollows`) record the handle and index with the same `HOLD`.

Traps to test: the callee replaces the element, two arguments read the same index, the index is a call, a trap between
hold and call, and each of test_539 to test_541 under `tools/sanitizer_smoke.py`.

#### C. A local whose address is taken

This one is in the graph. `let a = x` after `*p = 6` is built as the value `x` had at its `let`, so the graph is wrong,
not only unlowered. The walk already treats such a function specially: its locals are pinned
(`irFunctionPinsLocals`) and `nowrap` marks nothing in it.

- **Builder:** a name that any `&` or `&mut` in the function roots at is a *cell*. A read is a `CELL` node on the world
  token, a write a `CELL_SET` node, `&x` an `ADDR` node naming the cell. Nothing about it is versioned by name. This is
  how a global is already built (`GLOBAL`, `GLOBAL_SET`), for a local.
- **Facts:** the range pass skips the function, as `nowrap` does. No fact source needs to learn about pointers, and no
  check can be dropped on a stale value. It gives up nothing the walk has.
- **Lowering:** such a function keeps names. `CELL` is a `NAME_LOAD`, `CELL_SET` the walk's statement over the handed
  value, `ADDR` the walk's `generateAddressOf`.
- **Interpreter:** stays `pir ineligible`.
- **Plan (drops, takes, rebinds):** first check what it does with such a function today. It is built from the same
  wrong graph. The walk keeps what an assignment replaces (`chainTakesAddress`), so until a test shows otherwise the
  plan should not cover a function with a cell.
- A field or element address (`&o.id`, `&v[i]`) makes its root a cell too. Reads through fields and elements are not
  reused by lowering, which follows source order, so with no facts they need nothing more.

Traps to test: `tests/test_404_references.psm`, a write through a pointer inside a loop, through a callee, and through a
pointer to a pointer, each with a range check that must still fire.

#### Built so far (2026-12-26): 137 refusals to 120

- **B, the `let` of an inline part** (`let p = held[0].pos`): the whole chain is the walk's to read. No `HOLD` step;
  counted elements and element views passed to calls are still refused.
- **C, for a local of a plain type** (number, `Bool`, `Char`, enum, pointer): a cell is built as a global is
  (`GLOBAL`, `GLOBAL_SET`), so no new node kind. An address of an owned `String` local is still refused, and so are
  `&` of a field or an element. The range pass needs nothing: a function that pins its locals already takes no facts
  (`test_836` traps).
- **A is not built.** Relaxing "this call returns a new struct" to functions whose every return is a literal looked
  safe for A, but it let `mapAdd` in test_74 lower and lose the walk's in-place reuse: 45 blocks leaked. `STAGE` has to
  deal with `$reuse.` bindings first.

- **Then 120 to 117:** a pointer field filled from a local that no later field names is stored, not copied.
- **`STAGE` was tried and removed.** Emitted with the literal, it copied after the later field's call had run
  (`test_648` failed). It has to run where the source writes the field, and a local read by name has no node on the
  spine to run it at. It needs that position marked by the builder first.

#### What is left (2026-12-26)

118 refusals (a temporary stored into a frame struct's field where names are kept, a `??` answering an optional
number, and a `dyn` call with an `inout` argument now lower). Before those, 123. 114 before `8df69239`, which added `test_837` and with it 12 refused functions: its kept views are now
past the `list_hold` refusal for two, and the rest need PIR to model a variable that holds a Vec (an assignment to
something but an owned local; a loop's owned value that is not one outer local). A part of a counted element passed to a
call is now the walk's to read where no later argument can write (no `HOLD` step). Nothing here is blocked; it is not
built. The largest groups need: `HOLD` (counted elements and views
passed to calls), the position marker for `STAGE`, and cells for `&` of a field or element. Loop steps L1 to L4
(§20.7) are not started. Step 3 (deleting the walk) waits on zero refusals.

#### Order and size

1. `let` of an inline part of a counted element (B, no new step): small.
2. A, the split and `STAGE`: a walk refactor plus one step.
3. `HOLD` (B): the same pattern over the four argument paths.
4. C: the largest, a builder change with a new node kind in the verifier, dump and interpreter.

Each is one or two commits, checked as this round was: the walk's IR byte-identical after a split, `audit.py` equal in
both modes, AddressSanitizer on the fixtures, the gate at the end.

### 20.9 · Who owns what, said once (design, 2026-12-27; not built)

At `01c342f8`: 118 refusals. About 59 are one problem in four forms: **who releases a value is decided while the walk
emits it**, from the shape of the tree, so lowering has nothing to ask. The other 59 are not ownership (data views,
slices, `&` of a field or element, typed pointers, optionals, single shapes) and this design does not touch them.

The rule: every release is decided by one predicate that both emitters call, before the value is made. No second copy
of the walk's conditions, and no release inferred by lowering. `sema/keep_views.psm` is the precedent: it names the
owner in the tree, and either emitter then releases it as any local.

#### 1 · Borrowing variables (18: assignment to no owned local 7, loop value 6, kept names 5)

`let mut last = slots[3]; for … { last = slots[i]; … }`. `last` releases nothing on any path (the Vec parks what it
displaces), so it needs no owner: only a slot.

- Such a name is a **cell**, as a `&`-taken local is (§20.8 C): `GLOBAL` / `GLOBAL_SET`, no versions, no loop ports.
- The test is "no assignment to it or declaration of it makes the walk release it". It has to be one predicate,
  taken out of `generateVariableDeclaration` and the assignment path in `ir.stmt`.
- **Verify first:** that the builder can ask it. The predicate reads AIF facts, which are there, but also walk state
  (`viewsKeepsList`, `irMayHeldStrings`). A variable that sometimes owns (a fresh value assigned after a view) is not
  a cell and stays refused.

**Built, and not as above (2026-12-27): 118 refusals to 102.** Not cells. A borrower built as `GLOBAL` / `GLOBAL_SET`
would hide from the plan that `last` views `slots`, and the plan is read by the walk too. Lowering decides it instead:

- `irNeverOwns(body, name)` (ir.expr): assigned, and no `let` or assignment gives it an owned value. It asks only the
  tree and AIF's facts. `irOwningAccumulator` itself cannot be asked early: it reads walk state and the plan.
- Only where every `let` and assignment gives what the walk reads from the source: another name, an element, a part
  held inside one, or `none`. The name is its slot: loop ports, arm ports and merges load it.
- Only for a function refused without it (a second attempt in `pirLowerFunctions`), so one that lowered before is
  emitted as before.
- Then 102 to 99: a slice rebound is a borrow (`s = v[0..<2]`), and a kept holder's port that no step holds is read
  by name.
- Still refused: an assigned frame literal (test_411), an element of an element (`g[0][0]`), a slice rebound from a
  call (`v = back(b)`) or from itself with a computed bound (`rest = rest[1..<rest.length]`).

#### 2 · Temporaries (10: nothing releases 6, no `let` binds 3, `??` keeps one 1)

**Part built (2026-12-27): 99 to 98, and not by `irReleasePoint`.** A number read off a temporary's element
(`words(i)[0].length`, `h.items()[0].id`) is one step: the walk's emitter reads the chain from the source over the
call's value, handed to it just before, and releases it where the walk does. Retry attempts only, so a function
already lowered is unchanged. Then 98 to 93: a String at the end of such a chain is one step too. `irHandedKeepRoot` already restored the root a
consumer releases for a field chain; it now does for an element read (`irIsRootedChain`). The hand-over of the call's
own value has to be emitted just before the chain's step: a handed value lasts until the next step only, and handing
it early made the walk call the function twice and leak (`audit.py`, 606 blocks). No `RELEASE` step is needed for
these.

`words(i)[0].length`, `h.items()[0].id == 1`. The walk releases at one of four points: after the call that was lent
it, after the comparison that read through it, at the end of an `and`/`or` arm, or at scope exit (the `bt.N` binding
of `irHoistBorrowedTemporaries`, which already runs before lowering and so already works).

- Gather the other three into `irReleasePoint(node) -> (consumer node, arm or call, release kind)`, built from
  `irCallReleasesTemporaries`, `listGetTempRoot`, `irComparisonRoot`, `irCallWithholdsTemporaries` and
  `irCollectArmTemporaries`. The walk calls it: its IR byte-identical is the first commit's bar.
- Lowering keeps the value `pending` until that consumer and emits a `RELEASE` step there.
- Do **not** widen hoisting instead: it delays the release to scope exit, changes allocation order, and cannot hoist
  out of a right-hand arm.

#### 3 · Counted reads (21): `HOLD`, as §20.8 B. 4 · Copied fields (10): `STAGE`, as §20.8 A

`STAGE` waits on the builder marking where each field is written, and on `$reuse.` bindings.

**3, most of it, without `HOLD` (2026-12-27): 93 to 83.** A hold recorded early matters only where something writes
between the argument and its reader. Elsewhere the reader's own emitter reads the element from the source, with its
hold, handle and index: an element or a part of one, passed to a call or a task or stored into a field, where every
base, bound and index is quiet and no later argument writes (`pirMarkReaderElements`, retry only). Still refused: a
later field or payload that writes (`Box { item: held[0], pad: pad() }`, `Slot.Full(held[0])`, test_744), an index
that is a call (`v[next()]`), and `let p = held[0..<2][1].pos`.

**4, built (2026-12-27): 83 to 74.** `STAGE` runs after the node that made the field's value, not at a marked write:
every refused source but a name read has such a node. It copies an inline struct into a scratch slot, or takes the
value as stored (`irStageField`); `generateStructLiteralFields` then uses that. Retry only. A literal whose later
fields write nothing reads an element field itself. Still refused: a field read by name before a later write, a copy
into a nested literal, and an enum constructor in a function with a `sink` parameter. That last is the walk's
in-place reuse (`beginArmReuse`), which PIR does not do: staging `Tree.Node(mapAdd(l, k), …)` leaked 45 blocks
(`audit.py`). PIR needs that reuse as its own step before the walk can go.

**Then 74 to 67:** a field read or written through a pointer local is read by its name (retry only).

#### What is left (2026-12-27, 36 refusals, 28 kinds; 16,332 functions lowered)

**None of these was shown unsound to lower. They are not built.** Most are one function in one test, each with its own
ownership question. Counted over `tests/`, the hosted benchmarks and the compiler.

| Refusals | Shape | Where |
|---|---|---|
| 2 | a computed value of type Int? | `input.plib` readIntResult; `test_554_closure_capture_reads.psm` aCapturedStructAndOptionalAreRead |
| 2 | kept names with a `let` no call or literal initialises that is no number | `test_404_references.psm` optional; `test_68_optional_returns.psm` bare_none_binding_still_matches |
| 2 | a borrowed argument that is no parameter or field | `test_45_aif_affine_collections.psm` reassigned_from_borrow; `test_72_reassigned_ownership.psm` borrow_reassign |
| 2 | an owned call result no `let` binds | `test_522_slice_lifetimes.psm` rootedInAParameter; `test_544_counted_field_stored.psm` keep |
| 2 | a stored value that is neither a temporary nor lent | `test_52_aif_cycle_collector.psm` build_cycle; `test_820_pir_return_paths.psm` toGlobal |
| 2 | a counted element the walk reads again | `test_541_element_parts_follow.psm` sliceElement; `test_744_pir_element_reread.psm` literal |
| 2 | an element view the walk reads again | `test_744_pir_element_reread.psm` passView; `test_744_pir_element_reread.psm` passOther |
| 2 | a struct copied into a nested literal | `test_dsl_ref.psm` callback; `test_dsl_ref.psm` ownedCallbacks |
| 1 | a `??` of another form | `coalesce_probe.psm` main |
| 1 | a computed value of type Float? | `input.plib` readFloatResult |
| 1 | a binder named like a local | `test_169_loop_range_proofs.psm` binderShadow |
| 1 | an operator on an optional | `test_245_checked_conversions.psm` main |
| 1 | a call's result of type Vec<Future<Int>> | `test_289_async_await.psm` vec_of_futures |
| 1 | a call whose arguments are not its operands | `test_376_variadic_externs.psm` main |
| 1 | an owned value no `let` binds | `test_390_let_forms.psm` nested |
| 1 | the node wrap | `test_399_move_at_last_use.psm` maybeLeaf |
| 1 | an assignment to something but an owned local | `test_411_element_views.psm` main |
| 1 | a computed value of type Holder | `test_413_element_view_self_push.psm` checks |
| 1 | a zeroed array of no stated length | `test_531_array_views.psm` picked |
| 1 | kept names with a statement that assigns or declares what is no number | `test_531_array_views.psm` rebinding |
| 1 | a `let` no step binds | `test_546_optional_element_held.psm` aHolderKeepsTheElementItTook |
| 1 | a `??` of a local no slot holds | `test_558_borrowed_text_into_global.psm` throughACoalesceSet |
| 1 | a payload `match` of a computed value | `test_562_element_field_kept.psm` payload |
| 1 | a computed value of type Named | `test_603_store_through_slice_parameter.psm` putNamed |
| 1 | a collection that is no borrowed one | `test_626_task_drops.psm` inside |
| 1 | a field computed after a struct that is copied | `test_74_reinit_assignment.psm` mapAdd |
| 1 | a borrowed value of another form | `test_837_kept_views.psm` nested |
| 1 | an element write of another form | `test_83_list_set_exclusive.psm` main |

Built on 2026-12-27 after the design above, in the retry attempt only: borrowing names, temporaries, `STAGE`, second
names, void `let`s, zeroed loop arrays, nested literals in pushes, data views (`soa`, `aos`, rows), slice results,
fields and rebinding, codeset patterns, `assert` with a passed local, stores of a left element. Stride tiling now
decides before it emits (L2's last part).

A bug found on the way, present in the default PIR emission before this work: `let x = v[next()]` called `next()`
twice (test_856).

Then a number optional stored in a literal's field, a String made for a pushed literal's field, and a collection
indexed under a second `let`'s name: 31 refusals. The table above was taken at 36. Then a C variadic's extra arguments: 30.

**What L4 needs, read from the code (2026-12-27).** `pir.facts_ranges` proves an access in range *statically*
(`pirFactsInRange`), and the emitter already asks it. What `ir.ranges` and `ir.relations` decide is different: a
*runtime* guard, a hypothesis computed in the preheader that chooses between two copies of the loop. PIR has nothing
that derives such a hypothesis. L4 is therefore a second prover over PIR (the two AST files are about 3,000 lines),
to be run beside the first and compared before it decides anything, since a proof it gets wrong removes a bounds
check.

**Deleting the walk still needs:** zero refusals; the walk's in-place constructor reuse (`beginArmReuse`) as a PIR
step; **L4, which is not started** (the loop decisions read declared types and slots, so the AST range passes stay);
and the walk's expression emitters stay, since PIR hands values to them.

#### 2026-12-27, later: 30 to 0, the compiler to 0, and in-place reuse

| | Refused |
|---|---:|
| `src/main.psm` (7 before) | 0 |
| `tests/`, the hosted benchmarks and the probes, with and without `-g` and for `x86_64-unknown-linux-gnu` | 0 |
| the subdirectory fixtures that build alone (37 of 47) | 0 |
| freestanding and the two probes, AArch64 (16 of 20 build) | 0 |

Not counted: `std` compiled from source, the sources written inline in the harness, and the files above that
do not build alone.

**In-place reuse is built.** Both emitters ask `irArmReuseConstructor`. PIR marks the literal while lowering
and hands it the arm's block at its own step, after its fields' steps have run (test_859). Before this, a
function PIR lowered with such a constructor allocated a new block where the walk reused one.

What lifted the rest, all in the retry attempt: a name the walk releases nothing under is its slot; `??` and
address sources a write leaves to the walk; pointer and `none` locals and unsized array views as slots; a field
store into a returned struct; a sliced temporary whose call is a step; a subscript a step ran, handed to the
reader with the base it indexes; a `match` binder under `-g`, or named like a local; an outer `while let`'s
temporary; element scrutinees and nested element chains; an optional or future element's `let`; the exclusive
element store; a nested literal keeping the pointer a call answered; a `Vec` of futures; an element field of a
pushed literal.

Two orderings were wrong in the default emitter and are fixed (test_858): `held[next()]` and `box.items[next()]`
loaded the base after the call, so a call that replaced it was read through.

**The last one was a value `if` with an element arm (`test_411`).** Its temporary is a name that is its slot, so
the walk's own statements record where the view came from. Probing it found a crash both emitters had: a copy of
that temporary re-fetched through a null handle when the other arm had run (`ir/views.psm`; test_860).

**The rest, counted and lowered (2026-12-28).** The first full count logged every refusal over the suite, the
library and each build flag, and found three kinds the earlier zeros had missed, because no count passed `--debug`:
47 functions of the corpus under `--debug`, the six port I/O builtins of `std.sys.port` on x86, and one harness
inline source. All are lowered. The corpus, `src/main.psm`, `-g`, `--debug`, `-O0`, `--verify`,
`--overflow-checks`, `--contract-checks`, x86-64 and the freestanding fixtures refuse nothing.

What `--debug` needed: with no analysis nothing is released and sema adds no `let` for a temporary, so a call's
result waits for the step that takes it, a computed scrutinee is handed to the walk, and a view's `let` over a
temporary's element hands the walk the call's value and emits no read of its own.

**A call written once has to run once, and zero refusals did not show that.** Comparing the two emitters' calls per
function found it: PIR ran a step and the walk then built the same expression from the source. Two of these were in
the default build: a `??` a struct literal stores, and `&v[f()]` (also `&mut`, assigned or passed). The compiler's
own `aif_profile_load` computed one `??` twice. `tests/test_861_pir_runs_once.psm` counts the calls, and
`pir_runs_once_debug` builds it under `--debug`. Recheck a new shape this way, not by refusals alone.

Still differing and unexamined, both emitters passing the ledger audit: in eight test functions the walk emits one
more `__aif_release_*` call than PIR (a release build, the same before this change).

L4 is a shadow only, which does not block deleting the walk (§20.7).

#### 2026-12-28: the walk is deleted

The statement walk, `--no-pir-emit` and `--pir-emit` are gone, so §20.7's two conditions on L4 and reuse no longer
gate anything. Every function body, a workload's blocks included (`src/ir/workload.psm` makes them one function),
is emitted from PIR's steps. One PIR cannot build or lower is error P1169 with the function and the reason: **a shape
nothing has seen is now a compile failure for a user, where it was a slower path.**

What stays of the walk, because a step hands work to it: `generateStatement` for a declaration, an assignment, a
`return` and an expression statement; `generateDispatchArm` for a `String` dispatch's arm; the expression emitters
and the loop pieces (`irWhileOpen`, `irForOpen`, `irCopyOpen`); `irArmReuseConstructor`. `ir/nowrap.psm` still walks
the tree, only to seed PIR's facts (the arguments passed, the results answered, the integers arrays hold), and
answers codegen from PIR's facts alone.

The eight extra `__aif_release_*` calls the walk emitted (above) are all on paths that end in `unreachable`.

Against a compiler built at `f3584675` (default, `--debug`, `-O0`, `--verify`, `--overflow-checks`, x86-64 and `-g`,
over the corpus and `src/main.psm`): `test_862` builds only with the new one, and under `-g` `test_55` and `test_60`
differ because a build with a workload no longer emits the profile pass's steps without debug information. The
two-mode tests assert on one build against the walk's answers, recorded in `tests/walk_answers.json`.

**What the corpus did not cover.** Zero refusals over the corpus did not mean zero over programs. Built after the
deletion, coreutils and `libavcodec` hit four shapes in five programs, three the walk had covered and one that had already crashed:
a value `if` over two literal arrays of Strings, a drop inside a `region` of a value made outside it, a `none`
pushed into a Vec of optional structs, and a stored copy of a number parameter (test_863). After the fixes, 245
files under five flag sets hit no refusal, and every build the `f3584675` compiler made still builds. A new kind of
program is where the next one will show.

#### 2026-12-28: the gap between the two range provers, by loop

Both provers printed per loop, over `tests/`, the hosted benchmarks and `src/main.psm`. The syntax pass
(`ir.ranges`) proves something in 410 loops. The graph's shadow proves the same number of accesses in 148, fewer in
262, more in none; in 53 further loops only the graph proves anything. The 262 by what the graph does not handle,
overlapping:

| | Loops |
|---|---:|
| An index that is not the loop's counter | 185 |
| A `while` | 150 |
| A call in the body | 119 |
| Sized arrays | 35 |
| An inner loop | 21 |

A proof count is not the whole decision. `RangeDecision` also carries the `nsw` marks on index arithmetic, the
element bases loaded in the preheader and the facts `relations` adds for a merge's cursor, so a prover that
replaces the two passes has to produce those too. Nothing has moved.

**Decided 2026-12-28: the syntax passes stay.** L4 is closed. They work with PIR emission and do not depend on the
deleted walk, so a second prover would cost several sessions and a soundness risk for no change a user sees.
`pir/facts_guards.psm` stays a shadow.

## 21 · Alternatives considered and rejected

| Alternative | Why not |
|---|---|
| **A pure RVSDG** (the first plan) | Single-exit regions make an early `return` an enum threaded through every enclosing region (its §5 called this the hardest part). Order only through state edges makes stage A's source-ordered plan hard to key and needs a scheduler for determinism. PIR keeps the regions and replaces both with exits and a spine. |
| **A CFG in SSA** (LLVM, MIR's shape) | Throws away the structure that arenas, task scopes, loop facts and canonical loop lowering need, then rediscovers it with dominators and loop analysis. Drop elaboration on a CFG needs iterative dataflow and drop flags; on a region tree it is a backward pass. |
| **A full sea of nodes** | Every node floating means every effect is chained and everything must be scheduled; the cost V8 reported. PIR floats only pure nodes. |
| **MLIR** | Decided against: a C++ dependency in a self-hosted Prismio compiler, and a dialect stack Prismio would mostly not use. The idea taken from it is progressive lowering, as two levels. |
| **Equality saturation / e-graphs** | LLVM already does the algebra. The one place a choice among equivalent forms matters to Prismio (layout and representation) is a cost-model search over a handful of candidates (`LAYOUT.md`), not saturation. |
| **A Datalog engine** for facts | The fact store is relational and Polonius-shaped, but a hand-written sparse solver is deterministic, has no dependency, and meets the compile-time budget. |
| **A borrow checker** | Prismio's model is to never reject a view (SPEC §8.4). PIR's view rule decides a repair, not an error. The one refusal, since 0.3, is a plain struct moved out of a borrow into longer-lived storage (P4116, §20.5). |
| **Drop flags everywhere** (Rust MIR) | In affine SSA a value is consumed on a path or not, so locals never need a flag. A flag is one of five witness forms, used only where the value really is decided at run time. |

## 22 · Open questions for the maintainer

1. **The gate for stage B. Decided 2026-12-24: the measured change proposed here.** Work starts with emission
   (P9) of straight-line leaf functions; the range facts (P8) follow once emission can read them.

   **P9, first slice (2026-12-24).** `--pir-emit` (then a developer flag, off by default; not the `--pir=emit` of
   §20) lowers straight-line leaf functions over numbers to a list of steps (`src/pir/lower.psm`) that codegen
   emits with the operator emitters the statements' walk uses (`src/ir/pir_body.psm`). Over every program of
   `tests/` and the hosted benchmarks it lowered 668 functions, and the `-O3` IR of all 496 programs that build
   is the same as without it, apart from value names (locals take no stack slot, so later slot names count
   differently).

   **Second slice, the same day: `if`, `else if` and early returns.** The lowering schedules everything and
   codegen executes a flat list (`IF`, `ELSE`, `END_IF`, a slot per merged local). 880 functions lowered; the
   unoptimised IR of 475 programs is now byte for byte the same, and after `-O3` only the two copies of one
   benchmark function differ beyond names, in the order of two instructions. A parameter must be read from its
   slot, not passed straight on: with the latter LLVM lost a result range in `test_11`.

   **Third slice, the same day: `while`, `loop`, range `for`, `break` and `continue`.** Each carried local has a
   slot; a guarded loop's result shares it, so leaving by the test stores nothing. A range `for` emits the
   blocks of `generateForCopy` and `generateForGeneralCopy` from PIR's `enter` test, with a copy for each
   direction where only run time can tell. While emitting, PIR keeps one node per written operator, anchored
   where it stands (`pirKeepSites`), since no-wrap marks and trap lines belong to the place. 1014 functions
   lowered. After `-O3` no function's instructions differ but for one `samesign` flag in `test_288`; in the
   benchmark suite's machine code one function differs (16 instructions fewer), timed at 15.26 against
   15.27 ms.

   **Fourth slice, the same day: calls.** A call of a Prismio function that takes numbers by value and answers
   one: its arguments, then the call, as `generateCall`'s ordinary path emits them. A callee name the walk
   takes for a builtin first is refused. 1258 functions lowered; the `-O3` comparison and the benchmark
   suite's machine code are as after the third slice.

   **Fifth slice, the same day: `and`, `or` and `match`.** `and`/`or` go through a slot as
   `generateShortCircuit` does; `match` on a number emits the switch or the compare chain the walk would, with
   a block for PIR's added arm where it has a merge to store. A field-less enum counts as a number (one with
   payloads is a struct). Computed patterns other than a name are refused. 1418 functions lowered and no new
   `-O3` difference in the corpus. A probe of chained `and`/`or` does differ: PIR hands `t = 0` on as a value,
   so `t + 1` folds while building and `-O3` chooses branches over selects; its machine code is 11
   instructions smaller. Not yet: `extern` and `Void` callees, payload `match`, `??`, anything that owns memory, debug builds. CLAUDE.md requires byte-identical output for a behaviour-preserving
   change. Emitting from PIR changes temporaries' names and order even where it changes nothing
   else, so per-node-kind byte identity (the first plan's gate) is probably unreachable. A proposal:
   stage B is a *measured change*, gated by the suite, the sanitizer gate, the interpreter agreeing,
   benchmarks within noise, a mnemonic diff of `-O3` output on the benchmark arms, and then a new
   fixpoint; byte identity applies again among PIR-emitted functions afterwards.
2. **Does sema's move checker move to PIR?** It would give non-lexical diagnostics ("moved here, used
   there, on this path") and delete a second ownership walk. It also makes PIR a source of user
   errors, which this plan avoids until P6.
3. **Whole-program PIR-H in memory.** About 4,000 functions for the compiler; the column layout
   should keep it small, but it has to be measured at P0 (MEM-017, phase time and RSS).
4. **Generic bodies for distribution.** P10 needs PIR-H with type parameters, or std's generic
   templates shipped as source beside it. Today monomorphisation happens in sema.
5. **The interpreter's builtin coverage.** Which runtime builtins it models decides how many tests
   it can run. Measure at P1 and list the externs that make tests ineligible.
6. **Witness budget.** Which witnesses are allowed by default (`tag` and `eq` are cheap; a carried
   `flag` costs a register in a hot loop), and whether the manifest's budget rule (SPEC §9) counts
   them.

## 23 · Prior art to read before P0

From memory, not re-checked this session:

- Reissmann et al., *RVSDG: An Intermediate Representation for Optimizing Compilers*, ACM TECS 2020,
  and the jlm compiler.
- Maurer, Downen, Ariola and Peyton Jones, *Compiling without Continuations*, PLDI 2017 (join points);
  Lean 4's IR (`jp`, borrowed parameters, reset/reuse).
- Swift SIL in OSSA form (ownership on SSA values; `begin_borrow` / `end_borrow`; `@guaranteed`).
- Rust MIR: drop elaboration, drop flags; NLL and Polonius (borrows as Datalog relations).
- Reinking, Xie, de Moura and Leijen, *Perceus: Garbage Free Reference Counting with Reuse*, PLDI 2021.
- Tofte and Talpin's region inference; Birkedal, Tofte and Vejlstrup, POPL 1996 (storage modes); the
  MLKit retrospective.
- Hylo (formerly Val): mutable value semantics, `inout` as a value.
- LLVM's MemorySSA; Wegman and Zadeck's SCCP; Bodik, Gupta and Sarkar's ABCD (PLDI 2000);
  Granger's congruences (1989); Miné's octagons.
- Cranelift's aegraphs (Chris Fallin, 2022–2023): a side-effect skeleton with floating pure nodes.
- V8's move from Turbofan's sea of nodes to Turboshaft.

## 24 · Relation to the other plans

- `docs/MEMORY_SAFETY_PLAN.md` §6.3: PIR is MEM-004; signatures are MEM-005; stage B carries MEM-007,
  MEM-008, MEM-009 and MEM-027; the explicit allocation context is MEM-012; capacity facts are
  MEM-013; the interpreter's ledger is part of MEM-001.
- `docs/aif/RESEARCH_BUILD_LIST.md`: its items land first, on the AST; §19 says what each becomes.
- `docs/STRUCTURAL_LEVERS_PLAN.md`: lever 5 (devirtualisation) gets implementor-set facts; lever 3
  (compressed references) is a representation choice at PIR-L; teardown elision and release at last
  use are elaboration policies.
- `docs/ASYNC_PLAN.md`: §13.
- `docs/aif/spec/PIR.md`: the distribution half, P10.
