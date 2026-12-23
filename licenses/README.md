# Third-party licenses

A Prismio toolchain carries these beside its own code, each under its own license.

| Component | Where it is | License file |
|---|---|---|
| LLVM and lld 23.1.5 | linked into `bin/prismio`; `bin/wasm-ld` | `llvm.txt` |
| wasm-component-ld 0.5.31 | `bin/wasm-component-ld` | `wasm-component-ld.txt` |
| wasi-libc (wasi-sdk 35) | `lib/wasi/`, and linked into WASI programs | `wasi-libc.txt` |
| compiler-rt builtins (wasi-sdk 35) | `lib/wasi/`, and linked into WASI programs | `compiler-rt.txt` |

The WebAssembly pieces are in a toolchain packaged with `--wasi`, as every release is.
