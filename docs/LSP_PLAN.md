# Language server: what is left

`prismio lsp` is built, and the IntelliJ plugin and the VS Code extension are its clients. No other editor is
supported or planned. **Anything that would otherwise be written twice (Java and TypeScript) belongs to the
compiler or the server.** How the server works, its memory rules and measured latency are the developer docs'
*The language server* (`website/apps/developers/content/tooling/language-server.md`); the contract with the
compiler, the semantic index included, is [IDE_PROTOCOL.md](../IDE_PROTOCOL.md). Plugin work is
[INTELLIJ_PLAN.md](INTELLIJ_PLAN.md); hints, gray-out and quick fixes are [LINT_PLAN.md](LINT_PLAN.md).

The groups below come from an audit on 2026-12-27 (compiler built 26 Dec, Apple M5, machine under other load, so
wall times are approximate and instruction counts are the ones to compare). Groups 1 (the bugs) and 2 (responsiveness)
are done. Do the rest in order. **Delete an item when it is done.**

## Group 3: the compiler's part of the time

What one check retires, in instructions:

| Program | parse and imports | sema | index | total |
|---|---|---|---|---|
| `lsp/main.psm` | 1.2 G | 0.8 G | 0.8 G | 2.8 G |
| `src/main.psm` (141,000 lines) | 9.8 G | 11.6 G | 13.2 G | 34.5 G |

**Every change here must leave the generated IR byte-identical** (CLAUDE.md, *Runtime surface*).

**3.1 Linear searches in the checker.** Shares are of a profile that missed the start of the run:
- `langDeclarationCount` and `langDeclarationAt` (`src/ast/lang_marks.psm`), about 16%: compare every language item by
  name on every question. Index them by id.
- `monoImplements` (`src/sema/generics.psm`), about 10%, inlined into `monoCheckOneBound`: walks every declaration of the program
  for each bound. Index `impl` declarations by trait in `src/sema/decl_index.psm`, keeping source order.
- `packTemplateNamed` (`src/sema/packs.psm`), about 3%: the same walk for packs.
- `importsModuleId` (`src/symbols/declarations.psm`), about 1.5%: scans every import of every file.

**3.2 File probes.** `file_exists` (`runtime/`) opens and closes the file; use `stat`, and keep its answer for a directory what it is
now. The compiler also asks for its own executable's directory and the library root over and over: ask once.

**3.3 Completion writes the whole index.** About 24,300 lines to use 525 in a small program, 317,000 to use 749 in the compiler.
With `--complete`, write only the `context` and `completion` records, and skip the work behind the rest.

**3.4 The index is not grouped by file.** Every request reads all of it four or five times; one file needs 1.7 MB of the compiler's
30 MB. Group records by file and record where each group starts, so a request reads its own part. Only worth doing if hover
on the compiler (about 47 ms) is still above 20 ms after the rest; ordinary programs answer in 3 ms.

A parse cache is **not** the first thing to build: parsing and imports are 28% of the compiler's check. It becomes interesting
once 3.1 to 3.3 are done, since it is the largest part for an ordinary program (44%).

## Group 4: simplify

No behaviour changes except 4.6.

| # | Change | Why |
|---|---|---|
| 4.1 | Delete `indexParameters`, `indexField` (`index.psm`), `runCapturedAnyStatus` (`runner.psm`), `INVALID_PARAMS`, `INTERNAL_ERROR` (`protocol.psm`), `CheckReport.errors` and `.warnings` | never used |
| 4.2 | Replace the merge sorts in `tokens.psm` with `sort` and `sortBy` | `std` has them |
| 4.3 | One loop behind `runCaptured` and `runCapturedErrors` | they differ in the stream |
| 4.4 | One function that builds the `check` arguments | written in `analysis.psm` and `completionrun.psm` |
| 4.5 | One offset-to-line function in `positions.psm`, by binary search; one writer for a range; one word-byte test | 4, 3 and 5 copies |
| 4.6 | One rule for where a new import goes: sorted | the quick fix adds it last, completion sorts it |
| 4.7 | Have the index carry a function's parameters | `featureSignatureEntry` and `completionParameterNames` parse the signature the compiler just printed |
| 4.8 | Correct stale text: `tests/test_runner.py` in `manifest.psm`; the reference to `uri.psm` and the claim about `Vec` stores in `documents.psm`; the machine-level module names in `IDE_PROTOCOL.md` (`std.raw` is `std.sys` now); `var` in `completionDeclaresName`; "85,000 lines" | wrong today |

**Keep, on purpose:** a child process for each check (the frontend has about 380 module-level mutable variables and calls
`exit`), and the scratch file for each document (it is the overlay the compiler reads).

## Memory: which rules still hold

Checked on 2026-12-27 with small programs, 3,000 rounds of a 131 KB string:

| Doing this | Peak | |
|---|---|---|
| storing into a struct field through `self` | 425 MB | leaks |
| `push` then `removeAt` on a `Vec<String>` | 426 MB | leaks |
| storing into a `Vec<String>` element | 2 MB | does not leak any more |
| a local `substring` | 2 MB | does not leak here; not re-tested inside the server |

The manifest loader still leaks on every load, so the server never loads one on a request path (`KNOWN_ISSUES.md`).
`lsp_features_memory` holds the server to its limit; run it after any change to what the server keeps.

## After the groups

| Item | State | To finish it |
|---|---|---|
| **Code lens** | VS Code (`manifest.ts`) and JetBrains (`UmsManifest.java`) each parse `build.ums` to offer Run and Debug. | Serve lenses from the manifest the server already reads, then delete both. |
| **Workspaces** | Only `rootUri` is read: no `workspaceFolders`, `workspace/didChangeConfiguration` or per-folder settings. | Read `workspaceFolders`; the importer search's stop directory depends on it. |
| **Text sync** | Every change sends the whole document. | Incremental sync, if a large file shows the cost. |
| **Missing requests** | Implementation, call and type hierarchy, selection ranges, `willRenameFiles`, semantic token ranges and deltas, `completionItem/resolve`. | Add each in `lsp/features.psm` and `lsp/server.psm`. |
| **Windows** | The suite has run on the ARM64 VM; no editor has been run on Windows, and long runs have not. A path in a spelling other than the two the server canonicalises (an 8.3 name, a directory in other case) does not match. | Run an editor on the VM; then 8.3 names and path case in `overlayKey` (`src/driver/imports.psm`). |
| **VS Code** | Not recorded as used by hand, nor its icons seen in a window. Not on Open VSX (checked 2026-11-29). It watches files itself as well as through the server's registration, so a save may arrive twice (from reading). | A session in the Extension Development Host; drop one watcher; publish to Open VSX. |
| **More speed** | See group 3. | A parse cache keyed by content; an item summary so that only the edited function is rechecked (`semaFunction`, `src/sema/checker.psm`); a warmed process that forks for each check, which needs no reset of the frontend but does not exist on Windows. |
