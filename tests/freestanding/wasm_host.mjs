// Loads the module tests/freestanding/wasm_api.psm builds and prints what it
// answers, one fact per line, for tests/harness/targets.py to compare.
import fs from 'node:fs'

const module = new WebAssembly.Module(fs.readFileSync(process.argv[2]))

// `wasm_vec.psm`: no import line, no `main`.
if (process.argv[3] === 'vec') {
    const instance = await WebAssembly.instantiate(module, { env: { log: value => console.log('log', value) } })
    console.log('sum', instance.exports.sum(100), Object.keys(instance.exports).sort().join(' '))
    process.exit(0)
}
console.log('imports', WebAssembly.Module.imports(module).map(i => `${i.module}.${i.name}`).sort().join(' '))
console.log('exports', WebAssembly.Module.exports(module).map(e => e.name).sort().join(' '))

let memory
const text = at => {
    const bytes = new Uint8Array(memory.buffer)
    let end = at
    while (bytes[end] !== 0) end++
    return new TextDecoder().decode(bytes.subarray(at, end))
}
const fresh = () => {
    const env = {
        hostLog: value => console.log('log', value),
        hostText: at => console.log('text', text(at)),
        hostScale: (value, flag, small) => value * BigInt(small) + BigInt(flag),
    }
    const wasm = new WebAssembly.Instance(module, { env }).exports
    memory = wasm.memory
    return wasm
}
const trap = (name, call) => {
    try {
        call(fresh())
        console.log(name, 'returned')
    } catch (error) {
        console.log(name, error instanceof WebAssembly.RuntimeError ? 'trapped' : error.message)
    }
}

const wasm = fresh()
wasm.greet()
wasm.shortStrings(1234567)
console.log('scale', String(wasm.scale(5n)))
console.log('half', wasm.half(3.0))
console.log('native', wasm.native(21))
console.log('web', wasm.web())
console.log('product', String(wasm.product(3000000019n, -2000000011n)))
console.log('collections', wasm.collections(100))
wasm.int128(-9000000000000000001n, 1234567890123456789n, 67)
const first = wasm.churn(10)
const small = wasm.memory.buffer.byteLength
console.log('churn', first, wasm.churn(5000), wasm.memory.buffer.byteLength === small)
console.log('at', wasm.at(1))
const settled = () => { wasm.shortStrings(1); return wasm.memory.buffer.byteLength }
const log = console.log
console.log = () => {}
const before = settled()
for (let i = 0; i < 3000; i++) wasm.shortStrings(i)
const released = settled() === before
console.log = log
console.log('strings released', released)
trap('index', w => w.at(9))
trap('overflow', w => w.product(1n << 62n, 4n))
