# The linter: hints, gray-out and quick fixes

**Status (2026-12-27): nothing here is built.** This is E2 in [LANGUAGE_GAPS_PLAN.md](LANGUAGE_GAPS_PLAN.md).
The file is written to be handed to a session that has seen nothing else. Read it with `CLAUDE.md`,
`CODE_STYLE.md` and [IDE_PROTOCOL.md](../IDE_PROTOCOL.md).

## Goal

Someone writing Prismio should be told, in the editor, about code that is correct but could be better, and be
offered the change:

- an unused import, variable or private function turns gray, with "Remove" and "Remove all unused imports";
- an error that has an obvious repair offers it: add a cast, "did you mean `count`?", add the missing `match` cases;
- code that can be written more simply gets a quiet hint with the shorter form.

The same rules run in a terminal and in CI as `prismio lint`, and `prismio lint --fix` applies the safe ones.

**Not in scope:** formatting (`prismio fmt`), project-defined rules or plugins, performance advice from the memory
analysis (`prismio aif`), and the compiler repository's own checks (`tools/lint.py`, which is a different thing with
a similar name).

## What exists today

Measured on 2026-12-27 by opening untidy files in `prismio lsp`:

| Written | Shown |
|---|---|
| unused import, unused `let`, `let mut` never written, unused private `fn` | nothing |
| `if (flag == true) { return true } else { return false }`, `4 as Int` | nothing |
| an `Int` given where `Float` or `I64` is wanted | an error with no fix |
| `cuont` for `count` | an error with no fix |
| a library name whose module is not imported | an error, and the quick fix "Add `import std.io`" |

Pieces to build on:

- **Lint levels already exist.** `@allow`, `@warn` and `@deny` set a level for a source range
  (`lintLevelAt`, `src/common/diagnostics.psm`); `diag_warning_at_code` obeys it. The words they accept are in
  `diagLintCode` (`src/common/diag_codes.psm`): `deprecated`, `experimental`, `nodiscard`, `modifier`.
- **One fix exists.** `diag_note_add_import` writes `"fix":{"addImport":"<module>"}` on a note.
  `lsp/report.psm` reads it, `lsp/server.psm` (`diagnosticsFor`) puts it in the diagnostic's `data`, and
  `featureCodeActions` (`lsp/edits.psm`) turns it into an edit.
- **The semantic index knows most unused things.** `check --emit-index` writes every declaration and every resolved
  reference. "Declared, never referenced" over the server's own source found exactly its three dead functions and
  three dead constants, plus `main`. Functions are private to their file by default, so for them one program is
  enough to decide.
- **It does not know unused imports.** An import declaration is never the target of a reference: `std.io` looked
  unused in a file that calls `println`.

Two obstacles:

- Most type errors share the code `P4001` (`semaErrorAt`, `src/sema/checker.psm`, called from several hundred
  places). A fix cannot be chosen from the code, so it must be attached where the error is reported.
- Unreachable code is an *error* (`P4001`, two sites in `checker.psm`), because dead statements once produced invalid
  IR. It stays an error; it only gains the gray-out tag and a fix.

## Decisions

1. **Rules live in the compiler**, in a new package `src/lint/`. The server and the plugins only carry the results.
   This is the project's rule: anything both editors need belongs to the compiler or the server.
2. **Linting is a separate pass that a build never runs.** `check --lint` turns it on; the language server passes it;
   `prismio lint` implies it. `prismio build` and a plain `check` print and generate exactly what they do now.
3. **A diagnostic carries its fixes as text edits**, computed by the compiler. The server does not know what a fix
   means.
4. **A fix is *safe* or *offered*.** Safe means the program behaves the same afterwards. Only safe fixes are applied by
   `--fix`, "fix all" and cleanup on save. An offered fix is applied one at a time by a person. **A cast is always
   offered, never safe**: `Int` to `Float` can lose precision.
5. **A false alarm is worse than a miss.** A rule that cannot decide says nothing. In particular, a function that lost
   a statement to a syntax error gets no "unused" lints, and a program with an unreadable import gets none for
   imports.
6. **Lints get their own code area, `P6xxx`**, and a word for `@allow`. `tools/lint.py` needs the area in
   `CODE_AREAS` (`"src/lint/": "6"`) and `NAME_AREAS` (`"DIAG_LINT_": "6"`). Each code still has one reporting site.
7. **A name that starts with `_` is never reported as unused.** That is the way to say "on purpose".

## The fix format

In `--diagnostic-format=json`, a diagnostic is followed by zero or more records, one for each option:

```json
{"kind":"fix","schemaVersion":1,"title":"Remove `import std.math`","safe":true,"preferred":true,"group":"unused_import",
 "edits":[{"file":"/w/main.psm","line":2,"column":1,"endLine":3,"endColumn":1,"text":""}]}
```

- Positions are 1-based lines and byte columns, end exclusive, like everything else in the protocol. Edits in one
  fix do not overlap. `file` is the path as the compiler registered it.
- `group` is the lint's word; "fix all in this file" is every safe fix of one group. Empty for a fix on an error.
- A lint is a `diagnostic` whose `severity` is `warning` or the new `hint`. A new optional field `tag` is
  `unnecessary` (drawn gray) or `deprecated` (struck through).
- `fix.addImport` on a note stays until its two readers use the new record, then goes in the same commit.

On the compiler side, `src/common/diagnostics.psm` gets `diag_fix(title, safe, preferred, edits)`, valid directly after a
diagnostic and dropped with it (`dropNotes`). In text mode it prints one `help:` line with the title.

**Document this in `IDE_PROTOCOL.md` in the commit that adds it.**

## Rules

Severity `hint` is LSP severity 4: visible on the line, absent from the problem list.

### Set 1: unused code

| Word | Reports | Severity, tag | Fix |
|---|---|---|---|
| `unused_import` | an import that supplied no name; also one name of an `import {a, b} from m` | hint, unnecessary | safe: remove the line, or the name |
| `unused_variable` | a `let` never read; also one only written | hint, unnecessary | safe when the initializer has no effect: remove it. Otherwise offered: keep the call and drop the binding, or rename to `_name` |
| `unused_parameter` | a parameter never read | hint, unnecessary | offered: rename to `_name`. Never remove: callers change |
| `unused_function`, `unused_constant`, `unused_type` | a file-private declaration with no reference | hint, unnecessary | offered: remove it with its comment |
| `unused_mut` | `let mut` never assigned, passed `inout` or changed through a method | warning | safe: remove `mut` |
| (no word: `P4001`) | unreachable code, still an error | error, unnecessary | offered: remove it |

Never reported: `main`, `@test`, `@export`/`export fn`, `extern`, `@lang`, trait members and methods that implement a
trait, `self`, names beginning `_` or holding `$`, anything `public` or `internal`, and parameters of a function
used as a value (its type fixes them).

### Set 2: repairs on errors

No new diagnostics. Each attaches fixes at an existing error site.

| Error | Options offered |
|---|---|
| expected one numeric type, found another | `x as Float`; for a literal, the literal in the wanted type |
| argument types match no overload | the same, when exactly one argument differs from exactly one overload by a numeric cast |
| unknown identifier, field, method or variant | up to three "Change to `count`", by edit distance over names visible there |
| declared in a module this file does not import | "Add `import …`"; one option for each module when several declare it |
| assignment to an immutable `let` | make it `let mut` |
| `match` does not cover every case | add the missing cases |
| `T?` used where `T` is wanted | `x ?? <default>`, `x.unwrapOr(…)`, an `if (x != none)` around the statement |
| private or internal name used from outside | mark it `public` or `internal`, only when its file is the user's |

### Set 3: simpler code

| Word | From | To | Fix |
|---|---|---|---|
| `bool_comparison` | `x == true`, `x == false` | `x`, `not x` in the language's own spelling | safe |
| `needless_bool` | `if (c) { return true } else { return false }` | `return c` | safe |
| `redundant_cast` | `x as T` where `x` is already `T` | `x` | safe |
| `redundant_else` | `else` after a branch that always leaves | the body, one level out | offered |
| `redundant_clone` | `"lit".clone()` or a clone of a value used once | the value | **offered at most**: see the warning below |
| `manual_compound` | `i = i + 1` | `i += 1` | safe |
| `while_to_for` | a counted `while` whose counter is changed once, at the end | `for i in a..<b` | offered |

`+=`, `not x`, `!x`, `??` and names beginning `_` were checked against the compiler on 2026-12-27; check the other target
spellings before writing their rules. **`redundant_clone` needs the memory analysis**: a `clone()` that looks useless is often what keeps a function
allocating on every path (the developer docs' language-server page, memory rule 2). Leave it for last or drop it.

### Later: refactorings

Extract variable, extract function, inline variable, add an explicit type, write out a struct literal's missing fields (not
an error: they take defaults). These answer "what can I do here", not "what
is wrong here", so they are code actions computed on request. Plan them separately once sets 1 to 3 are in use.

## Where the pass runs

`analyzedModule` (`src/driver/compile.psm`) is: lex, parse, resolve imports, `analyzeModule` (sema). Lints run after
sema, before `diag_finish`, when `check --lint` was given.

**Sema rewrites the tree.** Patterns become `let`s, `?` and `if`-as-value leave hidden `$` variables, tuples become
`Tuple2`. A rule must only judge what the author wrote:

- use the index tables for "is it referenced": `src/index/` already undoes these rewrites and is held to the source by
  `tools/check_index.py`. Run `ixCollect` and `ixWalk` once and share the result with `--emit-index`;
- for set 3, check that the node's source text is the shape the rule is about before reporting it.

**Unused imports need one new fact:** which import made each name visible. Record it where visibility is decided
(`src/symbols/declarations.psm`: `ir_file_imports_module`, `ir_select_has`, `ir_import_alias_target`, and their callers in
`src/sema/symbols.psm`). For each reference in file F to a declaration from module M, mark F's import of M used. Then
handle the cases a reference does not show:

- a method, trait implementation or operator that is only visible because its module is imported;
- a package import (`import parse.*`) that supplies any of its modules;
- the prelude, which needs no import, so an explicit import of a prelude module is redundant rather than unused;
- imports that are statements of intent: `import std.sys…`, `import __builtin`, `import build`. Never report these.

The safe test for this rule is mechanical: remove the import and check the file still compiles.

## Phases

Each phase is useful alone and ends with the suite named in *Done when*.

**Phase 1: the pipe, with one rule.** `diag_fix`, the `tag` field, the `hint` severity, `check --lint`, `src/lint/`,
`unused_variable`. Server: pass `--lint` in `lsp/analysis.psm`, read `fix` records in `lsp/report.psm`, publish `tags` and
put fixes in `data`, answer `codeAction` from `data`. Move "add import" onto the new record.
*Done when* an unused variable is gray in VS Code and JetBrains and "Remove" works in both.

**Phase 2: the rest of set 1.** Import tracking first. Add `source.organizeImports` and `source.fixAll` code action
kinds, which is what gives editors cleanup on save.
*Done when* the corpus checks below pass for `unused_import`.

**Phase 3: set 2.** One commit for each error site.

**Phase 4: `prismio lint`.** `prismio lint [target | file] [--fix] [--deny <word>]`, over every target of the project.
Exit 1 when something denied was found. With every target loaded it can also report `public` declarations that no
target uses; the editor cannot, because it may have only one program loaded.
A `lint { }` block in `build.ums` for project-wide levels goes through the manifest's own lowering and
the table in `lsp/manifest.psm`.

**Phase 5: set 3.**

## Order with the other work

[LSP_PLAN.md](LSP_PLAN.md) groups 1 and 2 change `lsp/server.psm`, `lsp/report.psm` and `lsp/analysis.psm`, the same files
Phase 1 touches. **Start the server half of Phase 1 after those two groups have landed.** The compiler half
(`src/lint/`, `diag_fix`) can start at once. Removing an unused declaration relies on the same references as rename,
so do not offer removal of anything but file-private declarations until rename covers every program.

## Traps

- **Do not use the new `@allow` words in `src/`, `std/` or `lsp/` until a compiler that knows them is the host and the
  seed**: an unknown word in `@allow` is an error to the older one.
- **`std/` and `src/` will produce many findings.** Do not clean them up in the same change. Report the count.
- **Linting costs time on every keystroke.** Measure `check` with and without `--lint` in instructions
  (`/usr/bin/time -l`); wall time is noise on a busy machine. Budget: 10% over `check --emit-index`. On 2026-12-27 that
  was 2.7 G instructions for `lsp/main.psm` and 34.3 G for `src/main.psm`.
- **Avoid scanning a list for each reference.** The checker's slowest functions are exactly that (LSP_PLAN, group 3).
- **The server's memory rules hold**: read "Memory" in [LSP_PLAN.md](LSP_PLAN.md) before storing anything in it.
- A completion request is also a `check`. Do not pass `--lint` there.

## Tests

- **Fixtures.** How a `hint` is asserted is part of Phase 1: `@expect("P6001")` should accept a lint when the test is run
  with linting on. Every rule needs a test that it fires, and one for each "never reported" case it could hit.
- **Server.** A `lsp_lint` harness test beside the other `lsp_features_*` tests in `tests/harness/tooling.py`: tags,
  the options offered at a position, and that applying each edit gives the expected text.
- **Corpus, `tools/check_lint.py`.** Over `tests/test_*.psm`, `std/`, `lsp/` and `src/`:
  1. no crash, and the same output twice;
  2. apply every safe fix, then check: the program still compiles;
  3. for `unused_import`, the IR is byte-identical before and after;
  4. lint again: nothing safe is left.

  Check 2 is what makes the word *safe* true. A rule that fails it is not safe, or is wrong.
- **Builds unchanged:** `prismio suite` must report `cached K2` for programs the change does not touch, and
  `tools/ir_snapshot.py` must match.

## Definition of done

Sets 1 and 2 work in both editors; `prismio lint --fix` and `tools/check_lint.py` pass on this repository; the protocol,
the diagnostics pages and a "Linting" page in `../website/apps/docs` are written; E2 is removed from
`LANGUAGE_GAPS_PLAN.md`; and this file holds only what is still open.
