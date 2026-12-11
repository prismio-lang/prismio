# Function types and storable closures (gaps C2): design

Approved and step 1 built 2026-11-29 (`src/sema/fn_types.psm`, and "Function values" in `src/sema/checker.psm`).

## Today

- A closure is a struct of its captures and a `call` function; it is passed as a generic `F`
  (`src/sema/checker.psm`, `semaLowerClosure`). There is no type to write for one, so it cannot be a field, a
  `Vec` element or a plain return type.
- A named function is not a value.
- Captures are by value: a copy for a scalar, a move for an owned value. A closure that assigns a captured scalar
  keeps its own copy between calls (a counter closure answers 1, 2) and the outer variable does not change, with no
  diagnostic.
- `dyn Trait` cannot be reused: a trait object is a stack pair that may not be stored or returned
  (`semaCheckDynPositions`).

## Design: defunctionalization

`fn(Int) -> String` becomes a compiler-made payload enum, one per function type, with one variant per closure or
named function that the program turns into that type. A call is a `match` on it that calls the variant's `call`.

```
enum Fn$Int$String { C0(Closure$12$1), C1(Closure$20$2), C2 /* a named function */ }
```

The compiler sees the whole program (libraries carry their source), so the set of variants is closed. This is
Reynolds' defunctionalization; MLton compiles closures this way for a whole program, and Roc's lambda sets are a
specializing form of it.

In 0.4.0, package components whose compilation sees function values are marked in the `.plib`.
Consumers compile those components from their archived source, so the dispatch table and the
representation of stored function values are generated together with the app's callbacks.

Why it fits here:

- **No new memory-model work.** A function value is a payload enum: it is moved, stored, returned and released by
  rules the compiler and the AIF oracle already have.
- **No function pointers and no unsafe code.** A tag outside the set cannot be made.
- **Calls are direct** after the match, so LLVM can inline them.

Costs: one `match` per call; code size grows with the number of closures of one type; a function value cannot be
handed to C as a callback; if separate compilation ever arrives, the set stops being closed.

## Safety rules

1. A function value owns its captures. Calling borrows it; assigning it moves it.
2. A capture that is a borrow (a parameter that is not `sink`, a `dyn` object, a slice or element view, an `inout`
   parameter) is refused in a closure that becomes a function value, unless it is copied first. Such a value could
   outlive what it borrows.
3. Assigning a captured variable is an error when the enclosing function reads that variable after the closure is
   created. A closure that keeps state nobody else reads stays legal. For the first version, a closure that assigns
   a capture cannot become a function value, because calling borrows it.
4. Spawning a task with a function value is refused until it is designed.

## Measured on a hand-written version (2026-11-29, `--verify`, compiler at `fbce756`)

| Shape | Result |
|---|---|
| 150 values of three variants in a `Vec`, one in a struct field, returned from functions, elements replaced | 330 allocated, 330 released, 0 violations |
| The same, also overwriting a field through a `Vec` element | 3 blocks leaked, 0 violations (the displaced-field limit in `KNOWN_ISSUES.md`) |
| A variant holding a value of its own enum, built by a helper function | **double free**, fixed 2026-11-29 |

## Order

0. Done: the recursive-enum double free, and a one-variant payload `match` failing PIR verification.
1. Done: the `fn(...)` type, closures and named functions converting to it, calls, safety rules 1, 2 and 4.
2. Done 2026-12-02: rule 3's diagnostic (`closureAssignedCaptures` in `checker.psm`; `neg_486`). A function value that
   keeps state of its own works (`test_484`). A read is refused when it comes textually after the closure, so a loop
   body that reads the variable earlier in the text is not caught.
3. Next, left from step 1: an optional function type (`fn()?` parses as an optional result); `if`/`match` as values with
   closure branches (the temporary takes the first branch's closure type); the variants are laid out side by side, so
   a value grows with the number of closures of one signature (see `sema/enums.psm`, overlapping payloads).
4. Later: inferred closure parameter types, C callbacks, spawning with a function value.
