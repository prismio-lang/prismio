# PIR: Prismio's middle IR

The specification of PIR **as built** (2027-01-01). It is for someone changing the compiler. The code is the authority:
where this file and `src/` disagree, fix this file.

PIR is not the distribution format. [`aif/spec/PIR.md`](../aif/spec/PIR.md) designs that one (a `.plib` that ships
PIR instead of code), and it is not built (§19).

Section numbers are stable because source comments cite them.

## 1 · Where PIR sits

```
source → parse → sema → PIR → { plan, AIF } → lowering → steps → emission → LLVM IR
```

- **Sema** decides types and which values are move-only, and rewrites closures, function values and generics. PIR
  sees one concrete function at a time.
- **The builder** turns each checked function into a PIR graph. **The verifier** checks it.
- **The plan** (`pir/plan.psm`) is what the passes over the graphs decided, keyed by AST node: moves at last use,
  drops, stores that keep or end what they replace, settlements, delegated fields.
- **AIF** (`aif/pir_emit.psm`) reads its constraints and allocation sites from the graph.
- **Lowering** (`pir/lower*.psm`) turns a graph into a flat list of steps. **Emission** (`ir/pir_body.psm`) runs the
  steps, calling the expression and statement emitters of `ir/`.

Every function body is emitted this way. There is no second path and no switch: a function PIR cannot build or lower
is error **P1169**, a compiler bug.

## 3 · The layers of one function

| Layer | Question | Form |
|---|---|---|
| Regions | where control goes | a tree: `FN`, `BRANCH`, `ARM`, `LOOP`, numbered depth first |
| Spine | in what order effects happen | a list per region |
| Pure nodes | what a value computes | floating, hash-consed per function |
| Places | which memory a write can affect | a version chain per place |
| Modes | who releases what | `COPY`, `OWN`, `VIEW` on each value |

A function is a `PirFunc` (`pir/graph.psm`): flat columns indexed by `Int` ids for nodes, values and regions. Only
`graph.psm` appends to them. Ids are handed out in builder order, which is source order, so output is deterministic.

The node set is `PirOp`: constants, `UNARY`, `BINARY`, `CAST`, `WRAP`, `RANGE`, `IS_SOME`, `UNWRAP`, `EXPECT`; reads
`FIELD`, `ELEM`, `LENGTH`, `GLOBAL`; writes `FIELD_SET`, `ELEM_SET`, `PUSH`, `GLOBAL_SET`; new objects `STRUCT`,
`ARRAY`, `ARRAY_ZERO`, `COPY`, `SLICE`; `CALL`, `BRANCH`, `LOOP`, `EXIT`; ownership `TAKE`, `DROP`, `SETTLE`,
`DELEGATE`; and `DYN_MAKE`, `SPAWN`, `JOIN`.

## 4 · Regions, spines, ports and exits

### 4.1 · Regions

| Region | Source | Ports |
|---|---|---|
| `FN` | a function body | parameters in |
| `BRANCH`, with `ARM`s | `if`, `match`, `and`, `or`, `??` | the condition and consumed values in; merge values out |
| `LOOP` | `while`, `for`, `loop` | every outer value the loop carries, in and around |

Regions are numbered depth first, so those nested in `r` are exactly `r + 1 ..< regEnd[r]`. Finding a branch's arms and
asking whether one region is inside another (`pirWithin`) read that range; the verifier checks the numbering.

`region` and `scope` blocks are not PIR regions. Lowering marks them as steps, and AIF finds them in the source.
`expect` and bounds checks are single nodes that may trap (`PIR_MAY_TRAP`), not branches.

### 4.3 · The spine

Inside a region, nodes that touch memory, call, allocate or transfer control form a list in source order. A later pass
can insert a drop between two entries. Pure nodes are not on it.

### 4.4 · Exits

A region body is straight-line and leaves only through an `EXIT`, which names a port of this region or an enclosing
one and passes matching values: `RETURN`, `MERGE`, `NEXT`, `BREAK`, `FAIL`, `UNREACHABLE`. Drops live on exit edges.

### 4.5 · Ports

An owned value enters or leaves a region only through a port. The verifier enforces it.

## 5 · Pure nodes

A pure node has no region on the spine and is shared when its operands are the same. One that may trap is never lifted
out of the region it was written in, and runs there even when nothing reads it.

## 6 · Places and state

### 6.1 · Places

A place is a part of memory with its own chain of versions: `WORLD`, `FIELD`, `ELEMENTS`, `HEADER` (a length),
`GLOBAL`. There is no heap model at this level, so the object is the static type: every `Bag.items` is one place.
That is coarse and always sound.

### 6.3 · Versions

A read names the version it reads; a write makes the next one. A call whose effects are unknown writes `WORLD`, which
moves every place. `pir/verify_state.psm` checks that each place's versions form one chain along every path, and that
a join defines a version where its paths differ.

## 7 · Ownership

### 7.1 · Modes

| Mode | Rule |
|---|---|
| `COPY` | any number of uses |
| `OWN` | one consumer on each path |
| `VIEW` | any number of uses, of a value someone else owns |

The builder takes the mode from sema: owned where the type is move-only, consumed where sema marked a move or the
callee takes its argument. A parameter, a field, element or global read, and the result of a call that may view
something (`pir/summaries.psm`) are views. A value owned on some paths and a view on others is `own ?w`.

What an operation does with an operand is `BORROW`, `CONSUME` or `INOUT`.

The storage class (frame, arena, heap, counted) and whether anything is released at all are AIF's answer. **PIR says
where a value ends; AIF and codegen say how.**

### 7.2 · The rules

Comments cite these by label.

| | Rule | State |
|---|---|---|
| A1 | every `OWN` value has one consumer | counted by the verifier, not enforced; one known exception, in `test_411` |
| A2 | an owned value with no consumer gets a drop | the cases in §7.3, and the slots of §7.3a; not in the graph |
| A3 | a branch consumes per arm | arm drops |
| A4 | a loop threads its owned values | sema refuses the program first |
| A5 | a view keeps its base alive | `pir/rebind.psm` keeps the replaced value; a read after a call ended the base is P4145 (§7.8) |
| A6 | a `take` consumes the base and yields the value and a remainder | built |
| A7 | containers: a push consumes, an element read is a view or a copy, a store hands back what it displaced | built |
| A8 | calls: borrow takes a view, `sink` consumes and the callee ends it (§10.1b, §10.1c), `inout` comes back as a result | built |
| A9 | a copy is a new owned value | built |

### 7.3 · The ownership passes

PIR adds releases only where it can prove one; codegen still decides most of them.

`pir/elaborate.psm` answers where each owned value ends, or why it cannot. Two things use it: the releases of §7.3a, and
`pir/shadow.psm`, which compares the answer with what codegen released, for `--pir-coverage`
([the plan](../PIR_RELEASES_PLAN.md)). A release codegen emits that PIR does not place (`UNPLACED`) is a wrong graph or an unsafe
release.

| Pass | Decides |
|---|---|
| `take.psm` | a field or payload read from a local that is dead afterwards moves the value out (`TAKE`) |
| `drops.psm` | a temporary ends in its `and`/`or` arm; a binding ends on the paths that do not return it |
| `rebind.psm` | a reassignment may end the old value at the store, at the end of the block, or must keep it |
| `settle.psm` | a call that hands back one of its arguments releases the others (§7.5) |
| `delegate.psm` | a struct's `String` field is owned by its holder (§7.6) |
| `parts.psm` | whether a field, element or slice of a local outlives it |

`pir/run.psm` writes their answers into the plan. A planned move that codegen does not emit fails the build.

### 7.3a · Releases codegen leaves

An object codegen does not release, and whose end PIR knows, gets a hidden slot in the frame (`pir/objects.psm`): null at entry,
filled where the object is made, emptied where it is given away, released where it has ended. An empty slot releases nothing, so one
release serves paths that own the object and paths that do not. A release goes after the branch or loop the object lived in closes, at
each `return` it may still be there, and before its expression makes the next one. An object a loop carries has a second slot, for the
one of the turn before.

`ir/objects.psm` notes those places as codegen passes them and writes the code when the function is finished, skipping every object the
release record (`pir/releases.psm`) has. An object made once at the top level and never given away is released by value, with no slot.

No slot is given, and the object leaks, where a second owner or a hidden reader is possible: AIF counts it, puts it in an arena or has
no record of it; the call may have answered its argument; something it was only lent to keeps it; a loop may hold two; a task or a
foreign function has it. Where a `String` is lent to something that keeps it and codegen can copy it there, it does, and the
original keeps its slot.

### 7.4 · Views

Prismio does not reject a view; the compiler repairs it (SPEC §8.4). The repairs built are keeping a replaced value,
delaying its release to the end of the block, and parking in codegen.

### 7.5 · Settling at run time

`SETTLE` follows a call of an `exact` function that keeps nothing (§10.1a), over distinct local struct arguments that
are dead afterwards. Codegen compares pointers and releases the arguments that are not the result. It declines
counted, frame and arena values.

### 7.6 · Delegated fields

A struct `String` field that is never mutated, never given a borrowed value and never read out into a keeper gets
`DELEGATE`: the holder's release frees it.

### 7.8 · What PIR guarantees, and what it does not

A graph that passes the verifier is **well formed**, which is less than memory safe:

- Most values are released by AIF and codegen, from facts kept per name, type and allocation site. PIR has a `DROP`
  only for the cases of §7.3, and codegen may still decline one. The slots of §7.3a are not nodes either. So a leak or a double release can be made after PIR
  was checked, and the verifier cannot see it.
- What the program itself reads too late is in the graph. `pir/verify_ends.psm` finds it: once a call **ends** a value
  (§10.1b), nothing on any path may use it, a view of it, or a holder it is still in. Each value is followed forward
  from where it is made (`pir/gone.psm`), apart for where it lives and where it is gone. It also reports a part of a
  borrowed value being ended, and a view given to a `sink` parameter that keeps it, which may be sound (a counted
  element is).

A read after an end is a use after free in the **program**, not a compiler bug, and is error **P4145**, which names the
use and the release (`pir/ends_errors.psm`). It is raised right after the checker, so every command that checks a program
says it. That builds the program's PIR once more, and only where a function of the program makes a call that may release
an argument. A view with two owners is printed by `--pir-coverage` and not refused.

Not seen: a call through a function value, a value read back out of a container, an element at an
index that is not constant, and a value sent to a task.

## 8 · AIF over PIR

### 8.1 · Sites

Allocation sites and tiers are AIF's (`aif/`, `aifcore/`). Its constraints are read from the graph by
`aif/pir_emit.psm`, which keeps **one location per global**; a location per function was unsound.

### 8.3 · Takes

`pir/verify_take.psm` checks independently of `take.psm` that after a `take`, on every path, nothing uses the consumed
local or a view of it. Analysis, codegen and the AIF oracle all read the take sites.

## 9 · Facts

### 9.1 · Intervals

`pir/facts_ranges.psm` walks the lowered steps, in emission order, and finds which `+` and `-` cannot wrap and what
each `/` and `%` can be over. A loop head is widened until inductive, then narrowed once. `facts_contents` follows
local lists and arrays; `facts_locals` follows named locals. The arithmetic (`facts_rules.psm`) imports nothing of
the compiler, so the harness runs every rule over every small input. `facts_reductions.psm` marks float reductions.

### 9.2 · Refinement

A condition narrows the values it compares on the arm it guards.

**Loop guards are not PIR's.** Which bounds checks a preheader guard removes is decided from the syntax
(`ir/ranges.psm`, `ir/relations.psm`); `facts_guards.psm` only reports (§19).

## 10 · Summaries and signatures

### 10.1 · May a call answer a view

`pir/summaries.psm`: a least fixed point over the call graph. A callee not covered, a builtin or an extern without a
contract is assumed to.

### 10.1a · Parameter signatures

`pir/signatures.psm`, one record per function:

| Field | Meaning |
|---|---|
| `keeps[i]` | parameter `i`, or a view of it, may be reachable after the call other than through the result |
| `answers[i]` | the result may be parameter `i` or a view of it |
| `exact` | every `return` answers a whole parameter |

An unknown callee keeps and answers everything. A parameter stored and read back is `keeps`, not `answers`: a reader
that needs "the result is not this parameter" asks both. Read by `settle`, `delegate` and `parts`.

### 10.1b · What a call ends

`pir/ends.psm`: the parameters a function may release, a least fixed point. A parameter ends where the whole of it, or
what it was moved into, reaches `drop`, a channel's `send`, or a parameter another function ends. `sink` alone does not
say so here: this is who physically releases.

What the **program** may rely on is the contract, `pirTakenOf`: a `sink` argument is gone once the call is made, unless
every way out of the callee hands it on. P4145 reads that one, so reading an argument after a callee that only read it
is refused too. A `dyn` call ends what the trait takes as `sink`.

### 10.1c · What a callee releases itself

`pir/held.psm`. Where a callee only reads its `sink` argument, its caller releases it as the call returns, and nothing can
tell. Where the callee hands it on or drops it on some way out, its callers leave it alone and the callee releases it on
the others, through a slot (§7.3a). Every implementation reached through a trait object does so for what the trait takes
as `sink`, apart from the receiver, so a caller need not know which one answers. AIF is told by the constraints `drop`
makes, and a `String` read out of a holder is copied on its way in.

Not held, and so released as before or leaked: an enum, whose block a `match` may reuse; a parameter some call gives a
borrowed value that is no `String`; a callee whose result a `SETTLE` reads; an `async fn`.

A trait method has one signature, the join of its implementations' (`pir/methods.psm`). A function value has one too: it
borrows every argument, and a function with a `sink` parameter cannot be one.

## 11 · Types

`pir/types.psm` interns sema's `TypeInfo` into ids, so no pass after the builder reads a raw `Ptr`.

## 12 · Lowering and emission

`pirLowerFunctions` (`pir/lower.psm`) turns each function into `PirLowStep`s: `{ op: PirLowOp, ast, left, right }`. An
operand is the index of an earlier step, or `-(parameter + 1)`. The ops are in `pir/plan.psm`: computation and calls,
structured control (`IF`, `MATCH_*`, `LOOP_*`, `FOR_*`), ownership (`SCOPE_*`, `BIND`, `RELEASE`, `OWNED_RETURN`),
arenas and unchecked parts, and `STATEMENT`, a statement emitted over values handed to it.

A function is tried up to three ways (`pirLowerAny`):

1. **values:** locals are SSA values;
2. **named:** every `let` is declared under its name, for code that depends on names (collections in loops, debug
   builds, names given twice);
3. **named and borrowing:** a name that never owns what it holds is its slot.

In the named forms some loops are `WALK_LOOP` steps: `ir/stmt.psm` opens the loop, because hoisting and versioning
work by the names a loop reads, and runs the body's PIR steps once per copy.

Operators, stores, struct literals, `match` patterns and `spawn` are written by `ir/`'s emitters over values PIR
computed. The `pir/lower_*.psm` headers say which emitter each uses.

A `workload` declaration becomes one function (`ir/workload.psm`), lowered with `pirLowerDecl`.

## 13 · Tasks

`SPAWN` and `JOIN` are nodes. What a task or a future holds is released only where it is known to be joined first;
otherwise AIF treats it as escaped.

## 14 · The interpreter

`--pir-run` interprets `main` over the graphs (`pir/interp*.psm`). A value is one 64-bit word: a number, or a handle
to an object. It is the oracle `tools/pir_differential.py` compares compiled programs against, and it reports views
read after their place was written and uses of dropped objects (status 126). What it does not model ends the run with
`pir ineligible: <what>` (status 125).

With `--pir-coverage` as well, the run applies the ends of `pir/elaborate.psm`, and a use after one or a second end is a violation (status
126). `String`s and ends that take a flag are left out.

It is not a leak checker for the binary; use `--verify` for that.

## 15 · The dump

`--emit-pir[=<file>]` writes the canonical text: ids in builder order, one node per line, regions indented, a type and
mode on every definition, state versions on calls and accesses. It must be identical across two compiler generations,
so nothing in it may depend on an address or hash order.

## 16 · Changing PIR

### 16.1 · Rules

- A new `PirLowering` field gets a line in `pirLoweringStart`; a new `PirEmission` field gets one in
  `pirEmissionReset`. Both records are reused between functions.
- A shape lowering refuses is P1169 for a user's program. The corpus passing does not mean every program lowers: a
  new kind of program is where the next gap shows.
- Lower a shape from the graph. Do not re-walk the syntax under another name.
- A change meant to preserve behaviour must leave the emitted LLVM IR byte-identical (`tools/pir_emit_compare.py`).

### 16.3 · The verifier

`pir/verify.psm` runs on every build: the region tree, definition before use on the spine, exits matching their
ports, owned values crossing only through ports, no owned value made from a borrowed one, state chains
(`verify_state`) and takes (`verify_take`). A finding is a compiler bug and fails the build.

### 16.4 · Adding a node

1. `PirOp` and its columns in `graph.psm`; build it in `expr.psm`, `memory.psm` or `builder.psm`.
2. Teach `verify*.psm`, `dump.psm`, the interpreter (`interp_code`, `interp_nodes`) and `aif/pir_emit.psm`.
3. Lower it (`lower*.psm`), and add a `PirLowOp` only if no existing step carries it.
4. Run it in `ir/pir_body.psm` (or `pir_emission`, `pir_owned`, `pir_regions`).

## 17 · Flags and checks

| | |
|---|---|
| `--emit-pir[=<file>]` | write the verified PIR |
| `--pir-coverage` | what PIR builds and lowers, refusals, what the plan moves and drops, signatures, views with two owners (§7.8), each owned value nothing releases and why, where PIR ends each value against what codegen releases (§7.3) |
| `--pir-run` | interpret instead of compiling; with `--pir-coverage`, ending values where PIR says (§14) |
| `tools/pir_differential.py` | interpreter against binary (`test_287` is the known disagreement) |
| `tools/pir_emit_compare.py` | the IR of two compilers over the corpus |
| `docs/pir_impact/audit.py` | the leak ledger |

## 18 · Modules

| Files in `src/pir/` | Part |
|---|---|
| `graph`, `types`, `state` | the data |
| `builder`, `expr`, `memory`, `branch`, `loops`, `facts_names` | AST to PIR |
| `verify`, `verify_state`, `verify_take`, `verify_ends` (with `gone`, `ends_errors`) | checks |
| `summaries`, `signatures`, `ends`, `held`, `methods` | what calls do |
| `sources` | which values name one object, and who uses each |
| `take`, `drops`, `rebind`, `settle`, `delegate`, `parts`, `plan`, `run` | ownership and the plan |
| `lower`, `lower_*` | PIR to steps |
| `facts_*` | facts |
| `releases`, `leaks` | what codegen released, and the list of what it did not |
| `elaborate`, `shadow` | where every owned value ends, and that against `releases` |
| `objects` | the objects PIR releases itself (§7.3a) |
| `dump`, `interp*` | tools |

Outside it: `src/ir/pir_body.psm`, `pir_emission.psm`, `pir_owned.psm`, `pir_regions.psm`, `pir_debug.psm` (emission), `objects.psm` (the slots of §7.3a),
`src/ir/workload.psm`, and `src/aif/pir_emit.psm`.

## 19 · Decided, and not built

**Decided**

- **One middle IR, in Prismio, no MLIR.** Nested regions with exits and a spine, over a pure affine RVSDG (an early
  `return` threaded through every region), a CFG (loses the structure arenas, scopes and loop facts need) or a full
  sea of nodes (everything must be scheduled).
- **No borrow checker.** A view is repaired, not refused (SPEC §8.4), except one moved out of a borrow (P4116) and one
  read after a call released what it views (P4145, decided 2027-01-01).
- **Loop guards stay syntax passes** (2026-12-28). Over `tests/`, the benchmarks and the compiler, the syntax pass
  proves something in 410 loops; the graph's version matched 148 and proved fewer in 262. A replacement would cost
  several sessions and a soundness risk for no change a user sees.
- **The distribution format is put off** (2026-12-28). A `.plib` already ships each module's source, which generics
  are built from. Take it up when a library must ship without its source, or for many targets; the suggestion is then
  to keep generic bodies as source.

**Not built**

- Drop elaboration in the graph for every owned value: codegen's own releases, and the name guards that decide them, are still there.
- Witnesses other than the pointer compare in `SETTLE`.
- Specialisation contexts, the allocation context as a value, and a lower, storage-level PIR.
- Using more of the graph's facts to optimise.

What leaks because of this is listed in [`KNOWN_ISSUES.md`](../KNOWN_ISSUES.md).

## 20 · History

PIR was built in stages P0 to P10 from a plan, `docs/PIR_PLAN.md`. Comments and documents that cite a stage or a
§20.x section refer to its records and measurements, which stay readable at this commit:

```bash
git show e4bcec78:docs/PIR_PLAN.md
```
