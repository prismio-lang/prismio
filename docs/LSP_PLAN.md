# Language server: what is left

`prismio lsp` is built, and the IntelliJ plugin and the VS Code extension are its clients. No other editor is
supported or planned. **Anything that would otherwise be written twice (Java and TypeScript) belongs to the
compiler or the server.** How the server works, its memory rules and measured latency are the developer docs'
*The language server* (`website/apps/developers/content/tooling/language-server.md`); the contract with the
compiler, the semantic index included, is [IDE_PROTOCOL.md](../IDE_PROTOCOL.md). Plugin work is
[INTELLIJ_PLAN.md](INTELLIJ_PLAN.md); hints, gray-out and quick fixes are [LINT_PLAN.md](LINT_PLAN.md).

**Delete an item when it is done.**

## Memory: what still leaks

Measured on 2026-12-27 with small programs, 3,000 rounds of a 131 KB string:

| Doing this | Peak |
|---|---|
| storing into a struct field through `self` | 425 MB |
| `push` then `removeAt` on a `Vec<String>` | 426 MB |

So text that changes is kept in `Vec` elements, which release what they replace. The manifest loader still leaks on
every load, so the server never loads one on a request path (`KNOWN_ISSUES.md`). `lsp_features_memory` holds the
server to its limit; run it after any change to what the server keeps.

## Left to do

| Item | State | To finish it |
|---|---|---|
| **Signature help offsets** | A parameter's place in the label is sent in bytes, and a client counts UTF-16 code units, so a signature with a non-ASCII name before a parameter is marked a few characters late. | Convert the offsets of `parameterSpans` (`lsp/signature.psm`) in `featureSignatureEntry` when the client counts UTF-16. |
| **Code lens** | VS Code (`manifest.ts`) and JetBrains (`UmsManifest.java`) each parse `build.ums` to offer Run and Debug. | Serve lenses from the manifest the server already reads, then delete both. |
| **Workspaces** | Only `rootUri` is read: no `workspaceFolders`, `workspace/didChangeConfiguration` or per-folder settings. | Read `workspaceFolders`; the importer search's stop directory depends on it. |
| **Text sync** | Every change sends the whole document. | Incremental sync, if a large file shows the cost. |
| **Missing requests** | Implementation, call and type hierarchy, selection ranges, `willRenameFiles`, semantic token ranges and deltas, `completionItem/resolve`. | Add each in `lsp/features.psm` and `lsp/server.psm`. |
| **Windows** | The suite has run on the ARM64 VM; no editor has been run on Windows, and long runs have not. A path in a spelling other than the two the server canonicalises (an 8.3 name, a directory in other case) does not match. | Run an editor on the VM; then 8.3 names and path case in `overlayKey` (`src/driver/imports.psm`). |
| **VS Code** | Not recorded as used by hand, nor its icons seen in a window. Not on Open VSX (checked 2026-11-29). It watches files itself as well as through the server's registration, so a save may arrive twice (from reading). | A session in the Extension Development Host; drop one watcher; publish to Open VSX. |
| **More speed** | A check of the compiler is about 10 G instructions, a completion 12 G. Hover on `src/sema/checker.psm` takes 17 ms, reading the whole 30 MB index; grouping the index by file is worth doing only if that grows. | A cheaper function boundary: `ir_clear_local_var_types` (`src/symbols/bindings.psm`) relinks every module-level binding and `$fn$` key for each function. A parse cache keyed by content; an item summary so that only the edited function is rechecked (`semaFunction`, `src/sema/checker.psm`); a warmed process that forks for each check, which needs no reset of the frontend but does not exist on Windows. |
