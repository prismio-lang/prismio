# `std.json` plan: the public API

The next shape of `std.json`. What exists today is `std/json.psm` (833 lines): `parseJson` builds a
**tape** (yyjson/simdjson-style columns, nothing copied until asked), `JsonWriter` streams output.
The language server is its main user (`lsp/*.psm`, about 26 call sites). This plan keeps the tape,
which is the right performance design, and fixes the surface around it.

Release: **v0.4.0** (moved from v0.3.0 by the maintainer, 2026-12-02: none of §0.1 was built), built **after** the language features it needs (§0.1).
Research done 2026-11-30 on Rust (`serde_json`), Go
(`encoding/json` v1 and the v2 experiment in Go 1.25), Swift (`Codable`), C# (`System.Text.Json`),
Zig (`std.json`), simdjson and yyjson. §1 says what was taken from each and what was not.

## 0. Constraints from the language (read first)

These decide most of the design; each was checked in the docs on 2026-11-30.

| Fact | Consequence |
|---|---|
| **No derive yet** (`language/macros`); `@derive` is planned: `LANGUAGE_GAPS_PLAN.md` C4 (P1, step 2 of its order) and `TAG_PLAN.md` "Later" | Typed mapping is a trait the user implements by hand (§5) until C4 lands; then `@derive(JsonDecode, JsonEncode)` writes the same impl (§5.1). C4 is scoped to `Eq`/`Display`, so it must also cover a trait `std` declares (§5.1) |
| **No borrowed references in structs** (`language/lifetimes`: no reference type in source) | A node cannot carry a pointer to its document, so `doc.root["a"]["b"]` chaining is impossible. Access goes through the document (§3) |
| **A `HashMap` value cannot be an owned type yet** | No `Map<String, JsonValue>` tree. The tape stays the DOM; an owned mutable tree waits (§8) |
| **`Result<T, E>` with `?` propagation exists** | Every fallible call returns `Result<_, JsonError>`; decoders compose with `?` |
| **Static trait methods exist** (`fn from(v: T) -> Self`, called `U.from(v)`) | `T.decodeJson(doc, node)` works in generic code |
| **Calls are flat names; a module path may qualify** (`std.json.parseJson`) | Public free functions keep a `Json` in their name |
| **`x[i]` is `x.at(i)`** | `doc[node]` cannot take a key and a node at once; lookups are methods |
| **`Int` is 32 bits** | JSON ids are routinely 64-bit: `i64` readers are first-class, and an out-of-range `int` is `none`, never truncated |
| **No SIMD types** (`stdlib/math` lists them as not available); `std.sys` `asm` takes one `U64` operand, no vector registers | Stage 1 of the simdjson port cannot be written in `.psm` today (§0.1, item 1) |
| **A user `Iterator` cannot yield `(key, value)`**, and an iterator cannot hold a borrow of the document (`language/control-flow`) | `for (name, node) in doc.members(obj)` cannot be written today (§0.1, item 3) |
| `trailingZeros` / `leadingZeros` exist on every integer type (`std/math.psm`) | The index's bit-extraction loop needs nothing new |

### 0.1 Built first: the limiting features

Decided: these land before `std.json` is rebuilt, all before the rebuild (now v0.4.0). Each gets its own plan; this list
is what JSON needs from it.

1. **Portable SIMD in the language**, so the simdjson port is `.psm`, not C (§7):
   - `Simd<T, N>` for `T` in `U8 I8 U16 I16 U32 I32 U64 I64 F32 F64` and `N` in 8, 16, 32, 64,
     lowered to LLVM's `<N x T>`. LLVM then emits NEON, SSE/AVX or WebAssembly `simd128` from one
     source, and a freestanding target gets the same code.
   - Lane-wise `+ - & | ^ ~`, shifts, `splat(x)`, unaligned `load(bytes, at)`.
   - Comparisons return `Mask<N>`; `mask.bits` is the lanes as an integer (`U16`/`U32`/`U64`, LLVM's
     `<N x i1>` bitcast), `select(mask, a, b)`.
   - `swizzle(table, indices)`: a lookup with run-time indices, which simdjson's classification
     needs. LLVM has no portable form, so the builtin lowers to `tbl` on AArch64, `pshufb` on x86 with
     SSSE3, and a scalar loop elsewhere.
   - `clmul(a: U64, b: U64)`: carry-less multiply for the in-string mask, lowered to `pmull` or
     `pclmulqdq`, with a six-step shift-and-xor fallback (`x ^= x << 1`, `<< 2`, … `<< 32`).
   - Compile-time target queries (`__builtin_target_*` already exist for `std`) so code can pick a
     kernel per target. **Run-time dispatch** (AVX2 on a binary built for baseline x86-64) needs
     `@target`/function multiversioning (`TAG_PLAN.md` "Later") and is **not** in v0.3.0.
   - A builtin lands in five tables plus a seed refresh; the AIF oracle fails quietly if one is
     missed.
2. **`@derive` for a trait `std` declares**, with field tags (`LANGUAGE_GAPS_PLAN.md` C4, widened;
   §5.1 lists what JSON needs).
3. **Iterating a document without allocating.** Either a non-escaping *view* struct (a struct that
   may hold a borrow of a parameter and may not outlive it), or `(key, value)` destructuring from
   an `Iterator` plus an iterator that holds only indices. A view also unlocks
   `doc.root["params"]["id"]` chaining (§0 row 2).

**`std.json` waits for all three** (decided 2026-11-30): no interim API that returns a `Vec` from
`elements`/`members`, and no hand-written-only release before `@derive`.

Not a prerequisite: the owned `JsonValue` tree (§8) waits for a `HashMap` that holds owned values,
after v0.3.0.

## 1. What the research says, and what we take

| Source | Take | Leave |
|---|---|---|
| **serde_json** | `Result` with line/column and an error category; `RawValue` (keep text unparsed); JSON Pointer lookup | Missing key indexes to `Null` (hides mistakes); `null` and missing are the same `None`; `BTreeMap` reordering keys |
| **Go v2** | **Strict defaults**: duplicate names rejected, invalid UTF-8 rejected, case-sensitive names, unknown members ignored unless asked. Syntax (`jsontext`) split from semantics (`json`). Errors carry a **JSON Pointer path** and byte offset | v1's defaults (each one is listed in the v2 proposal as a mistake); a reflection-based `any` API |
| **Swift Codable** | Error cases by kind with a coding path (`keyNotFound`, `typeMismatch`, `valueNotFound`); missing optional = `none` | Runtime protocol casting (84% of decode time in one app's profile); container boilerplate |
| **C#** | Three layers: forward-only writer, read-only DOM, typed serializer. `Strict` preset. `MaxDepth` 64. `ValueTextEquals` (compare a string without decoding it). Source generation exists to avoid reflection, which Prismio never had | Default escaping of non-ASCII and HTML characters |
| **Zig** | One free for a whole parse (`Parsed(T).deinit`); strings may point into the input; `duplicate_field_behavior` default **error**; unknown fields an error by default | Arena lifetime confusion: our document owns its source, so handles cannot outlive it by accident |
| **simdjson / yyjson** | **Ported (§7):** simdjson's SIMD structural index, UTF-8 validation and number parsing. The tape: index once, read lazily. Immutable parsed document, separate builder. yyjson stores values contiguously | simdjson's padding requirement and in-order-only access: we keep random access |

Headline speeds (vendor figures, twitter.json): simdjson On-Demand 3.3–3.6 GiB/s and DOM 1.9–2.1 GiB/s
(paper); yyjson about 1.7–2.4 GB/s; serde_json about 0.5–1 GB/s. These are the bars for §7.

## 2. Surface, in one screen

```prismio
import std.json

// Parse once, read many times.
let doc = parseJson(text)?                          // Result<JsonDocument, JsonError>
let method = doc.string(doc.get(doc.root, "method")?)?
let pid = doc.i64(doc.pointer("/params/processId")?)?

for (name, node) in doc.members(doc.root) { ... }
for node in doc.elements(list) { ... }

// Typed: implement JsonDecode / JsonEncode once per type.
let config = decodeJson<Config>(text)?              // Result<Config, JsonError>
let out = encodeJson(config)                        // String
let pretty = encodeJson(config, JsonFormat.pretty(2))

// Stream output by hand.
let w = JsonWriter()
w.beginObject()
w.field("jsonrpc", "2.0")
w.field("id", 7)
w.endObject()
println(w.finish())                                 // {"jsonrpc":"2.0","id":7}
```

Three layers, like C#: **`JsonWriter`** (syntax out), **`JsonDocument`** (syntax in, read-only),
**`JsonDecode`/`JsonEncode`** (typed mapping on top of both).

## 3. Reading: `JsonDocument`

### 3.1 Parsing

```prismio
public fn parseJson(text: String) -> Result<JsonDocument, JsonError>
public fn parseJson(text: String, options: JsonOptions) -> Result<JsonDocument, JsonError>
public fn isValidJson(text: String) -> Bool
```

- Returns `Result`, not a document with an `ok` flag: today a caller can forget `doc.ok` and
  read `root == -1`. Breaking change, migrated in one commit (§8).
- The document **owns its text** (it is moved in, `sink`). Handles are meaningless without the
  document, and the document cannot be freed while it is borrowed, so there is no dangling case.

### 3.2 `JsonNode`: a typed handle

```prismio
public struct JsonNode { index: Int }   // opaque: no public field
```

Today a node is a bare `Int`, so `doc.text(42)` or a node from another document type-checks. A
newtype costs nothing at run time and stops both. `doc.root` is a property.

### 3.3 Navigation

| Method | Returns | Notes |
|---|---|---|
| `doc.root` (prop) | `JsonNode` | |
| `kind(node)` | `JsonKind` | `Null`, `Bool`, `Number`, `String`, `Array`, `Object` |
| `get(node, key)` | `Result<JsonNode, JsonError>` | `MissingKey` error with the path, or `NotAnObject` |
| `find(node, key)` | `JsonNode?` | When absence is normal |
| `at(node, index)` | `Result<JsonNode, JsonError>` | `IndexOutOfRange` / `NotAnArray` |
| `pointer(path)` / `pointer(node, path)` | `Result<JsonNode, JsonError>` | RFC 6901 (`/a/0/b`, `~0` `~1` escapes); replaces today's dotted `path`, which cannot name a key containing a dot |
| `count(node)` | `Int` | Elements or members; `0` for a scalar |
| `elements(node)` | iterator of `JsonNode` | No `Vec` allocated (today's `children` allocates one) |
| `members(node)` | iterator of `(String, JsonNode)` | Key decoded lazily; see `keyEquals` |
| `keyEquals(node, i, text)` / `stringEquals(node, text)` | `Bool` | Compares without decoding or allocating (C#'s `ValueTextEquals`); `get` uses it |

`get` is the default and `find` the explicit "may be missing", because the serde complaint is that
silent absence hides typos. `null` and missing stay different: a `null` member is found and has
kind `Null`.

### 3.4 Scalars

| Method | Returns | `none`/error when |
|---|---|---|
| `string(node)` | `Result<String, JsonError>` | not a string |
| `bool(node)` | `Result<Bool, JsonError>` | not a boolean |
| `int(node)` | `Result<Int, JsonError>` | not an integer, or outside 32 bits (`OutOfRange`, never truncated) |
| `i64(node)` | `Result<I64, JsonError>` | not an integer, or outside 64 bits |
| `float(node)` | `Result<Float, JsonError>` | not a number |
| `isNull(node)` | `Bool` | |
| `raw(node)` | `String` | the value's text exactly as written: big numbers, or a JSON-RPC `id` echoed back unchanged |
| `offset(node)`, `line(node)`, `column(node)` | `Int` | where it is, for diagnostics |

Today `int`/`text`/`bool` return `0`/`""`/`false` on the wrong kind: a missing number and a real `0`
look the same. They become `Result`.

### 3.5 `JsonOptions`

Strict by default (Go v2, C# `Strict`, Zig): what a program gets without asking is RFC 8259 and safe
on untrusted input.

| Field | Default | Why |
|---|---|---|
| `maxDepth` | `128` | serde's default; C# uses 64. Today's 256 is generous for an iterative tape but every reader of the result recurses (`encodeJson`, user decoders) |
| `maxBytes` | `0` (no limit) | A server sets it; parsing never reads past it |
| `duplicateKeys` | `JsonDuplicates.reject` | Go v2 and Zig reject; two readers disagreeing on which value counts is a known attack. Others: `first`, `last` (today's behaviour) |
| `comments`, `trailingCommas` | `false` | Allowed for config files (`JsonOptions.relaxed()`, JSONC) |
| `invalidUtf8` | reject | Go v2 |
| `loneSurrogate` | replace with U+FFFD | Today's behaviour; `reject` for I-JSON (RFC 7493) |

Presets: `JsonOptions.strict()` (the default), `JsonOptions.relaxed()` (comments, trailing commas).

## 4. Writing: `JsonWriter`

```prismio
let w = JsonWriter()                       // compact
let w = JsonWriter(JsonFormat.pretty(2))   // indented, 2 spaces
```

| Method | |
|---|---|
| `beginObject`, `endObject`, `beginArray`, `endArray` | as today |
| `key(name)` | as today |
| `string`, `int`, `i64`, `float`, `bool`, `null` | as today, plus `i64` |
| `raw(json)` | text already JSON; checked in debug builds |
| `field(name, value)` | `key` + the value, for any `JsonEncode` value |
| `value(v)` | any `JsonEncode` value |
| `finish()` | `String` |

- **Misuse is a bug and panics:** a value inside an object with no key, `endArray` closing an
  object, `finish` with containers open. These are mistakes in the program, not in the data.
- **`float` of NaN or infinity panics.** JSON has no such value. serde writes `null` silently and
  Swift throws; a silent `null` corrupts data, and a non-finite number reaching a writer is a bug.
- Escapes only what JSON requires (`"`, `\`, control characters). No HTML or non-ASCII escaping
  (Go v2 and the C# complaint): output stays readable UTF-8.
- `JsonFormat`: `compact` (default), `pretty(indent)`.
- `jsonQuote(text)` stays.

## 5. Typed mapping: `JsonDecode` and `JsonEncode`

```prismio
public trait JsonDecode {
    fn decodeJson(doc: JsonDocument, node: JsonNode) -> Result<Self, JsonError>
}

public trait JsonEncode {
    fn encodeJson(self, inout out: JsonWriter)
}

public fn decodeJson<T: JsonDecode>(text: String) -> Result<T, JsonError>
public fn decodeJson<T: JsonDecode>(text: String, options: JsonOptions) -> Result<T, JsonError>
public fn encodeJson<T: JsonEncode>(value: T) -> String
public fn encodeJson<T: JsonEncode>(value: T, format: JsonFormat) -> String
```

Built in for `Int`, `I64`, `Float`, `Bool`, `String`, `T?` (missing or `null` → `none`), `Vec<T>`,
and `HashMap<String, V>` for the value types a map may hold today.

A user type, written once:

```prismio
struct Server {
    host: String,
    port: Int,
    tags: Vec<String>,
    timeout: Int?
}

impl JsonDecode for Server {
    fn decodeJson(doc: JsonDocument, node: JsonNode) -> Result<Server, JsonError> {
        return Result.Ok(Server {
            host: doc.field<String>(node, "host")?,
            port: doc.field<Int>(node, "port")?,
            tags: doc.field<Vec<String>>(node, "tags")?,
            timeout: doc.field<Int?>(node, "timeout")?
        })
    }
}

impl JsonEncode for Server {
    fn encodeJson(self, inout out: JsonWriter) {
        out.beginObject()
        out.field("host", self.host)
        out.field("port", self.port)
        out.field("tags", self.tags)
        out.field("timeout", self.timeout)   // `none` writes nothing (JsonFormat can say null)
        out.endObject()
    }
}
```

- `doc.field<T>(node, key)` is `T.decodeJson(doc, doc.get(node, key)?)`, with the key pushed onto
  the error's path. `T?` makes the field optional.
- Unknown members are ignored by a hand-written decoder (it reads only what it asks for). A
  `doc.expectOnly(node, ["host", "port", ...])` helper reports the first unknown one, for
  `deny_unknown_fields` behaviour.
- Enums: the user's decoder reads a discriminator (`doc.field<String>(node, "type")?`) and matches
  on it. The derive's `@json(tag:)` scheme (§5.1) does this for them.
- The `<T>` on `field` may become inferable from the struct field's type; until type inference
  reaches that far, it is written.

### 5.1 `@derive(JsonDecode, JsonEncode)` (with C4)

```prismio
@derive(JsonDecode, JsonEncode)
struct Server {
    host: String,
    @json(rename: "listen_port") port: Int,
    @json(default: 30) timeout: Int,
    @json(skip) cache: Vec<String>,
    tags: Vec<String>
}
```

The derive generates exactly the impls in §5, so a derived and a hand-written impl behave the same
and a user can replace one with the other. What it needs from C4, which today is scoped to traits
the compiler knows (`Eq`, `Display`):

- **A derive for a trait `std` declares.** The compiler generates the impl from each field's name
  and type in declaration order; the body for `JsonDecode`/`JsonEncode` is a template in the
  compiler (as Swift synthesizes `Codable`), not a general macro system.
- **Field tags it reads:** `@json(rename: "x")`, `@json(skip)` (needs `Default` or `@json(default:)`),
  `@json(default: value)`, and on the struct `@json(rejectUnknown)` and `@json(renameAll: snakeCase)`.
- **Enums:** `@json(tag: "type")` (internally tagged, serde's and C#'s `$type` scheme) for payload
  enums; a fieldless enum encodes as its variant name. An unknown tag value is a `JsonError`
  (C#'s default `FailSerialization`).
- C4's design note gets these as requirements; this plan does not build a derive itself.

## 6. Errors: `JsonError`

```prismio
public enum JsonErrorKind {
    Syntax, TooDeep, TooLarge, InvalidUtf8, DuplicateKey,
    MissingKey, UnknownKey, WrongKind, OutOfRange, IndexOutOfRange
}

public struct JsonError {
    public kind: JsonErrorKind,
    public message: String,     // "expected ',' or '}' after a member"
    public path: String,        // JSON Pointer: "/servers/2/port"
    public offset: Int,         // byte offset in the text
    public line: Int,           // 1-based
    public column: Int          // 1-based, in bytes
}
```

`Display` prints `port: expected an integer, found a string at /servers/2/port (line 14, column 12)`.
Syntax errors fill `offset`/`line`/`column`; decode errors fill `path` and the position of the node
that failed. (Go v2 has both pointer and offset, serde only line/column, Swift only the path.)

## 7. Performance: a simdjson port

Decided: the parser ports simdjson's hardware-specific parts. The API above does not change; only
what is under `parseJson` does.

### 7.1 Two stages, as in simdjson

Everything is `.psm` in `std/json.psm` (or a private `std/_json/` folder), on the SIMD type of
§0.1. No new runtime C, no `extern`, no seam contract to declare.

- **Stage 1, the structural index.** One pass over 64-byte blocks (four `Simd<U8, 16>` on NEON and
  SSE, two `Simd<U8, 32>` on AVX2) finds every structural character (`{ } [ ] : ,`) and the start of
  every scalar outside a string, and writes their offsets to an index (`Vec<U32>`). Per block:
  1. classify bytes with `swizzle` on the low and high nibble, simdjson's table method;
  2. find escaped characters with simdjson's odd-length-backslash-run trick, on `U64` bitmasks;
  3. build the in-string mask from the quote bits with a prefix XOR, `clmul(quotes, ~0)`;
  4. structural bits = operators and scalar starts, outside strings;
  5. write the set bits' offsets with a `trailingZeros` loop, unrolled.
  **UTF-8 validation runs in the same pass** (Keiser and Lemire's lookup algorithm, also
  `swizzle`-based), so `invalidUtf8 = reject` costs almost nothing.
- **Stage 2, the tape.** Walks the index instead of every byte: depth, member/element links, kinds,
  string-escape flags. Numbers use simdjson's 8-digits-at-a-time integer parse (SWAR on a `U64`);
  floats need an exact parse (Eisel-Lemire with a slow-path fallback). Check what `parseFloat`
  uses today before writing a second one.
- **String decoding:** a `Simd<U8, 16>` copy up to the next `\` or `"`, then the escape, as simdjson
  does. `string(node)` on an unescaped value stays one copy.

**Why `.psm` and not C** (the earlier draft put stage 1 in a `runtime/json_simd.c`):
one source for every target, since LLVM lowers `Simd` for each; freestanding and WebAssembly get
it with no `#ifdef`; the AIF ownership analysis sees every allocation, where a C function is a
contract it has to trust; no new runtime file, so no source-list edits and no host re-bootstrap; and
it is the proof that Prismio can write simdjson-class code, which is the point of the language.

### 7.2 Targets

| Target | `Simd` lowers to | Note |
|---|---|---|
| AArch64 | NEON; `swizzle` → `tbl`, `clmul` → `pmull` | Apple silicon, the primary benchmark machine |
| x86-64 built for AVX2 (a target with `features = "+avx2,+pclmul"` in `build.ums`; there is no CPU flag on the command line) | AVX2; `swizzle` → `vpshufb`, `clmul` → `pclmulqdq` | |
| x86-64 baseline (`x86-64`, SSE2 only: `default_target_cpu`) | SSE2; `swizzle` → scalar loop, `clmul` → shift-xor | Correct but slower; classification can switch to compare chains (eight `==` per byte class), which SSE2 does well. Run-time dispatch to AVX2 needs `@target` (after v0.3.0). Apple x86 builds use `penryn`, which has SSSE3 |
| WebAssembly | `simd128`; `swizzle` → `i8x16.swizzle` | |
| Freestanding | whatever the target has, or scalar | |

Every target produces **the same index, byte for byte**: a scalar reference kernel, written
plainly, is kept for the differential test (§7.5).

### 7.3 Rules the port follows

- **No padding requirement.** simdjson needs 64 bytes of readable padding after the input; a
  `String` has none. The last partial block is copied into a zeroed 64-byte stack array.
- **Licence.** simdjson is Apache-2.0 or MIT, compatible with Prismio's Apache-2.0. The port keeps
  simdjson's copyright line in each file that carries its algorithms, and is listed with
  third-party notices. Algorithms are ported, not its C++ templates translated line by line.
- **Random access stays.** The tape is simdjson's DOM mode, not On-Demand: the API in §3 reads in
  any order. On-Demand's in-order speed is for the later streaming reader (§8).

### 7.4 The rest of the speed

1. **Pack the tape.** Today seven `Vec<Int>` columns, 28 bytes per value, seven allocations. A
   value's first child is the next slot on the tape, so `firsts` is redundant; `kinds` and
   `escaped` fit in the top bits of `starts`. Target: one allocation, 12–16 bytes per value
   (yyjson uses 16).
2. **No allocation on the read path** except `string` on an escaped value and `members` keys asked
   for by `String`. `keyEquals`/`get` compare raw bytes.

### 7.5 Proof

- **Differential:** every target's index against the scalar reference on the benchmark files, on JSONTestSuite
  (`nst/JSONTestSuite`: its `y_`, `n_` and `i_` files, with the expected accept/reject), and on
  random and mutated inputs (fuzzing). Same index, same accept/reject, same error offset.
- **UTF-8:** the validator against a scalar reference on every byte sequence up to 4 bytes.
- **`--verify`** on the parse benchmarks: no leak, no seam violation.
- **Benchmarks:** `json_parse` and `json_encode` arms in `benchmarks/hosted/`, against C++ (simdjson
  DOM, yyjson) and Rust (serde_json to `Value` and to a struct), on twitter.json,
  citm_catalog.json and canada.json. Targets: stage 1 at 5 GB/s or more on Apple silicon; full parse
  at or above yyjson (about 1.7–2.4 GB/s on twitter.json) and at simdjson DOM's speed (1.9–2.1
  GiB/s); well ahead of serde_json (0.5–1 GB/s).

## 8. Migration and later work

**In the same commit as the API change:** every `lsp/*.psm` call site moves to the new names
(`parseJson(...)?`, `get`/`find`, `string`/`int` results), the docs page `stdlib/json.md` is
rewritten, and `prismio suite full` passes. The old `ok`/`error`/`errorAt`, `path(dotted)`,
`children`, `keys` and `text` are removed, not deprecated: the only in-tree user moves with them,
and this is pre-1.0.

**Later, not in this plan's first release:**

- **`JsonValue`, an owned mutable tree** (C#'s `JsonNode`, serde's `Value`), once a `HashMap` can
  hold owned values. Until then, build output with `JsonWriter` and edit by rewriting.
- **Streaming reader** (`JsonReader`, pull tokens like Go's `jsontext.Decoder`) for input larger
  than memory, and **JSON Lines** (`for doc in jsonLines(text)`).
- **The On-Demand reader**, simdjson's in-order mode, as the streaming reader's fast path.
- **Run-time AVX2 dispatch** on baseline x86-64 builds, once `@target` exists.

## 9. Order (v0.4.0)

1. The three prerequisites (§0.1), each with its own plan, tests and docs.
2. The API (§2–§6) on the current scalar parser, with the LSP migrated; `prismio suite full`.
3. The simdjson port (§7) under the same API, proven by §7.5.
4. `@derive` impls for JSON (§5.1); docs page rewritten; 0.4.0 release notes.

If a prerequisite slips past v0.4.0, `std.json` moves with it; the current `std/json.psm` stays as
it is until then (it ships unchanged in 0.3.0).
