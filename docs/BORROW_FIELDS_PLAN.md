# Borrowing fields

Decided 2026-12-07: do what Rust does. A struct may declare that a field borrows, and every other store of a borrowed
value is refused. No count is added at run time.

```prismio
struct Lexer {
    source: String
    borrow diagnostics: Vec<Diagnostic>   // the caller's list; appended to, never released
}
```

## Rules

1. `borrow name: T`, with `public`/`internal` before it. `T` is a `Vec` or a struct held by pointer; a scalar, a
   `String`, a `Slice` or a plain-data struct is refused (they are copied, or are views already).
2. The field is stored as today's field is. The struct's release leaves it alone, nothing moves out of it, and
   assigning it releases nothing.
3. Giving it a value does not move that value. The value is a place that outlives the struct: not a temporary.
4. A struct with a borrowing field, directly or inside, is a **view** to `src/sema/slices.psm`, as a struct holding a
   `Slice` is: it cannot go into a global, a `Vec`, a channel or a task; it is returned only when what it borrows came
   from the caller; and it is dead once what it borrows is moved, reassigned or released.
5. A call whose result is such a struct may have borrowed any argument that is not `sink`.
6. A value read through a borrowing field is borrowed.

## Built (2026-12-07)

- `src/sema/borrow_fields.psm`: the field's type check, and refusing to keep a value reached through a borrow field
  (a struct literal, field, element, global, `push`, `sink` argument or return), by name or by field chain (P4135).
- `src/sema/slices.psm`: such a struct is a view; a call's result may view arguments of the borrowed type.
- AIF: the store has no owner, so the value takes none of the struct's lifetime; the field has no release.
- Codegen: assigning a borrow field is no alias that takes the source binding's release.
- PIR: the store is a borrow, not a consume, and nothing is taken out of the field.

Not tracked: a `match` binder read through a borrow field, and a `sink` parameter of a `dyn` call. A name bound from a
borrow field and later reassigned releases none of its values.

## Open before the seed cut: may a borrow change what it was lent

A struct appends to a `Vec` through a borrow field even where the lender holds it as a plain parameter or a `let`
without `mut`, which a direct `push` refuses. Either `borrow` becomes read-only with a mutable form beside it, or its
value must be changeable like an `inout` argument. The syntax follows from the answer, so it comes before the cut.

## Then the refusal

A struct literal, field, element or global store of a borrowed parameter, or of a field reached through a borrow, is an
error (P4134), unless the field it goes into is `borrow`. The shipped sites are counted in `docs/KNOWN_ISSUES.md`.

## Order

`src/` and `ums/` are compiled by the pinned seed, so they cannot write `borrow` until a seed that reads it is cut and
published.

1. Parse, type, check and lower the field; the standard library and tests may use it.
2. Cut and publish the seed (the maintainer's step).
3. Migrate `src/`, `ums/`, `lsp/`, `tools/` and `std/`, and turn the refusal on. Until then the use-after-free in
   `docs/KNOWN_ISSUES.md` stays open.

## Not covered

- A generic field (`borrow inner: I`) is refused.
- An element or field binding stored twice, and a field moved out of an element view, need the refusal to follow
  bindings, not only parameters; decided with step 3.
- A callee that reassigns a global is not followed, as for slices.
