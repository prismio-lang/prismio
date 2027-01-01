# Known issues

What is open in the tree being prepared as 0.3.0. **Only open items are here.** An item
leaves this file in the commit that fixes it; the commit message carries the evidence
(`git log` is this project's record). Anything described as a decision is one the project
has made on purpose.

Nothing below is unsoundness unless it says so. **Audited 2026-12-05** with the compiler at `b3d6ba4`:

- Every program of `../tests` and `pir_impact/probes` that prints a ledger was built with `--verify` and run: 421
  programs, **0 violations**, 43 still leaking (see [what the suite leaks](#what-the-test-suite-still-leaks)).
- The memory-safety, element-view and ownership entries were re-run, under AddressSanitizer where the claim is
  about memory safety. An entry that says **Not re-run** was not: its figures are from the date it names, or from
  the file this one replaced, and it should be re-run before anyone builds on it. Neither were the codegen,
  freestanding, allocator, concurrency, editor, toolchain and platform sections, whose entries carry their own dates.
- Examples are valid Prismio and, unless an entry says otherwise, are the programs that were
  measured.

| Area | What is in it |
|---|---|
| [Memory safety](#memory-safety) | **Unsound:** programs that compile and read memory that is not theirs |
| [Element views](#element-views) | Where a view of a Vec element is not the Vec and an index yet |
| [Ownership: leaks](#ownership-leaks) | What the suite still leaks, by cause, and the shapes that reproduce each |
| [The AIF analysis and its oracle](#the-aif-analysis-and-its-oracle) | Where the engine and the Python oracle disagree |
| [PIR](#pir) | What the PIR plan costs, leaves alone and refuses |
| [Codegen and performance](#codegen-and-performance) | Missed placements, a rejected literal form, curation and linkage limits |
| [Freestanding and the Linux kernel](#freestanding-and-the-linux-kernel) | Checks and copies the suite still pays for, and where the kernel work is tracked |
| [Language surface](#language-surface) | What the language does not do yet, and decisions worth knowing |
| [Diagnostics](#diagnostics) | What an error does not say yet |
| [Traits](#traits) | What the trait system deliberately leaves out |
| [Numeric types](#numeric-types) | What the wider and narrower number types cannot do yet |
| [Concurrency](#concurrency) | Task and channel limits |
| [Editor tooling](#editor-tooling) | What the language server and the index cannot answer yet |
| [The allocator](#the-allocator) | What the slab behind `rt_base_alloc` does not do yet, and where it is not built |
| [Toolchain, packaging and tests](#toolchain-packaging-and-tests) | The `ums` fixture, linking, `.plib` coverage, cross builds |
| [Platform](#platform) | Windows, WebAssembly and the VM-tested archives |
| [Measuring this compiler](#measuring-this-compiler) | Guidance that has prevented wrong conclusions |

The dated experiment records that source comments and some entries cite as
`aif/evidence/RESULTS-<name>.md` were removed on 2026-10-07. Every one cited here is in Git
history at `c9f71ef`: `git show c9f71ef:aif/evidence/RESULTS-<name>.md`
([`aif/README.md`](aif/README.md) has the listing command).

---

## Memory safety

**These are unsoundness.** None of the programs writes `import std.raw`, so each breaks the rule in
[`MEMORY_SAFETY_PLAN.md`](MEMORY_SAFETY_PLAN.md). 

### `--verify` does not see a `String` or `Vec` read of a freed block

The ledger records allocations and releases, and checks loads and stores through a typed pointer only. A release that
is legal in itself, with a read of the block by managed code afterwards,
counts as clean: the reassigned `String` that was stored in a struct and then freed (fixed 2026-11-29,
`../tests/test_452_string_binding_held.psm`) read `4 allocated, 4 released, 0 leaked, 0 violations` and printed
another String's bytes. A violation appears only when the second holder also releases. A fixture for this shape has to
assert the value, after allocating a block of the same size so the freed one is reused. Seeing it would take
instrumented loads (AddressSanitizer on the emitted IR); poisoning freed blocks changes the bytes read but reports
nothing.

A released **region** is different: on macOS and Linux its memory is made inaccessible, so any read or write of it
stops the program (`released_region` in the `aif` suite; run on macOS only so far). On Windows and freestanding
it is poisoned and held, which changes the bytes read and reports only through a typed pointer.

### A borrowed value handed back through a function value or a trait object is read after it is freed

2026-12-22. Storing a borrowed value, or a part of a `Vec` element, is refused by name (`P4134`, `P4140`) and after a
named function hands it back (`src/sema/handed_back.psm`). That pass does not follow a call through a function value or
a trait object, a function with no body in the program, or a value put into a container and read back out of it. Such a
store still gives one allocation two owners.

### What a `sink` parameter ends can still be read in three shapes

2026-12-23. Giving away what a call or `expect` hands back moves the original (`src/sema/handed_moves.psm`). These
compile and read freed memory, with `gone(sink a: String) { drop(a) }`; `--verify` sees none of them. Each needs a new
refusal.

- A `match` binder: `match e { E.B(s) => { gone(s) } E.A => {} }`, then `e` matched again.
- One value lent and given in one call: `two(s, s)` for `fn two(b: String, sink a: String)` that drops `a` and reads `b`.
- A field named before its holder is moved: `let n = c.name`, then `goneConn(c)`, then `n`.

Not followed at all: a call through a function value, a function with no body in the program, and a value put into a
container and read back out.

### A Vec or struct put in a second holder can be released by both

2026-12-23, the same on 0.4.0 before `handed_moves.psm`; AddressSanitizer reports each at scope end, and `--verify`
only the second. The first holder has to be a local of this function.

- A field into another struct of its own type: `let d = D { items: [1, 2] }`, then `let t = D { items: d.items }`, or
  the same through a function that takes it as `sink`. Into a different type it is released once.
- A struct element of a `Vec` into a tuple: `let t = (v[0], 1)` for a `Vec<C>` where `C` owns a `String`.

### An element of a `Vec` of optional structs keeps what was read

2026-12-07. SPEC §8.4 makes a reference to an element the `Vec` and the index. An element of a `Vec<N?>` is not: a
binding or a parameter keeps the one it read, in debug, release and under `--pir-run` alike. The use-after-free that
followed is closed by taking a count where `N` is reference counted, never given back for a binding, a field, a result
or a kept argument; making these elements follow the index is not built.

### A value whose field or element leaves it is not released

2026-12-08. A local that owns a call's result is released at the end of its scope. Where a field or an element read out
of it is returned, stored, assigned to another name or passed to a call that keeps it, it is not released at all, and
the whole value leaks. The check allows only the uses it knows keep a part inside, so any other use leaks too (`chainLetsPartLeave`, `src/ir/expr.psm`): `return same(c.item)`, `return v[0]` for a `Vec` of
structs. A field PIR can move out of the value (`return c.item`) is released once. Releasing the rest needs the part to
be moved out (more `take`s) or counted.

### A `Vec` built in an inner block and read into an outer local is not released

2026-12-26. `let mut row: Vec<Node> = []`, `row.push(..)`, then `best = row[0]` for a `best` declared
outside the block: the values are right, and the `Vec` and its storage leak, once per iteration in a loop.
A `Vec` that a call returned is released.

### A reassigned `Vec` local releases only the old value

2026-12-26, 0 violations. `let mut row = one(3)` then `row = one(4)`, where `one` returns a new
`Vec<Node>`: `--verify` reports `4 allocated, 2 released, 2 leaked`.

### An element argument is not followed into a value the callee builds

2026-12-07. An element argument is copied when another argument reaches its `Vec` and the callee may grow a `Vec`
through that parameter: a growing method on it or on a name bound from it, or a call that may, matched by name. A
callee that first puts the `Vec` into a struct of its own and pushes through that is not followed. A plain
parameter's `let mut` copy can still push where `v.push(x)` is refused.

### A slice of a global is not followed into the function that reassigns it

Re-run 2026-12-05. Slice lifetimes are checked inside one function (plan §3.3). `let s = g[0..<1]`, then a call that assigns the
global `g`, then `s[0]` compiles. In the one program measured (2026-12-03) `s[0]` read the old element and the
old storage was still allocated, so nothing was corrupted; that is not a rule anything enforces.

### A pointer kept where the compiler does not look outlives its `Block`

**Not re-run since 2026-11-29.** A pointer from `block.pointer` or `block.at(i)` is followed through bindings and calls (plan §3.3, §3.1). One
stored in a struct field or a `Vec` is not. A `--verify` build stops the later access (plan §3.2); a normal or
`-g` build reads released memory. The same holds for freeing an address from `alloc` twice, and a
`__builtin_mem_*` access at a raw address is checked in no build.

---

## What the PIR emitter does less well than the deleted AST walk did

- The `bytecode_interpreter` freestanding benchmark ran 1.04x the walk's instructions (2026-12-26), with the same
  checks and `nsw` marks: LLVM makes a jump table of PIR's `if` chain over `op`, and tested the common case first in
  the walk's.
- A literal table read at a stride that is not a power of two keeps its bounds check: PIR's facts follow only a
  power-of-two residue (`src/ir/strides.psm` follows any, and only seeds what calls pass and arrays hold).

## A value `if` over two named arrays of numbers

Run 2026-12-28. `let mut a = if (c) { x } else { y }` then `a[0] = 9` is error P1169. The deleted walk built it, and
the program stopped at run time.

## Element views

The rule is [SPEC 8.4](aif/spec/SPEC.md): a view of an element is the Vec and an index, and reads what is
at that index now. A `Vec` that stores its elements inline (a struct of plain data) follows it since 0.3.

### A field a boxed element points to keeps what was read

Run 2026-12-05. A struct held inside an element follows the index (`v[i].pos`); a `String`, a `Vec` or a struct the
element only points to is read once. After `let name = v[0].name` and a store over the index, `name` is the old one;
so is the binder of `match (v[0].shape)`.
Safe, for two reasons that are both leaks: an element that is not counted is parked until the `Vec` dies, and a counted
one is released at once but never releases what its fields own ([below](#a-counted-element-keeps-what-its-fields-own)). Whoever fixes that second
leak has to give these bindings the delay repair first ([`spec/PIR.md`](spec/PIR.md) §7.4), or `name` is freed under them. The
compiler's own build binds such a field in 3 places, `tests/` in 3, the hosted benchmarks in none.

### A view of a `String` element keeps its text

SPEC 8.4 makes every element view the Vec and an index. A `String` is a value that views a block, and `let s = names[0]`
keeps the text it read: after `names[0] = x` it still prints the old one, which is parked until the `Vec` dies. Safe:
text that is kept past the `Vec` is copied.
Measured 2026-12-05: the compiler's own build binds an element of a `Vec<String>` in 178 places, `tests/` in 27 and the
hosted benchmarks in 7, so following the index here changes what far more code reads than the struct cases did.

### A view crosses a call as a copy, or as an address

A result carries an address, not a Vec and an index, and so does a parameter unless it takes the view form
(PIR stage P5, [`spec/PIR.md`](spec/PIR.md) §20), so an element handed to a call otherwise keeps the element it was, even once the callee has
stored over the index (a counted one is held for the call, so it is still there to read).

A parameter takes the Vec and the index when it is a plain borrow of a struct the Vec stores boxed, a direct call
passes it an element or a binding of one, and its function:

- returns nothing, or a number, a `Bool` or a `Char`;
- only reads fields of it, or passes it on to a function of the program: it is not stored, returned, handed to the
  runtime, to a trait object or to a task;
- reads no struct, array or other field that lives inside it.

A struct held inside an element (`f(v[i].pos)`, or a binding while it holds one) is passed without its Vec, and so
is a binding that is both assigned and, anywhere under its name, given such a part.

A trait object's method, a `spawn` target, an export and a library function never take it, and an element read
through another (`rows[i][j]`) is passed without its Vec. Where an element a Vec holds inline would cross a call the
compiler passes a copy: a returned element, an argument whose `Vec` the same call can change (another argument is an
`inout` rooted at it, or it is a global), and an argument of the type the call returns, which the callee may hand
back. The copy differs from the view only if the element is written after it crossed. An element passed `inout` to
such a call cannot be a copy and is refused (P4115).

### Only a plain struct is refused on its way out of a borrow

**Deferred.** Moving a plain-data struct out of a borrow into longer-lived storage is refused (P4116),
because storing its address left two owners of it. Rust refuses every move of a value that is not
`Copy` out of a borrow. Measured on 2026-11-28 that would reject 188 places in `src/`, `std/` and
`ums/`, 56 in `tests/` and 5 website examples, most of them `return param` and `return self.field`
of values that are counted and sound today (E-PASS), so it was not taken. A `String`, a `Vec` and a
struct that owns memory move as before.

A `copyOf` written as `return self` does not copy a plain struct. The compiler copies such a struct
field by field and does not call `copyOf` for it.

## Ownership: leaks

### A struct type with values both in a region and on the heap never releases its `Vec` fields

One value of a struct made inside a written `region` and another of the same type made outside
it: the heap one's `Vec` field is never released. A loop of three such pairs and one more value
reports `15 allocated, 7 released, 8 leaked` under `--verify` (2027-01-01). Nothing is read
after it is freed. Since 2027-01-01 more values reach the heap: a bracketed call gives up its
region when a region opened further down would have taken its allocations.

### A payload binder read and then given away leaks

`if let Result.Ok(n) = make() { println(n.text); spawn take(n) }`, the same with `join c.send(n)`
or `v.push(n)` after another use, leaks the payload once under `--verify` (3 leaked for 3
messages). Nothing is read after it is freed. A binder whose only use is the hand-over is moved
out of its value and released once; move-at-last-use (`src/pir/take.psm`) declines the rest,
because it refuses a read whose value went to a call first, which is what keeps it from freeing
something a callee held on to. A `String` or struct payload is affected; a struct of scalars is
copied and is not.

### The plain arm of a view `if` is never released

`let e = if (c) { v[0] } else { N { name: text(99), x: 5 } }` follows the element of `v` while `v` grows,
and nothing under `e` is released. When the literal arm ran, a `String` it owns leaks (run 2026-12-28).

### An array a value `if` chooses releases none of its elements

Run 2026-12-28, `--verify`, as the deleted walk did. `let units = if (c) { [text(1), text(2), text(3)] } else { … }`,
where `text` builds a long String: the three the taken arm built are never released.

### A struct a call returned, only stored into, is never released

Run 2026-12-28, `--verify`. `fresh(k).s1 = value`, where `fresh` builds a struct: nothing names
the struct, so neither it nor what it holds is released (`pir.lower_owned`, `PIR_STORED_INTO`).

### A name that is given a borrow releases nothing it was ever given

Run 2026-12-28, `--verify`. `let mut s = text(1)` then `s = h.name`, or
`let mut op: String = v[0]` then `op = negated(op)`: one assignment of what the name does not own takes every release
under it away, so the Strings it did own leak.

### A `String` handed back by a call is not always released

Run 2026-12-08, `--verify`. A `String` element of a local that is returned through a call that hands it back
(`return same(o[0])`) is copied by codegen and the copy is leaked, one block per pass: the analysis decided the
result's owner before the copy existed. A direct return, a struct field and an outer binding are written as
`strClone` by sema and release. Likewise, a global given a call's result is given a copy whenever the callee may hand
an argument back and an argument may be someone else's text; where that call built new text, the original is leaked.
`materialise` as a PIR node, with the callee's signature, would own both.

### A `??` over a call that may return part of its argument leaks what it returns

Run 2026-12-28, `--verify`. With `fn highest(v: Vec<Reading>) -> String?` returning `v[0].sensor`,
`println(highest(v) ?? "none")` leaks the String: the call hands back a copy, the analysis reads the result as
possibly the argument's, and nothing releases it. It is the second example of the docs' *When to use Prismio* page.
`let s = highest(v)` first releases it.

### A second temporary after a call in the same statement is not released

`let n = measure(make(1)) + measure(same(make(2)))`, where `same` returns its parameter, leaks the second `make`
(re-run 2026-12-25). `irHoistOne` binds a temporary ahead of the statement only where nothing before it has an
effect. A temporary lent inside a `return` of a reference leaks for a related reason: the returned value could be a
part of it, so only a `return` of a number binds it.

### A result that may be the caller's own `sink` argument is not released

Run 2026-12-25. With `back(sink s) -> String { return s }`, the result of `back(s)` inside `fn g(sink s: String)` belongs
to `g`'s caller, so `g` does not release it (`../tests/test_701_handed_back_parameter.psm`; it used to, a double free).
Four shapes leak one block each for it:

- `take(some(s, k))`, where `some` hands back `s` on one path and new text on the other: the new text.
- `let mut t = back(s)` and then `t = make(2)`: the value assigned.
- The same `g` as a method called through a trait object, whose caller releases no `sink` argument.
- `take(back(make(2)))` in a program where another function drops what `back` handed it of its own parameter.
  `callFnResultHeld` answers for `back` as a whole, not for one call of it.

### A module-level value releases nothing

Run 2026-12-05. What a global holds has no owner that ends: not at exit, not when the global is assigned, and not
when a global `Vec` is cleared, so a loop that does either grows without bound. This is most of the suite's ledger.

| Program, over a `let mut g: Vec<String>` or a global `String` | allocated / released |
|---|---|
| 100 assignments of a fresh `Vec` to `g` | 301 / 0 |
| 100 rounds of `g.push(word(i))` then `g.clear()` | 102 / 0 |
| 100 assignments of a fresh `String` to a global | 101 / 0 |

Views rely on this. A binding of an element of a global `Vec`, or a parameter that is that `Vec` and an index, stays
readable after the global is assigned another `Vec` only because the old one is never released. Giving a global an
owner at assignment has to keep such a view's `Vec` alive first.

### A trait object's implementations are joined

A call through a `dyn` object is analysed as a call of any implementation the program builds an object from
(`src/aif/dynamic.psm`). So an argument that one implementation keeps is not released by the caller when the call
reaches another that does not, and a result that one implementation passes through from its argument is not the
caller's to release when another returns a fresh one. Measured 2026-12-03: with three implementations that keep,
drop and read a `sink` argument, 31 allocated, 23 released, 0 violations.

### A value reassigned after it was handed to `spawn` leaks

Codegen keeps what a local held whenever any `spawn` in the function is given it (`chainLendsToTask`,
`src/ir/expr.psm`), because a task may still be reading it at the store. It keeps it even where the task was
joined before the assignment: a join proved before the scope exits says nothing about the store.

### A value reassigned while a pointer into it exists leaks

The same rule for `&` and `&mut` (`chainTakesAddress`, `src/ir/expr.psm`): a local whose address the function
takes anywhere keeps what each assignment replaces, whether or not the pointer is read again.

### A `String` a task returns is never released

The join hands back an owned copy, and the analysis does not count a `join` result as a value anyone releases.
It leaks bound or not. Releasing it needs a rule for a task joined twice.

```prismio
fn label(n: Int) -> String { return "value ".concat(n.toString()).concat(" and more than fits inline") }
fn main() { scope { let a = spawn { label(1) }  println(join a) } }
```

`--verify`: 1 allocated, 0 released, 1 leaked.

### What a task was given is released only for some join shapes

Released: `join` on a local task on every path; `join f(x)` written as a statement's whole expression; a
`spawn` statement in a `scope { }`, or in an `if` inside one, that no `return`, `break` or `continue` leaves,
on names the block does not declare. Leaked: a task kept in a container, returned, or assigned rather than
declared; a `join f(x)` inside a larger expression; a `spawn` inside a loop or `match` in a `scope`. Each
also keeps everything else the same allocation sites make.

### A task whose result may be an argument leaks its arguments

Nothing ties a `join`'s result to what the task was given, so where the result may be an argument or view one,
the arguments are never released (`pirCallAnswersArgument`, `src/pir/signatures.psm`), nor is anything else
their allocation sites make. That covers a callee that answers a view or has a `sink` parameter. It also
covers one that is given a struct or container and answers a struct or container that PIR's parameter records
say may hold it: the records take any builtin call to keep and answer what it was passed, so
`fn f(j: Job) -> Box { return Box { name: "hi-".concat(j.label) } }` leaks `j` although nothing of it is
kept.

### The analysis and its oracle disagree on some task programs

`tools/aif_differential.py` reports different site counts for a program that spawns an `async fn` whose
result is its argument, and for `tests/test_638_task_argument_release.psm` (literal strings: 9 in the
compiler, 3 in the oracle). Run 2026-12-24; the same numbers without that day's task changes. None of these
programs is in the differential's source list.

### A `sink` parameter dropped on only some paths leaks on the others

`fn f(sink s: S, n: Int) { if n > 0 { drop(s) } }`: the caller leaves `s` to `f`, which releases it only when
`n > 0`. Run 2026-12-05: three calls, two releases. A temporary `Vec` that is sliced in an argument is
likewise not released (`total(made()[0..<2])`, `tests/test_522_slice_lifetimes.psm`: 1 block).

### A local moved on some paths only is not released on the others

A `String` built in a loop and pushed on one branch, only read on the other, is never released on the
other: five turns of `let part = "…".concat(i.toString())` with `if i % 2 == 0 { parts.push(part) }` leak
2 blocks (run 2026-12-26,
`armed` in `tests/test_824_pir_stored_values.psm`).

### A view assigned to an owning local leaks the value it replaced

Run 2026-12-05: `let mut last = make(100)  for step in 0..<40 { last = slots[step % 4] }`, where `make` builds a struct
holding a `Vec`, leaks the 3 blocks of the first value ([`GRAPH_CHURN_FINDINGS.md`](GRAPH_CHURN_FINDINGS.md)).

### A counted element put into a field, a global or a result may never be released

Each such store takes a count (PIR stage P6). A struct on the heap gives it back when it releases the field.
A struct on the frame releases no counted field, a module-level value releases nothing it replaces, and no caller
releases a returned element, so the element's own block then outlives its Vec. The compiler's own build takes such a
count in 4 places; no program of `tests/` or the hosted benchmarks did before `test_543`.

### A field read into a second holder is never freed

Where a reference-counted struct is read out of a field and put into a `Vec`, a field, a module-level value or a
result, or passed to a call that may keep or return it, it is pinned: no release reaches it afterwards
(PIR stage P6). A count would turn the releases of holders that never took one into real frees. The compiler's
own build and the hosted benchmarks have no such read; in `tests/` only `test_544` does.

### A counted element keeps what its fields own

Run 2026-12-05. Releasing a counted element frees the struct and not the `String` or `Vec` its fields hold: 100
rounds of an element pushed into a second `Vec` read `600 allocated, 500 released, 100 leaked`, the names.

Views rely on this. A `String` or `Vec` field read out of an element that was read again at its index (a binding, or a
parameter that is the Vec and the index) stays readable after another store only because those fields are never
released. Releasing them has to keep such a view alive first ([`spec/PIR.md`](spec/PIR.md) §7.4).

### A counted element a call may keep stays counted

Run 2026-12-05. A call holds a counted element it is passed, and never lets go where the callee hands the element or a
view into it back, where the analysis says it may keep it (a field, a global, a container, or handed back through
another function), or where the call starts a task: one struct per such call is never released
(`tests/test_539_counted_element_arguments.psm`, `tests/test_540_counted_element_indirect_calls.psm`).

### A node read out of a cycle-managed field is collected while still held

**Unsound.** Measured 2026-12-26 under AddressSanitizer; on 2026-12-28 the program below hangs, and under `--verify`
stops with `release of a pointer that is not live`. A read takes no
count, so the collector frees the cycle while a local still holds one of its nodes. Read out of a `Vec`
element, the local holds the `Vec` and this does not happen (`src/sema/keep_views.psm`); a struct local
has no such hold:

```
import std.io
extern fn node_to_ptr(n: Node borrow) -> String alias
extern fn ptr_to_node(p: String borrow) -> Node alias
extern fn cyc_collect_now()
struct Node { id: Int, peer: Node? }
fn build() -> Node {
    let a = Node { id: 1, peer: none }
    let b = Node { id: 2, peer: none }
    a.peer = ptr_to_node(node_to_ptr(b))
    b.peer = ptr_to_node(node_to_ptr(a))
    return a
}
fn main() -> Int {
    let mut last: Node? = none
    if (true) {
        let v = build()
        last = v.peer
    }
    cyc_collect_now()
    println(expect(last).id)
    return 0
}
```

Delete `b.peer = ...` and it reads correctly, only because of the leak below: releasing a dead node's edges has to
come after such a read is counted or pinned.

### A cycle-managed struct releases neither an edge that closes no cycle nor its own buffers

Measured 2026-12-26 with `--verify`, 0 violations in both.

- `cyc_release` reaching zero frees the object without releasing what its cyclic fields point at. In
  `tests/test_52_aif_cycle_collector.psm`, delete `b.peer = ...` from `build_cycle`: the node `a.peer`
  points at keeps the dead node's count and is never freed. A release on death needs every traversed
  edge to be a counted one, and `aif_field_is_counted` can answer no for a field the collector
  traverses. It also needs the entry above fixed first.
- No release function reached `cyc_set_type` in any shape tried (a `String`, `Vec<Int>`, `Vec<Node>`,
  struct, optional struct or enum field), and the `String` and `Vec` buffers leaked. If one ever does
  reach it, the generated release frees the payload pointer, and the block starts `CYC_HDR` before it.

### Which of these PIR takes

Most of what is open here is ownership that the analysis decides per name, per type or per function and that
[PIR](spec/PIR.md) decides per value and per path. Fix these there, not with another special
case in `src/aifcore/` or codegen. The stage is the plan's; a row with two names both. What is left of P5 and P6, and
P7 and P8, are planned for 0.4. Of the
[memory safety](#memory-safety) entries, the field inside a counted element is P5's, the pushed field, the field copied
into a global and the stored or returned element are P6's; the rest are
[`MEMORY_SAFETY_PLAN.md`](MEMORY_SAFETY_PLAN.md)'s or undecided, and a slice that outlives its `Vec` is to be a
compile error (§3.3), not a repaired view.

| Entry | PIR mechanism |
|---|---|
| [Element views](#element-views): a slice or field of a boxed element, a `String` element, a view across a call | places and view repair (P5), views passed as `(handle, index)` |
| A field or element displaced while a view may be live; a container field that parks | delaying the displaced value's drop, §7.4 (P5: done for reassigned locals, not for elements or fields) |
| A reassigned binding that releases nothing (an enum, or a binding another may still name) | witnesses (P6) |
| The argument a pass-through function does not return; a result handed back and then stored | `settle`, signatures (P6) |
| A literal on the right of `and`/`or`; a view of a binding kept past its block | arm drops (P3's remainder), *materialise* (P5) |
| Per-type field keys, a struct literal bound ahead of a call, a counted owner's shared sites | field keys per object, §8.2 (P6/P7) |
| A module-level value releases nothing | one location per global in the analysis (P7), and an owner at exit and at assignment, which no stage owns yet |
| Library producers sharing one allocation site | sites per instance, §8.1 (P9) |
| A literal beside owned values in a field or container | `clone` nodes (A9), `tag` witnesses (P6) |
| [A value whose field or element leaves it](#a-value-whose-field-or-element-leaves-it-is-not-released) | `take` through calls and arms, or a count (P6/P7) |
| [An empty `Vec` made in an argument](#an-empty-vec-made-in-an-argument-is-never-released) | per-path ownership of call temporaries (P5/P6) |
| A task's result through its handle | the holder owns it, `delegate`, §13 (P6) |
| An argument stored on some paths only | per-path ownership, `take` (P5/P6) |

### What the test suite still leaks

`python3 docs/pir_impact/audit.py`, 2026-12-08: **9,249 leaked blocks in 57 programs, 0 violations** (13,355 in 62
under the since-removed `--pir=off`). It was 6,262 on 2026-12-07: the difference is almost all fixtures added since, `test_560` (2,820)
and `test_559` (250), which pin shapes that now leak where they read freed memory.

| Program | Leaked | Cause |
|---|---|---|
| `test_511_global_vec_across_functions` | 4,232 | [A module-level value](#a-module-level-value-releases-nothing). |
| `test_560_field_outlives_owner` | 2,820 | [A value whose field or element leaves it](#a-value-whose-field-or-element-leaves-it-is-not-released) is kept whole, on purpose. |
| `test_559_element_text_leaves_its_owner` | 250 | [A `String` handed back by a call](#a-string-handed-back-by-a-call-is-not-always-released). |
| `test_321_field_store_parks` | 300 | A field store whose displaced value a view may still be reading keeps it, on purpose. |
| `test_541_element_parts_follow` | 244 | Elements of a counted type shared with a global, and the entries on counted elements above. |
| `test_551_string_outlives_owner` | 140 | [Copies of a `String` that left its owner](#a-string-copied-where-it-leaves-its-owner-is-not-always-released). |
| `factory_shared_once` (probe) | 200 | One shared element makes a whole factory leak (P6). |
| `test_407_drops_declined` | 146 | The shapes the PIR plan must decline (pinned). |
| `test_544_counted_field_stored`, `test_543_counted_element_stored` | 95, 102 | [A field read into a second holder](#a-field-read-into-a-second-holder-is-never-freed) is pinned; [a stored element](#a-counted-element-put-into-a-field-a-global-or-a-result-may-never-be-released) keeps its count. |
| `test_58_region_serves` | 100 | Values that escape their `region` fall back to the heap and are not released (pinned). |
| `test_539_counted_element_arguments` | 112 | Counted elements shared with a global, and the two entries on counted elements above. |
| `test_537_boxed_element_views` | 84 | Elements of a counted type shared with a global. |
| `test_352_global_store_escapes`, `test_515_bare_global_containers` | 60, 25 | [A module-level value](#a-module-level-value-releases-nothing). |
| `test_529_trait_object_ownership` | 59 | [A trait object's implementations are joined](#a-trait-objects-implementations-are-joined). |
| `mixed_frame_heap_binding` (probe) | 50 | A binding that holds a frame value and heap values (P6). |
| `test_536_reassigned_view_dies` | 38 | The shapes whose release must be declined. |
| `test_540_counted_element_indirect_calls` | 34 | The same, through a trait object, a function value and a task. |
| `test_546_optional_element_held`, `test_545_string_into_global_copied`, `test_558_borrowed_text_into_global` | 28, 8, 8 | A held element of a `Vec<N?>` keeps its count; a `String` copied into a global is never released. |
| `test_269_struct_pass_through_escapes` | 9 | [The argument a pass-through function does not return](#the-argument-a-pass-through-function-does-not-return-is-leaked). |
| `test_185_view_outlives_binding`, `test_186_view_pushed_directly`, `test_53_aif_views` | 8, 8, 7 | A view that outlives its base's binding keeps the base unreleased. |
| `test_453_string_binding_aliased` | 8 | A reassigned binding something else may hold. |
| the rest | 7 or fewer each | |

The first group's fix is an owner for a global. *View outliving its base* needs **copy-on-escape**, materialising the
view when it leaves the base's scope; for those fixtures the current behaviour is the safe direction and is pinned.

### A struct returned by a helper that wrapped its argument leaks one block

```
struct Pt { x: Int }
struct Holder { f: Pt }
fn mk(sink f: Pt) -> Holder { return Holder { f: f } }
fn main() -> Int { let h = mk(Pt { x: 1 })   // 2 allocated, 1 released, 1 leaked
    return 0 }
```

Found 2026-12-02 through `std.iter`: every adapter wraps an iterator and a closure, so a chain of `n`
adapters leaks `n` blocks (a closure with no captures is 0 bytes). Not unsafe: 0 violations.

### An argument a helper stores in its own type on some paths only is leaked on the others

```
enum Chain { Tip(String), Link(Chain) }
fn maybe(next: Chain, wrap: Bool) -> Chain {
    if (wrap) { return Chain.Link(next) }
    return Chain.Tip("fresh")                  // `next` is released by nobody
}
```

A value that a function makes a child of its own type belongs to the new parent, so the caller does not release it.
The question is asked of the function, not of the path taken. 10 calls down the unstored path leak 20 blocks (re-run 2026-12-05).

### A reassigned enum binding whose values are never read leaks them

```
struct A { n: Int }
enum E { C0(A), C1(A) }
fn pick(w: Int) -> E { if (w == 0) { return E.C0(A { n: 1 }) } return E.C1(A { n: 2 }) }
fn main() -> Int { let mut cur: E = E.C0(A { n: 9 })  for i in 0..<3 { cur = pick(i) }  return 0 }
```

`--verify`: 3 allocated, 0 released (re-run 2026-12-05). The initial value is built on the frame and the later ones on the
heap, so nothing releases what an assignment replaces; PIR's witnesses or storage agreement (P6) are what close it. A
function value reassigned the same way releases all of them (2026-12-04).

### The argument a pass-through function does not return is leaked

```
struct Point { x: Int, y: Int }

fn pick(a: Point, b: Point) -> Point {
    if (a.x > b.x) { return a }
    return b
}

fn main() -> Int {
    let mut best = Point { x: 0, y: 0 }
    for i in 1..<5 {
        let cand = Point { x: i, y: i }
        best = pick(best, cand)
    }
    return best.x
}
```

`--verify` reads 5 allocated, 0 released. Bound in the scope that made the arguments
(`let r = pick(a, b)`) the call is clean (2 allocated, 2 released), and so is a result held in
a struct field: both arguments are released where they were made, and `r` is an alias
(`../tests/test_268_struct_pass_through.psm`). When the result *outlives* that scope (returned,
pushed into a `Vec`, assigned to an outer variable, carried round a loop) the arguments' escape
is lifted past it, which is right for the one that comes back and a leak for the other. Which
one that is is a run-time fact, so the fix is not a better fact but a guarded release: free each
argument, and the value an assignment displaces, unless it equals the result. It touches the
engine, the codegen drop list and `tools/aif_oracle/aif.py`, and it must come with a
`--verify` fixture, because the failure direction is a double free.
`../tests/test_269_struct_pass_through_escapes.psm` pins the current count.

### A literal on the right of `and`/`or` is never released

```
for i in 0..<100 { if (n > 5 or [word(i), word(i + 1)][0].length > 0) { println("x") } }
// 202 allocated, 2 released, 200 leaked (`word` returns a heap String; `n` is read at run time)
```

The right operand runs only sometimes, so a binding hoisted ahead of the statement would run always, and the finder
stops there (`irFindBorrowedTemporary`). An element or a field read off a temporary *call result* there is released
(`test_406`, `test_254`); the elements of a literal are not. Closing it means a release on the path that evaluated
the operand, not a hoist.

### A frame array frees none of its elements

```
let a = "a string long enough for the heap"
let arr = [a.concat("!"), a.concat("?")]   // 2 allocated, 0 released, 2 leaked
```

Both strings leak, and `[a.concat("!"), "lit"]` leaks the one. Nothing tears down an array
literal's owned elements at scope exit, and releasing all of them would be wrong the other way:
`[name, "lit"]` holds a binding freed on its own and a literal that was never allocated. A
release has to know, per slot, whether the element was an owned temporary. Map literals were
first lowered through two of these arrays, which is why a literal holding a computed String
key is built by one `mapPut` per such key (`../src/sema/maps.psm`).

### A pass-through result in a struct field is never released

```
fn through(m: HashMap<String, Int>) -> HashMap<String, Int> {
    m.set("a-key-longer-than-twelve-bytes", 4)
    return m
}
let inv = Inventory { counts: through(mapNew<String, Int>()) }   // 7 allocated, 0 released
let m = through(mapNew<String, Int>())                           // 7 allocated, 7 released
```

Bound to a `let`, the same call is clean. A map literal holding a computed owned key is clean in both places
now: `return { p.concat("-long-suffix-over-twelve"): 1 }` and the same literal in a struct field both read 18
allocated, 18 released, and a 14-entry literal of computed keys reads 77 and 77 (**Re-run 2026-12-09**; they read 9
and 8, and 9 and 0, before).

### A container field parks what it displaces, unless it is proved closed

```
struct Cache { items: Vec<String> }
fn refill(c: Cache) { for i in 0..<20000 { c.items[0] = word(i) } }    // 552 bytes live at the peak
public struct Open { public items: Vec<String> }                       // 749 KB: a public field parks
```

An overwrite or a removal releases the element it displaces at once for a Vec that is a fresh local of
one function whose elements nothing can view (`../src/ir/overwrites.psm`, `semaRemovalVerdict`), and, since
2026-11-14, for a **closed column** (`../src/ir/columns.psm`): a private `Vec` field of owning elements
(a `HashMap`'s two columns, a `HashSet`'s, any struct's) that the module's own code uses only as the
first argument of a list builtin, whose every `list_get` is consumed where it stands (a `copyOf`, a call
that answers a scalar or a new value and does not keep it, a scalar operator or field read, or a `let`
whose scope holds no store into the column), and that nothing a view is live across can store into (a
call graph over the module, exact because a closure is a struct and a `call` function). Every other
store and removal parks the element until its Vec dies, because `let n = v[i]` is a view and `v[i] = x`
may run while `n` is read. The ledger ends balanced, which is why `--verify` reads 0 leaked, but a loop
that keeps replacing holds everything it ever stored.

`PRISMIO_COLUMN_TRACE=1 prismio build x.psm` prints each column's verdict and the first use that kept it
open. What keeps one open: a `public` or `internal` field; the column passed to a function, bound, sliced
or returned (so `pop`, `removeAt`, `sorted`, `retain` and the other `std.core.vec` functions over a field keep
it parked: they are Prismio functions taking the Vec); a bound view still read after a store; a view
passed to a function that stores into the column; a Vec that did not come from a literal, `list_new` or
an owning call (a column built from a parameter). Field stores *through* an element (`c.items[0].name =
x`) are a different store and still park. The unproved case is never unsafe, only parked.

### A field or element read off an owned temporary leaks only when the ownership proof is lost

`make().name`, `make().inner`, `makeVec()[1]`, `makeVec()[0].name` and `makeVec()[0] == "x"` used to leak the
temporary, and are released now. In a statement head a String, `Vec` or struct field or element is bound ahead of
the statement like a hand-written `let` (`irFindBorrowedTemporary`); a String comparison, a scalar field and a
scalar element release the temporary themselves once they have read it, which is what reaches the right of `and`/`or`
and a loop condition, where nothing can be bound ahead (`__builtin_string_eq`, `generateMemberAccess`, `list_get`).
What is left is never unsafe, only a leak:

- A view of a temporary read in a place that is neither a statement head nor a comparison, a scalar field or a scalar
  element on the right of `and`/`or` -- a String passed on from there, say, or an enum payload -- is still a leaked
  temporary.

### A struct literal argument is bound ahead of the call, for a Prismio callee

```
public struct Person { name: String, age: Int }
let d = dup(Person { name: word(1), age: 1 })       // was 4 allocated, 3 released
people["ada"] = Person { name: word(23), age: 37 }  // was 1 leaked per store; also [Person { ... }]
```

Per-type field keys left the literal's `name` with no owner whenever a callee cloned a `Person.name` into
another `Person` ([A struct on the frame](#a-struct-on-the-frame-some-field-shapes-still-leak), second
bullet), and the cause is still there: the program reads clean because the literal is now bound first
(`irStructLiteralArgIsHoistable`), the shape that always was. A callee that is not a Prismio function (a
builtin or an extern) is left alone: `list_push(v, Person { ... })` builds the struct in the list's slot,
and a binding would put the allocation back. The fix for the key itself, per-site rather than per-type
fields, is the engine work `thetaFields` gestures at.

### Assigning a struct field releases the value it replaces only where no view can be live

```
let p = Process()
p.program = process.args[0]
p.arguments = ["x"]            // 3 allocated, 3 released
```

An assignment `r.f = x`, `v[i].f = x` or `r.v[i].f = x` releases the list it displaces when the
removal verdict's "no view can be live" proof holds (`../src/ir/overwrites.psm`, the same proof a
`v[k] = x` overwrite uses; `test_320` and `test_321` hold both halves, and `COLLECTIONS.md` 1e is the
proof's origin):

- the root `r` (or `v`) is a local made by a struct literal, by a call whose result this function owns,
  by `expect` of a received value, or by a fresh `Vec`, and is never assigned as a whole;
- no binding that may hold a view of it is returned, assigned, captured, or passed to a callee that
  keeps it -- the root itself may be moved on (sent, returned, pushed);
- `x` mentions none of those bindings, so it is not the value being released;
- none of them is live at the store.

The first assignment to a fresh local is also released by the older syntactic rule
(`irMarkDisplacedFieldStores`, `../src/ir/expr.psm`), and the type must be reclaimed and release the field
as a list (`fieldStoreReleasesDisplaced`, `../src/ir/stmt.psm`): a type nobody reclaims keeps its field
values' owners, so freeing one there would be a second free.

**Still leaks**, each declined on purpose:

- the root is a parameter, a global, an alias, or any value this function does not own;
- a view is live across the store (`let old = b.items` then `b.items = ...` then `old` is read), or the
  new value is built from the old one (`b.items = f(b.items)`);
- a field that is a String, a struct, an array, a counted field, or a list the type does not release.

### A struct on the frame: some field shapes still leak

A struct that does not outlive its function sits in a stack slot (T0) and
releases what its fields were given. Still open (the first two re-run 2026-12-05):

- **A new struct stored through `inout` into a reference field** (2026-12-04, re-run). One block, 0 violations.
  Until that day it leaked only when the callee did not also bind the holder; it leaks either way now.

  ```prismio
  struct Point { x: Int, y: Int }
  struct Holder { point: Point? }

  fn put(inout h: Holder, n: Int) { h.point = Point { x: n, y: 0 } }

  fn main() -> Int {
      let mut h = Holder { point: none }
      put(h, 41)
      return expect(h.point).x - 41
  }
  ```

- **A struct that owns memory, returned by a call and assigned into an embedded field** by a callee: the field
  takes a copy and the temporary is not released (one that owns nothing is, since 2026-12-04).
- **One function's use of a field changes every function's.** Field keys are per type, not per
  object, so `let before = bag.items` anywhere raises the escape of every value any `Bag` holds
  in `items`, and each function's temporaries there lose their owner.
- **A `let mut s = "lit"` that is not an owning accumulator** (so the literal is not cloned),
  later given both an owned value and an unowned one that is not itself a literal source, and
  returned. See `keyMayReturnUntracked` in `../src/aifcore/`.
- **A reassigned binding whose value something else may hold releases nothing.** `irOwningAccumulator`
  (`../src/ir/expr.psm`) declines a binding that another binding may still name at a later assignment, that is
  returned through a call, or, when it is given a literal or a `+` result, that may reach a field or a container.
  Its literals then stay static, but its `+` and call results have no owner: 8 blocks in
  `../tests/test_453_string_binding_aliased.psm`, 1 in `../tests/test_452_string_binding_held.psm` (2026-11-29).
  The flow question joins every caller of a shared callee, so it can decline a binding nothing holds. Where a later
  `let` is what takes the value, the PIR plan now releases it when that binding is dead by every store (P4); the rest
  take per-value ownership at the store (a copy there, or a drop flag).

### Library producers share one allocation site

**Not re-run.** A site is per function, not per instance, so every `concat` in a program is one
site and its ownership is decided by the whole program. `StringBuilder` storing `concat`
results in its Vec field once made every `concat` result passed straight as an argument go
unreleased in any program that imported `std.fs` and `std.string` (`test_184` leaked 2,165 of
4,073). It copies through a helper of its own now and `concat_argument_probe.psm` pins that
shape, **but the sensitivity remains**: a program that stores `concat` results in a container
field of its own can change what is released elsewhere. `toUpper` and `toLower` are written out
as two bodies for the same reason (one shared `strCaseConverted` leaked 30 more strings in
`test_205`). **The fix is context-sensitive sites for library producers** (`MEMORY_SAFETY_PLAN.md`
§6.3); the same fix would split `vecOf`'s sites (see [Codegen](#codegen-and-performance)).

### A value a function hands back, once stored, is counted and leaks

A call to a function that may return its parameter answers a view of the argument
(`src/aifcore/pass_through.psm`), which is what stops `b.push(id(x)); a.push(x)` from being a
double free. The price is precision, in the leak direction, wherever the argument is one something
else could name (a binding, a field, an `??`; a call result or a struct literal handed straight in
is not):

- `let s = big(i); v.push(same(s))` over 100 iterations leaks 100 strings (the push copies, and the
  original has no owner), even though `s` is never used again.
- A struct that owns a `Vec` goes to the counted tier, which cannot release it.
- **The answer is per function, not per call.** One named argument anywhere makes every caller's
  result a view (`test_186` leaks 8 for `unwrapOr`).
- **A counted owner takes the shared sites of its fields with it.** One literal site serves every
  `Vec` literal of an element type, so one struct stored twice through a pass-through, holding a
  `Vec<Int>` literal, stops every `Vec<Int>` literal of that shape being released (355 blocks
  instead of 5 in `../tests/test_405_pass_through_two_owners.psm` before its control types moved
  to `I64`). The same happens, and did before, to a struct held twice through an element read.
  Context-sensitive library sites would end it.

### Struct fields that may hold a string literal are never released

Re-run 2026-12-05 on a field defaulted to `""` and then replaced three times: 3 allocated, 0 released. `Process()` defaults `program` to `""`, and a field a program ever stores a
literal into must not be freed (that was unsoundness, fixed at the cost of a leak). So
`Process.program` never frees an owned name, nor does any such field. Promoting the literal at
the store would reclaim it, but is not sound across a `.plib`: `Process()` is in
`process.plib`'s bitcode, compiled before any program decided the field is released. Each
`Process` given an owned program name leaks that one string.

### A container that may be handed a string literal releases none of its elements

Re-run 2026-12-05 (5 of 13 blocks leak over five pushes). `keep.push(optionOr(x, "fallback"))` may push the literal itself, and a
teardown would free `.rodata`; `containerMayHoldUntracked` declines the element release,
which leaks the owned ones. A literal written at the push is copied in and does not count, nor
does a String view. Copying at the push whenever the pushed value may be untracked would close
it.

### Two shapes of passing a result straight on still leak

- **A temporary whose callee returns a view of it, evaluated after another call in the same
  statement.**

  ```
  total = total + b.length + same(make(i)).length   // over 100 iterations: 100 allocated, 0 released
  ```

  `irHoistBorrowedTemporaries` gives such a temporary a binding only where that reorders
  nothing, and `b.length` is a call evaluated first. A purity fact about the earlier call would
  let it move; nothing computes one.
- **A view of a binding kept past its block.** *(Not re-run beyond the two tests.)*
  `keep.push(optionOr(o, d))` and `outer = optionOr(o, d)` keep the binding alive, which leaks
  it where it used to be freed under the view. Copying the view into the keeper at that point
  would make it clean (`../tests/test_185_view_outlives_binding.psm`, `test_186`).

### A function that returns a view of its argument: the fact does not survive indirection

**Not re-run.** `strSubstring(owned, 1, 4)` is clean, but a function that computed its bounds
through another call and then returned `strSubstring(s, a, b)` read 1 allocated / 0 released,
because the caller's drop of `owned` was declined and the view that declined it took nothing.
The rule that avoids it is the one in the header of `../std/string/basic.psm` (a producer allocates
its own result); `strScalarSubstring` and `strTruncateToWidth` copy for this reason. **Not
established:** why the inference reaches `strTrim`, which loops and then returns a view, and not
a function that passes its parameter to another one on the way.

### A Vec that owns its elements: three places a displaced element still leaks

**Not re-run.**

- A *counted* element displaced under CYCLE (the count, not the list, decides).
- Every list the analysis declines to give an owner: a literal bound to a name before the push
  (`let s = "..."; v.push(s)` on two lines, which may still be `.rodata`), or an element read
  stored back into a list (`v[0] = v[0]`, a second holder). Making these owned needs the analysis
  to prove the copy, not the runtime to guess it.
- **A Vec holding a counted and an uncounted element of one type leaks the uncounted one.**
  `list_push(ys, mk())` beside `list_push(ys, Tag { ... })`, where `mk`'s site is counted and the
  literal's is not, reads 8 allocated / 6 released / 2 leaked (2026-09-18; **not re-run**: both sites
  came out counted in the shapes tried on 2026-12-03). Teardown releases every element one way.

### The Vec/Map ownership model gives up on a shared container type

**Not re-run.** Element keys are per container *type*, so one `Vec<String>` whose element is
handed out anywhere in the program makes every `Vec` of those strings a non-owner that releases
nothing either way. A removal therefore releases at once only for a Vec no other allocation site
touches (`test_161` keeps its Vec alone in its file for that reason).

### UMS resolution releases nothing it allocates

**Re-run 2026-10-26 on the lexer alone**: `umsLex` over the repository's own `build.ums` (8 KB), 60
times in one program built with `--verify`, ends with 1.2 MB live and nothing released of what the
tokens held; a micro program (`struct Tok { kind: Int, value: String, offset: Int }`, a lexer struct
whose `tokens: Vec<Tok>` is pushed through `self` and returned as `lexer.tokens`) leaks one 24-byte
block per token, 13,140 over 60 calls. A process that loads a manifest once never notices; the language
server, which lives for hours, therefore never loads one on a request path: `prismio check build.ums`
runs in a child, and `lsp/projects.psm` reads each manifest once per change of the file.

**Earlier note (2026-10-09, not re-run)** (a `--verify` build of the whole compiler does not link outside the project
build, so the ledger could not be read on 2026-10-09). Not unsoundness (`violations` was 0 on
either side when it was measured) but a regression in allocation hygiene. An earlier fix moved
the ledger by zero; the real shape is about eight lines, and the clause to widen can
double-free, so it needs the owners enumerated first.

### Recursive release is iterative along one self field only

**Not re-run** (`test_73_recursive_release_depth` runs clean under `--verify`, which is the
500,001-link case). The generated release of a recursive type loops on its last direct self
field and recurses on the others, so a `Chain` frees without growing the stack, but a type with
several self fields keeps a stack bound through its non-tail branches. Removing it needs an
explicit worklist (`RESULTS-recursive-release-depth.md`).

---

## The AIF analysis and its oracle

`../tools/aif_oracle/aif.py` is the oracle: an independent implementation that
`../tools/aif_differential.py` compares with the in-compiler engine. **They agree on all 24
default sources (re-run 2026-11-28)**, in both collection models: `[owned]`, the default, and
`[as-is]`, the pre-Level-4 `--copyable-collections` model that stays as the second arm, with
the PIR plan (the default) and with `--pir-off`. One program outside that set still disagrees:

### A struct pushed into a Vec in a loop (`test_164_array_fields`)

Recorded on 2026-10-07 as the oracle tiering it T3 (A=Shared) against the compiler's T1. **That
has narrowed**: on 2026-11-28 every tier count agrees and the only difference is the fixpoint,
**one more oracle round (compiler 6, oracle 7)**, in *both* models. It is not a default source.
A round is not a tier, but it is the same shape of disagreement (an extra propagation step in the
oracle) and worth a look the next time either file is touched.

### A global struct or enum with no initializer is a null one

Found 2026-12-03, re-run 2026-12-05. `let mut p: P` or `let mut e: E` at module level compiles, and the global holds a
null pointer until something assigns it: `p.x = 4`, a `match` on `e` or `p.items.push(1)` stops the
program. A local declared that way is refused until it is assigned. A global `Vec`, `HashMap` or
`HashSet` is given its empty value before `main`, because a bare local of those types has it too. A
bare local struct or enum is refused instead, so the fix is a decision: give a global struct whose
fields all have a `default` that value (a freestanding program would then need a heap for it), prove
an assignment comes first, which is a whole-program question, or refuse the declaration and ask for
`P?`, which breaks programs that assign it at the top of `main`.

Those empty values are assigned by `main` and the test driver. A library or freestanding object with
no `main` still has to assign its own.

---

## PIR

Every function body is emitted from PIR (after 0.3); one PIR cannot lower is error P1169, a compiler bug. What PIR
offers is in [`spec/PIR.md`](spec/PIR.md), and what is not built is its §19.

### The plan costs more to compile with than its budget

On `src/main.psm`, the default build against one without the plan (`--pir=off`, since removed), median of 5, 2026-12-08: 7.9% more instructions (86.52 G
against 80.17 G), 13% more wall time (4.09 s against 3.62 s) and a 15% larger peak memory footprint (2,212 MiB against
1,917 MiB). The budget is 5% of instructions; it ships over it by decision ([`spec/PIR.md`](spec/PIR.md) §20). Building PIR for the
whole program, then rebuilding the "may answer a view" fixed point, is most of it: the plan reads a small part of what
is built (PIR stage records, "Compile cost").

### The plan leaves most of what PIR sees die

`--pir-coverage` on `src/main.psm`, 2026-12-08: of 11,584 allocations PIR would drop 6,310; today's code releases 1,154
of those and not 5,156. The plan releases 109 values at the end of an `and`/`or` arm, ends 65 bindings on the paths
that do not return them and answers 344 reassigned locals. Most of the rest wait on another holder the analysis says
may exist, which PIR cannot disprove while AST nodes are held by raw pointer. Also left: a local allocation (not a
call's result) returned under another name, and a field read off a temporary or a temporary `Vec` literal on the right
of `and`/`or`.

### The interpreter does not run tasks, trait objects or most `extern` calls

`--pir-run` stops such a program with `pir ineligible:` and the reason (status 125).

### The interpreter disagrees with the compiled program on `test_287_multi_statement_fill`

`build tests/test_287_multi_statement_fill.psm --pir-run` exits 1 with
`FAIL: growth was not prepared`; the compiled program passes. Reproduced 2026-11-28 with the
compiler at `1eee4fe`. The fixture's `growth` asks about the capacity a loop prepared ahead of its
pushes, so the likely cause is that the interpreter does not model the preparation; not
investigated. `tools/pir_differential.py` reports it as the one mismatch of 382 eligible
programs (2026-12-05), and the `verify`/`gate` check carries it in `PIR_KNOWN` (`tools/testkit/checks.py`),
which fails on any other disagreement and on this one going away.

### The interpreter reads an element argument after a later argument replaced it

The compiled program passes the element it read; `--pir-run` fails the assertion. So
`tools/pir_differential.py` would report it. Found 2026-12-26; no test holds the shape.

```prismio
import std.string

struct Token { text: String }

fn joined(a: Token, b: Token) -> String { return a.text.concat(b.text) }

fn replace(inout v: Vec<Token>) -> Token {
    v[0] = Token { text: "z".clone() }
    return Token { text: "y".clone() }
}

fn main() -> Int {
    let mut v: Vec<Token> = []
    v.push(Token { text: "a".clone() })
    let mut kept: Vec<Token> = []
    kept.push(v[0])
    assert(joined(v[0], replace(v)).equals("ay"))
    return 0
}
```

## Codegen and performance

**Freestanding `quicksort` with the `[T]` bounds check on executes 1.10x the instructions of C.** The 2026-12-09
freestanding run (QEMU 11.1.1, 20 workloads) has the benchmark's `quick` marked `@unchecked`, as the C and Rust arms
index without a check: **9.39 M against C's 10.10 M (0.93x)**. Left checked it reads 11.08 M (1.097x; 11.35 M before
`-enable-partial-inlining`, on for a freestanding target). The 9.99 M of `nowrap.psm`'s comment was from before the
`[T]` check (`1a27c0c`, 2026-12-04). Decomposition of the checked build, from `PRISMIO_LLVM_ARGS` probes and a scratch
compiler with the view check removed (instructions, quicksort alone):

| | M |
|---|---|
| as built | 11.35 |
| `-enable-partial-inlining` (now on) | 11.08 |
| view check removed from `generateArrayIndexCheck` (scratch) | 11.10 |
| `-indvars-widen-indvars=false` | 10.63 |
| both flags | 10.40 |
| view check removed and widening off (scratch) | 10.48 |
| `@unchecked` (check removed, before `NarrowWidenedCompare`) | 10.52 |
| `@unchecked` and `NarrowWidenedCompare` (now) | 9.39 |

What cost the unchecked build its last 1.1 M was one instruction in the downward scan. IndVarSimplify widens the
counters and also the compare `i <= j` after the scans to 64 bits; the narrow `trunc nsw` values stay in use, so
LoopStrengthReduce kept three induction values (a pointer, the wide counter and the narrow one) and the scan ran five
instructions an element where the upward scan ran four. `NarrowWidenedCompare` (`runtime/llvm_bridge.cpp`, with
HOT_LOOP_UNROLL on a freestanding target, `PRISMIO_NARROW_COMPARES=0` to turn it off) makes a signed 64-bit compare on
the existing `trunc nsw` values; the other 19 freestanding workloads read the same instruction counts with and without it.

**What is still open:** the checked build, 11.08 M. The pass does not help it, because the loop there also carries
the bound compare (`icmp ult` on the narrow index) and keeps both counters for it. Switching widening off for the whole
target is not the fix (knapsack 3.14 -> 3.85 M, prime_sieve 5.38 -> 5.88 M, edit_distance 4.19 -> 4.37 M). What is
wanted is a form of the check LLVM widens whole.

### The pinned seed cannot build the tree on Windows

CI run 51938665678 (2026-12-26, x64 and arm64): the seed's compiler refuses every `std` import with
`P1164 standard-library module … resolves outside the selected toolchain`. The check is
`compiler_path_within` (`runtime/build_driver.c`), added after the last run that passed on Windows
(2026-12-09). Linux and macOS pass it.

A change to how Windows resolves a path is in (it no longer trusts the size asked with no buffer, and says
which call failed). It has not run on Windows.

### A `Vec` literal heap-allocates and costs 4.3x the same literal left as an array

Measured 2026-10-07: a function called 20,000,000 times that builds
`let v: Vec<Int> = [i, i + 1, i + 2, i + 3]` and sums it takes 247 ms, and 57 ms with
`let v = [i, i + 1, i + 2, i + 3]` (12.4 ns against 2.9 ns a call). **The ratio was not
reproduced on 2026-10-09**: in a re-made loop the array form folded away entirely and the `Vec`
form ran in 0.19 s, so treat 4.3x as indicative. The mechanism is unchanged: an unannotated literal is an
`Array<T, N>` in a frame slot; one written where a `Vec<T>` is wanted lowers to `vecOf(...)`: a
header block, an element block and two frees. The element block is sized exactly (four elements
247 -> 197 ms, eight 363 -> 232 ms); the rest is the two allocations. `prismio aif` reports *no
allocation sites* for the user's code, because the sites are inside `vecOf` and shared by every
caller.

Three fixes were considered and none was built:

- **Retype a read-only literal as an array** (an immutable binding that is only indexed, iterated
  or asked for `.length` is an `Array<T, N>` for free). Sound for the type system. It was blocked on
  what an out-of-range read did -- `0` from a `Vec`, adjacent memory from an array -- and since
  2026-10-16 both stop the program with the same message shape, so the rewrite no longer changes
  behaviour. Not built.
  `isEmpty` and `isNotEmpty` are also `Vec`-only, so they would block the rewrite.
- **A frame-resident list** (header and elements in the caller's frame, no release) for a
  literal that never grows. Sema's rule that only a `let mut` or `inout` binding can change a
  Vec is not enough: a move into a `let mut` followed by `push` would grow a list whose header
  is on the stack. It needs a "frame list" flag that growth and release respect, or a use scan
  proving no by-value use of the binding.
- **Cloning `vecOf` per call site**, so each literal is its own AIF site and the caller's
  region or frame can serve it. Regime (a) of SPEC 5.2.1 declines them today ("the body has
  more than one call site").

Nothing in the tree needs it: `src/`, `std/` and `benchmarks/hosted/prismio` contain no
`let x: Vec<T> = [literal]` with elements (checked 2026-10-09), and `tests/` has 59 such lines
(fixtures for the literal itself). Start from `../tests/test_263_vec_literal_capacity.psm` if a
program turns up that does.

### An empty `Vec` made in an argument is never released

Found 2026-12-03, and older than that: `takes(Vec<String>())` and `takes(Vec<String>.withCapacity(4))`
leak the Vec (`--verify`: 1 allocated, 0 released), and so does `takes([])`. Bound to a `let` first it
is released, and a literal with elements is released as an argument. The ownership analysis does not
count an empty producer written in argument position as a temporary of the call.

### A byte loop over a `let mut` String tests the inline tag per byte

**Not re-run.** `s.byteAt(i)` reaches `__builtin_string_byte_at` through `strByteAt`, which is
loop-free and so does not resolve its parameter; the caller's binding is never resolved either,
because only parameters and immutable `let`s are. Each read is `ir_str_byte_at`'s branch on the
tag, which LLVM does not unswitch out of a large loop. It is predicted and cheap, but
`csv_parse` pays 3% against the older scratch-store form, and forcing unswitching does not
recover it. The fix is to resolve a String binding at the caller (re-resolving a `let mut` at
each assignment) and let `byteAt`/`charAt` on a resolved binding use the pointer
(`RESULTS-unicode-18.md` §12).

### `list_push_slot` is not curated, and the reason is performance

Until it is, a struct literal pushed into a container cannot take a struct-path TBAA tag: the
widened store the tag enables is a 0.76x win where the optimiser can see the destination and a
2.74x loss against this call (`RESULTS-M6-struct-path-tbaa.md`). `list_push_slot` is still absent
from `PRISMIO_CURATED_OPS` (`../runtime/build_driver.c`, checked 2026-10-09); the closure blocker is
gone (`list_push_slot_boxed` carries `rt_alloc`'s statics), and one line there would turn it on,
but that inlines the fast path into every push site and reproduces the regression
`RESULTS-inline-push-rejected.md` recorded (`world_spawn` 37 -> 115 instructions in g6). **Do not
flip it without the pushes-per-list profile that file asks for**; the static proxy does not work
either, since g2's `cull` and g6's `plan_orders` both build with `list_new()`.

### The flat-list loop guard's code-size cost is a policy question

**Not re-run.** `list_get` on a flat element type emits its own address arithmetic guarded by
`elem_size == stride`; every flat receiver in a loop is ANDed into one preheader guard, so LLVM
versions the loop twice however many lists it walks, and any loop containing another call is
declined. g4 is 0.941x and g6 0.933x, at **+58% compile time and +34% binary** for the loops
that qualify (g2, g6: for 4.2% and 6.7%). A minimum-flat-sites threshold would decline the loops
whose duplication does not pay and has not been tried. `-mllvm -enable-nontrivial-unswitch`
cannot be removed (without it LLVM never clones the loop). `list_set` is still untouched, and
`!invariant.load` on the `List` header is **unsound** because `list_push` rewrites it
(`RESULTS-flat-list-view.md`, `RESULTS-loop-unswitch.md`).

### Storing an element read of a flat struct boxes and counts the whole type

**Not re-run.** An element read stored into a container is a second holder, and for a struct of
scalars that is more than it needs: a `Vec` would store it inline and copy. What stops that is
the inline store itself: `list_push_inline` releases its source through `list_release_source`,
which refuses only an address in the destination's own block, so a view into *another* list
would be freed as an allocation. The shape that pays is a flat element moved within its own
list (`test_145_list_set_within_list`), sound inline once and boxed now; no benchmark or corpus
program moved. The fix is an inline store that copies from a view without releasing it (a new
runtime entry codegen chooses for an element read), after which the solver can exempt flat types
from both rules.

### Three workloads read slower under internal linkage

**Not re-run.** indirect_calls 1.08x of the external-linkage build (IPSCCP proves an argument's
range, LLVM narrows `% 1009` to 16 bits, and AArch64's 16-bit constant division is the longer
sequence), graph_bfs 1.06x (branch arrangement), flat_bitset 1.03-1.10x run to run (its fallback
never executes; likely layout). The suite as a whole is 0.978x. Not fixed.

### `lz4`'s input fill is ~30% slower than an instruction-identical C loop

**Not re-run.** One shot per process, a standalone copy spends 312 us of 404 in the fill (a
`seed` recurrence plus one push per byte); a C loop with the same instructions runs it in 237 us.
Versioning push loops on the capacity guard made Prismio's loop C++'s exactly and changed
nothing. Ruled out: the clock ramp, first-touch paging, the allocation (4 us) and the main
loop's bounds checks. The reason is **not found** (`RESULTS-relational-tier.md`).

### `prime_sieve` pays for an if-conversion

Measured 2026-11-28 with the loop facts of 0.3.0: 0.43 -> 0.52 ms median of 41 runs (best 1.09x), 1.10x of C++ where it
was ahead. The facts let LLVM turn the rarely taken `sum` update into a select that runs on every iteration. A rule
keeping a step off conditional paths cured it and took `branch_mispredict` back to 0.75x of the build before, so it was
rejected.

---

## Freestanding and the Linux kernel

What systems projects still need from the language and the driver is planned in
[`FREESTANDING_PLAN.md`](FREESTANDING_PLAN.md). Not repeated here.

### Bare-metal AArch64 needs `+strict-align`, and nothing says so

With the MMU off an unaligned access faults, and `--target aarch64-unknown-none-elf
--freestanding` emits them. A program that returns a struct of two `Int`s can hang (`stur xzr`
at offset 4). `--target-features +strict-align`, and `-mstrict-align` for `--native` C, avoid
it. Either the target defaults to it or the freestanding guide says so.

### The freestanding panic prints its format string

An out-of-range index on bare metal reports `index %d is out of range for a Vec of length %d
at :0`: the values are never substituted.

### `edit_distance` still copies its row every iteration

Measured 2026-10-16: the row loop runs 41 instructions per 4 cells (10.25 a cell, against about 9.5
for the work itself), and `prev = cur` after it is a `memcpy` of 2,404 bytes into the harness's word
loop, about 850 instructions a row, 12% of the 4.21M total. Nothing reads `cur` before writing it in
the next row, so swapping the two arrays' roles would remove the copy: array rotation (Ng et al.,
*Inter-procedural loop fusion, array contraction and rotation*, PACT 2003). It needs an analysis that
every element of the copied-from array is written before it is read in each outer iteration, and
rows addressed through a pointer that the swap exchanges. LLVM's `loop-fusion` pass does not fuse
the two loops (tried on the saved IR: 5,540,624 to 5,540,640).

### `bytecode_interpreter` keeps the check on `reg[c]`

`reg[a]` and `reg[b]` are proved since 2026-10-17: `base = (pc * 4) as Int` is an immutable `let` with
a congruence (0 mod 4), and the literal `program`'s elements at positions 1 and 2 mod 4 are all below 4
(`src/ir/strides.psm`), which took the row from 0.98x to 0.78x of C. `c`, at position 3, is 7 in the
fifth record, where `op` is 4 and `c` is an immediate rather than an index; `reg[c]` is reached only
when `op` is 0, 1 or 2, so proving it needs the analysis to split on `op`'s value, which ties `pc` to
records 0, 1, 2 and 6. Nothing does that path-sensitive step yet.

### Covered-fill elimination misses a fill indexed by an `Int` expression in two loops

`CoveredFillElimination` (`runtime/llvm_bridge.cpp`) keeps the zero-fill of `t[r * 32 + c]` over a
32 x 32 nest (`test_313_covered_fill`'s `nestedWholeFill`): the index is a 32-bit `Int` sign-extended to
the address, and SCEV will not split `sext(r * 32 + c)` into one recurrence per loop without `nsw` on
the arithmetic. The fill stays, which is correct and costs the `memset`; a one-dimensional fill, or a
two-dimensional one whose index the nowrap analysis marks `nsw`, is deleted.

### Freestanding `.text` is 1.21x C, and where the bytes are

18.1 KB against C's 14.9 KB (2026-10-17), all of the difference in the benchmark functions (the harness
is shared), at 0.685x of C's instructions with every workload ahead. The largest are deliberate unrolling,
at 0.53x to 0.86x of C's instructions: `sha256` 964 bytes against 604, `binary_search` 512 against 260
(its query loop unrolled at run time with the search inside it), `ring_buffer` 384 against 188,
`bytecode_interpreter` 528 against 272 (its dispatch loop unrolled twice since its checks went),
`atomic_counter`, `spinlock` and `volatile_registers` likewise. Rolled, the suite was 6.2 KB against C's
5.3 KB; most of that rest is `knapsack`, versioned on `w >= 0` for 0.61x of C. Not yet tried: LLVM's
MachineOutliner for the cold failure paths, and choosing the unroll budget per workload from a profile
rather than the static estimate (`PRISMIO_UNROLL_BUDGET`).

---

## Language surface

### A vector literal in a program that never writes `Vec` is refused

2026-12-08, the same before the library was rearranged. A bracket literal is an array unless the program writes `Vec` or
a module already read brings the vector in, so one handed to a library function that takes a `Vec` is refused with
"a vector literal needs `import std.core.vec`", an import a program never needs. Bind it first, with the type written:
`let parts: Vec<String> = ["a", "b"]`.

```prismio
import std.io

fn main() -> Int {
    println(join(["a", "b"], "-"))
    return 0
}
```

### A vector literal cannot build a `Vec` of optional references

2026-12-08. `let v: Vec<String?> = [text()]` is refused: the literal lowers to `vecOf`, which needs `T: Copy` and read a
present value as `T`. Start from `[]` and `push`. `Vec<Int?>` and other optional numbers work.

### A closure bound to a local that captures a struct's field crashes the compiler

Run 2026-12-05, the same at `1252e51`: `internal backend error: negative struct field index ()`. Capturing an `Int`
builds.

```prismio
import std.io
import std.string
struct N { id: Int, name: String }
fn main() -> Int {
    let x = N { id: 1, name: "a node name past twelve bytes".concat("!") }
    let f = |k: Int| k + x.name.length
    println(f(0).toString())
    return 0
}
```

**Manual memory has holes and inconsistencies, to be fixed by 0.4.0** (audit, 2026-12-08). The user-facing list, with each
spelling, is *Known gaps and inconsistencies* in the docs site's `language/pointers.md`. Compiler side: `p.addr.storeU32(v)`
writes through a parameter emitted `readonly`; `Usize` loads and stores in `std.mem` need no `std.sys`; the escape check in
`../src/sema/references.psm` has no case for a tuple or a field read, knows `list_push` and `list_set` as the only stores, and
records `&name` but not `&name.field` before a replacement; `inout` refuses scalars and is not checked against a `&mut` of the
same place; `semaBuiltinSpelling` names `std.mem` for what is in `std.sys`.

**A pointer made with `&` is not borrow-checked.** The compiler refuses a pointer that plainly leaves its variable's
frame or block (`../src/sema/references.psm`), and does not follow one into a function that keeps it, or see that a
`push` moved the block behind a `&v[i]`. Both are as undefined as in C. A function that takes an address also keeps
none of its loop facts, and the PIR builder refuses it.

**The compiler still spells some of the library's vocabulary** (found 2026-11-22, after the lang items landed). The items the language needs (`Result`, `??`, tuples, `Eq`/`Ord`/`Iterator`/`Copy`/`Key`, `HashMap`/`HashSet`, `vecOf`, the print family, the asm/raw/port wrappers) are found by marker. Three tables of names are not: the method names of arrays and `Vec` that `src/sema/array.psm` and `src/sema/vec.psm` lower to library functions (`sort`, `contains`, `fold`, ...); the `__builtin_*` to wrapper hint text in `semaBuiltinSpelling` (`src/sema/vec.psm`), which names `std.math`, `std.mem`, `std.sys` and `std.platform`; and the `String` method names the compiler writes for `+`, `==` and `as String` (`concat`, `compare`, `equals`, `toString`, `slice`, `charAt`, `parseFloat`, `parseBool`). Reproducer: `grep -rnE 'std\.[a-z_.]+"' src lsp`. Moving or renaming one of these library functions breaks the compiler, which a lang item would not.


**A payload enum built both as a literal in an argument and by a function leaks the function's inner payload.**
`name(Outer.Wrap(Inner.None))` (a stack literal) followed by `name(make(2))`, where `make` returns
`Outer.Wrap(Inner.B("name".concat(...)))`, is `3 allocated, 1 released`: the release after the second call is `rt_free(%outer)`
alone, so the `Inner` box inside it (and its String) is left. Either call alone is balanced, and a hand-written nested `match`
leaks the same way, so it is not the pattern syntax. Cause: a field's sites are collected per type, `main`'s frame `Inner` is in
the set of every `Outer`'s payload, and `fieldReleaseOf` declines when any site in the set has no release (a frame site has none),
so `Outer` releases nothing and the heap one is freed shallowly. **Skipping frame sites in that agreement is not sound, and was tried
2026-11-15**: a frame struct whose type owns fields gets a fields-only release at scope exit (`frameStructOwnsFields`, `__aif_release_fields_T`),
which then frees the frame value stored in it (`release of a pointer that is not live` under `--verify`; `struct Holder { inner: Inner }`
built as `Holder { inner: Inner.None, tag: 1 }` shows it). A sound fix has to make the two kinds of site agree: raise the escape of
a frame site stored into a field that heap sites also fill, so it is placed on the heap (the engine is in `src/aifcore/` and
`tools/aif_oracle/aif.py` mirrors it, and every program with such a field changes placement), or release per instance (the frame
container's fields-only release told which of its fields hold frame values). Neither is small. Avoid it by building values in functions
that return them, as `test_392_nested_patterns` does.

**`--verify` counts a struct literal inside a tuple literal and never releases it.**
`let t = (Point { x: 4, y: 5 }, 1)`, which is `tuple2` of it, reports `2 allocated, 1 released,
1 leaked` (2026-12-03; the same shape in a written generic struct, `Box<Point> { v: Point { .. } }`,
now allocates nothing). The AIF plan puts both sites on the stack (`prismio aif`: "small value does
not escape"), the ordinary build allocates nothing, and the same shape returned from a function (both
sites `unique heap`, 1,000 iterations) is balanced. So this is the ledger's accounting of an embedded
stack site, not memory lost. Not fixed: the ledger and the placement plan disagree about whether the
inner literal is a site. Rebind the inner value first (`let p = Point { .. }`) and the report is
clean.

**`Vec.length` is an `Int`, so `let n: Usize = v.length` needs `as`.** Ranges and indexes now
take any integer type, but a length does not give one: the length is `Int` by the 32-bit `Int`
decision. Whether `length` should answer `Usize`, or only convert where a `Usize` is expected, is
open (same plan).

**A `for` over a non-`Int` integer range of more than 2,147,483,647 values stops with an error
when entered.** The loop that runs is the `Int` loop over a count (`sema/ranges.psm`); the check
is left out for types of 16 bits or fewer and for constant bounds. A local `let` is not a
constant, so `Array<Int, n * 2>` over a local is an error; only non-`mut` globals are.

**`mut` does not reach through a struct.** A Vec's, array's or Slice's contents change only
through a `let mut` binding or an `inout` parameter (`semaCheckMutablePlace`), but a struct field
is assignable through any binding, so `bag.items.push(x)` needs no `mut` on `bag` (a program that
does exactly that compiles, 2026-10-09). That is the struct-by-reference rule `variables.md`
states; tightening it is a language decision.

**A program's own function shadows a library method with the same signature, at the program's
call sites only.** `"abc".charAt(1)` calls the program's `charAt(String, Int)` when it defines one; the library's
own calls are unaffected. `tests/test_252_names_beside_std_generics.psm` pins the generic half.

**Two kinds of array are shared by a second binding rather than copied.** An array of arrays is
not copied by `let g = grid` (the rows are separate frame slots a byte copy would not reach), so
`g[0][0] = 5` changes `grid` (re-checked 2026-10-09: it printed `5`); an array of owning elements
is not either, because a byte copy would put each element under two owners (its elements cannot
be stored through an index, so that sharing is not observable). Both need an element-wise copy.
A `[T]` parameter is a view by design.

**`pop` and `removeAt` copy the element out, so they need `T: Copy`** (`pop` answers a `T?`;
`../std/core/vec.psm`). A moving version needs the caller to become the element's owner with the
disposition the Vec would have used, and AIF has no rule for ownership leaving a container:
modelled as a view the element leaks, as a fresh value a counted element is freed twice. They
are library functions, so a Vec they are called on is also "lent" and its later removals park
(`COLLECTIONS.md` 1e).

**A `[T]` compiles once for every length.** It carries its length at run time, so no index proof removes its
check, and there is no parameter of one fixed length (`COLLECTIONS.md` step 3). A generic struct and an
enum payload cannot hold an array yet. (`Vec<T, N>` and `Slice<T>`'s two layouts are steps 4 and
5, not started.)

**Local package libraries use the current flattened nominal type and global namespaces.** Two
packages with conflicting struct, enum, or global names need distinct declarations. A package
entry also cannot import the generated `build` globals because each project would contribute
identical global names. Path libraries and portable `.plib` inputs otherwise use the same local
package graph ([UMS_PLAN.md §5.1–5.2](UMS_PLAN.md#51-local-libraries-and-dependencies)).

**Only `Int` and `I64` have the arithmetic that says what it does on overflow** (`wrappingAdd`,
`checkedMul`, `saturatingSub` and their kind, `../std/math.psm`); the other widths have none.
`--overflow-checks` is the debug-mode check and the debug profile turns it on, and it never applies
inside the standard library (`fileFromLibraryRoot` in `../src/ir/expr.psm`), which relies on
wrapping (`keyMixWide` multiplies a U64 on purpose).

**`Char` is a byte, not a Unicode scalar.** That is a decision: it makes a scan one comparison
per byte, and `std.string` carries `scalarCount`, `scalars`, `scalarAt` and the rest as the second
reading; `std.unicode` has graphemes, NFC/NFD and width at Unicode 18.0.0; case mapping is the
Standard's default full mapping. What remains is **language-specific casing** (Turkish and Azeri
`i`, Lithuanian accented `i`), because a `String` does not know its language, and that the names
still say "char" for a byte (`chars()`, `charAt`, `Char`) beside `scalars()` and `graphemes()`.

**A diagnostic's carets assume one column per character.** *Not re-run.* They count characters,
not bytes, but an East Asian wide character or an emoji takes two terminal columns and one caret,
because the width tables are in `std.unicode`, not in `src/common/diagnostics.psm`. JSON diagnostics are
unaffected (their columns are bytes; `../IDE_PROTOCOL.md`).

**A trait cannot declare a property.** *Not re-run.* `prop` is accepted at top level and in an
`impl`, but a trait's signatures are `fn` only, so an `impl Trait for T` cannot satisfy a method
by a property or the reverse. Calling a property as a plain function, `length(s)`, is allowed on
purpose (`semaCheckPropertySpelling` checks only `x.f()` and `x.f`).

**A function that always fails is not known to diverge** (re-run 2026-12-05). `panic`, `unreachable` and `exit` end a
block for sema (`semaCallNeverReturns`), but

```
fn fail(m: String) {
    eprintln(m)
    exit(1)
}
fn f(x: Int) -> Int {
    if (x > 0) { return x }
    fail("neg")
}
```

is *"function `f` must return Int on every path, but control can reach its closing brace"*
(2026-10-09), so a caller still needs a `return` after calling it. Inferring it from the body
would not work across a `.plib`, where the body is not parsed; a `Never` return type is the
planned fix.

**`std.process` starts a program with an argument vector, and that is all.** It has no
`runCommand` (replaced by the vector), and `kill` and `wait` exist. Still open:

- A child has no working directory or environment of its own; it inherits this process's
  (`process.setEnv` before `spawn` passes a variable).
- A stream is inherited, piped or discarded, never a file. A file needs a fourth mode on both
  sides of the wire protocol (`0` inherit, `1` pipe, `2` discard, in `../std/process.psm` and
  `program_support.c`).
- One spawn can be under construction at a time: the argument vector crosses one element at a time
  into file-local C state, so two threads spawning at once interleave into one vector.
- Nothing reaps an unwaited `Child`: a zombie on POSIX, an open handle on Windows (the comment above
  `Child` in `../std/process.psm` says so).
- On Windows `exec` is `_execvp`, which starts a new process and ends this one, so a parent
  waiting on the original does not get the replacement's status (`test_153_subprocess` skips that
  assertion there). Descriptors are CRT `int`s from `_open_osfhandle`, in text mode. *Not re-run
  (no Windows host).*
- Ownership: see [Assigning a struct field](#assigning-a-struct-field-releases-the-value-it-replaces-only-where-no-view-can-be-live)
  and [Struct fields that may hold a string literal](#struct-fields-that-may-hold-a-string-literal-are-never-released).

**An unsized array cannot be a type argument.** `Box<[Int]>`, `Result<[Int], String>` and `Vec<[Int]>` are
refused (`monoArgsHoldArray`; neg_198, neg_199) because the array would point into a frame that may be
gone. A generic function's own `T` may still be an array (`id<T>(x: T) -> T` returns the view), which
`test_163` relies on.

**`const` is integers and `Bool` only.** `src/sema/const_eval.psm` runs a `const fn` over integers of any
width and `Bool`; a string, a float, a `Vec`, a struct, a closure, a method (`Type.make(3)`) or a generic
function in a constant is refused by name (`neg_348`). A `const fn` is also only run, and so only checked
for being evaluable, where a constant calls it: a body that uses a string is an ordinary function until
something asks for it at compile time. A local `const` reads the local constants before it, but an
array length does not: only global constants are. A value that would overflow its declared
type is an error where the same arithmetic would wrap at run time (a hash in a `U32`).

**Whether a call diverges is decided by its name.** `semaCallNeverReturns` asks `ir_decl_at(name, i)` and answers
yes only when *every* declaration of the name is `noreturn`, so a `noreturn fn abort` beside an unrelated
`fn abort` (a free function, or a method on another type: `b.abort()` is looked up as `abort`) leaves a
function that ends in the call needing an explicit `return` or `unreachable()`. The LLVM attribute is
emitted either way. Resolving the call to its declaration first needs sema's overload result, which the
path analysis runs too early to read.

### `1 | 2 =>` in a match arm is a bitwise OR, not an or-pattern

An arm pattern is parsed as an expression, so `1 | 2` is the Int `3`. No diagnostic says so, and the arm
silently fails to match `1` or `2`:

```prismio
import std.io
fn main() {
    let x = 2
    match x {
        1 | 2 => println("low"),
        _ => println("hi"),
    }
}
```

Builds and prints `hi`. The docs say or-patterns are not supported (`pattern-matching`), so the fix is to
refuse `|` at the top of a pattern. **Re-run 2026-12-09.**

---

---

## Diagnostics

**The note naming a generic body's instantiation is attached to the last error only.** A body with
two errors says which argument types were being checked under the second; one whose error is the
same for two instantiations is reported once, for the first.


**A module used as a qualifier without its import says only `unknown identifier`.** `string.trim("a")` with
no `import std.string` reports `unknown identifier `string``. The language reference says the compiler names
the module you probably meant; it does not.

**A refuted `pin(T1)` on a std call points into the library.** `let pin(T1) v = "a".concat("b")` is refused
with P5002 (correct), but the location is `stdlib/string/methods.plib:76:35`, not the user's line, so the page
`refuted-pin` cannot show a user-side example without an `extern fn`.

**A `linux.syscall` call built for macOS runs instead of answering `-ENOSYS`.** `std/sys/syscall.psm` says that on
a target that is not Linux the call "answers `-ENOSYS` (-38) without running anything". The by-name wrappers pick a
number with `linuxNumber` and issue `__builtin_syscall` whatever the OS is: `let a: I64 = linux.syscall.getpid()`
built and run on macOS arm64 ends with `SIGSYS` (exit status 140), not `-38`. Platform blocks keep the other system's
calls out, as the page says; the missing piece is the off-target answer in `__builtin_syscall`'s lowering or in the
wrappers. **Re-run 2026-12-09.**

**A call of more than 64 arguments stops the code generator.** The front end accepts a pack call of up to 128
arguments (the 129th is P4001), but `MAX_CALL_ARGS` in `runtime/llvm-api-backend.c` is 64, so
`count(1, 1, ... )` with 65 to 128 arguments ends with `internal backend error: too many call arguments`. The same
constant sizes the argument, borrow and temporary arrays of a call. Either the front end's limit drops to 64 with
a diagnostic, or the backend's arrays grow. **Re-run 2026-12-09** (64 builds, 72 fails).

**An implementation diagnostic names `Vec<T>` as `List<T>`.** `impl Display for Vec<Int>` is refused with
"this module declares neither `Display` nor `List<Int>`"; a user writes `Vec`, never `List`.

---

## Traits

All 21 trait milestones are implemented and documented in `../docs` (`content/language/traits.md`,
`generics.md`). What follows was deliberately left out. **Not re-run**: these are design
statements, and the only one with a mechanical check, `Eq`, was confirmed.

**Trait objects are borrowed-only.** Storing or returning a `dyn Trait` needs a destructor slot in
every vtable, an indirect call on release, and AIF learning a type whose release it cannot see. The
representation (a fat pointer with relative 4-byte vtable offsets) was chosen so this is an
addition, not a change.

**An unqualified call still resolves through the global overload set.** Methods no longer collide
and have a qualified spelling, but the unqualified form does not resolve through in-scope traits.

**`dyn Trait<Item = Int>` is refused.** Object safety rejects any trait with an associated type.
Pinning it at the use site costs nothing at run time and would make `Iterator` object-safe; the
equality-constraint machinery already exists.

**There is no `Drop`-shaped trait.** It interacts with AIF's release placement and needs its own
design pass.

**`Eq` covers the builtins only.** `../std/core/eq.psm` has no instance for `Map` or `Vec` (checked
2026-10-09).

**An `impl Trait` return type must be apparent in the `return`**: a struct literal, or a call to a
function whose return type is written out. The pass that resolves it runs before any body is
checked, so it has no inferred types to read.

**`impl Trait` opacity is not enforced against the caller.** The concrete type is resolved and the
annotation rewritten, so `let p: Point = makePoint()` still type-checks. Dispatch is static and
correct; the abstraction barrier is what is missing, and closing it means keeping the return type
distinct through checking rather than rewriting it.

**`Int<N>` of an unnamed width and `F16`, `F32`, `BF16`, `F128` implement no standard trait**
(2026-10-21). `Eq`, `Ord`, `Copy`, `Default`, `Display` and `Key` are written per type in their own
modules (`../std/core/eq.psm` and the rest), and the orphan rule lets only the module that declares a
trait or a type implement one for the other, so a program cannot write `impl Key for Int<24>`
(`this module declares neither`). The operators all work, so the cost is the trait-bounded APIs: a
`Map<Int<24>, V>`, `Vec<F32>.sort()`, `Vec<F32>.filled(n, x)` and `contains`. Two pieces. For the
four floats it is a list: add the impls to the trait modules, which `src/` imports through
`std.core.vec`, so **the bootstrap seed has to be cut and committed first** or the old seed reads `F32`
as a struct and `prismio bootstrap` fails. For an unnamed integer width there is no list to write;
it needs either impls synthesised on first use of a width (sema builds declarations for the
traits the program imports, as it builds `dyn$Show` structs) or a blanket `impl<T: Integer>`, which
the language does not have.

### A trait method cannot take a type parameter, so it cannot take a pack bounded by one

`trait Logger { fn log<Ts: Printable>(self, ...xs: Ts) }` is refused with *"a generic method in a
`trait` is not supported yet"* (`P3201`), which is the rule for every generic trait method and not
something variadics added. A pack with a **concrete** type works in a trait and its impl
(`fn join(self, ...parts: String) -> String`, `tests/test_330`). Lifting the general restriction would
lift this.

---

## Numeric types

**`print` of `F16`, `F32`, `BF16` and `F128` needs `import std.fmt.number`** for the same seed
reason: their overloads belong beside `Float`'s in `../std/io/output.psm` and `../std/string/`, which
`src/` imports. Printing an `Int<N>` wider than 64 bits needs the same import and always will (a
call into a module is allowed only from a file that imports it); up to 64 bits it does not.

**A `Vec` cannot hold a number wider than 64 bits** (`Vec<Int<128>>`, `Vec<F128>`, and their
optionals): a container slot and an inline row are at most one 64-bit word, and the annotation is
refused with a note to wrap the value in a struct, which a `Vec` holds whole. Rows of arbitrary
width mean the inline-element size is no longer one of 1, 2, 4, 8 and 16, which every
`scalarInlineBytes` consumer in `../src/ir/expr.psm` assumes. Arrays, struct fields and locals
are unaffected.

**`std.math` is `Float`'s.** `sqrt`, `sin`, `pow` and the rest lower to `llvm.*.f64` through
`__builtin_f64_*` (`../src/common/float_builtins.psm`), so on an `F32` they are written
`(x as Float).sqrt() as F32`. The builtins already take their LLVM suffix from one place
(`floatIntrinsicSuffix`), so the lowering generalises; what is missing is the overloads and the
decision about which of them round correctly in `F32`.

**`F128` (and `F16`/`BF16` on a target without them) link against compiler-rt or libgcc.** The
arithmetic is `__addtf3`, `__multf3`, `__extendhfsf2` and their kind. They resolve on macOS
(measured, aarch64) and are in libgcc on Linux; a Windows program using one is expected not to
link, because `link.exe` is given no builtins library. Not run on Linux or Windows.

**`F128` prints as the double nearest it** (`../std/core/number.psm`): the decimal machinery in
`../std/internal/format/float.psm` works on a double's 53 bits.

---

## Editor tooling

### The language server on Windows has run the fixtures and the suite, and no editor

The whole suite runs on the Windows 11 ARM64 VM (2026-11-10: 759 of 759 once the atomic alignment and `test_366_syscalls` were fixed; the first run, on 2026-11-03, read 726 of 727), the `lsp*` fixtures skip two checks there (a killed check; memory growth). No editor has been run on Windows, and paths are canonicalised only for separators and the drive letter (an 8.3 name or a directory in another case still names a different file to the server). **Observed 2026-11-03.**

---

## The allocator

Since 2026-10-24 `rt_base_alloc`/`rt_free` are a slab allocator on 64-bit macOS and Linux, and codegen
allocates every heap object through them (`docs/ALLOCATOR_PLAN.md`, stages 0-3). What that plan has not
built yet, in its stage order:

- **Linux has never run it.** The slab compiles for any 64-bit `__unix__`, but every measurement and
  every suite run is macOS. Expect `MAP_NORESERVE` to be honoured except under
  `vm.overcommit_memory=2` or a small `RLIMIT_AS`, where the reservation is refused and every block
  comes from libc (sound, and slower). `slab_free_shim.c` interposes with Darwin's `__interpose`
  section only; an `LD_PRELOAD` build of it is not written. Stage 4 (reserve `PROT_NONE`, commit in
  1 MiB steps) is what makes strict overcommit work.
- **Memory never goes back to the OS.** A span stays with its size class for the life of the
  process. A program that fills one class, frees it and moves to another keeps both resident (macOS
  libmalloc segregates by size too, and measured the same: 321.7 MB against 323.9 MB; glibc
  coalesces, so this is a regression there). Stage 5: span free counts and decommit.
- **`--verify` never exercises the slab.** The ledger replaces the seam in a verify build, so
  neither `prismio verify` nor the AIF differential can find a slab bug; `slab_stress.c` under
  ASan and TSan and the shim are the checks (stage 6).
- **A thread Prismio did not create shares the main thread's cache**, which is a data race,
  unless it calls `prismio_memory_thread_enter` first (the arena hint's rule). There is no
  `pthread_atfork` handler either; the runtime never forks itself (`posix_spawn`), so only foreign
  code that forks and then allocates in the child can meet a held class lock.
- **Windows keeps the old recycler** (`_msize`, 512 blocks, off once a thread exists), and 32-bit
  and freestanding targets use libc's allocator directly (stage 7).
- **No mimalloc or jemalloc reference arm.** Every comparison is against libmalloc and the C++/Rust
  arms, which use it; "faster than the system allocator" is all the numbers show.
- **Two Prismio runtimes in one process each have a slab**, and a block from one reaching the
  other's `rt_free` is handed to libc `free` (`docs/INTEROP_PLAN.md`, D10).

## Concurrency

The plan for channels and tasks is `CHANNELS_PLAN.md`.

**A `spawn` not proved joined leaks its owned temporary arguments.** *Not re-run.* The temporary
is released at the scope exit only when the join is proved (the E-SPAWN-J proof the task handle
uses); otherwise it leaks, which is the conservative direction
(`RESULTS-spawn-owned-argument.md`).

**`expect(c.receive())` written as one expression leaks the value.** *Run 2026-12-23.* Binding the
optional first (`let got = c.receive()`, then `expect(got)`) releases it.

**A struct or String that comes back through a task handle is never freed by the awaiter.** *Re-run
2026-10-14.* `join` yields no allocation site to the solver, so a result that is not an `Int` leaks one
block per await. `await f(x)` of an `async fn` call is not affected, because it is the call.

```
fn wrap(r: Report) -> Report { return Report { label: r.label, total: r.total + 1 } }
fn main() -> Int {
    let t = spawn wrap(Report { label: "x", total: 1 })
    let r = join t            // 1 allocated, 0 released, 1 leaked
    return r.total - 2
}
```

`let a = spawn { await fetchUser(1) }` followed by `await a` leaks the `User` the same way. The
obstacle is the handle, not the join: it is copyable, so two awaits of one handle yield one
object, and giving the result an owner would free it twice. It needs the handle to be affine, or
the join to hand back a copy, and the solver's model of a join to change in the engine and in the
oracle together.

**A held `Future` or a task takes at most three arguments.** The runtime has three slots.
`await f(a, b, c, d)` is only a call and takes any number; `let f = f(a, b, c, d)` is refused with a
message that says to pack the rest in a struct. Packing them into a heap record the thunk unpacks
is the fix.

**`await` blocks its thread when the task it awaits is running elsewhere.** There is no suspension
point to give the thread back at; a pool and a state machine are what would provide one
(`ASYNC_PLAN.md` section 4).

**Nothing checks the destruction order, and a send on a closed channel does not hand the value
back.** A `send` on a closed channel answers `false` and releases the message
(`../tests/test_235_channel_owned_messages.psm`); handing it back to the sender is not done.
`chan_share` returns the same pointer and `chan_free` assumes no one is blocked on the channel:
close, join every task that was given a share, then free ([channel rule
4](https://developers.prismio.org/runtime/tasks-and-channels#the-four-channel-rules)). Handing an
undelivered message back and counted endpoints are `CHANNELS_PLAN.md` Phases 0 and 1.

---

## Toolchain, packaging and tests

**Windows still links `LLVM-C.dll` and runs the whole-module library merge.** Static LLVM there
is feasible (the archive has native `LLVM*.lib` and `llvm-config.exe`) but built `/MT`, so the
Windows compiler would change C runtime too; not started (`docs/LLVM_BRIDGE_PLAN.md`, step 2).

**Linking needs the platform's C toolchain**: `cc` on macOS and Linux, MSVC's `link.exe` with the
Windows SDK on Windows (`PRISMIO_CC` overrides both). It is where the C library and the SDK come
from, so shipping a linker would not remove it. **Embedding LLD was tried and stopped
(2026-09-24)**: it would drop `cc` and nothing else a user installs, on Linux it still needs the C
library package and gcc's `crtbegin.o`, and it cannot read the macOS 27 SDK (every stub lists
`arm64e.x1-macos`, which TextAPI 23 rejects; a whole-SDK rewrite of 6,837 stubs was the price). LLD
earns its place alongside shipped libc/SDK stubs, as in Zig, and not before. Darwin/x86_64 has no
LLVM 23.1.x archive; setup refuses it and names `--llvm-dir`.

**A program's own struct handed to C that reads its fields can be permuted.** LAYOUT 7.2 orders a
struct's fields by padding, width, then the program's access count; `std` structs keep declaration
order, but a program's own does not, and `ptr_to_node` and `proc_spawn_run` are both "an `extern fn`
taking a struct" where only the second reads a field, which nothing in a declaration says. A
three-field struct with two fields of equal width is enough. `SpawnOut` is safe only because it is a
`std` type. **Marking the struct `repr(C)` or `packed` keeps declaration order**; an unmarked one is
still the compiler's to order.

**Other per-compilation decisions about a `std` type are made twice.** Which fields a type releases,
and whether a boxed enum is null-tagged, are each decided by the library compile and again by the
program. A `String?` returned by `stripPrefix` and read in a program that also reserves
null for it answered correctly out of tree; that is one probe, not an argument.

**A bare `tools/bootstrap.py` generation in `../build` is not a complete compiler.** A compiler is a
layout (`bin/`, `lib/runtime/*.bc`, `stdlib/**/*.plib`), not a file, and a generation builds the
compiler and a copy of `std/` as source, with no runtime bitcode. `prismio build` leaves the full toolchain beside the project host;
point `python3 tools/run_suite.py --compiler` at that, or at a packaged `dist`, or package the generation
first.

**Which library modules a program reads is decided from its tokens** (`src/common/prelude_needs.psm`),
before any name is resolved. Two limits follow. A file that writes `String` and an operator reads
`std.string` whether or not it joins or compares one. And a name reached only through a type the file
never writes (a wide number returned by a library and printed) asks for nothing, so it fails as an
unknown name or overload until the type is written. A user's own package is not read lazily.

**A change that needs new `std/` and new `src/` together cannot be built by an older compiler**,
which reads its own `stdlib/`. Take it with `prismio bootstrap --promote`.

**`tools/gen_syscalls.py --check` compares nothing on a newer SDK than the table was generated
from** (SDK 27.2 against the recorded 27.0, 2026-11-25). The Windows path of PLIB bitcode writing and
of `tools/toolchain_layout.psm` has not been run on Windows.

**Nothing packages a cross target by default.** `tools/package.py --target <triple> --sysroot
<triple>=<path>` does and needs that target's C headers; `../tools/release.py` builds one archive
per host with no `--target` (its options are `--compiler`/`--build-with`, `--version`, `--out`), so
a released toolchain cross-builds nothing (with a message, not a mixed module). A triple is
matched by its spelling (`x86_64-apple-macos` and `x86_64-apple-macosx` are two sections), and
`shouldEmitFunctionFromSource` still compiles every `__builtin_target_*` function into the program.

---

## Platform

**Windows differs on purpose in two behaviours.** Descriptor 1 is in the CRT's **text mode**, so a
`\n` reaches the console as `\r\n` and a Windows program's stdout is not byte-identical to a POSIX
one; and there is **no SIGPIPE**, so a write to a closed pipe returns an error and the retry loop
stops where a POSIX program dies of the signal. Neither is a defect to fix without deciding what
`print` should mean on a platform whose console is not a byte pipe.

**A compiler self-hosted on Windows has no export table.** Written down rather than done because it
cannot be verified from a macOS host.

**`--target` and `test_76_std_fs` on Windows** are not reproducible off a Windows runner and are
open there.

**`F128` does not link for WebAssembly**: its arithmetic has no helper functions there.

**`wasm32-wasip3` is built but not shipped.** A toolchain packaged with `--target wasm32-wasip3 --sysroot
... --builtins ...` builds programs that run under `wasmtime -W component-model-threading=y`. No release
is packaged that way yet, and `wasm-component-ld` and `wasm-ld` come from the machine, not the
toolchain (the system `wasm-ld` may be too old; LLVM 23's works). Starting a process fails, and there
is no user database or disk statistics. `tests/harness/targets.py` (`wasi`) covers it where the SDK is
installed.

**A `Vec` cannot hold `I128` or `U128`** (nor any integer past 64 bits); wrap it in a struct.

**The Windows ARM64 and Linux ARM64 archives are built and tested on virtual machines**, not CI, so
they have had less use than macOS arm64, Linux x64 and Windows x64.

---

## Measuring this compiler

Guidance rather than defects: each of these has produced a wrong conclusion at least once.

**Check mnemonics before believing a single-workload move.** `bytecode_interpreter` moved 19%
(19.2 -> 22.9 ms, reproducibly) when an unrelated function changed size, with its own function
byte-identical and 64 bytes lower in the binary: what moved is its placement, which is what the
branch predictor and instruction TLB see. `fft` and `knapsack` showed the same on 2026-09-04, and on
2026-10-07 four workloads moved 7-10% (`switch_dispatch`, `gcd_lcm`, `tokenization` slower,
`aos_vs_soa` faster) while none of their functions' IR had changed. Run
`../tools/fn_mnemonic_diff.py`, and compare against a second run of the *same* compiler: its
run-to-run noise is 1.1% median and 4.8% at the 90th percentile.

**Codegen stays at LLVM's defaults.** Aligning code wholesale moves the lottery: over the full suite
`-align-all-functions=5` reads 1.065x and `=6` 1.024x, and at 64 bytes `bytecode_interpreter`
improves to 0.85x while `edit_distance` regresses to 1.24x; branch-target and loop alignment trade
the same way. `PRISMIO_LLVM_ARGS` (appends LLVM options to codegen, like rustc's `-C llvm-args`) is a
measurement switch, not a supported mode, and an option LLVM does not recognise ends the process.

**Phase-time a memory benchmark one shot per process.** Every `../benchmarks` entry runs once per
process; looping the same workload inside one makes a different program (`benchLargeBufferCopy`'s
fill settles to 0.55 ms warm and is 2.2 ms one shot, because `rt_base_alloc` recycles the block and
the pages stay faulted in), and the difference inverts the cross-language comparison. The same trap
caught the `Vec`-literal reproduction above: a loop the optimiser can fold measures nothing.

**The historical g5 benchmark was not measurable at its original granularity** (an A/A calibration
reported 1.266x). Its useful axes are `hashmap_insert_lookup`, `key_value_update` and
`nested_collection` under `../benchmarks/hosted`; use their checksums and repeated medians.

**A green check can be vacuous, and a proxy is not the property.** A fixture can pass while placing no
arena at all, so assert that the thing is present before asserting that it is correct; and a check that
counts a symbol measures a stand-in, so when the stand-in and the property disagree it is usually the
check that is stale. The same holds for a whole-program ledger: `test_259` once read 1 leaked block and
meant nothing, because the program failed its own assertion first.

**A balanced `--verify` ledger proves less than it looks.** Two releases can both be ledger-legal and
the answer still wrong (`optionOr(s.stripPrefix("x"), "!")` once read `4 allocated, 4 released` and
returned `""`). Assert values as well (`../tests/test_92_field_view_provenance.psm`). **`--verify` also cannot see a
use-after-free**: its allocator does not reuse a freed block at once, so a String read after its
release still reads its old bytes and the ledger stays balanced. `test_273_match_payload_returned`
is the case (`let r = parse(t); match (r) { Result.Ok(v) => { return v } ... }` printed eight NUL
bytes in an ordinary build and passed under `--verify`); it asserts the values, and the suite runs
it both ways.

**Two halves of the string hash must answer identically.** A five-byte view and a five-byte inline
string are the same key and only one reaches the runtime, so `str_hash`'s twelve-byte path assembles
the same two zero-padded words the pair holds and runs the same arithmetic as
`__builtin_string_hash`. `tests/test_147` pins it at every length across the boundary; drifting the
runtime's cutoff by one fails it.

**A new fast/slow split needs `cold` or `PRISMIO_NOINLINE`.** Since 2026-09-28 a closed executable
internalises every function but `main`, and LLVM inlines an internal function's only call whatever
its size, so a slow half kept apart by size alone is folded back into its fast half, which then grows
too large to inline into the caller's loop (key_value_update 1.28x, quicksort 1.13x until marked).
**Nothing diagnoses a missing marker; the benchmark suite does**
(`RESULTS-binary-size-and-compile-time.md`).

**`s_expression_parse`'s Prismio arm** stores its nodes in a flat `Vec<Int>` where the C++ and Rust
arms allocate one per expression (`../benchmarks/README.md`). It could now be written the other way.
