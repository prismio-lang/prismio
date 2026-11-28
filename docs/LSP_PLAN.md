# Language server: what is left

`prismio lsp` is built, and the IntelliJ plugin and the VS Code extension are its clients. No other editor is
supported or planned. **Anything that would otherwise be written twice (Java and TypeScript) belongs to the
compiler or the server.** How the server works, its memory rules and measured latency are the developer docs'
*The language server* (`website/apps/developers/content/tooling/language-server.md`); the contract with the
compiler, the semantic index included, is [IDE_PROTOCOL.md](../IDE_PROTOCOL.md). Plugin work is
[INTELLIJ_PLAN.md](INTELLIJ_PLAN.md).

## Open

| Item | State | To finish it |
|---|---|---|
| **Windows** | The suite has run on the ARM64 VM; no editor has been run on Windows, and long runs have not. A path in a spelling other than the two the server canonicalises (an 8.3 name, a directory in other case) does not match. | Run an editor on the VM; then 8.3 names and path case in `overlayKey` (`src/driver/imports.psm`). |
| **Workspaces** | Only `rootUri` is read: no `workspaceFolders`, `workspace/didChangeConfiguration` or per-folder settings. | Read `workspaceFolders`; the importer search's stop directory depends on it. |
| **Missing requests** | Code lens, call and type hierarchy and selection ranges are not offered. | Add each in `lsp/features.psm` and `lsp/server.psm`. |
| **VS Code** | Not recorded as used by hand, nor its icons seen in a window. Not on Open VSX (checked 2026-11-29). | A session in the Extension Development Host; publish to Open VSX. |
| **Manifest loader** | Leaks on every load, so the server never loads a manifest on a request path (`KNOWN_ISSUES.md`). | Fix the ownership; the child process stays useful. |
| **Speed** | Ordinary programs are inside the 150 ms debounce; the compiler checking itself takes about 1.2 s (2026-10-26). | Only when large programs are common: see below. |

## If speed matters

In order of return on effort:

1. A per-file parse cache, keyed by content hash, in a checking process that stays alive.
2. A body-independent item summary: re-check only the edited function when no signature changed. Sema needs a
   per-function entry point (`semaFunction`, `src/sema/checker.psm`).
3. In-process analysis, only after the frontend can be re-entered: it still calls `exit`, keeps module-level
   mutable state, and a long-lived process must not accumulate memory. Today one child per check gives crash
   isolation and cancellation.
