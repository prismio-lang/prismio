# Library-defined function guards and scoped DSLs

Status: implemented in the 0.4.0 compiler and standard library. The two library packages under
`tests/dsl` exercise the external interface.

## Calls and receivers

Calls name arguments with `=`. Parameter types and struct fields still use `:`.
A trailing block supplies the last parameter, after positional or named arguments. If the preceding
parameters have defaults, the call can omit its parentheses. A named argument can supply a block
directly, as in `Button(onClick = { count.value += 1 }) { Text("Save") }`.

A normal `fn()` block takes no parameters. A receiver function type declares its implicit receiver
first, as in `fn(using RowScope)` or `fn(using RowScope, Int) -> Int`. A closure written against it
gets a typed binding named `this`. Its written parameter list, if any, starts after the receiver.
The library invokes the callback with the receiver as the first argument. Nested receiver closures
introduce a new `this` for their own body. Methods on `RowScope` are available through that receiver.

```prismio
struct RowScope { spacing: Int }
impl RowScope {
    fn weight(self, n: Int) -> Int { return n * self.spacing }
}

fn Row(spacing: Int = 3, content: fn(using RowScope)) {
    content(RowScope { spacing: spacing })
}

fn main() {
    Row { assert(this.weight(2) == 6) }
}
```

An omitted expression default on a concrete function is evaluated once for that call. A generated
function type-checks the expression in the declaration's module and calls private factories there.
An explicit argument bypasses the default. Generic functions continue to accept constant defaults.

## Declaring a tag

A library marks an ordinary function with `@tag("Name")`. That function defines the guard
for the `@Name` tag. An imported module's public guard is available to a consumer. A private
guard can still govern the library's exported functions when the annotation is applied inside
the library.

```prismio
@tag("Composable")
public fn enter(scope: RowScope, site: String) -> Bool {
    return scope.spacing > 0
}

@Composable
public fn Text(label: String) {
    // Emit a label in the library's current frame.
}
```

A tagged function is a synchronous top-level function returning no value. The compiler adds two
arguments before its written parameters. The first is a context of the guard's declared receiver
type, obtained from the caller's `this`. The second is a String identifying the static call site.
The body can read these values as `this` and `callSite`. The compiler wraps the body in an ordinary
`if` that calls the guard. Returning false skips the body. A guard may accept just the context and
key or also accept every written argument, in declaration order. This gives the library the
values it needs for comparison and memoization.

A block callback can apply a context-and-site guard explicitly, as in
`Row(content = @Composable { Text("hi") })`. Its expected type must declare a receiver and return
no value. Its source key identifies the block. A function called from that block gets the key of
its own call expression. Both forms lower to ordinary checked calls and control flow.

Keys combine the logical source module, or the source path for a loose file, with the line and
column. Branches get separate static sites, even when they invoke the same function with identical
inputs. Loop iterations at the same location share a static site. A library can combine the static
key with a logical item key for repeated or reordered children. Keys can change when source moves.

## Shared state and escaping callbacks

`std.cell.Ref<T>` is a shared reference with independently owned handles. `share()` makes another
handle explicitly. Capturing a `Ref` makes another handle automatically, including when the caller
lent the original as a parameter. The last handle releases the cell. Reads, writes and
`exchange` are atomic individually. The compiler lowers `value += x` through the getter and setter,
so a compound update performs a separate read and write.

The current representation uses one 64-bit payload encoded through `RefValue`. The standard
implementations cover `Int`, `Bool` and `U64`. The accessor methods are `get`, `set` and `exchange`.
A scalar `value` property is also available. An ordinary closure still follows its capture types'
ownership rules. Erased callbacks and boxes cannot be implicitly copied from a view that requires
a snapshot. Keep the owner stable for the call or move the value out before invoking it.

## Owned trait objects

`Box<dyn Trait>(value)` erases an owned implementation. The box can be returned, stored in a field
or pushed into a `Vec<Box<dyn Trait>>`. Dispatch for this first version supports object-safe
methods with borrowed receivers on non-generic traits. An implementation can live in the
application or a dependency.

The compiler generates a tagged payload layout from the concrete types used to construct boxes.
It uses the ordinary enum ownership routines to release the active payload and the memory placement
analysis to choose storage. The layout belongs to the compilation. A package that uses it carries
its interface source in the `.plib`, as packages with function values do, so the consumer and
library use the same layout and dispatch code. The library author exposes a trait and implementations.
No source-level enum or registry lists every possible implementation.

The receiver and guard provide scoped state through ordinary arguments. General thread-local
variable declarations, arbitrary-heap-payload shared references, and a binary-stable trait-box
ABI are outside this implementation.
