# Controlling regions

Status: 2027-01-01. Stage 4, the `@noregion` tag, is built, and stage 5 in part. The other stages are not.

## 1. What there is today

| Control | What it does |
|---|---|
| automatic placement (`src/aifcore/arenas.psm`) | a scope gets an arena when the cost model says so; innermost first |
| `region name { }` | forces an arena; inside it the cost model places nothing |
| `let pin(name) x` | the build fails if `x` is not served by that region |
| `prismio aif` | shows `arena:auto` per site; `AIF_STMT_TRACE=1` shows the ranges |

`@noregion` turns it off for one function; there is no switch for a whole program.

The rule is `served * (90 - 3) - 40 - 0.02 * abandoned_bytes > 0`. Consequences:

- **One allocation is enough** (87 > 40). Printing one non-literal string placed an arena inside
  `std.io` (until printing stopped allocating), and a COBS program carried 612 bytes of arena code for it.
- **Code size is not in the rule.**
- **A site of unknown size counts 0 bytes held**, so the memory term does not see strings built in
  a loop.
- **`await`:** placement has no rule about it. The backend refuses a program that would hold an
  arena across one (`coro_arena_open_at_suspend`). That is right for a written `region`; for an
  automatic one it would be a compile error in code with no region in it. Three probe programs did
  not trigger it.

## 2. Rules to hold

1. **Automatic placement changes speed and memory, never behaviour.** Anything that differs with it
   off is a compiler bug. Early-release bugs in this area have been found and fixed;
   `--verify` now stops on released region memory (macOS and Linux; run on macOS only).
2. **Automatic placement never makes a program fail to build.** It skips a scope that suspends.
3. **Every automatic region can be explained**: where, which sites, and the score.
4. **`region` and `pin` outrank the cost model and any switch below.** A written region inside a
   function that opted out is still a region.

## 3. Turning it off

**Decided: `@noregion` on a function** (the other options were `@region(off)` and a build flag only).
No scope of that function gets an automatic arena. A `region` written inside it is still one.

Two limits, both seen in probes:

- **A caller may still serve the function's allocations** from its own automatic arena. Tagging only
  the callee can leave region code in the program; `aif` then says `caller region selected`.
- **Code in a library keeps its regions.** No tag on a program's own functions removes one placed
  inside a library function.

A generic function and a method can be tagged. A closure inside a tagged function is its own function
and is not covered. Tags cannot go on a module. A build flag is still wanted for stage 1.

## 4. Stages

1. **Build flag, and a differential.** Every test program runs with automatic placement on and off
   and must behave the same. This is the check on rule 1, and it needs no syntax decision.
2. **Explain.** `prismio aif` lists each automatic region: scope, sites served, score.
3. **Suspension.** Placement skips a scope that contains a suspension, including through a call
   that suspends. Test: a program that would place one there builds and runs.
4. **The tag** (built): `tests/test_882_noregion.psm`, `neg_883_noregion_on_a_struct.psm`, and
   `noregion` in the aif suite.
5. **Cost rule**, last, each change measured on the hosted benchmarks:
   - **built:** a size build (`-Os`, `-Oz`, `size`, `minSize`) places no automatic arena when no
     `region` is written and none would serve more than one allocation. The question is about the
     whole program: declining one scope at a time would hand its sites to an enclosing one;
   - a speed build keeps today's threshold unless measurement says otherwise, since one allocation
     in a hot function can still repay an arena;
   - sites of unknown size get an assumed size for placement only (not for the `pin(N)` budget,
     which must stay a computed number).

**The size rule does not reach the standard library.** A `.plib` is compiled once, at the default
level, so a library function that places a region keeps it in a size build. Printing was the case
found; `std.io` now writes strings and integers without allocating, so it places none there. The
general question (a size section per `.plib`, or applying the rule to every library compile) is
open. `prismio aif` takes no `-O` level, so it reports the default placement.

## 5. Risks

- Moving an automatic region changes performance without any source change. `pin(name)` is the
  defence for a hot path, and the docs should say so.
- Stage 5 changes compiler output for most programs: gen2/gen3 identity and `suite full` apply.
- `--verify` does not see a freed heap `String` or `Vec` (KNOWN_ISSUES), so the differential in
  stage 1 is evidence about behaviour, not proof of memory safety.
