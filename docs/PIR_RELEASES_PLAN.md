# PIR owns every release

Written 2027-01-01. **Stages 1 to 7 are built, except that codegen still decides the releases it
already made (§4, *Stages 3 to 6 as built*). Next is stage 7b, which moves those into PIR; 8 to 10 come after.** Goal: every owned value has exactly one end in the PIR graph, on every
path, and codegen emits those ends and no others. What cannot be released says so, with a reason, at compile time.

The rule that does not change: **a leak is acceptable, a violation is not.** Anything this plan cannot prove stays a
leak; the difference is that it becomes a leak the compiler can name.

## 1 · Why values leak today

Three parties decide each release, and none of them has the whole answer.

| Who | Decides | Limits |
|---|---|---|
| AIF (`aifcore/ownership.psm`, `call_results.psm`, `dispositions.psm`) | whether an **allocation site** may be freed | one answer per site, for every value and call that passes through it. One shared element stops a whole factory |
| Codegen (`ir/stmt.psm`, `ir/expr.psm`) | whether a **name** may be freed, by asking about names: `chainAssignsName`, `chainReturnsName`, `chainLetsPartLeave` and about ten more | one answer per name, for every path. Moved on one path means kept on all |
| PIR (`take`, `drops`, `rebind`, `settle`, `delegate`) | seven special cases | writes a plan that codegen may still decline |

There are 16 places that mark a binding droppable and about 40 that ask for a release outside the scope list. A release happens
only where all the questions say yes, so every guard added to stop a double free has added leaks.

PIR has the missing information: values instead of names, and paths instead of functions. It is not asked. Its rule A1
(one consumer) is counted and not enforced. Over `src/main.psm`: 77,127 owned values, 26,795 with no consumer,
50,323 with one, **9 with more than one, and 8 read after being consumed** (both 0 since stage 2).

## 2 · What leaks, measured

`docs/pir_impact/audit.py` on this tree: 26,474 blocks leaked of 2,571,236, in 89 of 580 programs with a ledger,
0 violations. Blocks measure how often a fixture loops, not how many bugs there are: ten task fixtures are 64% of them
and four fixtures about globals 16%. **Count shapes, not blocks.**

The shapes are in `docs/pir_impact/leak_shapes/`, ten turns each:

| Shape | Allocated / leaked | What is missing | Stage |
|---|---|---|---|
| 01 `Vec` built in an inner block, read outside | 50 / 50 | a move by assignment | 3 |
| 03 moved on some paths only | 13 / 5 | an end per path | 3 |
| 06 a name once given a borrow | 12 / 10 | ownership per value, not per name | 3 |
| 18 a reassigned enum | 10 / 10 | the displaced value's end | 3 |
| 07 `if` of a view and a new value | 14 / 10 | a flag carried with the value | 4 |
| 05 second temporary in a statement | 20 / 10 | an end for a value with no name | 5 |
| 09 array literal of owned elements | 20 / 20 | an end for a frame array's elements | 5 |
| 14 a call result only stored into | 20 / 20 | an end for a value with no name | 5 |
| 02 a part returned through a call | 30 / 10 | an owner for the copy made on the way out | 6 |
| 10 a payload read, then given away | 24 / 10 | the same, or a take after the last read | 6 |
| 04 `sink` dropped on some paths | 10 / 5 | a contract for who ends a `sink` argument | 7 |
| 16 a `String` a task answers | 10 / 10 | `join` as a transfer | 8 |
| 11, 12 a global assigned or cleared | 10 / 10, 13 / 13 | an owner for a global | 9 |
| 13 one element shared | 26 / 10 | a count per object, not per site | 10 |

Shapes 08, 17, 19 and 20 leak nothing and are the controls. 15 (a `sink` argument through a `dyn` object) does not
compile at all: P1169, recorded in [`KNOWN_ISSUES.md`](KNOWN_ISSUES.md).

**What the compiler says about them.** `--pir-coverage` lists each owned value nothing releases, with its line and the
reason (stage 1). It names all of the leaking shapes above that compile, and nothing in the controls. Over the 580 programs with a ledger
(`audit.py --listed`), 25,831 of the 26,474 leaked blocks were made on, or called from, a listed line. The other 643 are
spread over 50 programs, and no cause has been looked for in most of them. 78 programs list a leak their run does not
have: most are values left on a path the run does not take, such as a test's `return fail(..)`, and some are AIF declining
to answer. For the compiler itself it lists 8,464.

## 3 · The design

**One end per owned value, on each path.** After elaboration every `OWN` value is ended by exactly one of:

| End | Meaning | Exists |
|---|---|---|
| a consumer | returned, pushed, stored, given to a `sink` | yes |
| `DROP` | released here | yes, in special cases |
| `SETTLE` | released unless it is the value that came back | yes, for some calls |
| `DELEGATE` | its holder releases it | yes, `String` fields |
| `LEAK(reason)` | nothing releases it, and why | **new** |

**AIF keeps storage; PIR takes ends.** AIF still says frame, arena, heap or counted. A `DROP` of an arena or frame
value emits nothing. A `DROP` of a counted value gives back its count.

**Elaboration** (`pir/elaborate.psm`) is one backward walk over the region tree:

- A value live into an arm that does not consume it is dropped on that arm's exits. This is rule A3, and it alone is
  shapes 01, 03 and 06.
- A value's drop goes after the last use of every view of it. `pir/sources.psm` and `pir/gone.psm`, written for P4145,
  already answer "is anything derived from this used later".
- If a view outlives the value and cannot be followed, the end is `LEAK(view escapes)`, never an early drop.

**A flag only where no proof exists.** A value owned on one path and borrowed on another (`own ?w`) carries one `i1`
through the same ports. The compiler has 2,068 such values, so each must first be tried statically.

**Codegen stops deciding.** The `RELEASE` step becomes the only source of releases, and the guards are deleted.

**Checked twice.** The verifier enforces A1, and the follow in `pir/gone.psm` is run from every `DROP` the compiler
placed: nothing may use the value, a view of it or its holder afterwards. That is the check whose absence let
double frees through, and it exists already. A finding there is P1140, a compiler bug.

## 4 · Stages

Each stage lands on its own and leaves `main` shippable. Stages 1 and 2 change no output.

**Stage 1 · See what is really released.** Record every release codegen emits against the PIR value it ends. Print
`LEAK` with a reason for each owned value that gets none. Make `--verify` name the source line of each leaked block.
*Done when* the static list and the run agree on every shape in §2, and output is byte-identical.
**Built 2027-01-01:** `pir/releases.psm` (the record), `pir/leaks.psm` (the list), `ir/debug.psm` and `lang_runtime.c`
(the lines), held by `run_pir_leaks_test`. 651 programs, 0 differ from the compiler before it.

**Stage 2 · Elaborate in shadow.** Fix the 9 + 8 findings of §1 first: each is a wrong graph or a real bug. Then place
every end, emit nothing from it, and compare with stage 1's record. Each disagreement is one of: PIR drops and codegen
leaks (a gain), codegen drops and PIR does not (PIR is wrong, or codegen is unsafe), or a different place.
*Done when* no disagreement of the second kind is left over `tests/`, the benchmarks and the compiler.
**Built 2027-01-01:** `pir/elaborate.psm` (the ends), `pir/shadow.psm` (the comparison, printed by `--pir-coverage`), held by
`run_pir_elaborate_test`. 651 programs, 0 differ from the compiler before stage 1.

*The 9 and the 8.* The 9 were `drops.psm` ending a name that an `inout` argument had already handed on, a `drop path` for a value with
nothing to release. The 8 were the count itself: a `DELEGATE` names what its struct was just given and reads nothing. Over the whole
corpus one finding is left, in `test_411`: `let either = if c { v[0] } else { P { … } }` leaves the value under two names, the
hidden `$v0` and `either`. Dropping the first changes emitted code, so it waits for stage 3.

*The comparison*, over 631 programs:

| Releases codegen emits | 14,645 |
|---|---|
| PIR places one at the same exit | 14,446 |
| PIR places it, at another point of the same path or by a flag | 68 |
| a task's handle, which is counted and has no one owner (stage 8) | 131 |
| **PIR places none** | **0** |

35 more releases the record cannot attribute, so they are in no row: 31 free a loop's kept buffer (`$reuse.…`) at an exit written above its `let`,
and 4 free what a store displaced (`replaced.…`).

PIR also ends 9,221 values that codegen releases nowhere, 8,443 of them in the compiler, and shapes 01, 02, 03, 05, 06, 14 and 16. It
withholds 2,766 ends and says why: owned on some paths only, a view that outlives the value, what a store displaced.

*Are the ends safe?* The comparison cannot say, since an early end agrees with it too. So `--pir-run --pir-coverage` runs a program with PIR's
ends applied, and stops at a use after an end or at a second end. Of 621 programs, 475 finish, 133 reach something the interpreter does
not model, 10 fail the same way without the ends, 3 run out of time, and none is stopped. The first such run stopped 24, and four kinds
were real faults that the comparison had passed:

- a parameter's object, ended by the callee under the name an arm gives it;
- an argument ended after a `spawn`'s call, while the task still reads it;
- what a store displaced, while the caller or an older view still reads it;
- one object under two owned names: one Vec given twice as `inout`, and the `b` of `a ?? b`.

The run does not check `String` ends (a copy the compiled program makes is the same object there), ends that take a flag, or what goes with the
value that holds it. Stage 3 needs ASan for those.

**Stage 3 · Switch locals over**, one class at a time: `String`, then `Vec`, then structs and enums, then reassigned
locals. Ends stay at scope exit at first, so functions with no leak keep identical IR and every difference is a leak
fixed. Each class deletes its name guards in the same commit. *Done when* 01, 03, 06 and 18 are at 0.

**Stage 4 · Flags** for `own ?w` that stage 3 could not settle. *Done when* 07 is at 0 and the benchmarks are
unchanged.

**Stage 5 · Values with no name.** Temporaries, array elements and discarded results are ordinary values in the graph,
so they get the same walk. Removes `irHoistBorrowedTemporaries` and the release lists beside calls. *Done when* 05, 09
and 14 are at 0.

**Stage 6 · Copies on the way out.** Codegen copies a `String` that outlives its owner, and nothing owns the copy. Make
it a `COPY` node (the old plan's *materialise*), so it is an owned value like any other. *Done when* 02 and 10 are at 0.

### Stages 3 to 6 as built (2027-01-02)

Not as designed. Codegen keeps every release it made before, and PIR adds the ones it leaves out. One mechanism serves all
four stages, `pir/objects.psm` (which objects, and where they end) and `ir/objects.psm` (the code):

- Each object PIR ends and codegen leaks gets a hidden **slot** in the frame, null at entry. It is filled where the object is
  made, emptied where it is given away, and released where it has ended. An empty slot is the flag of stage 4: releasing it does nothing.
- An object is known by the expression that makes it, so a temporary, an array's element and a discarded result (stage 5) need no name.
- An object a loop carries has a second slot for the one before. Where a loop could keep two at once, it gets no slot.
- Codegen notes the places while it writes a function, and the slot's code goes in at the end, only for objects the release record
  shows were not released. So nothing is ever released by both.
- Stage 6: where a `String` is lent to something that keeps it, PIR asks codegen for a copy and releases the original. The
  copy is an instruction, not a `COPY` node in the graph.

| | Before | After |
|---|---|---|
| Shapes 01, 02, 03, 05, 06, 07, 09, 10, 14, 18 | all leak | **0 leaked** |
| Blocks leaked over the 421 test programs with a ledger | 18,642 | 15,883, none worse, 0 violations |
| The hosted benchmarks' IR | | identical |
| Instructions to compile `src/main.psm` | 108.4 G | 115.0 G (**+6.1%**, against the +2% of §6) |

*Safety.* AddressSanitizer finds nothing in the 544 changed programs that finish (540 with `--debug`), nor in the compiler itself
built with it, over `src/main.psm` and all of `tests/`. It found faults on the way that `--verify` read as 0
violations; `test_886` holds their shapes, and shape 21 is one of them.

**What of these stages is not done.** The name guards, `irHoistBorrowedTemporaries` and the release lists beside calls are still there.
They can go only where PIR would place the release they guard, and it would not for 633 of the 1,597 objects codegen releases in
the compiler and 189 of 1,509 in a third of `tests/`:

| Why PIR gives the object no slot | Compiler | Tests |
|---|---|---|
| AIF has no record of the site | 313 | 5 |
| the graph has no end for it | 141 | 43 |
| it is stored where it was only lent | 132 | 35 |
| its fields are copied into what holds it | 30 | 11 |
| other | 17 | 95 |

Deleting the guards today would turn those into leaks. The first three rows are the work that has to come first.

Shape 21 (a function that hands back its argument on one path and a new object on another) still leaks 2 blocks: the caller cannot
tell which it got.

**Stage 7 · Calls.** Apply decision D1, and give `dyn` calls and function values one signature. *Done when* 04 is at 0
and 15 compiles and is at 0.

*As built (2027-01-02).* 04 and 15 are at 0. `pir/held.psm` finds the `sink` parameters a callee has to release itself and
gives each a slot; `pir/methods.psm` gives a trait method the join of its implementations' signatures
([`spec/PIR.md`](spec/PIR.md) §10.1b, §10.1c). Function values already had one signature, which borrows every argument.
Of 1,172 programs the rule refused one, `test_618`, which now clones. On the way: a local dropped in one arm only was
never released where a written `return` followed, and is now.

*Left.* `return if k { a } else { new }` leaks `a` where `k` is false. Shape 21 still leaks its 2 blocks. Checked with the
probes, AddressSanitizer and the ledger over the corpus; **the full suite, the gate, the fixpoint, the benchmarks and the
compile cost were not run after this stage**, nor after the merge with `main`. One measure before its last changes read
126.6 G instructions for `src/main.psm`, against 115.0 G after stage 6, so the cost needs a look first.

**Stage 7b · Move codegen's releases into PIR. Decided 2027-01-02, and next.** Codegen's release logic is not repaired any
more: a wrong or missing release is fixed by PIR taking that kind of value over, and the codegen rule for it is deleted.
Today PIR only adds what codegen leaves out, so most releases are made where the verifier cannot see them.

*Two rules throughout.* One kind of value moves at a time, and its guards go in the same commit, so nothing is ever decided
twice. And leaks never rise: a kind moves only when PIR declines none of the objects codegen releases of it.

| Step | Work | Done when |
|---|---|---|
| 7b.0 | The checks stage 7 still owes, and its compile cost. Count the table above again: it is from before stage 7 | all green, cost explained |
| 7b.1 | A record for every site AIF does not know (313 in the compiler, half of the total). Find which expressions they are first | that row is 0 |
| 7b.2 | An end in the graph for every owned value (141) | that row is 0 |
| 7b.3 | What is stored where it was only lent (132), and fields copied into their holder (30): a `COPY` node, or a second owner the graph names | both rows are 0 |
| 7b.4 | Releases become nodes. A slot's release is a `DROP` in the graph, conditional where the value is owned on some paths, and codegen emits those | every release PIR makes is a node in `--emit-pir` |
| 7b.5 | Switch: `String`, then `Vec`, then structs and enums, then temporaries and what a store displaced | the name guards, `irHoistBorrowedTemporaries` and `irPirCheckReleases` are gone |
| 7b.6 | The verifier enforces A1: one end on every path, nothing read after it. A finding is P1140 | `test_411` has no exception, and the corpus has no finding |

7b.1 to 7b.3 are independent of each other. 7b.5 needs all of them for the kind it moves, and 7b.4.

*Evidence for each step:* AddressSanitizer over every program whose IR moved and over the compiler built with it, the ledger with
none worse, the benchmarks, and the compile cost. The cost should fall at 7b.5, when work stops being done twice; nothing
has measured that.

*What this does not fix.* The verifier checks the graph, not whether the graph is true. If PIR takes a value with two owners
for one with one, it places a wrong release and agrees with itself (decision D5). Foreign functions, raw pointers, calls
through function values and values read back out of a container stay unseen until each has a rule. Counted values are still
counted at run time.

**Stage 8 · Tasks.** `spawn` consumes what it is given, and `join` answers an owned value. A handle joined twice needs a
rule first. *Done when* 16 is at 0, and each block `test_608` and `test_609` still leak has a `LEAK` reason.

**Stage 9 · Globals**, if D2 says so. *Done when* 11 and 12 are at 0.

**Stage 10 · Shared objects.** Shape 13 and the other counted cases need AIF to tell two objects of one site apart. This
is research, not plumbing, and the plan is worth doing without it.

**Order.** 1 and 2 are required first. 3 comes next, since everything after uses its walk. 4, 5 and 6 are independent of
each other. 8 needs 7. 7b comes before 8, 9 and 10, so that
those are written once, in PIR.

## 5 · Decisions for the maintainer

**D1 · Who ends a `sink` argument? Decided 2027-01-02: the callee.** Before, the caller still owned it, unless analysis sees the callee
keep or drop it. Making the callee own it is simpler and fixes shape 04, `dyn` and much of the task work. The cost is
source compatibility: this compiled, and is now P4145, because `read` would release `c`.

```prismio
let n = c.name
read(c)        // fn read(sink c: C) -> Int, which only reads it
println(n)
```

It broke one test and nothing in `std/`, the benchmarks or the docs examples. It
also changes the call contract, so a library compiled before it cannot be mixed with a program compiled after it.

**D2 · Do globals release what they replace? (stage 9)** *Recommended:* yes on assignment and `clear`, no at program exit,
where it costs time and frees nothing useful. A view of the old value must keep it alive or be refused.

**D3 · May ends move to the last use?** Nothing in the language can observe it: `drop` is not a destructor, and a type
cannot define one. It lowers peak memory and may change speed either way. *Recommended:* not in stages 1 to 9. Measure it
afterwards as its own change.

**D4 · Should a user see `LEAK`?** *Recommended:* on request, as `prismio aif --leaks`, and never as an error.

**D5 · Is a value with two owners an error?** Today `--pir-coverage` prints it and nothing refuses it (decided 2027-01-01). It is
the main double free left in ordinary programs, and what 7b cannot check. Refusing it would also refuse programs that are
sound, such as a shared counted element. *Recommended:* count the programs it breaks, as was done for D1, and decide before 7b.6.

## 6 · Risks

| Risk | Guard |
|---|---|
| A leak becomes a double free or a use after free | the follow from every `DROP` (§3); ASan (`tools/sanitizer_smoke.py`) on every shape and every fixture whose releases changed. `--verify` alone is not evidence: it reads 0 violations on programs ASan stops |
| A wrong mode in the graph: PIR calls a value owned that AIF knows is shared | stage 2's comparison, before anything is emitted |
| Slower programs, from more frees and flags | `prismio bench` per stage, in CPU time. Stop and measure at a loss over 1% on any workload |
| Slower compiles | instruction count on `src/main.psm`, at most +2% over the whole plan. Building the compiler peaks at 2.7 GB today |
| The AIF oracle disagrees | `tools/aif_differential.py` per stage; stages 7 and 8 change its constraints |
| Two deciders for a long time (the state since stage 3) | stage 7b: a class is switched and its guards deleted in the same commit |

**If stage 2 does not converge**, stop there. Stage 1 alone still gives named leaks, and the disagreement list says which
of PIR or AIF is wrong.

## 7 · What is finished at the end

- A1 enforced by the verifier, and every release in the output traceable to one node.
- Shapes 01 to 12, 14, 15 and 16 at 0 leaked. 13 at 0, or a `LEAK` with its reason.
- The name guards, the hoisting pass and the two-list check (`irPirCheckReleases`) gone.
- Each fixed entry removed from [`KNOWN_ISSUES.md`](KNOWN_ISSUES.md), and [`spec/PIR.md`](spec/PIR.md) §7.2, §7.3 and
  §7.8 rewritten to match.
