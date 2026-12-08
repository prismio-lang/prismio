#!/usr/bin/env python3
"""Every way a part of a call's result can leave its owner, one program each.

    python3 tools/escape_matrix.py <compiler> <outdir> [build flag, e.g. --pir=off]

Where the part comes from (a field, a nested field, an element, an element of a field, an
optional) x how it travels (calls, names, `if`, `match`) x where it ends up (returned,
pushed, a global, a literal, a field, an outer name) x how its owner is declared. 960
programs, each under AddressSanitizer on its own, so that one cannot keep alive what
another frees; about 3 minutes. Sema refuses 96 of them (`push` of a borrowed name), which
is reported as "did not build". A report is a use-after-free: an owner released while its
part was still held. Wrong values without a report are not detected. Not part of the suite.
"""
import itertools, os, subprocess, sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

HEAD = '''import std.string

struct N { id: Int, name: String }
struct Out { item: N, pad: String }
enum E { Some(N), No }
fn text(n: Int) -> String { return "a string past twelve bytes ".concat(n.toString()) }
fn node(n: Int) -> N { return N { id: n, name: text(n) } }
fn same(n: N) -> N { return n }
let mut kept: N
'''

# name: (declarations, type of the owner's maker, expression reading the part of `c`)
SOURCES = {
    'field': ('struct S { item: N, pad: String }\nfn src(n: Int) -> S { return S { item: node(n), pad: text(n) } }',
              'c.item'),
    'deep': ('struct M { item: N, tag: String }\nstruct S { mid: M, pad: String }\n'
             'fn src(n: Int) -> S { return S { mid: M { item: node(n), tag: text(n) }, pad: text(n) } }',
             'c.mid.item'),
    'elem': ('fn src(n: Int) -> Vec<N> { let mut v: Vec<N> = []\n    v.push(node(n))\n    return v }', 'c[0]'),
    'fieldelem': ('struct S { items: Vec<N>, pad: String }\n'
                  'fn src(n: Int) -> S { let mut v: Vec<N> = []\n    v.push(node(n))\n'
                  '    return S { items: v, pad: text(n) } }', 'c.items[0]'),
    'optional': ('struct S { item: N?, pad: String }\nfn src(n: Int) -> S { return S { item: node(n), pad: text(n) } }',
                 'expect(c.item)'),
}

# name: (statements before the use, the expression that carries the part)
ROUTES = {
    'direct': ('', '{p}'),
    'call': ('', 'same({p})'),
    'twocalls': ('', 'same(same({p}))'),
    'name': ('let n = {p}', 'n'),
    'namecall': ('let n = same({p})', 'n'),
    'twonames': ('let n = {p}\n    let m = n', 'm'),
    'ifvalue': ('', 'if k > 0 {{ {p} }} else {{ node(0) }}'),
    'matchvalue': ('', 'match k {{ 7 => {p}, _ => node(0) }}'),
}

# name: body that leaves `x` alive and returns an N
SINKS = {
    'return': 'return {x}',
    'push': 'out.push({x})\n    return node(0)',
    'global': 'kept = {x}\n    return node(0)',
    'literal': 'let o = Out {{ item: {x}, pad: text(1) }}\n    return same(o.item)',
    'retliteral': 'let o = Out {{ item: {x}, pad: text(1) }}\n    out.push(o.item)\n    return node(0)',
    'assignfield': 'let mut o = Out {{ item: node(1), pad: text(1) }}\n    o.item = {x}\n    out.push(o.item)\n    return node(0)',
    'outer': 'return node(0)',
    'vecliteral': 'let mut w: Vec<N> = []\n    w.push({x})\n    out.push(w[0])\n    return node(0)',
}

OWNERS = {
    'let': 'let c = src(k)',
    'reassigned': 'let mut c = src(k)\n    if f {{ c = src(2) }}',
    'otherpath': 'let c = src(k)\n    if f {{ return node(1) }}',
}


def program(source, route, sink, owner):
    decls, part = SOURCES[source]
    before, carried = ROUTES[route]
    before = before.format(p=part)
    x = carried.format(p=part)
    body = [OWNERS[owner].format()]
    if sink == 'outer':
        inner = [OWNERS[owner].format()]
        if before:
            inner.append(before)
        inner.append('best = ' + x)
        body = 'let mut best = node(0)\n    if k > 0 {\n    ' + '\n    '.join(inner) + '\n    }\n    return best'
    else:
        if before:
            body.append(before)
        body.append(SINKS[sink].format(x=x))
        body = '\n    '.join(body)
    where = {'return': 'r', 'literal': 'r', 'outer': 'r', 'global': 'kept'}.get(sink, 'out[0]')
    return f'''{HEAD}
{decls}
fn take(k: Int, f: Bool, inout out: Vec<N>) -> N {{
    {body}
}}
fn main() -> Int {{
    for i in 0..<8 {{
        let mut out: Vec<N> = []
        let r = take(7, i < 0, out)
        let filler = src(500 + i)
        let more = node(900 + i)
        if {where}.name.equals(text(7)) == false {{ return 1 }}
        if more.id < 0 {{ return 2 }}
    }}
    return 0
}}
'''


def main():
    compiler, outdir = sys.argv[1], Path(sys.argv[2])
    flags = sys.argv[3:]
    outdir.mkdir(parents=True, exist_ok=True)
    for old in outdir.glob('*.psm'):
        old.unlink()
    for source, route, sink, owner in itertools.product(SOURCES, ROUTES, SINKS, OWNERS):
        (outdir / f'{source}-{route}-{sink}-{owner}.psm').write_text(program(source, route, sink, owner))
    command = [sys.executable, str(REPO / 'tools/sanitizer_smoke.py'), '--compiler', compiler,
               '--paths-only', str(outdir)]
    command += [f'--build-flag={f}' for f in flags]
    env = dict(os.environ, PRISMIO_INTERNAL_HOSTED='1')
    done = subprocess.run(command, capture_output=True, text=True, env=env)
    (outdir / 'log.txt').write_text(done.stdout + done.stderr)
    lines = done.stdout.splitlines()
    failed = [l.split()[0] for l in lines if l.rstrip().endswith('FAILED')]
    # Sort the failures into "did not build" and the rest.
    reports = done.stderr.split('\n--- ')
    unbuilt = {r.split('\n')[0].strip().split('/')[-1] for r in reports if 'did not build' in r}
    bad = [f for f in failed if f not in unbuilt]
    print(f'{lines[-1] if lines else done.stderr[-500:]}  did not build: {len(unbuilt)}  sanitizer: {len(bad)}')
    for name in bad:
        print('  ' + name[:-4])
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
