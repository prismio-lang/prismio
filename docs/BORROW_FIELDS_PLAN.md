# Borrowing fields

Decided 2026-12-07: do what Rust does. A struct may declare that a field borrows, and every other store of a borrowed
value is refused. No count is added at run time.

```prismio
struct Lexer {
    source: String
    borrow mut diagnostics: Vec<Diagnostic>   // the caller's list; appended to, never released
    borrow options: Options                   // read, never changed
}
```

## Rules

1. `borrow name: T` or `borrow mut name: T`, with `public`/`internal` before it. `T` is a `Vec` or a struct held by pointer; a scalar, a
   `String`, a `Slice` or a plain-data struct is refused (they are copied, or are views already).
2. The field is stored as today's field is. The struct's release leaves it alone, nothing moves out of it, and
   assigning it releases nothing.
3. Giving it a value does not move that value. The value is a place that outlives the struct: not a temporary.
4. A struct with a borrowing field, directly or inside, is a **view** to `src/sema/slices.psm`, as a struct holding a
   `Slice` is: it cannot go into a global, a `Vec`, a channel or a task; it is returned only when what it borrows came
   from the caller; and it is dead once what it borrows is moved, reassigned or released.
5. A call whose result is such a struct may have borrowed any argument that is not `sink`.
6. A value read through a borrowing field is borrowed. A name given one dies when what the struct views is moved,
   reassigned or released. A
   `String` read through the field is not returned from the function whose local the struct views.
7. `borrow` is read-only: nothing reached through it can be pushed to, stored into, assigned a field, passed `inout`
   or lent on as `borrow mut`, and a name given such a value is read-only too. This is stricter than a plain
   parameter, whose struct fields can be assigned and whose `Vec` a `let mut` copy of the name can push to.
8. `borrow mut` takes only a value that may be changed where it is given, as an `inout` argument does.
9. A store through a borrowing field keeps what it displaces until the `Vec` dies: other names of the lender may be
   reading it. An element argument of a call that is also given a `borrow mut` field is passed as a copy.

## Built (2026-12-07)

- `src/sema/borrow_fields.psm`: the field's type check, and refusing to keep a value reached through a borrow field
  (a struct literal, field, element, global, `push`, `sink` argument or return), by name or by field chain (P4135). A change through `borrow` is P4136.
- `src/sema/slices.psm`: such a struct is a view; a call's result may view arguments of the borrowed type.
- AIF: the store has no owner, so the value takes none of the struct's lifetime; the field has no release.
- Codegen: assigning a borrow field is no alias that takes the source binding's release.
- PIR: the store is a borrow, not a consume, and nothing is taken out of the field.

Not tracked: a `match` binder read through a borrow field, a `sink` parameter of a `dyn` call, and a plain parameter
that is given a lent struct and assigns its fields. A name bound from a borrow field and later reassigned releases
none of its values.

## Decided: two forms (2026-12-07)

`borrow` is read-only and `borrow mut` may change. Building the split found that the first form had freed values
other names still read: a store through a borrow field released the old element at once, and a name read through the
field was not tied to the lender. Rules 6 and 9 close those (`tests/test_549_borrow_writes_park.psm`,
`tests/neg_550_borrow_read_only.psm`).

Not done before the cut: trying `borrow mut` on the `ums` lexer, parser and constants sites, to count the lenders
that cannot change what they would lend.

## Tried on the shipped sites (2026-12-08)

In a scratch copy `ums` takes `borrow mut diagnostics` and `document`, and `borrow tokens`; `ir/tiling.psm`,
`ir/nowrap.psm` and `lsp/locator.psm` take `borrow` forms; `std` `map`/`filter` and the `Process.arguments` sites take
`sink`. The trial found that a getter could not hand back what its caller lent (`return self.tokens[i]`): a return is
now refused only where the lent value dies with the function. With that, `src/`, `lsp/`, `tools/toolchain_layout.psm`
and the tests that use `map`/`filter` build with the compiler the seed was cut from, so the migration needs no second
cut. The changes are source only: temporaries bound to names before they are lent, and `mut` or `inout` where a
`borrow mut` field is given. The refusal itself has not been swept over the migrated tree.

Seed `375e4ead` was cut from 996ee5f and published on 2026-12-08.

## The refusal (built 2026-12-08)

A struct literal, field, element or global store of a borrowed parameter, or of a field reached through a borrow, is an
error (P4134), unless the field it goes into is `borrow` (`src/sema/stored_borrows.psm`). Followed: parameters that are
not `sink`, a field chain, an element or slice of one, a narrowed or `expect`ed optional, a name given any of those
and a `match` binder. An element of a borrowed `Vec` is refused only going into a struct literal, a field or a global:
a `Vec` takes a count of what it is given, and `dst.push(src[i])` was safe in every probe.

The shipped sites were all migrated, so the sweep over `src/`, `lsp/`, `tools/`, `std/`, `tests/`, the benchmarks and
the PIR probes found only fixtures, rewritten with `sink` or a global owner (`tests/neg_553_store_of_borrow.psm`).

Not followed: a value that comes back from a call or through `??`, and a field of a value the function owns
(`docs/KNOWN_ISSUES.md`).

## Order

`src/` and `ums/` are compiled by the pinned seed, so they cannot write `borrow` until a seed that reads it is cut and
published.

1. Parse, type, check and lower the field; the standard library and tests may use it.
2. Cut and publish the seed (the maintainer's step).
3. Migrate `src/`, `ums/`, `lsp/`, `tools/` and `std/`, and turn the refusal on. Done 2026-12-08.

## Not covered

- A generic field (`borrow inner: I`) is refused.
- A field read out of a value the function owns and stored twice (`docs/KNOWN_ISSUES.md`). A field moved out of a
  `Vec` element is refused since 2026-12-08 (`P4140`).
- A callee that reassigns a global is not followed, as for slices.
