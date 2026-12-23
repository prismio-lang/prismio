// What a WebAssembly program needs that a bare-metal one does not: a default
// allocator, and the 128-bit helpers no library provides here.
//
// `--freestanding --target wasm32-unknown-unknown` adds this file beside panic.c
// and libc.c. A kernel decides where its heap is; a wasm module has exactly one
// answer (linear memory past `__heap_base`, grown by `memory.grow`), so it ships.
//
// The allocator functions are weak, so a program's own `export fn prismio_alloc`
// wins. It includes nothing, so it needs no sysroot.

#if defined(__wasm__)

typedef __SIZE_TYPE__ size_type;
typedef __UINT64_TYPE__ u64;
typedef __UINT32_TYPE__ u32;

__attribute__((noreturn)) void prismio_panic_hook(const char* kind, const char* detail,
                                                   const char* file, int line, int col);

// The allocator: one free list per power of two, from 32 bytes to 2 GiB. A block
// is `HEADER` bytes holding its class, then the payload, 16-byte aligned. Constant
// time, no coalescing: a freed block is only ever reused at its own size.

#define HEADER 16u
#define SMALLEST_CLASS 5 // 32 bytes: the header and 16 of payload
#define CLASSES 32

extern unsigned char __heap_base;

static unsigned char* heap_top;
static void* free_blocks[CLASSES];

static int class_of(size_type size) {
    if (size > 0x7fffffffu - HEADER) {
        prismio_panic_hook("out of memory", "allocation too large", "", 0, 0);
    }
    size_type whole = size + HEADER;
    int c = SMALLEST_CLASS;
    while (((size_type)1 << c) < whole) c++;
    return c;
}

static unsigned char* take_fresh(size_type bytes) {
    if (!heap_top) {
        heap_top = (unsigned char*)(((size_type)&__heap_base + 15u) & ~(size_type)15u);
    }
    u64 end = (u64)(size_type)heap_top + bytes;
    u64 have = (u64)__builtin_wasm_memory_size(0) * 65536u;
    if (end > have) {
        size_type pages = (size_type)((end - have + 65535u) / 65536u);
        if (end > 0xffffffffu || __builtin_wasm_memory_grow(0, pages) == (size_type)-1) {
            prismio_panic_hook("out of memory", "memory.grow refused", "", 0, 0);
        }
    }
    unsigned char* block = heap_top;
    heap_top += bytes;
    return block;
}

__attribute__((weak)) void* prismio_alloc(unsigned long size) {
    int c = class_of(size);
    unsigned char* payload = (unsigned char*)free_blocks[c];
    if (payload) {
        free_blocks[c] = *(void**)payload;
        return payload;
    }
    unsigned char* block = take_fresh((size_type)1 << c);
    *(int*)block = c;
    return block + HEADER;
}

__attribute__((weak)) void prismio_free(void* p) {
    if (!p) return;
    int c = *(int*)((unsigned char*)p - HEADER);
    *(void**)p = free_blocks[c];
    free_blocks[c] = p;
}

__attribute__((weak)) void* prismio_realloc(void* p, unsigned long size) {
    if (!p) return prismio_alloc(size);
    size_type room = ((size_type)1 << *(int*)((unsigned char*)p - HEADER)) - HEADER;
    if (size <= room) return p;
    void* fresh = prismio_alloc(size);
    __builtin_memcpy(fresh, p, room);
    prismio_free(p);
    return fresh;
}

// 128-bit arithmetic. wasm has no 128-bit multiply, divide or shift, so clang
// lowers `I128` and `U128` -- and a checked 64-bit `*`, and the multiply in the
// String hash, which codegen also emits inline -- to these compiler-rt names, and
// there is no builtins library for wasm32 to take them from. Written on 64-bit
// halves: a 128-bit operator in here would be a call to the function being defined.

typedef unsigned __int128 u128;
typedef __int128 i128;
typedef union {
    u128 whole;
    struct { u64 lo, hi; } half; // wasm is little-endian
} split128;

static split128 split(u128 v) {
    split128 s;
    s.whole = v;
    return s;
}

static u128 join(u64 lo, u64 hi) {
    split128 s;
    s.half.lo = lo;
    s.half.hi = hi;
    return s.whole;
}

u128 __multi3(u128 a, u128 b) {
    split128 x = split(a), y = split(b);
    u64 a0 = (u32)x.half.lo, a1 = x.half.lo >> 32;
    u64 b0 = (u32)y.half.lo, b1 = y.half.lo >> 32;
    u64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    u64 mid = (p00 >> 32) + (u32)p01 + (u32)p10;
    u64 lo = (mid << 32) | (u32)p00;
    u64 hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32)
             + x.half.lo * y.half.hi + x.half.hi * y.half.lo;
    return join(lo, hi);
}

// Shifts take an amount from 0 to 127.
u128 __ashlti3(u128 a, int by) {
    split128 x = split(a);
    if (by == 0) return a;
    if (by >= 64) return join(0, x.half.lo << (by - 64));
    return join(x.half.lo << by, (x.half.hi << by) | (x.half.lo >> (64 - by)));
}

u128 __lshrti3(u128 a, int by) {
    split128 x = split(a);
    if (by == 0) return a;
    if (by >= 64) return join(x.half.hi >> (by - 64), 0);
    return join((x.half.lo >> by) | (x.half.hi << (64 - by)), x.half.hi >> by);
}

i128 __ashrti3(i128 a, int by) {
    split128 x = split((u128)a);
    long long hi = (long long)x.half.hi;
    if (by == 0) return a;
    if (by >= 64) return (i128)join((u64)(hi >> (by - 64)), (u64)(hi >> 63));
    return (i128)join((x.half.lo >> by) | (x.half.hi << (64 - by)), (u64)(hi >> by));
}

// Shift and subtract, a bit at a time.
static u128 divide(u128 n, u128 d, u128* rest) {
    split128 num = split(n), den = split(d);
    u64 q_lo = 0, q_hi = 0, r_lo = 0, r_hi = 0;
    for (int i = 127; i >= 0; i--) {
        u64 carry = r_hi >> 63;
        r_hi = (r_hi << 1) | (r_lo >> 63);
        r_lo = (r_lo << 1) | ((i >= 64 ? num.half.hi >> (i - 64) : num.half.lo >> i) & 1);
        if (carry || r_hi > den.half.hi || (r_hi == den.half.hi && r_lo >= den.half.lo)) {
            u64 borrow = r_lo < den.half.lo;
            r_lo -= den.half.lo;
            r_hi -= den.half.hi + borrow;
            if (i >= 64) q_hi |= (u64)1 << (i - 64);
            else q_lo |= (u64)1 << i;
        }
    }
    *rest = join(r_lo, r_hi);
    return join(q_lo, q_hi);
}

static u128 negate(u128 v) {
    split128 x = split(v);
    return join(~x.half.lo + 1, ~x.half.hi + (x.half.lo == 0));
}

static int is_negative(u128 v) { return (int)(split(v).half.hi >> 63); }

static u128 magnitude(i128 v) { return is_negative((u128)v) ? negate((u128)v) : (u128)v; }

u128 __udivti3(u128 a, u128 b) { u128 r; return divide(a, b, &r); }
u128 __umodti3(u128 a, u128 b) { u128 r; divide(a, b, &r); return r; }

i128 __divti3(i128 a, i128 b) {
    u128 r;
    u128 q = divide(magnitude(a), magnitude(b), &r);
    return (i128)(is_negative((u128)a) != is_negative((u128)b) ? negate(q) : q);
}

i128 __modti3(i128 a, i128 b) {
    u128 r;
    divide(magnitude(a), magnitude(b), &r);
    return (i128)(is_negative((u128)a) ? negate(r) : r);
}

// To a float, rounding to nearest: the top 64 bits, with any bit dropped below them
// kept as the lowest one so the conversion's own rounding sees it.
static u64 top_bits(u128 v, int* scale) {
    split128 x = split(v);
    if (x.half.hi == 0) {
        *scale = 0;
        return x.half.lo;
    }
    int n = 64 - __builtin_clzll(x.half.hi); // 1 to 64
    u64 top = n == 64 ? x.half.hi : (x.half.hi << (64 - n)) | (x.half.lo >> n);
    u64 dropped = n == 64 ? x.half.lo : x.half.lo << (64 - n);
    *scale = n;
    return top | (dropped != 0);
}

static double two_to(int n) { // 0 to 64
    union { u64 bits; double value; } p;
    p.bits = (u64)(1023 + n) << 52;
    return p.value;
}

double __floatuntidf(u128 a) {
    int n;
    u64 top = top_bits(a, &n);
    return (double)top * two_to(n);
}

float __floatuntisf(u128 a) {
    int n;
    u64 top = top_bits(a, &n);
    return (float)top * (float)two_to(n);
}

double __floattidf(i128 a) {
    double d = __floatuntidf(magnitude(a));
    return is_negative((u128)a) ? -d : d;
}

float __floattisf(i128 a) {
    float f = __floatuntisf(magnitude(a));
    return is_negative((u128)a) ? -f : f;
}

// From a float, toward zero, saturating; NaN is zero.
u128 __fixunsdfti(double d) {
    if (!(d >= 1.0)) return 0;
    if (d >= two_to(64) * two_to(64)) return join(~(u64)0, ~(u64)0);
    union { double value; u64 bits; } in;
    in.value = d;
    int exponent = (int)((in.bits >> 52) & 0x7ff) - 1023; // 0 to 127
    u64 mantissa = (in.bits & 0xfffffffffffffull) | ((u64)1 << 52);
    if (exponent <= 52) return join(mantissa >> (52 - exponent), 0);
    return __ashlti3(join(mantissa, 0), exponent - 52);
}

i128 __fixdfti(double d) {
    double limit = two_to(64) * two_to(63);
    if (d >= limit) return (i128)join(~(u64)0, ~(u64)0 >> 1);
    if (d <= -limit) return (i128)join(0, (u64)1 << 63);
    if (d < 0) return (i128)negate(__fixunsdfti(-d));
    return (i128)__fixunsdfti(d);
}

u128 __fixunssfti(float f) { return __fixunsdfti(f); }
i128 __fixsfti(float f) { return __fixdfti(f); }

#endif
