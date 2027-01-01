// AIF Level 4. Strings and lists are affine now, so codegen emits a release for
// them -- and the allocation at the other end of that pairing is in *this* file,
// not behind ir_alloc_object. Both ends have to swap together or a verify build
// reports every string release as a pointer that was never live.
//
// The build driver compiles this file with -DPRISMIO_AIF_VERIFY for `--verify`,
// which is why verify mode still changes no codegen: the swap happens when the
// runtime is compiled, not when the program is generated.
// The seam itself is in prismio_runtime.h, included below. This file used to
// define its own copy of the two macros ahead of that include, which the
// header's `#ifndef` guard tolerated -- two definitions that happened to agree.
// One definition cannot disagree.
// A `--freestanding` build has no C library: runtime/freestanding/runtime.c
// compiles this file with PRISMIO_FREESTANDING, and prismio_freestanding.h stands
// in for every header below.
#ifdef PRISMIO_FREESTANDING
#include "prismio_freestanding.h"
#else
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
// DBL_MAX, for the two infinities the round-trip search cannot reach.
#include <float.h>
#include <errno.h>
#endif

// `__ARM_NEON` rather than the architecture alone: a kernel builds AArch64 with
// NEON off (`-neon,-fp-armv8`), and the vector path must then compile out.
#if (defined(__aarch64__) && defined(__ARM_NEON)) || defined(_M_ARM64)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN  // see prismio_platform.h
#endif
#include <windows.h>
#endif
// PRISMIO_VERIFY_TRACE's leak report: backtrace() where the C library has one
// (Apple, glibc -- not musl, not Windows), and dladdr on Apple, whose symbol
// names come from the dynamic table only. stdio.h above defines __GLIBC__.
#if defined(__APPLE__) || defined(__GLIBC__)
#define AIF_CAN_TRACE 1
#include <execinfo.h>
#endif
#if defined(__APPLE__)
#include <dlfcn.h>
#endif
// For the threading primitives the `--verify` ledger locks with, and for the
// rt_base_alloc/rt_free seam this file's allocations sit on.
#include "prismio_runtime.h"
// The allocator's headers sit up here with the rest, not beside the code that uses them,
// because the poison below has to follow every include.
#if !defined(PRISMIO_FREESTANDING) && !defined(PRISMIO_AIF_VERIFY)
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <sched.h>
#include <pthread.h>
#endif
#if defined(_WIN32)
#include <malloc.h>
#endif
#endif
// A `--verify` build on POSIX maps its arena chunks, to take them away at the pop.
#if defined(PRISMIO_AIF_VERIFY) && !defined(PRISMIO_FREESTANDING) && (defined(__unix__) || defined(__APPLE__)) \
        && !defined(__wasm__)
#define AIF_ARENA_GUARD 1
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

// Every libc `free`/`realloc` in this file is spelled `tmp_free`/`tmp_realloc` (prismio_runtime.h),
// because a block from the allocator seam must reach `rt_free` instead. See docs/ALLOCATOR_PLAN.md.
#pragma GCC poison free realloc

#if defined(_MSC_VER)
#define PRISMIO_NOINLINE __declspec(noinline)
#define PRISMIO_FAILS __declspec(noinline) __declspec(noreturn)
#else
#define PRISMIO_NOINLINE __attribute__((noinline))
#define PRISMIO_FAILS __attribute__((noinline, noreturn, cold))
#endif

// On every cold half of a split fast path, and not only the small ones. An
// executable internalises every function but `main` (internalize_executable,
// llvm-api-backend.c), and LLVM inlines an internal function's *only* call
// whatever its size. Size alone kept `list_push_grow` out of line while it was
// external; internal, a program with one push site folded the growth path back
// into the fast path, which then stopped inlining into the caller's loop.

// AIF Level 4, second half: `region` absorbs collections too.
//
// COMPILER-AUDIT scheduled Level 4 after Level 3 so that regions would already
// exist to take the string traffic -- but the arena is reached through
// ir_alloc_region, and only a struct literal goes through that. A string is
// allocated in this file, by str_concat, which has no idea where it is being
// called from.
//
// So the *call site* says. Codegen brackets a producing runtime call whose value
// aif_arena_at_node accepted with rt_arena_hint_push/pop, and the allocation
// inside bumps from the arena instead of the heap. The bracket goes around the
// call only -- arguments are already evaluated by then -- so a nested allocation
// that was not accepted does not inherit the hint.
//
// The hint is a depth, not a flag, because a producing call can be an argument
// to another one. It is never pushed outside a region: aif_arena_at_node needs an
// enclosing one before it says yes.
void* arena_alloc(size_t size);
void* arena_alloc_at(int slot, size_t size);
int arena_current_slot(void);

// Most Prismio programs are single-threaded. A direct TLS variable on Darwin is
// reached through `tlv_get_addr`; paying that call at every arena access slowed
// allocation-heavy benchmarks by up to 3x. Keep the original process-local fast
// path until `spawn` is used, then route runtime-created workers to isolated TLS
// state. The parent continues to own the process-local state, so spawning inside
// an active region does not abandon that region.
//
// Not `volatile` off Windows, and that is a size decision. A closed program that
// never spawns has no store to this flag once `prismio_memory_threads_enable` is
// dead-stripped, and LLVM then folds every read to 0: the worker thread-locals,
// the cycle collector's `pthread_once` and the slab's thread key all go, which
// leaves `__DATA` zero-fill only and saves its 16 KiB page (hello 51,160 ->
// 34,120 bytes). A volatile read is never folded. The accesses are `__atomic`
// builtins either way; `Interlocked*` wants the qualifier, so Windows keeps it.
#ifdef _WIN32
static volatile long prismio_memory_threads_enabled;
#else
static long prismio_memory_threads_enabled;
#endif
static PRISMIO_THREAD_LOCAL int prismio_memory_worker;
static int rt_arena_hint;
static PRISMIO_THREAD_LOCAL int rt_worker_arena_hint;

static int prismio_memory_threads_are_enabled(void) {
#ifdef _WIN32
    return InterlockedCompareExchange(&prismio_memory_threads_enabled, 0, 0) != 0;
#else
    return __atomic_load_n(&prismio_memory_threads_enabled, __ATOMIC_ACQUIRE) != 0;
#endif
}

void prismio_memory_threads_enable(void) {
#ifdef _WIN32
    InterlockedExchange(&prismio_memory_threads_enabled, 1);
#else
    __atomic_store_n(&prismio_memory_threads_enabled, 1, __ATOMIC_RELEASE);
#endif
}

void prismio_memory_thread_enter(void) { prismio_memory_worker = 1; }

static int* rt_arena_hint_state(void) {
    if (!prismio_memory_threads_are_enabled() || !prismio_memory_worker)
        return &rt_arena_hint;
    return &rt_worker_arena_hint;
}

void rt_arena_hint_push(void) { (*rt_arena_hint_state())++; }
void rt_arena_hint_pop(void) {
    int* hint = rt_arena_hint_state();
    if (*hint > 0) (*hint)--;
}

// The small-object allocator behind the seam (docs/ALLOCATOR_PLAN.md).
//
// Why the seam needs one at all: on `tokenization`, which cuts 54 000 one- to eight-byte
// tokens out of a buffer and frees each before cutting the next, **67% of the run was
// libmalloc's free path**, over half of it `mach_absolute_time`, which macOS's xzone
// allocator calls on every free. The small-block recycler that stood here before priced
// 54 000 pairs at 168 000 ns against malloc/free's 2 225 000 -- as cheap as not allocating
// at all. But it classified each freed block with `malloc_size` (~14 ns), held at most 512
// blocks and switched itself off once a thread existed, so it could not serve the object
// churn codegen has sent through the seam since stage 2: the `graph_churn_*` arms sat at
// 1.24x-1.48x of C++, half of `graph_churn_alloc` inside libsystem_malloc.
//
// **A 64 GiB address range carved into 64 KiB spans, each owned by one of 32 size classes
// (16 .. 512 bytes)**, reserved once with no commit step and touched only as it is carved.
// A block's class is its span's entry in a side table, so `rt_free` is a range compare, a
// load and a push -- no header, no `malloc_size`. Anything outside the range (a libc block,
// a size over 512, everything after a refused reservation) is libc's and goes to `free`,
// which is what keeps a foreign block reaching `rt_free` sound. The reverse is not: **a
// block from here must never reach libc `free` or `realloc`** -- hence the poison at the
// top of this file and `tmp_free` in prismio_runtime.h.
//
// The main thread keeps a process-local cache (a `_Thread_local` read on Darwin is a
// `tlv_get_addr` call, which cost the arena 3x), each worker (`prismio_memory_worker`) a
// thread-local one. An allocation pops and a free pushes. Once a thread exists, a cache
// holding 128 blocks of a class hands the oldest 64 to that class's shared list as one
// batch, and an empty cache takes a batch back: a single-threaded program never takes a
// lock, and a block freed on another thread migrates through the shared list. A worker's
// leftovers go back when it exits (prismio_memory_thread_cleanup, with a pthread key's
// destructor as the backstop).
//
// `PRISMIO_SLAB=0` in the environment turns it off at run time, every block then libc's:
// the escape hatch for a sanitizer or valgrind, which cannot see slab blocks. Not compiled
// into a `--verify` build (the seam is the ledger there, so the ledger never exercises
// this), an ASan or TSan one (a recycled slab block is neither a free nor an allocation to
// them; a compile-time switch, so no variable can be forgotten), a freestanding one (the program's allocator is the seam), a 32-bit target (no 64
// GiB to reserve) or Windows (not ported; it keeps the recycler below). Measured in
// docs/ALLOCATOR_PLAN.md: the graph arms at 0.83x-1.01x of C++, an alloc+free pair 2-4 ns
// against libmalloc's 10-14.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define PRISMIO_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define PRISMIO_SANITIZED 1
#endif
#endif

#if !defined(PRISMIO_AIF_VERIFY) && !defined(PRISMIO_FREESTANDING) && !defined(PRISMIO_SANITIZED) \
    && (defined(__unix__) || defined(__APPLE__)) && UINTPTR_MAX > 0xFFFFFFFFu
#define PRISMIO_SLAB_ACTIVE 1
#endif

#ifdef PRISMIO_SLAB_ACTIVE
// ---- slab ----
#define SLAB_GRAIN         16
#define SLAB_CLASSES       32                 /* 16 .. 512 bytes */
#define SLAB_MAX           (SLAB_GRAIN * SLAB_CLASSES)
#define SLAB_RESERVE       ((size_t)64 << 30)
#define SLAB_SPAN_SHIFT    16
// A class's first block in each span starts this many bytes (mod 4 KiB) later than the
// class before it, so the hot first blocks of different classes -- in a small program,
// nearly all of them -- do not share their low address bits. Measured on the region
// layout this replaced: `key_value_update` 1.071x of malloc with every class aligned,
// 0.992x staggered.
#ifndef SLAB_STAGGER
#define SLAB_STAGGER       1088   /* -DSLAB_STAGGER=0 is the aliasing control (ab.py s5) */
#endif
#define SLAB_BATCH         64
#define SLAB_WINDOW_BYTES  8192
#define SLAB_HIGH          (2 * SLAB_BATCH)

// `cur`..`end` is memory this cache has been given by a span but not yet cut into
// blocks: untouched until the block is handed out, so a program that stops early never
// pays to link, or to fault in, the tail.
typedef struct { void* head; uint32_t count; uint32_t pad; unsigned char* cur; unsigned char* end; } SlabBin;
typedef struct { SlabBin bin[SLAB_CLASSES]; } SlabCache;

typedef struct {
    int       lock;
    void*     batches;      /* chains of SLAB_BATCH blocks: w0 next block, w1 next batch */
    void*     loose;        /* a thread's leftovers, singly linked */
    uint32_t  loose_n;
    uintptr_t bump;         /* the class's current span: next uncut byte and its end */
    uintptr_t limit;
} SlabGlobal;

static uintptr_t slab_base;
static uintptr_t slab_span;             /* 0 until the reservation holds: every pointer misses */
static int       slab_state;            /* 0 unused, 1 ready, -1 refused */
static SlabCache slab_main;             /* the process-local cache: the main thread's */
static PRISMIO_THREAD_LOCAL SlabCache slab_tls;
static PRISMIO_THREAD_LOCAL int slab_tls_used;
static SlabGlobal slab_global[SLAB_CLASSES];
// Which class owns each span. A table rather than the address's high bits is what lets a
// wholly free span be given to another class or back to the OS (stages 4-5 of the plan);
// measured against a 2 GiB region per class it costs nothing (the plan's span/region rows).
// 1 MiB of zero pages, touched one entry per span carved.
static unsigned char slab_span_class[SLAB_RESERVE >> SLAB_SPAN_SHIFT];
static uintptr_t slab_span_next;
static int slab_span_lock;

static inline void slab_lock(SlabGlobal* g) {
    while (__atomic_exchange_n(&g->lock, 1, __ATOMIC_ACQUIRE)) sched_yield();
}
static inline void slab_unlock(SlabGlobal* g) { __atomic_store_n(&g->lock, 0, __ATOMIC_RELEASE); }

static void slab_init(void) {
    slab_state = -1;
    const char* off = getenv("PRISMIO_SLAB");
    if (off && off[0] == '0') return;
    // A preferred address, not a demand: a debugging shim can then recognise a slab
    // block by range, and a hint the system declines costs nothing but that.
    void* m = mmap((void*)(uintptr_t)0x600000000000ULL, SLAB_RESERVE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON
#ifdef MAP_NORESERVE
                   | MAP_NORESERVE
#endif
                   , -1, 0);
    if (m == MAP_FAILED) return;
    slab_base = (uintptr_t)m;
    slab_span_next = slab_base;
    slab_span = SLAB_RESERVE;
    slab_state = 1;
}

// Which cache this thread owns. The main thread keeps the process-local one, as it does
// for the arena, so a program that never spawns never reads a thread-local.
//
// Ask `slab_on_worker()`, never `slab_cache() == &slab_tls`: LLVM does not fold a
// thread-local's address against a global's, so that comparison kept the thread key,
// its `pthread_once` and both thread-locals alive in programs with no second thread.
static inline int slab_on_worker(void) {
    return __builtin_expect(prismio_memory_threads_are_enabled(), 0) && prismio_memory_worker;
}
static inline SlabCache* slab_cache(void) {
    if (slab_on_worker()) return &slab_tls;
    return &slab_main;
}

static void slab_thread_key_init(void);

// Cache empty: a batch from the shared list, then a thread's leftovers, then fresh memory
// from the class's span, then a new span.
static PRISMIO_NOINLINE void* slab_refill(SlabBin* bin, unsigned c) {
    if (slab_state == 0) slab_init();
    size_t sz = (size_t)(c + 1) * SLAB_GRAIN;
    if (slab_state < 0) return malloc(sz);
    if (slab_on_worker() && !slab_tls_used) { slab_tls_used = 1; slab_thread_key_init(); }
    if (bin->cur != bin->end) {
        void* fresh = bin->cur;
        bin->cur += sz;
        return fresh;
    }
    SlabGlobal* g = &slab_global[c];
    slab_lock(g);
    void* chain = g->batches;
    if (chain) {
        g->batches = ((void**)chain)[1];
        slab_unlock(g);
        bin->head = *(void**)chain;
        bin->count = SLAB_BATCH - 1;
        return chain;
    }
    if (g->loose) {
        void* first = g->loose;
        void* last = first;
        uint32_t n = 1;
        while (n < SLAB_BATCH && *(void**)last) { last = *(void**)last; n++; }
        g->loose = *(void**)last;
        g->loose_n -= n;
        slab_unlock(g);
        *(void**)last = NULL;
        bin->head = *(void**)first;
        bin->count = n - 1;
        return first;
    }
    uintptr_t start = g->bump;
    size_t take = sz * (SLAB_WINDOW_BYTES / sz > 8 ? SLAB_WINDOW_BYTES / sz : 8);
    if (start + take > g->limit) {
        while (__atomic_exchange_n(&slab_span_lock, 1, __ATOMIC_ACQUIRE)) sched_yield();
        uintptr_t fresh = slab_span_next;
        int ok = fresh + ((uintptr_t)1 << SLAB_SPAN_SHIFT) <= slab_base + slab_span;
        if (ok) {
            slab_span_next = fresh + ((uintptr_t)1 << SLAB_SPAN_SHIFT);
            slab_span_class[(fresh - slab_base) >> SLAB_SPAN_SHIFT] = (unsigned char)c;
        }
        __atomic_store_n(&slab_span_lock, 0, __ATOMIC_RELEASE);
        // The reservation is used up: libc from here on, which the range test sends
        // back to `free` in its turn.
        if (!ok) { slab_unlock(g); return malloc(sz); }
        start = fresh + (uintptr_t)(c * SLAB_STAGGER) % 4096;
        g->limit = fresh + ((uintptr_t)1 << SLAB_SPAN_SHIFT);
    }
    g->bump = start + take;
    slab_unlock(g);
    bin->cur = (unsigned char*)start + sz;
    bin->end = (unsigned char*)start + take;
    return (void*)start;
}

// Out of line, like `rt_free`: inlining both fast paths (the prototype's
// -DPRISMIO_SLAB_INLINE) measured the same to within noise on all four graph arms.
PRISMIO_NOINLINE void* rt_base_alloc(size_t size) {
    if (__builtin_expect(size - 1 < (size_t)SLAB_MAX, 1)) {
        unsigned c = (unsigned)((size - 1) >> 4);
        SlabBin* bin = &slab_cache()->bin[c];
        void* b = bin->head;
        if (__builtin_expect(b != NULL, 1)) {
            bin->head = *(void**)b;
            bin->count--;
            return b;
        }
        return slab_refill(bin, c);
    }
    // A zero-byte request still takes a whole first block: the free list threads its
    // next pointer through the block itself.
    if (size == 0) {
        SlabBin* bin = &slab_cache()->bin[0];
        void* b = bin->head;
        if (b) { bin->head = *(void**)b; bin->count--; return b; }
        return slab_refill(bin, 0);
    }
    return malloc(size);
}

// A full cache returns its oldest batch to the shared list.
static PRISMIO_NOINLINE void slab_spill(SlabBin* bin, unsigned c) {
    void* first = bin->head;
    void* last = first;
    for (unsigned i = 1; i < SLAB_BATCH; i++) last = *(void**)last;
    bin->head = *(void**)last;
    bin->count -= SLAB_BATCH;
    *(void**)last = NULL;
    SlabGlobal* g = &slab_global[c];
    slab_lock(g);
    ((void**)first)[1] = g->batches;
    g->batches = first;
    slab_unlock(g);
}

// **Not curated, and that is a measurement** -- see the note beside `rt_free` in
// PRISMIO_CURATED_OPS (build_driver.c).
PRISMIO_NOINLINE void rt_free(void* p) {
    if (!p) return;
    uintptr_t off = (uintptr_t)p - slab_base;
    if (__builtin_expect(off < slab_span, 1)) {
        unsigned c = (unsigned)slab_span_class[off >> SLAB_SPAN_SHIFT];
        SlabBin* bin = &slab_cache()->bin[c];
        *(void**)p = bin->head;
        bin->head = p;
        if (__builtin_expect(++bin->count >= SLAB_HIGH, 0)
            && prismio_memory_threads_are_enabled())
            slab_spill(bin, c);
        return;
    }
    tmp_free(p);
}

// A block keeps its place while the request fits its class; otherwise it moves, with the
// class's whole size copied (the caller's old length is not known here, and every byte of
// the block is the caller's). A libc block is libc's to resize.
PRISMIO_NOINLINE void* rt_base_realloc(void* p, size_t size) {
    if (!p) return rt_base_alloc(size);
    uintptr_t off = (uintptr_t)p - slab_base;
    if (off < slab_span) {
        size_t have = ((size_t)slab_span_class[off >> SLAB_SPAN_SHIFT] + 1) * SLAB_GRAIN;
        if (size <= have) return p;
        void* n = rt_base_alloc(size);
        if (!n) return NULL;
        memcpy(n, p, have);
        rt_free(p);
        return n;
    }
    return tmp_realloc(p, size);
}

// A worker thread's leftover blocks go back to the shared list when it exits; the
// pthread key's destructor is the backstop for a thread that never reaches cleanup.
static void slab_flush_tls(void) {
    for (unsigned c = 0; c < SLAB_CLASSES; c++) {
        SlabBin* bin = &slab_tls.bin[c];
        SlabGlobal* g = &slab_global[c];
        for (; bin->cur != bin->end; bin->cur += (size_t)(c + 1) * SLAB_GRAIN) {
            slab_lock(g);
            *(void**)bin->cur = g->loose;
            g->loose = bin->cur;
            g->loose_n++;
            slab_unlock(g);
        }
        while (bin->head) {
            void* b = bin->head;
            bin->head = *(void**)b;
            slab_lock(g);
            *(void**)b = g->loose;
            g->loose = b;
            g->loose_n++;
            slab_unlock(g);
        }
        bin->count = 0;
    }
}
static pthread_key_t slab_key;
static pthread_once_t slab_key_once = PTHREAD_ONCE_INIT;
static void slab_key_destroy(void* unused) { (void)unused; slab_flush_tls(); }
static void slab_key_make(void) { pthread_key_create(&slab_key, slab_key_destroy); }
static void slab_thread_key_init(void) {
    pthread_once(&slab_key_once, slab_key_make);
    pthread_setspecific(slab_key, (void*)1);
}
void prismio_slab_thread_flush(void) { slab_flush_tls(); }
// ---- end slab ----

#elif defined(_WIN32) && !defined(PRISMIO_AIF_VERIFY) && !defined(PRISMIO_FREESTANDING)
// Windows, until the slab's page layer is ported (stage 7 of the plan): the small-block
// recycler the slab replaced on POSIX. It recovers a block's bucket from the allocator
// (`_msize`) rather than a header, holds at most RT_RECYCLE_HELD_MAX blocks, and is off
// once any thread exists -- the pool is plain memory with no lock, and
// `prismio_task_spawn` publishes `prismio_memory_threads_enable()` before the OS can run
// the new thread.
//
// **The held-block cap is what makes the query affordable**, and that is why it is one
// total rather than a depth per bucket. Asking for a block's usable size is not cheap
// (`malloc_size`, its macOS counterpart, measured ~14 ns, more than the pair it saves),
// so a free that ends up in `free` anyway must not pay for it: checking the cap first
// costs one predictable branch. A tokenizer frees each block before cutting the next and
// hits every time (`tokenization` 1.67x faster); a tree build frees 32 000 nodes at
// teardown, fills the cap in the first few hundred, and the rest skip the query.
#define RT_USABLE_SIZE(p)    ((size_t)_msize(p))
#define RT_RECYCLE_GRAIN     16
#define RT_RECYCLE_BUCKETS   8
#define RT_RECYCLE_HELD_MAX  512

static void* rt_recycle_head[RT_RECYCLE_BUCKETS];
static int   rt_recycle_held;

PRISMIO_NOINLINE void* rt_base_alloc(size_t size) {
    if (size <= (size_t)RT_RECYCLE_GRAIN * RT_RECYCLE_BUCKETS
        && !prismio_memory_threads_are_enabled()) {
        // A zero-byte request still takes a whole first bucket: the free list
        // threads its next pointer through the block itself.
        size_t k = (size + RT_RECYCLE_GRAIN - 1) / RT_RECYCLE_GRAIN;
        if (k == 0) k = 1;
        void* reused = rt_recycle_head[k - 1];
        if (reused) {
            rt_recycle_head[k - 1] = *(void**)reused;
            rt_recycle_held--;
            return reused;
        }
        return malloc(k * RT_RECYCLE_GRAIN);
    }
    return malloc(size);
}

PRISMIO_NOINLINE void* rt_base_realloc(void* p, size_t size) {
    return tmp_realloc(p, size);
}

// Split out so that `rt_free` below has no path that needs a frame: both of its
// exits are tail calls, which matters because the shape that gets nothing from
// the pool -- build a tree, free all of it at teardown -- runs every one of its
// frees through the fallback and would otherwise pay a prologue per block.
static PRISMIO_NOINLINE void rt_pool_put_or_free(void* p) {
    size_t k = RT_USABLE_SIZE(p) / RT_RECYCLE_GRAIN;
    if (k >= 1 && k <= RT_RECYCLE_BUCKETS) {
        *(void**)p = rt_recycle_head[k - 1];
        rt_recycle_head[k - 1] = p;
        rt_recycle_held++;
        return;
    }
    tmp_free(p);
}

PRISMIO_NOINLINE void rt_free(void* p) {
    if (!p) return;
    if (rt_recycle_held < RT_RECYCLE_HELD_MAX
        && !prismio_memory_threads_are_enabled()) {
        rt_pool_put_or_free(p);
        return;
    }
    tmp_free(p);
}

#elif !defined(PRISMIO_AIF_VERIFY)
// Everywhere else -- a 32-bit target, a freestanding program (whose `malloc` is its own
// `prismio_alloc`) -- the seam is the C library's allocator, unadorned.
PRISMIO_NOINLINE void* rt_base_alloc(size_t size) { return malloc(size); }
PRISMIO_NOINLINE void* rt_base_realloc(void* p, size_t size) { return tmp_realloc(p, size); }
PRISMIO_NOINLINE void rt_free(void* p) { tmp_free(p); }
#endif  // PRISMIO_AIF_VERIFY

static void* rt_alloc(size_t size) {
    if (*rt_arena_hint_state() > 0) return arena_alloc(size);
    return rt_base_alloc(size);
}

// Which arena an allocation made right now would come from, 1-based, or 0 for
// "the heap". A container is handed this at construction so that a *later*
// reallocation can go back to the same arena rather than to whichever one is on
// top at the time -- see list_push. A flag would not do: a nested `region`
// inside the one that owns the list would take the new element block and free it
// at its own exit, with the list still pointing at it.
static int rt_arena_slot(void) {
    return *rt_arena_hint_state() > 0 ? arena_current_slot() : 0;
}

// Float text is the C library's `snprintf` and `strtod`, which a freestanding
// program does not have, so the functions from here to the console printers are
// not in its runtime. A kernel that formats or parses a Float gets the linker's
// undefined-symbol error naming the function, at build time.
#ifndef PRISMIO_FREESTANDING

// **At most fifteen significant digits: the decimal a double certainly holds.**
//
// DBL_DIG is fifteen: any decimal of up to fifteen significant digits survives
// text -> double -> text unchanged, so every literal a program writes prints
// back as written. Past that, a double carries noise from the binary rounding,
// and printing it is what made `0.1 + 0.2` show as `0.30000000000000004` --
// the exact value, and not the one anybody wrote. C++'s default stops at six
// digits and gets `0.3`, but also prints `123456789.0` as `1.23457e+08` and
// `3.14159265` as `3.14159`; fifteen keeps every digit a program can mean. A
// value that needs sixteen or seventeen to round-trip -- `1.0 / 3.0` -- prints
// its first fifteen, so text is no longer a lossless serialisation of a Float.
//
// Found by search: ask for one significant digit, parse it back, and widen
// until it matches or reaches fifteen. It converges in one or two attempts for
// the values programs print -- 0.1, 2.5, 100 -- because those *are* one or two
// digits, and it gives the shortest form, so 0.5 is `0.5` and not
// `0.500000000000000`.
//
// The three values with no decimal form are spelled out rather than left to the
// C library, which disagrees with itself about them: glibc gives `inf`, some
// give `INF`, MSVC has historically given `1.#INF`. A NaN also fails the
// round-trip test by definition, so it has to leave before the loop.
static int prismio_format_double(double value, char *out, size_t cap) {
    if (value != value) return snprintf(out, cap, "nan");
    if (value > DBL_MAX) return snprintf(out, cap, "inf");
    if (value < -DBL_MAX) return snprintf(out, cap, "-inf");

    int digits = 1;
    for (; digits < DBL_DIG; digits++) {
        int n = snprintf(out, cap, "%.*g", digits, value);
        if (n < 0 || (size_t)n >= cap) break;
        if (strtod(out, NULL) == value) break;
    }

    int n = snprintf(out, cap, "%.*g", digits, value);
    if (n < 0 || (size_t)n >= cap) return n;

    // **Fewest digits is not the same as the form a reader expects.**
    // `%.1g` of 100 is `1e+02`: `%g` goes exponential as soon as the exponent
    // reaches the precision, so one significant digit sends every round number
    // there. Widening the precision is what brings it back -- `%.3g` is `100` --
    // and `%g` drops trailing zeros, so the wider form is no longer. Bounded by
    // the same fifteen, which leaves the genuinely exponential values alone:
    // 1e+21 and 1e-308 keep the form they should have.
    if (memchr(out, 'e', (size_t)n) == NULL) return n;
    for (int wider = digits + 1; wider <= DBL_DIG; wider++) {
        int w = snprintf(out, cap, "%.*g", wider, value);
        if (w < 0 || (size_t)w >= cap) break;
        if (memchr(out, 'e', (size_t)w) == NULL) return w;
    }
    return snprintf(out, cap, "%.*g", digits, value);
}

// The same text, as a String the caller owns. `std.string`'s `strFromFloat` is
// this; `Float` was the one type that could be printed and parsed but never
// converted, so a float could not be joined, written to a file, or built into a
// message.
//
// Sized from the format rather than guessed: 32 bytes holds `-1.2345678901234567e-308`
// and everything shorter, and the assert is what would catch a libc that
// disagreed rather than letting it truncate silently.
char* str_from_double(double value) {
    char buf[40];
    int n = prismio_format_double(value, buf, sizeof buf);
    if (n < 0 || (size_t)n >= sizeof buf) {
        fprintf(stderr, "runtime error: Float text longer than %zu bytes\n", sizeof buf);
        exit(1);
    }
    char* result = (char*)rt_alloc((size_t)n + 1);
    memcpy(result, buf, (size_t)n + 1);
    return result;
}

// Fixed-point, for the callers that want a column rather than a value: prices,
// percentages, a table of timings. Distinct from the above because it is a
// *presentation* choice and is not required to round-trip.
char* str_from_double_fixed(double value, int decimals) {
    if (decimals < 0) decimals = 0;
    if (decimals > 30) decimals = 30;
    char buf[400];
    int n = snprintf(buf, sizeof buf, "%.*f", decimals, value);
    if (n < 0 || (size_t)n >= sizeof buf) {
        fprintf(stderr, "runtime error: Float text longer than %zu bytes\n", sizeof buf);
        exit(1);
    }
    char* result = (char*)rt_alloc((size_t)n + 1);
    memcpy(result, buf, (size_t)n + 1);
    return result;
}

// **Parsing is `strtod`, for the same reason formatting is `snprintf`.**
//
// The source-level parser this replaces accumulated the mantissa in an `Int` --
// 32 bits, while its own guard allowed eighteen digits, so `"1234567890123"`
// wrapped and returned a number the text does not say. It also divided by ten
// once per decimal place, which is not the nearest double but a walk away from
// it, and it had no exponent case at all: `1e+21` and `1e-308` are what
// `strFromFloat` produces for large and small values, and neither could be read
// back. `strtod` is correctly rounded, and it is the same function the formatter
// checks its candidates against -- so format and parse agree by construction.
//
// Split in two because a Prismio `extern` returns one value and this answers two
// questions. Both calls repeat the parse; a float parse is not a hot path in
// this compiler, which parses none.
//
// **Stricter than `strtod` on purpose.** The whole string must be consumed, so
// `"1.5kg"` is not 1.5, and leading space is refused rather than skipped --
// matching `strParseInt`, and keeping "did this text mean a number" a question
// with one answer.
static int prismio_double_scan(const char* s, double* out) {
    if (!s || !*s) return 0;
    if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\f' || *s == '\v') return 0;
    errno = 0;
    char* end = NULL;
    double value = strtod(s, &end);
    if (!end || *end != '\0') return 0;
    if (out) *out = value;
    return 1;
}

int str_double_valid(const char* s) {
    return prismio_double_scan(s, NULL);
}

double str_double_value(const char* s) {
    double value = 0.0;
    prismio_double_scan(s, &value);
    return value;
}

// The whole of the console runtime. Every other `print` and `println` overload
// formats in std/io.psm and writes to the descriptor itself; these four are what
// is left, because the round-trip search above is C.
//
// **They print exactly what `strFromFloat` returns**, which is the point of
// routing both through `prismio_format_double`: a value that reaches the console
// and the same value converted to a String must not disagree, or one of the two
// is lying about what the program holds.
//
// The flush is not cosmetic here. std.io reaches the descriptor with the console
// write, which does not pass through this buffer, so a float left sitting in it
// would be overtaken by the next line the program prints.
void prismio_rt_print_float(double value) {
    char buf[40];
    prismio_format_double(value, buf, sizeof buf);
    fputs(buf, stdout);
    fflush(stdout);
}

void prismio_rt_println_float(double value) {
    char buf[40];
    prismio_format_double(value, buf, sizeof buf);
    fputs(buf, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

// The same two on stderr, so that the stderr overload set is the stdout one and
// a status line may carry a float. `stderr` is unbuffered by every C library
// this targets, so the flush is belt-and-braces rather than load-bearing -- but
// the ordering argument above applies here too: std.io reaches descriptor 2 with
// the console write, which does not pass through this buffer.
void prismio_rt_eprint_float(double value) {
    char buf[40];
    prismio_format_double(value, buf, sizeof buf);
    fputs(buf, stderr);
    fflush(stderr);
}

void prismio_rt_eprintln_float(double value) {
    char buf[40];
    prismio_format_double(value, buf, sizeof buf);
    fputs(buf, stderr);
    fputc('\n', stderr);
    fflush(stderr);
}

#endif  // PRISMIO_FREESTANDING

int str_equals(const char* s1, const char* s2) {
    return strcmp(s1, s2) == 0 ? 1 : 0;
}

// `strcat` here was a third and a fourth pass over the data: it walks `result`
// from the start to find the end it was just told, then copies. With both
// lengths already in hand, two `memcpy`s are the whole operation -- the second
// takes len2 + 1 so it carries the terminator rather than needing a separate
// store. Measured on 400 000 concatenations of two 20 KB strings: 1080ms before,
// against 117ms for the same work in C with the lengths passed in.
//
// The two `strlen`s that remain are the caller's own lengths, recomputed. They
// are visible to native Prismio -- `String` is `{ptr, i64}` -- but this C ABI
// deliberately accepts plain pointers. A future length-aware ABI can avoid them.
char* str_concat(const char* s1, const char* s2) {
    size_t len1 = strlen(s1);
    size_t len2 = strlen(s2);
    char* result = (char*)rt_alloc(len1 + len2 + 1);

    memcpy(result, s1, len1);
    memcpy(result + len1, s2, len2 + 1);

    return result;
}

char* str_substring(const char* s, int start, int length) {
    int str_len = strlen(s);

    // The out-of-range answer is an empty string the caller *owns*. It used to be
    // the literal "", which was fine while nothing freed a string and is a free
    // of a .rodata pointer now that they are affine (AIF Level 4). Anything
    // declared to return String hands back something a release can take.
    if (start < 0 || start >= str_len) {
        start = str_len;
        length = 0;
    }

    if (start + length > str_len) {
        length = str_len - start;
    }

    char* result = (char*)rt_alloc(length + 1);
    strncpy(result, s + start, length);
    result[length] = '\0';

    return result;
}

// The length-carrying slice, and the reason it has to exist.
//
// `str_substring` above cannot be made linear. A String here is a
// NUL-terminated `char*`, so the only way it can bound `start` or clamp
// `length` is to strlen the whole buffer -- once per call, over the entire
// source. A lexer calls it once per token, which makes scanning a file
// O(n x tokens). Measured on a 21 KB buffer: 1.808 ms against 0.031 ms for the
// identical scan with the call removed, i.e. **98% of the work**, and doubling
// the input multiplies the time by ~2.9 rather than by 2.
//
// This is the same defect the old C `str_char_at` had, fixed the same way --
// that function is gone now, and `String.charAt` in std/string/ is the O(1)
// replacement that reads the carried length. createLexer
// already measures the input once and holds it in `Lexer.length` precisely
// because a per-character strlen made scanning quadratic; the comment there
// says so. That fix stopped at the character reads and never reached the
// slices, which is where the tokens are actually cut.
//
// The caller passes the base's length, which it already knows, and the bounds
// become constant time. This is SPEC 8.4's `(handle, offset, length)` reduced
// to what today's String can carry -- and it is only half of a view, because it
// still allocates and copies. Deleting that half needs the value to *be*
// (base, offset, length) rather than a fresh NUL-terminated buffer, which is
// the representation work. Priced in Rust on the same workload, the copy is
// worth a further 5.57x.
//
// Clamping rather than rejecting, exactly as str_substring does, so a caller
// that passes a stale or wrong `base_len` gets a short string and never a read
// past the end.
char* str_slice(const char* s, int start, int length, int base_len) {
    if (base_len < 0) base_len = 0;
    if (start < 0 || start >= base_len) {
        start = base_len;
        length = 0;
    }
    if (length < 0) length = 0;
    if (start + length > base_len) {
        length = base_len - start;
    }

    char* result = (char*)rt_alloc(length + 1);
    strncpy(result, s + start, length);
    result[length] = '\0';

    return result;
}

// The length of a C string, for codegen's use only.
//
// A `String` is `{ptr, i64}` inside Prismio and a bare `const char*` across the
// FFI, so a result coming *back* from an extern has to be given a length. The
// native length builtin requires that fat value, which does not exist yet at
// this point. This dedicated boundary helper takes the raw pointer.
// The one place an unbounded C length becomes a Prismio `Int`, and therefore
// the one place the width question has to be answered rather than assumed.
//
// `%prismio.str` carries its length in **i64** while `Int` is signed 32-bit, so
// `__builtin_string_len` emits `trunc i64 ... to i32`. That was recorded as an
// incoherence to resolve by narrowing the representation; measured, the trunc
// costs **nothing** -- 5 of them in g7's whole IR and none surviving into the
// hot loop's machine code, because taking the low half of a register is free on
// AArch64. Narrowing `%prismio.str` would be an ABI change across the runtime
// struct, the backend's type construction and the pinned seed, to buy a
// coherence argument and no measurable byte or cycle.
//
// So the invariant is made explicit and **checked** instead: a Prismio String is
// at most `INT32_MAX` bytes, because every index into one is an `Int` and a
// longer string could not be indexed anyway. Above that the truncation would
// hand back a negative or wrapped length, and every bounds check downstream
// would compare against a lie -- which is a silent wrong-memory read rather than
// a loud failure. `str_with_capacity` cannot exceed it (its parameter is `int`);
// this path can, because `strlen` returns `size_t`.
int prismio_cstr_len(const char* s) {
    if (!s) return 0;
    size_t n = strlen(s);
    if (n > (size_t)INT32_MAX) {
        fprintf(stderr, "runtime error: string of %zu bytes exceeds the %d-byte maximum\n"
                        "note: a Prismio String is indexed by Int, which is signed 32-bit\n",
                n, INT32_MAX);
        exit(1);
    }
    return (int)n;
}

// The twelve-byte case of `Key for String`'s hash, as a function of the two
// words an inline pair already holds: `lo` is field 0 -- bytes 0..7, zero past
// the length -- and `hi` is the length word with the INLINE tag cleared, so
// bytes 8..11 sit in its top half and the length in its bottom.
//
// **This is the half `__builtin_string_hash` emits inline, and the two must
// answer alike.** A five-byte view and a five-byte inline string are the same
// key: one is hashed in registers by `ir_str_hash` (llvm-api-backend.c) and the
// other arrives here, and a map that placed one and looks up the other finds
// nothing unless both compute the same number. So this is not "the short case of
// the loop below" -- it is the same arithmetic on the same two words, and
// `str_hash` builds those words by zero-padding rather than by an overlapping
// load, because an inline pair is zero past its length (string invariant 1,
// developers.prismio.org/compiler/string-representation) and only zeros
// reproduce it.
//
// One 64x64->128 multiply with its halves folded together, which is wyhash's
// `mum`, and then bytes 8..11 folded down. **The fold is load-bearing.** A mum
// whose operand is zero answers zero whatever the other holds, and `lo` can be
// zeroed -- it is the key's own first eight bytes against a constant. Over 4,096
// keys sharing K1's eight bytes and differing past them, the fold is the
// difference between 4,096 distinct answers and one; `& 0x7FFFFFFF` keeps the low
// half, which is not where those four bytes are. The other operand cannot be
// zeroed at all: `hi`'s low half is a length of at most twelve and K2's is
// 0x6659FD93.
//
// On a 64-bit target the 128-bit product is the machine's own widening multiply
// and nothing more. A freestanding i686 kernel has no `__int128`, so there it is
// built from four 32x32 products -- the same value, which it has to be: codegen
// emits this hash inline for a short key, and both must agree.
static inline int str_hash_words(uint64_t lo, uint64_t hi) {
    uint64_t a = lo ^ 0xBF58476D1CE4E5B9ULL;
    uint64_t b = hi ^ 0xD6E8FEB86659FD93ULL;
#ifdef __SIZEOF_INT128__
    unsigned __int128 product = (unsigned __int128)a * b;
    uint64_t low = (uint64_t)product;
    uint64_t high = (uint64_t)(product >> 64);
#else
    uint64_t a0 = (uint32_t)a, a1 = a >> 32, b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    uint64_t low = (mid << 32) | (uint32_t)p00;
    uint64_t high = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
    uint64_t h = low ^ high ^ (hi >> 32);
    return (int)(h & 0x7FFFFFFF);
}

// `Key for String`'s hash (std/core/key.psm), a word at a time. It replaced FNV-1a in
// a Prismio byte loop, which spent a serial multiply on every byte of every key
// a map looked up.
//
// Twelve bytes or fewer go to `str_hash_words`, which is what the compiler emits
// for an inline pair. Reaching here at that length means a storage class the
// backend could not read in registers -- a view, or a short string on the heap --
// so the twelve bytes are assembled zero-padded and mixed the identical way.
//
// Above twelve: eight bytes per multiply, and a tail of one to seven read with
// two overlapping loads rather than a loop: four to seven bytes are the first
// four and the last four, one to three the first, middle and last. The length is
// folded in first, so "ab" and "ab\0" differ.
//
// The finalizer is one multiply between two folds of the high half into the
// low. A map indexes with the low bits and a multiply mixes only upward, so the
// folds are what bring the mixed half down to where the mask reads it.
// MurmurHash3's fmix64 spends a second multiply on the same job and measured no
// better: std.map.hash's displacement over 80,000 `sort_strings` keys at half load is
// 0.214 probes per key with this, 0.212 with fmix64 and 0.208 with FNV, and
// fmix64's lookups were the slower in both shapes the map benchmark times.
//
// Reads exactly `length` bytes, so a view is hashed where it lies. Answers 31
// bits, non-negative as an Int, which is what `hash & mask` needs.
int str_hash(const char* s, int length) {
    if (!s || length < 0) length = 0;
    const unsigned char* p = (const unsigned char*)s;
    // Twelve is the inline capacity (PRISMIO_STR_INLINE_MAX in
    // llvm-api-backend.c). The two spellings disagreeing is a wrong answer rather
    // than a crash, which is what test_147's twelve- and thirteen-byte keys in
    // both storage classes are there to catch.
    if (length <= 12) {
        unsigned char bytes[12] = {0};
        memcpy(bytes, p, (size_t)length);
        uint64_t lo;
        uint32_t rest;
        memcpy(&lo, bytes, 8);
        memcpy(&rest, bytes + 8, 4);
        return str_hash_words(lo, ((uint64_t)rest << 32) | (uint32_t)length);
    }
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ (uint64_t)(uint32_t)length;
    int i = 0;
    for (; i + 8 <= length; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xBF58476D1CE4E5B9ULL;
    }
    int rest = length - i;
    if (rest > 0) {
        uint64_t w;
        if (rest >= 4) {
            uint32_t head, tail;
            memcpy(&head, p + i, 4);
            memcpy(&tail, p + length - 4, 4);
            w = (uint64_t)head | ((uint64_t)tail << 32);
        } else {
            w = (uint64_t)p[i] | ((uint64_t)p[i + rest / 2] << 8)
                | ((uint64_t)p[length - 1] << 16);
        }
        h = (h ^ w) * 0xBF58476D1CE4E5B9ULL;
    }
    h ^= h >> 32;
    h *= 0xD6E8FEB86659FD93ULL;
    h ^= h >> 32;
    return (int)(h & 0x7FFFFFFF);
}

// The first occurrence of `b` at or after `from`, or -1.
//
// `strchr`, which libc vectorises. This is the primitive that separates a
// competitive search from a naive one, and the gap is not small: on 40 000
// searches of a 40 000-byte string, a byte-at-a-time scan costs 0.38s in C at
// -O2 against 0.02s for the same search skipping to candidate first bytes with
// `memchr`. Rust's `str::find` is built on exactly this, for exactly this reason.
//
// `from` must not exceed the string's length -- the caller has the length in
// hand at every call site, and re-deriving it here would put a `strlen` back on
// the path this exists to make fast.
int str_find_byte(const char* s, int from, char b) {
    if (!s || from < 0) return -1;
    const char* hit = strchr(s + from, b);
    return hit ? (int)(hit - s) : -1;
}

// Find a candidate start where two bytes of a needle occur at their respective
// offsets. Checking a pair rather than one byte is what keeps common individual
// bytes in the vector loop: only the much rarer conjunction returns to scalar
// Prismio for full verification. This is the "packed pair" form of generic SIMD
// substring search used by memchr::memmem directly for needles up to 32 bytes
// and as a Two-Way prefilter for longer needles.
//
// `last` is the final legal candidate start. Both offsets must be within the
// needle, which makes the two unaligned vector loads stay within the String when
// the caller supplies `last = string_length - needle_length`.
static inline int str_pair_scan(const char* s, int from, int last,
                                int offset1, char byte1, int offset2, char byte2) {
    int i = from;
#if (defined(__aarch64__) && defined(__ARM_NEON)) || defined(_M_ARM64)
    uint8x16_t want1 = vdupq_n_u8((uint8_t)byte1);
    uint8x16_t want2 = vdupq_n_u8((uint8_t)byte2);
    // A two-vector unroll gives the core two independent load/compare chains;
    // on AArch64 this hides their latency without the instruction-cache cost
    // of the four-vector form.
    for (; i <= last - 31; i += 32) {
        uint8x16_t match0 = vandq_u8(
            vceqq_u8(vld1q_u8((const uint8_t*)s + i + offset1), want1),
            vceqq_u8(vld1q_u8((const uint8_t*)s + i + offset2), want2));
        uint8x16_t match1 = vandq_u8(
            vceqq_u8(vld1q_u8((const uint8_t*)s + i + 16 + offset1), want1),
            vceqq_u8(vld1q_u8((const uint8_t*)s + i + 16 + offset2), want2));
        uint8x8_t packed0 = vshrn_n_u16(vreinterpretq_u16_u8(match0), 4);
        uint8x8_t packed1 = vshrn_n_u16(vreinterpretq_u16_u8(match1), 4);
        uint64_t mask0 = vget_lane_u64(vreinterpret_u64_u8(packed0), 0)
                       & UINT64_C(0x8888888888888888);
        uint64_t mask1 = vget_lane_u64(vreinterpret_u64_u8(packed1), 0)
                       & UINT64_C(0x8888888888888888);
        if (mask0 != 0) return i + (__builtin_ctzll(mask0) >> 2);
        if (mask1 != 0) return i + 16 + (__builtin_ctzll(mask1) >> 2);
    }
    for (; i <= last - 15; i += 16) {
        uint8x16_t got1 = vld1q_u8((const uint8_t*)s + i + offset1);
        uint8x16_t got2 = vld1q_u8((const uint8_t*)s + i + offset2);
        uint8x16_t match = vandq_u8(vceqq_u8(got1, want1),
                                    vceqq_u8(got2, want2));
        // Each matching lane is 0xFF. Narrow adjacent byte pairs after a
        // four-bit shift so one scalar bit at positions 3,7,... represents
        // each lane; this is NEON's three-instruction equivalent of movemask.
        uint8x8_t packed = vshrn_n_u16(vreinterpretq_u16_u8(match), 4);
        uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(packed), 0)
                      & UINT64_C(0x8888888888888888);
        if (mask != 0) return i + (__builtin_ctzll(mask) >> 2);
    }
#elif defined(__SSE2__)
    __m128i want1 = _mm_set1_epi8(byte1);
    __m128i want2 = _mm_set1_epi8(byte2);
    for (; i <= last - 31; i += 32) {
        __m128i match0 = _mm_and_si128(
            _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(s + i + offset1)), want1),
            _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(s + i + offset2)), want2));
        __m128i match1 = _mm_and_si128(
            _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(s + i + 16 + offset1)), want1),
            _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(s + i + 16 + offset2)), want2));
        unsigned mask0 = (unsigned)_mm_movemask_epi8(match0);
        unsigned mask1 = (unsigned)_mm_movemask_epi8(match1);
        if (mask0 != 0) return i + __builtin_ctz(mask0);
        if (mask1 != 0) return i + 16 + __builtin_ctz(mask1);
    }
    for (; i <= last - 15; i += 16) {
        __m128i got1 = _mm_loadu_si128((const __m128i*)(s + i + offset1));
        __m128i got2 = _mm_loadu_si128((const __m128i*)(s + i + offset2));
        __m128i match = _mm_and_si128(_mm_cmpeq_epi8(got1, want1),
                                      _mm_cmpeq_epi8(got2, want2));
        unsigned mask = (unsigned)_mm_movemask_epi8(match);
        if (mask != 0) return i + __builtin_ctz(mask);
    }
#endif
    for (; i <= last; i++) {
        if (s[i + offset1] == byte1 && s[i + offset2] == byte2) return i;
    }
    return -1;
}

int str_find_byte_pair(const char* s, int from, int last,
                       int offset1, char byte1, int offset2, char byte2) {
    if (!s || from < 0 || last < from || offset1 < 0 || offset2 < 0) return -1;
    return str_pair_scan(s, from, last, offset1, byte1, offset2, byte2);
}

// A lower rank means a byte is expected to be rarer in ordinary text. The letter
// ranks are memchr::memmem's default distribution; uppercase shares its
// lowercase rank. Only the ordering matters: the two rarest needle bytes make
// the strongest pair filter.
static const unsigned char str_search_letter_rank[26] = {
    249, 216, 238, 236, 253, 227, 218, 230, 247, 135, 180, 241, 233,
    246, 244, 231, 139, 245, 243, 251, 235, 201, 196, 240, 214, 152,
};

static int str_search_rank(unsigned char b) {
    if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32);
    if (b >= 'a' && b <= 'z') return str_search_letter_rank[b - 'a'];
    if (b == ' ') return 255;
    if (b >= '0' && b <= '9') return 220;
    if (b >= 128) return 254;
    return 100;
}

// The first match of a 2..32-byte needle at or after `from`: -1 for none, or
// `-2 - at` when candidates are too dense for the pair filter to pay, which asks
// the caller to continue with Two-Way from `at` so the worst case stays linear.
//
// **The whole search is here rather than only its vector scan.** With pair
// selection and verification in std/string/, every `indexOf` paid six
// out-of-line rank calls and one ABI crossing per candidate: `string_search`,
// 8,000 searches with a match every 36 bytes, measured 160 us against C++'s
// 51 us. Both lengths are passed, so neither string needs a terminator and a
// view is searched where it lies.
//
// The density window is memchr's in-process one -- give up after 50 candidates
// that skipped under 8 bytes on average -- which the Prismio loop had to cut to
// 4 while each candidate cost a crossing.
int str_find_needle(const char* s, int from, int length,
                    const char* needle, int needle_length) {
    if (!s || !needle || from < 0 || needle_length < 2 || needle_length > 32) return -1;
    int last = length - needle_length;
    if (from > last) return -1;

    int index1 = 0;
    int index2 = 1;
    unsigned char byte1 = (unsigned char)needle[0];
    unsigned char byte2 = (unsigned char)needle[1];
    int rank1 = str_search_rank(byte1);
    int rank2 = str_search_rank(byte2);
    if (rank2 < rank1) {
        index1 = 1; index2 = 0;
        byte1 = (unsigned char)needle[1]; byte2 = (unsigned char)needle[0];
        int held = rank1; rank1 = rank2; rank2 = held;
    }
    for (int p = 2; p < needle_length; p++) {
        unsigned char b = (unsigned char)needle[p];
        int rank = str_search_rank(b);
        if (rank < rank1) {
            index2 = index1; byte2 = byte1; rank2 = rank1;
            index1 = p; byte1 = b; rank1 = rank;
        } else if (b != byte1 && rank < rank2) {
            index2 = p; byte2 = b; rank2 = rank;
        }
    }

    int candidates = 0;
    long long skipped = 0;
    for (int i = from; i <= last;) {
        int hit = str_pair_scan(s, i, last, index1, (char)byte1, index2, (char)byte2);
        if (hit < 0) return -1;
        if (memcmp(s + hit, needle, (size_t)needle_length) == 0) return hit;
        candidates++;
        skipped += hit - i;
        i = hit + 1;
        if (candidates >= 50 && skipped < (long long)candidates * 8) return -2 - i;
    }
    return -1;
}

// A String of `length` bytes the caller fills in, plus its NUL.
//
// The primitive the language was missing, and its absence shaped std/string/
// more than anything else in this file. With only `str_concat` and
// a one-character string to build with, producing an n-byte string costs n allocations
// and copies O(n^2) bytes, and it has to recurse because the loop form leaks --
// which put a stack ceiling on it at 150 000 characters. One allocation the
// caller writes into removes all three problems at once, and moves `strToUpper`,
// `strReverse`, `strRepeat`, `strJoin` and `strPadStart` into plain loops.
//
// **The caller must write every byte in [0, length).** Only the terminator is
// set here.
//
// This used to `memset` the whole buffer so that a partially written one was
// still a valid, shorter string. That safety was worth measuring rather than
// assuming, and it cost a full extra pass over memory that every caller then
// immediately overwrote: on 100 000 uppercase transforms of a 40 KB string the
// zero-fill was 0.0074s against 0.0064s without it, ~15% of the operation, for a
// guarantee no caller in std/string/ needs -- each of `strRepeat`,
// `strPadStart`, `strPadEnd`, `strToUpper`, `strToLower`, `strReverse`,
// `strJoin` and `strFromUnsigned` fills its buffer completely.
//
// A caller that does not fill it gets whatever the allocator handed over, up to
// the terminator. That is the same contract C gives `malloc`, and it is why this
// is not a general-purpose allocation function.
//
// **`length` is the result's length, not merely its capacity.** Since `String`
// became `{ptr, i64}` the frontend builds this call's pair from the argument
// rather than measuring the buffer -- it has to, because measuring uninitialised
// bytes is what the paragraph above describes. The consequence is that the
// length is fixed here and a later write cannot change it: a NUL written into
// the middle no longer shortens the string, it just puts a NUL in it. Nothing in
// std/string/ ever did that -- every builder listed above fills its buffer
// completely -- but a caller wanting a shorter result must now ask for a shorter
// one rather than terminating early. See the `str_with_capacity` intrinsic in
// src/ir/expr.psm.
char* str_with_capacity(int length) {
    if (length < 0) length = 0;
    char* result = (char*)rt_alloc((size_t)length + 1);
    result[length] = '\0';
    return result;
}

// Consume an owned long String and append one borrowed String to it.
//
// This is the mutation hidden underneath value semantics: codegen calls it only
// for `s = s + x` after AIF has proved that `s` owns its slot. Capacity
// doubles on a miss, making a repeated append amortized O(1), while the ordinary
// concat remains an immutable one-allocation operation everywhere else.
//
// `suffix` may be `base` itself or a view into it. Record the offset before a
// realloc and rebase it afterwards; without that, `s = s + s` is a use of the
// old pointer after realloc moved the allocation.
static size_t str_append_bit_ceil(size_t needed) {
    uint32_t value = (uint32_t)needed;
    if (value <= 16) return 16;
    value--;
    value |= value >> 1;
    value |= value >> 2;
    value |= value >> 4;
    value |= value >> 8;
    value |= value >> 16;
    return (size_t)value + 1;
}

// A `+` chain names at most six Strings (semaStringConcatChain), so the base is
// followed by at most five suffixes.
#define STR_APPEND_MAX_PARTS 5

// Make room for `needed` bytes in an owned append base, rebasing every part that
// points into the bytes it had.
static char* str_append_grow(char* base, size_t left, uint64_t word, size_t needed,
                             const char** parts, int count) {
    int base_is_inline = (word & UINT64_C(0x80000000)) != 0;
    int base_is_geometric = !base_is_inline && (word & UINT64_C(0x200000000)) != 0;
    // A literal base is `.rodata`: neither reallocated nor grown in place, but
    // copied out as an inline base is (STR_WORD_BORROWED, bit 34).
    if (!base_is_inline && (word & UINT64_C(0x400000000)) != 0) base_is_inline = 1;
    if (base_is_geometric && str_append_bit_ceil(left + 1) >= needed) return base;

    uintptr_t base_addr = (uintptr_t)base;
    size_t offsets[STR_APPEND_MAX_PARTS];
    int inside[STR_APPEND_MAX_PARTS];
    for (int i = 0; i < count; i++) {
        uintptr_t addr = (uintptr_t)parts[i];
        inside[i] = addr >= base_addr && addr <= base_addr + left;
        offsets[i] = inside[i] ? (size_t)(addr - base_addr) : 0;
    }

    size_t grown = str_append_bit_ceil(needed);
    char* moved = base_is_inline ? (char*)rt_base_alloc(grown)
                                 : (char*)rt_base_realloc(base, grown);
    if (!moved) {
        fprintf(stderr, "runtime error: out of memory growing String\n");
        exit(1);
    }
    if (base_is_inline) memmove(moved, base, left);
    for (int i = 0; i < count; i++) {
        if (inside[i]) parts[i] = moved + offsets[i];
    }
    return moved;
}

// `s = s + a + b ...`, the consuming append for a whole `+` chain. The base grows
// once for the total, and that is a correctness requirement rather than only a
// saving: a later suffix may point into the old buffer (`s = s + x + s`, or a
// view of `s`), and appending one suffix per call would read it through an
// address the previous call's realloc had already freed.
char* str_append_reuse_many(char* base, int base_length, long long base_word, int count,
                            const char* s0, int n0, const char* s1, int n1,
                            const char* s2, int n2, const char* s3, int n3,
                            const char* s4, int n4) {
    const char* parts[STR_APPEND_MAX_PARTS] = {s0, s1, s2, s3, s4};
    int lengths[STR_APPEND_MAX_PARTS] = {n0, n1, n2, n3, n4};
    if (!base || base_length < 0 || count < 1 || count > STR_APPEND_MAX_PARTS) {
        fprintf(stderr, "runtime error: invalid String append\n");
        exit(1);
    }

    size_t total = (size_t)base_length;
    for (int i = 0; i < count; i++) {
        if (lengths[i] < 0) {
            fprintf(stderr, "runtime error: invalid String append\n");
            exit(1);
        }
        if ((size_t)lengths[i] > (size_t)INT32_MAX - total) {
            fprintf(stderr, "runtime error: String length exceeds %d bytes\n", INT32_MAX);
            exit(1);
        }
        total += (size_t)lengths[i];
    }

    size_t left = (size_t)base_length;
    base = str_append_grow(base, left, (uint64_t)base_word, total + 1, parts, count);
    size_t at = left;
    for (int i = 0; i < count; i++) {
        if (lengths[i] > 0) memmove(base + at, parts[i], (size_t)lengths[i]);
        at += (size_t)lengths[i];
    }
    base[total] = '\0';
    return base;
}

char* str_append_reuse(char* base, int base_length, long long base_word,
                       const char* suffix, int suffix_length) {
    return str_append_reuse_many(base, base_length, base_word, 1, suffix, suffix_length,
                                 NULL, 0, NULL, 0, NULL, 0, NULL, 0);
}

// Digits by hand rather than sprintf, which a freestanding program has none of.
// The magnitude is taken as unsigned, so INT_MIN negates without overflow.
char* int_to_str(int n) {
    char* result = (char*)rt_alloc(32);  // enough for any int
    char digits[12];
    int count = 0;
    unsigned magnitude = n < 0 ? 0u - (unsigned)n : (unsigned)n;
    do {
        digits[count++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    int at = 0;
    if (n < 0) result[at++] = '-';
    while (count) result[at++] = digits[--count];
    result[at] = '\0';
    return result;
}

// Format a 32-bit Prismio Int directly into the two words used by the inline
// String representation. Every possible result is at most eleven bytes, so an
// allocation would only throw away capacity already present in the value.
//
// Two digits per divide matches the source-level U64 formatter, but writing the
// finished bytes into caller scratch lets codegen immediately capture them in
// the `{ptr, i64}` pair. The scratch is zeroed so equal inline strings remain
// bit-identical, including all bytes after the logical length.
int str_int_inline_words(int value, uint64_t words[2]) {
    static const char pairs[] =
        "00010203040506070809101112131415161718192021222324252627282930313233343536373839404142434445464748495051525354555657585960616263646566676869707172737475767778798081828384858687888990919293949596979899";
    char reversed[12];
    char* end = reversed + sizeof(reversed);
    char* at = end;
    int negative = value < 0;
    uint32_t magnitude = negative ? (uint32_t)(-(int64_t)value) : (uint32_t)value;

    while (magnitude >= 100) {
        uint32_t quotient = magnitude / 100;
        uint32_t pair = (magnitude - quotient * 100) * 2;
        at -= 2;
        at[0] = pairs[pair];
        at[1] = pairs[pair + 1];
        magnitude = quotient;
    }
    if (magnitude < 10) {
        *--at = (char)('0' + magnitude);
    } else {
        uint32_t pair = magnitude * 2;
        at -= 2;
        at[0] = pairs[pair];
        at[1] = pairs[pair + 1];
    }
    if (negative) *--at = '-';

    int length = (int)(end - at);
    words[0] = 0;
    words[1] = 0;
    memcpy(words, at, (size_t)length);
    return length;
}

char* str_clone(const char* s) {
    int len = strlen(s);
    char* result = (char*)rt_alloc(len + 1);
    strcpy(result, s);
    return result;
}

// A String on its way into a container slot, as a block the container can own.
//
// A slot is one word. The long form already *is* one -- the pointer goes in and
// ownership transfers exactly as it did before the German-string representation
// landed. The short form is twelve bytes living in a pair, with no address that
// outlives the frame it was built in, so it has to be copied out.
//
// **This is the one place the short form costs something**, and it is a call
// rather than a branch in the caller because the copy has to be conditional and
// a `select` would have to evaluate both arms. `word` is the pair's length word;
// bit 31 is the inline tag (llvm-api-backend.c).
char* str_own(const char* data, long long word) {
    // Neither an inline pair nor a view owns a block a container could take, and
    // neither can be copied with `str_clone`: a view is not NUL-terminated -- it
    // ends where its length says, inside a longer buffer -- so the copy has to be
    // by length. The inline case reaches here with `data` pointing at the
    // caller's scratch, which is NUL-terminated but about to go out of scope, so
    // it needs the copy just as much.
    // Bit 34 is the borrowed class -- a literal's `.rodata` -- which is
    // terminated but not this caller's to hand over, so it is copied too.
    if (!(word & 0x580000000LL)) return (char*)data;
    int len = (int)(word & 0x7FFFFFFFLL);
    char* result = (char*)rt_alloc((size_t)len + 1);
    memcpy(result, data, (size_t)len);
    result[len] = '\0';
    return result;
}

// A NUL-terminated copy of `n` bytes, for a string that has no terminator of its
// own. The view class's cost, paid at the FFI boundary and nowhere else.
char* str_clone_n(const char* s, int n) {
    if (n < 0) n = 0;
    char* result = (char*)rt_alloc((size_t)n + 1);
    memcpy(result, s, (size_t)n);
    result[n] = '\0';
    return result;
}

// A copy of the string `data` and `word` describe, owned by nobody else: codegen takes one
// where a String some value owns is put into a module-level value.
char* str_detach(const char* data, long long word) {
    return str_clone_n(data, (int)(word & 0x7FFFFFFFLL));
}

// Equality by length rather than by terminator.
//
// `str_equals` is a `strcmp`, and a view has no terminator to stop at. Codegen
// has both lengths in the pairs and has already established they agree, so this
// takes the one it knows.
int str_equals_n(const char* a, const char* b, int n) {
    if (n <= 0) return 1;
    return memcmp(a, b, (size_t)n) == 0 ? 1 : 0;
}

// Helpers for type punning ASTNode pointers in Prismio
// The absent pointer, and the test for it.
//
// Until now "absent" was a pointer to the empty string and the test was
// `str_equals(p, "")` -- a strcmp on a machine pointer. That is what forces
// CODE_STYLE.md's rule that no type punned through `String` may have a
// zero-valued first field: an absent slot and a live node whose first byte
// happens to be zero are the same bytes. Real NULL makes the two distinguishable
// by construction, and the test a compare rather than a call.
void* ptr_null(void) { return 0; }
int   ptr_is_null(void* p) { return p == 0 ? 1 : 0; }

void* ptr_to_node(void* ptr) { return ptr; }
void* node_to_ptr(void* ptr) { return ptr; }
void* ptr_to_token(void* ptr) { return ptr; }
void* token_to_ptr(void* ptr) { return ptr; }
void* ptr_to_type(void* ptr) { return ptr; }
void* type_to_ptr(void* ptr) { return ptr; }

// A note on how the frontend spells "this slot is empty", because it is not
// what it looks like and getting it wrong is a segfault rather than a warning.
//
// An absent child is the **empty string**, not a null pointer -- create_node()
// initialises every pointer slot to "". So `str_equals(p, "")` is the right
// question and a null test is not: a null test says "present" for an empty slot
// and the caller then dereferences it.
//
// What makes `str_equals(p, "")` fragile is the other direction. A punned
// pointer is a `char*`, so strcmp reads the *bytes of the pointed-to struct*,
// and a struct beginning with a zero-valued enum begins with a NUL byte -- so
// it compares equal to "" and a live node reads as an empty slot. src/ast.psm
// states the invariant that keeps this from firing and enforces it at the two
// enums that matter.

// Native builds use libc malloc; the per-frame arena reset is a no-op here.
void heap_reset(void) { }

// Arenas (AIF Level 3, SPEC 5.2)
// A stack of bump allocators. `region r { ... }` pushes one on entry and pops it
// on every exit; an allocation the analysis proved cannot outlive that region
// comes from the top of the stack, and the whole block goes back at once.
// COMPILER-AUDIT 3 expected the arena handle to be *threaded* to each allocation
// site as a second argument. It is dynamically scoped instead, which keeps
// ir_alloc_region a `fn(size) -> ptr` like the other two hooks and needs no new
// frontend plumbing. The cost of that choice is that a callee cannot be given a
// different arena from its caller's -- which does not arise, because only sites
// lexically inside the block are routed here (SPEC 5.2's own wording), and the
// analysis has already proved each of those dies no later than this region.
// Chunks are a linked list so a region that outgrows its first block keeps
// going rather than falling back to the heap; pointers already handed out stay
// valid because earlier chunks are not moved.

#define ARENA_CHUNK_MIN 8192
#define ARENA_INLINE_DEPTH 64

typedef struct ArenaChunk {
    struct ArenaChunk* next;
    size_t used, cap;
    unsigned char* base;
} ArenaChunk;

typedef struct {
    ArenaChunk* stack[ARENA_INLINE_DEPTH];
    ArenaChunk** spill;
    size_t spill_capacity;
    int depth;
    // Reported by arena_stats so a test can assert an allocation came from a
    // region rather than from malloc -- the two are indistinguishable from the
    // value.
    long bytes_served, objects_served, regions_entered;
    ArenaChunk* pool;
    int pool_count;
} ArenaState;

static ArenaState arena_main_state;
static PRISMIO_THREAD_LOCAL ArenaState arena_worker_state;

static ArenaState* arena_state(void) {
    if (!prismio_memory_threads_are_enabled() || !prismio_memory_worker)
        return &arena_main_state;
    return &arena_worker_state;
}

// Chunks are pooled rather than returned to libc, and that is what makes
// LAYOUT 4's `arenaSetupCost` of ~40 cycles a real number instead of an
// aspiration. Without the pool a region that serves one allocation pays a malloc
// for its chunk and a free at the pop -- 180 cycles, more than the 87 an arena
// saves per allocation -- so the cost model would have to decline every small
// scope and automatic placement (LAYOUT 7.1) could never fire. With it, entering
// a region is a depth increment and a pointer swap.
//
// Only default-sized chunks are pooled. An oversized one was cut for a single
// large allocation and holding it would keep an arbitrary amount of memory live
// for the rest of the program.
//
// The pool is capped, and the cap is the difference between "pooled" and
// "never returned to the OS". Uncapped, a program's peak arena footprint stays
// resident for the rest of its life: one pass that nests deeply or chains many
// chunks sets a high-water mark nothing ever gives back, and peak RSS carries it
// to exit. Trimming rather than removing, because removing the pool is what the
// note above says would stop automatic placement firing at all.
//
// ARENA_POOL_MAX * ARENA_CHUNK_MIN is the resident ceiling: 64 KB. The cap has
// to clear ordinary *nesting* -- chunks held by live regions are on the stack,
// not in the pool, so it only has to cover what a single pop hands back plus
// reuse across iterations, and a loop entering one region reuses one chunk.
#define ARENA_POOL_MAX 8

// A released region under `--verify`
//
// An arena pointer used after its region is popped reads whatever the next region wrote there,
// which is a plausible value and no report. So a verify build never hands a popped chunk out
// again: on POSIX its pages are made inaccessible, and the first read or write of one stops the
// program; elsewhere it is filled with AIF_VERIFY_POISON and held with the released heap blocks.
#ifdef AIF_ARENA_GUARD
// The newest released chunks, kept inaccessible. 4096 of the default size is 64 MiB of address
// space and no memory; past that the oldest is unmapped and a stale pointer into it is not seen.
#define AIF_ARENA_RELEASED 4096

typedef struct {
    unsigned char* base;
    size_t length;
} AifReleased;

static AifReleased aif_released[AIF_ARENA_RELEASED];
static unsigned long aif_released_next;
static struct sigaction aif_previous_segv, aif_previous_bus;
static int aif_guard_installed;

static size_t aif_guard_length(size_t cap) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    return (cap + page - 1) / page * page;
}

// Says what the fault was when it is one of ours, and otherwise puts the previous handler back
// so that the faulting instruction raises it again.
static void aif_guard_fault(int signal_number, siginfo_t* info, void* context) {
    (void)context;
    const unsigned char* at = (const unsigned char*)info->si_addr;
    for (int i = 0; i < AIF_ARENA_RELEASED; i++) {
        const AifReleased* r = &aif_released[i];
        if (r->base && at >= r->base && at < r->base + r->length) {
            static const char report[] =
                "aif-verify: use after free: an access to the memory of a released region\n"
                "aif-verify: FAILED -- an inferred fact did not hold at run time\n";
            ssize_t written = write(STDERR_FILENO, report, sizeof(report) - 1);
            (void)written;
            _exit(134);
        }
    }
    sigaction(signal_number, signal_number == SIGBUS ? &aif_previous_bus : &aif_previous_segv, NULL);
}

static void aif_guard_install(void) {
    if (__atomic_exchange_n(&aif_guard_installed, 1, __ATOMIC_ACQ_REL)) return;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = aif_guard_fault;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    // Darwin reports a protected page as SIGBUS, Linux as SIGSEGV.
    sigaction(SIGSEGV, &action, &aif_previous_segv);
    sigaction(SIGBUS, &action, &aif_previous_bus);
}

static unsigned char* arena_block_new(size_t cap) {
    void* base = mmap(NULL, aif_guard_length(cap), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return base == MAP_FAILED ? NULL : (unsigned char*)base;
}

// Maps over the chunk rather than protecting it, which also gives its pages back.
static void arena_chunk_retire(ArenaChunk* c) {
    size_t length = aif_guard_length(c->cap);
    unsigned long index = __atomic_fetch_add(&aif_released_next, 1, __ATOMIC_ACQ_REL) % AIF_ARENA_RELEASED;
    AifReleased* r = &aif_released[index];
    if (r->base) munmap(r->base, r->length);
    r->base = c->base;
    r->length = length;
    if (mmap(c->base, length, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
        munmap(c->base, length);
        r->base = NULL;
    }
    tmp_free(c);
}
#else
static unsigned char* arena_block_new(size_t cap) { return (unsigned char*)malloc(cap); }
#ifdef PRISMIO_AIF_VERIFY
static void aif_verify_retire(void* p, size_t size);
static void arena_chunk_retire(ArenaChunk* c) {
    aif_verify_retire(c->base, c->cap);
    tmp_free(c);
}
#endif
#endif

static ArenaChunk* arena_chunk_new(ArenaState* state, size_t need) {
    if (need <= ARENA_CHUNK_MIN && state->pool) {
        ArenaChunk* c = state->pool;
        state->pool = c->next;
        state->pool_count--;
        c->used = 0;
        c->next = NULL;
        return c;
    }

    size_t cap = need > ARENA_CHUNK_MIN ? need : ARENA_CHUNK_MIN;
    ArenaChunk* c = (ArenaChunk*)malloc(sizeof(ArenaChunk));
    if (!c) return NULL;
    c->base = arena_block_new(cap);
    if (!c->base) { tmp_free(c); return NULL; }
    c->used = 0;
    c->cap = cap;
    c->next = NULL;
    return c;
}

static ArenaChunk** arena_stack_slot(ArenaState* state, int index) {
    if (index < ARENA_INLINE_DEPTH) return &state->stack[index];
    return &state->spill[index - ARENA_INLINE_DEPTH];
}

static void arena_grow_stack(ArenaState* state) {
    size_t capacity = state->spill_capacity ? state->spill_capacity * 2 : ARENA_INLINE_DEPTH;
    ArenaChunk** spill = NULL;
    if (capacity <= SIZE_MAX / sizeof(*spill))
        spill = (ArenaChunk**)tmp_realloc(state->spill, capacity * sizeof(*spill));
    if (!spill) {
        fprintf(stderr, "runtime error: out of memory growing the region stack\n");
        exit(1);
    }
    state->spill = spill;
    state->spill_capacity = capacity;
}

void arena_push(void) {
#ifdef PRISMIO_AIF_VERIFY
    aif_verify_arm();
#endif
#ifdef AIF_ARENA_GUARD
    aif_guard_install();
#endif
    ArenaState* state = arena_state();
    if (state->depth == INT32_MAX) {
        fprintf(stderr, "runtime error: region depth exceeds %d\n", INT32_MAX);
        exit(1);
    }
    // Recursive code can have more than 64 live arenas. Grow the slot table
    // without moving the chunks or changing the handles of outer regions.
    if (state->depth >= ARENA_INLINE_DEPTH
            && (size_t)(state->depth - ARENA_INLINE_DEPTH) == state->spill_capacity)
        arena_grow_stack(state);
    *arena_stack_slot(state, state->depth++) = NULL;   // chunks are taken on first use
    state->regions_entered++;
}

void arena_pop(void) {
    ArenaState* state = arena_state();
    if (state->depth <= 0) return;
    ArenaChunk** slot = arena_stack_slot(state, --state->depth);
    ArenaChunk* c = *slot;
    while (c) {
        ArenaChunk* next = c->next;
#ifdef PRISMIO_AIF_VERIFY
        // Never pooled: reuse is what would hide a value still held.
        arena_chunk_retire(c);
#else
        if (c->cap == ARENA_CHUNK_MIN && state->pool_count < ARENA_POOL_MAX) {
            c->next = state->pool;
            state->pool = c;
            state->pool_count++;
        } else {
            tmp_free(c->base);
            tmp_free(c);
        }
#endif
        c = next;
    }
    *slot = NULL;
}

static void* arena_alloc_slot(ArenaState* state, int index, size_t size) {
    size_t need = (size + 15u) & ~(size_t)15u;   // 16-byte aligned, as malloc is
    ArenaChunk** slot = arena_stack_slot(state, index);
    ArenaChunk* c = *slot;
    if (!c || c->used + need > c->cap) {
        ArenaChunk* fresh = arena_chunk_new(state, need);
        if (!fresh) return rt_base_alloc(size);
        fresh->next = c;
        *slot = fresh;
        c = fresh;
    }

    void* p = c->base + c->used;
    c->used += need;
    state->bytes_served += (long)need;
    state->objects_served++;
    return p;
}

void* arena_alloc(size_t size) {
    // No region active. Codegen only routes a site here when one is, so this is
    // a corrupted arena stack rather than an ordinary case -- but falling back
    // to the ordinary allocator keeps SPEC 1's invariant (never wrong, only
    // slower) instead of returning NULL into code that will not check it. Through
    // rt_base_alloc rather than malloc so a verify build still accounts for it.
    ArenaState* state = arena_state();
    if (state->depth <= 0) return rt_base_alloc(size);
    return arena_alloc_slot(state, state->depth - 1, size);
}

int arena_current_slot(void) { return arena_state()->depth; }

// SPEC 5.2.1.1. Allocate from a *named* arena rather than from the innermost
// one, so a container can grow back into the region that owns it after an inner
// region has been entered. `slot` is 1-based, as arena_current_slot returns it.
//
// A slot past the current depth is a region that has already exited, which
// obligation 3 rules out -- the container is dead by then. Falling back to the
// heap rather than trusting it keeps SPEC 1's invariant, and it is the direction
// that leaks rather than the one that corrupts.
void* arena_alloc_at(int slot, size_t size) {
    ArenaState* state = arena_state();
    if (slot <= 0 || slot > state->depth) return rt_base_alloc(size);
    return arena_alloc_slot(state, slot - 1, size);
}

long arena_objects(void) { return arena_state()->objects_served; }
long arena_bytes(void)   { return arena_state()->bytes_served; }
long arena_regions(void) { return arena_state()->regions_entered; }

// Native tasks are OS threads in v0.1. A thread-local pool otherwise strands up
// to ARENA_POOL_MAX chunks every time one of those threads exits: the TLS pointer
// disappears, but malloc still owns the chunks it named. The task trampoline
// calls this after the spawned function returns. It also makes an unbalanced
// region fail in the safe direction -- reclaim its thread's memory rather than
// leaving it live or exposing it to the next task.
#ifdef PRISMIO_SLAB_ACTIVE
void prismio_slab_thread_flush(void);
#endif
void prismio_memory_thread_cleanup(void) {
    ArenaState* state = arena_state();
#ifdef PRISMIO_SLAB_ACTIVE
    prismio_slab_thread_flush();
#endif
    while (state->depth > 0) arena_pop();
    while (state->pool) {
        ArenaChunk* next = state->pool->next;
        tmp_free(state->pool->base);
        tmp_free(state->pool);
        state->pool = next;
    }
    state->pool_count = 0;
    tmp_free(state->spill);
    state->spill = NULL;
    state->spill_capacity = 0;
    rt_worker_arena_hint = 0;
    prismio_memory_worker = 0;
}

// AIF `verify` mode (SPEC 7.3)
// A verify build swaps the allocator and deallocator names through
// ir_set_alloc_function / ir_set_free_function and changes nothing else -- the
// same seam COMPILER-AUDIT 3 describes for T2, used here for its first real
// purpose. Codegen is identical to a release build.
// What this covers, of SPEC 7.3's table:
//   Tier T0/T1, "no access after frame or region exit" -- partially. Released
//   memory is poisoned before it goes back to the allocator, so a read that
//   should not have happened returns a recognisable pattern rather than data
//   that is merely stale-but-plausible. Reads are not instrumented, so this
//   makes such a bug loud rather than impossible.
//   The balance itself, which is not in the table and should be: every object
//   released exactly once, and none left over. That is what catches a missed
//   drop path (leak) and a doubled one (release of something not live), which
//   are the two ways Level 2 can be wrong.
// What it does not cover, and why:
//   A = Unique / A <= Borrowed  need a count word in the object header, which
//                               is the same layout change T3 needs.
//   E = Region(r)               partly: a popped region is never reused, and on POSIX an access to
//                               one stops the program (arena_chunk_retire).
//   E <= Caller                 needs static-root reachability at return.
//   T = Isolated / Transferred  vacuous -- the language has no tasks.
//   C = Acyclic                 needs a periodic heap walk.

#define AIF_VERIFY_BUCKETS 4096
#define AIF_VERIFY_POISON  0xDD

// The realloc verifier is defined before release so it can share the allocation
// path; keep the public declaration visible in ordinary runtime builds too.
void aif_verify_release(void* p);

// `PRISMIO_VERIFY_TRACE=1` records where each allocation was made, and a leak
// report then prints it: the serial alone says "the 116th object", which is a
// site only after counting sites. Off by default -- a backtrace per allocation
// is the most expensive thing a verify build would do.
#define AIF_TRACE_DEPTH 8

// The functions of the program running on this thread, innermost first, each with the line it
// has reached: what codegen keeps in a `--verify` build (ir_verify_function_begin in
// runtime/llvm-api-backend.c). Library functions and `async` ones are not on it.
typedef struct AifFrame {
    struct AifFrame* caller;
    const char* where;  // "file.psm\tfunction"
    int64_t line;
} AifFrame;

static PRISMIO_THREAD_LOCAL AifFrame* aif_frames;

void aif_verify_enter(AifFrame* frame, const char* where) {
    frame->caller = aif_frames;
    frame->where = where;
    frame->line = 0;
    aif_frames = frame;
}

void aif_verify_leave(AifFrame* frame) { aif_frames = frame->caller; }

// A copy, outside the ledger, of the frame the calling thread is in; NULL outside any.
void* aif_verify_spawner(void) {
    AifFrame* copy = aif_frames ? (AifFrame*)malloc(sizeof(AifFrame)) : NULL;
    if (!copy) return NULL;
    *copy = *aif_frames;
    copy->caller = NULL;
    return copy;
}

void aif_verify_adopt(void* spawner) { aif_frames = (AifFrame*)spawner; }

void aif_verify_disown(void* spawner) {
    aif_frames = NULL;
    tmp_free(spawner);
}

#define AIF_PLACE_DEPTH 6

typedef struct AifLive {
    struct AifLive* next;
    void* p;
    size_t size;
    long serial;        // allocation order, so a leak report names something
    int depth;          // frames in `trace`, 0 unless PRISMIO_VERIFY_TRACE is set
    void* trace[AIF_TRACE_DEPTH];
    int placed;         // frames in `place`, innermost first
    struct { const char* where; int64_t line; } place[AIF_PLACE_DEPTH];
} AifLive;

#if defined(AIF_CAN_TRACE)
static int aif_trace_on = -1;
static int aif_trace_enabled(void) {
    if (aif_trace_on < 0) aif_trace_on = getenv("PRISMIO_VERIFY_TRACE") != NULL;
    return aif_trace_on;
}
#endif

// Each frame as an offset from its image's load address, which is what
// `atos -o <exe> -l 0x100000000 <0x100000000 + offset>` (or `addr2line -e`)
// turns back into a function -- a local symbol has no dynamic-table name for
// dladdr to report, and nearly every Prismio function is local after linking.
static void aif_trace_print(const AifLive* n) {
#if defined(__APPLE__)
    for (int i = 0; i < n->depth; i++) {
        Dl_info info;
        if (dladdr(n->trace[i], &info) && info.dli_fbase) {
            const char* image = info.dli_fname ? strrchr(info.dli_fname, '/') : NULL;
            fprintf(stderr, "    at %s+0x%lx\n", image ? image + 1 : "?",
                    (unsigned long)((uintptr_t)n->trace[i] - (uintptr_t)info.dli_fbase));
        } else {
            fprintf(stderr, "    at %p\n", n->trace[i]);
        }
    }
#elif defined(AIF_CAN_TRACE)
    if (n->depth > 0) backtrace_symbols_fd((void* const*)n->trace, n->depth, 2);
#else
    (void)n;
#endif
}

static AifLive* aif_live[AIF_VERIFY_BUCKETS];
static long aif_allocs, aif_releases, aif_violations;
static unsigned long long aif_allocated_bytes, aif_released_bytes;
static unsigned long long aif_live_bytes, aif_peak_live_bytes;
// Requested-size buckets. They describe Prismio-owned heap traffic, not libc's
// usable size and not arena chunks, which deliberately bypass this ledger.
static unsigned long long aif_size_buckets[9];
static int aif_report_armed;

// v0.1's channels let two tasks allocate and release at once, and this table is
// a chain of `malloc`ed nodes: unlocked, two threads unlinking from the same
// bucket lose one of them, and a lost node reads as a leak that is not there.
// Measured before this lock, on `g9_tuned.psm`: three runs of one binary read
// 17909/18002, 17909/18008 and 17863/18004 allocated against released, always
// with 0 leaked and 0 violations. Both invariants held and neither count did.
//
// The lock is only in a `--verify` build, so it costs a released program nothing;
// pthread_mutex_init is not needed for a static PTHREAD_MUTEX_INITIALIZER and
// Windows wants a one-time InitializeCriticalSection, which is what the guarded
// arm below is for.
#ifdef _WIN32
static PRISMIO_MUTEX_T aif_ledger_lock;
static INIT_ONCE aif_ledger_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK aif_ledger_init(PINIT_ONCE once, PVOID param, PVOID* context) {
    (void)once; (void)param; (void)context;
    PRISMIO_MUTEX_INIT(&aif_ledger_lock);
    return TRUE;
}
static void aif_ledger_enter(void) {
    InitOnceExecuteOnce(&aif_ledger_once, aif_ledger_init, NULL, NULL);
    PRISMIO_MUTEX_LOCK(&aif_ledger_lock);
}
#elif defined(PRISMIO_FREESTANDING)
static PRISMIO_MUTEX_T aif_ledger_lock;
static void aif_ledger_enter(void) { PRISMIO_MUTEX_LOCK(&aif_ledger_lock); }
#else
static PRISMIO_MUTEX_T aif_ledger_lock = PTHREAD_MUTEX_INITIALIZER;
static void aif_ledger_enter(void) { PRISMIO_MUTEX_LOCK(&aif_ledger_lock); }
#endif
static void aif_ledger_leave(void) { PRISMIO_MUTEX_UNLOCK(&aif_ledger_lock); }

// Released blocks are held back rather than returned to libc, poisoned, so a later access
// through a pointer into one is recognised instead of reading whatever was put there next.
// Indexed by 4 KiB page. Past AIF_QUARANTINE_BYTES the oldest are let go, after which a
// stale pointer into them is no longer seen. Everything here runs under the ledger lock.
#define AIF_QUARANTINE_BYTES (64u * 1024u * 1024u)
#define AIF_DEAD_BUCKETS 4096

typedef struct AifDead {
    struct AifDead* newer;
    char* p;
    size_t size;
} AifDead;

typedef struct AifDeadPage {
    struct AifDeadPage* next;
    uintptr_t page;
    AifDead* block;
} AifDeadPage;

static AifDeadPage* aif_dead_pages[AIF_DEAD_BUCKETS];
static AifDead* aif_dead_oldest;
static AifDead* aif_dead_newest;
static size_t aif_dead_bytes;

static uintptr_t aif_dead_last_page(const AifDead* d) {
    return ((uintptr_t)d->p + (d->size ? d->size - 1 : 0)) >> 12;
}

static void aif_dead_forget_oldest(void) {
    AifDead* d = aif_dead_oldest;
    if (!d) return;
    for (uintptr_t page = (uintptr_t)d->p >> 12; page <= aif_dead_last_page(d); page++) {
        AifDeadPage** link = &aif_dead_pages[page % AIF_DEAD_BUCKETS];
        while (*link && ((*link)->page != page || (*link)->block != d)) link = &(*link)->next;
        if (*link) {
            AifDeadPage* entry = *link;
            *link = entry->next;
            tmp_free(entry);
        }
    }
    aif_dead_oldest = d->newer;
    if (!aif_dead_oldest) aif_dead_newest = NULL;
    aif_dead_bytes -= d->size;
    tmp_free(d->p);
    tmp_free(d);
}

// Takes the block. A block that cannot be recorded is released to libc at once.
static void aif_dead_hold(void* p, size_t size) {
    AifDead* d = (AifDead*)malloc(sizeof(AifDead));
    if (!d || size > AIF_QUARANTINE_BYTES) {
        tmp_free(d);
        tmp_free(p);
        return;
    }
    d->newer = NULL;
    d->p = (char*)p;
    d->size = size;
    for (uintptr_t page = (uintptr_t)p >> 12; page <= aif_dead_last_page(d); page++) {
        AifDeadPage* entry = (AifDeadPage*)malloc(sizeof(AifDeadPage));
        if (!entry) break;
        entry->page = page;
        entry->block = d;
        entry->next = aif_dead_pages[page % AIF_DEAD_BUCKETS];
        aif_dead_pages[page % AIF_DEAD_BUCKETS] = entry;
    }
    if (aif_dead_newest) aif_dead_newest->newer = d;
    else aif_dead_oldest = d;
    aif_dead_newest = d;
    aif_dead_bytes += size;
    while (aif_dead_bytes > AIF_QUARANTINE_BYTES) aif_dead_forget_oldest();
}

#if defined(PRISMIO_AIF_VERIFY) && !defined(AIF_ARENA_GUARD)
// A popped arena chunk, poisoned and held like a released block.
static void aif_verify_retire(void* p, size_t size) {
    memset(p, AIF_VERIFY_POISON, size);
    aif_ledger_enter();
    aif_dead_hold(p, size);
    aif_ledger_leave();
}
#endif

// Emitted before every load and store through a typed pointer in a `--verify` build.
void aif_verify_check_access(const void* p, size_t size) {
    const char* at = (const char*)p;
    int dead = 0;
    aif_ledger_enter();
    for (AifDeadPage* e = aif_dead_pages[((uintptr_t)p >> 12) % AIF_DEAD_BUCKETS]; e; e = e->next) {
        if (at >= e->block->p && at < e->block->p + e->block->size) { dead = 1; break; }
    }
    aif_ledger_leave();
    if (dead) {
        fprintf(stderr, "aif-verify: use after free: a %zu-byte access through a pointer into a released block (%p)\n",
                size, p);
        fflush(NULL);
        exit(134);
    }
}

static unsigned aif_live_hash(const void* p) {
    uint64_t v = (uintptr_t)p;
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdull;
    v ^= v >> 29;
    return (unsigned)v & (AIF_VERIFY_BUCKETS - 1);
}

// One line for each chain of source lines that leaked, with how much: the twenty blocks a report
// lists one by one may all be one mistake in a loop.
static int aif_same_place(const AifLive* a, const AifLive* b) {
    if (a->placed != b->placed) return 0;
    for (int i = 0; i < a->placed; i++) {
        if (a->place[i].where != b->place[i].where || a->place[i].line != b->place[i].line) return 0;
    }
    return 1;
}

typedef struct AifPlaceTotal {
    const AifLive* first;
    long blocks;
    unsigned long long bytes;
} AifPlaceTotal;

static int aif_place_before(const AifPlaceTotal* a, const AifPlaceTotal* b) {
    if (a->blocks != b->blocks) return a->blocks > b->blocks;
    return a->first->serial < b->first->serial;
}

#define AIF_PLACE_LIMIT 256

static void aif_report_places(void) {
    static AifPlaceTotal totals[AIF_PLACE_LIMIT];
    int count = 0;
    long rest = 0;
    for (int i = 0; i < AIF_VERIFY_BUCKETS; i++) {
        for (AifLive* n = aif_live[i]; n; n = n->next) {
            int at = 0;
            while (at < count && !aif_same_place(totals[at].first, n)) at++;
            if (at == AIF_PLACE_LIMIT) { rest++; continue; }
            if (at == count) {
                totals[count].first = n;
                totals[count].blocks = 0;
                totals[count].bytes = 0;
                count++;
            }
            if (n->serial < totals[at].first->serial) totals[at].first = n;
            totals[at].blocks++;
            totals[at].bytes += (unsigned long long)n->size;
        }
    }
    // Not qsort: a freestanding runtime has none.
    for (int i = 1; i < count; i++) {
        AifPlaceTotal moved = totals[i];
        int at = i;
        for (; at > 0 && aif_place_before(&moved, &totals[at - 1]); at--) totals[at] = totals[at - 1];
        totals[at] = moved;
    }
    for (int i = 0; i < count; i++) {
        const AifLive* n = totals[i].first;
        fprintf(stderr, "aif-leak: %ld block(s), %llu bytes", totals[i].blocks, totals[i].bytes);
        if (n->placed == 0) fprintf(stderr, " made outside the program's own functions");
        for (int k = 0; k < n->placed; k++) {
            const char* file = n->place[k].where;
            int length = 0;
            while (file[length] && file[length] != '\t') length++;
            fprintf(stderr, "%s%.*s:%lld in %s", k ? ", from " : " made at ", length, file,
                    (long long)n->place[k].line, file[length] ? file + length + 1 : "?");
        }
        fputc('\n', stderr);
    }
    if (rest) fprintf(stderr, "aif-leak: %ld block(s) in other places\n", rest);
}

void aif_verify_report(void) {
    aif_ledger_enter();
    long leaked = 0;
    for (int i = 0; i < AIF_VERIFY_BUCKETS; i++) {
        for (AifLive* n = aif_live[i]; n; n = n->next) {
            // The serial is the allocation's order in the run, which is the only
            // handle a leak report can offer without debug info: "the 116th
            // object" is enough to find the site by counting sites.
            if (leaked < 20) {
                fprintf(stderr, "aif-verify: leaked #%ld (%lu bytes)\n",
                        n->serial, (unsigned long)n->size);
                aif_trace_print(n);
            }
            leaked++;
        }
    }
    if (leaked) aif_report_places();
    fprintf(stderr, "aif-verify: %ld allocated, %ld released, %ld leaked, %ld violation(s)\n",
            aif_allocs, aif_releases, leaked, aif_violations);
    fprintf(stderr,
            "aif-memory: %llu allocated bytes, %llu released bytes, %llu live bytes, %llu peak live bytes\n",
            aif_allocated_bytes, aif_released_bytes, aif_live_bytes, aif_peak_live_bytes);
    fprintf(stderr,
            "aif-memory-sizes: <=16:%llu <=32:%llu <=64:%llu <=128:%llu <=256:%llu <=512:%llu <=1024:%llu <=4096:%llu >4096:%llu\n",
            aif_size_buckets[0], aif_size_buckets[1], aif_size_buckets[2],
            aif_size_buckets[3], aif_size_buckets[4], aif_size_buckets[5],
            aif_size_buckets[6], aif_size_buckets[7], aif_size_buckets[8]);
    fprintf(stderr, "aif-arena: %ld object(s), %ld byte(s), %ld region(s) on reporting thread\n",
            arena_objects(), arena_bytes(), arena_regions());
    if (leaked || aif_violations) {
        fprintf(stderr, "aif-verify: FAILED -- an inferred fact did not hold at run time\n");
    }
    aif_ledger_leave();
}

// Armed by the first allocation *or* the first region entry. Once LAYOUT 7.1
// places arenas automatically, a program can run to completion without a single
// call through the seam -- every allocation served from a bump block -- and
// arming only there would print no report at all, which reads as "the seam was
// not redirected" rather than as "nothing needed accounting".
void aif_verify_arm(void) {
    aif_ledger_enter();
    if (!aif_report_armed) {
        aif_report_armed = 1;
        atexit(aif_verify_report);
    }
    aif_ledger_leave();
}

void* aif_verify_alloc(size_t size) {
    aif_verify_arm();
    void* p = malloc(size);
    if (!p) return NULL;

    AifLive* n = (AifLive*)malloc(sizeof(AifLive));
    aif_ledger_enter();
    aif_allocs++;
    aif_allocated_bytes += (unsigned long long)size;
    aif_live_bytes += (unsigned long long)size;
    if (aif_live_bytes > aif_peak_live_bytes) aif_peak_live_bytes = aif_live_bytes;
    int size_bucket = size <= 16 ? 0 : size <= 32 ? 1 : size <= 64 ? 2
                    : size <= 128 ? 3 : size <= 256 ? 4 : size <= 512 ? 5
                    : size <= 1024 ? 6 : size <= 4096 ? 7 : 8;
    aif_size_buckets[size_bucket]++;
    if (n) {
        n->p = p;
        n->size = size;
        n->serial = aif_allocs;
        n->depth = 0;
        n->placed = 0;
        for (AifFrame* f = aif_frames; f && n->placed < AIF_PLACE_DEPTH; f = f->caller) {
            n->place[n->placed].where = f->where;
            n->place[n->placed].line = f->line;
            n->placed++;
        }
#if defined(AIF_CAN_TRACE)
        if (aif_trace_enabled()) n->depth = backtrace(n->trace, AIF_TRACE_DEPTH);
#endif
        unsigned b = aif_live_hash(p);
        n->next = aif_live[b];
        aif_live[b] = n;
    }
    aif_ledger_leave();
    return p;
}

int aif_verify_is_live(const void* p) {
    int live = 0;
    aif_ledger_enter();
    for (AifLive* n = aif_live[aif_live_hash((void*)p)]; n; n = n->next) {
        if (n->p == p) { live = 1; break; }
    }
    aif_ledger_leave();
    return live;
}

size_t aif_verify_usable_size(void* p) {
    if (!p) return 0;
    size_t size = 0;
    aif_ledger_enter();
    unsigned b = aif_live_hash(p);
    for (AifLive* n = aif_live[b]; n; n = n->next) {
        if (n->p == p) { size = n->size; break; }
    }
    aif_ledger_leave();
    return size;
}

void* aif_verify_realloc(void* p, size_t size) {
    if (!p) return aif_verify_alloc(size);
    size_t old_size = aif_verify_usable_size(p);
    if (old_size == 0) {
        aif_ledger_enter();
        aif_violations++;
        aif_ledger_leave();
        fprintf(stderr, "aif-verify: realloc of a pointer that is not live (%p)\n", p);
        return NULL;
    }
    void* moved = aif_verify_alloc(size);
    if (!moved) return NULL;
    memcpy(moved, p, old_size < size ? old_size : size);
    aif_verify_release(p);
    return moved;
}

void aif_verify_release(void* p) {
    if (!p) return;

    aif_ledger_enter();
    unsigned b = aif_live_hash(p);
    AifLive** link = &aif_live[b];
    while (*link && (*link)->p != p) link = &(*link)->next;

    if (!*link) {
        // Either released twice, or never came from here. Both mean a fact was
        // wrong: the value was freed on a path the analysis did not account for.
        aif_violations++;
        aif_ledger_leave();
        fprintf(stderr, "aif-verify: release of a pointer that is not live (%p)\n", p);
        return;
    }

    AifLive* n = *link;
    *link = n->next;
    aif_releases++;
    aif_released_bytes += (unsigned long long)n->size;
    if (aif_live_bytes >= (unsigned long long)n->size) {
        aif_live_bytes -= (unsigned long long)n->size;
    } else {
        // A byte-accounting underflow is itself a ledger violation; clamp so the
        // diagnostic remains readable rather than wrapping to 2^64.
        aif_live_bytes = 0;
        aif_violations++;
    }
    aif_ledger_leave();

    // Outside the lock: the poison and the two frees touch only this unlinked
    // node and the block it names, which no other thread can reach now that it
    // is off the chain.
    size_t size = n->size;
    memset(p, AIF_VERIFY_POISON, size);
    tmp_free(n);
    aif_ledger_enter();
    aif_dead_hold(p, size);
    aif_ledger_leave();
}

// Growable list (List<T> for reference elements) — backs Prismio's List<T>.
// Stores pointer-sized elements.
// AIF Level 5 -- T3, non-atomic reference counting (SPEC 3, T3).
// The count lives in a **prefix header**: rc_alloc returns base + RC_HDR, and the
// count is the word immediately in front of the pointer the program holds. That
// choice is what keeps the seam a fourth allocator name and nothing else.
// COMPILER-AUDIT 3's table says T3 is only "partly" expressible because "the
// header word changes struct layout, which named_struct and every
// ir_struct_field_ptr index would have to account for" -- true of a header word
// inside the object, and avoided entirely by putting it in front. The struct type
// LLVM sees is unchanged and every field index still means what it meant.
// **The count starts at zero, not one**, and that is the whole design rather than
// an off-by-one. What is counted here is *holders that release*: a T3 value's escape
// is Caller or Global by definition of the tier, so aif_frees_at_scope_node can never
// admit its binding. A value nothing holds is released by nothing, and counting the
// creating expression would put every such value permanently at one. At zero it
// simply leaks, which is exactly what it did before this existed.
// A container retains as it stores and releases at its teardown. A struct releases a
// counted field with itself and **a store into the field takes no count**: at zero that
// release does nothing. Where a second holder reads the field codegen pins the value
// (rc_pin), because taking a count would make every unpaid release real.
// **An OPAQUE site is never refcounted.** The pointer came back from a function
// this compilation cannot see, so there is no header in front of it and reading
// one is reading whatever the allocator put there. That excludes all 37 of the
// compiler's own T3 sites, which is why the self-host exercises none of this.

#define RC_HDR 16       // >= sizeof(size_t), and keeps the payload 16-byte aligned

static size_t* rc_slot(void* p) {
    return &((size_t*)p)[-1];
}

// LAYOUT 6's hot/cold split, the T3 half.
//
// `rc_release` frees one block and cannot name the type -- a counted value's last
// holder is a container's teardown, which arrives holding a bare pointer. That is
// the one release path the generated `__aif_release_T` does not cover, and it is
// where a split would leak its cold block.
//
// **RC_HDR is 16 bytes with 8 in use, so the fix is already paid for.** The
// second word holds the *byte offset* of the link within the payload, stamped at
// construction exactly as `cyc_set_type` stamps a descriptor, and `rc_release`
// reads the cold pointer from there. No function pointer, no per-type table, and
// no extra call on the release path.
//
// Offset 0 means "not split", and it is sound rather than convenient: field 0 is
// pinned hot and placed first, so no hot record can carry its link at byte 0.
static size_t* rc_cold_slot(void* p) {
    return &((size_t*)p)[-2];
}

void* rc_alloc(size_t size) {
    unsigned char* base = (unsigned char*)rt_base_alloc(size + RC_HDR);
    if (!base) return 0;
    void* payload = base + RC_HDR;
    *rc_slot(payload) = 0;
    *rc_cold_slot(payload) = 0;
    return payload;
}

// Allocates the cold half of a split T3 object, links it, and records where the
// link is. Emitted by ir_alloc_rc immediately after rc_alloc, so the object is
// whole before any field initialiser runs.
//
// Through rt_base_alloc, like rc_alloc itself, so a verify build accounts for
// both halves in one ledger and rc_release's rt_free pairs with it.
void rc_attach_cold(void* p, size_t cold_size, size_t link_offset) {
    if (!p || link_offset == 0) return;
    void* cold = rt_base_alloc(cold_size);
    *(void**)((unsigned char*)p + link_offset) = cold;
    *rc_cold_slot(p) = link_offset;
}

void rc_retain(void* p) {
    if (p) (*rc_slot(p))++;
}

// AIF T4a (SPEC 3, REQUIREMENTS 15). The same count, touched atomically.
//
// **A separate entry point, chosen at compile time, and that is the whole
// design.** The obvious alternative is one `rc_release` that branches on a bit
// in the header -- and it puts a load and a branch on the path SPEC 11 item 10
// exists to keep clear. The point of inferring thread affinity at all is that
// the answer is known statically, so a value that never crosses a thread
// boundary should not pay even a predictable branch to find that out. The
// compiler picks the symbol; there is nothing to test at run time.
//
// Relaxed on the increment, acq_rel on the decrement, which is the standard
// pairing and not an optimisation: a retain only needs the count to be right,
// while the decrement that reaches zero must see every write any other thread
// made through its own reference before the free runs.
//
// Built from __atomic rather than <stdatomic.h> because the count is an
// ordinary `size_t` in a header this file shares with the non-atomic path --
// declaring it _Atomic would change rc_slot's type for both. The generic
// builtins are the supported way to do exactly that, and clang is the compiler
// on all three CI platforms.
#if defined(_MSC_VER) && !defined(__clang__)
#define PRISMIO_ATOMIC_INC(p) ((size_t)_InterlockedIncrement64((volatile __int64*)(p)))
#define PRISMIO_ATOMIC_DEC(p) ((size_t)_InterlockedDecrement64((volatile __int64*)(p)))
#define PRISMIO_ATOMIC_STORE(p, v) _InterlockedExchange64((volatile __int64*)(p), (__int64)(v))
#else
#define PRISMIO_ATOMIC_INC(p) __atomic_add_fetch((p), 1, __ATOMIC_RELAXED)
#define PRISMIO_ATOMIC_DEC(p) __atomic_sub_fetch((p), 1, __ATOMIC_ACQ_REL)
#define PRISMIO_ATOMIC_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#endif

void rc_retain_atomic(void* p) {
    if (p) PRISMIO_ATOMIC_INC(rc_slot(p));
}

// A value read out of a counted field into a second holder. Which holders pay is not
// tracked -- a field store takes no count and its struct's release gives one back -- so
// no finite count is safe: from here on no run of releases reaches zero, and the value
// is never freed.
#define RC_PINNED (SIZE_MAX / 2)

void rc_pin(void* p) {
    if (p) *rc_slot(p) = RC_PINNED;
}

void rc_pin_atomic(void* p) {
    if (p) PRISMIO_ATOMIC_STORE(rc_slot(p), RC_PINNED);
}

void rc_release_atomic(void* p) {
    if (!p) return;
    size_t* c = rc_slot(p);
    // The zero test is not a race the atomics have to cover. A count of zero
    // means nothing ever retained the value, so no second reference exists to
    // be decrementing concurrently -- the same reasoning rc_release relies on,
    // and the reason this reads the slot plainly first.
    if (*c == 0) return;
    if (PRISMIO_ATOMIC_DEC(c) == 0) {
        size_t off = *rc_cold_slot(p);
        if (off) rt_free(*(void**)((unsigned char*)p + off));
        rt_free((unsigned char*)p - RC_HDR);
    }
}

void rc_release(void* p) {
    if (!p) return;
    size_t* c = rc_slot(p);
    if (*c == 0) return;            // never retained: nothing holds it, nothing frees it
    if (--(*c) == 0) {
        // The cold block first: its pointer lives *inside* the payload, so reading
        // it after the base has gone is a use-after-free -- and in a verify build,
        // a read of poisoned bytes handed straight to the deallocator.
        size_t off = *rc_cold_slot(p);
        if (off) rt_free(*(void**)((unsigned char*)p + off));
        rt_free((unsigned char*)p - RC_HDR);
    }
}

// AIF T4b -- the cycle collector (CYCLES 3)
// Trial deletion (Bacon-Rajan), scoped to the T4b residue, traversing **only
// cyclic edges** (CYCLES 4). That restriction is the design's own contribution
// and it is available because the compiler owns the type graph: every edge of a
// value-level cycle connects two types in one SCC, so traversing only fields
// whose type is in the owner's SCC finds every cycle and never leaves the
// skeleton. A Node with two child pointers and six fields of strings and spans
// is walked through two edges, not eight, and the collector never descends into
// the string graph at all.
// **A T4b object is told what its cyclic children are.** `cyc_set_type` stamps a
// per-type function generated by codegen, for the same reason `list_set_elem_owner`
// exists: reading a header in front of a pointer to find out would be reading
// memory this compilation did not allocate.
// The count is container edges, exactly as at Level 5 -- a T4b value's escape is
// Caller or Global by the tier's definition, so no binding ever releases it.
// What T4b adds over T3 is the case Level 5 cannot handle: a decrement that does
// *not* reach zero is the only way a cycle can become garbage, so that is when a
// candidate root is buffered.

#define CYC_BLACK  0
#define CYC_GREY   1
#define CYC_WHITE  2
#define CYC_PURPLE 3

typedef void (*CycVisitor)(void*);

typedef struct {
    size_t rc;
    unsigned char colour;
    unsigned char buffered;
    void (*children)(void*, CycVisitor);
    void (*release)(void*);
} CycHeader;

// Rounded so the payload stays 16-byte aligned, like RC_HDR above.
#define CYC_HDR ((sizeof(CycHeader) + 15u) & ~(size_t)15u)

static CycHeader* cyc_hdr(void* p) {
    return (CycHeader*)((unsigned char*)p - CYC_HDR);
}

// CYCLES 6.1: collection is triggered by candidate-buffer occupancy, never by a
// timer -- a timer would make a program's pause profile a function of how fast
// the machine is, which is exactly the unpredictability SPEC's latency claim
// rejects. CYCLES 10 lists both of these as tuning constants needing
// measurement; they are the document's defaults and are not measured here.
#define CYC_THETA_BUFFER 4096
#define CYC_K_ROOTS      256

// Cycle headers and the candidate/work buffers form one graph algorithm state.
// T4a permits an object to cross a native task boundary, so protecting only the
// arrays would still race the header's count and colour.
//
// **The lock is not taken at all until the process has a second thread.** Every
// reference update on a cycle-managed object went through it, and a program that
// never calls `spawn` was paying an uncontended mutex per retain and per release
// to exclude threads that do not exist. `prismio_memory_threads_enabled` is the
// same flag the allocator already consults, and it is monotonic: it is set by
// `spawn` before the new thread runs, so a bypass decision cannot be invalidated
// by a thread that was already there.
//
// **`cyc_leave` re-reads the flag, and that is safe for one reason worth
// stating.** An unmatched unlock would need the flag to flip *between* an enter
// and its leave -- that is, a `spawn` inside a cycle-collector critical section.
// Those sections contain reference-count updates, the candidate buffers, and
// `cyc_free_object`, which calls a **compiler-generated** release function; a
// generated release drops fields and calls `rt_free`/`rc_release`/`list_release`
// and reaches no user code, so it cannot spawn. The flag is also monotonic, so
// the reverse flip does not exist.
//
// A thread-local depth counter latching the decision was written first and
// reverted: `PRISMIO_THREAD_LOCAL` is a call to the TLS resolver on this target,
// which costs more per reference update than the uncontended mutex it replaces.

#ifdef _WIN32
static INIT_ONCE cyc_lock_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION cyc_state_lock;
static BOOL CALLBACK cyc_lock_init(PINIT_ONCE once, PVOID param, PVOID* context) {
    (void)once; (void)param; (void)context;
    InitializeCriticalSection(&cyc_state_lock);
    return TRUE;
}
static void cyc_enter(void) {
    if (!prismio_memory_threads_are_enabled()) return;
    InitOnceExecuteOnce(&cyc_lock_once, cyc_lock_init, NULL, NULL);
    EnterCriticalSection(&cyc_state_lock);
}
static void cyc_leave(void) {
    if (!prismio_memory_threads_are_enabled()) return;
    LeaveCriticalSection(&cyc_state_lock);
}
#elif defined(PRISMIO_FREESTANDING)
static void cyc_enter(void) {}
static void cyc_leave(void) {}
#else
static pthread_once_t cyc_lock_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t cyc_state_lock;
static void cyc_lock_init(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&cyc_state_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}
static void cyc_enter(void) {
    if (!prismio_memory_threads_are_enabled()) return;
    pthread_once(&cyc_lock_once, cyc_lock_init);
    pthread_mutex_lock(&cyc_state_lock);
}
static void cyc_leave(void) {
    if (!prismio_memory_threads_are_enabled()) return;
    pthread_mutex_unlock(&cyc_state_lock);
}
#endif

static void** cyc_candidates;
static int cyc_cand_count, cyc_cand_cap;

// The traversal's child window. Recursion uses a slice of this rather than a
// local array, so a wide object does not put its whole fan-out on the C stack.
static void** cyc_walk;
static int cyc_walk_len, cyc_walk_cap;

// What the running collection found to be garbage, freed once its walk is over.
static void** cyc_dead;
static int cyc_dead_len, cyc_dead_cap;

// Set for the length of a collection. A generated release run by one can reach
// cyc_release, and a second collection started there would take over objects the
// first still holds.
static int cyc_collecting;

static long long cyc_allocated, cyc_collected, cyc_collections;

static void cyc_walk_push(void* p) {
    if (cyc_walk_len == cyc_walk_cap) {
        int grow = cyc_walk_cap ? cyc_walk_cap * 2 : 64;
        cyc_walk = (void**)tmp_realloc(cyc_walk, (size_t)grow * sizeof(void*));
        cyc_walk_cap = grow;
    }
    cyc_walk[cyc_walk_len++] = p;
}

static void cyc_dead_push(void* p) {
    if (cyc_dead_len == cyc_dead_cap) {
        int grow = cyc_dead_cap ? cyc_dead_cap * 2 : 64;
        cyc_dead = (void**)tmp_realloc(cyc_dead, (size_t)grow * sizeof(void*));
        cyc_dead_cap = grow;
    }
    cyc_dead[cyc_dead_len++] = p;
}

static void cyc_buffer(void* p) {
    if (cyc_cand_count == cyc_cand_cap) {
        int grow = cyc_cand_cap ? cyc_cand_cap * 2 : 256;
        cyc_candidates = (void**)tmp_realloc(cyc_candidates, (size_t)grow * sizeof(void*));
        cyc_cand_cap = grow;
    }
    cyc_candidates[cyc_cand_count++] = p;
}

static void cyc_free_object(void* p) {
    CycHeader* h = cyc_hdr(p);
    cyc_collected++;
    // The generated release reclaims the object's *non*-cyclic owned fields and
    // the storage. Struct-field ownership declines a cyclic field precisely so
    // that it is the collector, not a recursive release, that follows it.
    if (h->release) {
        h->release(p);
    } else {
        rt_free((unsigned char*)p - CYC_HDR);
    }
}

static void cyc_mark_grey(void* x) {
    CycHeader* h = cyc_hdr(x);
    if (h->colour == CYC_GREY) return;
    h->colour = CYC_GREY;
    if (!h->children) return;

    int base = cyc_walk_len;
    h->children(x, cyc_walk_push);
    int end = cyc_walk_len;
    for (int i = base; i < end; i++) {
        void* y = cyc_walk[i];
        if (!y) continue;
        // Trial deletion of an internal reference. What survives with a non-zero
        // count is what something outside the candidate subgraph still holds.
        CycHeader* yh = cyc_hdr(y);
        if (yh->rc > 0) yh->rc--;
        cyc_mark_grey(y);
    }
    cyc_walk_len = base;
}

static void cyc_scan_black(void* x) {
    CycHeader* h = cyc_hdr(x);
    h->colour = CYC_BLACK;
    if (!h->children) return;

    int base = cyc_walk_len;
    h->children(x, cyc_walk_push);
    int end = cyc_walk_len;
    for (int i = base; i < end; i++) {
        void* y = cyc_walk[i];
        if (!y) continue;
        cyc_hdr(y)->rc++;
        if (cyc_hdr(y)->colour != CYC_BLACK) cyc_scan_black(y);
    }
    cyc_walk_len = base;
}

static void cyc_scan(void* x) {
    CycHeader* h = cyc_hdr(x);
    if (h->colour != CYC_GREY) return;
    if (h->rc > 0) {
        cyc_scan_black(x);         // reachable from outside; the cycle is live
        return;
    }
    h->colour = CYC_WHITE;
    if (!h->children) return;

    int base = cyc_walk_len;
    h->children(x, cyc_walk_push);
    int end = cyc_walk_len;
    for (int i = base; i < end; i++) {
        if (cyc_walk[i]) cyc_scan(cyc_walk[i]);
    }
    cyc_walk_len = base;
}

// **Frees nothing, and that is the point.** White objects point at each other,
// so the walk comes back round a cycle to one it has already taken, and a later
// root is often one an earlier root reached. Both read its header, so no object
// may be freed until every root has been walked.
static void cyc_collect_white(void* x) {
    CycHeader* h = cyc_hdr(x);
    if (h->colour != CYC_WHITE || h->buffered) return;
    h->colour = CYC_BLACK;
    cyc_dead_push(x);
    if (!h->children) return;

    int base = cyc_walk_len;
    h->children(x, cyc_walk_push);
    int end = cyc_walk_len;
    for (int i = base; i < end; i++) {
        if (cyc_walk[i]) cyc_collect_white(cyc_walk[i]);
    }
    cyc_walk_len = base;
}

// CYCLES 6.2: at most K roots per collection, and the rest stay buffered.
// Bounding by roots rather than by traversal steps is what removes the need for
// an abort path in the common case -- the walk from K roots through cyclic edges
// only is bounded by the cyclic skeleton reachable from them.
static void cyc_collect(int all) {
    int take = all ? cyc_cand_count : (cyc_cand_count < CYC_K_ROOTS ? cyc_cand_count : CYC_K_ROOTS);
    if (take <= 0 || cyc_collecting) return;
    cyc_collecting = 1;
    cyc_collections++;

    void** roots = (void**)malloc((size_t)take * sizeof(void*));
    for (int i = 0; i < take; i++) roots[i] = cyc_candidates[i];
    for (int i = take; i < cyc_cand_count; i++) cyc_candidates[i - take] = cyc_candidates[i];
    cyc_cand_count -= take;

    // MarkRoots' other half. A root whose count reached zero while it waited is
    // garbage by itself -- nothing holds it, so no walk can reach it -- and
    // cyc_release deferred its free to here. Every root is still `buffered`
    // while this runs, so a release that drops another root leaves it to us.
    int live = 0;
    for (int i = 0; i < take; i++) {
        if (cyc_hdr(roots[i])->rc == 0) cyc_free_object(roots[i]);
        else roots[live++] = roots[i];
    }
    take = live;

    // Unbuffered before the walk, so CollectWhite is allowed to reclaim a root:
    // its own `buffered` flag is what would otherwise stop it.
    for (int i = 0; i < take; i++) cyc_hdr(roots[i])->buffered = 0;

    for (int i = 0; i < take; i++) cyc_mark_grey(roots[i]);
    for (int i = 0; i < take; i++) cyc_scan(roots[i]);
    for (int i = 0; i < take; i++) cyc_collect_white(roots[i]);
    tmp_free(roots);

    for (int i = 0; i < cyc_dead_len; i++) cyc_free_object(cyc_dead[i]);
    cyc_dead_len = 0;
    cyc_collecting = 0;
}

// A final pass at exit, which is CYCLES 6.1's "explicit request". Without it a
// short program never reaches Theta_buffer and the collector never runs, so a
// fixture could not tell an implemented collector from an absent one.
static int cyc_exit_registered;

static void cyc_final(void) {
    cyc_enter();
    while (cyc_cand_count > 0) cyc_collect(1);
    tmp_free(cyc_candidates);
    tmp_free(cyc_walk);
    tmp_free(cyc_dead);
    cyc_candidates = NULL;
    cyc_walk = NULL;
    cyc_dead = NULL;
    cyc_cand_count = cyc_cand_cap = 0;
    cyc_walk_len = cyc_walk_cap = 0;
    cyc_dead_len = cyc_dead_cap = 0;
    cyc_leave();
}

void* cyc_alloc(size_t size) {
    cyc_enter();
    if (!cyc_exit_registered) {
        cyc_exit_registered = 1;
        atexit(cyc_final);
    }
    cyc_leave();
    unsigned char* base = (unsigned char*)rt_base_alloc(size + CYC_HDR);
    if (!base) return 0;
    void* payload = base + CYC_HDR;
    CycHeader* h = cyc_hdr(payload);
    h->rc = 0;
    h->colour = CYC_BLACK;
    h->buffered = 0;
    h->children = 0;
    h->release = 0;
    cyc_enter();
    cyc_allocated++;
    cyc_leave();
    return payload;
}

void cyc_set_type(void* p, void (*children)(void*, CycVisitor), void (*release)(void*)) {
    if (!p) return;
    cyc_enter();
    CycHeader* h = cyc_hdr(p);
    h->children = children;
    h->release = release;
    cyc_leave();
}

PRISMIO_NOINLINE void cyc_retain(void* p) {
    if (!p) return;
    cyc_enter();
    cyc_hdr(p)->rc++;
    cyc_leave();
}

PRISMIO_NOINLINE void cyc_release(void* p) {
    if (!p) return;
    cyc_enter();
    CycHeader* h = cyc_hdr(p);
    if (h->rc == 0) {
        cyc_leave();
        return;                     // never retained: nothing holds it, nothing frees it
    }
    if (--h->rc == 0) {
        // Bacon-Rajan's Release: a buffered object is left for the collection
        // that takes it from the buffer, because that collection reads every
        // root's header. Freed here, it was freed again by cyc_collect_white --
        // reached once a local value could be T4b: two lists sharing a recursive
        // enum, the first teardown buffering it and the second reaching zero.
        if (h->buffered) {
            h->colour = CYC_BLACK;
            cyc_leave();
            return;
        }
        cyc_free_object(p);
        cyc_leave();
        return;
    }
    // CYCLES 3.2. A count that dropped without reaching zero is the only way a
    // cycle can become garbage, so this is the one place a candidate is born.
    if (!h->buffered) {
        h->colour = CYC_PURPLE;
        h->buffered = 1;
        cyc_buffer(p);
        if (cyc_cand_count >= CYC_THETA_BUFFER) cyc_collect(0);
    }
    cyc_leave();
}

// CYCLES 6.1's third trigger, "or on explicit request". Exposed because the
// other two -- buffer occupancy and allocation failure -- are both unreachable
// in a fixture small enough to reason about, and a collector that only ever runs
// at exit cannot be shown to restore counts on a *live* cycle.
void cyc_collect_now(void) {
    cyc_enter();
    cyc_collect(1);
    cyc_leave();
}

long long cyc_objects(void) {
    cyc_enter();
    long long n = cyc_allocated;
    cyc_leave();
    return n;
}
long long cyc_reclaimed(void) {
    cyc_enter();
    long long n = cyc_collected;
    cyc_leave();
    return n;
}
long long cyc_collections_run(void) {
    cyc_enter();
    long long n = cyc_collections;
    cyc_leave();
    return n;
}

// AIF item 3. `elem_own` is what the container was told about its elements at
// construction, and being told is the only way it can know: the elements are
// plain pointers, and reading a header in front of one to find out would be
// reading memory this program may not have allocated.
//
// Set once, by codegen, from aif_elem_owner_at_node -- which answers NONE unless
// every element site agrees, so a list that reaches here with a mode is a list
// whose elements are uniformly reclaimable.
// **These eight values are one wire protocol with three definitions, and nothing
// but this comment holds them together.** Codegen emits the mode from
// `AIF_ELEM_*` in src/ir/context.psm; the analysis answers with `AIF_ELEM_*` in
// src/aifcore/; the runtime compares against these. A variant inserted in one
// list and not the others does not fail to build -- it releases elements with
// the wrong deallocator, which is a violation rather than a leak.
//
// They were `XEFY_ELEM_*` here until 2026-08-23, named after Xefy, the framework
// this language is being built to carry (docs/aif/implementation/TARGET.md). That is
// backwards -- the list belongs to Prismio, not to a consumer of it -- and the
// odd prefix was also what made the drift invisible: a grep for
// `AIF_ELEM_CYCLE` found two of the three sites. `run_elem_mode_agreement_test`
// in tests/test_runner.py now checks all three.
#define AIF_ELEM_NONE   0
#define AIF_ELEM_OBJECT 1
#define AIF_ELEM_LIST   2
#define AIF_ELEM_RC     3   // Level 5: a decrement, and the last holder frees
#define AIF_ELEM_TYPED  4   // struct-field ownership: the element type's own release
#define AIF_ELEM_CYCLE  5   // T4b: a decrement, and a non-zero result is a candidate root
// REQUIREMENTS 15. The two above, one tier up: T4a is a count two threads can
// touch, so the same decrement has to be atomic. Two constants rather than one
// plus a flag, because SPEC 3 requires an implementation to "distinguish the
// sub-classes" and specifically forbids charging collector participation to a
// T4a value that is provably acyclic -- which is exactly the difference here.
#define AIF_ELEM_RC_ATOMIC    6
#define AIF_ELEM_CYCLE_ATOMIC 7
// Codegen's refinement of OBJECT for a `List<String>`, whose elements are the
// 16-byte pairs themselves rather than pointers: teardown frees each owned long
// form's block, and nothing for an inline pair. The analysis never answers it --
// it answers OBJECT, and codegen, which knows the element is a String, stamps
// this instead. A boxed list stamped with it releases exactly as OBJECT does.
#define AIF_ELEM_STRING       8

typedef struct {
    void** data;
    int len;
    int cap;
    int elem_own;
    // Struct-field ownership. Under AIF_ELEM_TYPED the release differs per
    // element *type*, and an int cannot name a type -- so the container is told
    // the function. Same rule as elem_own, one step less abstract: the container
    // is told what to do because it has no way to ask.
    void (*elem_release)(void*);
    // SPEC 5.2.1.1. The arena this list came from, 1-based, or 0 for the heap.
    //
    // A list is two allocations and one of them is *rewritten* long after the
    // site that made it: list_push doubles the element block and frees the old
    // one. That is the whole of the `is_list` clause the placement gate used to
    // reject an arena-served list with -- and the reason it can be lifted for a
    // bracketed extent is that the answer is recorded here rather than guessed
    // at from the arena depth that happens to be current. Without it, a list
    // whose handle is a bump pointer would hand its old element block to free().
    int arena;
    // M4.2. Bytes per element when the elements are stored **inline** -- `data`
    // holds the element bodies rather than pointers to them -- and 0 when they
    // are boxed, which is every list this is not stamped on.
    //
    // Stamped from the element type, and only for a type the compiler calls
    // *flat*: no pointer anywhere inside it, and not split hot/cold. Both halves
    // are the frontend's to decide (ir_struct_is_flat), because both are
    // properties of the layout it chose.
    //
    // **The three hot ops above do not branch on it.** `list_get`, `list_push`
    // and `list_set` are byte-for-byte what they were, and the inline mode has
    // its own entry points that codegen calls instead -- because the element
    // type is a static fact at every call site, so the branch belongs at compile
    // time. A first version put the branch in `list_get` and `list_push`
    // themselves and cost **1.159x on the corpus with no list inline at all**:
    // one extra load and predictable branch, in the two functions the corpus
    // spends most of its time in. That measurement is the reason this file has
    // two families of entry points instead of one.
    //
    // It also fits in the padding after `arena`, so the header is the same 40
    // bytes it was.
    int elem_size;
    // Elements removed while something may still view them, released with the
    // list rather than at the removal -- see `list_discard_slot`. Appended so the
    // prefix codegen reads (`rt_list_header_type` in llvm-api-backend.c) does
    // not move, and on plain malloc because nothing but `list_release` frees it.
    void** grave;
    int grave_len;
    int grave_cap;
    // 1 when `data` points into the same allocation as this header, which
    // list_new_cap makes for a small heap list of known capacity: the header and the
    // first element block are one malloc instead of two, which is one fewer block to
    // allocate, free and miss the cache on for every `Vec` a program builds in a loop.
    // The first growth moves the elements to a block of their own and clears it, so
    // nothing but the owner of that moment may free or resize `data` while it is set.
    // Appended after `grave_cap`, past the prefix codegen reads.
    int fused;
    // Owners beyond the first: a variable that keeps a view of an element past this
    // Vec's scope. Each list_release gives one back before it frees anything.
    int held;
} RtList;

#ifndef PRISMIO_FREESTANDING
// A Ref uses an individually owned list-shaped lease so it follows the same
// drop convention in locals, closure captures and struct fields. Only these
// entry points can create a lease. Its data points to the shared scalar, never
// to a list buffer.
enum { RT_LIST_REF_LEASE = 2 };

typedef struct {
    uint64_t count;
    uint64_t bits;
} RtRefBits;

static RtList* ref_lease(RtRefBits* state) {
    RtList* lease = (RtList*)rt_base_alloc(sizeof(RtList));
    if (!lease) abort();
    memset(lease, 0, sizeof(*lease));
    lease->fused = RT_LIST_REF_LEASE;
    lease->data = (void**)state;
    return lease;
}

static RtRefBits* ref_state(void* handle) {
    RtList* lease = (RtList*)handle;
    if (!lease || lease->fused != RT_LIST_REF_LEASE) abort();
    return (RtRefBits*)lease->data;
}

void* prismio_ref_new(uint64_t bits) {
    RtRefBits* state = (RtRefBits*)rt_base_alloc(sizeof(RtRefBits));
    if (!state) abort();
    state->count = 1;
    state->bits = bits;
    return ref_lease(state);
}

void* prismio_ref_share(void* handle) {
    RtRefBits* state = ref_state(handle);
    PRISMIO_ATOMIC_INC(&state->count);
    return ref_lease(state);
}

uint64_t prismio_ref_get(void* handle) {
    RtRefBits* state = ref_state(handle);
#ifdef _MSC_VER
    return (uint64_t)_InterlockedCompareExchange64((volatile __int64*)&state->bits, 0, 0);
#else
    return __atomic_load_n(&state->bits, __ATOMIC_SEQ_CST);
#endif
}

uint64_t prismio_ref_exchange(void* handle, uint64_t bits) {
    RtRefBits* state = ref_state(handle);
#ifdef _MSC_VER
    return (uint64_t)_InterlockedExchange64((volatile __int64*)&state->bits, (__int64)bits);
#else
    return __atomic_exchange_n(&state->bits, bits, __ATOMIC_SEQ_CST);
#endif
}

#endif  // PRISMIO_FREESTANDING

// The room a fused list's elements start at: the header rounded up so any element
// type is aligned, and so the pool's 16-byte grain sees one block, not two.
#define RT_LIST_FUSED_HDR ((sizeof(RtList) + 15) & ~(size_t)15)
// A bigger first block is not worth tying to its header: growing it copies the lot
// to a block of its own.
#define RT_LIST_FUSED_MAX 256

// Frees `l`'s element block unless it is the header's own or an arena's.
static void list_free_data(RtList* l) {
    if (l->data && !l->arena && !l->fused) rt_free(l->data);
}


static void* list_new_cap(int cap, int elem_size) {
    size_t first = cap > 0 ? (size_t)cap * (elem_size > 0 ? (size_t)elem_size : sizeof(void*)) : 0;
    if (first > 0 && first <= RT_LIST_FUSED_MAX && rt_arena_slot() == 0
            && *rt_arena_hint_state() <= 0) {
        RtList* f = (RtList*)rt_base_alloc(RT_LIST_FUSED_HDR + first);
        f->len = 0;
        f->cap = cap;
        f->elem_own = AIF_ELEM_NONE;
        f->elem_release = 0;
        f->arena = 0;
        f->elem_size = elem_size;
        f->grave = NULL;
        f->grave_len = 0;
        f->grave_cap = 0;
        f->fused = 1;
        f->held = 0;
        f->data = (void**)((unsigned char*)f + RT_LIST_FUSED_HDR);
        return f;
    }
    RtList* l = (RtList*)rt_alloc(sizeof(RtList));
    l->len = 0;
    l->cap = cap;
    l->elem_own = AIF_ELEM_NONE;
    l->elem_release = 0;
    l->arena = rt_arena_slot();
    l->elem_size = elem_size;
    l->grave = NULL;
    l->grave_len = 0;
    l->grave_cap = 0;
    l->fused = 0;
    l->held = 0;
    size_t stride = elem_size > 0 ? (size_t)elem_size : sizeof(void*);
    size_t bytes = cap > 0 ? (size_t)cap * stride : 0;
    l->data = bytes > 0 ? (void**)rt_alloc(bytes) : NULL;
    return l;
}

// **Nothing is allocated until the first push, which is Rust's `RawVec::NEW`.**
// `list_new()` used to hand back a four-pointer block, and for the inline
// representation that block is the wrong width -- `list_set_elem_inline` freed it
// and allocated a body block in its place on the very first push. So an inline
// list cost a malloc and a free that were pure waste, plus a third allocation
// that did the real work.
//
// g2 builds one such list per frame for 20000 frames, which is 60000 allocator
// operations Rust does not perform: `Vec::new` is capacity 0 and a dangling
// pointer, and only `push` allocates. The growth functions below start at 4 when
// they find capacity 0, so the sequence a list actually sees is unchanged from
// its first push onwards.
__attribute__((malloc)) void* list_new(void) { return list_new_cap(0, 0); }

// A statically typed flat list receives its representation at construction.
// `elem_size` is consequently immutable for the entire allocation lifetime,
// which is both a simpler ABI and the exact contract LLVM's invariant-load
// metadata requires. An untyped list stays boxed; it is never changed into a
// different representation after an observer can acquire the handle.
__attribute__((malloc)) void* list_new_inline(int elem_size) {
    return list_new_cap(0, elem_size);
}

// Vec::with_capacity. A hint about size, not a bound: the list still grows by
// doubling past `n`, so a wrong hint costs memory or a realloc and never
// correctness. That is what keeps it outside SPEC 5's annotation budget -- it is
// a library call whose argument is a value, not a fact the analysis has to trust.
//
// Worth 0.926x on g2 (aif/evidence/xlang/prismio/g2.psm, 9 interleaved runs),
// where `cull` builds a fresh ~501-element list every frame for 20 000 frames and
// paid seven reallocations and 508 pointer copies each time. Measured before this
// was written, by raising the default capacity to 512 and timing the frame loop --
// which is the upper bound this API can reach, since it removes exactly the same
// reallocations.
//
// A non-positive hint is clamped rather than rejected: `list_new_with_capacity(0)`
// is the natural thing to write when the count is computed and comes out empty,
// and a zero-length data block would make the first push read cap 0 and double it
// to 0 forever.
__attribute__((malloc)) void* list_new_with_capacity(int n) {
    return list_new_cap(n > 0 ? n : 4, 0);
}

__attribute__((malloc)) void* list_new_with_capacity_inline(int n, int elem_size) {
    return list_new_cap(n > 0 ? n : 4, elem_size);
}

// `Vec<T>.filled(n, value)` for a scalar `T`: one allocation of exactly `n`
// elements and one pass over it, which is C++'s `std::vector<T>(n, value)` and
// Rust's `vec![value; n]`. Written as `withCapacity` and a push loop it was a
// length store per element and, before the range `for` had a push guard, a call.
//
// A zero or single-byte pattern is `memset`. The wider widths are one typed loop
// each, so the store has a constant width and LLVM vectorises it; a loop over
// `scalar_store` would test the width per element. `bits` carries the element
// the way the other inline scalar entry points take it -- widened, and for a
// Float the bit pattern rather than the value.
//
// A negative count is an error rather than an empty Vec. Unlike a capacity it is
// not a hint: `filled(-1, x)` asks for a length no Vec can have, and the program
// that computed it has a bug worth hearing about.
__attribute__((malloc)) void* list_new_filled_inline(int n, unsigned long long bits,
                                                     int elem_size) {
    if (n < 0) {
        fprintf(stderr, "runtime error: Vec.filled count must not be negative, found %d\n", n);
        exit(1);
    }
    RtList* l = (RtList*)list_new_cap(n > 0 ? n : 4, elem_size);
    size_t count = (size_t)n;
    if (bits == 0 || elem_size == 1) {
        memset(l->data, (int)(unsigned char)bits, count * (size_t)elem_size);
    } else if (elem_size == 2) {
        unsigned short* data = (unsigned short*)l->data;
        for (size_t i = 0; i < count; i++) data[i] = (unsigned short)bits;
    } else if (elem_size == 4) {
        unsigned int* data = (unsigned int*)l->data;
        for (size_t i = 0; i < count; i++) data[i] = (unsigned int)bits;
    } else {
        unsigned long long* data = (unsigned long long*)l->data;
        for (size_t i = 0; i < count; i++) data[i] = bits;
    }
    l->len = n;
    return l;
}

void cyc_release(void* p);
void rc_release_atomic(void* p);

void cyc_release_counted_atomic(void* p) {
    rc_release_atomic(p);
    cyc_release(p);
}

// A cycle-managed list is handed its release here, not by a branch in `list_release_element`, so
// that only a program that has one links the collector: every list's teardown reaches that branch,
// a `Vec<U8>`'s too. Codegen passes `mode` as a constant and this is inlined, so the others fold away.
void list_set_elem_owner(void* lp, int mode) {
    if (!lp) return;
    RtList* l = (RtList*)lp;
    l->elem_own = mode;
    if (mode == AIF_ELEM_CYCLE)        l->elem_release = cyc_release;
    if (mode == AIF_ELEM_CYCLE_ATOMIC) l->elem_release = cyc_release_counted_atomic;
}

void list_set_elem_releaser(void* lp, void (*fn)(void*)) {
    if (lp) ((RtList*)lp)->elem_release = fn;
}

// M4.2 -- inline element storage
// A `List<T>` whose T is *flat* (SPEC 8.2's unboxed layout: no pointer anywhere
// inside the type, and not split hot/cold) stores element **bodies** in the list
// rather than pointers to separately allocated ones. What that removes is an
// allocation per element and a pointer chase per access -- the pair
// ARCHITECTURE-DIRECTION measured, where Prismio's boxed layout mutated in place
// ran at 0.86x of an inline Vec: indirection was never the cost, the allocations
// were.
// **Everything here is a separate entry point.** The element type is a static
// fact at every call site, so codegen picks the family and the boxed ops keep
// the code they had. See the note on `elem_size` for the 1.159x that established
// this shape.
// Four facts hold the mode together, and each is load-bearing:
//  1. **A push builds in place where it can.** `list_push(l, T { ... })` lowers
//     to `list_push_slot` plus the literal's field stores, so the common push
//     allocates nothing and copies nothing. Five of the six corpus programs push
//     exactly that shape.
//  2. **A push that cannot build in place releases its source**, with the
//     container's own disposition: the bytes are copied out and the producer's
//     block is reclaimed exactly as `list_release` would have reclaimed it at
//     teardown. One owner, still the container; only the timing moved. Sound
//     because `list_push` is a move (semaConsumeOperand), so nothing may read
//     the source afterwards.
//  3. **Flat implies nothing to release per element.** No pointer inside T means
//     no owned field inside T, so an inline element's death is the block's and
//     teardown has no per-element work at all.
//  4. **Every entry point falls back to the boxed path when the list is not
//     inline.** Codegen decides per element *type* at construction, so a boxed
//     list stays boxed instead of ever writing a body where a pointer belongs.

void list_push(void* lp, void* value);
void list_set(void* lp, int index, void* value);
void list_release(void* lp);
void rc_release(void* p);
void cyc_release(void* p);
void rc_release_atomic(void* p);

// There was a run-time opt-out here, `PRISMIO_INLINE_ELEMS=0`, which ran every
// list boxed. It was removed on 2026-09-25: the representation it switched was
// one the compiler had already built the element disposition and the arena
// placement around, so four tests leaked under it
// (aif/evidence/RESULTS-inline-elems-gate.md). `elem_size == stride` is the
// fallback that answers a fact about the program.

// An element body is a handful of words, and its size is a constant at every
// site that matters -- but it reaches the runtime as a variable, so `memcpy`
// here would be a libc call with a dynamic length. This is what a constant-size
// memcpy would have become.
static void list_copy_elem(void* dst, const void* src, size_t size) {
    // The scalar widths, first and by value. Both ladders below step by 8 or 4
    // bytes and a 1- or 2-byte element matched neither, so `List<Bool>` reached
    // `memcpy` -- a call per element to move one byte, which is most of what an
    // inline `List<Bool>` was paying over the pointer slot it replaced.
    if (size == 1) { *(unsigned char*)dst = *(const unsigned char*)src; return; }
    if (size == 2) {
        *(unsigned short*)dst = *(const unsigned short*)src;
        return;
    }
    if ((size & 7) == 0) {
        unsigned long long* d = (unsigned long long*)dst;
        const unsigned long long* s = (const unsigned long long*)src;
        for (size_t i = 0, n = size >> 3; i < n; i++) d[i] = s[i];
        return;
    }
    if ((size & 3) == 0) {
        unsigned int* d = (unsigned int*)dst;
        const unsigned int* s = (const unsigned int*)src;
        for (size_t i = 0, n = size >> 2; i < n; i++) d[i] = s[i];
        return;
    }
    memcpy(dst, src, size);
}

// A previous compiler generation stamped typed lists after construction. Keep
// that transition only in a compiler built by the bootstrap scripts: its own IR
// may have been emitted by the preceding generation. Packaged runtime bitcode
// never contains this symbol, so every user program observes the immutable
// constructor ABI above.
#ifdef PRISMIO_BOOTSTRAP_COMPAT
void list_set_elem_inline(void* lp, int elem_size) {
    if (!lp || elem_size <= 0) return;
    RtList* l = (RtList*)lp;
    if (l->elem_size || l->len) return;
    // **A counted element cannot be inline.** A reference count lives in a
    // header in front of the object, and an inline body has no header and no
    // identity of its own -- so `rc_retain` on a push and `rc_release` on a
    // teardown would both be operating on the middle of the element block. The
    // container is told its disposition before its first push
    // (`list_set_elem_owner`), which is what makes this the one place both the
    // stamp codegen emits and the lazy stamp below can be gated.
    //
    // test_48 is the fixture: an `Item` shared between two containers is T3, and
    // pushing `list_get(a, 0)` into `b` released an interior pointer.
    if (l->elem_own == AIF_ELEM_RC || l->elem_own == AIF_ELEM_CYCLE
        || l->elem_own == AIF_ELEM_RC_ATOMIC || l->elem_own == AIF_ELEM_CYCLE_ATOMIC) {
        return;
    }
    l->elem_size = elem_size;
    // The pointer block is the wrong width for bodies, so it is replaced rather
    // than reused, once, at a point where the list is empty. Since `list_new`
    // stopped making one eagerly this is usually nothing at all: an unallocated
    // list is stamped and the first push allocates a body block directly, which
    // is the whole saving.
    if (!l->data) return;
    if (l->cap > 0 && elem_size == (int)sizeof(void*)) return;
    list_free_data(l);
    l->fused = 0;
    size_t bytes = (size_t)l->cap * (size_t)elem_size;
    l->data = (void**)(l->arena ? arena_alloc_at(l->arena, bytes) : rt_alloc(bytes));
}
#endif

// Storage is one contiguous block that **doubles like the boxed one does**, so a
// sequential walk is a sequential walk and LLVM sees a constant stride.
//
// The consequence is the one SPEC 8.4 is about: growth moves the block, so the
// address of an element is not stable across a push. Nothing in the language
// hands that address out today -- `list_get` on an inline list is resolved at
// each access from the list handle, which is exactly the (handle, index) view
// SPEC 8.4 requires and not an interior pointer the program may keep. A chunked
// layout that *did* keep addresses stable was measured first, and cost 1.14x
// against this one on the corpus: two dependent loads and a count-leading-zeros
// per access, against a load and a multiply-add.
// A heap list grows by `realloc`, not by allocate, copy, free. The allocator can
// extend a block in place, and a large one it moves by remapping pages rather
// than copying them (macOS's large zone, glibc's `mremap`). In a C model of
// `vector_growth`'s loop -- 4M i32 pushes from empty, one shot per process,
// minimum of nine -- allocate-copy-free read 10.8 ms (median 12.0) and `realloc`
// 9.93 (median 9.95), against 9.74 for a block reserved at its final size.
//
// Only a heap list, and only while no arena hint is active: an arena block is
// not the allocator's to resize, and under a hint `rt_alloc` would have served
// the block from the arena, which `realloc` cannot. `rt_base_realloc` is the
// ledger's own under `--verify`, so the pairing it checks is unchanged.
static int list_grows_by_realloc(RtList* l) {
    return !l->arena && *rt_arena_hint_state() <= 0;
}

// The cold half of the inline push path, outlined for the curated module just
// as `list_push_grow` is for boxed lists. A curated caller is copied into the
// program module, so anything it still calls must have external linkage in the
// separately linked runtime object. Keeping arena allocation and block copying
// here also keeps that uncommon work out of the inliner's hot-path budget.
PRISMIO_NOINLINE void list_inline_grow(void* lp) {
    RtList* l = (RtList*)lp;
    int nc = l->cap ? l->cap * 2 : 4;
    size_t bytes = (size_t)nc * (size_t)l->elem_size;
    if (list_grows_by_realloc(l) && !l->fused) {
        l->data = (void**)rt_base_realloc(l->data, bytes);
        l->cap = nc;
        return;
    }
    unsigned char* nd = l->arena ? (unsigned char*)arena_alloc_at(l->arena, bytes)
                                 : (unsigned char*)rt_alloc(bytes);
    if (l->data) list_copy_elem(nd, l->data, (size_t)l->len * (size_t)l->elem_size);
    list_free_data(l);
    l->fused = 0;
    l->data = (void**)nd;
    l->cap = nc;
}

// The disposition this list's teardown applies to one element it owns: a boxed
// element, or -- under AIF_ELEM_STRING -- a String pair's long-form block, which
// a boxed list releases exactly as OBJECT does. One definition, because teardown,
// a push that copied its source out, and removal all have to agree on it.
//
// SPEC 3's "a value meeting both conditions pays both", and the order in the
// atomic cycle case is forced: cyc_release is what buffers a candidate root, so
// it has to see the count *after* this thread's decrement.
static void list_release_element(RtList* l, void* e) {
    if (l->elem_own == AIF_ELEM_LIST)              list_release(e);
    else if (l->elem_own == AIF_ELEM_RC)           rc_release(e);
    else if (l->elem_own == AIF_ELEM_RC_ATOMIC)    rc_release_atomic(e);
    else if (l->elem_own == AIF_ELEM_CYCLE
             || l->elem_own == AIF_ELEM_CYCLE_ATOMIC) l->elem_release(e);
    else if (l->elem_own == AIF_ELEM_TYPED) {
        // Struct-field ownership. The element owns fields of its own, so
        // rt_free(e) here would reclaim the object and leak everything hanging
        // off it -- which is exactly what g3_scene_graph did with 1365 Nodes and
        // three owned fields each.
        if (l->elem_release) l->elem_release(e);
    }
    else                                            rt_free(e);
}

// Fact 2. The disposition `list_release` would have applied to this element at
// teardown, applied now that its bytes have been copied out of it.
//
// The arena guard is `list_release`'s, for its reason: a region reclaims in bulk
// and every pointer inside one is interior to a chunk.
//
// **An address inside this list's own block is not an allocation either.** An
// inline element's `list_get` answers one, so `list_set(xs, i, list_get(xs, j))`
// hands this function the address it has just copied from, and releasing it
// freed an interior pointer -- which is how `sortBy` on a list of flat structs
// aborted in `free`. Nothing was allocated for that source, so there is nothing
// to release.
static void list_release_source(RtList* l, void* e) {
    if (!e || l->arena) return;
    if (l->elem_own == AIF_ELEM_NONE) return;
    uintptr_t at = (uintptr_t)e;
    uintptr_t base = (uintptr_t)l->data;
    if (l->elem_size && at >= base
            && at < base + (uintptr_t)l->cap * (uintptr_t)l->elem_size) {
        return;
    }
    list_release_element(l, e);
}

// Fact 1. The address of a freshly reserved element, so a pushed struct literal
// is built in the list instead of built somewhere and copied in. Codegen emits
// the literal's field stores against what this returns.
//
// The size is a defensive representation check. A list constructed boxed --
// because its element type was unknown or the inline-storage knob was off --
// stays boxed. A body written into a pointer slot would be silent corruption,
// so allocate a box for that case.
//
// Outlined and exported for the same reason `list_push_grow` and
// `list_inline_grow` are: `rt_alloc` reaches `rt_arena_hint`, `arena_depth` and
// `arena_alloc_slot`, all `static` here, and a curated body that referenced one
// would link against symbols the runtime object does not export. Keeping the
// allocator on this side is what lets `list_push_slot` be curated at all.
//
// `PRISMIO_NOINLINE` is load-bearing, not a hint. Two calls is under clang's own
// threshold, so -O2 folded this straight back into `list_push_slot` before the
// curation pass ever saw it -- the outlining was invisible in the emitted IR and
// the closure violation came back with it. `list_push_grow` and
// `list_inline_grow` survive on size alone; this one is too small to.
PRISMIO_NOINLINE void* list_push_slot_boxed(void* lp, int elem_size) {
    void* box = rt_alloc((size_t)(elem_size > 0 ? elem_size : 1));
    list_push(lp, box);
    return box;
}

void* list_push_slot(void* lp, int elem_size) {
    RtList* l = (RtList*)lp;
    if (!l->elem_size) {
        return list_push_slot_boxed(lp, elem_size);
    }
    if (l->len >= l->cap) list_inline_grow(l);
    void* slot = (unsigned char*)l->data + (size_t)l->len * (size_t)l->elem_size;
    l->len = l->len + 1;
    return slot;
}

// The push a value that already exists takes: g1's `list_push(ps,
// spawn_particle(f))` is the shape, where the producer is a call and there is no
// literal to redirect.
void list_push_inline(void* lp, void* value, int elem_size) {
    RtList* l = (RtList*)lp;
    if (!l->elem_size) {
        list_push(lp, value);
        return;
    }
    if (l->len >= l->cap) {
        // `v.push(v[0])`: the source may be a row of the block about to move, so it
        // is found again by its offset once the block has.
        uintptr_t at = (uintptr_t)value;
        uintptr_t base = (uintptr_t)l->data;
        size_t offset = (size_t)(at - base);
        int own = at >= base && offset < (size_t)l->cap * (size_t)l->elem_size;
        list_inline_grow(l);
        if (own) value = (unsigned char*)l->data + offset;
    }
    list_copy_elem((unsigned char*)l->data + (size_t)l->len * (size_t)l->elem_size,
                   value, (size_t)l->elem_size);
    l->len = l->len + 1;
    list_release_source(l, value);
}

// The scalar half of the inline write path, taking the value **by value**.
//
// `list_set_inline` and `list_push_inline` copy from an address, which suits a
// struct -- it already is one. A scalar is in a register, so reaching them meant
// codegen spilling it to a stack slot for the callee to load back. That round
// trip is not free: it measured **1.76x** against the pointer slot it replaced
// on a 20M-element write loop, because the spill stops LLVM doing to this loop
// what it does to the boxed one.
//
// **Stored by width rather than by memcpy, which is what keeps it endian-safe.**
// Copying `size` bytes off the front of `bits` would be little-endian-only; a
// cast and an assignment moves the *value*, so the compiler writes whatever byte
// order the target uses. A `double` arrives here bitcast to its 64-bit pattern
// and comes back out the same way, which is a move rather than a conversion.
static void scalar_store(void* dst, unsigned long long v, int size) {
    if (size == 1)      { *(unsigned char*)dst      = (unsigned char)v; }
    else if (size == 2) { *(unsigned short*)dst     = (unsigned short)v; }
    else if (size == 4) { *(unsigned int*)dst       = (unsigned int)v; }
    else                { *(unsigned long long*)dst = v; }
}

// An index outside a Vec stops the program, as `remove` and `insert` always did and as a Slice
// does. It used to read 0 and drop a write, which turned an off-by-one into a wrong answer
// rather than an error (docs/MEMORY_SAFETY_PLAN.md §2). Out of line and exported: the
// accessors that call it are curated into the program, and a curated body may name neither
// a string constant nor a local symbol (run_curated_closure_test).
PRISMIO_FAILS void list_index_fail(int index, int len) {
    fprintf(stderr, "runtime error: index %d is out of range for a Vec of length %d\n", index, len);
    exit(1);
}

// `&v[i]` on a Vec that does not hold its elements inline at the width the pointer promises:
// an element shared by two containers is boxed, for one. A pointer to it would read a box.
PRISMIO_FAILS void list_element_address_fail(int stride) {
    fprintf(stderr, "runtime error: this Vec does not store its elements inline at %d bytes, so `&v[i]` has no place to point at\n", stride);
    exit(1);
}

// The same for an `Array<T, N>` or a `[T]`, whose check codegen emits inline
// (ir_array_index_check) where the loop's range proof does not already cover the index.
PRISMIO_FAILS void array_index_fail(int index, int len) {
    fprintf(stderr, "runtime error: index %d is out of range for an array of length %d\n", index, len);
    exit(1);
}

// list_set_inline_scalar's fallback, out of line so the boxed setter is not
// inlined into it: `list_set`'s only caller in a program with no boxed lists is
// this one, and inlined there it made the store too large for a sort's swap to
// inline -- quicksort measured 1.13x. Exported, not `static`, for
// list_push_grow's reason: list_set_inline_scalar is curated into programs, and
// run_curated_closure_test fails a curated body that reaches a local symbol.
PRISMIO_NOINLINE void list_set_unstamped(void* lp, int index, unsigned long long bits) {
    list_set(lp, index, (void*)(uintptr_t)bits);
}

void list_set_inline_scalar(void* lp, int index, unsigned long long bits, int elem_size) {
    RtList* l = (RtList*)lp;
    // Unstamped, or stamped to a width this call site does not agree with: the
    // caller's static element type is the only authority on representation, so
    // rather than guess, fall back to the boxed setter with the value punned the
    // way that path expects. Reached only by a list codegen could not stamp.
    if (l->elem_size != elem_size) {
        list_set_unstamped(lp, index, bits);
        return;
    }
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    scalar_store((unsigned char*)l->data + (size_t)index * (size_t)elem_size,
                 bits, elem_size);
}

// The read half of the by-value scalar path, and the reason it exists is
// **correctness, not symmetry**.
//
// `list_get_inline` returns two different *kinds* of thing: the slot's address
// when the list is inline, and the slot's contents when it is not. A struct
// cannot tell the difference -- a boxed slot holds a pointer to the struct and an
// inline slot is the struct, so both are addresses. A scalar can: its boxed slot
// holds the value punned into the pointer. So codegen cannot emit one load and
// cover both, and the representation guard it would branch on selects between the
// two kinds rather than between two addresses.
//
// Resolving it here instead means the branch is on `elem_size`, which is the fact
// that actually decides, and the caller gets a value either way.
unsigned long long list_get_inline_scalar(void* lp, int index, int elem_size) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if (l->elem_size != elem_size) {
        return (unsigned long long)(uintptr_t)l->data[index];
    }
    const unsigned char* src =
        (const unsigned char*)l->data + (size_t)index * (size_t)elem_size;
    if (elem_size == 1) return *(const unsigned char*)src;
    if (elem_size == 2) return *(const unsigned short*)src;
    if (elem_size == 4) return *(const unsigned int*)src;
    return *(const unsigned long long*)src;
}


// Stamping, representation fallback and growth are cold relative to a push
// into an established list. Keep them behind one exported boundary so the
// curated fast path is small enough to inline and references no runtime-local
// symbols. This is the scalar analogue of `list_push_grow`.
PRISMIO_NOINLINE void list_push_inline_scalar_slow(void* lp, unsigned long long bits, int elem_size) {
    RtList* l = (RtList*)lp;
    if (!l->elem_size) {
        list_push(lp, (void*)(uintptr_t)bits);
        return;
    }
    if (l->elem_size != elem_size) { list_push(lp, (void*)(uintptr_t)bits); return; }
    if (l->len >= l->cap) list_inline_grow(l);
    scalar_store((unsigned char*)l->data + (size_t)l->len * (size_t)elem_size,
                 bits, elem_size);
    l->len = l->len + 1;
}

void list_push_inline_scalar(void* lp, unsigned long long bits, int elem_size) {
    RtList* l = (RtList*)lp;
    if (__builtin_expect(l->elem_size != elem_size || l->len >= l->cap, 0)) {
        list_push_inline_scalar_slow(lp, bits, elem_size);
        return;
    }
    scalar_store((unsigned char*)l->data + (size_t)l->len * (size_t)elem_size,
                 bits, elem_size);
    l->len = l->len + 1;
}

// SPEC 8.4's element view, resolved. The address is computed from the list
// handle and the index at every access rather than kept, which is what makes a
// moving block safe.
void* list_get_inline(void* lp, int index) {
    RtList* l = (RtList*)lp;
    // Same ordering as `list_get` above, for the same reason: all three header
    // fields unconditional, so a loop can keep them in registers.
    // Same single unsigned compare as `list_get` above, and the same reason the
    // header is *not* read into locals ahead of it.
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if (!l->elem_size) return l->data[index];
    return (unsigned char*)l->data + (size_t)index * (size_t)l->elem_size;
}

// Overwriting an inline element overwrites bytes, so the leak `list_set`'s own
// note describes cannot arise here: a flat element owns nothing, and what
// occupied the slot was never separately allocated.
void list_set_inline(void* lp, int index, void* value) {
    RtList* l = (RtList*)lp;
    if (!l->elem_size) { list_set(lp, index, value); return; }
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    list_copy_elem((unsigned char*)l->data + (size_t)index * (size_t)l->elem_size,
                   value, (size_t)l->elem_size);
    list_release_source(l, value);
}

// Exchanges two elements in place. A swap is a permutation of what the list
// already holds, so it has no ownership effect at all -- nothing is released,
// retained or copied out -- whatever the element type or representation: a
// boxed slot swaps its pointer, an inline one its bytes.
//
// **`std.list`'s sorts move every element with this, because `list_get` and
// then `list_set` twice is not a swap for an inline element.** `list_get`
// answers the slot's *address*, so once the first `list_set` has overwritten
// slot `i`, the value saved from it names slot `j`'s bytes and the second write
// duplicates them; and `list_set_inline` releases the address it copied from,
// which for a flat struct is interior to this block. `sortBy` on 200
// `struct Pt { x: Int, y: Int }` aborted in `free`.
//
// Out of range stops the program, as every index does (list_index_fail).
void list_swap(void* lp, int i, int j) {
    RtList* l = (RtList*)lp;
    if ((unsigned)i >= (unsigned)l->len) list_index_fail(i, l->len);
    if ((unsigned)j >= (unsigned)l->len) list_index_fail(j, l->len);
    size_t size = l->elem_size ? (size_t)l->elem_size : sizeof(void*);
    unsigned char* a = (unsigned char*)l->data + (size_t)i * size;
    unsigned char* b = (unsigned char*)l->data + (size_t)j * size;
    // One fixed-size exchange for each width a sort meets most -- `List<Int>`,
    // a pointer slot or `I64`, and `List<String>`'s pair -- because as the byte
    // loop below, `List<Int>`'s sort measured 5% slower than the two reads and
    // two writes this replaced.
    if (size == 4) {
        uint32_t t;
        memcpy(&t, a, 4);
        memcpy(a, b, 4);
        memcpy(b, &t, 4);
        return;
    }
    if (size == 8) {
        uint64_t t;
        memcpy(&t, a, 8);
        memcpy(a, b, 8);
        memcpy(b, &t, 8);
        return;
    }
    if (size == 16) {
        uint64_t t[2];
        memcpy(t, a, 16);
        memcpy(a, b, 16);
        memcpy(b, t, 16);
        return;
    }
    for (; size >= 8; size -= 8, a += 8, b += 8) {
        uint64_t t;
        memcpy(&t, a, 8);
        memcpy(a, b, 8);
        memcpy(b, &t, 8);
    }
    for (; size > 0; size--, a++, b++) {
        unsigned char t = *a;
        *a = *b;
        *b = t;
    }
}

// `List<String>`: the element is the 16-byte pair itself.
//
// A slot used to be one word, the pointer. The length was dropped on the way in
// and measured back with `strlen` on every read, and a short String -- twelve
// bytes in the pair, with no address of its own -- was copied to the heap on
// every write. `sort_strings` paid 5.7 million `strlen` calls and 80,000 mallocs
// for 80,000 elements of at most twelve bytes, where libc++'s `vector<string>`
// pays neither because its small strings live in the vector's own block. So do
// these: a list typed `List<String>` is born with `elem_size == sizeof(StrPair)`
// and holds the pair exactly as codegen does.
//
// Every entry point takes or answers the pair as two halves rather than as a
// struct. A 16-byte aggregate is a register pair on arm64 and SysV but a hidden
// pointer on Windows x64; two scalars are the same on all three.
//
// **Each one still serves a boxed list.** `list_new()` with no element type is
// `List<Invalid>` and born boxed, yet the handle can reach code typed
// `List<String>` -- a struct field initialised with it is the usual way -- so a
// read falls back to the slot's pointer and its `strlen`, and a write to
// `str_own`, which is how every String element was handled before.
typedef struct {
    const char* data;
    long long word;
} StrPair;

// The length word (developers.prismio.org/compiler/string-representation, "The
// 16-byte layout"). INLINE dominates VIEW, and a macro rather than
// a function because the curated bodies below may reference no `static`.
#define STR_WORD_INLINE 0x80000000LL
#define STR_WORD_VIEW   0x100000000LL
#define STR_WORD_GEOMETRIC 0x200000000LL  // owned, capacity grew geometrically
#define STR_WORD_BORROWED 0x400000000LL   // a literal: terminated, not owned
#define STR_WORD_LENGTH 0x7FFFFFFFLL
#define STR_WORD_IS_VIEW(w) (((w) & STR_WORD_INLINE) == 0 && ((w) & STR_WORD_VIEW) != 0)

// A pair as a block a boxed slot can own. An inline pair's twelve bytes are field
// 0 followed by the top half of the word, laid out the way ir_str_data
// materialises them, and are rebuilt the same way for `str_own` to copy.
static char* str_own_pair(void* raw, long long word) {
    if (!(word & STR_WORD_INLINE)) return str_own((const char*)raw, word);
    char bytes[16] = {0};
    uint32_t high = (uint32_t)((unsigned long long)word >> 32);
    memcpy(bytes, &raw, sizeof(raw));
    memcpy(bytes + 8, &high, sizeof(high));
    return str_own(bytes, word);
}

// The halves of element `index`. Out of range stops the program (list_index_fail).
void* list_str_data(void* lp, int index) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if (l->elem_size == (int)sizeof(StrPair)) return (void*)((StrPair*)l->data)[index].data;
    return l->data[index];
}

// The boxed fallback's measurement, outside the curated body: clang inlines
// `prismio_cstr_len` into anything in this file, and its over-length message is
// a private string constant a curated body may not reference
// (run_curated_closure_test).
PRISMIO_NOINLINE long long list_str_word_boxed(void* lp, int index) {
    return prismio_cstr_len((const char*)((RtList*)lp)->data[index]);
}

long long list_str_word(void* lp, int index) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if (l->elem_size == (int)sizeof(StrPair)) return ((StrPair*)l->data)[index].word;
    return list_str_word_boxed(lp, index);
}

// The cold half of list_push_str: no room, a view to copy out, or a list built
// boxed. Outlined and exported for the curated module, as list_push_grow is, and
// PRISMIO_NOINLINE for list_push_slot_boxed's reason.
PRISMIO_NOINLINE void list_push_str_slow(void* lp, void* raw, long long word) {
    RtList* l = (RtList*)lp;
    if (l->elem_size != (int)sizeof(StrPair)) {
        list_push(lp, str_own_pair(raw, word));
        return;
    }
    StrPair pair = {(const char*)raw, word};
    if (STR_WORD_IS_VIEW(word)) {
        int length = (int)(word & STR_WORD_LENGTH);
        pair.data = str_clone_n((const char*)raw, length);
        pair.word = length;
    }
    if (l->len >= l->cap) list_inline_grow(l);
    ((StrPair*)l->data)[l->len] = pair;
    l->len = l->len + 1;
}

// A push moves the String in. An inline or owned pair is stored as it is -- for
// an owned block that is the transfer `str_own` passing the pointer through
// always was -- and a view, which borrows a buffer the list does not own, is
// copied out first.
void list_push_str(void* lp, void* raw, long long word) {
    RtList* l = (RtList*)lp;
    if (l->elem_size != (int)sizeof(StrPair) || l->len >= l->cap || STR_WORD_IS_VIEW(word)) {
        list_push_str_slow(lp, raw, word);
        return;
    }
    StrPair* slot = (StrPair*)l->data + l->len;
    slot->data = (const char*)raw;
    slot->word = word;
    l->len = l->len + 1;
}

static void list_discard_slot(RtList* l, int index, int now);

// A view is copied in; an element the list owns is parked on its way out. The
// pointer compare keeps `v[i] = v[i]` from parking what it is about to store.
PRISMIO_NOINLINE void list_set_str_slow(void* lp, int index, void* raw, long long word) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if (l->elem_size != (int)sizeof(StrPair)) {
        list_set(lp, index, str_own_pair(raw, word));
        return;
    }
    StrPair* slot = (StrPair*)l->data + index;
    if (slot->data != (const char*)raw) list_discard_slot(l, index, 0);
    if (STR_WORD_IS_VIEW(word)) {
        int length = (int)(word & STR_WORD_LENGTH);
        slot->data = str_clone_n((const char*)raw, length);
        slot->word = length;
        return;
    }
    slot->data = (const char*)raw;
    slot->word = word;
}

// **The displaced element is parked, as a removal's is**, and released with the
// list: `let s = v[0]` may still be reading it, so freeing it here could be a
// use-after-free, and parking frees exactly what teardown would have freed had
// it stayed. It used to be kept nowhere -- `words[0] = "x"` leaked the string it
// replaced. The fast path is curated and may not name list_discard_slot, so a
// slot with something to park goes through the exported slow path.
void list_set_str(void* lp, int index, void* raw, long long word) {
    RtList* l = (RtList*)lp;
    if (l->elem_size != (int)sizeof(StrPair) || STR_WORD_IS_VIEW(word)) {
        list_set_str_slow(lp, index, raw, word);
        return;
    }
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    StrPair* slot = (StrPair*)l->data + index;
    if (l->elem_own != AIF_ELEM_NONE && !l->arena && slot->data != (const char*)raw
            && !(slot->word & (STR_WORD_INLINE | STR_WORD_VIEW | STR_WORD_BORROWED))) {
        list_set_str_slow(lp, index, raw, word);
        return;
    }
    slot->data = (const char*)raw;
    slot->word = word;
}

// ---------------------------------------------------------------------------
// Vec's removal and insertion -- COLLECTIONS.md
//
// **A removed element that owns memory is parked, and released with the list.**
// `let s = v[2]` is a view of the element, not a copy, and nothing in the
// language stops `v.clear()` between that binding and its last use. Releasing at
// the removal would free what `s` still reads. Parking releases exactly the set
// teardown would have released had the element stayed, so a removal can never
// free anything that staying could not.
//
// **`now` is codegen's proof that no view can exist**, and with it the element
// is released at once. A flat element owns nothing, and a list whose elements
// the analysis says it does not own releases nothing, so neither ever parks.
// ---------------------------------------------------------------------------

static void list_park(RtList* l, void* owned) {
    if (l->grave_len == l->grave_cap) {
        int next = l->grave_cap ? l->grave_cap * 2 : 4;
        void** grown = (void**)tmp_realloc(l->grave, sizeof(void*) * (size_t)next);
        if (!grown) {
            fprintf(stderr, "runtime error: out of memory removing an element\n");
            exit(1);
        }
        l->grave = grown;
        l->grave_cap = next;
    }
    l->grave[l->grave_len] = owned;
    l->grave_len = l->grave_len + 1;
}

// Reverse order, as `list_release` unwinds the live elements: an element may
// hold a reference to one removed before it, never after.
static void list_release_parked(RtList* l) {
    for (int i = l->grave_len - 1; i >= 0; i--) list_release_element(l, l->grave[i]);
    tmp_free(l->grave);
    l->grave = NULL;
    l->grave_len = 0;
    l->grave_cap = 0;
}

// What slot `index` owns, released or parked before the slot is overwritten.
static void list_discard_slot(RtList* l, int index, int now) {
    if (l->arena || l->elem_own == AIF_ELEM_NONE) return;
    void* owned = 0;
    if (l->elem_size) {
        if (l->elem_own != AIF_ELEM_STRING || l->elem_size != (int)sizeof(StrPair)) return;
        StrPair pair = ((StrPair*)l->data)[index];
        if (pair.word & (STR_WORD_INLINE | STR_WORD_VIEW | STR_WORD_BORROWED)) return;
        owned = (void*)pair.data;
    } else {
        owned = l->data[index];
    }
    if (!owned) return;
    if (now) list_release_element(l, owned);
    else list_park(l, owned);
}

static size_t list_stride(RtList* l) {
    return l->elem_size ? (size_t)l->elem_size : sizeof(void*);
}

int list_capacity(void* lp) {
    return ((RtList*)lp)->cap;
}

// Room for `n` elements without a reallocation. Growth past it still doubles,
// so the hint is never a bound. The block goes back into the arena the list
// came from, for `list_push_grow`'s reason.
void list_reserve(void* lp, int n) {
    RtList* l = (RtList*)lp;
    if (n <= l->cap) return;
    size_t stride = list_stride(l);
    size_t bytes = (size_t)n * stride;
    unsigned char* nd = l->arena ? (unsigned char*)arena_alloc_at(l->arena, bytes)
                                 : (unsigned char*)rt_alloc(bytes);
    if (l->data) memcpy(nd, l->data, (size_t)l->len * stride);
    list_free_data(l);
    l->fused = 0;
    l->data = (void**)nd;
    l->cap = n;
}

// `shrinkToFit()`: gives back the capacity past the length. A list whose elements share its
// header's block (a small one) and a list an arena serves keep what they have: neither block
// is the list's to return. An empty list lets go of its storage; the next push allocates.
void list_shrink_to_fit(void* lp) {
    RtList* l = (RtList*)lp;
    if (l->cap <= l->len || l->fused || l->arena) return;
    if (l->len == 0) {
        list_free_data(l);
        l->data = NULL;
        l->cap = 0;
        return;
    }
    size_t stride = list_stride(l);
    size_t bytes = (size_t)l->len * stride;
    unsigned char* nd = (unsigned char*)rt_alloc(bytes);
    memcpy(nd, l->data, bytes);
    list_free_data(l);
    l->data = (void**)nd;
    l->cap = l->len;
}

// `truncate(n)`, and `clear()` as `truncate(0)`. A length at or past the current
// one changes nothing; a negative one empties the list.
void list_truncate(void* lp, int n, int now) {
    RtList* l = (RtList*)lp;
    if (n < 0) n = 0;
    if (n >= l->len) return;
    for (int i = l->len - 1; i >= n; i--) list_discard_slot(l, i, now);
    l->len = n;
}

// Out of range is an error, as every index is: a removal that did nothing would leave the
// caller holding a copy of an element it thinks it took.
void list_remove_at(void* lp, int index, int now) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) {
        fprintf(stderr, "runtime error: removeAt index %d is out of range for length %d\n",
                index, l->len);
        exit(1);
    }
    list_discard_slot(l, index, now);
    size_t stride = list_stride(l);
    unsigned char* base = (unsigned char*)l->data;
    memmove(base + (size_t)index * stride, base + (size_t)(index + 1) * stride,
            (size_t)(l->len - index - 1) * stride);
    l->len = l->len - 1;
}

// `insert(i, x)` is the push of `x` and then this: the new last element moves to
// `index` and everything from `index` shifts up one. Checked before the push, so
// a bad index reports without having taken the value.
static void list_check_insert_index(RtList* l, int index) {
    if (index < 0 || index > l->len) {
        fprintf(stderr, "runtime error: insert index %d is out of range for length %d\n",
                index, l->len);
        exit(1);
    }
}

static void list_move_last(RtList* l, int index) {
    if (index >= l->len - 1) return;
    size_t stride = list_stride(l);
    unsigned char* base = (unsigned char*)l->data;
    unsigned char on_stack[64];
    unsigned char* held = stride <= sizeof(on_stack) ? on_stack : (unsigned char*)malloc(stride);
    if (!held) {
        fprintf(stderr, "runtime error: out of memory inserting an element\n");
        exit(1);
    }
    memcpy(held, base + (size_t)(l->len - 1) * stride, stride);
    memmove(base + (size_t)(index + 1) * stride, base + (size_t)index * stride,
            (size_t)(l->len - 1 - index) * stride);
    memcpy(base + (size_t)index * stride, held, stride);
    if (held != on_stack) tmp_free(held);
}

// One per push entry point, with the same argument conventions plus the index.
void list_insert(void* lp, int index, void* value) {
    list_check_insert_index((RtList*)lp, index);
    list_push(lp, value);
    list_move_last((RtList*)lp, index);
}

void list_insert_inline(void* lp, int index, void* value, int elem_size) {
    list_check_insert_index((RtList*)lp, index);
    list_push_inline(lp, value, elem_size);
    list_move_last((RtList*)lp, index);
}

void list_insert_inline_scalar(void* lp, int index, unsigned long long bits, int elem_size) {
    list_check_insert_index((RtList*)lp, index);
    list_push_inline_scalar(lp, bits, elem_size);
    list_move_last((RtList*)lp, index);
}

void list_insert_str(void* lp, int index, void* raw, long long word) {
    list_check_insert_index((RtList*)lp, index);
    list_push_str(lp, raw, word);
    list_move_last((RtList*)lp, index);
}

// The debug-mode overflow check's failure path, RFC 0560's "check in debug".
//
// `Int` is signed 32-bit and wraps -- decided by measurement, see
// RESULTS-int-width.md -- and this is what makes the wrap a diagnostic rather
// than a silence. Reached only from `--overflow-checks` builds, and only down
// the `unreachable` arm of a branch the backend emits, so a release build has
// neither the call nor the branch.
//
// Void and non-returning: the caller's block ends in `unreachable`, which is
// what lets the checked value dominate its uses without a phi.
void prismio_overflow_trap(const char* op, const char* file, int line) {
    fprintf(stderr, "runtime error: integer overflow in `%s` at %s:%d\n",
            op ? op : "?", (file && *file) ? file : "<unknown>", line);
    fprintf(stderr, "note: Int is signed 32-bit and wraps in release builds; "
                    "this check is on because the program was built with --overflow-checks\n");
    exit(1);
}

// A `/` or `%` whose divisor was zero. Not returning, like the overflow trap above.
void prismio_division_trap(const char* file, int line) {
    fprintf(stderr, "runtime error: division by zero at %s:%d\n",
            (file && *file) ? file : "<unknown>", line);
    exit(1);
}

// A range `for`'s computed step, checked once where the loop is entered. The
// range decides the direction and the step is only its size, so zero or less
// has no meaning; sema refuses a literal one, and this is the rest.
void prismio_step_check(int step, const char* file, int line) {
    if (step > 0) return;
    fprintf(stderr, "runtime error: a `step` must be positive, found %d at %s:%d\n",
            step, (file && *file) ? file : "<unknown>", line);
    exit(1);
}

// `panic`, `unreachable` and a failed `assert`: the program's own "this cannot
// go on", with the place it was said.
//
// The status is 101, which is Rust's, so a crash reads differently from a
// program that chose `exit(1)`; the runtime errors above keep 1. `exit` rather
// than `abort`: C stdio is flushed (the Float printers still write through it)
// and no core file is left behind for what is an ordinary, reported failure.
//
// Reached only down a branch codegen ends in `unreachable`, or as the last call
// of a block sema proved control cannot leave -- so nothing after the call is
// ever emitted, and returning would be a bug in the caller, not here.
static void prismio_fail_at(const char* kind, const char* message,
                            const char* file, int line, int col) {
    fflush(stdout);
    fprintf(stderr, "%s%s%s\n  --> %s:%d:%d\n", kind,
            (message && *message) ? ": " : "", (message && *message) ? message : "",
            (file && *file) ? file : "<unknown>", line, col);
    exit(101);
}

void prismio_panic(const char* message, const char* file, int line, int col) {
    prismio_fail_at("panic", message, file, line, col);
}

void prismio_unreachable(const char* message, const char* file, int line, int col) {
    prismio_fail_at("panic: entered unreachable code", message, file, line, col);
}

// `source` is the assertion's source line, captured at compile time; it is what
// is printed when the program gave no message of its own.
void prismio_assert_failed(const char* message, const char* source,
                           const char* file, int line, int col) {
    if (message && *message) {
        prismio_fail_at("assertion failed", message, file, line, col);
    }
    prismio_fail_at("assertion failed", source, file, line, col);
}

// REQUIREMENTS 4. The checked unwrap behind `expect(x)`.
//
// A function rather than a branch in codegen, and returning its argument rather
// than being void, so the whole thing is one ordinary call expression -- no new
// blocks, no new backend surface, and the failure is loud instead of a null
// dereference somewhere downstream.
void* prismio_expect(void* p) {
    if (!p) {
        fprintf(stderr, "runtime error: expect() called on a `none` value\n");
        exit(1);
    }
    return p;
}

// The growth half of list_push, outlined so the other half can be inlined.
//
// M1.1 makes the hot container ops available to the inliner as
// `available_externally` bodies. `list_push` was the one that never took: the
// inliner priced it at **cost=675 against a threshold of 225** and declined at
// every site, because the realloc-and-copy below is 159 of its 227 IR lines and
// runs once per doubling rather than once per push. Measured: with it outlined,
// `list_push` drops to 69 IR lines, every `bl _list_push` in the corpus
// disappears, and g5 -- fifteen push sites -- runs **1.87x** faster than with
// the seven-op curated set.
//
// It takes `void*` rather than `RtList*` so the exported surface stays the
// same shape as every other op here and the struct stays private to this file.
//
// **It has to be exported.** A curated body may only reference symbols the
// runtime object actually defines; `static` here would put an undefined
// `_list_push_grow` in every program that inlined the fast path.
// run_curated_closure_test is what enforces that, and it is why the three
// `static`s this function still touches -- rt_arena_hint, arena_depth,
// arena_alloc_slot, all reached through rt_alloc -- stay on this side of the
// split and out of the inlined half.
PRISMIO_NOINLINE void list_push_grow(void* lp) {
    RtList* l = (RtList*)lp;
    int nc = l->cap ? l->cap * 2 : 4;
    if (list_grows_by_realloc(l) && !l->fused) {
        l->data = (void**)rt_base_realloc(l->data, sizeof(void*) * (size_t)nc);
        l->cap = nc;
        return;
    }
    // Back into the arena that owns this list, not into whatever the hint
    // says right now: the push is usually outside the bracket that created
    // the list, so rt_alloc here would take the heap and the block below
    // would be an arena pointer handed to free().
    void** nd = l->arena ? (void**)arena_alloc_at(l->arena, sizeof(void*) * (size_t)nc)
                         : (void**)rt_alloc(sizeof(void*) * (size_t)nc);
    for (int i = 0; i < l->len; i++) nd[i] = l->data[i];
    list_free_data(l);
    l->fused = 0;
    l->data = nd;
    l->cap = nc;
}

void list_push(void* lp, void* value) {
    RtList* l = (RtList*)lp;
    // AIF Level 5. The retain and the release are the same container's, driven by
    // the same stamped mode, so they cannot disagree about whether an element is
    // counted -- which is the failure a per-element answer would invite.
    if (l->elem_own == AIF_ELEM_RC) rc_retain(value);
    if (l->elem_own == AIF_ELEM_CYCLE) cyc_retain(value);
    if (l->elem_own == AIF_ELEM_RC_ATOMIC) rc_retain_atomic(value);
    if (l->elem_own == AIF_ELEM_CYCLE_ATOMIC) { rc_retain_atomic(value); cyc_retain(value); }
    if (l->len >= l->cap) list_push_grow(lp);
    l->data[l->len] = value;
    l->len = l->len + 1;
}

// AIF Level 4. A list is two allocations -- the handle and the element block --
// so the deallocator seam, which takes one pointer and frees it, cannot reclaim
// it: `free(list)` leaks the block. Codegen calls this instead for a droppable
// List binding, which is why the drop list carries a kind and not just a slot.
//
// AIF item 3: the elements go too, when the container was told it owns them.
// That reverses Level 4's rule, and the reason the old one was right then is the
// reason it is wrong now. It read `list_push` as `retain_in(0)` -- the element's
// escape becomes the list's -- and concluded that whoever owns the element owns
// it at its own binding. Nobody does: an element's escape is the container's, so
// aif_frees_at_scope_node declines the binding, and until something released
// here every element of every list leaked. One owner, and it is this one.
//
// Reverse order, as everywhere else a scope unwinds: an element may hold a
// reference to one pushed before it, never after.
// Never inlined: the caller's `Vec` header stores are otherwise moved across a release of
// the same block, and the count with them.
PRISMIO_NOINLINE void* list_hold(void* lp) {
    if (lp) __atomic_fetch_add(&((RtList*)lp)->held, 1, __ATOMIC_RELAXED);
    return lp;
}

void list_release(void* lp) {
    if (!lp) return;
    RtList* l = (RtList*)lp;
    // Atomic: a held Vec may be moved into a task and released there. Zero means this is the
    // only owner left, so the common path is one load.
    if (__atomic_load_n(&l->held, __ATOMIC_ACQUIRE)
            && __atomic_fetch_sub(&l->held, 1, __ATOMIC_ACQ_REL) > 0) {
        return;
    }
#ifndef PRISMIO_FREESTANDING
    if (l->fused == RT_LIST_REF_LEASE) {
        RtRefBits* state = ref_state(l);
        if (PRISMIO_ATOMIC_DEC(&state->count) == 0) rt_free(state);
        rt_free(l);
        return;
    }
#endif
    // SPEC 5.2.1.1. An arena reclaims in bulk when its region exits, so there is
    // nothing here to do and every free below would be a pointer into the middle
    // of a chunk. Codegen should not emit this call at all for such a list --
    // aif_frees_at_scope_node and aif_owns_call_result_at_node both decline once
    // the site is arena-served -- so this is the second line of defence, not the
    // mechanism. It is here because the failure it guards is heap corruption and
    // the cost of the guard is one predictable branch.
    if (l->arena) return;
    // M4.2, fact 3: a flat element owns nothing and was never separately
    // allocated, so the whole of an inline list's teardown is its block. Once
    // per list, unlike the three hot ops, so the branch is affordable here.
    //
    // The one inline element that owns something is a String pair: an owned long
    // form's block. INLINE and VIEW both mean there is nothing to free (string
    // invariant 2), and a list never holds a view -- list_push_str copies one out.
    if (l->elem_size) {
        if (l->elem_own == AIF_ELEM_STRING && l->elem_size == (int)sizeof(StrPair) && l->data) {
            StrPair* pairs = (StrPair*)l->data;
            for (int i = l->len - 1; i >= 0; i--) {
                if (!(pairs[i].word & (STR_WORD_INLINE | STR_WORD_VIEW | STR_WORD_BORROWED))) {
                    rt_free((void*)pairs[i].data);
                }
            }
        }
        list_release_parked(l);
        list_free_data(l);
        rt_free(l);
        return;
    }
    if (l->elem_own != AIF_ELEM_NONE) {
        for (int i = l->len - 1; i >= 0; i--) {
            void* e = l->data[i];
            if (e) list_release_element(l, e);
        }
    }
    list_release_parked(l);
    list_free_data(l);
    rt_free(l);
}

// A list emptied for reuse (ir/loop_reuse.psm): what `list_release` does to the elements, and
// the block, capacity and element disposition kept. A loop-local `[]` the loop proved
// dead at the end of each iteration is handed to the next one through this.
void list_reset(void* lp) {
    if (!lp) return;
    RtList* l = (RtList*)lp;
    // A list an arena serves is never kept (the proof refuses it); were one to arrive, it
    // is left as it is rather than emptied behind the region's back.
    if (l->arena) return;
    if (l->elem_size) {
        if (l->elem_own == AIF_ELEM_STRING && l->elem_size == (int)sizeof(StrPair) && l->data) {
            StrPair* pairs = (StrPair*)l->data;
            for (int i = l->len - 1; i >= 0; i--) {
                if (!(pairs[i].word & (STR_WORD_INLINE | STR_WORD_VIEW | STR_WORD_BORROWED))) {
                    rt_free((void*)pairs[i].data);
                }
            }
        }
    } else if (l->elem_own != AIF_ELEM_NONE) {
        for (int i = l->len - 1; i >= 0; i--) {
            void* e = l->data[i];
            if (e) list_release_element(l, e);
        }
    }
    list_release_parked(l);
    l->len = 0;
}

void* list_get(void* lp, int index) {
    RtList* l = (RtList*)lp;
    // `index < 0 || index >= len` in one unsigned compare: `len` is a count and
    // never negative, so a negative index is a very large unsigned one and the
    // two forms agree. One compare instead of two, on the hottest read in the
    // language.
    //
    // **Reading `data` and `len` into locals ahead of this test was tried and
    // reverted.** The aim was to let LICM hoist the base pointer out of a loop --
    // it will not hoist a *conditional* load it cannot prove dereferenceable, and
    // g5_tuned's render loop reloads it per element. It works, and it is not
    // free: the speculative load costs more elsewhere than the hoist saves.
    // Measured, tuned arms: g5 0.963x, g3 1.001x, g6 1.000x, **g2 1.021x, g4
    // 1.029x**, with the natural arms 1.01-1.02x as well. See
    // aif/evidence/RESULTS-list-header-hoist.md. Hoisting the base belongs in
    // codegen, which knows the receiver is loop-invariant, not here.
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    return l->data[index];
}

// An owned element displaced under a mode without a count is parked, and
// released with the list -- list_set_str's reason: a view of it may still be
// live, and parking frees exactly what teardown would have. Exported, because
// list_set is curated and may not name the static list_discard_slot.
PRISMIO_NOINLINE void list_set_park_slow(void* lp, int index, void* value) {
    RtList* l = (RtList*)lp;
    list_discard_slot(l, index, 0);
    l->data[index] = value;
}

// Under RC the container's own count says whether anything else still holds the
// overwritten element, so it is released at once. Under the uncounted modes it
// is parked rather than freed -- see list_set_park_slow -- and it used to leak.
// CYCLE is counted and left as it was.
// A call argument that views an element of a counted Vec holds it for the call
// (src/ir/expr.psm): the callee may take it out of the Vec, which drops the count the
// Vec held. The answer says which count was taken, 0 for none, since the Vec that
// would say so may be gone by the time the call returns.
int list_elem_hold(void* lp, void* element) {
    RtList* l = (RtList*)lp;
    if (!l || !element) return 0;
    if (l->elem_own == AIF_ELEM_RC) {
        rc_retain(element);
        return 1;
    }
    if (l->elem_own == AIF_ELEM_RC_ATOMIC || l->elem_own == AIF_ELEM_CYCLE_ATOMIC) {
        rc_retain_atomic(element);
        return 2;
    }
    return 0;
}

// Lets go of the hold. An element the call handed back keeps it: the caller reads the
// result, and the Vec may hold it no longer.
void list_elem_drop(void* element, int mode, void* result) {
    if (element == result) return;
    if (mode == 1) rc_release(element);
    if (mode == 2) rc_release_atomic(element);
}

void list_set(void* lp, int index, void* value) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if (l->elem_own == AIF_ELEM_RC) {
        rc_retain(value);
        rc_release(l->data[index]);
    } else if (l->elem_own == AIF_ELEM_RC_ATOMIC
               || l->elem_own == AIF_ELEM_CYCLE_ATOMIC) {
        // Retain before release, as above: if the incoming value is the one
        // already in the slot, releasing first can take the count to zero and
        // free what is about to be stored.
        rc_retain_atomic(value);
        rc_release_atomic(l->data[index]);
    } else if ((l->elem_own == AIF_ELEM_OBJECT || l->elem_own == AIF_ELEM_LIST
                || l->elem_own == AIF_ELEM_TYPED || l->elem_own == AIF_ELEM_STRING)
               && !l->elem_size && !l->arena && l->data[index] && l->data[index] != value) {
        list_set_park_slow(lp, index, value);
        return;
    }
    l->data[index] = value;
}

// An overwrite codegen proved no view of the displaced element can be live
// (src/ir/overwrites.psm): what list_set would park is released at once, as a
// removal's is under `now`. The store goes first, as list_set_exclusive's does, so
// releasing the old element can never see the slot still pointing at it. A counted,
// arena or inline list goes the way list_set always sends it.
void list_set_now(void* lp, int index, void* value) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if ((l->elem_own != AIF_ELEM_OBJECT && l->elem_own != AIF_ELEM_LIST
            && l->elem_own != AIF_ELEM_TYPED && l->elem_own != AIF_ELEM_STRING)
            || l->elem_size || l->arena) {
        list_set(lp, index, value);
        return;
    }
    void* old = l->data[index];
    l->data[index] = value;
    if (old && old != value) list_release_element(l, old);
}

// list_set_str's slow path with the displaced String released at once, for the
// overwrite list_set_now serves.
void list_set_str_now(void* lp, int index, void* raw, long long word) {
    RtList* l = (RtList*)lp;
    if ((unsigned)index >= (unsigned)l->len) list_index_fail(index, l->len);
    if (l->elem_size != (int)sizeof(StrPair)) {
        list_set_now(lp, index, str_own_pair(raw, word));
        return;
    }
    StrPair* slot = (StrPair*)l->data + index;
    if (slot->data != (const char*)raw) list_discard_slot(l, index, 1);
    if (STR_WORD_IS_VIEW(word)) {
        int length = (int)(word & STR_WORD_LENGTH);
        slot->data = str_clone_n((const char*)raw, length);
        slot->word = length;
        return;
    }
    slot->data = (const char*)raw;
    slot->word = word;
}

// Boxed replacement with a compiler-proved exclusive handle. Unlike list_set,
// this operation owns the displaced slot and may apply the same release that
// list teardown would. The store happens first so a counted self-replacement
// cannot leave the slot pointing at memory released by the old ownership edge.
// Sema admits this symbol only for non-flat struct Lists created locally and
// not observed through list_get, indexing, slicing, or an arbitrary call.
void list_set_exclusive(void* lp, int index, void* value) {
    RtList* l = (RtList*)lp;
    if (index < 0 || index >= l->len) {
        fprintf(stderr, "runtime error: list_set_exclusive index %d out of bounds for length %d\n",
                index, l->len);
        exit(1);
    }
    if (l->elem_size) {
        fprintf(stderr, "runtime error: list_set_exclusive requires boxed elements\n");
        exit(1);
    }
    void* old = l->data[index];
    l->data[index] = value;
    list_release_source(l, old);
}

int list_len(void* lp) {
    RtList* l = (RtList*)lp;
    return l->len;
}

#ifdef PRISMIO_AIF_VERIFY
// A block the program releases itself has to be one it still has.
static void mem_check_live(uintptr_t a, const char* what) {
    if (a && !aif_verify_is_live((const void*)a)) {
        fprintf(stderr, "aif-verify: %s of a block that is not live (%p): freed already, or never allocated\n",
                what, (void*)a);
        fflush(NULL);
        exit(134);
    }
}
#endif

// std.mem's manual memory: blocks a program allocates and frees itself, named by
// their address. On the seam, not on bare malloc, so `--verify` counts them: a
// missing `free` reads as a leak and a second one as a violation, which is the
// whole of what a program gets for checking its own frees.
//
// **Never 0.** A caller that has to test every allocation is a caller that
// forgets to; exhaustion stops the program here, once, with a message. A request
// for zero bytes still returns a block, because malloc(0) may answer NULL and a
// NULL would be indistinguishable from failure.
PRISMIO_NOINLINE static void mem_exhausted(size_t size) {
    fprintf(stderr, "runtime error: out of memory allocating %zu bytes\n", size);
    exit(1);
}

uintptr_t mem_alloc(size_t size) {
    void* p = rt_base_alloc(size ? size : 1);
    if (!p) mem_exhausted(size);
    return (uintptr_t)p;
}

uintptr_t mem_alloc_zeroed(size_t size) {
    uintptr_t a = mem_alloc(size);
    memset((void*)a, 0, size);
    return a;
}

// 0 is a fresh allocation, as realloc(NULL, n) is.
uintptr_t mem_realloc(uintptr_t a, size_t size) {
    if (!a) return mem_alloc(size);
#ifdef PRISMIO_AIF_VERIFY
    mem_check_live(a, "realloc");
#endif
    void* p = rt_base_realloc((void*)a, size ? size : 1);
    if (!p) mem_exhausted(size);
    return (uintptr_t)p;
}

void mem_free(uintptr_t a) {
#ifdef PRISMIO_AIF_VERIFY
    mem_check_live(a, "free");
#endif
    rt_free((void*)a);
}

void mem_copy(uintptr_t dst, uintptr_t src, size_t n) {
    if (n) memmove((void*)dst, (const void*)src, n);
}

void mem_fill(uintptr_t a, int byte, size_t n) {
    if (n) memset((void*)a, byte, n);
}

int mem_compare(uintptr_t a, uintptr_t b, size_t n) {
    int c = n ? memcmp((const void*)a, (const void*)b, n) : 0;
    return (c > 0) - (c < 0);
}

// std.mem's `Buffer`: a `Vec<U8>` read and written at byte offsets. Every
// function here takes the Vec itself, so the bytes are wherever the list keeps
// them now and a resize cannot leave a stale address behind.
//
// **A byte list is one byte per element.** The compiler lays a list out from its
// element type, through generic code too, and every `Vec<U8>` that reaches these
// was typed by std. The functions that work on a run of bytes still test it. The
// per-access one does so only under `--verify`: a field load and a branch on every
// `Buffer` read and write, for a layout fixed when the program was compiled.
//
// `mem_bytes_address` is curated (PRISMIO_CURATED_OPS in build_driver.c), and the
// load or store after it is std.mem's `__builtin_mem_uload`/`ustore`, an
// unaligned access the backend tags as byte storage. So a typed read is the
// header's length and data pointer, one bounds check and one load, and because
// the tag says the access cannot be the header, a loop of them keeps both in
// registers -- including a loop of writes. When the load and store were memcpy
// here, an untagged store could have been the header, and every write reloaded it.
PRISMIO_NOINLINE __attribute__((noreturn)) void mem_bytes_not_bytes(void) {
    fprintf(stderr, "runtime error: a Buffer's bytes must be a Vec<U8> it built itself\n");
    exit(1);
}

PRISMIO_NOINLINE __attribute__((noreturn)) void mem_bytes_out_of_range(int offset, int count, int length) {
    fprintf(stderr, "runtime error: %d byte(s) at offset %d are out of range for a Buffer of %d\n",
            count, offset, length);
    exit(1);
}

static inline unsigned char* mem_bytes_in_range(RtList* l, int offset, int count) {
    if (offset < 0 || count < 0 || offset > l->len - count) {
        mem_bytes_out_of_range(offset, count, l->len);
    }
    return (unsigned char*)l->data + offset;
}

static inline unsigned char* mem_bytes_at(void* lp, int offset, int count) {
    RtList* l = (RtList*)lp;
    if (l->elem_size != 1) mem_bytes_not_bytes();
    return mem_bytes_in_range(l, offset, count);
}

uintptr_t mem_bytes_data(void* lp) {
    return (uintptr_t)mem_bytes_at(lp, 0, 0);
}

// The address of `count` bytes at `offset`, checked.
uintptr_t mem_bytes_address(void* lp, int offset, int count) {
#ifdef PRISMIO_AIF_VERIFY
    return (uintptr_t)mem_bytes_at(lp, offset, count);
#else
    return (uintptr_t)mem_bytes_in_range((RtList*)lp, offset, count);
#endif
}

// Growth is zero-filled; shrinking keeps the capacity. A byte owns nothing, so
// neither direction has an element to release.
void mem_bytes_resize(void* lp, int n) {
    RtList* l = (RtList*)lp;
    mem_bytes_at(lp, 0, 0);
    if (n < 0) n = 0;
    if (n > l->len) {
        list_reserve(lp, n);
        memset((unsigned char*)l->data + l->len, 0, (size_t)(n - l->len));
    }
    l->len = n;
}

// The zero-count returns below are not an optimisation. An empty Vec may have no
// block at all, and memset, memmove and memcmp declare their pointers nonnull
// even for a length of zero.
void mem_bytes_fill(void* lp, int byte, int from, int count) {
    unsigned char* p = mem_bytes_at(lp, from, count);
    if (count == 0) return;
    memset(p, byte, (size_t)count);
}

// memmove, so a copy within one Buffer may overlap itself.
void mem_bytes_copy(void* dst, int dst_off, void* src, int src_off, int count) {
    unsigned char* to = mem_bytes_at(dst, dst_off, count);
    const unsigned char* from = mem_bytes_at(src, src_off, count);
    if (count == 0) return;
    memmove(to, from, (size_t)count);
}

int mem_bytes_equal(void* a, void* b) {
    int n = ((RtList*)a)->len;
    if (n != ((RtList*)b)->len) return 0;
    if (n == 0) return 1;
    return memcmp(mem_bytes_at(a, 0, n), mem_bytes_at(b, 0, n), (size_t)n) == 0;
}

// The first offset at or after `from` holding `byte`, or -1.
int mem_bytes_index_of(void* lp, int byte, int from) {
    RtList* l = (RtList*)lp;
    if (from < 0) from = 0;
    if (from >= l->len) return -1;
    const unsigned char* base = mem_bytes_at(lp, 0, l->len);
    const unsigned char* hit = memchr(base + from, byte, (size_t)(l->len - from));
    return hit ? (int)(hit - base) : -1;
}

// A String's bytes into the Buffer. `text` is the String's own pointer (the
// `bytes` contract), so it carries no terminator and `count` is the length.
void mem_bytes_write_text(void* lp, int offset, const char* text, int count) {
    unsigned char* p = mem_bytes_at(lp, offset, count);
    if (count == 0) return;
    memcpy(p, text, (size_t)count);
}

// The other direction allocates the String Prismio releases, so it is on the
// seam. A String ends at its first zero byte, and so does the copy.
char* mem_bytes_text(void* lp, int from, int count) {
    const unsigned char* p = mem_bytes_at(lp, from, count);
    const unsigned char* zero = count ? memchr(p, 0, (size_t)count) : NULL;
    size_t n = zero ? (size_t)(zero - p) : (size_t)count;
    char* out = (char*)rt_base_alloc(n + 1);
    if (!out) mem_exhausted(n + 1);
    if (n) memcpy(out, p, n);
    out[n] = '\0';
    return out;
}

// M4.3 -- explicit AoS <-> SoA data views. `soa` consumes one ordinary
// List<T> at one program point and builds one allocation per physical field;
// `aos` consumes that view and materialises rows again.
typedef struct {
    unsigned char* data;
    int offset;
    int size;
} RtDataColumn;

typedef struct {
    RtList* source;
    RtDataColumn* columns;
    int len;
    int field_count;
    int built_fields;
    int elem_size;
    int arena;
} RtDataView;

// Kept in program_support.c so the curated -O2 compile of this translation unit
// sees an opaque exported call. If the noreturn body is visible here, Clang
// outlines each failure edge into a private `.cold` helper; extracting only the
// inlinable check then leaves those private helpers undefined.
__attribute__((noreturn)) void data_view_fail(const char* message);
__attribute__((noreturn)) void data_view_access_fail(int reason);

void* data_view_begin(void* list, int field_count, int elem_size) {
    if (!list) data_view_fail("null source list");
    if (field_count <= 0 || elem_size <= 0) data_view_fail("invalid struct layout");

    RtList* source = (RtList*)list;
    RtDataView* view = (RtDataView*)rt_alloc(sizeof(RtDataView));
    view->source = source;
    view->columns = (RtDataColumn*)rt_alloc(sizeof(RtDataColumn) * (size_t)field_count);
    view->len = source->len;
    view->field_count = field_count;
    view->built_fields = 0;
    view->elem_size = elem_size;
    view->arena = rt_arena_slot();
    for (int i = 0; i < field_count; i++) {
        view->columns[i].data = 0;
        view->columns[i].offset = 0;
        view->columns[i].size = 0;
    }
    return view;
}

void data_view_add_column(void* vp, int field_index, int offset, int size) {
    RtDataView* view = (RtDataView*)vp;
    if (!view || !view->source) data_view_fail("column added outside construction");
    if (field_index < 0 || field_index >= view->field_count) data_view_fail("field index out of range");
    if (offset < 0 || size <= 0 || offset + size > view->elem_size) {
        data_view_fail("field layout outside element");
    }
    RtDataColumn* column = &view->columns[field_index];
    if (column->data) data_view_fail("field column added twice");

    column->offset = offset;
    column->size = size;
    if (view->len > 0) {
        column->data = (unsigned char*)rt_alloc((size_t)view->len * (size_t)size);
        for (int i = 0; i < view->len; i++) {
            unsigned char* row = view->source->elem_size
                ? (unsigned char*)view->source->data + (size_t)i * (size_t)view->source->elem_size
                : (unsigned char*)view->source->data[i];
            if (!row) data_view_fail("null row in source list");
            memcpy(column->data + (size_t)i * (size_t)size,
                   row + (size_t)offset,
                   (size_t)size);
        }
    }
    view->built_fields = view->built_fields + 1;
}

void data_view_finish(void* vp) {
    RtDataView* view = (RtDataView*)vp;
    if (!view || !view->source) data_view_fail("conversion already finished");
    if (view->built_fields != view->field_count) data_view_fail("not all field columns were built");
    list_release(view->source);
    view->source = 0;
}

int data_view_len(void* vp) {
    RtDataView* view = (RtDataView*)vp;
    return view ? view->len : 0;
}

// M4.3b. Validate the index once when the compiler forms the two-word element
// descriptor. Every field projection can then be a branch-free column lookup;
// the descriptor keeps the owning handle rather than an interior pointer.
void data_view_check_index(void* vp, int index) {
    RtDataView* view = (RtDataView*)vp;
    if (!view || view->source) data_view_access_fail(1);
    if (index < 0 || index >= view->len) data_view_access_fail(2);
}

// Ready-view metadata is immutable until the consuming release/materialisation.
// `const` exposes that language rule to non-curated builds too. The curated
// module additionally marks the two metadata loads invariant before this body
// is inlined, allowing LICM and vectorisation without executable assumptions.
__attribute__((const)) void* data_view_column(void* vp, int field_index) {
    RtDataView* view = (RtDataView*)vp;
    return view->columns[field_index].data;
}

void data_view_release(void* vp) {
    if (!vp) return;
    RtDataView* view = (RtDataView*)vp;
    if (view->source) list_release(view->source);
    if (view->arena) return;
    for (int i = view->field_count - 1; i >= 0; i--) {
        if (view->columns[i].data) rt_free(view->columns[i].data);
    }
    rt_free(view->columns);
    rt_free(view);
}

void* data_view_to_list(void* vp) {
    RtDataView* view = (RtDataView*)vp;
    if (!view || view->source) data_view_fail("view is not ready for materialisation");

    RtList* rows =
        (RtList*)list_new_with_capacity_inline(view->len, view->elem_size);
    for (int i = 0; i < view->len; i++) {
        unsigned char* row = (unsigned char*)list_push_slot(rows, view->elem_size);
        memset(row, 0, (size_t)view->elem_size);
        for (int field = 0; field < view->field_count; field++) {
            RtDataColumn* column = &view->columns[field];
            memcpy(row + (size_t)column->offset,
                   column->data + (size_t)i * (size_t)column->size,
                   (size_t)column->size);
        }
    }
    data_view_release(view);
    return rows;
}

// M4.1 -- handle-based List slices (SPEC 8.4)
//
// A Slice<T> is emitted as `{ RtList*, offset, length }` in Prismio code. The C
// runtime never owns or stores that aggregate; it receives its fields at the
// point of construction/access. Keeping the handle rather than `data + offset`
// is what makes a view survive list growth: every operation resolves the list's
// current data block after any reallocations have happened.
void prismio_slice_check(int available, int start, int end) {
    if (available < 0 || start < 0 || end < start || end > available) {
        fprintf(stderr,
                "runtime error: slice range [%d..<%d] is outside collection length %d\n",
                start, end, available);
        exit(1);
    }
}

// `v[a..b]`. The compiler lowers it to the half-open range [a, b+1), so `end` is
// one past what the program wrote; the message names the range as written. A
// separate symbol rather than a fourth argument: a compiler built from the seed
// still emits three-argument calls to prismio_slice_check.
void prismio_slice_check_inclusive(int available, int start, int end) {
    if (available < 0 || start < 0 || end < start || end > available) {
        fprintf(stderr,
                "runtime error: slice range [%d..%lld] is outside collection length %d\n",
                start, (long long)end - 1, available);
        exit(1);
    }
}

static int list_slice_index(void* lp, int offset, int length, int index) {
    if (!lp) {
        fprintf(stderr, "runtime error: slice refers to a null List handle\n");
        exit(1);
    }
    RtList* l = (RtList*)lp;
    long long actual = (long long)offset + (long long)index;
    if (offset < 0 || length < 0 || index < 0 || index >= length
        || actual < 0 || actual >= l->len) {
        fprintf(stderr,
                "runtime error: slice index %d is outside view [%d..<%d] of collection length %d\n",
                index, offset, offset + length, l->len);
        exit(1);
    }
    return (int)actual;
}

void* list_slice_get(void* lp, int offset, int length, int index) {
    return list_get(lp, list_slice_index(lp, offset, length, index));
}

void* list_slice_get_inline(void* lp, int offset, int length, int index) {
    return list_get_inline(lp, list_slice_index(lp, offset, length, index));
}

// Beside its siblings rather than beside list_get_inline_scalar, because
// list_slice_index is static and defined here.
unsigned long long list_slice_get_inline_scalar(void* lp, int offset, int length,
                                                int index, int elem_size) {
    return list_get_inline_scalar(lp, list_slice_index(lp, offset, length, index),
                                  elem_size);
}

void list_slice_set_inline_scalar(void* lp, int offset, int length, int index,
                                  unsigned long long bits, int elem_size) {
    list_set_inline_scalar(lp, list_slice_index(lp, offset, length, index), bits,
                           elem_size);
}

void list_slice_set(void* lp, int offset, int length, int index, void* value) {
    list_set(lp, list_slice_index(lp, offset, length, index), value);
}

void list_slice_set_inline(void* lp, int offset, int length, int index, void* value) {
    list_set_inline(lp, list_slice_index(lp, offset, length, index), value);
}

void* list_slice_str_data(void* lp, int offset, int length, int index) {
    return list_str_data(lp, list_slice_index(lp, offset, length, index));
}

long long list_slice_str_word(void* lp, int offset, int length, int index) {
    return list_str_word(lp, list_slice_index(lp, offset, length, index));
}

void list_slice_set_str(void* lp, int offset, int length, int index, void* raw,
                        long long word) {
    list_set_str(lp, list_slice_index(lp, offset, length, index), raw, word);
}

// LAYOUT 2 -- the measured access profile
// These counters exist only in a workload driver: an instrumented build the
// compiler produces, runs and throws away (LAYOUT 3.2). A shipped program never
// calls any of them, which is why they are compiled unconditionally rather than
// behind a -D like PRISMIO_AIF_VERIFY. That define was needed because verify
// changes allocation *pairing* and both ends have to swap together; profiling
// changes nothing at all, it only counts, so a second runtime compile mode would
// buy nothing and would be one more thing that can be half-applied.
// **W4 is what this arrangement is for.** "Two builds with different profiles
// SHALL produce behaviourally identical programs" is not enforced here by
// checking anything -- it holds because the profile reaches codegen only through
// the layout search, and the shipped binary contains no call to any function
// below. The instrumented binary is a different artifact with a different main.
// The counters are deliberately unsynchronised. A workload runs single-threaded
// by construction (the driver is generated, and the corpus is single-threaded);
// if that stops being true this is the line that breaks, and it should become a
// per-task table merged at the end rather than a lock, so the measurement does
// not serialise the thing it is measuring.

#define RT_PROF_SLOTS 8192

typedef struct {
    const char* type;
    const char* field;
    long long   reads;
    long long   writes;
    long long   lo;
    long long   hi;
    int         has_range;
    int         used;
} RtProfField;

typedef struct {
    const char* type;
    long long   allocs;
    long long   live;
    long long   peak_live;
    int         used;
} RtProfType;

static RtProfField g_prof_fields[RT_PROF_SLOTS];
static RtProfType  g_prof_types[RT_PROF_SLOTS];

// `setup` runs with this at 0 and `measure` with it at 1, which is the whole of
// LAYOUT 3.1's "setup is excluded". It is a counter rather than a flag so a
// nested measure region -- which the grammar does not have today -- could not
// switch it off early.
static int g_prof_depth = 0;

static unsigned rt_prof_hash(const char* a, const char* b) {
    unsigned h = 2166136261u;
    for (const char* p = a; p && *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }
    h ^= '.'; h *= 16777619u;
    for (const char* p = b; p && *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }
    return h;
}

// Linear probing, and a full table drops counts rather than growing. Dropping is
// the right failure here: a profile is an estimate consumed by a cost model, and
// a rehash in the middle of a measured region would cost more than the sample is
// worth. RT_PROF_SLOTS is 8192 against a corpus whose largest program has 34
// (type, field) pairs, so the table is three orders of magnitude oversized; if it
// ever fills, the dropped counts make the profile wrong in the *conservative*
// direction -- a field that looks colder than it is stays where the source put it.
static RtProfField* rt_prof_slot(const char* type, const char* field) {
    unsigned h = rt_prof_hash(type, field) & (RT_PROF_SLOTS - 1);
    for (int probe = 0; probe < RT_PROF_SLOTS; probe++) {
        RtProfField* s = &g_prof_fields[(h + probe) & (RT_PROF_SLOTS - 1)];
        if (!s->used) {
            s->used = 1;
            s->type = type;
            s->field = field;
            return s;
        }
        if (strcmp(s->type, type) == 0 && strcmp(s->field, field) == 0) return s;
    }
    return 0;
}

static RtProfType* rt_prof_type_slot(const char* type) {
    unsigned h = rt_prof_hash(type, "") & (RT_PROF_SLOTS - 1);
    for (int probe = 0; probe < RT_PROF_SLOTS; probe++) {
        RtProfType* s = &g_prof_types[(h + probe) & (RT_PROF_SLOTS - 1)];
        if (!s->used) {
            s->used = 1;
            s->type = type;
            return s;
        }
        if (strcmp(s->type, type) == 0) return s;
    }
    return 0;
}

void rt_profile_begin(void) { g_prof_depth++; }
void rt_profile_end(void)   { if (g_prof_depth > 0) g_prof_depth--; }

void rt_profile_field(const char* type, const char* field, int is_write) {
    if (!g_prof_depth) return;
    RtProfField* s = rt_prof_slot(type, field);
    if (!s) return;
    if (is_write) s->writes++; else s->reads++;
}

// LAYOUT 2.1 marks `range` **dynamic only**, and this is why: it is the observed
// value range, which no amount of reading the source supplies. It is also the
// only input bit-packing has -- without a workload there is nothing to pack
// against, which is why the packing dimension could not be searched before now.
//
// Recorded on writes only. A read observes a value some write already put there,
// so counting reads would weight the range by how often a field is looked at
// rather than by what it can hold.
void rt_profile_range(const char* type, const char* field, long long value) {
    if (!g_prof_depth) return;
    RtProfField* s = rt_prof_slot(type, field);
    if (!s) return;
    if (!s->has_range) {
        s->has_range = 1;
        s->lo = value;
        s->hi = value;
        return;
    }
    if (value < s->lo) s->lo = value;
    if (value > s->hi) s->hi = value;
}

void rt_profile_alloc(const char* type) {
    if (!g_prof_depth) return;
    RtProfType* s = rt_prof_type_slot(type);
    if (!s) return;
    s->allocs++;
    s->live++;
    if (s->live > s->peak_live) s->peak_live = s->live;
}

// `live` is decremented wherever the object is released. It is best-effort by
// construction: a value reclaimed with its arena is never individually freed, so
// peak_live reads as the high-water of *allocations* for arena-served types
// rather than of live instances. LAYOUT 2.1 wants peak live instances; this
// over-reports it, which biases mu_for toward a larger footprint and therefore
// toward the layout that touches fewer bytes. Conservative in the direction that
// matters, and recorded here rather than presented as exact.
void rt_profile_release(const char* type) {
    if (!g_prof_depth) return;
    RtProfType* s = rt_prof_type_slot(type);
    if (!s) return;
    if (s->live > 0) s->live--;
}

// LAYOUT 2.2's format, sorted, so two runs of the same workload produce
// byte-identical files and the profile can be diffed and checked in.
static int rt_prof_field_cmp(const void* a, const void* b) {
    const RtProfField* x = *(const RtProfField* const*)a;
    const RtProfField* y = *(const RtProfField* const*)b;
    int c = strcmp(x->type, y->type);
    return c ? c : strcmp(x->field, y->field);
}

static int rt_prof_type_cmp(const void* a, const void* b) {
    const RtProfType* x = *(const RtProfType* const*)a;
    const RtProfType* y = *(const RtProfType* const*)b;
    return strcmp(x->type, y->type);
}

int rt_profile_dump(const char* path, const char* workload, int runs) {
    FILE* f = fopen(path, "w");
    if (!f) return 1;

    fprintf(f, "aif-profile 1\n");
    fprintf(f, "source      workload:%s\n", workload ? workload : "?");
    fprintf(f, "runs        %d\n", runs);
    fprintf(f, "#\n# type              allocs      live\n");

    RtProfType* types[RT_PROF_SLOTS];
    int ntypes = 0;
    for (int i = 0; i < RT_PROF_SLOTS; i++) {
        if (g_prof_types[i].used) types[ntypes++] = &g_prof_types[i];
    }
    qsort(types, (size_t)ntypes, sizeof(types[0]), rt_prof_type_cmp);
    for (int i = 0; i < ntypes; i++) {
        fprintf(f, "type  %-16s %10lld %9lld\n",
                types[i]->type, types[i]->allocs, types[i]->peak_live);
    }

    fprintf(f, "#\n# type.field         reads       writes    range\n");
    RtProfField* fields[RT_PROF_SLOTS];
    int nfields = 0;
    for (int i = 0; i < RT_PROF_SLOTS; i++) {
        if (g_prof_fields[i].used) fields[nfields++] = &g_prof_fields[i];
    }
    qsort(fields, (size_t)nfields, sizeof(fields[0]), rt_prof_field_cmp);
    for (int i = 0; i < nfields; i++) {
        RtProfField* s = fields[i];
        if (s->has_range) {
            fprintf(f, "field %s.%-14s %10lld %10lld %lld..%lld\n",
                    s->type, s->field, s->reads, s->writes, s->lo, s->hi);
        } else {
            fprintf(f, "field %s.%-14s %10lld %10lld -\n",
                    s->type, s->field, s->reads, s->writes);
        }
    }

    fclose(f);
    return 0;
}

// W3. Every extern the workload's module declares that the Prismio runtime does
// not itself define is replaced by a stub with this body, rather than linked
// against whatever libc happens to export. A workload that calls `system` or
// `fopen` is not reproducible, so it is not a workload -- but refusing to build
// it would fail the build, which W2 forbids. Warning and returning zero is the
// third option and the one the clause asks for.
//
// Warns once per symbol. A stubbed call inside the measured loop would otherwise
// print millions of lines and turn a diagnostic into the dominant cost of the
// run.
#define RT_STUB_WARNED_MAX 64
static const char* g_stub_warned[RT_STUB_WARNED_MAX];
static int g_stub_warned_n = 0;

long long rt_workload_stub(const char* name) {
    for (int i = 0; i < g_stub_warned_n; i++) {
        if (strcmp(g_stub_warned[i], name) == 0) return 0;
    }
    if (g_stub_warned_n < RT_STUB_WARNED_MAX) {
        g_stub_warned[g_stub_warned_n++] = name;
    }
    fprintf(stderr,
            "warning: workload called `%s`, which the build sandbox does not provide; "
            "it returned 0\n", name);
    return 0;
}

// F16 and BF16 conversions for Windows x86-64, where the target has no half-precision
// hardware and LLVM lowers every conversion to a compiler-rt call. A Linux link finds
// these in libgcc and a macOS or arm64 one needs none, but `link.exe` is given no
// builtins library, so `toString` on an F16 failed with an unresolved `__extendhfsf2`
// (test_326_number_text, CI 2026-11-10). Nothing in a program's IR names them -- the
// call is made by instruction selection, after the runtime has been merged -- so two
// things keep them: `used` makes them roots of the merge, which links only what the
// program declares plus what `llvm.used` names, and `internalize_executable` leaves
// them external. The linker's /OPT:REF can still drop them from a program that
// converts nothing.
//
// Every conversion to a narrow type rounds to nearest, ties to even, from the exact
// source value: a float widens to double without loss, so one routine serves both, and
// BF16 is rounded from the double itself rather than through a float, which would round
// twice. A NaN stays a NaN with its top payload bits and the quiet bit set.
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64)) && !defined(PRISMIO_FREESTANDING)
static uint16_t narrow_from_double(double value, int mantissa_bits, int exponent_bits) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    uint16_t sign = (uint16_t)((bits >> 48) & 0x8000u);
    int exponent = (int)((bits >> 52) & 0x7ff);
    uint64_t mantissa = bits & 0xfffffffffffffull;
    int infinity = (1 << exponent_bits) - 1;
    if (exponent == 0x7ff) {
        uint16_t payload = mantissa ? (uint16_t)((1u << (mantissa_bits - 1)) | (mantissa >> (52 - mantissa_bits))) : 0;
        return (uint16_t)(sign | (infinity << mantissa_bits) | payload);
    }
    int biased = exponent - 1023 + ((1 << (exponent_bits - 1)) - 1);
    if (biased >= infinity) return (uint16_t)(sign | (infinity << mantissa_bits));
    uint64_t full = mantissa | (exponent ? (1ull << 52) : 0);
    int shift = 52 - mantissa_bits + (biased < 1 ? 1 - biased : 0);
    if (shift > 53) return sign;
    uint64_t kept = full >> shift;
    uint64_t rest = full & ((1ull << shift) - 1);
    uint64_t half = 1ull << (shift - 1);
    if (rest > half || (rest == half && (kept & 1))) kept++;
    // The exponent field of a normal number is added, not or-ed: rounding up out of the
    // top of the mantissa carries into it, and out of the top exponent into infinity.
    uint32_t base = biased < 1 ? 0 : (uint32_t)(biased - 1) << mantissa_bits;
    return (uint16_t)(sign | (base + (uint32_t)kept));
}

static float float_from_half(uint16_t half) {
    uint32_t sign = (uint32_t)(half & 0x8000u) << 16;
    uint32_t exponent = (half >> 10) & 0x1f;
    uint32_t mantissa = half & 0x3ff;
    uint32_t bits;
    if (exponent == 0x1f) {
        bits = sign | 0x7f800000u | (mantissa << 13) | (mantissa ? 0x400000u : 0);
    } else if (exponent) {
        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    } else if (mantissa) {
        int lead = 0;
        while (!(mantissa & 0x400)) { mantissa <<= 1; lead++; }
        bits = sign | ((uint32_t)(113 - lead) << 23) | ((mantissa & 0x3ff) << 13);
    } else {
        bits = sign;
    }
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static uint16_t half_bits(_Float16 value) { uint16_t bits; memcpy(&bits, &value, 2); return bits; }
static _Float16 half_from_bits(uint16_t bits) { _Float16 value; memcpy(&value, &bits, 2); return value; }
static __bf16 bfloat_from_bits(uint16_t bits) { __bf16 value; memcpy(&value, &bits, 2); return value; }

__attribute__((used)) float __extendhfsf2(_Float16 value) { return float_from_half(half_bits(value)); }
__attribute__((used)) double __extendhfdf2(_Float16 value) { return (double)float_from_half(half_bits(value)); }
__attribute__((used)) _Float16 __truncsfhf2(float value) { return half_from_bits(narrow_from_double(value, 10, 5)); }
__attribute__((used)) _Float16 __truncdfhf2(double value) { return half_from_bits(narrow_from_double(value, 10, 5)); }
__attribute__((used)) __bf16 __truncsfbf2(float value) { return bfloat_from_bits(narrow_from_double(value, 7, 8)); }
__attribute__((used)) __bf16 __truncdfbf2(double value) { return bfloat_from_bits(narrow_from_double(value, 7, 8)); }
#endif

// 128-bit division for Windows, where `link.exe` is given no builtins library either:
// `Int128` and `UInt128` `/` and `%` lower to `__divti3` and its three siblings, and
// test_409_integer_edges failed to link with them unresolved (CI 2026-12-09). Clang's
// `__int128` has the calling convention LLVM expects of these on Windows (arguments by
// reference, the result in a vector register on x86-64), which is why they are written
// in C. The arithmetic below uses no `/` or `%` on 128-bit values: that would be a call
// to the very function being defined.
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__)) && !defined(PRISMIO_FREESTANDING)
typedef unsigned __int128 rt_u128;
typedef __int128 rt_i128;

static rt_u128 udivmod128(rt_u128 n, rt_u128 d, rt_u128 *rem) {
    if ((n >> 64) == 0 && (d >> 64) == 0 && d != 0) {
        uint64_t a = (uint64_t)n, b = (uint64_t)d;
        *rem = a % b;
        return a / b;
    }
    rt_u128 q = 0, r = 0;
    for (int i = 127; i >= 0; i--) {
        int carry = (int)(r >> 127);
        r = (r << 1) | ((n >> i) & 1);
        if (carry || r >= d) {
            r -= d;
            q |= (rt_u128)1 << i;
        }
    }
    *rem = r;
    return q;
}

static rt_u128 magnitude128(rt_i128 v) { return v < 0 ? (rt_u128)0 - (rt_u128)v : (rt_u128)v; }

__attribute__((used)) rt_u128 __udivti3(rt_u128 a, rt_u128 b) { rt_u128 r; return udivmod128(a, b, &r); }
__attribute__((used)) rt_u128 __umodti3(rt_u128 a, rt_u128 b) { rt_u128 r; udivmod128(a, b, &r); return r; }
__attribute__((used)) rt_i128 __divti3(rt_i128 a, rt_i128 b) {
    rt_u128 r;
    rt_u128 q = udivmod128(magnitude128(a), magnitude128(b), &r);
    return (a < 0) != (b < 0) ? (rt_i128)((rt_u128)0 - q) : (rt_i128)q;
}
__attribute__((used)) rt_i128 __modti3(rt_i128 a, rt_i128 b) {
    rt_u128 r;
    udivmod128(magnitude128(a), magnitude128(b), &r);
    return a < 0 ? (rt_i128)((rt_u128)0 - r) : (rt_i128)r;
}
#endif
