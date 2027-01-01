// Prismio backend built on the real LLVM C API.
// This is the replacement for llvm-bridge.c, which assembled LLVM IR as text in
// fixed-size buffers. Both implement the same ir_* surface declared in
// src/bridge.psm, so exactly one is linked into the compiler and the frontend
// does not know which. Select this one with:
//     clang -DPRISMIO_BACKEND_LLVM_API ...   (and link LLVM-C)
// Why this exists at all, beyond tidiness: the text emitter could only be
// checked by llc's parser after the fact, so a malformed instruction surfaced as
// a parse error pointing at generated IR rather than at the code that built it.
// Here LLVMVerifyModule runs before anything is written, the IRBuilder refuses
// to construct type-incorrect instructions in the first place, and constants are
// folded as they are built. It is also the prerequisite for a custom memory
// model: allocation is a policy hook here (see "memory model" below) instead of
// a hardcoded `call ptr @malloc` spelled out in the frontend.
// How values cross the FFI
// Prismio has no pointer type, so the frontend passes everything as String. The
// compiler already relies on this for AST nodes (ptr_to_node/node_to_ptr). Here
// a value is a *handle string*, and every function that accepts a value resolves
// it through resolve_value():
//     "$$v12"      -> g_values[12], an LLVMValueRef produced by an earlier call
//     "%p_argc"    -> a parameter of the function being built, looked up by name
//     "%x"         -> a named alloca in the current function
//     anything else -> a literal constant, parsed according to the type argument
// The literal case is what lets the existing frontend keep passing "0", "42",
// "true" and "null" straight through without being rewritten first. '$' cannot
// appear in a Prismio identifier, so a handle can never collide with user text.
// Status: this is the only backend. llvm-bridge.c has been deleted.
// The compiler self-hosts on this backend to a fixed point and passes the full
// test suite. src/ir.psm no longer emits any IR text -- struct literals, member
// access, array literals, indexing, string literals and struct type definitions
// all go through the typed builders below.
// ir_append() is kept as a loud failure rather than removed. Nothing calls it,
// and nothing should: it is the guard that stops raw text creeping back in,
// where it would silently produce a module with instructions missing.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "prismio_llvm.h"

#ifndef PRISMIO_LLVM_BRIDGE
#include "macho_section.h"
#endif

#ifdef _WIN32
// Lean, for the reason prismio_platform.h gives. Only the thread calls below.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#include "prismio_runtime.h"

// The JIT defines the symbol `free` as this process's own (`allocator[]` in the JIT
// runner), the one place this file needs the bare name; it is taken before the poison.
static void (*const libc_free_fn)(void *) = free;

// Every libc `free`/`realloc` in this file is spelled `tmp_free`/`tmp_realloc` (prismio_runtime.h),
// because a block from the allocator seam must reach `rt_free` instead. See docs/ALLOCATOR_PLAN.md.
#pragma GCC poison free realloc

// The value and block tables are indexed by a counter that runs for the whole
// module, so their old fixed sizes were a ceiling on *program size* rather than
// on anything a single function could do: a 922 KB source stopped with
// `value table exhausted`, which is the first hard limit anyone has hit here.
// They grow now, the way every table in src/symbols/ does and for the reason
// stated there. These two names are the initial capacity, not a maximum.
#define INITIAL_VALUES 65536
#define INITIAL_LABELS 16384
// Per *function*, unlike the two above -- ir_function_body_start() resets both
// counts -- so this one is a bound on how many locals or parameters one function
// may have, and 4096 of either is not a program anyone is writing.
#define MAX_NAMED 4096
#define MAX_CALL_DEPTH 64
#define MAX_CALL_ARGS 64
#define MAX_PENDING_PARAMS 64
#define NAME_LEN 128
// A function's symbol is a mangled name -- the method, then every parameter's
// type -- and a method on a model type with four struct parameters is already
// past 128 bytes: `lowerNativeBlock__Struct_UmsProjectModel_..._List_Struct_UmsDiagnostic`
// is 128. The definition used to be copied into a NAME_LEN buffer, the call site
// was not, and the two symbols differed in their last byte: an undefined symbol
// at link time naming a function that plainly exists. So a function name has
// its own, larger buffer, and anything copied into a fixed buffer that would not
// fit is a backend error rather than a silently different name.
#define FN_NAME_LEN 1024

static LLVMContextRef g_ctx;
static LLVMModuleRef g_module;
static LLVMBuilderRef g_builder;
// Second builder, used only for allocas. They must land in the entry block no
// matter where codegen currently is, or a `let` inside a loop body would grow
// the stack on every iteration.
static LLVMBuilderRef g_alloca_builder;
static LLVMBasicBlockRef g_entry_block;
static int g_initialized;

static LLVMValueRef *g_values;
static int g_value_count;
static int g_value_capacity;

// Blocks are reserved before they are created: the frontend asks for a label
// number, branches to it, and only later says "the block starts here". So a slot
// is handed out immediately and the LLVMBasicBlockRef is materialised on first
// use.
static LLVMBasicBlockRef *g_blocks;
static int g_label_count;
static int g_label_capacity;

typedef struct {
    char name[NAME_LEN];
    LLVMValueRef value;
    LLVMTypeRef type; // allocated type, for load/GEP
} NamedValue;

static NamedValue g_allocas[MAX_NAMED];
static int g_alloca_count;
static NamedValue g_params[MAX_PENDING_PARAMS];
static int g_param_count;

// Function currently being built.
static LLVMValueRef g_function;
static char g_pending_fn_name[FN_NAME_LEN];
static LLVMTypeRef g_pending_ret;
static LLVMTypeRef g_pending_params[MAX_PENDING_PARAMS];
static char g_pending_param_names[MAX_PENDING_PARAMS][NAME_LEN];
static int g_pending_param_count;
static int g_declaring; // 1 while building a `declare`, 0 for a definition

// A function declared `-> Array<T, N>` hands its elements back by value, which for
// a large array LLVM cannot do cheaply: it has to split a first-class `[N x T]`
// return into one value per element before it demotes the return to an out
// pointer, and that work grows faster than N (a million-byte array took 21 s to
// compile at 32,000 Ints and 2 s at 16,000). So a large one is returned through
// a hidden first parameter, `ptr sret([N x T])`, that the caller points at a frame
// slot of its own -- the lowering LLVM would reach anyway, without the detour. It
// is decided from the array's key alone, so a definition, a forward `declare` and
// every call site agree without being told.
#define SRET_ARRAY_MIN_BYTES 4096
static int g_pending_sret;          // the function being begun returns through a pointer
static LLVMTypeRef g_pending_sret_ty;
static LLVMValueRef g_cur_sret;     // the definition being built: its out pointer, else NULL

// Call being assembled.
typedef struct {
    LLVMValueRef args[MAX_CALL_ARGS];
    // FFI 5.2 `borrow`, per argument: the contract table (developers.prismio.org/
    // runtime/supported-surface) defines it as "the callee reads the argument and
    // does not retain it", which is exactly what
    // LLVM spells `readonly nocapture`. Recorded here and applied to the call in
    // ir_call_end.
    int borrow[MAX_CALL_ARGS];
    // NUL-terminated copies made for this call and owned by it. A view has no
    // terminator of its own, so one is made on the way into C and released on the
    // way out -- see ir_call_arg_cstr. Null entries are the common case and
    // `rt_free` takes them.
    LLVMValueRef temps[MAX_CALL_ARGS];
    int temp_count;
    int count;
} CallFrame;
static CallFrame g_calls[MAX_CALL_DEPTH];
static int g_call_depth;

static int g_has_returned;

// Memory model policy
// Object allocation is deliberately indirect. The frontend asks for "an object
// of this struct type" and this layer decides what that means, so swapping
// malloc for an arena, a refcounting allocator, or anything else is a change
// here and not a change to codegen.

// **Both halves are the runtime's seam.** `rt_free` has always been: a release emitted
// as libc `free` would hand the allocator behind the seam a block it never gets back
// (1.85x on `tokenization` when that allocator was a small-block recycler). Object
// allocation joined it in the allocator rollout (docs/ALLOCATOR_PLAN.md, stage 2), so
// a struct box comes from the same small-block allocator the release returns it to.
//
// It was tried once before and reverted, and the reason is still the thing to keep:
// `malloc` is a name LLVM's TargetLibraryInfo knows, so a call to it carries `noalias`,
// `allocsize` and inaccessible-memory-only for free, while an opaque `rt_base_alloc`
// must be assumed to clobber everything -- `tree_traversal` read 0.88x. What makes the
// seam free now is tag_alloc_callsite, which says those facts on every call site
// (they do not survive on the declaration: the runtime's definition replaces it at
// link time). Without them `arena_bump` regresses 1.52x (77 -> 117 ms: its `Arena`
// struct stops being promoted to registers once the allocation is opaque).
//
// Under `--verify` both are overridden together with the ledger's own pair
// (src/driver/compile.psm), which is the discipline that actually matters here:
// the two halves of one *pairing* swap together or neither does.
static char g_alloc_fn[NAME_LEN] = "rt_base_alloc";
static char g_free_fn[NAME_LEN] = "rt_free";

// Pointer-sized integer for the current target, in LLVM spelling. Set once per
// module from the front end's irPtrIntType(); i64 on every target so far.
// Determines the width of the size argument passed to the allocator.
static char g_ptr_int[16] = "i64";

void ir_set_pointer_int_type(const char *t) {
    if (t && *t) {
        strncpy(g_ptr_int, t, sizeof(g_ptr_int) - 1);
        g_ptr_int[sizeof(g_ptr_int) - 1] = '\0';
    }
}

void ir_set_alloc_function(const char *name) {
    if (name && *name) {
        strncpy(g_alloc_fn, name, NAME_LEN - 1);
        g_alloc_fn[NAME_LEN - 1] = '\0';
    }
}

void ir_set_free_function(const char *name) {
    if (name && *name) {
        strncpy(g_free_fn, name, NAME_LEN - 1);
        g_free_fn[NAME_LEN - 1] = '\0';
    }
}

const char *ir_get_alloc_function(void) { return g_alloc_fn; }
const char *ir_get_free_function(void) { return g_free_fn; }

// The LLVM actually loaded, for `prismio --version`. Reported rather than
// hardcoded so a version mismatch is visible without having to trigger it.
const char *ir_llvm_version(void) {
    static char buf[32];
    unsigned major = 0, minor = 0, patch = 0;
    LLVMGetVersion(&major, &minor, &patch);
    snprintf(buf, sizeof(buf), "%u.%u.%u", major, minor, patch);
    return buf;
}

static void backend_fail(const char *what, const char *detail) {
    fprintf(stderr, "internal backend error: %s", what);
    if (detail) fprintf(stderr, " (%s)", detail);
    fprintf(stderr, "\n");
    exit(1);
}

// Doubling, and the allocation is kept across ir_reset() -- a second module in
// one process is bootstrap, and it needs the same room the first one did.
static void grow_table(void **items, int *capacity, int wanted, size_t item_size,
                       int initial, const char *what) {
    if (wanted < *capacity) return;
    int next = *capacity ? *capacity * 2 : initial;
    while (next <= wanted) next *= 2;
    void *grown = tmp_realloc(*items, (size_t)next * item_size);
    if (!grown) backend_fail("out of memory growing", what);
    // New slots are zeroed: block_for() reads a slot to decide whether the block
    // has been materialised, and ir_get_label() only clears the one it hands out.
    memset((char *)grown + (size_t)*capacity * item_size, 0,
           (size_t)(next - *capacity) * item_size);
    *items = grown;
    *capacity = next;
}

static int intern_value(LLVMValueRef v) {
    grow_table((void **)&g_values, &g_value_capacity, g_value_count,
               sizeof(LLVMValueRef), INITIAL_VALUES, "the value table");
    g_values[g_value_count] = v;
    return g_value_count++;
}

const char *ir_get_temp_name(int id) {
    char *out = (char *)rt_base_alloc(32);
    snprintf(out, 32, "$$v%d", id);
    return out;
}

const char *ir_get_label_name(int id) {
    char *out = (char *)rt_base_alloc(32);
    snprintf(out, 32, "label_%d", id);
    return out;
}

// Reserves a slot without an instruction behind it yet.
int ir_get_temp(void) { return intern_value(NULL); }

static LLVMTypeRef named_struct(const char *name);

// The numeric scalar keys, answered in one place so the type table, the constant
// reader, the debug-info table and the flat-layout test cannot disagree about which
// spellings exist.
//
// An integer is `iN` for any N from 1 to LLVM's limit (`Int<N>` and `UInt<N>` in
// the language; the key does not carry signedness, which only operations have).
// A float is one of LLVM's five IEEE-style names: `half`, `bfloat`, `float`,
// `double` and `fp128` (F16, BF16, F32, F64, F128).
static unsigned key_int_width(const char *t) {
    if (!t || t[0] != 'i' || t[1] < '1' || t[1] > '9') return 0;
    unsigned long w = 0;
    for (const char *c = t + 1; *c; c++) {
        if (*c < '0' || *c > '9') return 0;
        w = w * 10 + (unsigned long)(*c - '0');
        if (w > 8388608UL) return 0;
    }
    return (unsigned)w;
}

static LLVMTypeRef float_type_from_key(const char *t) {
    if (!t) return NULL;
    if (strcmp(t, "double") == 0) return LLVMDoubleTypeInContext(g_ctx);
    if (strcmp(t, "float") == 0) return LLVMFloatTypeInContext(g_ctx);
    if (strcmp(t, "half") == 0) return LLVMHalfTypeInContext(g_ctx);
    if (strcmp(t, "bfloat") == 0) return LLVMBFloatTypeInContext(g_ctx);
    if (strcmp(t, "fp128") == 0) return LLVMFP128TypeInContext(g_ctx);
    return NULL;
}

static int key_is_scalar_number(const char *t) {
    return key_int_width(t) != 0 || float_type_from_key(t) != NULL;
}

// Maps the frontend's type keys ("i32", "double", "ptr", "struct:Foo") onto
// LLVM types. Unknown keys are a hard error rather than a silent i32, which is
// what the text backend defaulted to.
static LLVMTypeRef type_from_key(const char *t) {
    if (!t || !*t) return LLVMVoidTypeInContext(g_ctx);
    if (strcmp(t, "void") == 0) return LLVMVoidTypeInContext(g_ctx);
    unsigned int_bits = key_int_width(t);
    if (int_bits) return LLVMIntTypeInContext(g_ctx, int_bits);
    LLVMTypeRef float_ty = float_type_from_key(t);
    if (float_ty) return float_ty;
    if (strcmp(t, "ptr") == 0 || strcmp(t, "ptrptr") == 0)
        return LLVMPointerTypeInContext(g_ctx, 0);
    if (strncmp(t, "struct:", 7) == 0) return named_struct(t + 7);
    if (t[0] == '%') return named_struct(t + 1);
    // `arr:N:K`, N elements of key K: an array handed back by value from a
    // `-> Array<T, N>` function (irArrayValueKey in src/ir/types.psm), or held
    // in a struct as a field. Every other array is a `ptr` to its first element.
    if (strncmp(t, "arr:", 4) == 0) {
        char *rest = NULL;
        long n = strtol(t + 4, &rest, 10);
        if (!rest || *rest != ':' || n <= 0) backend_fail("malformed array key", t);
        return LLVMArrayType2(type_from_key(rest + 1), (uint64_t)n);
    }
    // `opt:K`, a scalar's `T?`: the present flag and the value, by value. A
    // literal struct, so every `Int?` in a module is the one uniqued type.
    if (strncmp(t, "opt:", 4) == 0) {
        LLVMTypeRef fields[2] = { LLVMInt1TypeInContext(g_ctx), type_from_key(t + 4) };
        return LLVMStructTypeInContext(g_ctx, fields, 2, 0);
    }
    backend_fail("unknown type key", t);
    return NULL;
}

// --- named struct types -----------------------------------------------------

// LAYOUT 6's hot/cold split lives entirely in this table.
//
// `hot_count` is 0 for every type the search left alone, and otherwise the number
// of fields the hot record keeps. The hot record then carries **one extra
// element**, a pointer at index `hot_count`, and `cold` is the separately
// allocated block it points at. That is LAYOUT 5.2.1's *linked* split: one
// pointer still reaches the whole object, which is exactly why this needs no
// handles and why it is emittable today.
//
// Codegen never learns any of it. The frontend emits fields in the order
// `aif_layout_field` hands it -- hot ones first -- and indexes them from 0, so a
// field index below `hot_count` is a GEP into the hot record and one at or above
// it is a load of the link followed by a GEP into `cold`. `ir_struct_field_ptr`
// is the single choke point for field access, which is what keeps the whole
// transform inside this file instead of in a pass over the IR.
typedef struct {
    char name[NAME_LEN];
    LLVMTypeRef type;
    LLVMTypeRef cold;   // NULL unless split
    int hot_count;      // 0 unless split
    int field_count;
    int path_tbaa;
    int null_tag;       // boxed binary enum's empty tag, or 0
    int null_reserved;  // optional or foreign use needs every enum value non-null
    char field_keys[64][NAME_LEN];
} StructType;

static StructType *g_structs;
static int g_struct_count;
static int g_struct_capacity;

static StructType *struct_entry(const char *name) {
    for (int i = 0; i < g_struct_count; i++) {
        if (strcmp(g_structs[i].name, name) == 0) return &g_structs[i];
    }
    grow_table((void **)&g_structs, &g_struct_capacity, g_struct_count,
               sizeof(StructType), 256, "the struct table");
    // Looked up by this copy afterwards, so a truncated one would never match
    // again and the next use would create a second, different type.
    if (strlen(name) >= NAME_LEN) backend_fail("struct type name too long", name);
    // Created opaque; the body is set by ir_struct_type_end().
    LLVMTypeRef ty = LLVMStructCreateNamed(g_ctx, name);
    strncpy(g_structs[g_struct_count].name, name, NAME_LEN - 1);
    g_structs[g_struct_count].name[NAME_LEN - 1] = '\0';
    g_structs[g_struct_count].type = ty;
    g_structs[g_struct_count].cold = NULL;
    g_structs[g_struct_count].hot_count = 0;
    g_structs[g_struct_count].field_count = 0;
    g_structs[g_struct_count].path_tbaa = 1;
    g_structs[g_struct_count].null_tag = 0;
    g_structs[g_struct_count].null_reserved = 0;
    return &g_structs[g_struct_count++];
}

static LLVMTypeRef named_struct(const char *name) { return struct_entry(name)->type; }

static LLVMTypeRef g_struct_fields[64];
static char g_struct_field_keys[64][NAME_LEN];
static int g_struct_field_count;
static char g_struct_building[NAME_LEN];
static int g_struct_split;
// `packed struct`: no padding between fields and an alignment of one. Cleared with
// the split, for the same reason.
static int g_struct_packed;

void ir_struct_type_begin(const char *name) {
    if (strlen(name) >= NAME_LEN) backend_fail("struct type name too long", name);
    strncpy(g_struct_building, name, NAME_LEN - 1);
    g_struct_building[NAME_LEN - 1] = '\0';
    g_struct_field_count = 0;
    // Cleared here as well as in ir_struct_type_end, so a type emitted without a
    // split call cannot inherit the previous type's cut.
    g_struct_split = 0;
    g_struct_packed = 0;
}

void ir_struct_type_field(const char *field_type) {
    if (g_struct_field_count >= 64) backend_fail("too many struct fields", g_struct_building);
    g_struct_fields[g_struct_field_count] = type_from_key(field_type);
    strncpy(g_struct_field_keys[g_struct_field_count], field_type, NAME_LEN - 1);
    g_struct_field_keys[g_struct_field_count][NAME_LEN - 1] = '\0';
    g_struct_field_count++;
}

// How many of the fields just declared stay in the hot record. 0, or a count
// covering the whole field list, means no split. Called between the last
// ir_struct_type_field and ir_struct_type_end.
void ir_struct_type_split(int hot_count) { g_struct_split = hot_count; }

// Called between the last ir_struct_type_field and ir_struct_type_end. A packed
// type is never split: hot/cold needs a link word appended, and a layout fixed to
// the byte is the one thing that must not gain a field.
void ir_struct_type_packed(int on) { g_struct_packed = on ? 1 : 0; }

// `align(n)` on a struct. LLVM carries alignment on storage and not on a type, so the struct is
// given a trailing zero-length array of a vector as wide as `n`: it adds no field a name can reach
// and no bytes, and the type's alignment becomes the vector's, which is its size. The struct's size
// and an array's stride then round up to `n` as C's `aligned(n)` does, and `sizeOf` follows.
static int g_struct_align;
void ir_struct_type_align(int bytes) { g_struct_align = bytes; }

void ir_struct_type_end(void) {
    StructType *s = struct_entry(g_struct_building);
    int hc = g_struct_split;
    int packed = g_struct_packed;
    int align = g_struct_align;
    g_struct_split = 0;
    g_struct_packed = 0;
    g_struct_align = 0;
    if (packed) hc = 0;
    if (align >= 16 && !packed && g_struct_field_count < 64) {
        LLVMTypeRef wide = LLVMVectorType(LLVMInt64TypeInContext(g_ctx), (unsigned)(align / 8));
        g_struct_fields[g_struct_field_count] = LLVMArrayType(wide, 0);
        LLVMStructSetBody(s->type, g_struct_fields, (unsigned)g_struct_field_count + 1, 0);
        s->field_count = g_struct_field_count;
        for (int i = 0; i < g_struct_field_count; i++) {
            strncpy(s->field_keys[i], g_struct_field_keys[i], NAME_LEN - 1);
            s->field_keys[i][NAME_LEN - 1] = '\0';
        }
        s->hot_count = 0;
        s->cold = NULL;
        return;
    }
    s->field_count = g_struct_field_count;
    for (int i = 0; i < g_struct_field_count; i++) {
        strncpy(s->field_keys[i], g_struct_field_keys[i], NAME_LEN - 1);
        s->field_keys[i][NAME_LEN - 1] = '\0';
    }

    if (hc <= 0 || hc >= g_struct_field_count) {
        s->hot_count = 0;
        s->cold = NULL;
        LLVMStructSetBody(s->type, g_struct_fields, (unsigned)g_struct_field_count, packed);
        return;
    }

    char cold_name[NAME_LEN];
    snprintf(cold_name, sizeof(cold_name), "%s.cold", g_struct_building);
    LLVMTypeRef cold = LLVMStructCreateNamed(g_ctx, cold_name);
    LLVMStructSetBody(cold, &g_struct_fields[hc], (unsigned)(g_struct_field_count - hc), 0);

    // The link word is **appended, not prepended**, so field 0 of the hot record
    // is still byte 0 of the object. tests/test_41_punned_slot_bytes.psm reads the
    // first byte of the pointed-to struct and this must not move it.
    LLVMTypeRef hot_fields[65];
    for (int i = 0; i < hc; i++) hot_fields[i] = g_struct_fields[i];
    hot_fields[hc] = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMStructSetBody(s->type, hot_fields, (unsigned)(hc + 1), 0);

    s->hot_count = hc;
    s->cold = cold;
}

static LLVMValueRef lookup_named(NamedValue *table, int count, const char *name,
                                 LLVMTypeRef *out_type) {
    for (int i = 0; i < count; i++) {
        if (strcmp(table[i].name, name) == 0) {
            if (out_type) *out_type = table[i].type;
            return table[i].value;
        }
    }
    return NULL;
}

static LLVMValueRef function_or_stand_in(const char *name);

static LLVMValueRef const_from_text(const char *s, LLVMTypeRef ty) {
    if (!ty) backend_fail("constant with no type", s);
    // `@fn:symbol`: a function's address as a constant, a pointer where the slot is one and
    // the integer the address makes where it is not (`functionAddress` in a static table).
    if (strncmp(s, "@fn:", 4) == 0) {
        LLVMValueRef fn = function_or_stand_in(s + 4);
        if (LLVMGetTypeKind(ty) == LLVMIntegerTypeKind) return LLVMConstPtrToInt(fn, ty);
        return fn;
    }
    // **An aggregate's zero is LLVMConstNull, and nothing else spells it.**
    // A struct literal's omitted `String` field gets `none` as its zero
    // (semaFillOmittedFields), which reached the integer path below with the
    // `{ptr, i64}` pair as its type. LLVMConstInt on a struct is not an error
    // without assertions -- it produced `store i33 0`, five of the sixteen
    // bytes. `Holder.Empty`'s unused `Full` payload kept eleven bytes of
    // whatever was in its stack slot, and `__aif_release_fields_Holder`, which
    // releases the payload whatever the tag, freed that: CI's Windows run of
    // test_92 died with an access violation at exit, where the same bytes
    // happened to be zero on macOS and Linux.
    int kind = (int)LLVMGetTypeKind(ty);
    if (kind == LLVMStructTypeKind || kind == LLVMArrayTypeKind
        || kind == LLVMVectorTypeKind) {
        if (strcmp(s, "0") == 0 || strcmp(s, "null") == 0) return LLVMConstNull(ty);
        backend_fail("non-zero constant of an aggregate type", s);
    }
    if (ty == LLVMDoubleTypeInContext(g_ctx)) return LLVMConstReal(ty, atof(s));
    // Every other float is read as text. `atof` is a double, which cannot carry the
    // 113-bit significand of an `fp128` and would round a `half` twice.
    if (kind == LLVMHalfTypeKind || kind == LLVMBFloatTypeKind
        || kind == LLVMFloatTypeKind || kind == LLVMFP128TypeKind)
        return LLVMConstRealOfString(ty, s);
    if (ty == LLVMPointerTypeInContext(g_ctx, 0)) {
        if (strcmp(s, "null") == 0 || strcmp(s, "0") == 0) return LLVMConstPointerNull(ty);
        backend_fail("non-null pointer constant", s);
    }
    if (strcmp(s, "true") == 0) return LLVMConstInt(ty, 1, 0);
    if (strcmp(s, "false") == 0) return LLVMConstInt(ty, 0, 0);
    // **`strtoll` alone cannot spell the top half of a `U64`.** It saturates at
    // I64_MAX and sets ERANGE, so `let n: U64 = 18446744073709551615` reached
    // LLVM as 9223372036854775807 -- a literal the front end had accepted for
    // the type, quietly becoming a different number. An unsigned literal goes
    // through `strtoull`, which has the range for it; anything with a sign stays
    // on the signed path, where two's complement needs the negative bits.
    // `0x`, `0o`, `0b`. The base is read from the prefix rather than handed to
    // `strtoull` as 0, because that spelling also makes a leading zero octal --
    // `010` would quietly stop being ten.
    const char *digits = s;
    int sign = 0;
    if (*digits == '-' || *digits == '+') {
        sign = (*digits == '-');
        digits++;
    }
    int base = 10;
    if (digits[0] == '0' && digits[1] != '\0') {
        if (digits[1] == 'x' || digits[1] == 'X') { base = 16; digits += 2; }
        else if (digits[1] == 'o' || digits[1] == 'O') { base = 8; digits += 2; }
        else if (digits[1] == 'b' || digits[1] == 'B') { base = 2; digits += 2; }
    }
    // Wider than a machine integer: `strtoull` would stop at 64 bits, so the
    // digits go to LLVM, which reads any width in the radix the prefix named.
    if (kind == LLVMIntegerTypeKind && LLVMGetIntTypeWidth(ty) > 64) {
        char wide[8200];
        size_t n = strlen(digits);
        if (n + 2 > sizeof(wide)) {
            size_t cap = n + 2;
            char *big = (char *)malloc(cap);
            if (!big) backend_fail("out of memory reading a wide constant", s);
            snprintf(big, cap, "%s%s", sign ? "-" : "", digits);
            LLVMValueRef v = LLVMConstIntOfString(ty, big, (uint8_t)base);
            tmp_free(big);
            return v;
        }
        snprintf(wide, sizeof(wide), "%s%s", sign ? "-" : "", digits);
        return LLVMConstIntOfString(ty, wide, (uint8_t)base);
    }
    if (sign) {
        long long magnitude = (long long)strtoull(digits, NULL, base);
        return LLVMConstInt(ty, (unsigned long long)(-magnitude), 1);
    }
    return LLVMConstInt(ty, strtoull(digits, NULL, base), 0);
}

// The single place that turns a frontend string into an LLVMValueRef.
static LLVMValueRef coerce_for(LLVMValueRef v, const char *type_key);

static LLVMValueRef resolve_value(const char *s, const char *type_key) {
    if (!s) backend_fail("null value", NULL);

    if (s[0] == '$' && s[1] == '$' && s[2] == 'v') {
        int idx = atoi(s + 3);
        if (idx < 0 || idx >= g_value_count) backend_fail("value handle out of range", s);
        LLVMValueRef v = g_values[idx];
        if (!v) backend_fail("value handle refers to an unset slot", s);
        return coerce_for(v, type_key);
    }

    if (s[0] == '%') {
        const char *name = s + 1;
        LLVMValueRef v = lookup_named(g_params, g_param_count, name, NULL);
        if (v) return v;
        v = lookup_named(g_allocas, g_alloca_count, name, NULL);
        if (v) return v;
        backend_fail("unknown local name", s);
    }

    // A function falling off its end returns its type's zero, and an array
    // returned by value has no textual constant to spell one with.
    if (type_key && strncmp(type_key, "arr:", 4) == 0 && strcmp(s, "0") == 0) {
        return LLVMConstNull(type_from_key(type_key));
    }
    return const_from_text(s, type_from_key(type_key));
}

// The German-string representation (Umbra, CIDR 2020; the same layout Arrow,
// DuckDB, Velox and Polars call a StringView).
//
// `String` is still the 16-byte `{ptr, i64}` pair. What changed is that the
// length word carries a tag, and a tagged pair holds its bytes rather than an
// address:
//
//     bits  0..30 of field 1 : byte length (up to 2 GiB)
//     bit      31 of field 1 : INLINE
//     bits 32..63 of field 1 : INLINE ? data[8..11] : reserved for the prefix
//     field 0                : INLINE ? data[0..7]  : the data pointer
//
// Twelve inline bytes, which is what German strings get and what the shape of
// this language's own allocations asks for: histogramming `length` at
// `str_with_capacity` over `prismio check src/main.psm` -- 444 798 string
// allocations -- puts 53.3% at four bytes or fewer, 74.6% at eight, and 81.3%
// at twelve. libc++'s 22 reaches 96.5%, but it costs a 24-byte string, and the
// remaining traffic is mostly substrings, which the storage classes this layout
// leaves room for can take to zero rather than to inline.
//
// The tag is at bit 31 rather than 63 so that the whole top half stays data:
// with it at 63 the twelfth byte would have to share, and 11 inline bytes reads
// ~80% instead of 81.3%. It costs one `and` on `__builtin_string_len`.
//
// The long form is bit-for-bit what this compiler emitted before, which is what
// makes the change safe to land in pieces: every producer that has not been
// taught to inline keeps producing exactly what it did, and only a pair that
// says INLINE is read the new way.
#define PRISMIO_STR_INLINE_TAG 0x80000000ULL
#define PRISMIO_STR_INLINE_MAX 12

// The third storage class: a **view**, Umbra's `transient`.
//
// Bit 32, which is data for a short string and unused for a long one, so it is
// only meaningful when INLINE is clear. A view's field 0 is a real pointer into
// somebody else's buffer -- the string it was cut from -- and it owns nothing:
// no allocation on the way in, no release on the way out, and no copy of the
// bytes at all.
//
// Umbra leaves "is that buffer still alive?" to the programmer, with the advice
// to copy if you need the value later. Prismio does not have to: a view is
// produced by `__builtin_string_view`, declared to alias its first argument
// (`aifFfiAliasOf`), so the result carries the base's sites and the ownership
// analysis already keeps the base alive for exactly as long as the view is used.
// That is the whole reason this class is safe here and advisory there.
//
// **A view is not NUL-terminated.** It ends where its length says, in the middle
// of a longer buffer, so it can be read and compared by length but never handed
// to a C function as a `char*` without a copy. That is the cost of the class and
// it is paid at exactly two places: `str_own`, when one enters a container, and
// the FFI boundary.
#define PRISMIO_STR_VIEW_TAG 0x100000000ULL

// Bit 33 is taken: the append path marks an owned long string whose capacity
// grew geometrically (`fatWithLengthFlag(..., 8589934592)` in src/ir/expr.psm,
// `base_is_geometric` in runtime/lang_runtime.c). Owned, so not in UNOWNED.
#define PRISMIO_STR_GEOMETRIC_TAG 0x200000000ULL

// The fourth class: **borrowed**, a NUL-terminated long string this pair does
// not own -- a literal's `.rodata`, or a module-level String's initialiser.
// Bit 34, and like VIEW only meaningful when INLINE is clear. It reads exactly as an owned
// long string does (a pointer to terminated bytes, passed to C as it is); it
// differs only in that nothing releases it, and `str_own` copies it rather than
// adopting it into a container slot that would.
//
// It is what lets a literal sit where owned Strings also sit. A struct field, a
// Vec, a returned String can each hold either, and without the tag their
// release could not tell them apart: AIF had to refuse the release whenever a
// literal could reach it (key_may_be_untracked), which leaked every owned
// String stored there -- `Process()`'s `program: ""` turned off the release of
// every program name assigned after it.
#define PRISMIO_STR_BORROWED_TAG 0x400000000ULL

// Neither an owned heap block nor anything the deallocator can take: INLINE
// dominates, so testing every bit at once is correct even though bits 32 to 34
// are data when INLINE is set.
#define PRISMIO_STR_UNOWNED (PRISMIO_STR_INLINE_TAG | PRISMIO_STR_VIEW_TAG | PRISMIO_STR_BORROWED_TAG)

// A fresh 16-byte scratch slot in the entry block.
//
// **Fresh per call site, deliberately.** One buffer per function would be a
// use-after-overwrite the moment two inline strings are live at once, which
// `a == b` on two short strings does immediately -- both coerce, and the second
// would land on the first. Entry-block allocas are stack slots that LLVM's stack
// colouring merges when their live ranges do not overlap, so the cost of being
// correct here is nothing.
// The same, sized for a view crossing into C. See str_cstr_for_call.
#define PRISMIO_CSTR_SCRATCH 64

static LLVMValueRef str_cstr_scratch_slot(void) {
    LLVMBasicBlockRef here = LLVMGetInsertBlock(g_builder);
    LLVMValueRef first = g_entry_block ? LLVMGetFirstInstruction(g_entry_block) : NULL;
    if (first) LLVMPositionBuilderBefore(g_builder, first);
    else if (g_entry_block) LLVMPositionBuilderAtEnd(g_builder, g_entry_block);
    LLVMValueRef slot = LLVMBuildAlloca(
        g_builder,
        LLVMArrayType2(LLVMInt8TypeInContext(g_ctx), PRISMIO_CSTR_SCRATCH),
        "str.cstrbuf");
    LLVMPositionBuilderAtEnd(g_builder, here);
    return slot;
}

static LLVMValueRef str_scratch_slot(void) {
    LLVMBasicBlockRef here = LLVMGetInsertBlock(g_builder);
    LLVMValueRef first = g_entry_block ? LLVMGetFirstInstruction(g_entry_block) : NULL;
    if (first) LLVMPositionBuilderBefore(g_builder, first);
    else if (g_entry_block) LLVMPositionBuilderAtEnd(g_builder, g_entry_block);
    LLVMValueRef slot = LLVMBuildAlloca(
        g_builder, LLVMArrayType2(LLVMInt8TypeInContext(g_ctx), 16), "str.inline");
    LLVMPositionBuilderAtEnd(g_builder, here);
    return slot;
}

static LLVMValueRef byte_gep(LLVMValueRef base, LLVMValueRef index) {
    LLVMValueRef idx[1] = {index};
    return LLVMBuildInBoundsGEP2(g_builder, LLVMInt8TypeInContext(g_ctx), base, idx, 1, "");
}

// The pointer half of a String, for a consumer that wants `const char*`.
//
// An inline pair has no pointer to give, so one is made: the twelve bytes are
// written into a scratch slot -- field 0's own bits at offset 0, the top half of
// the length word at offset 8 -- and NUL-terminated there, because twelve bytes
// of data leave no room for a terminator inside the pair and every consumer
// downstream is a C function.
//
// **Branchless, and that is what keeps the scanner at C's speed.** A `select`
// over three stores that are loop-invariant whenever the string is means LICM
// lifts the whole thing out of a loop that walks one string, and the loop body
// is the GEP-and-load it was before. A branch here would be inside that loop.
//
// The terminator index is masked to the buffer rather than trusted: the stores
// run for a heap string too (they are dead there, and predicating them would
// cost the branch this exists to avoid), and a heap string's length is not
// bounded by 12.
static LLVMValueRef str_data_ptr(LLVMValueRef v) {
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);

    LLVMValueRef heap = LLVMBuildExtractValue(g_builder, v, 0, "");
    LLVMValueRef word = LLVMBuildExtractValue(g_builder, v, 1, "");
    LLVMValueRef tag = LLVMBuildAnd(g_builder, word,
                                    LLVMConstInt(i64, PRISMIO_STR_INLINE_TAG, 0), "");
    LLVMValueRef inlined = LLVMBuildICmp(g_builder, LLVMIntNE, tag,
                                         LLVMConstInt(i64, 0, 0), "");

    // **A `select` over unconditional stores, and a branch was tried instead.**
    // Putting the materialisation behind a `br` so the long form reaches the load
    // with no store on its path is the obvious fix for LICM not lifting these out
    // of a byte loop -- and it measured 328 us against 262 us on the tokenizer
    // pass, because the control flow costs more than the stores it avoids. The
    // stores are dead for a long string and the scratch never escapes, so they
    // are cheap; what they cost is only that LICM leaves them in the loop.
    LLVMValueRef buf = str_scratch_slot();
    LLVMBuildStore(g_builder, LLVMBuildPtrToInt(g_builder, heap, i64, ""), buf);
    LLVMValueRef hi = LLVMBuildTrunc(
        g_builder, LLVMBuildLShr(g_builder, word, LLVMConstInt(i64, 32, 0), ""), i32, "");
    LLVMBuildStore(g_builder, hi, byte_gep(buf, LLVMConstInt(i32, 8, 0)));
    LLVMValueRef len = LLVMBuildAnd(g_builder, LLVMBuildTrunc(g_builder, word, i32, ""),
                                    LLVMConstInt(i32, 15, 0), "");
    LLVMBuildStore(g_builder, LLVMConstInt(i8, 0, 0), byte_gep(buf, len));

    return LLVMBuildSelect(g_builder, inlined, buf, heap, "");
}

// A fat String where a pointer is wanted means its pointer half.
//
// `String` is `{ptr, i64}`, and the runtime entry points that take one -- `free`,
// `str_clone`, the release paths, every `ir_call_arg("ptr", …)` codegen writes by
// hand -- all want `const char*`. Coercing here rather than at each of those ~25
// call sites is not a shortcut: it is the only place that *knows* the value's
// LLVM type, so it cannot be forgotten at a site nobody thought about, and
// forgetting one hands a length to `free`.
//
// Narrow on purpose. It fires only for this one struct type and only where a
// `ptr` was asked for; any other struct reaching a pointer parameter is still
// the error it always was.
static LLVMValueRef coerce_for(LLVMValueRef v, const char *type_key) {
    if (!v || !type_key || strcmp(type_key, "ptr") != 0) return v;
    // Needs a live insert point. A constant folded at module scope has none, and
    // a block that already has its terminator cannot take another instruction --
    // building into one crashed inside LLVM's own `Value::setName` rather than
    // failing cleanly, which is why this is a guard and not an assertion.
    if (!g_builder) return v;
    LLVMBasicBlockRef bb = LLVMGetInsertBlock(g_builder);
    if (!bb || LLVMGetBasicBlockTerminator(bb) != NULL) return v;
    LLVMTypeRef ty = LLVMTypeOf(v);
    if (LLVMGetTypeKind(ty) != LLVMStructTypeKind) return v;
    // Prefix, not equality. The LLVM *context* outlives a module, so a process
    // that compiles two of them -- the workload sandbox, and any test that resets
    // -- registers `prismio.str` twice and LLVM uniques the second to
    // `prismio.str.0`. Same shape, same meaning; an exact match silently stopped
    // coercing in exactly those builds, and the symptom was `free` handed a pair.
    const char *name = LLVMGetStructName(ty);
    if (!name || strncmp(name, "prismio.str", 11) != 0) return v;
    // A constant pair folds, and naming the folded result crashes inside LLVM's
    // own `Value::setName` -- a Constant has no parent symbol table to name into.
    // Every string literal reaches here as one, so this is the common case, not
    // the corner.
    // `LLVMConstExtractValue` was removed when LLVM pruned constant expressions;
    // `LLVMGetAggregateElement` reads a field out of a constant aggregate and is
    // what replaced it.
    // A literal is always the long form -- `ir_const_str` builds a pointer to
    // .rodata and never sets the tag -- so the constant path stays the plain
    // field read and pays nothing for the representation.
    if (LLVMIsConstant(v)) {
        LLVMValueRef e = LLVMGetAggregateElement(v, 0);
        if (e) return e;
    }
    return str_data_ptr(v);
}

static void reset_state(void) {
    g_value_count = 0;
    g_label_count = 0;
    g_alloca_count = 0;
    g_param_count = 0;
    g_struct_count = 0;
    g_call_depth = 0;
    g_has_returned = 0;
    g_function = NULL;
    g_pending_param_count = 0;
}

// Declared here because the debug section is further down the file and this is
// the one place outside it that has to know debug info exists: a DIBuilder holds
// metadata owned by the module it was created from, so it cannot outlive it.
static void debug_dispose(void);
static void debug_clear_location(void);

void ir_reset(void) {
    debug_dispose();
    if (g_module) {
        LLVMDisposeModule(g_module);
        g_module = NULL;
    }
    reset_state();
}

// A context of its own for the next module. LLVM keeps every named struct for as long as its
// context and renames a second `prismio.str` to `prismio.str.0`, so a process that emits
// several library sections (`--emit plib`) starts each in a fresh context and writes the
// names a build of that module alone would.
void ir_renew_context(void) {
    ir_reset();
    if (!g_initialized) return;
    LLVMDisposeBuilder(g_builder);
    LLVMDisposeBuilder(g_alloca_builder);
    LLVMContextDispose(g_ctx);
    g_builder = NULL;
    g_alloca_builder = NULL;
    g_ctx = NULL;
    g_initialized = 0;
}

// Refuses to run against an LLVM whose major version is not the pinned one.
//
// Checked here rather than only at build time because the dangerous mismatch is
// between the headers this was compiled against and the LLVM-C library actually
// loaded: that links cleanly and then misbehaves in ways that look like compiler
// bugs. On Windows in particular, any LLVM-C.dll earlier on PATH wins.
static void check_llvm_version(void) {
    unsigned major = 0, minor = 0, patch = 0;
    LLVMGetVersion(&major, &minor, &patch);
    if ((int)major != PRISMIO_LLVM_EXPECTED_MAJOR) {
        fprintf(stderr,
                "error: this Prismio was built for LLVM %d, but LLVM %u.%u.%u is loaded.\n"
                "  The LLVM C API is only stable within a major version.\n"
                "  Run: python tools/setup_llvm.py\n",
                PRISMIO_LLVM_EXPECTED_MAJOR, major, minor, patch);
        exit(1);
    }
}

static void ensure_context(void) {
    if (g_initialized) return;
    check_llvm_version();
    g_ctx = LLVMContextCreate();
    g_builder = LLVMCreateBuilderInContext(g_ctx);
    g_alloca_builder = LLVMCreateBuilderInContext(g_ctx);
    g_initialized = 1;
}

// Targets
// The compiler's whole notion of a target is three facts -- triple, pointer
// width, data layout -- and every one of them is answered by LLVM from the
// triple rather than by a table in this repo. A table would be a second copy of
// something LLVM already owns, and a wrong row here is a *miscompile*: an
// allocation sized for the wrong pointer, or member offsets four bytes out. The
// frontend reads all three back as one record (see src/ir/target.psm); this is
// the only place they are stored, so the two cannot drift.
// The host is resolved lazily, on the first question anyone asks, and is marked
// not-explicit: a build that never passed --target must emit exactly the module
// it emitted before targets existed, which means no triple and no layout stamped
// on it. Only an explicitly named target stamps.
// Without real headers (see prismio_llvm.h) nothing here can resolve anything.
// The host then falls back to 64-bit with no triple -- which is what the
// frontend hardcoded before this existed, so that path is unchanged -- and an
// explicit --target fails loudly rather than guessing.

static char g_target_triple[256];
static char g_target_layout[1024];
static int  g_target_ptr_bits;
static int  g_target_explicit;
static int  g_target_selected;

#ifdef PRISMIO_TARGETS
static void ensure_targets(void) {
    static int done = 0;
    if (done) return;
#define PRISMIO_INIT_TARGET(T) \
    LLVMInitialize##T##TargetInfo(); \
    LLVMInitialize##T##Target(); \
    LLVMInitialize##T##TargetMC();
    PRISMIO_LLVM_TARGET_LIST(PRISMIO_INIT_TARGET)
#undef PRISMIO_INIT_TARGET
    done = 1;
}
#endif

// triple == NULL or "" selects the host. Returns 0 if LLVM does not recognise
// the triple, in which case nothing is changed and the caller must stop.
int ir_target_select(const char *triple) {
    int want_host = !triple || !*triple;
#ifdef PRISMIO_TARGETS
    ensure_targets();

    char *host = want_host ? LLVMGetDefaultTargetTriple() : NULL;
    const char *use = want_host ? host : triple;

    LLVMTargetRef target = NULL;
    char *err = NULL;
    if (!use || LLVMGetTargetFromTriple(use, &target, &err)) {
        if (err) LLVMDisposeMessage(err);
        if (host) LLVMDisposeMessage(host);
        if (want_host) {
            // The host is unresolvable only on a broken LLVM. Fall back to the
            // width the frontend assumed before targets existed rather than
            // failing a build that never asked for a target in the first place.
            g_target_triple[0] = '\0';
            g_target_layout[0] = '\0';
            g_target_ptr_bits = 64;
            g_target_explicit = 0;
            g_target_selected = 1;
            return 1;
        }
        return 0;
    }

    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
        target, use, "", "", LLVMCodeGenLevelDefault, LLVMRelocDefault,
        LLVMCodeModelDefault);
    LLVMTargetDataRef td = LLVMCreateTargetDataLayout(tm);
    char *rep = LLVMCopyStringRepOfTargetData(td);

    snprintf(g_target_triple, sizeof(g_target_triple), "%s", use);
    snprintf(g_target_layout, sizeof(g_target_layout), "%s", rep ? rep : "");
    g_target_ptr_bits = (int)LLVMPointerSize(td) * 8;
    g_target_explicit = want_host ? 0 : 1;
    g_target_selected = 1;

    if (rep) LLVMDisposeMessage(rep);
    LLVMDisposeTargetData(td);
    LLVMDisposeTargetMachine(tm);
    if (host) LLVMDisposeMessage(host);
    return 1;
#else
    if (!want_host) return 0;
    g_target_triple[0] = '\0';
    g_target_layout[0] = '\0';
    g_target_ptr_bits = 64;
    g_target_explicit = 0;
    g_target_selected = 1;
    return 1;
#endif
}

static void ensure_target(void) {
    if (!g_target_selected) ir_target_select(NULL);
}

const char *ir_target_triple(void) { ensure_target(); return g_target_triple; }
const char *ir_target_data_layout(void) { ensure_target(); return g_target_layout; }
int ir_target_pointer_bits(void) { ensure_target(); return g_target_ptr_bits; }
int ir_target_is_explicit(void) { ensure_target(); return g_target_explicit; }

int ir_target_section_name_valid(const char *name) {
    if (!name || !*name) return 1;
    const char *triple = ir_target_triple();
#ifdef PRISMIO_LLVM_BRIDGE
    return prismio_llvm_section_name_valid(triple, name);
#else
    // LLVM-C.dll has no section parser, so validate Mach-O specs before emission.
    const char *suffix = strrchr(triple, '-');
    if (!suffix) return 1;
    if (!strcmp(suffix, "-elf") || !strcmp(suffix, "-coff") ||
        !strcmp(suffix, "-xcoff") || !strcmp(suffix, "-wasm")) return 1;
    if (strcmp(suffix, "-macho") && !strstr(triple, "-apple-") &&
        !strstr(triple, "-macos") && !strstr(triple, "-darwin")) return 1;
    return macho_section_specifier_valid(name);
#endif
}

// **A two-part wasm triple has to be normalized before LLVM reads it.** Given
// `wasm32-wasip3`, LLVM takes `wasip3` for the vendor and finds no OS, so the
// code generator does not know it is compiling for WASI: under 0.3 it kept the
// stack pointer in a global, where wasi-libc keeps it per thread. clang
// normalizes what it is given. Only wasm: every other triple is passed as before.
static void set_module_triple(LLVMModuleRef m, const char *triple) {
    if (strncmp(triple, "wasm", 4) != 0) {
        LLVMSetTarget(m, triple);
        return;
    }
    char *normalized = LLVMNormalizeTargetTriple(triple);
    LLVMSetTarget(m, normalized);
    LLVMDisposeMessage(normalized);
}

// Stamps a named target onto the module being built, which is what makes -g and
// clang agree about it: pin_data_layout() below leaves an existing layout alone,
// so a cross build's member offsets come from the target rather than the host.
void ir_module_set_target(const char *triple, const char *layout) {
    if (!g_module) backend_fail("ir_module_set_target with no module", triple);
    if (triple && *triple) set_module_triple(g_module, triple);
    if (layout && *layout) LLVMSetDataLayout(g_module, layout);
}

static void host_codegen_triple(char *out, size_t size);

// The host's data layout, in the spelling the object is compiled for -- what the
// runtime bitcode and every .plib carry. Asked once. Empty when LLVM cannot name
// the host, which only a broken LLVM does.
static const char *host_data_layout(void) {
    static char cached[512];
    static int asked = 0;
    if (asked) return cached;
    asked = 1;

    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    char triple[256];
    host_codegen_triple(triple, sizeof(triple));
    LLVMTargetRef target = NULL;
    char *err = NULL;
    if (LLVMGetTargetFromTriple(triple, &target, &err)) {
        fprintf(stderr, "warning: LLVM does not resolve the host target %s (%s)\n",
                triple, err ? err : "?");
        if (err) LLVMDisposeMessage(err);
        return cached;
    }
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
        target, triple, "", "", LLVMCodeGenLevelDefault, LLVMRelocDefault,
        LLVMCodeModelDefault);
    LLVMTargetDataRef td = LLVMCreateTargetDataLayout(tm);
    char *rep = LLVMCopyStringRepOfTargetData(td);
    snprintf(cached, sizeof(cached), "%s", rep ? rep : "");
    if (rep) LLVMDisposeMessage(rep);
    LLVMDisposeTargetData(td);
    LLVMDisposeTargetMachine(tm);
    return cached;
}

void ir_module_start(const char *module_name) {
    ensure_context();
    reset_state();
    g_module = LLVMModuleCreateWithNameInContext(module_name, g_ctx);
    LLVMSetSourceFileName(g_module, "prismio_generated", strlen("prismio_generated"));
    // The layout, before any type is measured; a named target replaces it
    // (ir_module_set_target). Every size, offset and alignment asked while the IR
    // is built has to be the one the object file is compiled with. Without it the
    // answers are LLVM's default specification's, where `i64` is aligned to 4: a
    // Vec of a `repr(C)` struct `{ Int, I64 }` was told its elements were 12 bytes
    // while the code stored 16.
    {
        const char *layout = host_data_layout();
        if (*layout) LLVMSetDataLayout(g_module, layout);
    }

    // The fat String, registered once per module so `struct:prismio.str` resolves
    // anywhere a type key is read. `named_struct` creates opaque on demand, so
    // without this the body would never be set and every use would be a
    // zero-sized aggregate rather than a link error -- silent, and exactly the
    // failure mode worth spending four lines to prevent.
    {
        LLVMTypeRef fields[2];
        fields[0] = LLVMPointerTypeInContext(g_ctx, 0);
        fields[1] = LLVMInt64TypeInContext(g_ctx);
        LLVMStructSetBody(named_struct("prismio.str"), fields, 2, 0);
    }
    // M4.1. The handle-based Slice<T> representation from SPEC 8.4. The type
    // argument affects sema and element lowering, not these three machine words.
    {
        LLVMTypeRef fields[3];
        fields[0] = LLVMPointerTypeInContext(g_ctx, 0);
        fields[1] = LLVMInt32TypeInContext(g_ctx);
        fields[2] = LLVMInt32TypeInContext(g_ctx);
        LLVMStructSetBody(named_struct("prismio.slice"), fields, 3, 0);
    }
    // A `[T]` that knows no length: the array's address and how many elements it has.
    {
        LLVMTypeRef fields[2];
        fields[0] = LLVMPointerTypeInContext(g_ctx, 0);
        fields[1] = LLVMInt32TypeInContext(g_ctx);
        LLVMStructSetBody(named_struct("prismio.view"), fields, 2, 0);
    }
    // M4.3b. A DataView element is a borrow descriptor, never an interior
    // pointer. The type argument exists only in sema; every descriptor is these
    // two machine values.
    {
        LLVMTypeRef fields[2];
        fields[0] = LLVMPointerTypeInContext(g_ctx, 0);
        fields[1] = LLVMInt32TypeInContext(g_ctx);
        LLVMStructSetBody(named_struct("prismio.data_element"), fields, 2, 0);
    }
#ifdef _WIN32
    // Pinned only on Windows, where msvc and mingw are a real fork and msvc is
    // the configuration that is actually verified. Elsewhere LLVM's own host
    // triple is a better answer than a guess. Matches the text backend.
    //
    // Still a #ifdef and not a row in the target record above, because this is
    // the *implicit host* case and changing it would change the IR every
    // Windows build emits -- on the one platform none of this was tested on.
    // `--target x86_64-pc-windows-msvc` goes through the record like any other
    // named target; moving the default there is a job for someone with the box.
    //
    // The architecture follows the host, as msvc_target_arch() in build_driver.c
    // does for the link. A native ARM64 compiler that stamped x86_64 here merged
    // aarch64 runtime bitcode into an x86_64 module ("Linking two modules of
    // different target triples") and `tools/release.py` refused the result.
#if defined(_M_ARM64) || defined(__aarch64__)
    LLVMSetTarget(g_module, "aarch64-pc-windows-msvc");
#else
    LLVMSetTarget(g_module, "x86_64-pc-windows-msvc");
#endif
#endif
}

void ir_module_end(void) { /* nothing to flush -- the module is already built */ }

static int g_pending_param_noalias[MAX_PENDING_PARAMS];
static int g_pending_ret_noalias;
// A typed `Ptr<T>` parameter: what the type promises about the pointer, spelled as the
// attributes LLVM acts on. `align` is the pointee's ABI alignment. See
// ir_function_param_pointer.
static unsigned g_pending_param_align[MAX_PENDING_PARAMS];
static char g_pending_param_pointer[MAX_PENDING_PARAMS];
static char g_pending_param_readonly[MAX_PENDING_PARAMS];
// An integer parameter every caller passes inside [lo, hi] (ir/param_ranges.psm),
// spelled as LLVM's `range` attribute. See ir_function_param_range.
static char g_pending_param_ranged[MAX_PENDING_PARAMS];
static long long g_pending_param_lo[MAX_PENDING_PARAMS];
static long long g_pending_param_hi[MAX_PENDING_PARAMS];

// C's rule for a `bool`, a `char` or an 8- or 16-bit integer crossing a call. On
// most targets the *caller* widens it to 32 bits and the callee trusts that, so a
// declaration without `zeroext`/`signext` hands C whatever the register's upper
// bits held. Measured 2026-10-10 on Apple arm64: `extern fn widen(x: U8)` given
// `301 as U8`, against C's `return x;` (`mov w0, w0`), answered 301, not 45.
//
// Not "always add it". Where the ABI has the callee extend, the attribute on an
// `export fn` makes LLVM assume work no C caller did, and on an extern's return it
// makes the caller skip work no C callee does. The table is clang's own, read with
// `clang -target <t> -S -emit-llvm` on each: Apple arm64, x86 SysV, i686 (Windows
// too) and wasm extend all of them; x86-64 Windows, MSVC and MinGW alike, only
// `bool`; every other AArch64 none.
enum { ABI_EXT_NONE, ABI_EXT_ZERO, ABI_EXT_SIGN, ABI_EXT_BOOL };
static int g_pending_param_ext[MAX_PENDING_PARAMS];
static int g_pending_ret_ext;

static int abi_ext_kind(const char *kind) {
    if (strcmp(kind, "zero") == 0) return ABI_EXT_ZERO;
    if (strcmp(kind, "sign") == 0) return ABI_EXT_SIGN;
    if (strcmp(kind, "bool") == 0) return ABI_EXT_BOOL;
    backend_fail("unknown ABI extension kind", kind);
    return ABI_EXT_NONE;
}

// The module's own triple, because that is what the object is compiled for; an
// implicit host build stamps none, and then it is the host's.
static int abi_target_extends(int ext) {
    if (ext == ABI_EXT_NONE) return 0;
    const char *triple = g_module ? LLVMGetTarget(g_module) : NULL;
    if (!triple || !*triple) triple = ir_target_triple();
    int apple = strstr(triple, "apple") != NULL || strstr(triple, "darwin") != NULL;
    int windows = strstr(triple, "windows") != NULL || strstr(triple, "win32") != NULL
                  || strstr(triple, "mingw") != NULL;
    if (strncmp(triple, "aarch64", 7) == 0 || strncmp(triple, "arm64", 5) == 0) return apple;
    if (strncmp(triple, "x86_64", 6) == 0) return !windows || ext == ABI_EXT_BOOL;
    if (triple[0] == 'i' && strstr(triple, "86-") == triple + 2) return 1;
    if (strncmp(triple, "wasm", 4) == 0) return 1;
    return 0;
}

static void add_abi_ext_attr(LLVMValueRef fn, unsigned index, int ext) {
    if (!abi_target_extends(ext)) return;
    const char *name = ext == ABI_EXT_SIGN ? "signext" : "zeroext";
    unsigned kind = LLVMGetEnumAttributeKindForName(name, strlen(name));
    if (kind) LLVMAddAttributeAtIndex(fn, index, LLVMCreateEnumAttribute(g_ctx, kind, 0));
}

// A direct call takes these from the callee, so marking the function is enough:
// every call site, and the definition an `export fn` is, lowers by the same rule.
static void apply_abi_extensions(LLVMValueRef fn) {
    unsigned first = g_pending_sret ? 2u : 1u;
    for (int i = 0; i < g_pending_param_count; i++) {
        add_abi_ext_attr(fn, first + (unsigned)i, g_pending_param_ext[i]);
    }
    if (!g_pending_sret) add_abi_ext_attr(fn, 0u /* LLVMAttributeReturnIndex */, g_pending_ret_ext);
}

void ir_function_param_extend(const char *kind) {
    if (g_pending_param_count == 0) backend_fail("ir_function_param_extend before any parameter", kind);
    g_pending_param_ext[g_pending_param_count - 1] = abi_ext_kind(kind);
}

void ir_function_return_extend(const char *kind) { g_pending_ret_ext = abi_ext_kind(kind); }

static int array_return_via_pointer(const char *key, LLVMTypeRef *type_out) {
    if (!key || strncmp(key, "arr:", 4) != 0) return 0;
    LLVMTypeRef ty = type_from_key(key);
    if (LLVMABISizeOfType(LLVMGetModuleDataLayout(g_module), ty) < SRET_ARRAY_MIN_BYTES) return 0;
    if (type_out) *type_out = ty;
    return 1;
}

// `sret` and `noalias` on the hidden first parameter, which is parameter 1 in
// LLVM's attribute indexing. Clang spells it the same way.
static void mark_sret_param(LLVMValueRef fn, LLVMTypeRef ty) {
    unsigned sret = LLVMGetEnumAttributeKindForName("sret", 4);
    unsigned noalias = LLVMGetEnumAttributeKindForName("noalias", 7);
    if (sret) LLVMAddAttributeAtIndex(fn, 1u, LLVMCreateTypeAttribute(g_ctx, sret, ty));
    if (noalias) LLVMAddAttributeAtIndex(fn, 1u, LLVMCreateEnumAttribute(g_ctx, noalias, 0));
}

void ir_function_begin(const char *name, const char *ret_type) {
    if (strlen(name) >= FN_NAME_LEN) backend_fail("function name too long", name);
    snprintf(g_pending_fn_name, sizeof(g_pending_fn_name), "%s", name);
    g_pending_sret = array_return_via_pointer(ret_type, &g_pending_sret_ty);
    g_pending_ret = g_pending_sret ? LLVMVoidTypeInContext(g_ctx) : type_from_key(ret_type);
    g_pending_param_count = 0;
    memset(g_pending_param_noalias, 0, sizeof(g_pending_param_noalias));
    memset(g_pending_param_pointer, 0, sizeof(g_pending_param_pointer));
    memset(g_pending_param_readonly, 0, sizeof(g_pending_param_readonly));
    memset(g_pending_param_align, 0, sizeof(g_pending_param_align));
    memset(g_pending_param_ranged, 0, sizeof(g_pending_param_ranged));
    g_pending_ret_noalias = 0;
    memset(g_pending_param_ext, 0, sizeof(g_pending_param_ext));
    g_pending_ret_ext = ABI_EXT_NONE;
    g_declaring = 0;
}

void ir_declare_function_begin(const char *name, const char *ret_type) {
    ir_function_begin(name, ret_type);
    g_declaring = 1;
}

void ir_function_param(const char *param_type, const char *param_name) {
    if (g_pending_param_count >= MAX_PENDING_PARAMS)
        backend_fail("too many parameters", g_pending_fn_name);
    g_pending_params[g_pending_param_count] = type_from_key(param_type);
    strncpy(g_pending_param_names[g_pending_param_count], param_name ? param_name : "",
            NAME_LEN - 1);
    g_pending_param_names[g_pending_param_count][NAME_LEN - 1] = '\0';
    g_pending_param_count++;
}

void ir_declare_function_param(const char *param_type) {
    ir_function_param(param_type, "");
}

// SPEC 5.1's `unique`, which already means "exactly one reference exists, and it
// owns". `noalias` is that fact spelled for LLVM, so this is a lowering of an
// existing annotation rather than a new one -- SPEC 11 item 7's four stay four.
//
// It is an axiom, not a proof: the solver takes A = Unique as given and the
// affine discipline discharges the local half, but nothing checks that a caller
// passes distinct pointers. semaCheckUniqueArgs rejects the reachable half of
// that -- the same name given to two `unique` parameters of one call.
void ir_function_param_unique(const char *param_type, const char *param_name) {
    int i = g_pending_param_count;
    ir_function_param(param_type, param_name);
    if (i < MAX_PENDING_PARAMS) g_pending_param_noalias[i] = 1;
}

// The last parameter declared is a typed `Ptr<T>` (PTR_PLAN (removed; git history)): non-null, defined
// and aligned for its pointee. A pointer that is not `mut` is also `readonly`: the
// function cannot write through it, because the conversions that could launder the
// capability (to the opaque `Ptr` foreign code writes through, or a `cast`) are refused
// for it in sema. `pointee_key` is the pointee's storage key, so the alignment is the
// data layout's, packed structs included.
//
// **Not `dereferenceable`.** A `Ptr<T>` may point one past its allocation -- that is
// what `p.offset(count)` makes, and the `limit` that `advance` is given -- and the
// attribute would make passing one undefined at the call, whether or not the callee
// reads it: LLVM may hoist a load from it past the branch that guarded the read. Where
// a function does read its pointer on every path, LLVM proves the fact itself.
void ir_function_param_pointer(const char *pointee_key, int readonly) {
    int i = g_pending_param_count - 1;
    if (i < 0 || i >= MAX_PENDING_PARAMS) backend_fail("ir_function_param_pointer before any parameter", pointee_key);
    LLVMTypeRef pointee = type_from_key(pointee_key);
    g_pending_param_pointer[i] = 1;
    g_pending_param_readonly[i] = readonly != 0;
    g_pending_param_align[i] = LLVMABIAlignmentOfType(LLVMGetModuleDataLayout(g_module), pointee);
}

// The last parameter declared is an integer every call passes inside [lo, hi], the
// join of what each caller's interval walk proved (ir/param_ranges.psm). LLVM reads
// the attribute where it cannot see the callers itself -- a non-internal function --
// and where it can but loses the bound to a loop: IPSCCP widens a caller's counter
// to the full range, and only with `start` known non-negative does a heap's sift
// index with a free zero-extension instead of `sxtw` (heapsort 10.74M -> 10.39M
// instructions, C 10.70M).
void ir_function_param_range(long long lo, long long hi) {
    int i = g_pending_param_count - 1;
    if (i < 0 || i >= MAX_PENDING_PARAMS) backend_fail("ir_function_param_range before any parameter", "");
    g_pending_param_ranged[i] = 1;
    g_pending_param_lo[i] = lo;
    g_pending_param_hi[i] = hi;
}

static void apply_range_param_attrs(LLVMValueRef fn) {
    unsigned k_range = LLVMGetEnumAttributeKindForName("range", 5);
    if (!k_range) return;
    for (int i = 0; i < g_pending_param_count; i++) {
        if (!g_pending_param_ranged[i]) continue;
        if (LLVMGetTypeKind(g_pending_params[i]) != LLVMIntegerTypeKind) continue;
        unsigned bits = LLVMGetIntTypeWidth(g_pending_params[i]);
        if (bits == 0 || bits > 64) continue;
        uint64_t mask = bits == 64 ? ~0ull : ((1ull << bits) - 1);
        // Half-open and wrapping in `bits`: [lo, hi + 1). A range covering every value
        // has lower == upper, which LLVM reads as empty, so it is left off.
        uint64_t lower = (uint64_t)g_pending_param_lo[i] & mask;
        uint64_t upper = ((uint64_t)g_pending_param_hi[i] + 1) & mask;
        if (lower == upper) continue;
        unsigned at = (unsigned)(i + 1 + (g_pending_sret ? 1 : 0));
        LLVMAddAttributeAtIndex(fn, at, LLVMCreateConstantRangeAttribute(g_ctx, k_range, bits, &lower, &upper));
    }
}

static void apply_pointer_param_attrs(LLVMValueRef fn) {
    unsigned k_nonnull = LLVMGetEnumAttributeKindForName("nonnull", 7);
    unsigned k_noundef = LLVMGetEnumAttributeKindForName("noundef", 7);
    unsigned k_align = LLVMGetEnumAttributeKindForName("align", 5);
    unsigned k_readonly = LLVMGetEnumAttributeKindForName("readonly", 8);
    for (int i = 0; i < g_pending_param_count; i++) {
        if (!g_pending_param_pointer[i]) continue;
        if (LLVMGetTypeKind(g_pending_params[i]) != LLVMPointerTypeKind) continue;
        unsigned at = (unsigned)(i + 1 + (g_pending_sret ? 1 : 0));
        if (k_nonnull) LLVMAddAttributeAtIndex(fn, at, LLVMCreateEnumAttribute(g_ctx, k_nonnull, 0));
        if (k_noundef) LLVMAddAttributeAtIndex(fn, at, LLVMCreateEnumAttribute(g_ctx, k_noundef, 0));
        if (k_align && g_pending_param_align[i] > 0)
            LLVMAddAttributeAtIndex(fn, at, LLVMCreateEnumAttribute(g_ctx, k_align, g_pending_param_align[i]));
        if (k_readonly && g_pending_param_readonly[i])
            LLVMAddAttributeAtIndex(fn, at, LLVMCreateEnumAttribute(g_ctx, k_readonly, 0));
    }
}

static void apply_param_attrs(LLVMValueRef fn) {
    apply_pointer_param_attrs(fn);
    apply_range_param_attrs(fn);
    unsigned kind = LLVMGetEnumAttributeKindForName("noalias", 7);
    if (!kind) return;
    for (int i = 0; i < g_pending_param_count; i++) {
        if (!g_pending_param_noalias[i]) continue;
        // LLVM permits `noalias` on pointers only, and a fat `String` parameter
        // is `{ptr, i64}` -- `unique` on one is still a true statement about the
        // buffer, but there is no pointer parameter to hang it on. Dropping the
        // attribute loses an optimisation hint; applying it is a verifier error.
        if (LLVMGetTypeKind(g_pending_params[i]) != LLVMPointerTypeKind) continue;
        LLVMAddAttributeAtIndex(fn, (unsigned)(i + 1 + (g_pending_sret ? 1 : 0)),
                                LLVMCreateEnumAttribute(g_ctx, kind, 0));
    }
}

static void tag_alloc_fn(LLVMValueRef fn, const char *name) {
    if (strcmp(name, "malloc") == 0 || strcmp(name, "rt_base_alloc") == 0) {
        unsigned k_allockind = LLVMGetEnumAttributeKindForName("allockind", 9);
        unsigned k_nounwind = LLVMGetEnumAttributeKindForName("nounwind", 8);
        unsigned k_willreturn = LLVMGetEnumAttributeKindForName("willreturn", 10);
        // llvm::AllocFnKind is a bitset: Alloc = 1, Uninitialized = 8.
        // A string attribute with the same spelling is syntactically valid but
        // invisible to LLVM's allocation-elision analyses.
        if (k_allockind) LLVMAddAttributeAtIndex(
            fn, ~0U /* LLVMAttributeFunctionIndex */,
            LLVMCreateEnumAttribute(g_ctx, k_allockind, 1U | 8U));
        LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateStringAttribute(g_ctx, "alloc-family", 12, "malloc", 6));
        if (k_nounwind) LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(g_ctx, k_nounwind, 0));
        if (k_willreturn) LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(g_ctx, k_willreturn, 0));
    }
}

static void tag_free_fn(LLVMValueRef fn, const char *name) {
    if (strcmp(name, "rt_free") == 0 || strcmp(name, "free") == 0) {
        unsigned k_allockind = LLVMGetEnumAttributeKindForName("allockind", 9);
        unsigned k_allocptr = LLVMGetEnumAttributeKindForName("allocptr", 8);
        unsigned k_nounwind = LLVMGetEnumAttributeKindForName("nounwind", 8);
        unsigned k_willreturn = LLVMGetEnumAttributeKindForName("willreturn", 10);
        // llvm::AllocFnKind::Free = 4. This is deliberately attached even when
        // the definition is visible: LangRef explicitly permits eliding a
        // matching alloc/free pair despite allocator-internal side effects.
        if (k_allockind) LLVMAddAttributeAtIndex(
            fn, ~0U /* LLVMAttributeFunctionIndex */,
            LLVMCreateEnumAttribute(g_ctx, k_allockind, 4U));
        LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateStringAttribute(g_ctx, "alloc-family", 12, "malloc", 6));
        if (k_allocptr) LLVMAddAttributeAtIndex(fn, 1U, LLVMCreateEnumAttribute(g_ctx, k_allocptr, 0));
        if (k_nounwind) LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(g_ctx, k_nounwind, 0));
        if (k_willreturn) LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(g_ctx, k_willreturn, 0));
    }
}

// The declaration being built ends in `...`: a C function taking more arguments than it names.
// `printk(fmt, ...)` is the case. Set by ir_declare_function_vararg, spent by materialize_function.
static int g_pending_vararg;

void ir_declare_function_vararg(void) { g_pending_vararg = 1; }

static LLVMValueRef materialize_function(void) {
    LLVMTypeRef all[MAX_PENDING_PARAMS + 1];
    unsigned n = 0;
    if (g_pending_sret) all[n++] = LLVMPointerTypeInContext(g_ctx, 0);
    for (int i = 0; i < g_pending_param_count; i++) all[n++] = g_pending_params[i];
    LLVMTypeRef fnty = LLVMFunctionType(g_pending_ret, all, n, g_pending_vararg);
    g_pending_vararg = 0;
    LLVMValueRef existing = LLVMGetNamedFunction(g_module, g_pending_fn_name);
    if (existing) {
        tag_alloc_fn(existing, g_pending_fn_name);
        tag_free_fn(existing, g_pending_fn_name);
        if (g_pending_sret) mark_sret_param(existing, g_pending_sret_ty);
        return existing; // a forward `declare` already created it
    }
    LLVMValueRef fn = LLVMAddFunction(g_module, g_pending_fn_name, fnty);
    tag_alloc_fn(fn, g_pending_fn_name);
    tag_free_fn(fn, g_pending_fn_name);
    if (g_pending_sret) mark_sret_param(fn, g_pending_sret_ty);
    return fn;
}

// A return that is a fresh allocation: `noalias` at the return index, which is
// what clang puts on `malloc` and what it means here too.
//
// This is E5's second half, and the half that separates two *headers*. The
// scope pair above says a header field is not an element body; nothing in it
// says `source`'s header is not `target`'s, so a loop pushing to two lists still
// reloads one length after storing the other and stays scalar. Two calls to
// `list_new_with_capacity` are two allocations, and this is how BasicAA is told.
// Measured on `benchLargeBufferCopy`'s fill loop: the attribute alone changes
// nothing, the scopes alone change nothing, and together they vectorise it.
//
// **Only for a function whose result is memory nothing else can reach.**
// `list_push_slot` and `list_get_inline` return interior pointers *into* an
// element block the caller already holds; this on either of them is a wrong
// answer rather than a missed optimisation.
void ir_declare_function_fresh(void) { g_pending_ret_noalias = 1; }

static int module_targets_wasm(void) {
    const char *triple = g_module ? LLVMGetTarget(g_module) : NULL;
    if (!triple || !*triple) triple = ir_target_triple();
    return strncmp(triple, "wasm", 4) == 0;
}

static void add_wasm_name_attr(LLVMValueRef fn, const char *key, const char *value) {
    LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex,
        LLVMCreateStringAttribute(g_ctx, key, (unsigned)strlen(key), value, (unsigned)strlen(value)));
}

// The program's own `extern fn` in a wasm module: something the host may supply,
// as `env.<name>`. wasm-ld leaves it an import only if nothing it links defines it,
// so a `--native` C definition still wins, and a runtime symbol that is missing --
// which is never marked -- stays a link error.
void ir_declare_function_host_import(void) {
    if (!module_targets_wasm()) return;
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, g_pending_fn_name);
    if (!fn) return;
    add_wasm_name_attr(fn, "wasm-import-module", "env");
    add_wasm_name_attr(fn, "wasm-import-name", g_pending_fn_name);
}

void ir_declare_function_end(void) {
    LLVMValueRef fn = materialize_function();
    tag_alloc_fn(fn, g_pending_fn_name);
    tag_free_fn(fn, g_pending_fn_name);
    apply_abi_extensions(fn);
    if (!g_pending_ret_noalias) return;
    unsigned kind = LLVMGetEnumAttributeKindForName("noalias", 7);
    if (!kind) return;
    LLVMAddAttributeAtIndex(fn, 0u /* LLVMAttributeReturnIndex */,
                            LLVMCreateEnumAttribute(g_ctx, kind, 0));
}

// Where the program is, in a `--verify` build, so that a leak names source lines: each function
// of the program keeps a record on its frame, linked to its caller's for as long as it runs
// (aif_verify_enter in runtime/lang_runtime.c). Any other build emits none of it.
static LLVMValueRef g_verify_frame;
static int block_done(void);

static LLVMTypeRef verify_frame_type(void) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef fields[3] = { ptr, ptr, LLVMInt64TypeInContext(g_ctx) };
    return LLVMStructTypeInContext(g_ctx, fields, 3, 0);
}

static void verify_frame_call(const char *name, LLVMValueRef where) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef types[2] = { ptr, ptr };
    unsigned count = where ? 2 : 1;
    LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), types, count, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (!fn) fn = LLVMAddFunction(g_module, name, fn_ty);
    LLVMValueRef args[2] = { g_verify_frame, where };
    LLVMBuildCall2(g_builder, fn_ty, fn, args, count, "");
}

void ir_verify_line(int line) {
    if (!g_verify_frame || line <= 0 || block_done()) return;
    LLVMTypeRef word = LLVMInt64TypeInContext(g_ctx);
    LLVMValueRef slot = LLVMBuildStructGEP2(g_builder, verify_frame_type(), g_verify_frame, 2, "");
    LLVMBuildStore(g_builder, LLVMConstInt(word, (unsigned long long)line, 0), slot);
}

// `where` is the file and the function, as a report prints them.
void ir_verify_function_begin(const char *where, int line) {
    g_verify_frame = LLVMBuildAlloca(g_builder, verify_frame_type(), "verify.frame");
    verify_frame_call("aif_verify_enter", LLVMBuildGlobalStringPtr(g_builder, where, "verify.where"));
    ir_verify_line(line);
}

static void verify_function_leave(void) {
    if (g_verify_frame) verify_frame_call("aif_verify_leave", NULL);
}

void ir_function_body_start(void) {
    g_function = materialize_function();
    apply_param_attrs(g_function);
    apply_abi_extensions(g_function);
    // Whatever the previous function left set belongs to the previous function's
    // subprogram. Attaching it to an instruction here is not a slightly wrong
    // line, it is a module the verifier rejects -- so it is cleared before the
    // first instruction rather than trusted to be cleared on the way out.
    debug_clear_location();
    g_alloca_count = 0;
    g_param_count = 0;
    g_has_returned = 0;
    g_verify_frame = NULL;
    g_cur_sret = g_pending_sret ? LLVMGetParam(g_function, 0) : NULL;

    g_entry_block = LLVMAppendBasicBlockInContext(g_ctx, g_function, "entry");
    LLVMPositionBuilderAtEnd(g_builder, g_entry_block);

    for (int i = 0; i < g_pending_param_count; i++) {
        if (!g_pending_param_names[i][0]) continue;
        strncpy(g_params[g_param_count].name, g_pending_param_names[i], NAME_LEN - 1);
        g_params[g_param_count].name[NAME_LEN - 1] = '\0';
        g_params[g_param_count].value =
            LLVMGetParam(g_function, (unsigned)(i + (g_pending_sret ? 1 : 0)));
        g_params[g_param_count].type = g_pending_params[i];
        g_param_count++;
    }
}

// One named LLVM enum attribute on the function being emitted: `inlinehint`, `noinline`,
// `hot`, `noreturn` and the rest of the function attributes that take no argument.
// The policy -- which source marker means which attributes -- lives in
// src/ir/fn_attributes.psm, so a new marker is a line there and nothing here. A name
// this LLVM does not know is skipped, as ir_function_naked does.
static void coro_set_pause(const char *symbol);
static void coro_set_readiness(const char *symbol);

void ir_coro_pause(const char *symbol) { coro_set_pause(symbol); }
void ir_coro_readiness(const char *symbol) { coro_set_readiness(symbol); }

void ir_function_attribute(const char *name) {
    if (!g_function || !name) return;
    if (strcmp(name, "prismio.internal") == 0) {
        LLVMSetLinkage(g_function, LLVMInternalLinkage);
        return;
    }
    /* Prismio's own marks are string attributes, read back by name. */
    if (strncmp(name, "prismio.", 8) == 0) {
        LLVMAddAttributeAtIndex(g_function, ~0U,
                                LLVMCreateStringAttribute(g_ctx, name, (unsigned)strlen(name), "", 0));
        return;
    }
    unsigned kind = LLVMGetEnumAttributeKindForName(name, strlen(name));
    if (!kind) return;
    LLVMAddAttributeAtIndex(g_function, ~0U, LLVMCreateEnumAttribute(g_ctx, kind, 0));
}

// `naked fn`: no prologue or epilogue, so the body is the assembly and nothing
// else. `noinline` goes with it: a naked function inlined into a caller would put
// its assembly in the middle of a frame it assumes it does not have.
void ir_function_naked(void) {
    if (!g_function) return;
    const char *names[2] = { "naked", "noinline" };
    for (int i = 0; i < 2; i++) {
        unsigned kind = LLVMGetEnumAttributeKindForName(names[i], strlen(names[i]));
        if (!kind) continue;
        LLVMAddAttributeAtIndex(g_function, ~0U, LLVMCreateEnumAttribute(g_ctx, kind, 0));
    }
}

// `section("...")`: the object-file section the function's code goes in, which a
// linker script names to place a boot stub or a vector table.
void ir_function_section(const char *name) {
    if (!g_function) return;
    LLVMSetSection(g_function, name);
}

// `align(n)`: the function's alignment in bytes. LLVM's default is the target's
// code alignment, 16 on x86, which is wrong for a note section a loader walks in
// units of 4.
void ir_function_align(int bytes) {
    if (!g_function || bytes < 1) return;
    LLVMSetAlignment(g_function, (unsigned)bytes);
}

// `export fn`: the function is also reachable under its source name, the symbol an
// assembler stub or a linker script writes. An alias rather than a rename, because
// every call inside the program already names the function by its mangled symbol
// (`sum__Int`) and the module is built in one pass. The alias is external, so it
// keeps the function alive through globaldce and through internalisation.
void ir_function_export(const char *name) {
    if (!g_function) return;
    // What the JavaScript host calls it by. wasm-ld exports a function carrying
    // this and nothing else, so no `--export` list has to be kept.
    if (module_targets_wasm()) add_wasm_name_attr(g_function, "wasm-export-name", name);
    const char *own = LLVMGetValueName(g_function);
    if (own && strcmp(own, name) == 0) return;
    LLVMAddAlias2(g_module, LLVMGlobalGetValueType(g_function), 0, g_function, name);
}

void ir_function_end(void) {
    // A function whose last block has no terminator is invalid. The frontend is
    // responsible for the return, but guard anyway so the verifier reports
    // something more useful than a malformed block.
    LLVMBasicBlockRef bb = LLVMGetInsertBlock(g_builder);
    if (bb && !LLVMGetBasicBlockTerminator(bb)) LLVMBuildUnreachable(g_builder);
    g_function = NULL;
}

int ir_get_label(void) {
    grow_table((void **)&g_blocks, &g_label_capacity, g_label_count,
               sizeof(LLVMBasicBlockRef), INITIAL_LABELS, "the block table");
    g_blocks[g_label_count] = NULL;
    return g_label_count++;
}

static LLVMBasicBlockRef block_for(int id) {
    if (id < 0 || id >= g_label_count) backend_fail("label out of range", NULL);
    if (!g_blocks[id]) {
        char name[32];
        snprintf(name, sizeof(name), "label_%d", id);
        g_blocks[id] = LLVMAppendBasicBlockInContext(g_ctx, g_function, name);
    }
    return g_blocks[id];
}

// True when the block being written already ends in a terminator, meaning any
// further instruction would be unreachable. The text backend happily wrote past
// this point and produced invalid IR; here the write is dropped instead, so a
// stray statement after `return` cannot corrupt the module.
// Set while writing at a place of its own (ir_mark_enter), which is before its block's end.
static int g_mark_open;

static int block_done(void) {
    if (g_mark_open) return 0;
    LLVMBasicBlockRef bb = LLVMGetInsertBlock(g_builder);
    return !bb || LLVMGetBasicBlockTerminator(bb) != NULL;
}

void ir_label_numbered(int id) { LLVMPositionBuilderAtEnd(g_builder, block_for(id)); }

void ir_label(const char *name) { (void)name; /* numbered labels only */ }

void ir_br_numbered(int target) {
    if (block_done()) return;
    LLVMBuildBr(g_builder, block_for(target));
}

void ir_cond_br_numbered(const char *cond, int t, int f) {
    if (block_done()) return;
    LLVMBuildCondBr(g_builder, resolve_value(cond, "i1"), block_for(t), block_for(f));
}

int ir_switch_begin(const char *value, int default_label, int case_count) {
    if (block_done()) return intern_value(NULL);
    LLVMValueRef dispatch = LLVMBuildSwitch(
        g_builder, resolve_value(value, "i32"), block_for(default_label),
        case_count > 0 ? (unsigned)case_count : 0);
    return intern_value(dispatch);
}

void ir_switch_case(int switch_id, int value, int label) {
    if (switch_id < 0 || switch_id >= g_value_count || !g_values[switch_id]) {
        backend_fail("switch handle out of range", NULL);
    }
    LLVMAddCase(g_values[switch_id],
                LLVMConstInt(LLVMInt32TypeInContext(g_ctx), (unsigned)value, 0),
                block_for(label));
}

// The same dispatch over a scrutinee of any integer width -- a `match` on an
// Int, an I64, a U8 or an enum's tag. ir_switch_begin above resolves its value
// as i32 and stays so: the pinned seed calls it.
//
// The values already added to the switch being built, for the duplicate test
// in ir_switch_case_value. Kept here rather than read back from the switch: the
// case values are not reachable as operands through the C API on LLVM 23, and a
// lookup that silently finds nothing is how a duplicate reached the verifier.
// One switch at a time is enough -- generateSwitchMatch adds every case before
// it generates any arm, so a nested match never interleaves with this one.
static int g_case_switch = -1;
static long long *g_case_values;
static int g_case_count, g_case_cap;

int ir_switch_begin_typed(const char *type, const char *value, int default_label,
                          int case_count) {
    g_case_count = 0;
    if (block_done()) return g_case_switch = intern_value(NULL);
    LLVMValueRef dispatch = LLVMBuildSwitch(
        g_builder, resolve_value(value, type), block_for(default_label),
        case_count > 0 ? (unsigned)case_count : 0);
    return g_case_switch = intern_value(dispatch);
}

// Adds `value` -- a constant the caller already generated, such as `-5` or an
// enum variant -- as a case, at the scrutinee's width. Returns 0 without adding
// it when an earlier case has the same value: a `match` takes the first arm
// that matches, and LLVM rejects a switch with a duplicate case.
int ir_switch_case_value(int switch_id, const char *type, const char *value, int label) {
    if (switch_id < 0 || switch_id >= g_value_count) {
        backend_fail("switch handle out of range", NULL);
    }
    if (switch_id != g_case_switch) backend_fail("switch cases must follow their switch", value);
    LLVMValueRef dispatch = g_values[switch_id];
    if (!dispatch) return 0;   // generated into a closed block; there is no switch
    LLVMValueRef constant = resolve_value(value, type);
    if (!LLVMIsAConstantInt(constant)) backend_fail("switch case is not an integer constant", value);
    LLVMTypeRef width = LLVMTypeOf(constant);
    long long v = LLVMConstIntGetSExtValue(constant);
    for (int i = 0; i < g_case_count; i++) {
        if (g_case_values[i] == v) return 0;
    }
    if (g_case_count == g_case_cap) {
        g_case_cap = g_case_cap ? g_case_cap * 2 : 64;
        g_case_values = (long long *)tmp_realloc(g_case_values, (size_t)g_case_cap * sizeof(long long));
        if (!g_case_values) backend_fail("out of memory growing a switch", NULL);
    }
    g_case_values[g_case_count++] = v;
    LLVMAddCase(dispatch, LLVMConstInt(width, (unsigned long long)v, 1), block_for(label));
    return 1;
}

void ir_br(const char *label) { (void)label; backend_fail("named branches are not supported", label); }
void ir_cond_br(const char *c, const char *t, const char *f) {
    (void)c; (void)t; (void)f;
    backend_fail("named branches are not supported", NULL);
}

void ir_ret(const char *type, const char *value) {
    if (block_done()) return;
    verify_function_leave();
    // A large array leaves through the hidden pointer: `value` is the address of
    // the elements (ir_array_load does not load them), copied out and then a
    // plain `ret void`.
    if (g_cur_sret && type && strncmp(type, "arr:", 4) == 0) {
        LLVMTypeRef arr = type_from_key(type);
        LLVMTargetDataRef layout = LLVMGetModuleDataLayout(g_module);
        unsigned align = LLVMABIAlignmentOfType(layout, arr);
        LLVMBuildMemCpy(g_builder, g_cur_sret, align, resolve_value(value, "ptr"), align,
                        LLVMSizeOf(arr));
        LLVMBuildRetVoid(g_builder);
        return;
    }
    LLVMBuildRet(g_builder, resolve_value(value, type));
}

void ir_ret_void(void) {
    if (block_done()) return;
    verify_function_leave();
    LLVMBuildRetVoid(g_builder);
}

// The end of a block control cannot reach -- the join after an `if` whose every
// branch returned. A `ret` there needs a value of the function's type, and there
// is none to give: `0` is not a String.
void ir_unreachable(void) {
    if (block_done()) return;
    LLVMBuildUnreachable(g_builder);
}

// `__builtin_assume(cond)`: a fact the program promises, as `llvm.assume`. std uses it
// where an invariant of its own data proves what no analysis can see -- a Map's slot
// index is `hash & mask` and `mask` is one less than the slot count -- so that the
// bounds check after it folds away. A false promise is undefined behaviour, which is
// why the builtin is std's and not a program's.
void ir_assume(const char *cond) {
    if (block_done()) return;
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g_ctx);
    LLVMTypeRef assume_ty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), &i1, 1, 0);
    LLVMValueRef assume = LLVMGetNamedFunction(g_module, "llvm.assume");
    if (!assume) assume = LLVMAddFunction(g_module, "llvm.assume", assume_ty);
    LLVMValueRef value = resolve_value(cond, "i1");
    LLVMBuildCall2(g_builder, assume_ty, assume, &value, 1, "");
}

// `llvm.expect`: the value `cond` has, said to be `expected` as a rule. LLVM turns
// the call into branch weights; it changes nothing the program computes.
int ir_expect_bool(const char *cond, int expected) {
    if (block_done()) return intern_value(NULL);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g_ctx);
    unsigned id = LLVMLookupIntrinsicID("llvm.expect", strlen("llvm.expect"));
    LLVMValueRef function = LLVMGetIntrinsicDeclaration(g_module, id, &i1, 1);
    LLVMTypeRef type = LLVMIntrinsicGetType(g_ctx, id, &i1, 1);
    LLVMValueRef args[2] = {resolve_value(cond, "i1"), LLVMConstInt(i1, expected != 0, 0)};
    return intern_value(LLVMBuildCall2(g_builder, type, function, args, 2, ""));
}

// `@unroll`, `@vectorize` and `@interleave` become `!llvm.loop` metadata on the
// loop's back branches, every one of which has to carry the same node. The branches
// that enter the loop exist before its body does, so they are marked first and
// whatever else reaches the header afterwards is a back branch.
static unsigned loop_entry_kind(void) {
    return LLVMGetMDKindIDInContext(g_ctx, "prismio.loop.entry", (unsigned)strlen("prismio.loop.entry"));
}

void ir_loop_hints_begin(int header) {
    LLVMValueRef block = LLVMBasicBlockAsValue(block_for(header));
    LLVMValueRef mark = LLVMMetadataAsValue(g_ctx, LLVMMDNodeInContext2(g_ctx, NULL, 0));
    for (LLVMUseRef use = LLVMGetFirstUse(block); use; use = LLVMGetNextUse(use)) {
        LLVMValueRef user = LLVMGetUser(use);
        if (LLVMIsAInstruction(user)) LLVMSetMetadata(user, loop_entry_kind(), mark);
    }
}

// One `!{!"name"}`, or `!{!"name", iN value}` when `type` is given.
static LLVMMetadataRef loop_property(const char *name, LLVMTypeRef type, unsigned value) {
    LLVMMetadataRef parts[2];
    parts[0] = LLVMMDStringInContext2(g_ctx, name, strlen(name));
    if (!type) return LLVMMDNodeInContext2(g_ctx, parts, 1);
    parts[1] = LLVMValueAsMetadata(LLVMConstInt(type, value, 0));
    return LLVMMDNodeInContext2(g_ctx, parts, 2);
}

// `unroll`: 0 none, -1 full, -2 never, otherwise the count. `width`: 0 none, 1 never
// vectorize, otherwise the width. `interleave`: 0 none, otherwise the count.
void ir_loop_hints_end(int header, int unroll, int width, int interleave) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g_ctx);
    LLVMMetadataRef self = LLVMTemporaryMDNode(g_ctx, NULL, 0);
    LLVMMetadataRef operands[6];
    unsigned count = 0;
    operands[count++] = self;
    if (unroll == -1) operands[count++] = loop_property("llvm.loop.unroll.full", NULL, 0);
    if (unroll == -2) operands[count++] = loop_property("llvm.loop.unroll.disable", NULL, 0);
    if (unroll > 0) operands[count++] = loop_property("llvm.loop.unroll.count", i32, (unsigned)unroll);
    if (width > 0) operands[count++] = loop_property("llvm.loop.vectorize.width", i32, (unsigned)width);
    if (width > 1) operands[count++] = loop_property("llvm.loop.vectorize.enable", i1, 1);
    if (interleave > 0) {
        operands[count++] = loop_property("llvm.loop.interleave.count", i32, (unsigned)interleave);
    }
    LLVMMetadataRef node = LLVMMDNodeInContext2(g_ctx, operands, count);
    // The node's first operand is the node itself, which is what keeps two loops with
    // the same hints apart.
    LLVMMetadataReplaceAllUsesWith(self, node);
    LLVMValueRef id = LLVMMetadataAsValue(g_ctx, node);
    unsigned loop_kind = LLVMGetMDKindIDInContext(g_ctx, "llvm.loop", (unsigned)strlen("llvm.loop"));
    LLVMValueRef block = LLVMBasicBlockAsValue(block_for(header));
    for (LLVMUseRef use = LLVMGetFirstUse(block); use; use = LLVMGetNextUse(use)) {
        LLVMValueRef user = LLVMGetUser(use);
        if (!LLVMIsAInstruction(user)) continue;
        if (LLVMGetMetadata(user, loop_entry_kind())) {
            LLVMSetMetadata(user, loop_entry_kind(), NULL);
        } else {
            LLVMSetMetadata(user, loop_kind, id);
        }
    }
}

// `@symbol` on an `extern fn`: the declaration made under the Prismio name `name`
// is the C function `symbol`. A declaration of that symbol already there is the same
// function when the types agree. 1 when they do not, or the symbol is something else.
int ir_function_rename(const char *name, const char *symbol) {
    LLVMValueRef function = LLVMGetNamedFunction(g_module, name);
    if (!function || strcmp(name, symbol) == 0) return 0;
    if (LLVMGetNamedGlobal(g_module, symbol)) return 1;
    LLVMValueRef existing = LLVMGetNamedFunction(g_module, symbol);
    if (!existing) {
        LLVMSetValueName2(function, symbol, strlen(symbol));
        return 0;
    }
    if (!LLVMIsDeclaration(existing)
        || LLVMGlobalGetValueType(existing) != LLVMGlobalGetValueType(function)) {
        return 1;
    }
    LLVMReplaceAllUsesWith(function, existing);
    LLVMDeleteFunction(function);
    return 0;
}

int ir_alloca(const char *type, const char *name) {
    for (int i = 0; i < g_alloca_count; i++) {
        if (strcmp(g_allocas[i].name, name) == 0) return -1; // already allocated
    }
    if (g_alloca_count >= MAX_NAMED) backend_fail("too many locals", name);

    LLVMTypeRef ty = type_from_key(type);

    // Always emitted in the entry block, wherever codegen currently is. The
    // frontend now creates each local at its declaration, which for a `let`
    // inside a loop body would otherwise allocate again on every iteration.
    // Inserted before the entry block's terminator once it has one, so the
    // alloca cannot end up after a branch.
    LLVMValueRef entry_term = LLVMGetBasicBlockTerminator(g_entry_block);
    if (entry_term) {
        LLVMPositionBuilderBefore(g_alloca_builder, entry_term);
    } else {
        LLVMPositionBuilderAtEnd(g_alloca_builder, g_entry_block);
    }
    LLVMValueRef slot = LLVMBuildAlloca(g_alloca_builder, ty, name);

    strncpy(g_allocas[g_alloca_count].name, name, NAME_LEN - 1);
    g_allocas[g_alloca_count].name[NAME_LEN - 1] = '\0';
    g_allocas[g_alloca_count].value = slot;
    g_allocas[g_alloca_count].type = ty;
    g_alloca_count++;
    return intern_value(slot);
}

// A place in the function being written, to come back to once the rest of it is there
// (src/ir/objects.psm). It is the instruction the place follows, or none where it opens a block;
// two places with nothing between them are one, so what is written there stays in order.
typedef struct {
    LLVMBasicBlockRef block;
    LLVMValueRef after;
} IrMark;

static IrMark *g_marks;
static int g_mark_capacity;
static int g_mark_count;
static LLVMBasicBlockRef g_mark_block;
static LLVMValueRef g_mark_next;
static LLVMMetadataRef g_mark_loc;

int ir_mark(void) {
    LLVMBasicBlockRef block = LLVMGetInsertBlock(g_builder);
    if (block_done()) return -1;
    LLVMValueRef after = LLVMGetLastInstruction(block);
    if (g_mark_count > 0 && g_marks[g_mark_count - 1].block == block
        && g_marks[g_mark_count - 1].after == after) {
        return g_mark_count - 1;
    }
    grow_table((void **)&g_marks, &g_mark_capacity, g_mark_count, sizeof(IrMark), INITIAL_VALUES,
               "the mark table");
    g_marks[g_mark_count].block = block;
    g_marks[g_mark_count].after = after;
    return g_mark_count++;
}

void ir_marks_clear(void) { g_mark_count = 0; }

static LLVMValueRef mark_next(const IrMark *mark) {
    LLVMValueRef next = mark->after ? LLVMGetNextInstruction(mark->after)
                                    : LLVMGetFirstInstruction(mark->block);
    while (next && LLVMGetInstructionOpcode(next) == LLVMPHI) next = LLVMGetNextInstruction(next);
    return next;
}

// Writes at the place `id` until `ir_mark_leave(id)`.
void ir_mark_enter(int id) {
    if (id < 0 || id >= g_mark_count) backend_fail("mark out of range", NULL);
    LLVMValueRef next = mark_next(&g_marks[id]);
    g_mark_block = LLVMGetInsertBlock(g_builder);
    g_mark_next = next;
    g_mark_open = 1;
    g_mark_loc = LLVMGetCurrentDebugLocation2(g_builder);
    if (!next) {
        LLVMPositionBuilderAtEnd(g_builder, g_marks[id].block);
        return;
    }
    LLVMMetadataRef loc = LLVMInstructionGetDebugLoc(next);
    LLVMPositionBuilderBefore(g_builder, next);
    LLVMSetCurrentDebugLocation2(g_builder, loc ? loc : g_mark_loc);
}

void ir_mark_leave(int id) {
    g_mark_open = 0;
    // What was written is now what the place follows.
    g_marks[id].after = g_mark_next ? LLVMGetPreviousInstruction(g_mark_next)
                                    : LLVMGetLastInstruction(g_marks[id].block);
    LLVMPositionBuilderAtEnd(g_builder, g_mark_block);
    LLVMSetCurrentDebugLocation2(g_builder, g_mark_loc);
}

// A local of the frame that holds nothing until something is stored in it.
void ir_empty_slot(const char *type, const char *name) {
    if (g_alloca_count >= MAX_NAMED) backend_fail("too many locals", name);
    LLVMBasicBlockRef here = LLVMGetInsertBlock(g_builder);
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef first = LLVMGetFirstInstruction(g_entry_block);
    if (first) LLVMPositionBuilderBefore(g_builder, first);
    else LLVMPositionBuilderAtEnd(g_builder, g_entry_block);
    LLVMValueRef slot = LLVMBuildAlloca(g_builder, ty, name);
    LLVMBuildStore(g_builder, LLVMConstNull(ty), slot);
    LLVMPositionBuilderAtEnd(g_builder, here);
    strncpy(g_allocas[g_alloca_count].name, name, NAME_LEN - 1);
    g_allocas[g_alloca_count].name[NAME_LEN - 1] = '\0';
    g_allocas[g_alloca_count].value = slot;
    g_allocas[g_alloca_count].type = ty;
    g_alloca_count++;
}

void ir_empty_store(const char *type, const char *name) {
    LLVMValueRef slot = lookup_named(g_allocas, g_alloca_count, name, NULL);
    if (!slot) backend_fail("store to unknown local", name);
    LLVMBuildStore(g_builder, LLVMConstNull(type_from_key(type)), slot);
}

int ir_load(const char *type, const char *ptr_name) {
    LLVMTypeRef ty = NULL;
    LLVMValueRef ptr = lookup_named(g_allocas, g_alloca_count, ptr_name, &ty);
    if (!ptr) {
        ptr = lookup_named(g_params, g_param_count, ptr_name, &ty);
    }
    if (!ptr) backend_fail("load from unknown local", ptr_name);
    return intern_value(LLVMBuildLoad2(g_builder, type_from_key(type), ptr, ""));
}

// Where a local is, for `&x`.
int ir_slot_address(const char *name) {
    LLVMValueRef ptr = lookup_named(g_allocas, g_alloca_count, name, NULL);
    if (!ptr) backend_fail("address of an unknown local", name);
    return intern_value(ptr);
}

void ir_store(const char *type, const char *value, const char *ptr_name) {
    LLVMValueRef ptr = lookup_named(g_allocas, g_alloca_count, ptr_name, NULL);
    if (!ptr) ptr = lookup_named(g_params, g_param_count, ptr_name, NULL);
    if (!ptr) backend_fail("store to unknown local", ptr_name);
    if (block_done()) return;
    LLVMBuildStore(g_builder, resolve_value(value, type), ptr);
}
// M6, first slice. Scalar accesses carry the same four leaves clang emits:
// `double`, `any pointer`, `int`, and `long long`.
//
// The measurement this exists for: `system_movement` in g4 reloads the list
// handle, its `len`, its `elem_size` and its `data` on every element of every
// list, because an untagged `store double` may -- as far as LLVM knows -- clobber
// any of them. It cannot hoist, and it cannot vectorise. The reproduction in
// M6 priced type-based aliasing alone at 1.73x on that loop -- see
// aif/evidence/RESULTS-M6-struct-path-tbaa.md -- which is
// more than g4's whole 1.80x gap against idiomatic Rust.
//
// **The tree is clang's, node for node, and that is the load-bearing part.** An
// access with no tag may alias anything, and two tags under *different* roots
// are may-alias too -- so tagging one side of a pairing is not a partial win but
// no win at all. The list header is read by `list_get_inline`, which is C
// compiled by clang and tagged `!{"int", "omnipotent char", "Simple C/C++
// TBAA"}`; these have to hang off that same root to be comparable with it.
//
static LLVMMetadataRef tbaa_root(void) {
    LLVMMetadataRef root_name = LLVMMDStringInContext2(
        g_ctx, "Simple C/C++ TBAA", strlen("Simple C/C++ TBAA"));
    return LLVMMDNodeInContext2(g_ctx, &root_name, 1);
}

static LLVMMetadataRef tbaa_offset(unsigned long long offset) {
    return LLVMValueAsMetadata(
        LLVMConstInt(LLVMInt64TypeInContext(g_ctx), offset, 0));
}

static LLVMMetadataRef tbaa_omni(void) {
    LLVMMetadataRef zero = LLVMValueAsMetadata(
        LLVMConstInt(LLVMInt64TypeInContext(g_ctx), 0, 0));
    LLVMMetadataRef char_name = LLVMMDStringInContext2(
        g_ctx, "omnipotent char", strlen("omnipotent char"));
    LLVMMetadataRef char_ops[3] = { char_name, tbaa_root(), zero };
    return LLVMMDNodeInContext2(g_ctx, char_ops, 3);
}

static LLVMMetadataRef tbaa_leaf(const char *name) {
    LLVMMetadataRef zero = tbaa_offset(0);
    LLVMMetadataRef leaf_name = LLVMMDStringInContext2(g_ctx, name, strlen(name));
    LLVMMetadataRef leaf_ops[3] = { leaf_name, tbaa_omni(), zero };
    return LLVMMDNodeInContext2(g_ctx, leaf_ops, 3);
}

static LLVMValueRef scalar_tbaa_tag(const char *name) {
    LLVMMetadataRef leaf = tbaa_leaf(name);
    LLVMMetadataRef tag_ops[3] = { leaf, leaf, tbaa_offset(0) };
    return LLVMMetadataAsValue(g_ctx, LLVMMDNodeInContext2(g_ctx, tag_ops, 3));
}

// The leaf a type key belongs under, or NULL for one that is left untagged.
//
// **`ptr` is one class, not one per pointee, and that is what makes it safe
// here.** `src/` reads a node handle as a different node through `Ptr` --
// the live gap this language still has -- and clang's own tree already puts every
// pointer under a single "any pointer", so punning stays inside one class and
// cannot produce a wrong NoAlias. A per-pointee tree would break the compiler
// silently; this one cannot.
//
// The narrow scalars (`i1`, `i8`, `i16`) and every aggregate stay untagged,
// which is the conservative answer: an untagged access may alias anything.
static const char *tbaa_leaf_for(const char *type) {
    if (!type) return NULL;
    if (strcmp(type, "double") == 0) return "double";
    if (strcmp(type, "ptr") == 0 || strcmp(type, "ptrptr") == 0) return "any pointer";
    if (strcmp(type, "i32") == 0) return "int";
    if (strcmp(type, "i64") == 0) return "long long";
    return NULL;
}

static void tag_scalar(LLVMValueRef inst, const char *type) {
    const char *leaf = tbaa_leaf_for(type);
    if (!leaf) return;
    unsigned kind = LLVMGetMDKindIDInContext(g_ctx, "tbaa", strlen("tbaa"));
    LLVMSetMetadata(inst, kind, scalar_tbaa_tag(leaf));
}

// M6, second slice. A scalar leaf says that a `double` cannot alias a pointer;
// a struct path additionally says that `p.x` cannot alias `p.y` when both are
// doubles. The base node is built from the LLVM record that field access really
// selected, and every offset comes from that record's target data layout.
// Declaration order cannot enter here: LAYOUT 7 may reorder fields before the
// body is set, and LAYOUT 6 may put the tail in a separate cold record.
static LLVMValueRef struct_record_tbaa_tag(const StructType *s, int cold,
                                            unsigned record_index,
                                            const char *access_type) {
    const char *access_name = tbaa_leaf_for(access_type);
    if (!access_name || !s || !s->path_tbaa
        || record_index >= (unsigned)s->field_count + 1) return NULL;

    LLVMTypeRef record = cold ? s->cold : s->type;
    int first = cold ? s->hot_count : 0;
    int count = cold ? s->field_count - s->hot_count : s->field_count;
    if (!cold && s->hot_count > 0) count = s->hot_count + 1;
    if (!record || record_index >= (unsigned)count) return NULL;

    const char *declared = NULL;
    if (!cold && s->hot_count > 0 && record_index == (unsigned)s->hot_count) {
        declared = "ptr";
    } else {
        declared = s->field_keys[first + (int)record_index];
    }
    const char *declared_name = tbaa_leaf_for(declared);
    if (!declared_name || strcmp(declared_name, access_name) != 0) return NULL;

    char base_name[NAME_LEN + 32];
    snprintf(base_name, sizeof(base_name), "Prismio struct %s%s", s->name,
             cold ? ".cold" : (s->hot_count > 0 ? ".hot" : ""));
    LLVMMetadataRef base_ops[1 + 2 * 65];
    base_ops[0] = LLVMMDStringInContext2(g_ctx, base_name, strlen(base_name));
    LLVMTargetDataRef layout = LLVMGetModuleDataLayout(g_module);
    for (int i = 0; i < count; i++) {
        const char *key = (!cold && s->hot_count > 0 && i == s->hot_count)
            ? "ptr" : s->field_keys[first + i];
        const char *name = tbaa_leaf_for(key);
        base_ops[1 + 2 * i] = name ? tbaa_leaf(name) : tbaa_omni();
        base_ops[2 + 2 * i] = tbaa_offset(
            LLVMOffsetOfElement(layout, record, (unsigned)i));
    }
    LLVMMetadataRef base = LLVMMDNodeInContext2(g_ctx, base_ops,
                                                (size_t)(1 + 2 * count));
    LLVMMetadataRef tag_ops[3] = {
        base,
        tbaa_leaf(access_name),
        tbaa_offset(LLVMOffsetOfElement(layout, record, record_index)),
    };
    return LLVMMetadataAsValue(g_ctx, LLVMMDNodeInContext2(g_ctx, tag_ops, 3));
}

static LLVMValueRef struct_field_tbaa_tag(const StructType *s, int field_index,
                                           const char *access_type) {
    if (!s || field_index < 0 || field_index >= s->field_count) return NULL;
    int cold = s->hot_count > 0 && field_index >= s->hot_count;
    unsigned record_index = cold ? (unsigned)(field_index - s->hot_count)
                                 : (unsigned)field_index;
    return struct_record_tbaa_tag(s, cold, record_index, access_type);
}

static void tag_struct_field(LLVMValueRef inst, const char *struct_name,
                             int field_index, const char *type) {
    LLVMValueRef tag = struct_field_tbaa_tag(struct_entry(struct_name), field_index, type);
    if (!tag) {
        tag_scalar(inst, type);
        return;
    }
    unsigned kind = LLVMGetMDKindIDInContext(g_ctx, "tbaa", strlen("tbaa"));
    LLVMSetMetadata(inst, kind, tag);
}

static void tag_struct_record(LLVMValueRef inst, const StructType *s, int cold,
                              unsigned record_index, const char *type) {
    LLVMValueRef tag = struct_record_tbaa_tag(s, cold, record_index, type);
    if (!tag) return;
    unsigned kind = LLVMGetMDKindIDInContext(g_ctx, "tbaa", strlen("tbaa"));
    LLVMSetMetadata(inst, kind, tag);
}

// Raw `Ptr` is Prismio's explicit type-punning escape hatch. A struct that an
// extern converts to or from `Ptr` cannot use a distinct struct base: doing so
// would give LLVM C-style strict-aliasing permission across two names for the
// same bytes. The frontend marks those signatures before emitting any access;
// their fields retain slice 1's scalar tags instead.
void ir_struct_disable_path_tbaa(const char *struct_name) {
    if (!struct_name || !*struct_name) return;
    struct_entry(struct_name)->path_tbaa = 0;
}

// E5. The `RtList` header and its element block are two allocations, and
// `!alias.scope` is where that fact goes. TBAA cannot carry it.
//
// `l->len` is an `i32` under leaf "int", and so is every element of a
// `List<Int>` -- the same leaf, so a loop that pushes must reload `len` out of
// the header after each element store, the length recurrence stays in memory
// and the loop stays scalar. E1 made `benchLargeBufferCopy`'s fill loop
// checkless and it still measured 0.994 for exactly this reason;
// `aif/evidence/RESULTS-push-predication.md` names it. Task 0.2 found the same
// collision holding the `len` load in `ir_list_flat_elem`.
//
// **Giving the header its own leaf is not the fix.** In C both really are `int`
// lvalues; `list_get_inline` is compiled by clang and tags them identically
// because it must. A distinct leaf would declare codegen's accesses NoAlias
// with the curated runtime's accesses to the same fields, which is wrong.
// Scopes are per-region rather than per-type and leave the runtime's tags
// alone: an *unscoped* access -- everything clang compiles, and every store
// through an address `ir_list_flat_elem` handed back -- stays may-alias with
// both, so this can only remove a false dependence, never create a true one.
//
// **One pair for the module, not one per loop.** The statement is universal: no
// element body is ever an `RtList` header. `data` is its own `rt_alloc` or its
// own arena bump on every path in `lang_runtime.c`, and an element type is
// stored inline only when it is flat -- no pointer anywhere inside it -- while a
// header is two pointers and five counters. `List<List<Int>>` keeps the boxed
// representation and never reaches these tags.
//
// **It does not separate two headers, and that half is not done here.** Two
// receivers in one loop are both header accesses, so `target`'s length store
// still blocks `source`'s length load; what discharges that is `noalias` on the
// list constructors -- see ir_declare_function_fresh -- which is a fact about
// allocation rather than about regions. Measured on the two-list fill loop:
// scopes alone move it not at all, and the two together vectorise it.
//
// The scope names are strings rather than self-references. LangRef allows
// either -- "if the name is a string then it can be combined across functions
// and translation units" -- a string is already unique within this module, and
// the self-referential form needs LLVMTemporaryMDNode, which prismio_llvm.h's
// hand-written fallback declarations do not have.
static LLVMMetadataRef list_region_scope(int elements) {
    const char *domain_text = "prismio container";
    LLVMMetadataRef domain_name =
        LLVMMDStringInContext2(g_ctx, domain_text, strlen(domain_text));
    LLVMMetadataRef domain = LLVMMDNodeInContext2(g_ctx, &domain_name, 1);
    const char *text = elements ? "prismio list elements" : "prismio list header";
    LLVMMetadataRef ops[2] = {
        LLVMMDStringInContext2(g_ctx, text, strlen(text)),
        domain,
    };
    return LLVMMDNodeInContext2(g_ctx, ops, 2);
}

// `alias.scope` says where this access is; `noalias` says where it is not. Both
// are needed: ScopedNoAliasAA answers NoAlias only when one access's scope list
// is contained in the other's noalias list.
static void tag_list_region(LLVMValueRef inst, int elements) {
    LLVMMetadataRef here = list_region_scope(elements);
    LLVMMetadataRef there = list_region_scope(!elements);
    LLVMSetMetadata(inst, LLVMGetMDKindIDInContext(g_ctx, "alias.scope", 11),
                    LLVMMetadataAsValue(g_ctx, LLVMMDNodeInContext2(g_ctx, &here, 1)));
    LLVMSetMetadata(inst, LLVMGetMDKindIDInContext(g_ctx, "noalias", 7),
                    LLVMMetadataAsValue(g_ctx, LLVMMDNodeInContext2(g_ctx, &there, 1)));
}

// Valid list lengths, capacities and element strides are nonnegative i32s.
// In particular, a signed `head < list_len(queue)` then also establishes the
// unsigned upper bound used by the total (zero-on-failure) scalar accessor.
static void tag_list_count_range(LLVMContextRef ctx, LLVMValueRef load) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMMetadataRef limits[2] = {
        LLVMValueAsMetadata(LLVMConstNull(i32)),
        LLVMValueAsMetadata(LLVMConstInt(i32, 2147483648ULL, 0)),
    };
    LLVMSetMetadata(load, LLVMGetMDKindIDInContext(ctx, "range", 5),
        LLVMMetadataAsValue(ctx, LLVMMDNodeInContext2(ctx, limits, 2)));
}

static void tag_invariant_load(LLVMValueRef load) {
    unsigned kind = LLVMGetMDKindIDInContext(g_ctx, "invariant.load", 14);
    LLVMMetadataRef empty = LLVMMDNodeInContext2(g_ctx, NULL, 0);
    LLVMSetMetadata(load, kind, LLVMMetadataAsValue(g_ctx, empty));
}

static void tag_list_header(LLVMValueRef inst, const char *type) {
    tag_scalar(inst, type);
    tag_list_region(inst, 0);
    // A store returns void; only loads may carry !range.
    if (strcmp(type, "i32") == 0 && LLVMTypeOf(inst) == LLVMInt32TypeInContext(g_ctx)) {
        tag_list_count_range(g_ctx, inst);
    }
}

static void tag_list_element(LLVMValueRef inst, const char *type) {
    tag_scalar(inst, type);
    tag_list_region(inst, 1);
}

// A `Bool` element is a byte in the block and is stored and loaded as `i8`, the
// way clang stores a `bool`. `i1` is not a byte-sized type to LLVM: the
// vectoriser scalarises a loop of `store i1` into one store per lane, and
// LoopIdiomRecognize cannot read `i1 true` as a byte pattern, so a fill of a
// `Vec<Bool>` ran as merged scalar stores where C++'s `vector<uint8_t>` fill is
// a memset. The runtime's boxed paths already write the value's low byte, which
// is the same 0 or 1.
//
// A load reads the byte as "not zero" rather than truncating it. The two agree
// on every byte this writes; the difference is the shape a branch sees. AArch64's
// runtime unrolling for Apple cores fires on a loop whose exit or early continue
// is an `icmp` fed by a load, and a `trunc` is not one: prime_sieve's counting
// loop stayed rolled while C++'s byte test unrolled by eight.
static LLVMTypeRef element_memory_type(LLVMTypeRef elemty) {
    if (LLVMGetTypeKind(elemty) == LLVMIntegerTypeKind && LLVMGetIntTypeWidth(elemty) == 1) {
        return LLVMInt8TypeInContext(g_ctx);
    }
    return elemty;
}

static LLVMValueRef element_to_memory(LLVMValueRef value) {
    LLVMTypeRef ty = LLVMTypeOf(value);
    if (element_memory_type(ty) == ty) return value;
    return LLVMBuildZExt(g_builder, value, element_memory_type(ty), "");
}

static LLVMValueRef element_from_memory(LLVMValueRef loaded, LLVMTypeRef elemty) {
    if (element_memory_type(elemty) == elemty) return loaded;
    return LLVMBuildICmp(g_builder, LLVMIntNE, loaded,
                         LLVMConstNull(LLVMTypeOf(loaded)), "");
}


// Alignment is the pointee's ABI alignment, which LLVM requires of an atomic access and
// every access through a typed pointer states.
static unsigned pointee_align(LLVMTypeRef ty) {
    return LLVMABIAlignmentOfType(LLVMGetModuleDataLayout(g_module), ty);
}

// An atomic access must be naturally aligned, whatever the target's ABI says of a plain one.
// The module has no data layout while its IR is built, so `pointee_align` answers LLVM's
// default (an `i64` at 4), and an 8-byte atomic stated `align 4` is under-aligned: LLVM then
// lowers it to a `__atomic_*` libcall, which a Linux or Windows link does not resolve and a
// freestanding build has nowhere to find. The access is only defined for an address that is
// aligned to its size, so that is the alignment to state.
static unsigned atomic_align(LLVMTypeRef ty) {
    unsigned natural = pointee_align(ty);
    unsigned long long size = LLVMStoreSizeOfType(LLVMGetModuleDataLayout(g_module), ty);
    int power_of_two = size != 0 && (size & (size - 1)) == 0;
    return power_of_two && size > natural && size <= 16 ? (unsigned)size : natural;
}

// The alignment an access of `ty` at `ptr` may claim: its type's, unless `ptr` is a field
// of a `packed struct`. Such a field starts wherever the one before it ended, so its
// address is aligned only as the struct is, to one byte; left to LLVM, a load takes its
// type's ABI alignment, and `load i32 ..., align 4` at an odd offset is undefined -- and
// faults on a strict-alignment target. Read off the address rather than passed in, because
// every field access (a read, a write, a literal's initialiser, one through a typed
// pointer) computes its address with the GEP this looks at, and not all of them know which
// struct it is. Sema keeps whatever is reached *through* a packed field aligned to one
// byte (semaCheckPackedStructs), so one level is the whole of it.
static unsigned access_align(LLVMValueRef ptr, LLVMTypeRef ty) {
    int gep = LLVMIsAGetElementPtrInst(ptr) != NULL
           || (LLVMIsAConstantExpr(ptr) && LLVMGetConstOpcode(ptr) == LLVMGetElementPtr);
    if (gep) {
        LLVMTypeRef source = LLVMGetGEPSourceElementType(ptr);
        if (LLVMGetTypeKind(source) == LLVMStructTypeKind && LLVMIsPackedStruct(source)) return 1;
    }
    return pointee_align(ty);
}

// Load/store through a pointer *value* rather than a named local. Struct fields
// and array elements are addresses produced by a GEP, so they have no name to
// look up -- the text backend reached them by emitting `store ... ptr %tN`
// directly, which is one of the things ir_append was being used for.
int ir_load_ptr(const char *type, const char *ptr_value) {
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef load = LLVMBuildLoad2(g_builder, ty, resolve_value(ptr_value, "ptr"), "");
    tag_scalar(load, type);
    LLVMSetAlignment(load, access_align(LLVMGetOperand(load, 0), ty));
    return intern_value(load);
}

void ir_store_ptr(const char *type, const char *value, const char *ptr_value) {
    if (block_done()) return;
    LLVMValueRef store = LLVMBuildStore(g_builder, resolve_value(value, type),
                                        resolve_value(ptr_value, "ptr"));
    tag_scalar(store, type);
    LLVMSetAlignment(store, access_align(LLVMGetOperand(store, 1), type_from_key(type)));
}

// Memory through an integer address, and the machine instructions Prismio has no
// syntax for: the backend half of `__builtin_mem_*` and `__builtin_asm*`
// (src/common/mem_builtins.psm). A freestanding program reads and writes a device
// register at a number, and an address is a `Usize`, not a `Ptr`, so nothing here
// is derived from a Prismio value's provenance.
//
// `mode` is how the access is ordered: 0 plain, 1 volatile (the compiler may not
// drop, merge or reorder it against another volatile access), 2 atomic and
// sequentially consistent. Every access is marked with its natural alignment,
// which LLVM requires of an atomic one; an address that is not naturally aligned
// is undefined behaviour, as it is in C.
#define MEM_PLAIN 0
#define MEM_VOLATILE 1
#define MEM_ATOMIC 2
// `uload`/`ustore`: plain, at alignment 1, and tagged as byte storage. The tag is
// a leaf of its own under clang's root, so LLVM knows a store through it cannot
// change an `int` or a pointer -- in particular the list header the curated
// `mem_bytes_address` reads before each access. Untagged, every Buffer write made
// the next one reload the header, which was the whole of `binary_codec`'s encode
// gap to C++. Every width shares the one leaf, so a 2-byte store and a 4-byte load
// of overlapping bytes still alias each other.
#define MEM_BYTES 3

static LLVMValueRef mem_address(const char *addr_type, const char *addr) {
    return LLVMBuildIntToPtr(g_builder, resolve_value(addr, addr_type),
                             LLVMPointerTypeInContext(g_ctx, 0), "");
}

static void mem_mark(LLVMValueRef access, LLVMTypeRef ty, int mode) {
    if (mode == MEM_BYTES) {
        LLVMSetAlignment(access, 1);
        unsigned kind = LLVMGetMDKindIDInContext(g_ctx, "tbaa", strlen("tbaa"));
        LLVMSetMetadata(access, kind, scalar_tbaa_tag("prismio bytes"));
        return;
    }
    LLVMSetAlignment(access, LLVMGetIntTypeWidth(ty) / 8);
    if (mode == MEM_VOLATILE) LLVMSetVolatile(access, 1);
    if (mode == MEM_ATOMIC) LLVMSetOrdering(access, LLVMAtomicOrderingSequentiallyConsistent);
}

int ir_mem_load(const char *type, const char *addr_type, const char *addr, int mode) {
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef load = LLVMBuildLoad2(g_builder, ty, mem_address(addr_type, addr), "");
    mem_mark(load, ty, mode);
    return intern_value(load);
}

void ir_mem_store(const char *type, const char *value, const char *addr_type,
                  const char *addr, int mode) {
    if (block_done()) return;
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef store = LLVMBuildStore(g_builder, resolve_value(value, type),
                                        mem_address(addr_type, addr));
    mem_mark(store, ty, mode);
}

// `op` is 0 swap, 1 add, 2 sub, 3 and, 4 or, 5 xor. Answers the value that was
// there before.
int ir_mem_rmw(int op, const char *type, const char *addr_type, const char *addr,
               const char *value) {
    static const int ops[] = {
        LLVMAtomicRMWBinOpXchg, LLVMAtomicRMWBinOpAdd, LLVMAtomicRMWBinOpSub,
        LLVMAtomicRMWBinOpAnd, LLVMAtomicRMWBinOpOr, LLVMAtomicRMWBinOpXor,
    };
    if (op < 0 || op > 5) backend_fail("unknown atomic operation", NULL);
    LLVMValueRef rmw = LLVMBuildAtomicRMW(
        g_builder, ops[op], mem_address(addr_type, addr), resolve_value(value, type),
        LLVMAtomicOrderingSequentiallyConsistent, 0);
    LLVMSetAlignment(rmw, LLVMGetIntTypeWidth(type_from_key(type)) / 8);
    return intern_value(rmw);
}

// Stores `desired` if the location holds `expected`; answers what it held, so
// the caller compares it with `expected` to learn whether the store happened.
int ir_mem_cmpxchg(const char *type, const char *addr_type, const char *addr,
                   const char *expected, const char *desired) {
    LLVMValueRef cas = LLVMBuildAtomicCmpXchg(
        g_builder, mem_address(addr_type, addr), resolve_value(expected, type),
        resolve_value(desired, type), LLVMAtomicOrderingSequentiallyConsistent,
        LLVMAtomicOrderingSequentiallyConsistent, 0);
    LLVMSetAlignment(cas, LLVMGetIntTypeWidth(type_from_key(type)) / 8);
    return intern_value(LLVMBuildExtractValue(g_builder, cas, 0, ""));
}

// The operations behind a typed pointer's address methods and constructors
// (PTR_PLAN (removed; git history) stage 4), one entry because each is a few LLVM instructions over the
// same three things: the pointee's layout, the pointer-sized integer, and a null that
// stands for "absent". `elem_key` is the pointee's own key, so a stride and an alignment
// are the data layout's -- a `{ i32, i32, i16 }` steps 12 bytes and a packed struct is
// aligned to 1. Kinds are src/common/mem_builtins.psm's ptrOpKind:
//
//    1 offset(p, n)          getelementptr inbounds elem, p, n
//    2 byteOffset(p, n)      getelementptr inbounds i8, p, n
//    3 wrappingOffset(p, n)  getelementptr elem, p, n -- no `inbounds`, the form a ring needs
//    4 diff(p, q)            elements from q to p, exact, as an Int
//    5 aligned(p, a)         (address & (a - 1)) == 0, `a` a power of two
//    6 same(p, q)            where they point, not what they hold
//    7 advance(p, n, limit)  p + n, or null if that passes `limit` in the direction of travel;
//                            one past `limit` is the end and is allowed, as it is for offset
//    8 fromAddress(a)        the pointer at a number, unchecked
//    9 at(a)                 null for 0 or an address the pointee cannot sit at
//   10 cast(p)               the same word, a new type
//   11 castAligned(p)        null when p's address cannot hold the pointee
//
// The select in 7, 9 and 11 is on purpose: the `inbounds` offset of 7 is poison when the
// answer is null, and a select does not use the arm it does not choose.
static LLVMValueRef ptr_index(LLVMValueRef n, LLVMTypeRef ip) {
    unsigned have = LLVMGetIntTypeWidth(LLVMTypeOf(n));
    unsigned want = LLVMGetIntTypeWidth(ip);
    if (have < want) return LLVMBuildSExt(g_builder, n, ip, "");
    if (have > want) return LLVMBuildTrunc(g_builder, n, ip, "");
    return n;
}

int ir_ptr_op(int kind, const char *elem_key, const char *a, const char *b, const char *c) {
    LLVMTargetDataRef layout = LLVMGetModuleDataLayout(g_module);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef ip = LLVMIntPtrTypeInContext(g_ctx, layout);
    const char *ip_key = LLVMGetIntTypeWidth(ip) == 32 ? "i32" : "i64";
    LLVMTypeRef elem = (elem_key && elem_key[0]) ? type_from_key(elem_key)
                                                 : LLVMInt8TypeInContext(g_ctx);
    LLVMValueRef zero = LLVMConstInt(ip, 0, 0);
    switch (kind) {
    case 1:
    case 2:
    case 3: {
        LLVMValueRef idx[1] = { ptr_index(resolve_value(b, "i32"), ip) };
        LLVMTypeRef step = kind == 2 ? LLVMInt8TypeInContext(g_ctx) : elem;
        LLVMValueRef base = resolve_value(a, "ptr");
        return intern_value(kind == 3 ? LLVMBuildGEP2(g_builder, step, base, idx, 1, "")
                                      : LLVMBuildInBoundsGEP2(g_builder, step, base, idx, 1, ""));
    }
    case 4: {
        LLVMValueRef d = LLVMBuildPtrDiff2(g_builder, elem, resolve_value(a, "ptr"),
                                           resolve_value(b, "ptr"), "");
        return intern_value(LLVMBuildTrunc(g_builder, d, LLVMInt32TypeInContext(g_ctx), ""));
    }
    case 5: {
        LLVMValueRef addr = LLVMBuildPtrToInt(g_builder, resolve_value(a, "ptr"), ip, "");
        LLVMValueRef mask = LLVMBuildSub(g_builder, resolve_value(b, ip_key),
                                         LLVMConstInt(ip, 1, 0), "");
        LLVMValueRef low = LLVMBuildAnd(g_builder, addr, mask, "");
        return intern_value(LLVMBuildICmp(g_builder, LLVMIntEQ, low, zero, ""));
    }
    case 6:
        return intern_value(LLVMBuildICmp(g_builder, LLVMIntEQ, resolve_value(a, "ptr"),
                                          resolve_value(b, "ptr"), ""));
    // `advance(n, limit)`: the step, or none past `limit`. Neither half may assume what the
    // check is there to establish. The room is a plain `sdiv`, because the `exact` one
    // LLVMBuildPtrDiff2 emits is poison when `limit` is not a whole number of elements away
    // -- as it is not, for a 12-byte struct, from a `limit` of another allocation -- and a
    // poison condition selects poison rather than none. The step is a plain GEP, because
    // `inbounds` is a claim that `p` and `p + n` share an allocation, which a `limit` from
    // somewhere else does not make true.
    case 7: {
        LLVMValueRef p = resolve_value(a, "ptr");
        LLVMValueRef n = ptr_index(resolve_value(b, "i32"), ip);
        LLVMValueRef limit = resolve_value(c, "ptr");
        LLVMValueRef bytes = LLVMBuildSub(g_builder, LLVMBuildCast(g_builder, LLVMPtrToAddr, limit, ip, ""),
                                          LLVMBuildCast(g_builder, LLVMPtrToAddr, p, ip, ""), "");
        unsigned long long size = LLVMABISizeOfType(layout, elem);
        LLVMValueRef room = size == 1 ? bytes
                                      : LLVMBuildSDiv(g_builder, bytes, LLVMConstInt(ip, size, 0), "");
        LLVMValueRef forward = LLVMBuildICmp(g_builder, LLVMIntSGE, n, zero, "");
        LLVMValueRef fits_up = LLVMBuildICmp(g_builder, LLVMIntSLE, n, room, "");
        LLVMValueRef fits_down = LLVMBuildICmp(g_builder, LLVMIntSGE, n, room, "");
        LLVMValueRef fits = LLVMBuildSelect(g_builder, forward, fits_up, fits_down, "");
        LLVMValueRef idx[1] = { n };
        LLVMValueRef moved = LLVMBuildGEP2(g_builder, elem, p, idx, 1, "");
        return intern_value(LLVMBuildSelect(g_builder, fits, moved, LLVMConstNull(ptr_ty), ""));
    }
    case 8:
        return intern_value(LLVMBuildIntToPtr(g_builder, resolve_value(a, ip_key), ptr_ty, ""));
    case 9:
    case 11: {
        LLVMValueRef p = kind == 9 ? LLVMBuildIntToPtr(g_builder, resolve_value(a, ip_key), ptr_ty, "")
                                   : resolve_value(a, "ptr");
        LLVMValueRef addr = LLVMBuildPtrToInt(g_builder, p, ip, "");
        unsigned long long align = LLVMABIAlignmentOfType(layout, elem);
        LLVMValueRef low = LLVMBuildAnd(g_builder, addr, LLVMConstInt(ip, align - 1, 0), "");
        LLVMValueRef aligned = LLVMBuildICmp(g_builder, LLVMIntEQ, low, zero, "");
        LLVMValueRef present = LLVMBuildICmp(g_builder, LLVMIntNE, addr, zero, "");
        LLVMValueRef ok = LLVMBuildAnd(g_builder, aligned, present, "");
        return intern_value(LLVMBuildSelect(g_builder, ok, p, LLVMConstNull(ptr_ty), ""));
    }
    case 10:
        return intern_value(resolve_value(a, "ptr"));
    }
    backend_fail("unknown pointer operation", elem_key);
    return 0;
}

// A load or store through a typed pointer (PTR_PLAN (removed; git history)): of the pointee, or of a field
// of a struct pointee, whose address is a GEP like any other. The pointer stays a pointer,
// so LLVM keeps its provenance; `is_volatile` comes from the type (`Ptr<volatile T>`) or the
// method (`readVolatile`), never from a number.
//
// **No TBAA tag.** A tag tells LLVM that a `double` and a `long long` are never the same
// bytes, and `Ptr<U>.cast(p)` exists to make them so. Tagged, a store through a
// `Ptr<mut Float>` moved past a load through the `Ptr<U64>` cast from it at -O3, and so did
// a field store through one struct type past a load through another laid out alike
// (2026-10-16, through two parameters BasicAA cannot relate). Untagged, an access may alias
// anything, which is what memory reached by a pointer is. Managed values and collections
// keep their tags: nothing casts them.
static LLVMValueRef ptr_access(LLVMValueRef inst, unsigned align, int is_volatile) {
    LLVMSetAlignment(inst, align);
    if (is_volatile) LLVMSetVolatile(inst, 1);
    return inst;
}

// A `--verify` build checks each access through a typed pointer against the blocks that
// have been released (runtime/lang_runtime.c). The allocator seam's name is what says
// which build this is.
static void ptr_check_access(LLVMTypeRef ty, LLVMValueRef pointer) {
    if (strcmp(g_alloc_fn, "aif_verify_alloc") != 0) return;
    LLVMTypeRef args[2] = { LLVMPointerTypeInContext(g_ctx, 0), LLVMInt64TypeInContext(g_ctx) };
    LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), args, 2, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "aif_verify_check_access");
    if (!fn) fn = LLVMAddFunction(g_module, "aif_verify_check_access", fn_ty);
    unsigned long long size = LLVMABISizeOfType(LLVMGetModuleDataLayout(g_module), ty);
    LLVMValueRef values[2] = { pointer, LLVMConstInt(args[1], size, 0) };
    LLVMBuildCall2(g_builder, fn_ty, fn, values, 2, "");
}

int ir_ptr_load(const char *type, const char *ptr_value, int is_volatile) {
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef pointer = resolve_value(ptr_value, "ptr");
    if (!block_done()) ptr_check_access(ty, pointer);
    LLVMValueRef load = LLVMBuildLoad2(g_builder, ty, pointer, "");
    return intern_value(ptr_access(load, access_align(LLVMGetOperand(load, 0), ty), is_volatile));
}

void ir_ptr_store(const char *type, const char *value, const char *ptr_value, int is_volatile) {
    if (block_done()) return;
    LLVMValueRef stored = resolve_value(value, type);
    LLVMValueRef pointer = resolve_value(ptr_value, "ptr");
    ptr_check_access(type_from_key(type), pointer);
    LLVMValueRef store = LLVMBuildStore(g_builder, stored, pointer);
    ptr_access(store, access_align(LLVMGetOperand(store, 1), type_from_key(type)), is_volatile);
}

static LLVMAtomicOrdering atomic_order(int code) {
    switch (code) {
    case 0: return LLVMAtomicOrderingMonotonic;
    case 1: return LLVMAtomicOrderingAcquire;
    case 2: return LLVMAtomicOrderingRelease;
    case 3: return LLVMAtomicOrderingAcquireRelease;
    }
    return LLVMAtomicOrderingSequentiallyConsistent;
}

// `kind` is ptrAtomicKind (src/common/mem_builtins.psm): 1 load, 2 store, 3 swap, 4 add,
// 5 sub, 6 and, 7 or, 8 xor, 9 compare-exchange. `order` is 0 relaxed, 1 acquire,
// 2 release, 3 acquire-release, 4 sequentially consistent. A read-modify-write answers
// what was there before; a compare-exchange answers what it found, so the caller compares
// that with `expected` to learn whether the store happened. Its failure ordering is the
// success one without its release half, as C++ derives it.
int ir_ptr_atomic(int kind, const char *type, const char *ptr_value, const char *a, const char *b,
                  int order) {
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef ptr = resolve_value(ptr_value, "ptr");
    LLVMAtomicOrdering ord = atomic_order(order);
    if (kind == 1) {
        LLVMValueRef load = LLVMBuildLoad2(g_builder, ty, ptr, "");
        LLVMSetAlignment(load, atomic_align(ty));
        LLVMSetOrdering(load, ord);
        return intern_value(load);
    }
    if (kind == 2) {
        if (block_done()) return 0;
        LLVMValueRef store = LLVMBuildStore(g_builder, resolve_value(a, type), ptr);
        LLVMSetAlignment(store, atomic_align(ty));
        LLVMSetOrdering(store, ord);
        return 0;
    }
    if (kind == 9) {
        LLVMAtomicOrdering failure = order == 2 ? LLVMAtomicOrderingMonotonic
                                   : order == 3 ? LLVMAtomicOrderingAcquire : ord;
        LLVMValueRef cas = LLVMBuildAtomicCmpXchg(g_builder, ptr, resolve_value(a, type),
                                                  resolve_value(b, type), ord, failure, 0);
        LLVMSetAlignment(cas, atomic_align(ty));
        return intern_value(LLVMBuildExtractValue(g_builder, cas, 0, ""));
    }
    static const LLVMAtomicRMWBinOp ops[] = {
        LLVMAtomicRMWBinOpXchg, LLVMAtomicRMWBinOpAdd, LLVMAtomicRMWBinOpSub,
        LLVMAtomicRMWBinOpAnd, LLVMAtomicRMWBinOpOr, LLVMAtomicRMWBinOpXor,
    };
    if (kind < 3 || kind > 8) backend_fail("unknown atomic operation", type);
    LLVMValueRef rmw = LLVMBuildAtomicRMW(g_builder, ops[kind - 3], ptr, resolve_value(a, type),
                                          ord, 0);
    LLVMSetAlignment(rmw, atomic_align(ty));
    return intern_value(rmw);
}

void ir_mem_fence(void) {
    if (block_done()) return;
    LLVMBuildFence(g_builder, LLVMAtomicOrderingSequentiallyConsistent, 0, "");
}

// Initialising a slot returned by list_push_slot or its guarded inline form.
// Both representations allocate the body separately from every list header.
// Keep scalar TBAA (literal stores deliberately have no struct-path tag), but
// expose the same region separation used by scalar element stores.
void ir_list_store_ptr(const char *type, const char *value, const char *ptr_value) {
    if (block_done()) return;
    LLVMValueRef store = LLVMBuildStore(g_builder, resolve_value(value, type),
                                        resolve_value(ptr_value, "ptr"));
    tag_list_element(store, type);
    LLVMSetAlignment(store, access_align(LLVMGetOperand(store, 1), type_from_key(type)));
}

int ir_struct_load_ptr(const char *type, const char *ptr_value,
                       const char *struct_name, int field_index) {
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef load = LLVMBuildLoad2(g_builder, ty, resolve_value(ptr_value, "ptr"), "");
    tag_struct_field(load, struct_name, field_index, type);
    LLVMSetAlignment(load, access_align(LLVMGetOperand(load, 0), ty));
    return intern_value(load);
}

void ir_struct_store_ptr(const char *type, const char *value, const char *ptr_value,
                         const char *struct_name, int field_index) {
    if (block_done()) return;
    LLVMValueRef store = LLVMBuildStore(g_builder, resolve_value(value, type),
                                        resolve_value(ptr_value, "ptr"));
    tag_struct_field(store, struct_name, field_index, type);
    LLVMSetAlignment(store, access_align(LLVMGetOperand(store, 1), type_from_key(type)));
}

// M4.3c. Different top-level DataView fields occupy different allocations.
// Give each physical column its own TBAA leaf so LLVM can prove that, for
// example, writing `px` does not alias reading `vx`. The ready-view metadata
// loads are separately marked invariant in ir_curate_module; together those
// facts expose stable, disjoint streams to the loop vectorizer.
static LLVMValueRef data_view_tbaa_tag(const char *struct_name, int field_index) {
    LLVMMetadataRef root_name = LLVMMDStringInContext2(
        g_ctx, "Prismio DataView columns", strlen("Prismio DataView columns"));
    LLVMMetadataRef root_ops[1] = { root_name };
    LLVMMetadataRef root = LLVMMDNodeInContext2(g_ctx, root_ops, 1);

    char leaf_name[NAME_LEN + 32];
    snprintf(leaf_name, sizeof(leaf_name), "Prismio DataView %s.%d",
             struct_name, field_index);
    LLVMMetadataRef leaf_text = LLVMMDStringInContext2(
        g_ctx, leaf_name, strlen(leaf_name));
    LLVMMetadataRef zero = LLVMValueAsMetadata(
        LLVMConstInt(LLVMInt64TypeInContext(g_ctx), 0, 0));
    LLVMMetadataRef leaf_ops[3] = { leaf_text, root, zero };
    LLVMMetadataRef leaf = LLVMMDNodeInContext2(g_ctx, leaf_ops, 3);
    LLVMMetadataRef tag_ops[3] = { leaf, leaf, zero };
    return LLVMMetadataAsValue(g_ctx, LLVMMDNodeInContext2(g_ctx, tag_ops, 3));
}

int ir_data_load_ptr(const char *type, const char *ptr_value,
                     const char *struct_name, int field_index) {
    LLVMValueRef load = LLVMBuildLoad2(g_builder, type_from_key(type),
                                       resolve_value(ptr_value, "ptr"), "");
    unsigned kind = LLVMGetMDKindIDInContext(g_ctx, "tbaa", strlen("tbaa"));
    LLVMSetMetadata(load, kind, data_view_tbaa_tag(struct_name, field_index));
    return intern_value(load);
}

void ir_data_store_ptr(const char *type, const char *value, const char *ptr_value,
                       const char *struct_name, int field_index) {
    if (block_done()) return;
    LLVMValueRef store = LLVMBuildStore(g_builder, resolve_value(value, type),
                                        resolve_value(ptr_value, "ptr"));
    unsigned kind = LLVMGetMDKindIDInContext(g_ctx, "tbaa", strlen("tbaa"));
    LLVMSetMetadata(store, kind, data_view_tbaa_tag(struct_name, field_index));
}

// An inline struct field is storage, not a slot holding an address, so writing
// one copies bytes. The counterpart of ir_store_ptr for a field whose registered
// type is `struct:T` rather than `ptr`.
//
// The alignment is read back from the module's data layout rather than assumed,
// because it is the number LLVM placed the field at -- see the note on
// LLVMBuildMemCpy in prismio_llvm.h for the case that makes 8 wrong.
void ir_copy_struct(const char *struct_name, const char *dest, const char *src) {
    if (block_done()) return;
    // An inline struct field is the only caller, and `aif_layout_split_select`
    // vetoes every type that appears as one -- so this is unreachable rather than
    // guarded. It is spelled out because the failure it prevents is silent:
    // copying a split record copies its *link*, so two objects would share one
    // cold block and the second release would be a double free.
    if (struct_entry(struct_name)->hot_count > 0)
        backend_fail("byte-copy of a split struct", struct_name);
    LLVMTypeRef sty = named_struct(struct_name);
    unsigned align = LLVMABIAlignmentOfType(LLVMGetModuleDataLayout(g_module), sty);
    LLVMBuildMemCpy(g_builder,
                    resolve_value(dest, "ptr"), align,
                    resolve_value(src, "ptr"), align,
                    LLVMSizeOf(sty));
}

static LLVMValueRef global_named(const char *name, LLVMTypeRef ty) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) {
        g = LLVMAddGlobal(g_module, ty, name);
        LLVMSetInitializer(g, LLVMConstNull(ty));
    }
    return g;
}

int ir_load_global(const char *type, const char *name) {
    LLVMTypeRef ty = type_from_key(type);
    return intern_value(LLVMBuildLoad2(g_builder, ty, global_named(name, ty), ""));
}

// Where a global is, for `&g`.
int ir_global_address(const char *type, const char *name) {
    return intern_value(global_named(name, type_from_key(type)));
}

void ir_store_global(const char *type, const char *value, const char *name) {
    if (block_done()) return;
    LLVMTypeRef ty = type_from_key(type);
    LLVMBuildStore(g_builder, resolve_value(value, type), global_named(name, ty));
}

// Allocates one object of a struct type through the configured allocator.
// Replaces the hand-written getelementptr-null / ptrtoint / call malloc text
// the frontend used to emit, and is the single place a different memory model
// needs to change.
// AIF T0: the value does not outlive the activation record that creates it, so
// it needs a stack slot and no allocation call at all (SPEC 3, T0 row).
//
// Hoisted to the entry block, like every other alloca here, because a literal
// inside a loop would otherwise allocate a fresh slot per iteration and grow the
// frame without bound. That means **one slot per site, reused by every
// iteration** -- which is only correct because T0 requires the value's escape to
// bottom at its own defining scope, i.e. nothing from one iteration is still
// reachable in the next. The escape module has to be right about that; when it
// was not, this was a miscompile rather than a slowdown (see aif_var_scope in
// src/aifcore/).
//
// Unnamed and never deduplicated, unlike ir_alloca: two struct literals of the
// same type in one function are two values and need two slots.
int ir_alloc_stack(const char *struct_name) {
    StructType *s = struct_entry(struct_name);
    LLVMTypeRef sty = s->type;

    LLVMValueRef entry_term = LLVMGetBasicBlockTerminator(g_entry_block);
    if (entry_term) {
        LLVMPositionBuilderBefore(g_alloca_builder, entry_term);
    } else {
        LLVMPositionBuilderAtEnd(g_alloca_builder, g_entry_block);
    }

    LLVMValueRef hot = LLVMBuildAlloca(g_alloca_builder, sty, "");
    // A split T0 object is two slots and a link, not two allocations: nothing is
    // reclaimed at either one, so this is the one allocator hook the release path
    // has nothing to say about. Both slots are hoisted to the entry block for the
    // reason above, and the link store goes with them -- it must run before any
    // field access, and every field access is after the entry block by
    // construction.
    if (s->hot_count > 0) {
        LLVMValueRef cold = LLVMBuildAlloca(g_alloca_builder, s->cold, "");
        LLVMValueRef slot = LLVMBuildStructGEP2(g_alloca_builder, sty, hot,
                                                (unsigned)s->hot_count, "");
        LLVMValueRef store = LLVMBuildStore(g_alloca_builder, cold, slot);
        tag_struct_record(store, s, 0, (unsigned)s->hot_count, "ptr");
    }
    return intern_value(hot);
}

static LLVMValueRef get_or_declare_alloc_fn(const char *name, LLVMTypeRef alloc_ty) {
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (!fn) fn = LLVMAddFunction(g_module, name, alloc_ty);
    tag_alloc_fn(fn, name);
    return fn;
}

static LLVMValueRef get_or_declare_free_fn(const char *name, LLVMTypeRef free_ty) {
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (!fn) fn = LLVMAddFunction(g_module, name, free_ty);
    tag_free_fn(fn, name);
    return fn;
}

// The second half of a split object.
//
// Allocated through the **same allocator the hot record came from**, and that is
// the whole of the accounting argument. A verify build swaps `g_alloc_fn` and
// `g_free_fn` together, so both halves land in one ledger and a leaked cold block
// reads as a leak rather than as a number nobody compares. An arena build routes
// both to `arena_alloc`, so the region reclaims both in bulk and neither is ever
// handed to a deallocator.
//
// Emitted immediately after the hot allocation and before any field initialiser,
// because a struct literal's first cold field write is the next instruction.
static void attach_cold(const StructType *s, LLVMValueRef hot, const char *alloc_fn,
                        LLVMTypeRef size_ty) {
    if (!s || s->hot_count <= 0) return;
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef size = LLVMSizeOf(s->cold);
    if (size_ty != LLVMInt64TypeInContext(g_ctx)) {
        size = LLVMBuildTrunc(g_builder, size, size_ty, "");
    }

    LLVMTypeRef alloc_ty = LLVMFunctionType(ptr, &size_ty, 1, 0);
    LLVMValueRef fn = get_or_declare_alloc_fn(alloc_fn, alloc_ty);

    LLVMValueRef args[1] = {size};
    LLVMValueRef cold = LLVMBuildCall2(g_builder, alloc_ty, fn, args, 1, "");
    LLVMValueRef slot = LLVMBuildStructGEP2(g_builder, s->type, hot,
                                            (unsigned)s->hot_count, "");
    LLVMValueRef store = LLVMBuildStore(g_builder, cold, slot);
    tag_struct_record(store, s, 0, (unsigned)s->hot_count, "ptr");
}

// What LLVM already knows about `malloc` by name, said at the call site so it survives
// the runtime's definition of `rt_base_alloc` replacing the declaration's attributes when
// the bitcode is linked. A call site's attributes are consulted before the callee's, and
// the effective memory behaviour is the intersection of the two. `PRISMIO_PROTO_NOATTR=1`
// leaves them off: the control the allocator A/B (benchmarks/allocator_proto/ab.py) uses
// to measure what they are worth.
//
// **Only on `rt_base_alloc`, never on the `--verify` ledger's `aif_verify_alloc`.** The
// attributes license LLVM to delete an allocation whose result it can see does not
// escape -- including one that is never freed -- and an allocation the optimiser removed
// is one the ledger cannot count. With them on the ledger's allocator, `test_269` read
// 4 allocated / 0 leaked instead of 13 / 9 and `test_273` 300 / 200 instead of 400 / 300:
// the leaks were still in the program as written, and verify mode had stopped seeing them.
static void tag_alloc_callsite(LLVMValueRef call, const char *name) {
    if (strcmp(name, "rt_base_alloc") != 0) return;
    unsigned k_allockind = LLVMGetEnumAttributeKindForName("allockind", 9);
    unsigned k_allocsize = LLVMGetEnumAttributeKindForName("allocsize", 9);
    unsigned k_noalias = LLVMGetEnumAttributeKindForName("noalias", 7);
    unsigned k_memory = LLVMGetEnumAttributeKindForName("memory", 6);
    unsigned k_nounwind = LLVMGetEnumAttributeKindForName("nounwind", 8);
    unsigned k_willreturn = LLVMGetEnumAttributeKindForName("willreturn", 10);
    if (getenv("PRISMIO_PROTO_NOATTR")) return;
    if (k_noalias) LLVMAddCallSiteAttribute(call, 0 /* return */, LLVMCreateEnumAttribute(g_ctx, k_noalias, 0));
    if (k_allockind) LLVMAddCallSiteAttribute(call, ~0U, LLVMCreateEnumAttribute(g_ctx, k_allockind, 1U | 8U));
    if (k_allocsize) LLVMAddCallSiteAttribute(call, ~0U, LLVMCreateEnumAttribute(g_ctx, k_allocsize, 0xFFFFFFFFULL));
    LLVMAddCallSiteAttribute(call, ~0U, LLVMCreateStringAttribute(g_ctx, "alloc-family", 12, "malloc", 6));
    if (k_memory) LLVMAddCallSiteAttribute(call, ~0U, LLVMCreateEnumAttribute(g_ctx, k_memory, 3U << 2));
    if (k_nounwind) LLVMAddCallSiteAttribute(call, ~0U, LLVMCreateEnumAttribute(g_ctx, k_nounwind, 0));
    if (k_willreturn) LLVMAddCallSiteAttribute(call, ~0U, LLVMCreateEnumAttribute(g_ctx, k_willreturn, 0));
}

int ir_alloc_object(const char *struct_name) {
    StructType *s = struct_entry(struct_name);
    LLVMTypeRef sty = s->type;
    LLVMTypeRef size_ty = type_from_key(g_ptr_int);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    // LLVMSizeOf yields an i64; narrow it when the target's size argument is
    // smaller, so the call matches the allocator's declared signature.
    LLVMValueRef size = LLVMSizeOf(sty);
    if (size_ty != LLVMInt64TypeInContext(g_ctx)) {
        size = LLVMBuildTrunc(g_builder, size, size_ty, "");
    }

    LLVMTypeRef alloc_ty = LLVMFunctionType(ptr, &size_ty, 1, 0);
    LLVMValueRef alloc_fn = get_or_declare_alloc_fn(g_alloc_fn, alloc_ty);

    LLVMValueRef args[1] = {size};
    LLVMValueRef hot = LLVMBuildCall2(g_builder, alloc_ty, alloc_fn, args, 1, "");
    tag_alloc_callsite(hot, g_alloc_fn);
    attach_cold(s, hot, g_alloc_fn, size_ty);
    return intern_value(hot);
}

// The third hook COMPILER-AUDIT 3 asked for. It expected `fn(arena, size) -> ptr`
// with the handle threaded from the enclosing region; the arena is dynamically
// scoped instead (see runtime/lang_runtime.c), so the signature stays
// `fn(size) -> ptr` and no frontend plumbing is needed to reach it.
//
// Unlike ir_alloc_object this does not read g_alloc_fn: a region allocation is a
// different obligation, not a different allocator, and routing it through the
// name swap would mean a verify build tried to account for memory the arena
// releases in bulk.
int ir_alloc_region(const char *struct_name) {
    StructType *s = struct_entry(struct_name);
    LLVMTypeRef sty = s->type;
    LLVMTypeRef size_ty = type_from_key(g_ptr_int);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef size = LLVMSizeOf(sty);
    if (size_ty != LLVMInt64TypeInContext(g_ctx)) {
        size = LLVMBuildTrunc(g_builder, size, size_ty, "");
    }

    LLVMTypeRef alloc_ty = LLVMFunctionType(ptr, &size_ty, 1, 0);
    LLVMValueRef alloc_fn = LLVMGetNamedFunction(g_module, "arena_alloc");
    if (!alloc_fn) alloc_fn = LLVMAddFunction(g_module, "arena_alloc", alloc_ty);

    LLVMValueRef args[1] = {size};
    LLVMValueRef hot = LLVMBuildCall2(g_builder, alloc_ty, alloc_fn, args, 1, "");
    // Both halves from the arena, so the region's pop reclaims both and neither
    // is ever handed to a deallocator -- which is also why an arena-served split
    // site needs nothing at all from the release path.
    attach_cold(s, hot, "arena_alloc", size_ty);
    return intern_value(hot);
}

// AIF Level 5, and the fourth hook. COMPILER-AUDIT 3 rated T3 only "partly"
// expressible through the seam because a count word changes struct layout, which
// named_struct and every ir_struct_field_ptr index would have to account for. A
// *prefix* header avoids that entirely -- the count sits in front of the pointer,
// the LLVM struct type is untouched, and what is left really is just a name.
//
// Like ir_alloc_region, this does not read g_alloc_fn. rc_alloc reaches the verify
// shim through the runtime's own rt_base_alloc, so both ends of the pairing swap
// together when the runtime is compiled -- the same arrangement Level 4 needed for
// strings, and for the same reason.
// **T3 is where a split cracks, and the fix has room already.** `rc_release`
// frees one block and cannot name the type -- a counted value's last holder is a
// container's teardown, which reaches `rc_release(e)` holding a bare pointer. The
// generated release is not on that path, so forcing `aif_type_releases` does not
// reach it either.
//
// The answer is the one `cyc_set_type` already uses: tell the object at
// construction. `RC_HDR` is 16 bytes with 8 in use, so the **byte offset of the
// link word fits in the spare word** -- no function pointer, no per-type table,
// and no extra call beyond the one allocating the cold block. `rc_release` then
// loads the cold pointer at that offset and frees it before the base.
//
// Offset 0 is the sentinel for "not split", and it is a sound one rather than a
// convenient one: field 0 is pinned hot and placed first, so a link word can
// never sit at byte 0 of any hot record.
static void attach_cold_rc(const StructType *s, LLVMValueRef hot, LLVMTypeRef size_ty) {
    if (!s || s->hot_count <= 0) return;
    LLVMTypeRef voidty = LLVMVoidTypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    unsigned long long off = LLVMOffsetOfElement(LLVMGetModuleDataLayout(g_module),
                                                 s->type, (unsigned)s->hot_count);

    LLVMValueRef size = LLVMSizeOf(s->cold);
    if (size_ty != LLVMInt64TypeInContext(g_ctx)) {
        size = LLVMBuildTrunc(g_builder, size, size_ty, "");
    }

    LLVMTypeRef params[3] = {ptr, size_ty, size_ty};
    LLVMTypeRef fn_ty = LLVMFunctionType(voidty, params, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "rc_attach_cold");
    if (!fn) fn = LLVMAddFunction(g_module, "rc_attach_cold", fn_ty);

    LLVMValueRef args[3] = {hot, size, LLVMConstInt(size_ty, off, 0)};
    LLVMBuildCall2(g_builder, fn_ty, fn, args, 3, "");
}

int ir_alloc_rc(const char *struct_name) {
    StructType *s = struct_entry(struct_name);
    LLVMTypeRef sty = s->type;
    LLVMTypeRef size_ty = type_from_key(g_ptr_int);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef size = LLVMSizeOf(sty);
    if (size_ty != LLVMInt64TypeInContext(g_ctx)) {
        size = LLVMBuildTrunc(g_builder, size, size_ty, "");
    }

    LLVMTypeRef alloc_ty = LLVMFunctionType(ptr, &size_ty, 1, 0);
    LLVMValueRef alloc_fn = LLVMGetNamedFunction(g_module, "rc_alloc");
    if (!alloc_fn) alloc_fn = LLVMAddFunction(g_module, "rc_alloc", alloc_ty);

    LLVMValueRef args[1] = {size};
    LLVMValueRef hot = LLVMBuildCall2(g_builder, alloc_ty, alloc_fn, args, 1, "");
    attach_cold_rc(s, hot, size_ty);
    return intern_value(hot);
}

// Region entry and exit. Emitted at every exit from the block, like the drops --
// a `return` out of a region that did not pop would leave the arena live for the
// rest of the program.
static void ir_arena_call(const char *name) {
    if (block_done()) return;
    LLVMTypeRef voidty = LLVMVoidTypeInContext(g_ctx);
    LLVMTypeRef fn_ty = LLVMFunctionType(voidty, NULL, 0, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (!fn) fn = LLVMAddFunction(g_module, name, fn_ty);
    LLVMBuildCall2(g_builder, fn_ty, fn, NULL, 0, "");
}

void ir_region_begin(void) { ir_arena_call("arena_push"); }
void ir_region_end(void)   { ir_arena_call("arena_pop"); }

// AIF Level 4. A string or a list is allocated inside the runtime, not through
// ir_alloc_region, so the site cannot pick the arena for itself. Bracketing the
// producing call says "the allocation this one makes belongs to the region", and
// the runtime bumps rather than calling malloc. Emitted around the call only;
// the arguments are already evaluated by then.
void ir_arena_hint_begin(void) { ir_arena_call("rt_arena_hint_push"); }
void ir_arena_hint_end(void)   { ir_arena_call("rt_arena_hint_pop"); }

// The value behind a `$$v` handle, without the pointer coercion resolve_value
// applies. Only the release path wants this: it has to read the length word
// before deciding what -- if anything -- to hand the deallocator.
static LLVMValueRef resolve_uncoerced(const char *s) {
    if (!s || s[0] != '$' || s[1] != '$' || s[2] != 'v') return NULL;
    int idx = atoi(s + 3);
    if (idx < 0 || idx >= g_value_count) return NULL;
    return g_values[idx];
}

static int is_prismio_str(LLVMValueRef v) {
    if (!v) return 0;
    LLVMTypeRef ty = LLVMTypeOf(v);
    if (LLVMGetTypeKind(ty) != LLVMStructTypeKind) return 0;
    const char *name = LLVMGetStructName(ty);
    return name && strncmp(name, "prismio.str", 11) == 0;
}

// **An inline String owns no block, so its release must reach the deallocator
// with nothing.** Not with the pair's first field: for an inline string that
// field is twelve bytes of text, and handing it to `free` is a free of whatever
// address those characters spell.
//
// A `select` to null rather than a branch around the call, because `rt_free`
// already returns on null -- so the shape that inlines every one of its strings
// pays one compare and one select per release and never enters the allocator,
// which is the whole point of the representation on a tokenizer.
static void ir_release_call(const char *value, const char *fn_name) {
    if (block_done()) return;
    LLVMTypeRef voidty = LLVMVoidTypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);

    LLVMTypeRef free_ty = LLVMFunctionType(voidty, &ptr, 1, 0);
    LLVMValueRef free_fn = get_or_declare_free_fn(fn_name, free_ty);

    LLVMValueRef raw = resolve_uncoerced(value);
    LLVMValueRef arg;
    // A constant pair is a literal: static storage, never a heap block.
    if (is_prismio_str(raw) && LLVMIsConstant(raw)) return;
    if (is_prismio_str(raw)) {
        LLVMValueRef word = LLVMBuildExtractValue(g_builder, raw, 1, "");
        LLVMValueRef tag = LLVMBuildAnd(g_builder, word,
                                        LLVMConstInt(i64, PRISMIO_STR_UNOWNED, 0), "");
        LLVMValueRef unowned = LLVMBuildICmp(g_builder, LLVMIntNE, tag,
                                             LLVMConstInt(i64, 0, 0), "");
        LLVMValueRef heap = LLVMBuildExtractValue(g_builder, raw, 0, "");
        arg = LLVMBuildSelect(g_builder, unowned, LLVMConstNull(ptr), heap, "");
    } else {
        arg = coerce_for(resolve_value(value, "ptr"), "ptr");
    }

    LLVMValueRef args[1] = {arg};
    LLVMBuildCall2(g_builder, free_ty, free_fn, args, 1, "");
}

void ir_free_object(const char *value) { ir_release_call(value, g_free_fn); }

// FFI 5.2 `produce(f)` where `f` is not the seam's `rt_free`: a C function that returned
// a string from an allocator of its own. The bytes are copied into a seam block here and
// `f` is called on the original at once, so the foreign block never enters Prismio's
// ownership -- moves, containers and the `--verify` ledger all see an ordinary String,
// and this is the only call that names `f`. With a slab behind the seam, the alternative
// (`rt_free` on a block `f` should release) is a libc `free` of a foreign block at best.
// `len` is the length the caller has just measured; the copy is returned.
//
// `str_clone_n` is declared here, on first use, so a program without such a call gets
// no new declaration.
int ir_string_adopt(const char *raw_value, const char *len_value, const char *dealloc) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef cargs[2] = {ptr, i32};
    LLVMTypeRef cty = LLVMFunctionType(ptr, cargs, 2, 0);
    LLVMValueRef cfn = LLVMGetNamedFunction(g_module, "str_clone_n");
    if (!cfn) cfn = LLVMAddFunction(g_module, "str_clone_n", cty);
    LLVMValueRef args[2] = {coerce_for(resolve_value(raw_value, "ptr"), "ptr"),
                            resolve_value(len_value, "i32")};
    LLVMValueRef copy = LLVMBuildCall2(g_builder, cty, cfn, args, 2, "");
    ir_release_call(raw_value, dealloc);
    return intern_value(copy);
}

// LAYOUT 6's hot/cold split, the release half.
//
// A split object is two allocations and `ir_free_object` above frees one block
// while knowing nothing about its type -- so this is emitted immediately before
// it, from inside the generated `__aif_release_T`, which is the one place in the
// program where the pointer and the type are both in hand. `aif_type_releases` is
// forced true for every split type precisely so that this is on every path a
// split object can die by.
//
// A no-op for an unsplit type, which is what lets generateReleaseFn call it
// unconditionally: the frontend does not have to know which types were split, and
// therefore cannot get it wrong for one of them.
//
// Ordering is not cosmetic. The cold pointer lives *inside* the hot record, so
// reading it after the base has been freed is a use-after-free -- and in a verify
// build, a read of poisoned bytes handed straight to the deallocator.
void ir_free_cold(const char *struct_name, const char *value) {
    StructType *s = struct_entry(struct_name);
    if (s->hot_count <= 0) return;
    if (block_done()) return;

    LLVMTypeRef voidty = LLVMVoidTypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef obj = resolve_value(value, "ptr");
    LLVMValueRef slot = LLVMBuildStructGEP2(g_builder, s->type, obj,
                                            (unsigned)s->hot_count, "");
    LLVMValueRef cold = LLVMBuildLoad2(g_builder, ptr, slot, "");
    tag_struct_record(cold, s, 0, (unsigned)s->hot_count, "ptr");

    LLVMTypeRef free_ty = LLVMFunctionType(voidty, &ptr, 1, 0);
    LLVMValueRef free_fn = get_or_declare_free_fn(g_free_fn, free_ty);

    LLVMValueRef args[1] = {cold};
    LLVMBuildCall2(g_builder, free_ty, free_fn, args, 1, "");
}

// AIF Level 4. A list is a handle plus an element block, so the one-pointer
// deallocator the seam names cannot reclaim it. `list_release` is the runtime's
// own -- it frees both through the same allocator the list came from, which is
// what keeps a verify build's accounting balanced.
void ir_free_list(const char *value) { ir_release_call(value, "list_release"); }
void ir_free_data_view(const char *value) { ir_release_call(value, "data_view_release"); }

// Struct-field ownership. A struct that owns its fields is reclaimed by a
// function generated for its type, so the callee is named by the caller rather
// than fixed. It is still behind the seam: what that generated function frees,
// it frees through ir_free_object and its siblings.
void ir_free_typed(const char *value, const char *fn_name) { ir_release_call(value, fn_name); }

// AIF Level 5. The decrement half, for a counted value held in a struct field.
void ir_free_rc(const char *value) { ir_release_call(value, "rc_release"); }

// AIF T4a. The same release through the atomic entry point.
//
// A distinct symbol chosen at compile time rather than a flag tested at run
// time, which is the point of inferring thread affinity at all: SPEC 11
// item 10 keeps atomics off the common path, and a value proved never to cross
// a thread boundary should not pay even a predictable branch to establish that.
void ir_free_rc_atomic(const char *value) { ir_release_call(value, "rc_release_atomic"); }

// AIF T4b. The fifth allocator hook, and a `fn(size) -> ptr` like the other
// four: the colour and the per-type descriptor go in front of the pointer, so
// the LLVM struct type is untouched and cyc_set_type fills them in afterwards --
// the same shape as list_set_elem_owner, and for the same reason.
int ir_alloc_cycle(const char *struct_name) {
    StructType *s = struct_entry(struct_name);
    // Not a fallback: `aif_layout_split_select` vetoes every type in a non-trivial
    // SCC, and a T4b site's type is in one by the tier's definition, so the two
    // sets are disjoint by construction. This is the assertion that says so out
    // loud -- if the veto is ever loosened, `cyc_free_object` calls the generated
    // release on the payload while the base is `payload - CYC_HDR`, and a split
    // would put a second block behind that asymmetry.
    if (s->hot_count > 0) backend_fail("split type reached the cycle allocator", struct_name);
    LLVMTypeRef sty = s->type;
    LLVMTypeRef size_ty = type_from_key(g_ptr_int);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef size = LLVMSizeOf(sty);
    if (size_ty != LLVMInt64TypeInContext(g_ctx)) {
        size = LLVMBuildTrunc(g_builder, size, size_ty, "");
    }

    LLVMTypeRef alloc_ty = LLVMFunctionType(ptr, &size_ty, 1, 0);
    LLVMValueRef alloc_fn = LLVMGetNamedFunction(g_module, "cyc_alloc");
    if (!alloc_fn) alloc_fn = LLVMAddFunction(g_module, "cyc_alloc", alloc_ty);

    LLVMValueRef args[1] = {size};
    return intern_value(LLVMBuildCall2(g_builder, alloc_ty, alloc_fn, args, 1, ""));
}

// An indirect call to a `fn(ptr) -> void` through a function pointer.
//
// The collector's visitor is a value rather than a name: the children function
// is generated per type, and the visitor differs per traversal phase, so the
// callee cannot be baked into the call.
void ir_call_indirect_ptr(const char *fn_value, const char *arg) {
    if (block_done()) return;
    LLVMTypeRef voidty = LLVMVoidTypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef fn_ty = LLVMFunctionType(voidty, &ptr, 1, 0);
    LLVMValueRef args[1] = {resolve_value(arg, "ptr")};
    LLVMBuildCall2(g_builder, fn_ty, resolve_value(fn_value, "ptr"), args, 1, "");
}

// The address of a named function, as a value.
//
// Needed because a container of structs-with-owned-fields cannot be told its
// disposition with an int: the release differs per element *type*, and the
// runtime has no way to name a type. So it is told the function instead, which
// is the same "the container is told, it cannot ask" rule the int modes follow.
int ir_func_addr(const char *name) {
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (!fn) backend_fail("address of unknown function", name);
    return intern_value(fn);
}

// Field address within a struct object. Replaces emitted getelementptr text.
//
// **The single choke point for field access, and therefore the whole of the
// hot/cold redirection.** Codegen indexes fields 0..n-1 in the order
// `aif_layout_field` chose; when the type is split that order is hot fields
// first, so an index at or above `hot_count` is a cold field and is reached by
// loading the link and GEPing into the cold block instead. One dependent load,
// which is exactly what LAYOUT 5.2.1 prices a linked split at.
int ir_struct_field_ptr(const char *struct_name, const char *object, int field_index) {
    StructType *s = struct_entry(struct_name);
    LLVMValueRef obj = resolve_value(object, "ptr");
    if (field_index < 0) backend_fail("negative struct field index", struct_name);

    if (s->hot_count > 0 && field_index >= s->hot_count) {
        LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
        LLVMValueRef link = LLVMBuildStructGEP2(g_builder, s->type, obj,
                                                (unsigned)s->hot_count, "");
        LLVMValueRef cold = LLVMBuildLoad2(g_builder, ptr, link, "");
        tag_struct_record(cold, s, 0, (unsigned)s->hot_count, "ptr");
        return intern_value(LLVMBuildStructGEP2(g_builder, s->cold, cold,
                                                (unsigned)(field_index - s->hot_count), ""));
    }

    return intern_value(
        LLVMBuildStructGEP2(g_builder, s->type, obj, (unsigned)field_index, ""));
}

// M4.2 -- is this type's layout flat enough to store inline in a container?
//
// Two conditions, and each rules out a different failure:
//
//  1. **No pointer anywhere inside it.** A pointer field is a field something
//     owns, and an inline element is copied with `memcpy` and reclaimed with the
//     chunk -- so an owned field inside one would be copied to two places and
//     released from neither. This is `typeAnnIsPod`'s question asked of the
//     layout that was actually built rather than of the annotation, which is
//     what makes it exact: the registry spells an inline struct field
//     `struct:T` and a boxed one `ptr`, and that distinction is the whole
//     answer.
//  2. **Not split hot/cold.** A split record is two allocations joined by a link
//     word; copying its bytes copies the *link*, so two elements would share one
//     cold block and the second teardown would double-free it. That is the
//     hazard `ir_copy_struct` asserts on for an inline struct *field*, one
//     container further out.
//
// The scalar keys are listed rather than defaulted, so a type key this file has
// not seen answers "not flat" and the element stays boxed. Unknown means boxed
// is the only safe direction here: a wrong "flat" is a memcpy of something that
// owns memory.
int ir_get_struct_field_count_cstr(const char *struct_name);
const char *ir_get_struct_field_type_at_cstr(const char *struct_name, int index);
int ir_is_struct_type_name_cstr(const char *name);

static int struct_is_flat_by_name(const char *name, int depth);

static int type_key_is_flat(const char *key, int depth) {
    if (!key || !*key || depth > 16) return 0;
    if (strncmp(key, "struct:", 7) == 0) return struct_is_flat_by_name(key + 7, depth + 1);
    if (key[0] == '%') return struct_is_flat_by_name(key + 1, depth + 1);
    // An array field is its elements in place, so a Vec of the struct can hold
    // it inline -- one block, not a box per element.
    if (strncmp(key, "arr:", 4) == 0) {
        const char *elem = strchr(key + 4, ':');
        return elem ? type_key_is_flat(elem + 1, depth + 1) : 0;
    }
    if (strncmp(key, "opt:", 4) == 0) return type_key_is_flat(key + 4, depth + 1);
    return key_is_scalar_number(key);
}

static int struct_is_flat_by_name(const char *name, int depth) {
    if (depth > 16) return 0;
    if (!ir_is_struct_type_name_cstr(name)) return 0;
    StructType *s = struct_entry(name);
    if (!s || !s->type || s->hot_count > 0) return 0;
    int n = ir_get_struct_field_count_cstr(name);
    if (n <= 0) return 0;
    for (int i = 0; i < n; i++) {
        if (!type_key_is_flat(ir_get_struct_field_type_at_cstr(name, i), depth)) return 0;
    }
    return 1;
}

int ir_struct_is_flat(const char *struct_name) {
    if (!struct_name || !*struct_name) return 0;
    return struct_is_flat_by_name(struct_name, 0);
}

// The null pointer replaces only an empty *boxed* variant. A flat value can be
// embedded in a struct or copied into a list, so its storage still needs a tag.
// Raw-pointer-exposed and split layouts also keep their existing representation.
void ir_enum_set_null_tag(const char *name, int tag) {
    StructType *s = struct_entry(name);
    s->null_tag = (tag > 0 && tag <= 2 && !s->null_reserved
                   && s->path_tbaa && s->hot_count == 0
                   && !ir_struct_is_flat(name)) ? tag : 0;
}

void ir_enum_reserve_null(const char *name) {
    StructType *s = struct_entry(name);
    s->null_reserved = 1;
    s->null_tag = 0;
}

int ir_enum_null_tag(const char *name) { return struct_entry(name)->null_tag; }

int ir_enum_tag(const char *name, const char *value) {
    StructType *s = struct_entry(name);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    if (block_done()) return intern_value(LLVMConstInt(i32, 0, 0));
    if (s->null_tag) {
        LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
        LLVMValueRef empty = LLVMBuildICmp(g_builder, LLVMIntEQ,
            resolve_value(value, "ptr"), LLVMConstNull(ptr), "");
        return intern_value(LLVMBuildSelect(g_builder, empty,
            LLVMConstInt(i32, (unsigned)s->null_tag, 0),
            LLVMConstInt(i32, (unsigned)(3 - s->null_tag), 0), ""));
    }
    int slot = ir_struct_field_ptr(name, value, 0);
    char slot_name[32];
    snprintf(slot_name, sizeof(slot_name), "$$v%d", slot);
    return ir_struct_load_ptr(s->field_count > 0 ? s->field_keys[0] : "i32", slot_name, name, 0);
}

// The type's ABI size in bytes, read from the **module's** data layout so a
// `--target` build sizes for the target rather than for this host. A constant
// here rather than an emitted `LLVMSizeOf`, because the container is told the
// size once at construction and a constant is what makes the chunk arithmetic
// fold.
int ir_struct_size(const char *struct_name) {
    if (!ir_is_struct_type_name_cstr(struct_name)) return 0;
    StructType *s = struct_entry(struct_name);
    if (!s || !s->type) return 0;
    return (int)LLVMABISizeOfType(LLVMGetModuleDataLayout(g_module), s->type);
}

// Physical field layout for M4.3's column conversion. The DataView gate vetoes
// hot/cold splitting for its element type, so a source field index is also an
// LLVM element index and its offset/size describe the complete AoS row.
int ir_struct_field_offset(const char *struct_name, int index) {
    if (!ir_is_struct_type_name_cstr(struct_name)) return -1;
    StructType *s = struct_entry(struct_name);
    if (!s || !s->type || s->hot_count > 0) return -1;
    int count = ir_get_struct_field_count_cstr(struct_name);
    if (index < 0 || index >= count) return -1;
    return (int)LLVMOffsetOfElement(LLVMGetModuleDataLayout(g_module), s->type,
                                    (unsigned)index);
}

int ir_struct_field_size(const char *struct_name, int index) {
    if (!ir_is_struct_type_name_cstr(struct_name)) return 0;
    StructType *s = struct_entry(struct_name);
    if (!s || !s->type || s->hot_count > 0) return 0;
    int count = ir_get_struct_field_count_cstr(struct_name);
    if (index < 0 || index >= count) return 0;
    // The registry is populated in the physical order chosen by the layout
    // pass, so its type at index is the same element LLVM laid out here. Using
    // the key also stays within the older C-API surface packaged toolchains
    // expose; LLVMStructGetTypeAtIndex is not available in all of them.
    LLVMTypeRef field = type_from_key(ir_get_struct_field_type_at_cstr(struct_name, index));
    return (int)LLVMABISizeOfType(LLVMGetModuleDataLayout(g_module), field);
}

// Address of element `index` in a flat array of `elem_type`.
int ir_elem_ptr(const char *elem_type, const char *base, const char *index) {
    LLVMTypeRef ety = type_from_key(elem_type);
    LLVMValueRef idx[1] = {resolve_value(index, "i32")};
    return intern_value(
        LLVMBuildInBoundsGEP2(g_builder, ety, resolve_value(base, "ptr"), idx, 1, ""));
}

// Stack array of `count` elements, yielding a pointer to the first element.
// An array's frame storage, in the entry block like every other local. Built
// where codegen happened to be, an array literal inside a loop allocated again
// on every iteration: 10M iterations of `let a: [Int] = [i, 1, 2]` exited 139 at
// -O0, and survived -O3 only where the optimiser deleted the array. And mem2reg
// and SROA promote only an entry-block alloca -- the difference between a
// sixteen-word state array living in registers or in memory.
static LLVMValueRef array_slot(LLVMTypeRef arr) {
    LLVMValueRef entry_term = LLVMGetBasicBlockTerminator(g_entry_block);
    if (entry_term) {
        LLVMPositionBuilderBefore(g_alloca_builder, entry_term);
    } else {
        LLVMPositionBuilderAtEnd(g_alloca_builder, g_entry_block);
    }
    return LLVMBuildAlloca(g_alloca_builder, arr, "");
}

static int array_base(LLVMTypeRef arr, LLVMValueRef slot) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMValueRef idx[2] = {LLVMConstInt(i32, 0, 0), LLVMConstInt(i32, 0, 0)};
    return intern_value(LLVMBuildInBoundsGEP2(g_builder, arr, slot, idx, 2, ""));
}

int ir_array_alloca(const char *elem_type, int count) {
    LLVMTypeRef arr = LLVMArrayType2(type_from_key(elem_type), (uint64_t)count);
    return array_base(arr, array_slot(arr));
}

// Zero `bytes` of `dst`, an aggregate of type `ty`. A small aggregate is one store
// of its null constant, which LLVM promotes to registers or folds away when every
// element is written before it is read. A large one is an explicit memset: LLVM
// does lower the store to one eventually, but only after splitting it element by
// element, so the compile time of `let big: Array<Int, N>` grew with N -- 1.6 s
// at a million elements, 21 s at ten million -- for the same object code.
// Small aggregates keep the store so that their IR, and what LLVM makes of it,
// does not move.
#define ZERO_MEMSET_MIN_BYTES 1024

static void store_zero_aggregate(LLVMTypeRef ty, LLVMValueRef dst) {
    LLVMTargetDataRef layout = LLVMGetModuleDataLayout(g_module);
    unsigned long long bytes = LLVMABISizeOfType(layout, ty);
    if (bytes < ZERO_MEMSET_MIN_BYTES) {
        LLVMBuildStore(g_builder, LLVMConstNull(ty), dst);
        return;
    }
    LLVMValueRef zero = LLVMConstInt(LLVMInt8TypeInContext(g_ctx), 0, 0);
    LLVMValueRef size = LLVMConstInt(LLVMInt64TypeInContext(g_ctx), bytes, 0);
    LLVMBuildMemSet(g_builder, dst, zero, size, LLVMABIAlignmentOfType(layout, ty));
}

// `let m: Array<U32, 16>`. Zeroed where the declaration runs rather than where
// the slot is, so a `let` in a loop body starts at zero on every iteration. LLVM
// removes the zeroing when every element is written before it is read.
int ir_array_alloca_zeroed(const char *elem_type, int count) {
    LLVMTypeRef arr = LLVMArrayType2(type_from_key(elem_type), (uint64_t)count);
    LLVMValueRef slot = array_slot(arr);
    store_zero_aggregate(arr, slot);
    return array_base(arr, slot);
}

// An array whose type knows its length is a value: `let b = a` gets storage of
// its own and one memcpy of the whole array, where it used to share `a`'s --
// which `b[0] = 9` made visible once index stores wrote. The alignment is the
// element's, read back from the data layout as ir_copy_struct does.
static void array_copy_bytes(LLVMTypeRef ety, LLVMTypeRef arr,
                             LLVMValueRef dst, LLVMValueRef src) {
    unsigned align = LLVMABIAlignmentOfType(LLVMGetModuleDataLayout(g_module), ety);
    LLVMBuildMemCpy(g_builder, dst, align, src, align, LLVMSizeOf(arr));
}

int ir_array_copy(const char *elem_type, int count, const char *src) {
    LLVMTypeRef ety = type_from_key(elem_type);
    LLVMTypeRef arr = LLVMArrayType2(ety, (uint64_t)count);
    LLVMValueRef slot = array_slot(arr);
    array_copy_bytes(ety, arr, slot, resolve_value(src, "ptr"));
    return array_base(arr, slot);
}

// `-> Array<T, N>`, the callee's half: the elements a local's storage holds, as
// the aggregate value `ret` hands back. LLVM demotes a large one to a hidden
// out-pointer itself.
int ir_array_load(const char *key, const char *src) {
    if (g_cur_sret && array_return_via_pointer(key, NULL)) {
        return intern_value(resolve_value(src, "ptr"));   // copied out by ir_ret
    }
    return intern_value(LLVMBuildLoad2(g_builder, type_from_key(key),
                                       resolve_value(src, "ptr"), ""));
}

// The caller's half: the returned aggregate stored into a frame slot of its
// own, so the call's value is an address like every other array's.
int ir_array_from_value(const char *key, const char *value) {
    LLVMTypeRef arr = type_from_key(key);
    // Returned through a pointer: ir_call_end already put the elements in a frame
    // slot of this function, and `value` is its address.
    if (array_return_via_pointer(key, NULL)) {
        return array_base(arr, resolve_value(value, "ptr"));
    }
    LLVMValueRef slot = array_slot(arr);
    LLVMBuildStore(g_builder, resolve_value(value, key), slot);
    return array_base(arr, slot);
}

// An array field: its elements copied in (a struct literal, an assignment), or
// zeroed, by its registered key. The alignment is the element's, as above.
void ir_array_copy_key(const char *key, const char *dst, const char *src) {
    if (block_done()) return;
    LLVMTypeRef arr = type_from_key(key);
    unsigned align = LLVMABIAlignmentOfType(LLVMGetModuleDataLayout(g_module), arr);
    LLVMBuildMemCpy(g_builder, resolve_value(dst, "ptr"), align,
                    resolve_value(src, "ptr"), align, LLVMSizeOf(arr));
}

void ir_array_zero_key(const char *key, const char *dst) {
    if (block_done()) return;
    store_zero_aggregate(type_from_key(key), resolve_value(dst, "ptr"));
}

// `d = c` between two arrays of one known length: into `d`'s own storage, so
// the binding never starts sharing `c`'s.
void ir_array_copy_into(const char *elem_type, int count, const char *dst, const char *src) {
    if (block_done()) return;
    LLVMTypeRef ety = type_from_key(elem_type);
    LLVMTypeRef arr = LLVMArrayType2(ety, (uint64_t)count);
    array_copy_bytes(ety, arr, resolve_value(dst, "ptr"), resolve_value(src, "ptr"));
}

// An array literal whose every element is a numeric literal, built once.
//
// **Stored element by element, a table is rebuilt on every call.** A function
// holding a 1642-element range table as a literal emitted 1642 stores into its
// frame each time it ran, and a binary search over it measured 2x slower than
// the same ranges decoded from hex digits in a string. This is the rule clang
// applies to `const int t[] = {...}` in a function (`shouldSplitConstantStore`
// in CGDecl.cpp): past 64 bytes, the elements are a private constant and the
// initialisation is one memcpy from it. LLVM then drops the copy wherever the
// frame array is only read, and indexes the constant directly.
//
// The array is still frame storage the program may write: the constant is only
// where its initial contents come from, so `t[0] = 9` changes this call's copy.
//
// Gathered through begin/elem/end, as a call's arguments are, because the
// element count is unbounded. The buffer is this backend's own temporary.
static LLVMValueRef *g_array_literal = NULL;
static int g_array_literal_count = 0;
static int g_array_literal_capacity = 0;

void ir_array_literal_begin(void) {
    g_array_literal_count = 0;
}

static void array_literal_push(LLVMValueRef element) {
    if (g_array_literal_count == g_array_literal_capacity) {
        int capacity = g_array_literal_capacity ? g_array_literal_capacity * 2 : 256;
        LLVMValueRef *grown = tmp_realloc(g_array_literal, (size_t)capacity * sizeof(LLVMValueRef));
        if (!grown) backend_fail("out of memory for an array literal", NULL);
        g_array_literal = grown;
        g_array_literal_capacity = capacity;
    }
    g_array_literal[g_array_literal_count++] = element;
}

void ir_array_literal_elem(const char *elem_type, const char *value) {
    LLVMValueRef element = resolve_value(value, elem_type);
    // Codegen sends only numeric literals here, and a constant initializer can
    // hold nothing else. Anything that is not one is a codegen bug to report,
    // not a value to store at run time behind the caller's back.
    if (!LLVMIsConstant(element)) backend_fail("array literal element is not a constant", value);
    array_literal_push(element);
}

// A string literal as one element: the constant (pointer, length) pair that
// ir_global_str_var gives a `String` global, borrowed because it is static.
void ir_array_literal_str_elem(const char *str_global, int length) {
    LLVMTypeRef ty = named_struct("prismio.str");
    LLVMValueRef sg = LLVMGetNamedGlobal(g_module, str_global);
    if (!sg) backend_fail("unknown string global", str_global);
    LLVMValueRef fields[2];
    fields[0] = sg;
    fields[1] = LLVMConstInt(LLVMInt64TypeInContext(g_ctx), (unsigned long long)length | PRISMIO_STR_BORROWED_TAG, 0);
    array_literal_push(LLVMConstNamedStruct(ty, fields, 2));
}

// The elements collected since ir_array_literal_begin as a module-level `let`:
// one constant array named `name`, which an identifier then reads by address.
// Private to this module for the reason ir_global_set_internal gives.
void ir_global_array_var(const char *name, const char *elem_type) {
    LLVMTypeRef ety = type_from_key(elem_type);
    int count = g_array_literal_count;
    LLVMTypeRef arr = LLVMArrayType2(ety, (uint64_t)count);
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) g = LLVMAddGlobal(g_module, arr, name);
    LLVMSetInitializer(g, LLVMConstArray2(ety, g_array_literal, (uint64_t)count));
    LLVMSetGlobalConstant(g, 1);
    LLVMSetLinkage(g, LLVMInternalLinkage);
}

// A constant struct built field by field: `ir_const_struct_begin(name)`, one `ir_const_struct_field`
// per declared field in order (text a constant can be read from, `$$vN` for a nested struct, or
// `@fn:symbol` for a function's address), then `ir_const_struct_end`, which answers the value to
// give a global or an array element. Fields past the ones given, such as the zero-length tail
// `align` adds, are zero.
static LLVMValueRef constant_for_field(const char *value, LLVMTypeRef field) {
    if (value[0] == '$' && value[1] == '$' && value[2] == 'v') {
        int idx = atoi(value + 3);
        if (idx < 0 || idx >= g_value_count || !g_values[idx]) backend_fail("constant handle out of range", value);
        return g_values[idx];
    }
    return const_from_text(value, field);
}

typedef struct { LLVMTypeRef type; unsigned count; LLVMValueRef values[64]; } ConstStruct;
static ConstStruct g_const_structs[8];
static int g_const_struct_depth;

void ir_const_struct_begin(const char *name) {
    if (g_const_struct_depth >= 8) backend_fail("constant structs nested too deep", name);
    ConstStruct *c = &g_const_structs[g_const_struct_depth++];
    c->type = struct_entry(name)->type;
    c->count = 0;
}

void ir_const_struct_field(const char *value) {
    ConstStruct *c = &g_const_structs[g_const_struct_depth - 1];
    LLVMTypeRef field = LLVMStructGetTypeAtIndex(c->type, c->count);
    if (c->count >= 64) backend_fail("too many fields in a constant struct", value);
    c->values[c->count++] = constant_for_field(value, field);
}

int ir_const_struct_end(void) {
    ConstStruct *c = &g_const_structs[--g_const_struct_depth];
    unsigned total = LLVMCountStructElementTypes(c->type);
    for (unsigned i = c->count; i < total; i++) {
        c->values[i] = LLVMConstNull(LLVMStructGetTypeAtIndex(c->type, i));
    }
    return intern_value(LLVMConstNamedStruct(c->type, c->values, total));
}

// A global holding one struct, `value` from ir_const_struct_end: a table of operations or a
// device description. The global is the struct itself, read by its address, as a global array is.
void ir_global_struct_var(const char *name, const char *struct_name, const char *value, int mutable_global) {
    StructType *s = struct_entry(struct_name);
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) g = LLVMAddGlobal(g_module, s->type, name);
    LLVMSetInitializer(g, constant_for_field(value, s->type));
    LLVMSetGlobalConstant(g, mutable_global ? 0 : 1);
    LLVMSetLinkage(g, LLVMInternalLinkage);
}

// A global array that is written, not just read: `let mut`. The same storage as ir_global_array_var
// makes, without the constant flag that would put it in read-only memory.
void ir_global_array_mutable(const char *name) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) backend_fail("cannot make an unknown global writable", name);
    LLVMSetGlobalConstant(g, 0);
}

// `let mut table: Array<U64, 512>`: `count` zeroed elements in the module's own storage, which is
// what indexing a global array reads and writes in place (the global is the array, not a pointer to
// one).
void ir_global_zero_array(const char *name, const char *elem_type, int count) {
    LLVMTypeRef ety = type_from_key(elem_type);
    LLVMTypeRef arr = LLVMArrayType2(ety, (uint64_t)count);
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) g = LLVMAddGlobal(g_module, arr, name);
    LLVMSetInitializer(g, LLVMConstNull(arr));
    LLVMSetLinkage(g, LLVMInternalLinkage);
}

int ir_array_literal_end(const char *elem_type) {
    LLVMTypeRef ety = type_from_key(elem_type);
    int count = g_array_literal_count;
    LLVMTypeRef arr = LLVMArrayType2(ety, (uint64_t)count);
    LLVMValueRef slot = array_slot(arr);

    LLVMValueRef table = LLVMAddGlobal(g_module, arr, ".arr");
    LLVMSetInitializer(table, LLVMConstArray2(ety, g_array_literal, (uint64_t)count));
    LLVMSetGlobalConstant(table, 1);
    LLVMSetLinkage(table, LLVMPrivateLinkage);
    // No explicit alignment: a global gets at least its type's ABI alignment,
    // which for an array is the element's, and that is what the copy assumes.
    LLVMSetUnnamedAddr(table, 1);

    array_copy_bytes(ety, arr, slot, table);
    return array_base(arr, slot);
}

// The flat-`List` element view: `list_get_inline` with its representation test
// answered at compile time instead of once per element.
//
// Codegen already knows the stride statically -- `inlineElemSizeOfList` in
// src/ir/expr.psm returns `ir_struct_size` of a flat, uncounted element type --
// and then throws it away by calling a runtime function that re-derives it from
// the header on every access. The note on `elem_size` in runtime/lang_runtime.c
// makes exactly this argument for the *entry point* ("the element type is a
// static fact at every call site, so the branch belongs at compile time") and
// splits `list_get` from `list_get_inline` for it. This carries the same
// argument one step further, to the branch that stayed *inside* the inline
// entry point.
//
// **The static fact is weaker than the dynamic one, and that is why the fallback
// stays.** Codegen knows the element *type* is inline-eligible; the runtime knob
// may still have constructed this particular list boxed. So the guard is
// `elem_size == stride`, not `!= 0`, and its false arm is a call to the very
// function this replaces -- whatever that function would have done it still
// does, and only the case it was going to answer with `data + i * stride` is
// answered here, with `stride` an immediate.
//
// What this buys, measured on g4 before the change: `-O2` with non-trivial
// unswitching versions `system_movement` on *one* of its two lists and leaves
// the other's `cbnz w9` in the loop body, and both versions walk a *loaded*
// stride (`add x12, x12, x11`). LLVM has to rediscover each invariant
// separately and stops after one; Prismio knows all of them. See
// aif/evidence/RESULTS-flat-list-view.md.
static LLVMTypeRef rt_list_header_type(void) {
    // Mirrors `RtList` in runtime/lang_runtime.c, which is the fourth definition
    // of that shape and so falls under C_CODE_STYLE's rule for a constant shared
    // across the seam: `run_list_header_agreement_test` in tests/test_runner.py
    // compares this field list against the C struct.
    //
    // No offset is written down. LLVMBuildStructGEP2 emits a symbolic
    // `getelementptr %listhdr, ptr, i32 0, i32 N`, so the byte offsets are the
    // module's data layout's answer and a 32-bit target gets 32-bit offsets --
    // which hardcoding `elem_size` at 36 would have silently broken for wasm32.
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef fields[7] = {ptr, i32, i32, i32, ptr, i32, i32};
    return LLVMStructTypeInContext(g_ctx, fields, 7, 0);
}

#define RT_LIST_FIELD_DATA      0
#define RT_LIST_FIELD_LEN       1
#define RT_LIST_FIELD_CAP       2
#define RT_LIST_FIELD_ELEM_SIZE 6

int ir_list_len(const char *list) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    if (block_done()) return intern_value(LLVMConstInt(i32, 0, 0));
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef len_ptr =
        LLVMBuildStructGEP2(g_builder, rt_list_header_type(), hdr, RT_LIST_FIELD_LEN, "");
    LLVMValueRef len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
    tag_list_header(len, "i32");
    return intern_value(len);
}

int ir_list_data(const char *list) {
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    if (block_done()) return intern_value(LLVMConstNull(ptrty));
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef data_ptr = LLVMBuildStructGEP2(
        g_builder, rt_list_header_type(), hdr, RT_LIST_FIELD_DATA, "");
    LLVMValueRef data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
    tag_list_header(data, "ptr");
    return intern_value(data);
}

// One receiver's half of the loop guard: does this list hold `stride`-byte
// bodies inline? Emitted in the preheader and ANDed with its siblings.
int ir_list_is_flat(const char *list, int stride) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    if (block_done()) return intern_value(LLVMConstInt(LLVMInt1TypeInContext(g_ctx), 0, 0));
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef size_ptr =
        LLVMBuildStructGEP2(g_builder, rt_list_header_type(), hdr, RT_LIST_FIELD_ELEM_SIZE, "");
    LLVMValueRef elem_size = LLVMBuildLoad2(g_builder, i32, size_ptr, "");
    tag_list_header(elem_size, "i32");
    tag_invariant_load(elem_size);
    return intern_value(LLVMBuildICmp(g_builder, LLVMIntEQ, elem_size,
                                      LLVMConstInt(i32, (unsigned long long)stride, 0), ""));
}

// The whole-buffer copy, as one `llvm.memcpy` LLVM is told the operands of.
//
// `list_set(dst, k, list_get(src, k))` over `[from, count)` is a block move
// written a word at a time. LLVM vectorises it -- four `ldp q`/`stp q` a turn --
// and that is still not what libc does for a megabyte: `memcpy` on this target
// picks its own width, prefetch distance and non-temporal hint from the length,
// which no unrolled loop in the caller can. The caller's guard has already
// proved both containers are flat at this stride and that `count` is within both
// lengths, so the transfer is exactly `(count - from) * stride` bytes and the
// totality of `list_get`/`list_set` cannot be observed.
//
// **The guard has also proved `dst->data != src->data`, and that makes the two
// blocks separate allocations.** Every `data` is its own `rt_alloc` or arena bump
// (E5, and every `l->data =` in lang_runtime.c), so two element blocks are one
// block or disjoint; two bindings of one list are the only overlap there is, and
// the guard sends those to the loop. Separate allocations is a fact LLVM can be
// given and alias analysis then answers from: `separate_storage`. Calling this
// without that test in the guard is undefined behaviour, not a slow path.
//
// That fact is what lets the copy be deleted when nothing reads it. Without it
// LLVM keeps every one of `large_buffer_copy`'s eight identical rounds, even
// fully unrolled into eight straight-line `memcpy`s: DSE cannot prove the second
// round's read of `src` does not observe the first round's write to `dst`. C++
// and Rust get one copy because their buffers are `noalias` allocation results
// in the caller; a Prismio buffer is a load out of a header, and no metadata on
// that load answers the question -- LoopIdiom and DSE both ask BasicAA without
// AA tags, and a single `memcpy` carries one tag set for both operands.
// Measured on the benchmark's shape in IR at -O3: `memmove` 8, `memcpy` 8,
// `memcpy` behind `separate_storage` 1.
void ir_list_flat_copy(const char *dst, const char *src, const char *from,
                       const char *count, int stride) {
    if (block_done()) return;
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g_ctx);
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef voidty = LLVMVoidTypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();

    LLVMValueRef dst_hdr = resolve_value(dst, "ptr");
    LLVMValueRef src_hdr = resolve_value(src, "ptr");
    LLVMValueRef begin = LLVMBuildSExt(g_builder, resolve_value(from, "i32"), i64, "");
    LLVMValueRef end = LLVMBuildSExt(g_builder, resolve_value(count, "i32"), i64, "");
    LLVMValueRef width = LLVMConstInt(i64, (unsigned long long)stride, 0);

    LLVMValueRef dst_data = LLVMBuildLoad2(
        g_builder, ptrty,
        LLVMBuildStructGEP2(g_builder, listty, dst_hdr, RT_LIST_FIELD_DATA, ""), "");
    tag_list_header(dst_data, "ptr");
    LLVMValueRef src_data = LLVMBuildLoad2(
        g_builder, ptrty,
        LLVMBuildStructGEP2(g_builder, listty, src_hdr, RT_LIST_FIELD_DATA, ""), "");
    tag_list_header(src_data, "ptr");

    LLVMTypeRef assume_ty = LLVMFunctionType(voidty, &i1, 1, 0);
    LLVMValueRef assume = LLVMGetNamedFunction(g_module, "llvm.assume");
    if (!assume) assume = LLVMAddFunction(g_module, "llvm.assume", assume_ty);
    LLVMValueRef blocks[2] = {dst_data, src_data};
    LLVMOperandBundleRef separate =
        LLVMCreateOperandBundle("separate_storage", strlen("separate_storage"), blocks, 2);
    LLVMValueRef yes = LLVMConstInt(i1, 1, 0);
    LLVMBuildCallWithOperandBundles(g_builder, assume_ty, assume, &yes, 1, &separate, 1, "");
    LLVMDisposeOperandBundle(separate);

    LLVMValueRef offset = LLVMBuildMul(g_builder, begin, width, "");
    LLVMValueRef dst_at = LLVMBuildGEP2(g_builder, i8, dst_data, &offset, 1, "");
    LLVMValueRef src_at = LLVMBuildGEP2(g_builder, i8, src_data, &offset, 1, "");
    LLVMValueRef bytes = LLVMBuildMul(
        g_builder, LLVMBuildSub(g_builder, end, begin, ""), width, "");

    LLVMTypeRef params[4] = {ptrty, ptrty, i64, i1};
    LLVMTypeRef memcpy_ty = LLVMFunctionType(voidty, params, 4, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "llvm.memcpy.p0.p0.i64");
    if (!fn) fn = LLVMAddFunction(g_module, "llvm.memcpy.p0.p0.i64", memcpy_ty);
    LLVMValueRef args[4] = {dst_at, src_at, bytes, LLVMConstInt(i1, 0, 0)};
    LLVMValueRef move = LLVMBuildCall2(g_builder, memcpy_ty, fn, args, 4, "");
    // Both ends are element blocks, so the transfer says nothing about any
    // header -- which is what lets the length load feeding the caller's loop
    // bound stay hoisted across it.
    tag_list_region(move, 1);
}

void ir_list_flat_zero_append(const char *list, const char *count, int stride) {
    if (block_done()) return;
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g_ctx);
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef amount = resolve_value(count, "i64");
    LLVMValueRef len_ptr = LLVMBuildStructGEP2(
        g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
    LLVMValueRef len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
    tag_list_header(len, "i32");
    LLVMValueRef data = LLVMBuildLoad2(
        g_builder, ptrty,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_DATA, ""), "");
    tag_list_header(data, "ptr");
    LLVMValueRef width = LLVMConstInt(i64, (unsigned long long)stride, 0);
    LLVMValueRef offset = LLVMBuildMul(
        g_builder, LLVMBuildSExt(g_builder, len, i64, ""), width, "");
    LLVMValueRef start = LLVMBuildGEP2(g_builder, i8, data, &offset, 1, "");
    LLVMValueRef bytes = LLVMBuildMul(g_builder, amount, width, "");

    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "llvm.memset.p0.i64");
    LLVMTypeRef params[4] = {ptrty, i8, i64, i1};
    LLVMTypeRef fnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), params, 4, 0);
    if (!fn) fn = LLVMAddFunction(g_module, "llvm.memset.p0.i64", fnty);
    LLVMValueRef args[4] = {
        start, LLVMConstInt(i8, 0, 0), bytes, LLVMConstInt(i1, 0, 0)
    };
    LLVMBuildCall2(g_builder, fnty, fn, args, 4, "");
    LLVMValueRef new_len = LLVMBuildAdd(
        g_builder, len, LLVMBuildTrunc(g_builder, amount, i32, ""), "");
    LLVMValueRef store = LLVMBuildStore(g_builder, new_len, len_ptr);
    tag_list_header(store, "i32");
}

// The write end of the flat-`List` view: `list_push_slot` without the call.
//
// **Rust inlines the push and Prismio did not, and that is g2's gap.** Rust's
// `cull` compiles to one function with `Vec::push` inlined; Prismio's compiles
// to a loop with `bl _list_push_slot` in the body -- about 500 calls a frame
// over 20000 frames. `list_push_slot` cannot be curated into the caller because
// it reaches three `static`s through `rt_alloc` (KNOWN_ISSUES has carried that
// for M6), so the inliner never sees it.
//
// It does not have to. The common case needs no allocator at all: when the list
// is stamped at this stride and has room, a push is an address computation and a
// length store. Everything else -- the lazy stamp, growth, the arena, the boxed
// representation -- stays in the runtime call on the slow arm, so this is the
// same specialisation discipline as ir_list_flat_elem above and the same
// fallback.
int ir_list_flat_push(const char *list, int stride, const char *guard) {
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    if (block_done()) return intern_value(LLVMConstNull(ptrty));

    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");

    LLVMValueRef size_ptr =
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_ELEM_SIZE, "");
    LLVMValueRef elem_size = LLVMBuildLoad2(g_builder, i32, size_ptr, "");
    tag_list_header(elem_size, "i32");
    LLVMValueRef len_ptr =
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
    LLVMValueRef len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
    tag_list_header(len, "i32");
    LLVMValueRef cap_ptr =
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_CAP, "");
    LLVMValueRef cap = LLVMBuildLoad2(g_builder, i32, cap_ptr, "");
    tag_list_header(cap, "i32");

    // Constructed at this stride, and room for one more. A boxed list has
    // elem_size 0 and fails the first test, so it stays on the boxed path.
    //
    // **With a `guard` the test is not here at all.** The loop's preheader has
    // already proved `elem_size == stride` and `cap - len >= trip_count` for
    // every push this loop performs, so the per-push test is the thing E1 exists
    // to delete: paying it at the site is what made the same fast path a 1.275x
    // loss on g6 when codegen emitted it unconditionally
    // (RESULTS-inline-push-rejected.md).
    LLVMValueRef fast;
    if (guard && guard[0]) {
        fast = resolve_value(guard, "i1");
    } else {
        LLVMValueRef is_flat = LLVMBuildICmp(g_builder, LLVMIntEQ, elem_size,
                                             LLVMConstInt(i32, (unsigned long long)stride, 0), "");
        LLVMValueRef has_room = LLVMBuildICmp(g_builder, LLVMIntSLT, len, cap, "");
        fast = LLVMBuildAnd(g_builder, is_flat, has_room, "");
    }

    int inplace = ir_get_label();
    int viacall = ir_get_label();
    int join = ir_get_label();
    LLVMBuildCondBr(g_builder, fast, block_for(inplace), block_for(viacall));

    LLVMPositionBuilderAtEnd(g_builder, block_for(inplace));
    LLVMValueRef data_ptr =
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
    LLVMValueRef data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
    tag_list_header(data, "ptr");
    LLVMValueRef offset = LLVMBuildMul(g_builder, LLVMBuildSExt(g_builder, len, i64, ""),
                                       LLVMConstInt(i64, (unsigned long long)stride, 0), "");
    LLVMValueRef slot = LLVMBuildGEP2(g_builder, i8, data, &offset, 1, "");
    LLVMValueRef bumped = LLVMBuildAdd(g_builder, len, LLVMConstInt(i32, 1, 0), "");
    LLVMValueRef st = LLVMBuildStore(g_builder, bumped, len_ptr);
    tag_list_header(st, "i32");
    LLVMBuildBr(g_builder, block_for(join));
    LLVMBasicBlockRef inplace_end = LLVMGetInsertBlock(g_builder);

    LLVMPositionBuilderAtEnd(g_builder, block_for(viacall));
    LLVMTypeRef params[2] = {ptrty, i32};
    LLVMTypeRef fnty = LLVMFunctionType(ptrty, params, 2, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "list_push_slot");
    if (!fn) fn = LLVMAddFunction(g_module, "list_push_slot", fnty);
    LLVMValueRef args[2] = {hdr, LLVMConstInt(i32, (unsigned long long)stride, 0)};
    LLVMValueRef slow = LLVMBuildCall2(g_builder, fnty, fn, args, 2, "");
    LLVMBuildBr(g_builder, block_for(join));
    LLVMBasicBlockRef viacall_end = LLVMGetInsertBlock(g_builder);

    LLVMPositionBuilderAtEnd(g_builder, block_for(join));
    LLVMValueRef phi = LLVMBuildPhi(g_builder, ptrty, "");
    LLVMValueRef incoming[2] = {slot, slow};
    LLVMBasicBlockRef blocks[2] = {inplace_end, viacall_end};
    LLVMAddIncoming(phi, incoming, blocks, 2);
    return intern_value(phi);
}

// E1's preheader conjunct: `cap - len >= need`, in i64 so the subtraction cannot
// wrap a 32-bit count.
//
// One test per receiver per loop, against `need = trip_count * pushes_per_iteration`.
// A list built by `list_new()` has capacity 0 and fails it, which is the whole
// discrimination the pushes-per-list *profile* was being asked for: g6's
// `plan_orders` builds a fresh list per squad and takes the ordinary path, while
// a `list_new_with_capacity(n)` loop takes the checkless one.
int ir_list_has_room(const char *list, const char *need) {
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g_ctx);
    if (block_done()) return intern_value(LLVMConstInt(i1, 0, 0));
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");

    LLVMValueRef len = LLVMBuildLoad2(
        g_builder, i32,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_LEN, ""), "");
    tag_list_header(len, "i32");
    LLVMValueRef cap = LLVMBuildLoad2(
        g_builder, i32,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_CAP, ""), "");
    tag_list_header(cap, "i32");

    LLVMValueRef room = LLVMBuildSub(g_builder,
                                     LLVMBuildSExt(g_builder, cap, i64, ""),
                                     LLVMBuildSExt(g_builder, len, i64, ""), "");
    return intern_value(LLVMBuildICmp(g_builder, LLVMIntSGE, room,
                                      resolve_value(need, "i64"), ""));
}

// A counted scalar fill can reserve an empty buffer's final size before its loop:
// one `list_reserve` to exactly `need`, rather than doubling up to it. The
// runtime call keeps arenas, verification and boxed opt-out on their existing
// allocation policy, and no live elements are moved because the list is empty.
//
// One call, and no loop. The doubling form was a `cap < need` loop around
// `list_inline_grow` -- a second loop in front of every fill, ~20 allocations and
// frees for a 4M-element one, and a capacity rounded up to a power of two.
//
// The bound keeps both later capacity doubling and byte sizes representable on
// wasm32.
void ir_list_prepare_fill(const char *list, const char *need, int stride) {
    if (block_done() || stride <= 0) return;
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef count = resolve_value(need, "i64");
    LLVMValueRef len = LLVMBuildLoad2(g_builder, i32,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_LEN, ""), "");
    LLVMValueRef empty = LLVMBuildICmp(g_builder, LLVMIntEQ, len, LLVMConstNull(i32), "");
    int flat_id = ir_list_is_flat(list, stride);
    LLVMValueRef flat = g_values[flat_id];
    LLVMValueRef enough = LLVMBuildICmp(g_builder, LLVMIntSGE, count,
        LLVMConstInt(i64, 64, 0), "");
    LLVMValueRef bounded = LLVMBuildICmp(g_builder, LLVMIntSLE, count,
        LLVMConstInt(i64, 2147483647ULL / (2ULL * (unsigned)stride), 0), "");
    LLVMValueRef eligible = LLVMBuildAnd(g_builder, LLVMBuildAnd(g_builder, empty, flat, ""),
        LLVMBuildAnd(g_builder, enough, bounded, ""), "");
    int check = ir_get_label();
    int reserve = ir_get_label();
    int done = ir_get_label();
    LLVMBuildCondBr(g_builder, eligible, block_for(check), block_for(done));

    LLVMPositionBuilderAtEnd(g_builder, block_for(check));
    LLVMValueRef cap = LLVMBuildLoad2(g_builder, i32,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_CAP, ""), "");
    LLVMValueRef room = LLVMBuildICmp(g_builder, LLVMIntSGE,
        LLVMBuildSExt(g_builder, cap, i64, ""), count, "");
    LLVMBuildCondBr(g_builder, room, block_for(done), block_for(reserve));

    LLVMPositionBuilderAtEnd(g_builder, block_for(reserve));
    LLVMTypeRef params[2] = { ptrty, i32 };
    LLVMTypeRef fnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), params, 2, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "list_reserve");
    if (!fn) fn = LLVMAddFunction(g_module, "list_reserve", fnty);
    LLVMValueRef args[2] = { hdr, LLVMBuildTrunc(g_builder, count, i32, "") };
    LLVMBuildCall2(g_builder, fnty, fn, args, 2, "");
    LLVMBuildBr(g_builder, block_for(done));
    LLVMPositionBuilderAtEnd(g_builder, block_for(done));
}

// The scalar push under E1's guard: a typed store and a length bump, with no
// test of any kind in the loop body.
//
// The false arm is `list_push_inline_scalar`, so a loop whose guard does not hold
// pushes exactly as it does today -- lazy stamp, growth, arena and the boxed
// representation all still reached through the runtime.
void ir_list_flat_push_scalar(const char *list, const char *value,
                              const char *elem_type, int stride,
                              const char *guard, int check_capacity) {
    if (block_done()) return;
    LLVMTypeRef elemty = type_from_key(elem_type);
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef val = resolve_value(value, elem_type);

    int fast = ir_get_label();
    int slow = ir_get_label();
    int join = ir_get_label();
    LLVMValueRef can_push = resolve_value(guard, "i1");
    LLVMValueRef len_ptr =
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
    LLVMValueRef len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
    tag_list_header(len, "i32");
    if (check_capacity) {
        LLVMValueRef cap = LLVMBuildLoad2(
            g_builder, i32,
            LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_CAP, ""), "");
        tag_list_header(cap, "i32");
        can_push = LLVMBuildAnd(
            g_builder, can_push,
            LLVMBuildICmp(g_builder, LLVMIntSLT, len, cap, ""), "");
    }
    LLVMBuildCondBr(g_builder, can_push, block_for(fast), block_for(slow));

    LLVMPositionBuilderAtEnd(g_builder, block_for(fast));
    LLVMValueRef data = LLVMBuildLoad2(
        g_builder, ptrty,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_DATA, ""), "");
    tag_list_header(data, "ptr");
    LLVMValueRef offset = LLVMBuildMul(
        g_builder, LLVMBuildSExt(g_builder, len, i64, ""),
        LLVMConstInt(i64, (unsigned long long)stride, 0), "");
    LLVMValueRef addr = LLVMBuildGEP2(g_builder, i8, data, &offset, 1, "");
    LLVMValueRef st = LLVMBuildStore(g_builder, element_to_memory(val), addr);
    tag_list_element(st, elem_type);
    LLVMValueRef bumped = LLVMBuildStore(
        g_builder, LLVMBuildAdd(g_builder, len, LLVMConstInt(i32, 1, 0), ""), len_ptr);
    tag_list_header(bumped, "i32");
    LLVMBuildBr(g_builder, block_for(join));

    LLVMPositionBuilderAtEnd(g_builder, block_for(slow));
    LLVMValueRef bits;
    if (strcmp(elem_type, "double") == 0) {
        bits = LLVMBuildBitCast(g_builder, val, i64, "");
    } else if (strcmp(elem_type, "i64") == 0) {
        bits = val;
    } else {
        bits = LLVMBuildZExt(g_builder, val, i64, "");
    }
    LLVMTypeRef params[3] = {ptrty, i64, i32};
    LLVMTypeRef fnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), params, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "list_push_inline_scalar_slow");
    if (!fn) fn = LLVMAddFunction(g_module, "list_push_inline_scalar_slow", fnty);
    LLVMValueRef args[3] = {
        hdr, bits, LLVMConstInt(i32, (unsigned long long)stride, 0)
    };
    LLVMBuildCall2(g_builder, fnty, fn, args, 3, "");
    LLVMBuildBr(g_builder, block_for(join));

    LLVMPositionBuilderAtEnd(g_builder, block_for(join));
    (void)elemty;
}

static int is_constant_true_guard(const char *guard) {
    return guard && (strcmp(guard, "1") == 0 || strcmp(guard, "true") == 0);
}

// The address of row `idx` of an inline block with rows of `stride` bytes: one
// GEP over `[stride x i8]` rather than a multiply and a byte GEP. The two are the
// same address; the difference is what LLVM can match. Two accesses to one row
// from the two sides of a branch are then the same instruction on the same
// widened index, which is what merging their stores into one select keys on --
// the multiply was a separate instruction per side and the stores never merged.
//
// `inbounds` only where the index is known to be in range: a proved access, or
// the arm of a checked one the test admitted. An address formed ahead of a
// select that discards it for an out-of-range index stays a plain GEP.
static LLVMValueRef flat_element_address(LLVMValueRef data, LLVMValueRef idx, int stride,
                                         int inbounds) {
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef row = LLVMArrayType2(i8, (uint64_t)stride);
    LLVMValueRef wide = LLVMBuildSExt(g_builder, idx, i64, "");
    if (inbounds) return LLVMBuildInBoundsGEP2(g_builder, row, data, &wide, 1, "");
    return LLVMBuildGEP2(g_builder, row, data, &wide, 1, "");
}

// The out-of-range arm of an inline Vec access: the program stops with the runtime's
// message (list_index_fail), as every out-of-line accessor does (docs/MEMORY_SAFETY_PLAN.md
// section 2). These arms used to answer 0 or a null address, or skip the write: the old
// "a Vec index is total" rule, implemented a second time here, so changing list_get
// alone left every flat-guarded loop on it (test_123's wrapUp read index -2147483648 as
// 0 and ran on). The failing block ends in `unreachable` after a cold,
// noreturn call, so the in-range path is a guard with no join and nothing after it to
// keep: LLVM treats it as an exit, not as a diamond. The builder is left in range.
static void bounds_or_fail(LLVMValueRef idx, LLVMValueRef len, const char *fail_name) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMValueRef in_bounds = LLVMBuildICmp(g_builder, LLVMIntULT, idx, len, "");
    int ok = ir_get_label();
    int fail = ir_get_label();
    LLVMBuildCondBr(g_builder, in_bounds, block_for(ok), block_for(fail));
    LLVMPositionBuilderAtEnd(g_builder, block_for(fail));
    LLVMTypeRef params[2] = {i32, i32};
    LLVMTypeRef fnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), params, 2, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, fail_name);
    if (!fn) {
        fn = LLVMAddFunction(g_module, fail_name, fnty);
        const char *attrs[3] = {"noreturn", "cold", "nounwind"};
        for (int i = 0; i < 3; i++) {
            unsigned kind = LLVMGetEnumAttributeKindForName(attrs[i], strlen(attrs[i]));
            LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex,
                                    LLVMCreateEnumAttribute(g_ctx, kind, 0));
        }
    }
    LLVMValueRef args[2] = {idx, len};
    LLVMBuildCall2(g_builder, fnty, fn, args, 2, "");
    LLVMBuildUnreachable(g_builder);
    LLVMPositionBuilderAtEnd(g_builder, block_for(ok));
}

static void list_bounds_or_fail(LLVMValueRef idx, LLVMValueRef len) {
    bounds_or_fail(idx, len, "list_index_fail");
}

// `&v[i]`: the address of a row, wrapped in the two conditions a raw pointer cannot carry
// past this point. The list must hold its elements inline at the width the pointer's type
// promises, and the index must be inside it; anything else stops the program here.
int ir_list_element_address(const char *list, const char *index, int stride) {
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    if (block_done()) return intern_value(LLVMConstNull(ptrty));
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef idx = resolve_value(index, "i32");
    if (stride <= 0) backend_fail("the address of an element of a Vec with no inline storage", "");
    LLVMValueRef size = LLVMBuildLoad2(g_builder, i32,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_ELEM_SIZE, ""), "");
    tag_list_header(size, "i32");
    tag_invariant_load(size);
    LLVMValueRef inlined = LLVMBuildICmp(g_builder, LLVMIntEQ, size,
                                         LLVMConstInt(i32, (unsigned long long)stride, 0), "");
    int ok = ir_get_label();
    int wrong = ir_get_label();
    LLVMBuildCondBr(g_builder, inlined, block_for(ok), block_for(wrong));
    LLVMPositionBuilderAtEnd(g_builder, block_for(wrong));
    LLVMTypeRef fnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), &i32, 1, 0);
    LLVMValueRef fail = LLVMGetNamedFunction(g_module, "list_element_address_fail");
    if (!fail) {
        fail = LLVMAddFunction(g_module, "list_element_address_fail", fnty);
        const char *attrs[3] = {"noreturn", "cold", "nounwind"};
        for (int i = 0; i < 3; i++) {
            unsigned kind = LLVMGetEnumAttributeKindForName(attrs[i], strlen(attrs[i]));
            LLVMAddAttributeAtIndex(fail, LLVMAttributeFunctionIndex,
                                    LLVMCreateEnumAttribute(g_ctx, kind, 0));
        }
    }
    LLVMValueRef width = LLVMConstInt(i32, (unsigned long long)stride, 0);
    LLVMBuildCall2(g_builder, fnty, fail, &width, 1, "");
    LLVMBuildUnreachable(g_builder);
    LLVMPositionBuilderAtEnd(g_builder, block_for(ok));
    LLVMValueRef len = LLVMBuildLoad2(g_builder, i32,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_LEN, ""), "");
    tag_list_header(len, "i32");
    list_bounds_or_fail(idx, len);
    LLVMValueRef data = LLVMBuildLoad2(g_builder, ptrty,
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_DATA, ""), "");
    tag_list_header(data, "ptr");
    return intern_value(flat_element_address(data, idx, stride, 1));
}

// `index` into an array of `length` elements, a constant for an `Array<T, N>`: in range,
// or the program stops (array_index_fail). Codegen calls this only where the loop's range
// proof does not already cover the access.
void ir_array_index_check(const char *index, const char *length) {
    if (block_done()) return;
    bounds_or_fail(resolve_value(index, "i32"), resolve_value(length, "i32"), "array_index_fail");
}

int ir_list_flat_elem(const char *list, const char *index, int stride,
                      const char *guard, int check_bounds) {
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    if (block_done()) return intern_value(LLVMConstNull(ptrty));

    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();

    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef idx = resolve_value(index, "i32");

    // Tagged like clang's own loads of the same fields. M6's note is explicit
    // that a tag under a different root is may-alias, so an untagged load here
    // would undo the hoisting this optimisation depends on.
    // **One guard for the whole loop, not one per site**, when codegen could
    // prove it. Five `list_get`s in one loop are five loop-invariant conditions,
    // and LLVM will not clone a loop 2^5 ways: it versions on one or two and
    // leaves the rest in the body. Measured on g4_tuned's fused loop, that is
    // `systems_fused` at 95 -> 121 instructions and 0.0022 -> 0.0029 ms/frame --
    // a regression this optimisation caused while making the four *unfused*
    // loops in g4.psm faster. Prismio can see every receiver in the loop at
    // once, so it ANDs them in the preheader and hands the one `i1` to every
    // site; LLVM then versions the loop exactly twice. See generateLoopFlatGuard
    // in src/ir/stmt.psm for what it declines on.
    if (is_constant_true_guard(guard)) {
        LLVMValueRef data_ptr =
            LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
        LLVMValueRef data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
        tag_list_header(data, "ptr");
        if (check_bounds) {
            LLVMValueRef len_ptr =
                LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
            LLVMValueRef len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
            tag_list_header(len, "i32");
            list_bounds_or_fail(idx, len);
        }
        return intern_value(flat_element_address(data, idx, stride, 1));
    }

    LLVMValueRef is_flat;
    if (guard && guard[0]) {
        is_flat = resolve_value(guard, "i1");
    } else {
        LLVMValueRef size_ptr =
            LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_ELEM_SIZE, "");
        LLVMValueRef elem_size = LLVMBuildLoad2(g_builder, i32, size_ptr, "");
        tag_list_header(elem_size, "i32");
        tag_invariant_load(elem_size);
        is_flat = LLVMBuildICmp(g_builder, LLVMIntEQ, elem_size,
                                LLVMConstInt(i32, (unsigned long long)stride, 0), "");
    }

    int flat = ir_get_label();
    int boxed = ir_get_label();
    int join = ir_get_label();
    LLVMBuildCondBr(g_builder, is_flat, block_for(flat), block_for(boxed));

    LLVMPositionBuilderAtEnd(g_builder, block_for(flat));
    // `check_bounds` is 0 only when the loop's guard already proved, in the
    // preheader, that every index this loop forms is in range -- the same
    // conjuncts ir_list_flat_scalar_elem drops its branch on. Here what they buy
    // is the *length* load: the select below reads `len` out of the header on
    // every access, and `len` is an `int` under the same TBAA leaf as any `int`
    // the loop stores through the element it just addressed, so LICM cannot lift
    // it. A struct-element loop that writes an `i32` field therefore reloaded the
    // header every iteration and stayed scalar -- measured at 1.14x against the
    // boxed arm on the ecs shape, a "fast" path slower than the one it replaces.
    LLVMValueRef data_ptr =
        LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
    LLVMValueRef data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
    tag_list_header(data, "ptr");
    if (check_bounds) {
        LLVMValueRef len_ptr =
            LLVMBuildStructGEP2(g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
        LLVMValueRef len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
        tag_list_header(len, "i32");
        // `index < 0 || index >= len` is one unsigned compare: a negative index is
        // a very large unsigned one, and `len` is never negative.
        //
        // This was a select of a null address, and the select was the optimisation: a
        // branch to a null-answering *join* left g4's second representation test
        // unhoisted. The branch now goes to a block that never comes back
        // (list_bounds_or_fail), which LLVM treats as a loop exit rather than a diamond;
        // the benchmark matrix is what says whether that holds.
        list_bounds_or_fail(idx, len);
    }
    LLVMValueRef flat_val = flat_element_address(data, idx, stride, 1);
    LLVMBuildBr(g_builder, block_for(join));
    LLVMBasicBlockRef flat_end = LLVMGetInsertBlock(g_builder);

    LLVMPositionBuilderAtEnd(g_builder, block_for(boxed));
    LLVMTypeRef params[2] = {ptrty, i32};
    LLVMTypeRef fnty = LLVMFunctionType(ptrty, params, 2, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "list_get_inline");
    if (!fn) fn = LLVMAddFunction(g_module, "list_get_inline", fnty);
    LLVMValueRef args[2] = {hdr, idx};
    LLVMValueRef boxed_val = LLVMBuildCall2(g_builder, fnty, fn, args, 2, "");
    LLVMBuildBr(g_builder, block_for(join));
    LLVMBasicBlockRef boxed_end = LLVMGetInsertBlock(g_builder);

    LLVMPositionBuilderAtEnd(g_builder, block_for(join));
    LLVMValueRef phi = LLVMBuildPhi(g_builder, ptrty, "");
    LLVMValueRef incoming[2] = {flat_val, boxed_val};
    LLVMBasicBlockRef blocks[2] = {flat_end, boxed_end};
    LLVMAddIncoming(phi, incoming, blocks, 2);
    return intern_value(phi);
}

// The scalar read end of the same guarded flat-List view.
//
// This cannot be expressed as ir_list_flat_elem followed by a load. The pointer
// intrinsic's flat arm returns an address, while list_get_inline returns a boxed
// scalar's bits punned into a pointer; loading after that join dereferences the
// value whenever the list is boxed. Resolve the representation here instead:
// the flat arm is constant-stride address arithmetic plus a typed load, and the
// fallback calls list_get_inline_scalar, whose i64 bit carrier is converted to
// the same LLVM type before the phi.
//
// The bounds branch is required because this arm performs a load. A select may
// hide an out-of-range address result, as the pointer intrinsic does, but it
// cannot make an invalid load non-trapping. Loop bounds make this branch
// removable in the read benchmark, just as they do for ir_list_boxed_elem.
// `check_bounds` is 0 only when the loop's guard already proved, in the
// preheader, that every index this loop forms is in range -- see the range
// conjuncts in generateLoopFlatGuard. Then the length load and the in-range
// branch are both dead, and dropping them is what lets LICM hoist `data`: the
// element load stops being conditional, which is the single reason the header
// was re-read per access. Measured in aif/evidence/RESULTS-bounds-check-ceiling.md.
int ir_list_flat_scalar_elem(const char *list, const char *index,
                             const char *elem_type, int stride,
                             const char *guard, int check_bounds,
                             const char *hoisted_bound,
                             const char *hoisted_data) {
    LLVMTypeRef elemty = type_from_key(elem_type);
    if (block_done()) return intern_value(LLVMConstNull(elemty));

    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef idx = resolve_value(index, "i32");

    LLVMValueRef is_flat;
    if (is_constant_true_guard(guard) && !check_bounds) {
        LLVMValueRef data;
        if (hoisted_data && hoisted_data[0]) {
            data = resolve_value(hoisted_data, "ptr");
        } else {
            LLVMValueRef data_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
            data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
            tag_list_header(data, "ptr");
        }
        LLVMValueRef addr = flat_element_address(data, idx, stride, 1);
        LLVMValueRef flat_val = LLVMBuildLoad2(g_builder, element_memory_type(elemty), addr, "");
        tag_list_element(flat_val, elem_type);
        flat_val = element_from_memory(flat_val, elemty);
        return intern_value(flat_val);
    }
    if (is_constant_true_guard(guard) && check_bounds) {
        LLVMValueRef len;
        if (hoisted_bound && hoisted_bound[0]) {
            len = resolve_value(hoisted_bound, "i32");
        } else {
            LLVMValueRef len_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
            len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
            tag_list_header(len, "i32");
        }
        LLVMValueRef data;
        if (hoisted_data && hoisted_data[0]) {
            data = resolve_value(hoisted_data, "ptr");
        } else {
            LLVMValueRef data_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
            data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
            tag_list_header(data, "ptr");
        }
        list_bounds_or_fail(idx, len);
        LLVMValueRef addr = flat_element_address(data, idx, stride, 1);
        LLVMValueRef loaded = LLVMBuildLoad2(g_builder, element_memory_type(elemty), addr, "");
        tag_list_element(loaded, elem_type);
        return intern_value(element_from_memory(loaded, elemty));
    }
    if (guard && guard[0]) {
        is_flat = resolve_value(guard, "i1");
    } else {
        LLVMValueRef size_ptr = LLVMBuildStructGEP2(
            g_builder, listty, hdr, RT_LIST_FIELD_ELEM_SIZE, "");
        LLVMValueRef elem_size = LLVMBuildLoad2(g_builder, i32, size_ptr, "");
        tag_list_header(elem_size, "i32");
        tag_invariant_load(elem_size);
        is_flat = LLVMBuildICmp(
            g_builder, LLVMIntEQ, elem_size,
            LLVMConstInt(i32, (unsigned long long)stride, 0), "");
    }

    int flat = ir_get_label();
    int boxed = ir_get_label();
    int join = ir_get_label();
    LLVMBuildCondBr(g_builder, is_flat, block_for(flat), block_for(boxed));

    LLVMPositionBuilderAtEnd(g_builder, block_for(flat));
    LLVMValueRef flat_val;
    if (!check_bounds) {
        LLVMValueRef data;
        if (hoisted_data && hoisted_data[0]) {
            data = resolve_value(hoisted_data, "ptr");
        } else {
            LLVMValueRef data_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
            data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
            tag_list_header(data, "ptr");
        }
        LLVMValueRef addr = flat_element_address(data, idx, stride, 1);
        flat_val = LLVMBuildLoad2(g_builder, element_memory_type(elemty), addr, "");
        tag_list_element(flat_val, elem_type);
        flat_val = element_from_memory(flat_val, elemty);
        LLVMBuildBr(g_builder, block_for(join));
    } else {
    LLVMValueRef len;
    if (hoisted_bound && hoisted_bound[0]) {
        len = resolve_value(hoisted_bound, "i32");
    } else {
        LLVMValueRef len_ptr = LLVMBuildStructGEP2(
            g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
        len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
        tag_list_header(len, "i32");
    }
    LLVMValueRef data;
    if (hoisted_data && hoisted_data[0]) {
        data = resolve_value(hoisted_data, "ptr");
    } else {
        LLVMValueRef data_ptr = LLVMBuildStructGEP2(
            g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
        data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
        tag_list_header(data, "ptr");
    }
    list_bounds_or_fail(idx, len);
    LLVMValueRef addr = flat_element_address(data, idx, stride, 1);
    flat_val = LLVMBuildLoad2(g_builder, element_memory_type(elemty), addr, "");
    tag_list_element(flat_val, elem_type);
    flat_val = element_from_memory(flat_val, elemty);
    LLVMBuildBr(g_builder, block_for(join));
    }
    LLVMBasicBlockRef flat_end = LLVMGetInsertBlock(g_builder);

    LLVMPositionBuilderAtEnd(g_builder, block_for(boxed));
    LLVMTypeRef params[3] = {ptrty, i32, i32};
    LLVMTypeRef fnty = LLVMFunctionType(i64, params, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "list_get_inline_scalar");
    if (!fn) fn = LLVMAddFunction(g_module, "list_get_inline_scalar", fnty);
    LLVMValueRef args[3] = {
        hdr, idx, LLVMConstInt(i32, (unsigned long long)stride, 0)
    };
    LLVMValueRef bits = LLVMBuildCall2(g_builder, fnty, fn, args, 3, "");
    LLVMValueRef boxed_val;
    if (strcmp(elem_type, "double") == 0) {
        boxed_val = LLVMBuildBitCast(g_builder, bits, elemty, "");
    } else if (strcmp(elem_type, "i64") == 0) {
        boxed_val = bits;
    } else {
        boxed_val = LLVMBuildTrunc(g_builder, bits, elemty, "");
    }
    LLVMBuildBr(g_builder, block_for(join));
    LLVMBasicBlockRef boxed_end = LLVMGetInsertBlock(g_builder);

    LLVMPositionBuilderAtEnd(g_builder, block_for(join));
    LLVMValueRef phi = LLVMBuildPhi(g_builder, elemty, "");
    LLVMValueRef incoming[2] = {flat_val, boxed_val};
    LLVMBasicBlockRef blocks[2] = {flat_end, boxed_end};
    LLVMAddIncoming(phi, incoming, blocks, 2);
    return intern_value(phi);
}

// The write half of the guarded flat path, and the mirror of
// ir_list_flat_scalar_elem above.
//
// It exists for the same reason the read does and pays off for a different one:
// the read's bounds check made its *load* conditional, and the write's makes the
// loop keep a branch the copy loops are built out of. With `check_bounds` 0 the
// loop's range conjuncts have already proved this index, so the length load and
// the in-range branch are both dead and the store is one instruction.
//
// The false arm is the ordinary `list_set_inline_scalar` call, so a guard that
// does not hold at run time stores exactly what it stores today -- and an index out
// of range stops the program on either arm (list_bounds_or_fail).
void ir_list_flat_scalar_set(const char *list, const char *index,
                             const char *value, const char *elem_type,
                             int stride, const char *guard, int check_bounds,
                             const char *hoisted_bound,
                             const char *hoisted_data) {
    if (block_done()) return;

    LLVMTypeRef elemty = type_from_key(elem_type);
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef idx = resolve_value(index, "i32");
    LLVMValueRef val = resolve_value(value, elem_type);

    LLVMValueRef is_flat;
    if (is_constant_true_guard(guard) && !check_bounds) {
        LLVMValueRef data;
        if (hoisted_data && hoisted_data[0]) {
            data = resolve_value(hoisted_data, "ptr");
        } else {
            LLVMValueRef data_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
            data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
            tag_list_header(data, "ptr");
        }
        LLVMValueRef addr = flat_element_address(data, idx, stride, 1);
        LLVMValueRef st = LLVMBuildStore(g_builder, element_to_memory(val), addr);
        tag_list_element(st, elem_type);
        return;
    }
    if (is_constant_true_guard(guard) && check_bounds) {
        LLVMValueRef len;
        if (hoisted_bound && hoisted_bound[0]) {
            len = resolve_value(hoisted_bound, "i32");
        } else {
            LLVMValueRef len_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
            len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
            tag_list_header(len, "i32");
        }
        LLVMValueRef data;
        if (hoisted_data && hoisted_data[0]) {
            data = resolve_value(hoisted_data, "ptr");
        } else {
            LLVMValueRef data_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
            data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
            tag_list_header(data, "ptr");
        }
        list_bounds_or_fail(idx, len);
        LLVMValueRef addr = flat_element_address(data, idx, stride, 1);
        LLVMValueRef st = LLVMBuildStore(g_builder, element_to_memory(val), addr);
        tag_list_element(st, elem_type);
        return;
    }
    if (guard && guard[0]) {
        is_flat = resolve_value(guard, "i1");
    } else {
        LLVMValueRef size_ptr = LLVMBuildStructGEP2(
            g_builder, listty, hdr, RT_LIST_FIELD_ELEM_SIZE, "");
        LLVMValueRef elem_size = LLVMBuildLoad2(g_builder, i32, size_ptr, "");
        tag_list_header(elem_size, "i32");
        tag_invariant_load(elem_size);
        is_flat = LLVMBuildICmp(
            g_builder, LLVMIntEQ, elem_size,
            LLVMConstInt(i32, (unsigned long long)stride, 0), "");
    }

    int flat = ir_get_label();
    int boxed = ir_get_label();
    int join = ir_get_label();
    LLVMBuildCondBr(g_builder, is_flat, block_for(flat), block_for(boxed));

    LLVMPositionBuilderAtEnd(g_builder, block_for(flat));
    LLVMValueRef data;
    if (hoisted_data && hoisted_data[0]) {
        data = resolve_value(hoisted_data, "ptr");
    } else {
        LLVMValueRef data_ptr = LLVMBuildStructGEP2(
            g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
        data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
        tag_list_header(data, "ptr");
    }
    if (check_bounds) {
        LLVMValueRef len;
        if (hoisted_bound && hoisted_bound[0]) {
            len = resolve_value(hoisted_bound, "i32");
        } else {
            LLVMValueRef len_ptr = LLVMBuildStructGEP2(
                g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
            len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
            tag_list_header(len, "i32");
        }
        list_bounds_or_fail(idx, len);
    }
    LLVMValueRef addr = flat_element_address(data, idx, stride, 1);
    // **Tagged, and leaving it untagged cost the whole vectoriser.** An untagged
    // store may alias anything, including the `data` pointer this block just
    // loaded out of the header -- so LICM cannot hoist that load, the base is
    // re-read every iteration, and dependence analysis across iterations is
    // impossible. Every other access this backend emits is tagged; this one was
    // not, and the loop stayed scalar with the reason invisible in the assembly.
    LLVMValueRef st = LLVMBuildStore(g_builder, element_to_memory(val), addr);
    tag_list_element(st, elem_type);
    LLVMBuildBr(g_builder, block_for(join));

    LLVMPositionBuilderAtEnd(g_builder, block_for(boxed));
    LLVMValueRef bits;
    if (strcmp(elem_type, "double") == 0) {
        bits = LLVMBuildBitCast(g_builder, val, i64, "");
    } else if (strcmp(elem_type, "i64") == 0) {
        bits = val;
    } else {
        bits = LLVMBuildZExt(g_builder, val, i64, "");
    }
    LLVMTypeRef params[4] = {ptrty, i32, i64, i32};
    LLVMTypeRef fnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), params, 4, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "list_set_inline_scalar");
    if (!fn) fn = LLVMAddFunction(g_module, "list_set_inline_scalar", fnty);
    LLVMValueRef args[4] = {
        hdr, idx, bits, LLVMConstInt(i32, (unsigned long long)stride, 0)
    };
    LLVMBuildCall2(g_builder, fnty, fn, args, 4, "");
    LLVMBuildBr(g_builder, block_for(join));

    LLVMPositionBuilderAtEnd(g_builder, block_for(join));
    (void)elemty;
}

// Emit the typed pointer-slot access in the caller. The frontend selects this
// only for a known List element type whose representation cannot be stamped
// inline; Invalid/inferred-later Lists keep the generic runtime accessor.
// Scalars ride in these slots and use the existing slotToScalar conversion.
//
// Bounds stay checked: an index out of range stops the program before the slot is
// read (list_bounds_or_fail).
int ir_list_boxed_elem(const char *list, const char *index) {
    LLVMTypeRef ptrty = LLVMPointerTypeInContext(g_ctx, 0);
    if (block_done()) return intern_value(LLVMConstNull(ptrty));

    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef listty = rt_list_header_type();
    LLVMValueRef hdr = resolve_value(list, "ptr");
    LLVMValueRef idx = resolve_value(index, "i32");

    LLVMValueRef len_ptr = LLVMBuildStructGEP2(
        g_builder, listty, hdr, RT_LIST_FIELD_LEN, "");
    LLVMValueRef len = LLVMBuildLoad2(g_builder, i32, len_ptr, "");
    tag_list_header(len, "i32");
    list_bounds_or_fail(idx, len);
    LLVMValueRef data_ptr = LLVMBuildStructGEP2(
        g_builder, listty, hdr, RT_LIST_FIELD_DATA, "");
    LLVMValueRef data = LLVMBuildLoad2(g_builder, ptrty, data_ptr, "");
    tag_list_header(data, "ptr");
    LLVMValueRef wide_idx = LLVMBuildSExt(g_builder, idx, i64, "");
    LLVMValueRef slot = LLVMBuildGEP2(g_builder, ptrty, data, &wide_idx, 1, "");
    LLVMValueRef boxed_val = LLVMBuildLoad2(g_builder, ptrty, slot, "");
    tag_list_element(boxed_val, "ptr");
    return intern_value(boxed_val);
}

#define BINOP(fn_name, builder_call)                                                   \
    int fn_name(const char *type, const char *lhs, const char *rhs) {                  \
        LLVMValueRef l = resolve_value(lhs, type);                                     \
        LLVMValueRef r = resolve_value(rhs, type);                                     \
        return intern_value(builder_call(g_builder, l, r, ""));                        \
    }

BINOP(ir_add, LLVMBuildAdd)
BINOP(ir_sub, LLVMBuildSub)
BINOP(ir_mul, LLVMBuildMul)

// `Int` wraps, so a plain add is the only honest default. These are for the adds
// the frontend has *proved* cannot wrap -- a range `for`'s latch, and an
// induction variable's update in the loop copy whose guard established it.
// `nsw` is what lets IndVarSimplify widen the variable to 64 bits, and a widened
// variable is one address instead of a sign extension per use, which is what the
// merging of stores on the two sides of a branch keys on.
BINOP(ir_add_nsw, LLVMBuildNSWAdd)
BINOP(ir_sub_nsw, LLVMBuildNSWSub)

// Debug-mode overflow checking, RFC 0560's model: check in debug, wrap in
// release. `Int` is signed 32-bit and wraps, decided by measurement in
// RESULTS-int-width.md; this makes the wrap a diagnostic rather than a silence.
//
// **Priced before it was built, and the recorded hope did not survive.**
// TODO said "a native llvm.sadd.with.overflow lowering should be cheaper than a
// sanitizer, and that is the thing to measure". Measured on this host it is
// **not cheaper**: the intrinsic form and clang's `-fsanitize=signed-integer-
// overflow` are within noise of each other, 5.4x-6.0x of plain wrapping
// arithmetic on both shapes RESULTS-int-width.md used. The cause is not the
// check -- it is that a branch out of the loop body per operation **defeats
// vectorization entirely**: the plain loops use 17 NEON registers and both
// checked forms use none. So this is a debug mode and can never be anything
// else, which is what the frontend's default-off flag encodes.
//
// The whole sequence lives here rather than being assembled by the frontend
// because it is four LLVM concepts -- an overflow intrinsic, an aggregate
// extract, a branch, and a fresh continuation block -- and every one of them is
// backend vocabulary. The frontend asks for a checked add and gets a value.
static int ir_checked_binop(const char *intrinsic, const char *type,
                            const char *lhs, const char *rhs,
                            const char *what, const char *file, int line) {
    if (block_done()) return intern_value(LLVMGetUndef(type_from_key(type)));

    LLVMTypeRef ity = type_from_key(type);
    if (LLVMGetTypeKind(ity) != LLVMIntegerTypeKind) {
        backend_fail("checked arithmetic on a non-integer type", type);
    }

    // The intrinsic is overloaded on the integer width, so its name carries the
    // type: llvm.sadd.with.overflow.i32. Built by name because the C API has no
    // typed constructor for an overloaded intrinsic.
    char name[64];
    snprintf(name, sizeof(name), "%s.i%u", intrinsic, LLVMGetIntTypeWidth(ity));

    LLVMTypeRef fields[2] = {ity, LLVMInt1TypeInContext(g_ctx)};
    LLVMTypeRef pair = LLVMStructTypeInContext(g_ctx, fields, 2, 0);
    LLVMTypeRef params[2] = {ity, ity};
    LLVMTypeRef fnty = LLVMFunctionType(pair, params, 2, 0);

    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (!fn) fn = LLVMAddFunction(g_module, name, fnty);

    LLVMValueRef args[2] = {resolve_value(lhs, type), resolve_value(rhs, type)};
    LLVMValueRef agg = LLVMBuildCall2(g_builder, fnty, fn, args, 2, "");
    LLVMValueRef value = LLVMBuildExtractValue(g_builder, agg, 0, "");
    LLVMValueRef flag = LLVMBuildExtractValue(g_builder, agg, 1, "");

    int trap = ir_get_label();
    int cont = ir_get_label();
    LLVMBuildCondBr(g_builder, flag, block_for(trap), block_for(cont));

    // The trap block ends in `unreachable`, so the continuation dominates every
    // later use of the value and no phi is needed -- the branch is the whole of
    // the control flow this adds.
    LLVMPositionBuilderAtEnd(g_builder, block_for(trap));
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef tparams[3] = {ptr, ptr, i32};
    LLVMTypeRef tfnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), tparams, 3, 0);
    LLVMValueRef trapfn = LLVMGetNamedFunction(g_module, "prismio_overflow_trap");
    if (!trapfn) trapfn = LLVMAddFunction(g_module, "prismio_overflow_trap", tfnty);
    LLVMValueRef targs[3] = {
        LLVMBuildGlobalStringPtr(g_builder, what ? what : "", ""),
        LLVMBuildGlobalStringPtr(g_builder, file ? file : "", ""),
        LLVMConstInt(i32, (unsigned long long)line, 0),
    };
    LLVMBuildCall2(g_builder, tfnty, trapfn, targs, 3, "");
    LLVMBuildUnreachable(g_builder);

    LLVMPositionBuilderAtEnd(g_builder, block_for(cont));
    return intern_value(value);
}

int ir_add_checked(const char *type, const char *lhs, const char *rhs,
                   const char *file, int line) {
    return ir_checked_binop("llvm.sadd.with.overflow", type, lhs, rhs, "+", file, line);
}

int ir_sub_checked(const char *type, const char *lhs, const char *rhs,
                   const char *file, int line) {
    return ir_checked_binop("llvm.ssub.with.overflow", type, lhs, rhs, "-", file, line);
}

int ir_mul_checked(const char *type, const char *lhs, const char *rhs,
                   const char *file, int line) {
    return ir_checked_binop("llvm.smul.with.overflow", type, lhs, rhs, "*", file, line);
}

// The unsigned family. Rust checks both signednesses and so does this: an
// unsigned wrap is the same class of silent defect, and `0 as U32 - 1` is the
// one a reader is most likely to write by accident.
int ir_uadd_checked(const char *type, const char *lhs, const char *rhs,
                    const char *file, int line) {
    return ir_checked_binop("llvm.uadd.with.overflow", type, lhs, rhs, "+", file, line);
}

int ir_usub_checked(const char *type, const char *lhs, const char *rhs,
                    const char *file, int line) {
    return ir_checked_binop("llvm.usub.with.overflow", type, lhs, rhs, "-", file, line);
}

int ir_umul_checked(const char *type, const char *lhs, const char *rhs,
                    const char *file, int line) {
    return ir_checked_binop("llvm.umul.with.overflow", type, lhs, rhs, "*", file, line);
}

// Whether this build checks arithmetic. Backend state rather than a parameter
// threaded through codegen, for the same reason the verify-mode allocator names
// are: it is one bit that every arithmetic site reads and none of them decides.
static int g_overflow_checks;

void ir_set_overflow_checks(int on) { g_overflow_checks = on ? 1 : 0; }
int ir_overflow_checks(void) { return g_overflow_checks; }
// The plain instructions, for a divisor already known to be neither zero nor, in a
// signed division of the smallest value, -1: LLVM leaves both undefined. A division
// the program wrote goes through ir_int_division, which makes sure of it.
BINOP(ir_sdiv, LLVMBuildSDiv)
BINOP(ir_udiv, LLVMBuildUDiv)
BINOP(ir_srem, LLVMBuildSRem)
BINOP(ir_urem, LLVMBuildURem)

// The failing arm of a division by zero: out of line, cold and never returning, so the
// checked path is one compare and a branch with nothing to join.
static void division_zero_check(LLVMValueRef divisor, const char *file, int line) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMValueRef nonzero = LLVMBuildICmp(g_builder, LLVMIntNE, divisor,
                                         LLVMConstNull(LLVMTypeOf(divisor)), "");
    int ok = ir_get_label();
    int fail = ir_get_label();
    LLVMBuildCondBr(g_builder, nonzero, block_for(ok), block_for(fail));
    LLVMPositionBuilderAtEnd(g_builder, block_for(fail));
    LLVMTypeRef params[2] = {ptr, i32};
    LLVMTypeRef fnty = LLVMFunctionType(LLVMVoidTypeInContext(g_ctx), params, 2, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "prismio_division_trap");
    if (!fn) {
        fn = LLVMAddFunction(g_module, "prismio_division_trap", fnty);
        const char *attrs[2] = {"noreturn", "cold"};
        for (int i = 0; i < 2; i++) {
            unsigned kind = LLVMGetEnumAttributeKindForName(attrs[i], strlen(attrs[i]));
            LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex,
                                    LLVMCreateEnumAttribute(g_ctx, kind, 0));
        }
    }
    LLVMValueRef args[2] = {
        LLVMBuildGlobalStringPtr(g_builder, file ? file : "", ""),
        LLVMConstInt(i32, (unsigned long long)line, 0),
    };
    LLVMBuildCall2(g_builder, fnty, fn, args, 2, "");
    LLVMBuildUnreachable(g_builder);
    LLVMPositionBuilderAtEnd(g_builder, block_for(ok));
}

// `a / b` and `a % b` as the language defines them. A zero divisor stops the program.
// The smallest value divided by -1 wraps to itself and leaves no remainder, so a
// divisor of -1 is swapped for 1 ahead of the instruction and the quotient negated
// instead: the remainder by 1 is already the 0 that is wanted. `check_zero` and
// `guard_min` are 0 where the frontend has proved the case cannot arise, and
// `trap_min` makes that quotient an overflow failure under --overflow-checks.
int ir_int_division(const char *type, const char *lhs, const char *rhs, int is_rem,
                    int is_unsigned, int check_zero, int guard_min, int trap_min,
                    const char *file, int line) {
    if (block_done()) return intern_value(LLVMGetUndef(type_from_key(type)));
    LLVMValueRef a = resolve_value(lhs, type);
    LLVMValueRef b = resolve_value(rhs, type);
    LLVMTypeRef ity = LLVMTypeOf(a);
    if (check_zero) division_zero_check(b, file, line);
    if (is_unsigned) {
        return intern_value(is_rem ? LLVMBuildURem(g_builder, a, b, "")
                                   : LLVMBuildUDiv(g_builder, a, b, ""));
    }
    if (!guard_min) {
        return intern_value(is_rem ? LLVMBuildSRem(g_builder, a, b, "")
                                   : LLVMBuildSDiv(g_builder, a, b, ""));
    }
    LLVMValueRef minus_one = LLVMBuildICmp(g_builder, LLVMIntEQ, b,
                                           LLVMConstAllOnes(ity), "");
    if (trap_min && !is_rem) {
        // The one quotient that does not fit, found by the checked negation of it.
        int minus = ir_get_label();
        int join = ir_get_label();
        LLVMBuildCondBr(g_builder, minus_one, block_for(minus), block_for(join));
        LLVMPositionBuilderAtEnd(g_builder, block_for(minus));
        ir_checked_binop("llvm.ssub.with.overflow", type, "0", lhs, "/", file, line);
        LLVMBuildBr(g_builder, block_for(join));
        LLVMPositionBuilderAtEnd(g_builder, block_for(join));
    }
    LLVMValueRef safe = LLVMBuildSelect(g_builder, minus_one,
                                        LLVMConstInt(ity, 1, 0), b, "");
    if (is_rem) return intern_value(LLVMBuildSRem(g_builder, a, safe, ""));
    LLVMValueRef quotient = LLVMBuildSDiv(g_builder, a, safe, "");
    LLVMValueRef negated = LLVMBuildSub(g_builder, LLVMConstNull(ity), a, "");
    return intern_value(LLVMBuildSelect(g_builder, minus_one, negated, quotient, ""));
}

// A shift amount as the language defines it: modulo the width of the shifted value, so
// that a negative amount counts from the width down and no shift is by the width or more,
// which LLVM leaves undefined. The amount is an integer of its own type and is reduced
// before it is resized, except where the width is a power of two and the low bits are the
// same either way. AArch64 and x86-64 mask a 32 or 64 bit shift themselves, so for those
// the `and` folds into the instruction.
int ir_shift_amount(const char *amount, const char *amount_type, int amount_unsigned,
                    const char *type) {
    if (block_done()) return intern_value(LLVMGetUndef(type_from_key(type)));
    LLVMTypeRef ity = type_from_key(type);
    LLVMValueRef n = resolve_value(amount, amount_type);
    unsigned width = LLVMGetIntTypeWidth(ity);
    unsigned from = LLVMGetIntTypeWidth(LLVMTypeOf(n));
    if ((width & (width - 1u)) == 0) {
        if (from < width) {
            n = amount_unsigned ? LLVMBuildZExt(g_builder, n, ity, "")
                                : LLVMBuildSExt(g_builder, n, ity, "");
        } else if (from > width) {
            n = LLVMBuildTrunc(g_builder, n, ity, "");
        }
        return intern_value(LLVMBuildAnd(g_builder, n,
                                         LLVMConstInt(ity, width - 1u, 0), ""));
    }
    if (from < 32) {
        LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
        n = amount_unsigned ? LLVMBuildZExt(g_builder, n, i32, "")
                            : LLVMBuildSExt(g_builder, n, i32, "");
        from = 32;
    }
    LLVMValueRef modulus = LLVMConstInt(LLVMTypeOf(n), width, 0);
    LLVMValueRef rest;
    if (amount_unsigned) {
        rest = LLVMBuildURem(g_builder, n, modulus, "");
    } else {
        rest = LLVMBuildSRem(g_builder, n, modulus, "");
        LLVMValueRef below = LLVMBuildICmp(g_builder, LLVMIntSLT, rest,
                                           LLVMConstNull(LLVMTypeOf(n)), "");
        LLVMValueRef lifted = LLVMBuildAdd(g_builder, rest, modulus, "");
        rest = LLVMBuildSelect(g_builder, below, lifted, rest, "");
    }
    if (from < width) rest = LLVMBuildZExt(g_builder, rest, ity, "");
    else if (from > width) rest = LLVMBuildTrunc(g_builder, rest, ity, "");
    return intern_value(rest);
}

// `contract` on a float add, subtract or multiply -- (1 << 5) is
// LLVMFastMathAllowContract, spelled as a number because the fallback header
// has no LLVMFastMathFlags.
//
// **Only on an instruction.** Two constant operands fold, and the builder hands
// back a ConstantFP; LLVMSetFastMathFlags casts its argument to Instruction
// unchecked. LLVM 22 wrote the bit into the uniqued constant and nothing
// noticed. LLVM 23 faults, on `0.0 - 2.5` in test_33 and `0.0 - 100.0` in
// g4_ecs_world. A folded constant has no flags to carry, so skipping it
// changes no IR.
static void set_fp_contract(LLVMValueRef v) {
    if (LLVMIsAInstruction(v)) LLVMSetFastMathFlags(v, (1 << 5));
}

// `reassoc` on the float add or subtract that updates a loop reduction
// (src/ir/reductions.psm), which is the one flag the vectorizer needs to split the
// sum into SIMD lanes. (1 << 0) is LLVMFastMathAllowReassoc; `nsz`, `nnan` and
// `ninf` are not needed, so a NaN, an infinity and a signed zero are untouched.
//
// Reaches an `llvm.fmuladd` call too: `fuse_multiply` turns `sum + a * b` into one,
// and a dot product is the case that matters. A folded constant has no flags to carry
// (see set_fp_contract), and only an add, a subtract or that fused call is marked, so
// a caller cannot put the flag on anything else.
void ir_fp_mark_reassoc(const char *value) {
    if (block_done()) return;
    LLVMValueRef v = resolve_value(value, NULL);
    if (!LLVMIsAInstruction(v)) return;
    LLVMOpcode op = LLVMGetInstructionOpcode(v);
    if (op != LLVMFAdd && op != LLVMFSub && op != LLVMCall) return;
    LLVMSetFastMathFlags(v, LLVMGetFastMathFlags(v) | (1 << 0));
}

// A multiply that is a *direct operand* of an add or subtract -- the source
// expression `a * b + c` -- becomes one `llvm.fmuladd`, decided here as clang's
// front end decides it, and not left to the backend's fusion.
//
// **Why the decision is made at emission.** The multiply in `x * x + y * y` and
// the one in `x * x - y * y` are the same value, and by the time instruction
// selection sees them LLVM has merged the two into one `fmul` with two users.
// A multiply with two users is not fused into either add, so the loop kept a
// standalone `fmul` plus a separate `fadd`/`fsub` where C++ has one `fmadd` and
// one `fnmsub` -- a longer dependency chain in a Mandelbrot iteration (12% on
// the suite's mandelbrot). Fusing at emission leaves nothing to merge: each
// expression owns its multiply, which is what clang's tree-shaped emission does.
//
// Only a multiply nothing has used yet -- the add being built is its first user --
// so a value an expression already shares is not recomputed, and only one carrying
// `contract`, which is the licence for the fusion. The left operand's multiply is preferred, then the right's, which is
// clang's order and therefore gives clang's rounding for the same expression.
static LLVMValueRef single_use_contracted_fmul(LLVMValueRef v) {
    if (!LLVMIsAInstruction(v) || LLVMGetInstructionOpcode(v) != LLVMFMul) return NULL;
    if (!(LLVMGetFastMathFlags(v) & (1 << 5))) return NULL;
    if (LLVMGetFirstUse(v)) return NULL;
    return v;
}

static LLVMValueRef build_fmuladd(LLVMValueRef a, LLVMValueRef b, LLVMValueRef c) {
    LLVMTypeRef ty = LLVMTypeOf(a);
    const char *name = LLVMGetTypeKind(ty) == LLVMDoubleTypeKind ? "llvm.fmuladd.f64"
                     : LLVMGetTypeKind(ty) == LLVMFloatTypeKind ? "llvm.fmuladd.f32" : NULL;
    if (!name) return NULL;
    LLVMTypeRef params[3] = {ty, ty, ty};
    LLVMTypeRef fnty = LLVMFunctionType(ty, params, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (!fn) fn = LLVMAddFunction(g_module, name, fnty);
    LLVMValueRef args[3] = {a, b, c};
    return LLVMBuildCall2(g_builder, fnty, fn, args, 3, "");
}

static LLVMValueRef fuse_multiply(LLVMValueRef l, LLVMValueRef r, int subtract) {
    LLVMValueRef m = single_use_contracted_fmul(l);
    if (m) {
        LLVMValueRef c = subtract ? LLVMBuildFNeg(g_builder, r, "") : r;
        return build_fmuladd(LLVMGetOperand(m, 0), LLVMGetOperand(m, 1), c);
    }
    m = single_use_contracted_fmul(r);
    if (m) {
        LLVMValueRef a = LLVMGetOperand(m, 0);
        if (subtract) a = LLVMBuildFNeg(g_builder, a, "");
        return build_fmuladd(a, LLVMGetOperand(m, 1), l);
    }
    return NULL;
}

int ir_fadd(const char *type, const char *lhs, const char *rhs) {
    if (block_done()) return 0;
    LLVMValueRef l = resolve_value(lhs, type), r = resolve_value(rhs, type);
    LLVMValueRef fused = fuse_multiply(l, r, 0);
    if (fused) return intern_value(fused);
    LLVMValueRef v = LLVMBuildFAdd(g_builder, l, r, "");
    set_fp_contract(v);
    return intern_value(v);
}
int ir_fsub(const char *type, const char *lhs, const char *rhs) {
    if (block_done()) return 0;
    LLVMValueRef l = resolve_value(lhs, type), r = resolve_value(rhs, type);
    LLVMValueRef fused = fuse_multiply(l, r, 1);
    if (fused) return intern_value(fused);
    LLVMValueRef v = LLVMBuildFSub(g_builder, l, r, "");
    set_fp_contract(v);
    return intern_value(v);
}
int ir_fmul(const char *type, const char *lhs, const char *rhs) {
    if (block_done()) return 0;
    LLVMValueRef v = LLVMBuildFMul(g_builder, resolve_value(lhs, type), resolve_value(rhs, type), "");
    set_fp_contract(v);
    return intern_value(v);
}
BINOP(ir_fdiv, LLVMBuildFDiv)
// C's fmod: the result takes the dividend's sign. LLVM lowers it to a libm call
// on every target this backend knows, which is also what clang emits for fmod.
BINOP(ir_frem, LLVMBuildFRem)
BINOP(ir_and, LLVMBuildAnd)
BINOP(ir_or, LLVMBuildOr)
BINOP(ir_xor, LLVMBuildXor)
BINOP(ir_shl, LLVMBuildShl)
BINOP(ir_lshr, LLVMBuildLShr)
BINOP(ir_ashr, LLVMBuildAShr)

int ir_neg(const char *type, const char *value) {
    return intern_value(LLVMBuildNeg(g_builder, resolve_value(value, type), ""));
}

int ir_fneg(const char *type, const char *value) {
    return intern_value(LLVMBuildFNeg(g_builder, resolve_value(value, type), ""));
}

int ir_not(const char *type, const char *value) {
    return intern_value(LLVMBuildNot(g_builder, resolve_value(value, type), ""));
}

#define ICMP(fn_name, pred)                                                            \
    int fn_name(const char *type, const char *lhs, const char *rhs) {                  \
        LLVMValueRef l = resolve_value(lhs, type);                                     \
        LLVMValueRef r = resolve_value(rhs, type);                                     \
        return intern_value(LLVMBuildICmp(g_builder, pred, l, r, ""));                 \
    }

ICMP(ir_icmp_eq, LLVMIntEQ)
ICMP(ir_icmp_ne, LLVMIntNE)
ICMP(ir_icmp_slt, LLVMIntSLT)
ICMP(ir_icmp_sle, LLVMIntSLE)
ICMP(ir_icmp_sgt, LLVMIntSGT)
ICMP(ir_icmp_sge, LLVMIntSGE)
ICMP(ir_icmp_ult, LLVMIntULT)
ICMP(ir_icmp_ule, LLVMIntULE)
ICMP(ir_icmp_ugt, LLVMIntUGT)
ICMP(ir_icmp_uge, LLVMIntUGE)

#define FCMP(fn_name, pred)                                                            \
    int fn_name(const char *type, const char *lhs, const char *rhs) {                  \
        LLVMValueRef l = resolve_value(lhs, type);                                     \
        LLVMValueRef r = resolve_value(rhs, type);                                     \
        return intern_value(LLVMBuildFCmp(g_builder, pred, l, r, ""));                 \
    }

FCMP(ir_fcmp_oeq, LLVMRealOEQ)
FCMP(ir_fcmp_one, LLVMRealONE)
// `!=` on Float. *Unordered* not-equal, so a NaN operand answers true: `x != x`
// is the NaN test in C, Rust and Java alike, and `one` answered false for it.
// ir_fcmp_one stays because the pinned seed still calls it.
FCMP(ir_fcmp_une, LLVMRealUNE)
FCMP(ir_fcmp_olt, LLVMRealOLT)
FCMP(ir_fcmp_ole, LLVMRealOLE)
FCMP(ir_fcmp_ogt, LLVMRealOGT)
FCMP(ir_fcmp_oge, LLVMRealOGE)

int ir_zext(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildZExt(g_builder, resolve_value(value, from_type),
                                      type_from_key(to_type), ""));
}

int ir_sext(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildSExt(g_builder, resolve_value(value, from_type),
                                      type_from_key(to_type), ""));
}

int ir_trunc(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildTrunc(g_builder, resolve_value(value, from_type),
                                       type_from_key(to_type), ""));
}

// REQUIREMENTS 20. A `List<T>` stores pointer-sized slots, so a scalar element
// rides in one rather than being boxed. Boxing would cost an allocation per
// element *and* give the container something to own, which is the opposite of
// what a scalar element is: nothing allocates, so there is no site and nothing
// to release.
int ir_int_to_ptr(const char *from_type, const char *value) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    return intern_value(LLVMBuildIntToPtr(g_builder, resolve_value(value, from_type),
                                          ptr, ""));
}

int ir_ptr_to_int(const char *value, const char *to_type) {
    return intern_value(LLVMBuildPtrToInt(g_builder, resolve_value(value, "ptr"),
                                          type_from_key(to_type), ""));
}

// The float half of the same round trip: a double is 64 bits of payload, not a
// number to convert, so this reinterprets rather than rounding.
int ir_bitcast(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildBitCast(g_builder, resolve_value(value, from_type),
                                         type_from_key(to_type), ""));
}

// Integer <-> floating point. Needed by `as`; the signed and unsigned forms are
// distinct instructions, so the frontend picks based on the source/target type.
int ir_sitofp(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildSIToFP(g_builder, resolve_value(value, from_type),
                                        type_from_key(to_type), ""));
}

int ir_uitofp(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildUIToFP(g_builder, resolve_value(value, from_type),
                                        type_from_key(to_type), ""));
}

int ir_fptosi(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildFPToSI(g_builder, resolve_value(value, from_type),
                                        type_from_key(to_type), ""));
}

int ir_fptoui(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildFPToUI(g_builder, resolve_value(value, from_type),
                                        type_from_key(to_type), ""));
}

// Between float widths. The caller picks the direction by size (src/ir/numeric.psm);
// `half` and `bfloat` are the same size, so it goes through `float` for those.
int ir_fpext(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildFPExt(g_builder, resolve_value(value, from_type),
                                       type_from_key(to_type), ""));
}

int ir_fptrunc(const char *from_type, const char *value, const char *to_type) {
    return intern_value(LLVMBuildFPTrunc(g_builder, resolve_value(value, from_type),
                                         type_from_key(to_type), ""));
}

void ir_call_begin(void) {
    if (g_call_depth >= MAX_CALL_DEPTH) backend_fail("call nesting too deep", NULL);
    g_calls[g_call_depth].count = 0;
    g_calls[g_call_depth].temp_count = 0;
    g_call_depth++;
}

// A String argument crossing into C, as a `char*` the callee can read to a NUL.
//
// **The one place a view has to be copied.** The other two storage classes
// already end in a terminator -- an owned block carries one and an inline pair
// gets one written into the scratch -- but a view ends where its length says,
// inside a buffer that continues, so handing its pointer to a C function would
// read past it.
//
// Behind a branch so the common path pays nothing: two of the three classes
// reach the callee with the pointer they already had.
//
// **The copy is a stack slot, not a heap block, wherever it fits.** Measured on
// this compiler compiling itself: 73,735 views cross into C per build, 1.3 MB of
// copying, and the average is 17.6 bytes -- 52.7% are 16 bytes or shorter, 99.4%
// are 32 or shorter, and 0.2% exceed 64. Every one of those was a `malloc`, a
// `memcpy` and a `free`. Nearly all of them are AST names on their way into the
// symbol table, which are views into the source buffer by construction.
//
// The scratch is safe because **no callee may retain this pointer**: the heap
// path frees its copy the moment the call returns, so anything that held on to
// one was already broken. `alias` externs, the ones that do hand a pointer back,
// never reach here -- they take the punned-slot path in expr.psm instead.
// Set by --freestanding (ir_set_freestanding, below). Declared here because the C
// string conversion has no heap to fall back on in that mode.
static int g_freestanding;

static LLVMValueRef str_cstr_for_call(LLVMValueRef pair, LLVMValueRef *owned_out) {
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef bytes = str_data_ptr(pair);
    LLVMValueRef word = LLVMBuildExtractValue(g_builder, pair, 1, "");
    LLVMValueRef is_view = LLVMBuildAnd(
        g_builder,
        LLVMBuildICmp(g_builder, LLVMIntNE,
            LLVMBuildAnd(g_builder, word, LLVMConstInt(i64, PRISMIO_STR_VIEW_TAG, 0), ""),
            LLVMConstInt(i64, 0, 0), ""),
        LLVMBuildICmp(g_builder, LLVMIntEQ,
            LLVMBuildAnd(g_builder, word, LLVMConstInt(i64, PRISMIO_STR_INLINE_TAG, 0), ""),
            LLVMConstInt(i64, 0, 0), ""), "");

    LLVMBasicBlockRef view = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cstr");
    LLVMBasicBlockRef onstack = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cstrbuf");
    LLVMBasicBlockRef onheap = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cstrheap");
    LLVMBasicBlockRef join = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cstrdone");
    LLVMBasicBlockRef from = LLVMGetInsertBlock(g_builder);
    LLVMBuildCondBr(g_builder, is_view, view, join);

    LLVMPositionBuilderAtEnd(g_builder, view);
    LLVMValueRef n = LLVMBuildTrunc(
        g_builder, LLVMBuildAnd(g_builder, word, LLVMConstInt(i64, 0x7FFFFFFFULL, 0), ""),
        i32, "");
    // `<` and not `<=`: index `n` has to hold the terminator.
    LLVMValueRef fits = LLVMBuildICmp(g_builder, LLVMIntULT, n,
        LLVMConstInt(i32, PRISMIO_CSTR_SCRATCH, 0), "");
    LLVMBuildCondBr(g_builder, fits, onstack, onheap);

    LLVMPositionBuilderAtEnd(g_builder, onstack);
    LLVMValueRef slot = str_cstr_scratch_slot();
    LLVMBuildMemCpy(g_builder, slot, 1, bytes, 1,
                    LLVMBuildZExt(g_builder, n, i64, ""));
    LLVMValueRef idx[1] = {n};
    LLVMBuildStore(g_builder, LLVMConstInt(i8, 0, 0),
                   LLVMBuildGEP2(g_builder, i8, slot, idx, 1, ""));
    LLVMBasicBlockRef from_stack = LLVMGetInsertBlock(g_builder);
    LLVMBuildBr(g_builder, join);

    LLVMPositionBuilderAtEnd(g_builder, onheap);
    if (g_freestanding) {
        // A view too long for the scratch buffer would need a heap block, and a
        // freestanding program has none. The only strings it can have are literals,
        // which take the first branch above (they are terminated already), so this
        // block cannot run -- and naming `str_clone_n` and `rt_free` here made an
        // unoptimised or `-g` build fail to link for a path it never takes.
        LLVMBuildUnreachable(g_builder);
        LLVMPositionBuilderAtEnd(g_builder, join);
        LLVMBasicBlockRef two[2] = {from_stack, from};
        LLVMValueRef bare = LLVMBuildPhi(g_builder, ptr, "");
        LLVMValueRef values[2] = {slot, bytes};
        LLVMAddIncoming(bare, values, two, 2);
        *owned_out = NULL;
        return bare;
    }
    LLVMTypeRef cargs[2] = {ptr, i32};
    LLVMTypeRef cty = LLVMFunctionType(ptr, cargs, 2, 0);
    LLVMValueRef cfn = LLVMGetNamedFunction(g_module, "str_clone_n");
    if (!cfn) cfn = LLVMAddFunction(g_module, "str_clone_n", cty);
    LLVMValueRef call_args[2] = {bytes, n};
    LLVMValueRef made = LLVMBuildCall2(g_builder, cty, cfn, call_args, 2, "");
    LLVMBasicBlockRef from_heap = LLVMGetInsertBlock(g_builder);
    LLVMBuildBr(g_builder, join);

    LLVMPositionBuilderAtEnd(g_builder, join);
    LLVMBasicBlockRef ab[3] = {from_stack, from_heap, from};

    LLVMValueRef arg = LLVMBuildPhi(g_builder, ptr, "");
    LLVMValueRef av[3] = {slot, made, bytes};
    LLVMAddIncoming(arg, av, ab, 3);

    // Only the heap path leaves something to release.
    LLVMValueRef owned = LLVMBuildPhi(g_builder, ptr, "");
    LLVMValueRef ov[3] = {LLVMConstNull(ptr), made, LLVMConstNull(ptr)};
    LLVMAddIncoming(owned, ov, ab, 3);
    *owned_out = owned;
    return arg;
}

void ir_call_arg_cstr(const char *arg_value, int is_borrow) {
    if (g_call_depth <= 0) backend_fail("call argument outside a call", arg_value);
    CallFrame *f = &g_calls[g_call_depth - 1];
    if (f->count >= MAX_CALL_ARGS) backend_fail("too many call arguments", NULL);
    LLVMValueRef pair = resolve_value(arg_value, "struct:prismio.str");
    if (!is_prismio_str(pair)) {
        // A folded literal pair, which is always the long form and already
        // terminated.
        f->borrow[f->count] = is_borrow;
        f->args[f->count++] = coerce_for(resolve_value(arg_value, "ptr"), "ptr");
        return;
    }
    LLVMValueRef owned = NULL;
    LLVMValueRef arg = str_cstr_for_call(pair, &owned);
    if (owned) f->temps[f->temp_count++] = owned;
    f->borrow[f->count] = is_borrow;
    f->args[f->count++] = arg;
}

void ir_call_arg(const char *arg_type, const char *arg_value) {
    if (g_call_depth <= 0) backend_fail("call argument outside a call", arg_value);
    CallFrame *f = &g_calls[g_call_depth - 1];
    if (f->count >= MAX_CALL_ARGS) backend_fail("too many call arguments", NULL);
    f->borrow[f->count] = 0;
    f->args[f->count++] = coerce_for(resolve_value(arg_value, arg_type), arg_type);
}

// The same, for an argument whose `extern fn` declares it `borrow`.
//
// **This is the contract being spent rather than merely checked.** Without it,
// LLVM has to assume a foreign call writes through every pointer it is handed,
// so the materialisation of a short String cannot be lifted out of a loop that
// calls one -- `strIndexOfFrom` calls `str_find_byte_pair` per candidate, and
// `string_search` measured 0.90x because those stores stayed in the loop.
// `borrow` already says the callee only reads, and every one of the sixteen
// `String borrow` parameters in std is a path or a text the runtime reads.
void ir_call_arg_borrow(const char *arg_type, const char *arg_value) {
    if (g_call_depth <= 0) backend_fail("call argument outside a call", arg_value);
    CallFrame *f = &g_calls[g_call_depth - 1];
    if (f->count >= MAX_CALL_ARGS) backend_fail("too many call arguments", NULL);
    f->borrow[f->count] = 1;
    f->args[f->count++] = coerce_for(resolve_value(arg_value, arg_type), arg_type);
}

// `readonly nocapture` on the borrowed arguments of one call. Pointers only:
// LLVM rejects both attributes on anything else, and a `borrow` on a scalar says
// nothing an optimiser did not already know.
// The NUL-terminated copies this call made for its view arguments, released now
// that the callee has returned. `borrow` says the callee kept nothing, and no
// other contract reaches here with a view -- one being consumed or aliased was
// materialised into an owned string before it ever became an argument.
static void release_call_temps(const CallFrame *f) {
    if (f->temp_count <= 0) return;
    LLVMTypeRef voidty = LLVMVoidTypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    // Through `g_free_fn`, not a literal `rt_free`. A `--verify` build compiles
    // the runtime with PRISMIO_AIF_VERIFY, where `rt_free` is a macro and no such
    // symbol exists -- naming it directly linked cleanly in a release build and
    // failed with "Undefined symbols: _rt_free" under `--verify`. The seam is
    // there so that both halves of a pairing swap together, and this is a
    // release like any other: the ledger must see it.
    LLVMTypeRef fty = LLVMFunctionType(voidty, &ptr, 1, 0);
    LLVMValueRef fn = get_or_declare_free_fn(g_free_fn, fty);
    for (int i = 0; i < f->temp_count; i++) {
        LLVMValueRef args[1] = {f->temps[i]};
        LLVMBuildCall2(g_builder, fty, fn, args, 1, "");
    }
}

// A call whose result is a large array by value: a frame slot for the elements,
// pushed in front of the arguments as the callee's hidden `sret` parameter. The
// slot's address is the call's value, which ir_array_from_value reads back.
static LLVMValueRef prepend_sret_slot(CallFrame *f, LLVMTypeRef arr) {
    if (f->count >= MAX_CALL_ARGS) backend_fail("too many call arguments", "array return");
    for (int i = f->count; i > 0; i--) {
        f->args[i] = f->args[i - 1];
        f->borrow[i] = f->borrow[i - 1];
    }
    LLVMValueRef slot = array_slot(arr);
    f->args[0] = slot;
    f->borrow[0] = 0;
    f->count++;
    return slot;
}

static void mark_sret_call(LLVMValueRef call, LLVMTypeRef arr) {
    unsigned sret = LLVMGetEnumAttributeKindForName("sret", 4);
    if (sret) LLVMAddCallSiteAttribute(call, 1u, LLVMCreateTypeAttribute(g_ctx, sret, arr));
}

static void apply_borrow_attrs(LLVMValueRef call, const CallFrame *f) {
    unsigned ro = LLVMGetEnumAttributeKindForName("readonly", 8);
    unsigned nc = LLVMGetEnumAttributeKindForName("nocapture", 9);
    if (!ro && !nc) return;
    for (int i = 0; i < f->count; i++) {
        if (!f->borrow[i]) continue;
        if (LLVMGetTypeKind(LLVMTypeOf(f->args[i])) != LLVMPointerTypeKind) continue;
        if (ro) {
            LLVMAddCallSiteAttribute(call, (unsigned)(i + 1),
                                     LLVMCreateEnumAttribute(g_ctx, ro, 0));
        }
        if (nc) {
            LLVMAddCallSiteAttribute(call, (unsigned)(i + 1),
                                     LLVMCreateEnumAttribute(g_ctx, nc, 0));
        }
    }
}

// Whether the arguments pushed for a call, and the return type it expects, are the declared
// function's own. A variadic declaration is matched on its fixed parameters only.
static int call_matches_signature(LLVMTypeRef fnty, CallFrame *f, const char *ret_type, int is_void) {
    unsigned declared = LLVMCountParamTypes(fnty);
    if (LLVMIsFunctionVarArg(fnty) ? (unsigned)f->count < declared : declared != (unsigned)f->count) return 0;
    LLVMTypeRef params[MAX_CALL_ARGS];
    LLVMGetParamTypes(fnty, params);
    for (unsigned i = 0; i < declared; i++) {
        if (params[i] != LLVMTypeOf(f->args[i])) return 0;
    }
    LLVMTypeRef ret = LLVMGetReturnType(fnty);
    if (is_void) return LLVMGetTypeKind(ret) == LLVMVoidTypeKind;
    return ret == type_from_key(ret_type);
}

int ir_call_end(const char *ret_type, const char *func_name) {
    if (g_call_depth <= 0) backend_fail("call end without begin", func_name);
    CallFrame *f = &g_calls[--g_call_depth];

    int is_void = (!ret_type || !*ret_type || strcmp(ret_type, "void") == 0);

    LLVMTypeRef sret_ty = NULL;
    LLVMValueRef sret_slot = NULL;
    if (!is_void && array_return_via_pointer(ret_type, &sret_ty)) {
        sret_slot = prepend_sret_slot(f, sret_ty);
        is_void = 1;
    }

    LLVMValueRef fn = LLVMGetNamedFunction(g_module, func_name);
    if (!fn) {
        // Forward reference. Functions are emitted in a second pass, so a call
        // can precede its definition, and generate_module deliberately skips
        // the `declare` for any function the module also defines -- that is the
        // forward-declaration idiom the compiler's own sources rely on
        // (parser.psm, sema.psm and ir.psm all `extern fn` something they then
        // define). The text backend never noticed because it wrote the call as
        // text and left resolution to the assembler.
        //
        // Synthesise the declaration from the call site. The frontend has
        // already type-checked the call, so the argument types are the
        // definition's parameter types, and materialize_function() reuses this
        // same LLVMValueRef when the definition is finally built.
        LLVMTypeRef param_types[MAX_CALL_ARGS];
        for (int i = 0; i < f->count; i++) param_types[i] = LLVMTypeOf(f->args[i]);
        LLVMTypeRef rty = is_void ? LLVMVoidTypeInContext(g_ctx) : type_from_key(ret_type);
        LLVMTypeRef synth = LLVMFunctionType(rty, param_types, (unsigned)f->count, 0);
        fn = LLVMAddFunction(g_module, func_name, synth);
    }

    LLVMTypeRef fnty = LLVMGlobalGetValueType(fn);
    // An overloaded `extern fn` is one C symbol called at more than one signature: the module
    // declares it once, at the first, and a call at another has to say its own type. Pointers
    // are opaque, so a call may carry any function type for a callee that has no body here;
    // a function the module defines is held to its definition.
    if (LLVMCountBasicBlocks(fn) == 0 && !call_matches_signature(fnty, f, ret_type, is_void)) {
        LLVMTypeRef param_types[MAX_CALL_ARGS];
        for (int i = 0; i < f->count; i++) param_types[i] = LLVMTypeOf(f->args[i]);
        LLVMTypeRef rty = is_void ? LLVMVoidTypeInContext(g_ctx) : type_from_key(ret_type);
        fnty = LLVMFunctionType(rty, param_types, (unsigned)f->count, 0);
    }
    LLVMValueRef call = LLVMBuildCall2(g_builder, fnty, fn, f->args, (unsigned)f->count, "");
    apply_borrow_attrs(call, f);
    if (sret_slot) mark_sret_call(call, sret_ty);
    release_call_temps(f);

    if (sret_slot) return intern_value(sret_slot);
    return is_void ? -1 : intern_value(call);
}

// An indirect call at an arbitrary signature: dispatch through a trait object's
// vtable.
//
// `ir_call_indirect_ptr` above handles exactly one shape, `fn(ptr) -> void`,
// because the collector's visitor was the only indirect call the compiler made.
// A trait method has whatever signature it was declared with, so the function
// type is built from the arguments already pushed by `ir_call_arg` and the
// return type the frontend resolved -- the same two sources `ir_call_end` uses
// when it has to synthesise a declaration.
//
// There is no forward-reference case here. The callee is a value loaded from a
// vtable at run time, not a name that might be defined later in the module.
int ir_call_end_indirect(const char *ret_type, const char *fn_value) {
    if (g_call_depth <= 0) backend_fail("call end without begin", fn_value);
    CallFrame *f = &g_calls[--g_call_depth];

    int is_void = (!ret_type || !*ret_type || strcmp(ret_type, "void") == 0);

    LLVMTypeRef sret_ty = NULL;
    LLVMValueRef sret_slot = NULL;
    if (!is_void && array_return_via_pointer(ret_type, &sret_ty)) {
        sret_slot = prepend_sret_slot(f, sret_ty);
        is_void = 1;
    }

    LLVMTypeRef param_types[MAX_CALL_ARGS];
    for (int i = 0; i < f->count; i++) param_types[i] = LLVMTypeOf(f->args[i]);
    LLVMTypeRef rty = is_void ? LLVMVoidTypeInContext(g_ctx) : type_from_key(ret_type);
    LLVMTypeRef fn_ty = LLVMFunctionType(rty, param_types, (unsigned)f->count, 0);

    LLVMValueRef callee = resolve_value(fn_value, "ptr");
    LLVMValueRef call = LLVMBuildCall2(g_builder, fn_ty, callee, f->args,
                                       (unsigned)f->count, "");
    if (sret_slot) {
        mark_sret_call(call, sret_ty);
        return intern_value(sret_slot);
    }
    return is_void ? -1 : intern_value(call);
}

// A call to inline assembly, taking the arguments pushed with ir_call_arg. It is
// marked as having side effects, so it is never deleted or moved across another
// one; `constraints` is LLVM's constraint string and carries `~{memory}` where
// the assembly touches memory the compiler cannot see.
int ir_asm_call(const char *ret_type, const char *template_text, const char *constraints) {
    if (g_call_depth <= 0) backend_fail("asm call without begin", template_text);
    CallFrame *f = &g_calls[--g_call_depth];
    int is_void = (!ret_type || !*ret_type || strcmp(ret_type, "void") == 0);
    LLVMTypeRef param_types[MAX_CALL_ARGS];
    for (int i = 0; i < f->count; i++) param_types[i] = LLVMTypeOf(f->args[i]);
    LLVMTypeRef rty = is_void ? LLVMVoidTypeInContext(g_ctx) : type_from_key(ret_type);
    LLVMTypeRef fnty = LLVMFunctionType(rty, param_types, (unsigned)f->count, 0);
    LLVMValueRef text = LLVMGetInlineAsm(fnty, template_text, strlen(template_text),
                                         constraints, strlen(constraints), 1, 0,
                                         LLVMInlineAsmDialectATT, 0);
    LLVMValueRef call = LLVMBuildCall2(g_builder, fnty, text, f->args,
                                       (unsigned)f->count, "");
    release_call_temps(f);
    return is_void ? -1 : intern_value(call);
}

// A vtable: one constant array of function addresses per (trait, implementing
// type) pair, in the trait's declaration order.
//
// Built incrementally for the same reason a call is: the entries arrive one at a
// time from a walk on the Prismio side, and passing an array across the seam
// would mean marshalling one.
//
// **Emitted after every function has been generated**, so `LLVMGetNamedFunction`
// always finds its target. A vtable entry cannot synthesise a forward
// declaration the way `ir_call_end` does, because a bare function address
// carries no argument types to reconstruct a signature from.
#define MAX_VTABLE_ENTRIES 256
static LLVMValueRef g_vtable[MAX_VTABLE_ENTRIES];
static int g_vtable_count = 0;

// Declared before the functions that reference it, defined after them.
//
// A vtable is referenced while a function body is being built and its entries
// are only knowable once every function exists, so the global has to be created
// empty and filled later. The length is knowable up front -- it is the trait's
// method count -- which is what lets the declaration carry the final type and
// the definition merely supply the initialiser.
void ir_vtable_declare(const char *name, int count) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef arr = LLVMArrayType2(ptr, (uint64_t)count);
    if (!LLVMGetNamedGlobal(g_module, name)) LLVMAddGlobal(g_module, arr, name);
}

void ir_vtable_begin(void) {
    g_vtable_count = 0;
}

void ir_vtable_entry(const char *fn_name) {
    if (g_vtable_count >= MAX_VTABLE_ENTRIES) backend_fail("vtable too large", fn_name);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, fn_name);
    if (!fn) backend_fail("vtable entry names an unknown function", fn_name);
    g_vtable[g_vtable_count++] = fn;
}

// Constant and private: the table never changes, and nothing outside this module
// names it. Both are what let the linker place it in read-only data.
void ir_vtable_end(const char *name) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef arr = LLVMArrayType2(ptr, (uint64_t)g_vtable_count);
    LLVMValueRef init = LLVMConstArray2(ptr, g_vtable, (uint64_t)g_vtable_count);

    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) g = LLVMAddGlobal(g_module, arr, name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, 1);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    g_vtable_count = 0;
}

// The address of a vtable, as a value. The second half of a trait object.
// The address of a function, as a pointer value: `functionAddress("handler")` in std.sys.raw.
//
// The function may not exist yet. Bodies are emitted in a second pass, and a call can
// precede its definition because the backend synthesises the declaration from the call's
// arguments; an address has no arguments to build a type from, and a guessed type would
// disagree with the definition that reuses the value. So a name not yet seen gets a stand-in
// global, `__fnaddr.<name>`, which is replaced by the function itself when the module is
// finished (resolve_function_addresses).
typedef struct { char *name; LLVMValueRef stand_in; } FunctionAddress;
static FunctionAddress *g_function_addresses;
static int g_function_address_count;
static int g_function_address_capacity;

static LLVMValueRef function_or_stand_in(const char *name) {
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, name);
    if (fn) return fn;
    for (int i = 0; i < g_function_address_count; i++) {
        if (strcmp(g_function_addresses[i].name, name) == 0) return g_function_addresses[i].stand_in;
    }
    grow_table((void **)&g_function_addresses, &g_function_address_capacity,
               g_function_address_count, sizeof(FunctionAddress), 256,
               "the function address table");
    char label[512];
    snprintf(label, sizeof label, "__fnaddr.%s", name);
    LLVMValueRef stand_in = LLVMAddGlobal(g_module, LLVMInt8TypeInContext(g_ctx), label);
    g_function_addresses[g_function_address_count].name = strdup(name);
    g_function_addresses[g_function_address_count].stand_in = stand_in;
    g_function_address_count++;
    return stand_in;
}

int ir_function_address(const char *name) { return intern_value(function_or_stand_in(name)); }

// Each stand-in becomes the function it stood for. A name nothing ever defined or declared
// is an error the frontend should have caught, so it is reported rather than linked.
static int resolve_function_addresses(void) {
    for (int i = 0; i < g_function_address_count; i++) {
        LLVMValueRef fn = LLVMGetNamedFunction(g_module, g_function_addresses[i].name);
        if (!fn) {
            fprintf(stderr, "error: the address of `%s` was taken, and no function of that name was generated\n",
                    g_function_addresses[i].name);
            return 1;
        }
        LLVMReplaceAllUsesWith(g_function_addresses[i].stand_in, fn);
        LLVMDeleteGlobal(g_function_addresses[i].stand_in);
        tmp_free(g_function_addresses[i].name);
    }
    g_function_address_count = 0;
    return 0;
}

int ir_vtable_addr(const char *name) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) backend_fail("address of unknown vtable", name);
    return intern_value(g);
}

// The Nth pointer of a pointer array: index, then load.
//
// Serves both halves of dispatch, because both are that shape. A vtable is an
// array of function pointers, and a trait object is an array of two -- the
// value and its table -- so neither needs a struct layout to be read.
//
// For a vtable the index is the method's position in the trait's declaration
// order, the same order `ir_vtable_entry` was called in. That correspondence is
// the whole of the dispatch, and it is the frontend's to keep.
int ir_ptr_slot(const char *base_value, int index) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMValueRef table = resolve_value(base_value, "ptr");
    LLVMValueRef idx = LLVMConstInt(LLVMInt32TypeInContext(g_ctx), (unsigned)index, 0);
    LLVMValueRef slot = LLVMBuildGEP2(g_builder, ptr, table, &idx, 1, "");
    return intern_value(LLVMBuildLoad2(g_builder, ptr, slot, ""));
}

// `ir_ptr_slot` with the index a value rather than a constant: the Nth pointer of
// a `char**` the program was handed, which is what `__builtin_cstring_at` reads.
// The index is an `Int`, and a GEP sign-extends it.
int ir_ptr_load_at(const char *base_value, const char *index_value) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMValueRef base = resolve_value(base_value, "ptr");
    LLVMValueRef idx = resolve_value(index_value, "i32");
    LLVMValueRef slot = LLVMBuildGEP2(g_builder, ptr, base, &idx, 1, "");
    return intern_value(LLVMBuildLoad2(g_builder, ptr, slot, ""));
}

void ir_global_var(const char *name, const char *type, const char *init_value,
                   int is_const) {
    LLVMTypeRef ty = type_from_key(type);
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) g = LLVMAddGlobal(g_module, ty, name);

    // An initializer naming another global (a string constant) arrives as "@name".
    if (init_value && init_value[0] == '@') {
        LLVMValueRef target = LLVMGetNamedGlobal(g_module, init_value + 1);
        if (!target) backend_fail("global initializer names an unknown global", init_value);
        LLVMSetInitializer(g, target);
    } else if (init_value && *init_value) {
        LLVMSetInitializer(g, const_from_text(init_value, ty));
    } else {
        LLVMSetInitializer(g, LLVMConstNull(ty));
    }
    if (is_const) LLVMSetGlobalConstant(g, 1);
}

// A source-level `let` at module scope, made private to this LLVM module.
//
// **Every module that imports one gets its own definition, not a reference.**
// That is fine while a program is one module and fatal the moment it is two: a
// program built outside the checkout takes `std.io` from `stdlib/io.plib` *and*
// emits its own copy of the module's globals, and the link fails with
// `Linking globals named 'STDOUT': symbol multiply defined!`. Private linkage
// says what was already true -- the copies are per-module and nothing outside
// names them -- so the duplicates stop colliding.
//
// Not applied to `prismio_argc` / `prismio_argv`. Codegen defines them in the
// program's module and std.process names them with `extern let`, from a `.plib`
// as often as from source, so the definition has to be one a link can find;
// those two are emitted through ir_global_var directly and stay external.
void ir_module_asm(const char *text) {
    LLVMAppendModuleInlineAsm(g_module, text, strlen(text));
    LLVMAppendModuleInlineAsm(g_module, "\n", 1);
}

void ir_global_set_external(const char *name) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) backend_fail("cannot export an unknown global", name);
    LLVMSetLinkage(g, LLVMExternalLinkage);
}

void ir_global_section(const char *name, const char *section) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) backend_fail("cannot place an unknown global", name);
    LLVMSetSection(g, section);
}

void ir_global_align(const char *name, int bytes) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) backend_fail("cannot align an unknown global", name);
    LLVMSetAlignment(g, (unsigned)bytes);
}

void ir_global_set_internal(const char *name) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) backend_fail("cannot privatise an unknown global", name);
    LLVMSetLinkage(g, LLVMInternalLinkage);
}

// The global `name` if this module already has one, failing when it holds a
// different type: the two declarations would read different widths out of the
// same bytes.
static LLVMValueRef existing_global_of_type(const char *name, LLVMTypeRef ty) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (g && LLVMGlobalGetValueType(g) != ty)
        backend_fail("extern global declared with a type its definition does not have", name);
    return g;
}

// An `extern let`: a global another object file defines. No initializer is what
// makes it a declaration, and external linkage is the default.
//
// **A global this module already has is left alone.** A program's own module
// defines `prismio_argc` and `prismio_argv` before any declaration is emitted,
// and std.process declares both; the definition is the one to keep, and a
// library module, which does not define them, gets the declaration instead.
void ir_global_extern(const char *name, const char *type) {
    LLVMTypeRef ty = type_from_key(type);
    if (existing_global_of_type(name, ty)) return;
    LLVMAddGlobal(g_module, ty, name);
}

// LAYOUT 3.2's W3 for an `extern let`: in a workload driver a foreign global is a
// zero-valued private stand-in, as a foreign function is a stub that returns
// zero. A global this module already defines is kept, for the reason
// ir_global_extern keeps one.
void ir_global_stub(const char *name, const char *type) {
    LLVMTypeRef ty = type_from_key(type);
    if (existing_global_of_type(name, ty)) return;
    LLVMValueRef g = LLVMAddGlobal(g_module, ty, name);
    LLVMSetInitializer(g, LLVMConstNull(ty));
    LLVMSetLinkage(g, LLVMInternalLinkage);
}

void ir_global_string(const char *name, const char *content) {
    unsigned len = (unsigned)strlen(content);
    LLVMValueRef str = LLVMConstStringInContext(g_ctx, content, len, 0); // NUL-terminated
    LLVMTypeRef arr = LLVMArrayType2(LLVMInt8TypeInContext(g_ctx), (uint64_t)len + 1);
    LLVMValueRef g = LLVMAddGlobal(g_module, arr, name);
    LLVMSetInitializer(g, str);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    LLVMSetGlobalConstant(g, 1);
    LLVMSetUnnamedAddr(g, 1);
}

// LAYOUT 2. A constant C string created on demand, for the type and field names
// the profile instrumentation passes to rt_profile_field.
//
// Every other string in a generated module is named by the collect_strings
// pre-pass, which walks the AST and gives each *source* literal a global. These
// strings are not in the source -- they are the names of the things being
// measured -- so there is nothing for that pre-pass to find, and adding a second
// pre-pass for them would mean two walks that have to agree on a name.
//
// Interned by content, so a type touched at four hundred sites has one global.
// The name is derived from the content rather than from a counter for the reason
// every other generated name here is: a counter makes the IR depend on emission
// order, and two builds of one program have to produce byte-identical output.
int ir_const_cstring(const char *text) {
    // FNV-1a of the content. A collision would alias two distinct names onto one
    // global and mislabel a counter, so the name carries the length as well --
    // two strings colliding in both are not something this compiler will meet.
    unsigned h = 2166136261u;
    for (const char *p = text; *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }

    char name[64];
    snprintf(name, sizeof(name), ".aifprof.%08x.%u", h, (unsigned)strlen(text));

    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) {
        ir_global_string(name, text);
        g = LLVMGetNamedGlobal(g_module, name);
        if (!g) backend_fail("could not create profile string", text);
    }
    return intern_value(g);
}

// Pointer to the first byte of a previously created string global.
// First-class aggregates
//
// Every aggregate in this compiler has been `ptr` until now -- a struct, a list
// and an optional are all memory addressed by a pointer, and there was no way to
// hold one in an SSA value. That is fine while an aggregate is something the
// program allocates, and wrong for one the *representation* needs: a fat
// `String` is `{ptr, i64}` passed in registers, and lowering it as a pointer to
// a two-word struct would add an indirection to every access and hand C the
// struct's address instead of the char* that FFI 7.1 exists to make free.
//
// So: undef to start an aggregate, insertvalue to fill it, extractvalue to read
// a field back. The same three LLVM gives any frontend building a fat pointer.

int ir_undef(const char *type) {
    return intern_value(LLVMGetUndef(type_from_key(type)));
}

int ir_insert_value(const char *agg_type, const char *agg,
                    const char *value, const char *value_type, int index) {
    LLVMValueRef a = resolve_value(agg, agg_type);
    LLVMValueRef v = resolve_value(value, value_type);
    return intern_value(LLVMBuildInsertValue(g_builder, a, v, (unsigned)index, ""));
}

int ir_extract_value(const char *agg_type, const char *agg, int index) {
    LLVMValueRef a = resolve_value(agg, agg_type);
    // Same constant guard as coerce_for: building on a constant folds, and
    // naming the fold crashes in LLVM because a Constant has no symbol table.
    if (LLVMIsConstant(a)) {
        LLVMValueRef e = LLVMGetAggregateElement(a, (unsigned)index);
        if (e) return intern_value(e);
    }
    return intern_value(LLVMBuildExtractValue(g_builder, a, (unsigned)index, ""));
}

// `cond ? a : b` with no branch: a scalar `T?`'s `unwrapOr` is one of these on
// the present flag.
int ir_select(const char *type, const char *cond, const char *a, const char *b) {
    return intern_value(LLVMBuildSelect(g_builder, resolve_value(cond, "i1"),
                                        resolve_value(a, type), resolve_value(b, type), ""));
}

// A scalar `T?` as it is kept in a container: one integer, the value in the high
// half and the present flag in the low one. The frontend chooses the carrier
// width (optCarrierKey in src/ir/types.psm); the layout is written down only here.
//
// **An integer, not the `{ i1, T }` bytes.** Every container path moves a scalar
// as an integer of the element's width -- through the runtime's i64 carrier,
// stored by width, punned into a boxed slot -- and a struct has no width to store
// by and no bits to widen: `zext { i1, i32 } to i64` is what `Vec<Int?>` emitted.
// The flag in the low half is what makes a zeroed row, and so a zero-filled
// block, read as `none`.
static LLVMTypeRef opt_payload_int_type(LLVMTypeRef payload) {
    switch (LLVMGetTypeKind(payload)) {
    case LLVMIntegerTypeKind: return payload;
    case LLVMHalfTypeKind:
    case LLVMBFloatTypeKind: return LLVMInt16TypeInContext(g_ctx);
    case LLVMFloatTypeKind: return LLVMInt32TypeInContext(g_ctx);
    default: return LLVMInt64TypeInContext(g_ctx);
    }
}

int ir_opt_pack(const char *opt_key, const char *value, const char *carrier_key) {
    LLVMTypeRef carrier = type_from_key(carrier_key);
    if (block_done()) return intern_value(LLVMConstNull(carrier));
    LLVMTypeRef payload = type_from_key(opt_key + 4);
    LLVMValueRef opt = resolve_value(value, opt_key);
    LLVMValueRef present = LLVMBuildExtractValue(g_builder, opt, 0, "");
    LLVMValueRef v = LLVMBuildExtractValue(g_builder, opt, 1, "");
    LLVMTypeRef payload_int = opt_payload_int_type(payload);
    if (payload_int != payload) v = LLVMBuildBitCast(g_builder, v, payload_int, "");
    unsigned half = LLVMGetIntTypeWidth(carrier) / 2;
    LLVMValueRef high = LLVMBuildShl(g_builder, LLVMBuildZExt(g_builder, v, carrier, ""),
                                     LLVMConstInt(carrier, half, 0), "");
    return intern_value(LLVMBuildOr(g_builder, high,
                                    LLVMBuildZExt(g_builder, present, carrier, ""), ""));
}

int ir_opt_unpack(const char *carrier_key, const char *bits, const char *opt_key) {
    LLVMTypeRef optty = type_from_key(opt_key);
    if (block_done()) return intern_value(LLVMConstNull(optty));
    LLVMTypeRef carrier = type_from_key(carrier_key);
    LLVMTypeRef payload = type_from_key(opt_key + 4);
    LLVMTypeRef payload_int = opt_payload_int_type(payload);
    LLVMValueRef word = resolve_value(bits, carrier_key);
    unsigned half = LLVMGetIntTypeWidth(carrier) / 2;
    LLVMValueRef present = LLVMBuildTrunc(g_builder, word, LLVMInt1TypeInContext(g_ctx), "");
    LLVMValueRef v = LLVMBuildTrunc(
        g_builder, LLVMBuildLShr(g_builder, word, LLVMConstInt(carrier, half, 0), ""),
        payload_int, "");
    if (payload_int != payload) v = LLVMBuildBitCast(g_builder, v, payload, "");
    LLVMValueRef opt = LLVMBuildInsertValue(g_builder, LLVMGetUndef(optty), present, 0, "");
    return intern_value(LLVMBuildInsertValue(g_builder, opt, v, 1, ""));
}

// One byte of a String, read from wherever that string keeps its bytes.
//
// **Never through `str_data_ptr`**, and that is the difference between this
// representation paying for itself and costing 1.6x on a byte loop. Materialising
// the pair into a scratch buffer writes three stores, and the load that follows
// goes through a `select` that may point *at* that buffer -- so LICM cannot lift
// the stores out of a loop, and `strCountOfChar` paid all three per byte.
// Measured before this existed: `line_processing` 0.63x, `string_search` 0.86x,
// with the stores plainly visible inside the loop in the disassembly.
//
// So the byte is read from the pair instead. For the short form the twelve bytes
// are two machine words: index 0..7 live in field 0 and 8..11 in the top half of
// field 1, and `i & 7` is the shift within whichever word, because for 8..11 that
// is exactly `i - 8`.
//
// **A branch on the inline tag, weighted 1:2000 towards the heap.** The heap arm
// is the plain GEP-and-load, and it touches nothing else: no scratch slot, no
// shifts. The pair arm is the arithmetic above. A string that is invariant in a
// loop makes the branch invariant too, so the loop is unswitched and the heap copy
// of the body is the two instructions it was before the representation changed.
// The weights are for the case where it is not unswitched -- `charAt` inlined
// into a large loop body -- and lay the heap arm out as the fall-through.
//
// This was a `select` of both reads, which is store-free and branchless but
// computes both arms on every call: the heap load went through a pointer that
// was the scratch slot for an inline string, and the shifts ran for a heap one.
// Where LICM lifted the invariant half that cost nothing; where it did not, it
// was the tokenization benchmark's 0.150 -> 0.209 ms. The branch put it at
// 0.178, and `charAt`'s single unsigned range check at 0.156 (medians) -- with
// the branch, the `index < 0` half of a two-sided check became a sign test the
// loop kept. The vectorised byte loops did not move (checksum stays 0.6 ms).
//
// What it does not fix: a loop that reads a `let mut` String through
// `byteAt` still tests the tag per byte, because nothing resolved the binding
// and the loop is too large to unswitch. `csv_parse` is 3% behind the
// scratch-store form for that; see RESULTS-unicode-18.md section 12.
int ir_str_byte_at(const char *base, const char *index) {
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);

    LLVMValueRef pair = resolve_value(base, "struct:prismio.str");
    LLVMValueRef idx = resolve_value(index, "i32");

    // A literal is always the long form, so it keeps the plain GEP-and-load.
    if (!is_prismio_str(pair)) {
        LLVMValueRef slot = byte_gep(resolve_value(base, "ptr"), idx);
        return intern_value(LLVMBuildLoad2(g_builder, i8, slot, ""));
    }

    LLVMValueRef heap = LLVMBuildExtractValue(g_builder, pair, 0, "");
    LLVMValueRef word = LLVMBuildExtractValue(g_builder, pair, 1, "");
    LLVMValueRef inlined = LLVMBuildICmp(
        g_builder, LLVMIntNE,
        LLVMBuildAnd(g_builder, word, LLVMConstInt(i64, PRISMIO_STR_INLINE_TAG, 0), ""),
        LLVMConstInt(i64, 0, 0), "");

    LLVMBasicBlockRef pair_bb = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strbyte.pair");
    LLVMBasicBlockRef heap_bb = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strbyte.heap");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strbyte.done");
    LLVMValueRef br = LLVMBuildCondBr(g_builder, inlined, pair_bb, heap_bb);
    LLVMTypeRef i32w = LLVMInt32TypeInContext(g_ctx);
    LLVMMetadataRef weight_ops[3] = {
        LLVMMDStringInContext2(g_ctx, "branch_weights", strlen("branch_weights")),
        LLVMValueAsMetadata(LLVMConstInt(i32w, 1, 0)),
        LLVMValueAsMetadata(LLVMConstInt(i32w, 2000, 0)),
    };
    LLVMSetMetadata(br, LLVMGetMDKindIDInContext(g_ctx, "prof", strlen("prof")),
                    LLVMMetadataAsValue(g_ctx, LLVMMDNodeInContext2(g_ctx, weight_ops, 3)));

    LLVMPositionBuilderAtEnd(g_builder, heap_bb);
    LLVMValueRef from_heap = LLVMBuildLoad2(g_builder, i8, byte_gep(heap, idx), "");
    LLVMBuildBr(g_builder, done);

    LLVMPositionBuilderAtEnd(g_builder, pair_bb);
    LLVMValueRef low = LLVMBuildPtrToInt(g_builder, heap, i64, "");
    LLVMValueRef high = LLVMBuildLShr(g_builder, word, LLVMConstInt(i64, 32, 0), "");
    LLVMValueRef which = LLVMBuildSelect(
        g_builder,
        LLVMBuildICmp(g_builder, LLVMIntULT, idx, LLVMConstInt(i32, 8, 0), ""),
        low, high, "");
    LLVMValueRef shift = LLVMBuildShl(
        g_builder,
        LLVMBuildZExt(g_builder, LLVMBuildAnd(g_builder, idx, LLVMConstInt(i32, 7, 0), ""),
                      i64, ""),
        LLVMConstInt(i64, 3, 0), "");
    LLVMValueRef from_pair = LLVMBuildTrunc(
        g_builder, LLVMBuildLShr(g_builder, which, shift, ""), i8, "");
    LLVMBuildBr(g_builder, done);

    LLVMPositionBuilderAtEnd(g_builder, done);
    LLVMValueRef byte = LLVMBuildPhi(g_builder, i8, "");
    LLVMValueRef vals[2] = {from_heap, from_pair};
    LLVMBasicBlockRef blocks[2] = {heap_bb, pair_bb};
    LLVMAddIncoming(byte, vals, blocks, 2);
    return intern_value(byte);
}

// The caller's length switch proved this String cannot use the twelve-byte
// inline form. Avoid constructing and selecting a scratch representation when
// CSDO needs one discriminator byte from a long bucket.
int ir_str_byte_at_long(const char *base, int index) {
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMValueRef pair = resolve_value(base, "struct:prismio.str");
    if (!is_prismio_str(pair)) backend_fail("long byte read needs String", base);
    LLVMValueRef data = LLVMBuildExtractValue(g_builder, pair, 0, "");
    LLVMValueRef at = byte_gep(data, LLVMConstInt(i32, (unsigned)index, 0));
    return intern_value(LLVMBuildLoad2(g_builder, i8, at, ""));
}

// String equality, with the comparison the representation makes free.
//
// **Two short strings are equal exactly when their pairs are bit-identical.**
// That is not an approximation, it is an invariant the layout maintains: the
// length and tag occupy the low half of word 1, the bytes occupy field 0 and the
// top half, and everything past the length is zero because `ir_str_inline` zeroes
// its buffer and then writes exactly `[0, count)`. So the whole comparison is two
// integer compares in registers -- no dereference, no call, no length walk.
//
// **The four-byte prefix German strings carry for the long case is not here, and
// it is not an omission.** A prefix has to be computed when a string is
// complete, and a Prismio long string is never complete at any single point:
// `str_with_capacity` hands back an *uninitialised* buffer and the caller fills
// it byte by byte, which is what `strCopyRangeInto` and every builder in
// std/string/ do. A database materialises a value once and can stamp a prefix
// on the way; a language that lets you build one incrementally has nowhere to put
// that hook. What is here instead is the length test, which the pair already
// carries and which rejects most unequal pairs just as cheaply.
//
// The slow path is what it always was: `str_equals` on two canonical pointers,
// reached only when the lengths agree and at least one side is long.
int ir_str_eq(const char *lhs, const char *rhs) {
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);

    LLVMValueRef a = resolve_value(lhs, "struct:prismio.str");
    LLVMValueRef b = resolve_value(rhs, "struct:prismio.str");
    if (!is_prismio_str(a) || !is_prismio_str(b)) {
        // A literal pair folded to a constant, or something that is not the
        // representation at all. The general path is always correct.
        LLVMValueRef pa = coerce_for(resolve_value(lhs, "ptr"), "ptr");
        LLVMValueRef pb = coerce_for(resolve_value(rhs, "ptr"), "ptr");
        LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
        LLVMTypeRef args[2] = {ptr, ptr};
        LLVMTypeRef fty = LLVMFunctionType(i32, args, 2, 0);
        LLVMValueRef fn = LLVMGetNamedFunction(g_module, "str_equals");
        if (!fn) fn = LLVMAddFunction(g_module, "str_equals", fty);
        LLVMValueRef call_args[2] = {pa, pb};
        LLVMValueRef r = LLVMBuildCall2(g_builder, fty, fn, call_args, 2, "");
        return intern_value(
            LLVMBuildICmp(g_builder, LLVMIntNE, r, LLVMConstInt(i32, 0, 0), ""));
    }

    LLVMValueRef wa = LLVMBuildExtractValue(g_builder, a, 1, "");
    LLVMValueRef wb = LLVMBuildExtractValue(g_builder, b, 1, "");
    LLVMValueRef fa = LLVMBuildPtrToInt(
        g_builder, LLVMBuildExtractValue(g_builder, a, 0, ""), i64, "");
    LLVMValueRef fb = LLVMBuildPtrToInt(
        g_builder, LLVMBuildExtractValue(g_builder, b, 0, ""), i64, "");

    LLVMValueRef both_short = LLVMBuildICmp(
        g_builder, LLVMIntNE,
        LLVMBuildAnd(g_builder, LLVMBuildAnd(g_builder, wa, wb, ""),
                     LLVMConstInt(i64, PRISMIO_STR_INLINE_TAG, 0), ""),
        LLVMConstInt(i64, 0, 0), "");
    LLVMValueRef bits_equal = LLVMBuildAnd(
        g_builder,
        LLVMBuildICmp(g_builder, LLVMIntEQ, wa, wb, ""),
        LLVMBuildICmp(g_builder, LLVMIntEQ, fa, fb, ""), "");
    // The length only: the tag differs between a short and a long string of the
    // same length, and that pair still has to reach the byte comparison.
    LLVMValueRef len_mask = LLVMConstInt(i64, 0x7FFFFFFFULL, 0);
    LLVMValueRef len_equal = LLVMBuildICmp(
        g_builder, LLVMIntEQ,
        LLVMBuildAnd(g_builder, wa, len_mask, ""),
        LLVMBuildAnd(g_builder, wb, len_mask, ""), "");

    LLVMBasicBlockRef check = LLVMAppendBasicBlockInContext(g_ctx, g_function, "streq.check");
    LLVMBasicBlockRef slow = LLVMAppendBasicBlockInContext(g_ctx, g_function, "streq.slow");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(g_ctx, g_function, "streq.done");

    LLVMBasicBlockRef from_short = LLVMGetInsertBlock(g_builder);
    LLVMBuildCondBr(g_builder, both_short, done, check);

    LLVMPositionBuilderAtEnd(g_builder, check);
    LLVMBuildCondBr(g_builder, len_equal, slow, done);

    LLVMPositionBuilderAtEnd(g_builder, slow);
    // **By length, not by terminator.** A view ends where its length says, in the
    // middle of a longer buffer, so `strcmp` would run past it. The lengths are
    // known equal on this path -- that is what `check` established -- so the one
    // in the pair is the bound, and `coerce_for` hands back a pointer valid for
    // exactly that many bytes for all three storage classes.
    LLVMValueRef pa = coerce_for(resolve_value(lhs, "ptr"), "ptr");
    LLVMValueRef pb = coerce_for(resolve_value(rhs, "ptr"), "ptr");
    LLVMValueRef n = LLVMBuildTrunc(
        g_builder, LLVMBuildAnd(g_builder, wa, len_mask, ""), i32, "");
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef args[3] = {ptr, ptr, i32};
    LLVMTypeRef fty = LLVMFunctionType(i32, args, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "str_equals_n");
    if (!fn) fn = LLVMAddFunction(g_module, "str_equals_n", fty);
    LLVMValueRef call_args[3] = {pa, pb, n};
    LLVMValueRef slow_r = LLVMBuildICmp(
        g_builder, LLVMIntNE,
        LLVMBuildCall2(g_builder, fty, fn, call_args, 3, ""),
        LLVMConstInt(i32, 0, 0), "");
    LLVMBasicBlockRef from_slow = LLVMGetInsertBlock(g_builder);
    LLVMBuildBr(g_builder, done);

    LLVMPositionBuilderAtEnd(g_builder, done);
    LLVMValueRef phi = LLVMBuildPhi(g_builder, i1, "");
    LLVMValueRef vals[3] = {bits_equal, LLVMConstInt(i1, 0, 0), slow_r};
    LLVMBasicBlockRef blocks[3] = {from_short, check, from_slow};
    LLVMAddIncoming(phi, vals, blocks, 3);
    return intern_value(phi);
}

// CSDO reaches this only after its length switch proved that `value` is exactly
// strlen(literal) bytes long. Keep the comparison as a direct, constant-width
// memcmp: LLVM's target lowering can replace it with the cheapest legal integer
// loads and compares, while the str_equals_n runtime wrapper hides those
// constants across the separately compiled runtime boundary.
int ir_str_eq_literal(const char *value, const char *literal) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef size_ty = type_from_key(g_ptr_int);

    LLVMValueRef pair = resolve_value(value, "struct:prismio.str");
    if (!is_prismio_str(pair)) backend_fail("literal compare needs String", value);

    // A String longer than the inline capacity necessarily keeps its data in
    // field zero. This fact is explicit here because LLVM cannot derive the
    // representation invariant from the preceding integer switch.
    LLVMValueRef data = strlen(literal) > PRISMIO_STR_INLINE_MAX
        ? LLVMBuildExtractValue(g_builder, pair, 0, "")
        : coerce_for(pair, "ptr");
    LLVMValueRef constant = LLVMBuildGlobalStringPtr(g_builder, literal, "str.dispatch");
    LLVMTypeRef params[3] = {ptr, ptr, size_ty};
    LLVMTypeRef fty = LLVMFunctionType(i32, params, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "memcmp");
    if (!fn) fn = LLVMAddFunction(g_module, "memcmp", fty);
    LLVMValueRef args[3] = {
        data,
        constant,
        LLVMConstInt(size_ty, (unsigned long long)strlen(literal), 0),
    };
    LLVMValueRef compared = LLVMBuildCall2(g_builder, fty, fn, args, 3, "");
    return intern_value(LLVMBuildICmp(
        g_builder, LLVMIntEQ, compared, LLVMConstInt(i32, 0, 0), ""));
}

static LLVMValueRef build_bswap64(LLVMValueRef v) {
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef params[1] = {i64};
    LLVMTypeRef fnty = LLVMFunctionType(i64, params, 1, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "llvm.bswap.i64");
    if (!fn) fn = LLVMAddFunction(g_module, "llvm.bswap.i64", fnty);
    LLVMValueRef args[1] = {v};
    return LLVMBuildCall2(g_builder, fnty, fn, args, 1, "");
}

// `(a > b) - (a < b)`, as an i32. Spelled out because this is the idiom LLVM
// canonicalises to its own three-way compare, and a sign test of that folds to
// the one comparison the caller wanted.
static LLVMValueRef build_three_way(LLVMValueRef a, LLVMValueRef b, int is_signed) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMValueRef gt = LLVMBuildICmp(g_builder, is_signed ? LLVMIntSGT : LLVMIntUGT, a, b, "");
    LLVMValueRef lt = LLVMBuildICmp(g_builder, is_signed ? LLVMIntSLT : LLVMIntULT, a, b, "");
    return LLVMBuildSub(g_builder, LLVMBuildZExt(g_builder, gt, i32, ""),
                        LLVMBuildZExt(g_builder, lt, i32, ""), "");
}

// An inline pair's order key: its twelve bytes most-significant first, then its
// length, as one i128.
//
// The high half is field 0 byte-swapped. The low half is word 1 with each 32-bit
// half byte-swapped in place -- a rotate by 32 and then a swap of all eight
// bytes, which AArch64 selects as one `rev32` -- which puts data[8..11] in its top
// half and the length in the top byte of its bottom half. The tag lands below
// the length and is set on both operands, and the length fits the byte because
// it is at most twelve.
static LLVMValueRef str_order_key(LLVMValueRef pair, LLVMValueRef word) {
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef i128 = LLVMInt128TypeInContext(g_ctx);
    LLVMValueRef head = LLVMBuildPtrToInt(
        g_builder, LLVMBuildExtractValue(g_builder, pair, 0, ""), i64, "");
    LLVMValueRef half = LLVMConstInt(i64, 32, 0);
    LLVMValueRef rotated = LLVMBuildOr(g_builder, LLVMBuildShl(g_builder, word, half, ""),
                                       LLVMBuildLShr(g_builder, word, half, ""), "");
    LLVMValueRef hi = LLVMBuildZExt(g_builder, build_bswap64(head), i128, "");
    LLVMValueRef lo = LLVMBuildZExt(g_builder, build_bswap64(rotated), i128, "");
    return LLVMBuildOr(g_builder, LLVMBuildShl(g_builder, hi, LLVMConstInt(i128, 64, 0), ""),
                       lo, "");
}

// String order, answered -1, 0 or 1: by unsigned byte, then by length -- the
// order `String.compare`'s byte loop defined. That loop cost 3.15 ns a call over
// the `sort_strings` keys against libc++'s 1.56 ns, about half of what the
// random-String sort was still behind.
//
// **Two short strings order as one 128-bit integer.** An inline pair keeps
// data[0..7] in field 0 and data[8..11] in the top half of word 1, and is zero
// past its length (invariant 1), so `str_order_key` can lay the twelve bytes out
// most-significant first with the length below them. Compared unsigned, that key
// orders exactly as the byte loop does -- the length decides only where the bytes
// cannot, a string that is another followed by NULs -- in registers, with no
// dereference and no call. A caller that tests only the sign, which is every
// sort, folds the three-way answer to a single compare.
//
// Any other pair takes `memcmp` over the shorter length, then the lengths.
// `coerce_for` hands back a pointer valid for the length in the pair for all
// three storage classes, so a view is read by its length and never past it.
int ir_str_compare(const char *lhs, const char *rhs) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMValueRef zero32 = LLVMConstInt(i32, 0, 0);

    LLVMValueRef a = resolve_value(lhs, "struct:prismio.str");
    LLVMValueRef b = resolve_value(rhs, "struct:prismio.str");
    if (!is_prismio_str(a) || !is_prismio_str(b)) {
        // Not the representation, as in ir_str_eq: two NUL-terminated pointers,
        // which strcmp orders the same way.
        LLVMValueRef pa = coerce_for(resolve_value(lhs, "ptr"), "ptr");
        LLVMValueRef pb = coerce_for(resolve_value(rhs, "ptr"), "ptr");
        LLVMTypeRef args[2] = {ptr, ptr};
        LLVMTypeRef fty = LLVMFunctionType(i32, args, 2, 0);
        LLVMValueRef fn = LLVMGetNamedFunction(g_module, "strcmp");
        if (!fn) fn = LLVMAddFunction(g_module, "strcmp", fty);
        LLVMValueRef call_args[2] = {pa, pb};
        LLVMValueRef r = LLVMBuildCall2(g_builder, fty, fn, call_args, 2, "");
        return intern_value(build_three_way(r, zero32, 1));
    }

    LLVMValueRef wa = LLVMBuildExtractValue(g_builder, a, 1, "");
    LLVMValueRef wb = LLVMBuildExtractValue(g_builder, b, 1, "");
    LLVMValueRef both_short = LLVMBuildICmp(
        g_builder, LLVMIntNE,
        LLVMBuildAnd(g_builder, LLVMBuildAnd(g_builder, wa, wb, ""),
                     LLVMConstInt(i64, PRISMIO_STR_INLINE_TAG, 0), ""),
        LLVMConstInt(i64, 0, 0), "");

    LLVMBasicBlockRef inl = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strcmp.inline");
    LLVMBasicBlockRef bytes = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strcmp.bytes");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strcmp.done");
    LLVMBuildCondBr(g_builder, both_short, inl, bytes);

    LLVMPositionBuilderAtEnd(g_builder, inl);
    LLVMValueRef by_key = build_three_way(str_order_key(a, wa), str_order_key(b, wb), 0);
    LLVMBuildBr(g_builder, done);

    LLVMPositionBuilderAtEnd(g_builder, bytes);
    LLVMValueRef len_mask = LLVMConstInt(i64, 0x7FFFFFFFULL, 0);
    LLVMValueRef la = LLVMBuildAnd(g_builder, wa, len_mask, "");
    LLVMValueRef lb = LLVMBuildAnd(g_builder, wb, len_mask, "");
    LLVMValueRef shorter = LLVMBuildSelect(
        g_builder, LLVMBuildICmp(g_builder, LLVMIntULT, la, lb, ""), la, lb, "");
    LLVMValueRef pa = coerce_for(resolve_value(lhs, "ptr"), "ptr");
    LLVMValueRef pb = coerce_for(resolve_value(rhs, "ptr"), "ptr");
    LLVMTypeRef size_ty = type_from_key(g_ptr_int);
    LLVMTypeRef params[3] = {ptr, ptr, size_ty};
    LLVMTypeRef fty = LLVMFunctionType(i32, params, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "memcmp");
    if (!fn) fn = LLVMAddFunction(g_module, "memcmp", fty);
    LLVMValueRef count = LLVMGetIntTypeWidth(size_ty) < 64
        ? LLVMBuildTrunc(g_builder, shorter, size_ty, "") : shorter;
    LLVMValueRef call_args[3] = {pa, pb, count};
    LLVMValueRef by_bytes = LLVMBuildCall2(g_builder, fty, fn, call_args, 3, "");
    LLVMValueRef by_bytes_then_length = LLVMBuildSelect(
        g_builder, LLVMBuildICmp(g_builder, LLVMIntNE, by_bytes, zero32, ""),
        build_three_way(by_bytes, zero32, 1), build_three_way(la, lb, 0), "");
    LLVMBasicBlockRef from_bytes = LLVMGetInsertBlock(g_builder);
    LLVMBuildBr(g_builder, done);

    LLVMPositionBuilderAtEnd(g_builder, done);
    LLVMValueRef phi = LLVMBuildPhi(g_builder, i32, "");
    LLVMValueRef vals[2] = {by_key, by_bytes_then_length};
    LLVMBasicBlockRef blocks[2] = {inl, from_bytes};
    LLVMAddIncoming(phi, vals, blocks, 2);
    return intern_value(phi);
}

// `Key for String`'s hash, with a short key's twelve bytes mixed where they sit.
//
// `str_hash_words` in lang_runtime.c is the other half of this and answers
// identically; the note over it is the contract, and the reason the inline case
// cannot simply be "the loop, unrolled".
//
// **What this buys is the call, not the arithmetic.** `keyHashBytes` was
// `str_hash(s, len)`, and one runtime call in it made `mapHashOf` too large for
// `mapProbe` to inline, so every lookup of a `Map<String, V>` paid one -- 210 us
// against the FNV byte loop's 176 on 20,800 get-and-set pairs over ten 3-5 byte
// words, even though FNV displaces five of those ten words and this displaces
// one. Marking `str_hash` noinline only moved the call. In a C harness the mix
// here is 0.50 ns a key against `str_hash`'s 1.15 on the same words.
//
// A pair whose INLINE bit is clear keeps its bytes behind field 0 and reaches
// `str_hash`. Field 0 is read directly rather than through `coerce_for`: that
// branch has already established the tag, so there is no inline pair to
// materialise a scratch copy for, and a view must be hashed where it lies
// anyway.
int ir_str_hash(const char *value) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef i128 = LLVMInt128TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef params[2] = {ptr, i32};
    LLVMTypeRef hash_ty = LLVMFunctionType(i32, params, 2, 0);

    LLVMValueRef v = resolve_value(value, "struct:prismio.str");
    if (!is_prismio_str(v)) {
        // A literal pair folded to a constant, as in ir_str_eq. Only a view has
        // no terminator and no view is a constant, so the runtime can measure it.
        LLVMValueRef p = coerce_for(resolve_value(value, "ptr"), "ptr");
        LLVMTypeRef len_ty = LLVMFunctionType(i32, &ptr, 1, 0);
        LLVMValueRef len_fn = LLVMGetNamedFunction(g_module, "prismio_cstr_len");
        if (!len_fn) len_fn = LLVMAddFunction(g_module, "prismio_cstr_len", len_ty);
        LLVMValueRef measured = LLVMBuildCall2(g_builder, len_ty, len_fn, &p, 1, "");
        LLVMValueRef fn = LLVMGetNamedFunction(g_module, "str_hash");
        if (!fn) fn = LLVMAddFunction(g_module, "str_hash", hash_ty);
        LLVMValueRef args[2] = {p, measured};
        return intern_value(LLVMBuildCall2(g_builder, hash_ty, fn, args, 2, ""));
    }

    LLVMValueRef word = LLVMBuildExtractValue(g_builder, v, 1, "");
    LLVMValueRef inlined = LLVMBuildICmp(
        g_builder, LLVMIntNE,
        LLVMBuildAnd(g_builder, word,
                     LLVMConstInt(i64, PRISMIO_STR_INLINE_TAG, 0), ""),
        LLVMConstInt(i64, 0, 0), "");

    LLVMBasicBlockRef inl = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strhash.inline");
    LLVMBasicBlockRef bytes = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strhash.bytes");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(g_ctx, g_function, "strhash.done");
    LLVMBuildCondBr(g_builder, inlined, inl, bytes);

    LLVMPositionBuilderAtEnd(g_builder, inl);
    // The two words `str_hash_words` takes. Bits 32..63 are data when INLINE is
    // set, so clearing the tag leaves bytes 8..11 above the length and nothing
    // else -- which is exactly the word the runtime assembles from the bytes.
    LLVMValueRef lo = LLVMBuildPtrToInt(
        g_builder, LLVMBuildExtractValue(g_builder, v, 0, ""), i64, "");
    LLVMValueRef hi = LLVMBuildAnd(
        g_builder, word, LLVMConstInt(i64, ~PRISMIO_STR_INLINE_TAG, 0), "");
    LLVMValueRef a = LLVMBuildZExt(
        g_builder,
        LLVMBuildXor(g_builder, lo, LLVMConstInt(i64, 0xBF58476D1CE4E5B9ULL, 0), ""),
        i128, "");
    LLVMValueRef b = LLVMBuildZExt(
        g_builder,
        LLVMBuildXor(g_builder, hi, LLVMConstInt(i64, 0xD6E8FEB86659FD93ULL, 0), ""),
        i128, "");
    LLVMValueRef product = LLVMBuildMul(g_builder, a, b, "");
    LLVMValueRef mixed = LLVMBuildXor(
        g_builder, LLVMBuildTrunc(g_builder, product, i64, ""),
        LLVMBuildTrunc(
            g_builder,
            LLVMBuildLShr(g_builder, product, LLVMConstInt(i128, 64, 0), ""), i64, ""), "");
    mixed = LLVMBuildXor(g_builder, mixed,
                         LLVMBuildLShr(g_builder, hi, LLVMConstInt(i64, 32, 0), ""), "");
    LLVMValueRef by_pair = LLVMBuildTrunc(
        g_builder,
        LLVMBuildAnd(g_builder, mixed, LLVMConstInt(i64, 0x7FFFFFFFULL, 0), ""), i32, "");
    LLVMBasicBlockRef from_pair = LLVMGetInsertBlock(g_builder);
    LLVMBuildBr(g_builder, done);

    LLVMPositionBuilderAtEnd(g_builder, bytes);
    LLVMValueRef data = LLVMBuildExtractValue(g_builder, v, 0, "");
    LLVMValueRef len = LLVMBuildTrunc(
        g_builder,
        LLVMBuildAnd(g_builder, word, LLVMConstInt(i64, 0x7FFFFFFFULL, 0), ""), i32, "");
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, "str_hash");
    if (!fn) fn = LLVMAddFunction(g_module, "str_hash", hash_ty);
    LLVMValueRef call_args[2] = {data, len};
    LLVMValueRef by_bytes = LLVMBuildCall2(g_builder, hash_ty, fn, call_args, 2, "");
    LLVMBasicBlockRef from_bytes_only = LLVMGetInsertBlock(g_builder);
    LLVMBuildBr(g_builder, done);

    LLVMPositionBuilderAtEnd(g_builder, done);
    LLVMValueRef phi = LLVMBuildPhi(g_builder, i32, "");
    LLVMValueRef vals[2] = {by_pair, by_bytes};
    LLVMBasicBlockRef blocks[2] = {from_pair, from_bytes_only};
    LLVMAddIncoming(phi, vals, blocks, 2);
    return intern_value(phi);
}

// A **view**: `count` bytes of `base` from `start`, owning nothing.
//
// No allocation, no copy, no release -- the pair points into the string it was
// cut from and carries only a length. This is Umbra's `transient` class, and the
// lifetime it leaves to the programmer there is carried here by declaring the
// builtin an alias of its first argument (`aifFfiAliasOf` in
// src/aif/contracts.psm), so the result holds the base's sites and the ownership
// analysis keeps the base alive for as long as the view is.
//
// **The caller must have established that `base` is not the inline form.** A
// short string keeps its bytes in field 0 rather than behind it, so there is no
// address to offset. `strSubstring` establishes it by construction: it only
// reaches here when `count > 12`, and a source with twelve or more bytes to give
// cannot itself be inline.
int ir_str_view(const char *base, const char *start, const char *count) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);

    LLVMValueRef src = resolve_value(base, "ptr");
    LLVMValueRef off = resolve_value(start, "i32");
    LLVMValueRef n = resolve_value(count, "i32");

    LLVMValueRef at = byte_gep(src, off);
    LLVMValueRef word = LLVMBuildOr(
        g_builder, LLVMBuildZExt(g_builder, n, i64, ""),
        LLVMConstInt(i64, PRISMIO_STR_VIEW_TAG, 0), "");

    LLVMTypeRef sty = named_struct("prismio.str");
    LLVMValueRef pair = LLVMGetUndef(sty);
    pair = LLVMBuildInsertValue(g_builder, pair, at, 0, "");
    pair = LLVMBuildInsertValue(g_builder, pair, word, 1, "");
    return intern_value(pair);
}

// The canonical `const char*` for a String value, for the handful of frontend
// sites that need the pointer half as a *value* rather than as a call argument.
// `ir_call_arg("ptr", …)` already coerces on its way through `resolve_value`;
// these are the places that do something with the pointer first.
int ir_str_data(const char *value) {
    // `coerce_for` explicitly, not just `resolve_value`: the `%name` path in
    // resolve_value returns a parameter or alloca *without* coercing, so a
    // String parameter came back as the pair and every later use materialised it
    // again -- which put the three stores back inside the byte loop this exists
    // to keep them out of.
    return intern_value(coerce_for(resolve_value(value, "ptr"), "ptr"));
}

// errno, reached the way libc itself reaches it.
//
// **`errno` is not a symbol on any modern platform.** It is a macro for a
// dereference of a per-thread location returned by a function, and the
// function's name is the platform's own. Emitting that call inline is what keeps
// this out of a runtime shim: the program links libc's entry point directly,
// exactly as C does, and nothing is added to lang_runtime.c.
//
// The triple decides, not the host, so a cross build asks its target. An empty
// triple means "host" (ir_target_select's fallback), which is the one case that
// falls through to this compiler's own platform.
//
// **Except in the seed.** The committed seed (bootstrap/seed.ll) is IR with no triple, so
// that any host can compile it -- and three answers here are the host's own:
// this accessor, the console write below, and EAGAIN. A seed refreshed on macOS
// called `__error`, which Linux does not define, and `write`, which the Windows
// CRT does not; CI's first run past its lint gate in two weeks failed on both.
// tools/refresh_seed.py set PRISMIO_SEED_IR, and each of the three then names a
// function in program_support.c that answers on the machine that compiles the
// seed. Only the seed pays the call; every ordinary build is unchanged.
static int seed_ir(void) {
    const char *v = getenv("PRISMIO_SEED_IR");
    return v && strcmp(v, "1") == 0 && !ir_target_is_explicit();
}

static const char *errno_location_symbol(void) {
    if (seed_ir()) return "rt_seed_errno_location";
    const char *triple = ir_target_triple();
    if (!triple || !*triple) {
#if defined(_WIN32)
        return "_errno";
#elif defined(__APPLE__)
        return "__error";
#else
        return "__errno_location";
#endif
    }
    if (strstr(triple, "windows") || strstr(triple, "msvc") ||
        strstr(triple, "mingw")) {
        return "_errno";
    }
    if (strstr(triple, "apple") || strstr(triple, "darwin") ||
        strstr(triple, "macos") || strstr(triple, "ios") ||
        strstr(triple, "bsd")) {
        return "__error";
    }
    return "__errno_location";
}

// **The console write is the one libc call whose name is not the same
// everywhere.** POSIX spells it `write`; the Windows CRT spells it `_write` and
// exports no `write` at all, so `extern fn write` linked on macOS and Linux and
// left every Windows program with an undefined symbol -- for a name std.io emits
// into anything that prints.
//
// Picked from the triple for the reason errno_location_symbol gives one screen
// up: a cross build cannot ask its host what its target calls things.
const char *ir_console_write_symbol(void) {
    if (seed_ir()) return "rt_seed_console_write";
    const char *triple = ir_target_triple();
    if (!triple || !*triple) {
#if defined(_WIN32)
        return "_write";
#else
        return "write";
#endif
    }
    if (strstr(triple, "windows") || strstr(triple, "msvc") ||
        strstr(triple, "mingw")) {
        return "_write";
    }
    return "write";
}

// The width of that call's count and result.
//
// `ssize_t write(int, const void *, size_t)` against
// `int _write(int, const void *, unsigned int)`: both halves are the platform
// word on POSIX and 32-bit on Windows. The Prismio side is `Int` on both, which
// is not a narrowing -- a String's length is already an i32, so no console write
// can ask for more than one holds -- so codegen widens the count for POSIX and
// narrows the result back, and neither cast can lose a byte.
const char *ir_console_write_word(void) {
    const char *sym = ir_console_write_symbol();
    // `size_t` is 32-bit on wasm32, and a wrong signature there does not link.
    if (ir_target_is_explicit() && strncmp(ir_target_triple(), "wasm32", 6) == 0) return "i32";
    return strcmp(sym, "_write") == 0 || strcmp(sym, "rt_seed_console_write") == 0
        ? "i32" : "i64";
}

int ir_errno_load(void) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMTypeRef fty = LLVMFunctionType(ptr, NULL, 0, 0);

    const char *sym = errno_location_symbol();
    LLVMValueRef fn = LLVMGetNamedFunction(g_module, sym);
    if (!fn) fn = LLVMAddFunction(g_module, sym, fty);

    LLVMValueRef loc = LLVMBuildCall2(g_builder, fty, fn, NULL, 0, "");
    return intern_value(LLVMBuildLoad2(g_builder, i32, loc, ""));
}

// The two error numbers a retry loop has to recognise, folded for the target.
//
// Hardcoded per platform because there is nowhere else to read them from: they
// are C macros, and a compiler that cross-compiles cannot ask its host. This is
// what every systems language does for the same reason.
//
// EINTR is 4 on Darwin, the BSDs, Linux and the Windows CRT alike. EAGAIN is the
// one that moves: 35 on Darwin and the BSDs, 11 on Linux and the Windows CRT.
// EWOULDBLOCK is the same value as EAGAIN everywhere this compiler targets.
int ir_errno_constant(const char *which) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    int value = 0;
    if (which && strcmp(which, "EINTR") == 0) {
        value = 4;
    } else if (which && strcmp(which, "EAGAIN") == 0) {
        if (seed_ir()) {
            LLVMTypeRef fty = LLVMFunctionType(i32, NULL, 0, 0);
            LLVMValueRef fn = LLVMGetNamedFunction(g_module, "rt_seed_errno_again");
            if (!fn) fn = LLVMAddFunction(g_module, "rt_seed_errno_again", fty);
            return intern_value(LLVMBuildCall2(g_builder, fty, fn, NULL, 0, ""));
        }
        const char *sym = errno_location_symbol();
        value = strcmp(sym, "__error") == 0 ? 35 : 11;
    } else {
        backend_fail("unknown errno constant", which);
    }
    return intern_value(LLVMConstInt(i32, (unsigned long long)value, 0));
}

static LLVMValueRef get_or_declare_alloc_fn(const char *name, LLVMTypeRef type);

// The String a short producer answers, from the `n` bytes (at most twelve,
// zero-padded) it left in `buf`, with `at8` pointing at the last four.
//
// **The inline form exists only where a pointer is eight bytes.** It keeps bytes
// 0..7 in the pair's pointer field, so a 32-bit target -- wasm32, i686 -- lost
// bytes 4..7 of every short string. There the same producers answer an ordinary
// owned heap string; every reader tests the tag, so nothing else changes.
static int str_short_pair(LLVMValueRef buf, LLVMValueRef at8, LLVMValueRef n) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);
    LLVMValueRef data, word;

    if (LLVMPointerSizeForAS(LLVMGetModuleDataLayout(g_module), 0) < 8) {
        LLVMTypeRef size_ty = type_from_key(g_ptr_int);
        LLVMTypeRef alloc_ty = LLVMFunctionType(ptr, &size_ty, 1, 0);
        LLVMValueRef alloc = get_or_declare_alloc_fn(g_alloc_fn, alloc_ty);
        LLVMValueRef size = LLVMBuildAdd(g_builder, n, LLVMConstInt(size_ty, 1, 0), "");
        data = LLVMBuildCall2(g_builder, alloc_ty, alloc, &size, 1, "");
        word = LLVMBuildZExt(g_builder, n, i64, "");
        LLVMBuildMemCpy(g_builder, data, 1, buf, 1, word);
        LLVMBuildStore(g_builder, LLVMConstInt(LLVMInt8TypeInContext(g_ctx), 0, 0),
                       byte_gep(data, n));
    } else {
        // data[0..7] become the pair's first field, read as an address only by the
        // long form -- an inline pair's field 0 is never dereferenced, because
        // str_data_ptr selects the scratch copy instead.
        LLVMValueRef w0 = LLVMBuildLoad2(g_builder, i64, buf, "");
        LLVMValueRef w1hi = LLVMBuildLoad2(g_builder, i32, at8, "");
        LLVMValueRef tagged_len = LLVMBuildOr(
            g_builder, LLVMBuildZExt(g_builder, n, i64, ""),
            LLVMConstInt(i64, PRISMIO_STR_INLINE_TAG, 0), "");
        word = LLVMBuildOr(
            g_builder, tagged_len,
            LLVMBuildShl(g_builder, LLVMBuildZExt(g_builder, w1hi, i64, ""),
                         LLVMConstInt(i64, 32, 0), ""), "");
        data = LLVMBuildIntToPtr(g_builder, w0, ptr, "");
    }

    LLVMValueRef pair = LLVMGetUndef(named_struct("prismio.str"));
    pair = LLVMBuildInsertValue(g_builder, pair, data, 0, "");
    pair = LLVMBuildInsertValue(g_builder, pair, word, 1, "");
    return intern_value(pair);
}

// Build the short form: `count` bytes at `base + start`, held in the pair.
//
// **The caller guarantees `count <= 12`.** `strSubstring` in std/string/ tests
// it and takes the allocating path otherwise; putting the test there rather than
// here keeps this straight-line, which is what lets it be worth having at all.
//
// No allocation, no deallocation, and no owner: the result is sixteen bytes of
// value. That is the whole German-string bet, and on a tokenizer it is the
// difference between one malloc and one free per token and none.
//
// The buffer is zeroed before the copy so the bytes past `count` are
// deterministic. Two pairs holding the same text then compare equal as
// integers, which is what a later prefix comparison will rest on -- and it costs
// two stores that the copy immediately overwrites for a full-length string.
int ir_str_inline(const char *base, const char *start, const char *count) {
    LLVMTypeRef i8 = LLVMInt8TypeInContext(g_ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef src = resolve_value(base, "ptr");
    LLVMValueRef off = resolve_value(start, "i32");
    LLVMValueRef n = resolve_value(count, "i32");

    LLVMValueRef buf = str_scratch_slot();
    LLVMValueRef at8 = byte_gep(buf, LLVMConstInt(i32, 8, 0));
    LLVMBuildStore(g_builder, LLVMConstInt(i64, 0, 0), buf);
    LLVMBuildStore(g_builder, LLVMConstInt(i64, 0, 0), at8);

    // The small-copy ladder, in place of a call to libc `memcpy` for a copy of
    // at most twelve bytes.
    //
    // This is the shape musl and Folly both use below their vector thresholds:
    // for a run of `n` bytes, read the first word and the *last* word and store
    // both. The two overlap when `n` is not a whole number of words, so some
    // bytes are written twice -- which is cheaper than the arithmetic and
    // branching needed to avoid it, and is why there are three cases here rather
    // than a loop.
    //
    // **Every load is inside the source range by construction.** `wide` runs only
    // when `n >= 8`, so `[off, off+8)` and `[off+n-8, off+n)` both lie inside
    // `[off, off+n)`; `mid` says the same with four; `tiny` reads only indices 0,
    // `n>>1` and `n-1`, all below `n`. The stores land inside the sixteen-byte
    // scratch for the same reason with `n <= 12` -- the caller's obligation,
    // established by `strSubstring` in std/string/.
    //
    // And the union of what each case writes is exactly `[0, n)`, so the zeroed
    // tail survives: `[0,8) u [n-8,n)` is contiguous for `n <= 12` because
    // `n-8 <= 4`, and likewise for the four-byte case. That matters beyond
    // tidiness -- two equal short strings have to be bit-identical pairs for the
    // comparison fast path to be sound.
    //
    // Blocks built inside a backend entry point are safe here because codegen is
    // alloca-based and emits no PHIs: nothing in the frontend records which block
    // it was in, and the builder is left at the end of an unterminated `done`,
    // which is exactly where the next instruction belongs.
    {
        LLVMBasicBlockRef wide = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cp8");
        LLVMBasicBlockRef try4 = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.try4");
        LLVMBasicBlockRef mid = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cp4");
        LLVMBasicBlockRef try1 = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.try1");
        LLVMBasicBlockRef tiny = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cp1");
        LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(g_ctx, g_function, "str.cpdone");

        LLVMValueRef from = byte_gep(src, off);

        LLVMBuildCondBr(g_builder,
                        LLVMBuildICmp(g_builder, LLVMIntUGE, n, LLVMConstInt(i32, 8, 0), ""),
                        wide, try4);

        LLVMPositionBuilderAtEnd(g_builder, wide);
        {
            LLVMValueRef tail = LLVMBuildSub(g_builder, n, LLVMConstInt(i32, 8, 0), "");
            LLVMValueRef a = LLVMBuildLoad2(g_builder, i64, from, "");
            LLVMValueRef b = LLVMBuildLoad2(g_builder, i64, byte_gep(from, tail), "");
            LLVMBuildStore(g_builder, a, buf);
            LLVMBuildStore(g_builder, b, byte_gep(buf, tail));
            LLVMBuildBr(g_builder, done);
        }

        LLVMPositionBuilderAtEnd(g_builder, try4);
        LLVMBuildCondBr(g_builder,
                        LLVMBuildICmp(g_builder, LLVMIntUGE, n, LLVMConstInt(i32, 4, 0), ""),
                        mid, try1);

        LLVMPositionBuilderAtEnd(g_builder, mid);
        {
            LLVMValueRef tail = LLVMBuildSub(g_builder, n, LLVMConstInt(i32, 4, 0), "");
            LLVMValueRef a = LLVMBuildLoad2(g_builder, i32, from, "");
            LLVMValueRef b = LLVMBuildLoad2(g_builder, i32, byte_gep(from, tail), "");
            LLVMBuildStore(g_builder, a, buf);
            LLVMBuildStore(g_builder, b, byte_gep(buf, tail));
            LLVMBuildBr(g_builder, done);
        }

        LLVMPositionBuilderAtEnd(g_builder, try1);
        LLVMBuildCondBr(g_builder,
                        LLVMBuildICmp(g_builder, LLVMIntUGE, n, LLVMConstInt(i32, 1, 0), ""),
                        tiny, done);

        LLVMPositionBuilderAtEnd(g_builder, tiny);
        {
            LLVMValueRef half = LLVMBuildLShr(g_builder, n, LLVMConstInt(i32, 1, 0), "");
            LLVMValueRef last = LLVMBuildSub(g_builder, n, LLVMConstInt(i32, 1, 0), "");
            LLVMValueRef c0 = LLVMBuildLoad2(g_builder, i8, from, "");
            LLVMValueRef c1 = LLVMBuildLoad2(g_builder, i8, byte_gep(from, half), "");
            LLVMValueRef c2 = LLVMBuildLoad2(g_builder, i8, byte_gep(from, last), "");
            LLVMBuildStore(g_builder, c0, buf);
            LLVMBuildStore(g_builder, c1, byte_gep(buf, half));
            LLVMBuildStore(g_builder, c2, byte_gep(buf, last));
            LLVMBuildBr(g_builder, done);
        }

        LLVMPositionBuilderAtEnd(g_builder, done);
    }

    // data[0..7] become the pair's first field, read as an address only by the
    // long form -- an inline pair's field 0 is never dereferenced, because
    // str_data_ptr selects the scratch copy instead.
    return str_short_pair(buf, at8, n);
}

// Join two to six strings directly into the short representation.
//
// std/string/ proves that the sum is at most twelve before reaching this
// entry point. Keeping the operation in IR is important: a C helper would force
// every `{ptr, i64}` operand through the platform aggregate ABI and return the
// same aggregate through memory, while here LLVM can keep the pair in registers
// and fold literal lengths and copies at the call site.
static int ir_str_inline_concat_n(const char **values, unsigned count) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef buf = str_scratch_slot();
    LLVMValueRef at8 = byte_gep(buf, LLVMConstInt(i32, 8, 0));
    LLVMBuildStore(g_builder, LLVMConstInt(i64, 0, 0), buf);
    LLVMBuildStore(g_builder, LLVMConstInt(i64, 0, 0), at8);

    LLVMValueRef offset = LLVMConstInt(i32, 0, 0);
    for (unsigned i = 0; i < count; i++) {
        LLVMValueRef part = resolve_value(values[i], "struct:prismio.str");
        if (!is_prismio_str(part)) backend_fail("inline concat needs String", values[i]);
        LLVMValueRef word = LLVMBuildExtractValue(g_builder, part, 1, "");
        LLVMValueRef length = LLVMBuildAnd(
            g_builder, LLVMBuildTrunc(g_builder, word, i32, ""),
            LLVMConstInt(i32, 0x7fffffffU, 0), "");
        LLVMValueRef source = coerce_for(part, "ptr");
        LLVMBuildMemCpy(g_builder, byte_gep(buf, offset), 1, source, 1,
                        LLVMBuildZExt(g_builder, length, i64, ""));
        offset = LLVMBuildAdd(g_builder, offset, length, "");
    }

    return str_short_pair(buf, at8, offset);
}

int ir_str_inline_concat2(const char *a, const char *b) {
    const char *values[2] = {a, b};
    return ir_str_inline_concat_n(values, 2);
}

int ir_str_inline_concat3(const char *a, const char *b, const char *c) {
    const char *values[3] = {a, b, c};
    return ir_str_inline_concat_n(values, 3);
}

int ir_str_inline_concat4(const char *a, const char *b, const char *c, const char *d) {
    const char *values[4] = {a, b, c, d};
    return ir_str_inline_concat_n(values, 4);
}

int ir_str_inline_concat5(const char *a, const char *b, const char *c, const char *d,
                          const char *e) {
    const char *values[5] = {a, b, c, d, e};
    return ir_str_inline_concat_n(values, 5);
}

int ir_str_inline_concat6(const char *a, const char *b, const char *c, const char *d,
                          const char *e, const char *f) {
    const char *values[6] = {a, b, c, d, e, f};
    return ir_str_inline_concat_n(values, 6);
}

// Format one 32-bit Int into String's inline pair.
//
// The runtime helper owns the decimal algorithm and writes at most eleven bytes
// into the per-function scratch slot. Keeping pair construction here avoids a
// target-specific C struct-return ABI and lets LLVM capture the bytes in
// registers immediately. The helper zeroes the complete scratch, preserving the
// bitwise-equality invariant used by ir_str_eq.
int ir_str_from_int(const char *value) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(g_ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(g_ctx, 0);

    LLVMValueRef input = coerce_for(resolve_value(value, "i32"), "i32");
    LLVMValueRef buf = str_scratch_slot();
    LLVMTypeRef params[2] = {i32, ptr};
    LLVMTypeRef helper_ty = LLVMFunctionType(i32, params, 2, 0);
    LLVMValueRef helper = LLVMGetNamedFunction(g_module, "str_int_inline_words");
    if (!helper) helper = LLVMAddFunction(g_module, "str_int_inline_words", helper_ty);
    LLVMValueRef args[2] = {input, buf};
    LLVMValueRef n = LLVMBuildCall2(g_builder, helper_ty, helper, args, 2, "");

    LLVMValueRef at8 = byte_gep(buf, LLVMConstInt(i32, 8, 0));
    return str_short_pair(buf, at8, n);
}

int ir_const_str(const char *global_name, int length) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, global_name);
    if (!g) backend_fail("unknown string global", global_name);
    LLVMValueRef fields[2];
    fields[0] = g;
    fields[1] = LLVMConstInt(LLVMInt64TypeInContext(g_ctx),
                             (unsigned long long)length | PRISMIO_STR_BORROWED_TAG, 0);
    return intern_value(LLVMConstNamedStruct(named_struct("prismio.str"), fields, 2));
}

// A module-level `String`, whose initialiser is a constant pair rather than a
// pointer. `ir_global_var` takes its initialiser as *text*, and `{ ptr @x, i64 n }`
// is not something `const_from_text` can parse -- so the constant is built here
// instead of spelled.
void ir_global_str_var(const char *name, const char *str_global, int length) {
    LLVMTypeRef ty = named_struct("prismio.str");
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, name);
    if (!g) g = LLVMAddGlobal(g_module, ty, name);
    LLVMValueRef fields[2];
    if (str_global && *str_global) {
        LLVMValueRef sg = LLVMGetNamedGlobal(g_module, str_global);
        if (!sg) backend_fail("unknown string global", str_global);
        fields[0] = sg;
    } else {
        fields[0] = LLVMConstNull(LLVMPointerTypeInContext(g_ctx, 0));
    }
    // The initialiser is static storage: borrowed, like the literal it is.
    unsigned long long word = (unsigned long long)length;
    if (str_global && *str_global) word |= PRISMIO_STR_BORROWED_TAG;
    fields[1] = LLVMConstInt(LLVMInt64TypeInContext(g_ctx), word, 0);
    LLVMSetInitializer(g, LLVMConstNamedStruct(ty, fields, 2));
}

int ir_string_ptr(const char *global_name) {
    LLVMValueRef g = LLVMGetNamedGlobal(g_module, global_name);
    if (!g) backend_fail("unknown string global", global_name);
    // With opaque pointers the global's address already is the pointer we want.
    return intern_value(g);
}

// Return tracking, the struct/enum/global registries, var types and move/borrow
// state all live in src/symbols/ -- they are compiler bookkeeping shared by both
// backends, not emission state.

// The text backend let the frontend splice arbitrary IR text into the output,
// which is how struct literals, GEPs and array indexing were emitted. There is
// no way to honour that here, and quietly ignoring it would produce a module
// missing whole instructions. Fail loudly instead: every remaining caller is a
// site that still needs migrating to a typed builder above.
void ir_append(const char *text) {
    backend_fail("ir_append() has no meaning in the LLVM API backend; "
                 "migrate this call site to a typed builder",
                 text);
}

void ir_append_line(const char *text) { ir_append(text); }

void ir_comment(const char *text) { (void)text; /* comments have no IR representation */ }
void ir_blank_line(void) { /* formatting only */ }

// Debug information (DWARF)
// `prismio build <src> -g` puts a DICompileUnit, a DISubprogram per source
// function, a line table, and a DILocalVariable per binding into the module.
// clang then emits DWARF from them; no `-g` is passed to clang, because for an
// LLVM IR input the module's own metadata is what drives emission.
// Everything here is off unless the frontend calls ir_debug_begin(). A release
// build takes not one branch differently, which is why -g could land without
// moving a byte of anyone's output.
// The rule this section is written around: **never emit a location that is
// wrong.** A debugger that says "no location for x" sends the reader to a print
// statement. A debugger that says "x is at frame offset 12" when x is at 16
// sends the reader after a bug that does not exist. So every entry point below
// has an "I cannot answer that" path, and takes it:
//   - an unregistered file id, or a line of 0 (a node the parser synthesised
//     rather than read), emits no location and leaves the previous one standing;
//   - a function whose declaration has no readable span gets no DISubprogram at
//     all, so nothing inside it claims a line;
//   - a local whose alloca this layer cannot name gets no variable entry;
//   - a struct is described only when its exact byte layout is known, and a
//     field the hot/cold split moved out of the record is described where it
//     really is (behind the link pointer) rather than at a made-up offset.
// Three things Prismio makes harder than C does, and what is done about each.
// **1. AIF's T0 hoists an allocation into an alloca in the entry block**, and
// one slot serves every iteration of the loop that declares it. The DWARF is
// still true: the variable's storage *is* that slot, and its DILexicalBlock
// bounds it to the block that declares it, exactly as a C loop-body local is
// bounded. What DWARF cannot say -- and what this does not pretend to say -- is
// that a pointer to a T0 object read in iteration 1 names iteration 2's object
// afterwards. That is a property of the promotion, not of the location, and
// docs/DEBUGGING.md is where it is written down.
// **2. An arena-placed value has no individual lifetime.** Its slot is a
// pointer, and the pointer is right for as long as the binding is in scope; the
// storage behind it dies with the enclosing region, all at once. Scoping covers
// the binding. It does not cover a pointer copied out of the region, and DWARF
// has no way to express "valid until this other PC" for a heap object. Again
// documented rather than approximated.
// **3. A field may not be where the source says it is.** LAYOUT 7.2 permutes
// field order and LAYOUT 6 can move the tail of a record into a separate cold
// block. Member offsets here are therefore never computed from the declaration
// -- they come from LLVMOffsetOfElement over the struct LLVM actually built, so
// a permutation is described rather than papered over, and a split type is
// described as what it is: a hot record with a `__cold` pointer, and a second
// composite behind it.
// Why a -g build pins the module's data layout
// A module with no `target datalayout` is laid out by LLVM's *default*
// specification, in which i64 has a 4-byte ABI alignment. `{ i32, i64 }` is 12
// bytes there and 16 on every target this compiler supports, so member offsets
// read from the default would be four bytes out on the first 64-bit field of
// every struct that has one. clang would then lay the object out its own way and
// the DWARF would point into the middle of a field. So -g asks the host target
// machine for its layout and writes it onto the module, which is what clang does
// for a C translation unit and for the same reason. A module that already has a
// layout keeps it -- nothing sets one today, but a cross-target build would.

#ifdef PRISMIO_DWARF

// From src/common/source_files.psm. A file id on an AST node indexes that registry; the path
// is what a DIFile needs. diag_file_count() is the difference between "file 7"
// and "there is no file 7" -- without it an out-of-range id renders as
// "<unknown>", which is a filename a debugger would go looking for.
int diag_file_count(void);
const char *diag_file_path_cstr(int file);

// From program_support.c, for DW_AT_comp_dir. A source path reaches the
// compiler as the user typed it, so it is usually relative, and a debugger
// resolves a relative DW_AT_name against the compilation directory.
char *current_directory(void);
// Its result is an `rt_base_alloc` block, so it is released through the seam, not
// libc `free`. Declared here for the same reason as `current_directory`: this file
// does not include prismio_runtime.h.
void rt_free(void *p);

// From src/symbols/type_registry.psm. The field *names* of a registered struct, in the order they
// were registered -- which generateStructDecl guarantees is the physical order
// the layout search chose, not the declaration order.
int ir_get_struct_field_count_cstr(const char *struct_name);
const char *ir_get_struct_field_name_at_cstr(const char *struct_name, int index);
const char *ir_get_struct_field_type_at_cstr(const char *struct_name, int index);
int ir_is_struct_type_name_cstr(const char *name);

// Same file. `ir_named_type_kind_cstr` is how a struct is told from an enum: guessing
// from the name is wrong, because `TokenType` is an enum and does not look like
// one. 1 = struct, 2 = enum, 0 = not a declared type.
int ir_named_type_kind_cstr(const char *name);
int ir_get_enum_variant_count_cstr(const char *enum_name);
const char *ir_get_enum_variant_name_at_cstr(const char *enum_name, int index);
int64_t ir_get_enum_variant_value_at_cstr(const char *enum_name, int index);
const char *ir_enum_repr_key_cstr(const char *enum_name);
int ir_enum_repr_unsigned_cstr(const char *enum_name);

// DWARF base-type encodings. llvm-c/DebugInfo.h types LLVMDWARFTypeEncoding as a
// bare `unsigned` and defines no constants for it, so these are DWARF 5 table
// 7.11 verbatim rather than something LLVM would check.
#define PRISMIO_DW_ATE_boolean 0x02
#define PRISMIO_DW_ATE_float 0x04
#define PRISMIO_DW_ATE_signed 0x05
#define PRISMIO_DW_ATE_unsigned 0x07
#define PRISMIO_DW_ATE_signed_char 0x06
#define PRISMIO_DW_TAG_structure_type 0x13

#define MAX_DI_SCOPES 64
#define MAX_DI_TYPES 512
#define MAX_DI_SCOPE_FILES 128

static LLVMDIBuilderRef g_di;
static LLVMMetadataRef g_di_cu;
// One DIFile per frontend file id, grown on demand: the ids count every file this
// process has read, so a project's later targets start past its earlier ones'. A
// fixed 256 left them with a line and no file, which the verifier rejects.
static LLVMMetadataRef *g_di_files;
static int g_di_file_capacity;
static LLVMTargetDataRef g_di_layout;
static LLVMMetadataRef g_di_empty_expr;
static char g_di_dir[1024];

// The open scope chain: [0] is the subprogram, the rest are lexical blocks. A
// depth of 0 means no function with debug info is open, and every entry point
// below is a no-op in that state -- which is how a generated function
// (__aif_release_T, an extern stub, the workload driver) ends up with no line
// information rather than with a made-up one.
typedef struct {
    LLVMMetadataRef scope;
    int file; // the frontend file id this scope's DIFile came from
} DIScope;
static DIScope g_di_scopes[MAX_DI_SCOPES];
static int g_di_depth;

// A DILocation carries no file of its own: it inherits the file of its scope.
// So a statement whose file differs from the function around it would be
// attributed to the function's file -- a wrong answer rather than a missing one.
// DILexicalBlockFile is the mechanism for exactly that (it is what `#line`
// lowers to); these are the ones already built.
//
// **Nothing in the tree reaches this today**, and that was checked rather than
// assumed: no program in tests/ or the retired corpus emits a DILexicalBlockFile,
// because resolveImports flattens files without moving nodes between them and a
// monomorphised clone keeps its template's file on both the body and the
// function. It is kept because the alternative is not "no code" but "a silently
// wrong file", and the first pass that copies an AST node across a file boundary
// would introduce that without failing anything.
typedef struct {
    LLVMMetadataRef scope;
    int file;
    LLVMMetadataRef derived;
} DIScopeFile;
static DIScopeFile g_di_scope_files[MAX_DI_SCOPE_FILES];
static int g_di_scope_file_count;

typedef struct {
    char key[NAME_LEN];
    LLVMMetadataRef type;
} DITypeEntry;
static DITypeEntry g_di_types[MAX_DI_TYPES];
static int g_di_type_count;

// Where each struct was declared. Kept here rather than derived, because the
// backend's struct table holds a layout and no provenance -- and a composite
// attributed to the wrong file is the same class of wrong answer as a member at
// the wrong offset. A type nobody registered gets no DW_AT_decl_file at all.
typedef struct {
    char name[NAME_LEN];
    int file;
    int line;
} DIStructSite;
static DIStructSite *g_di_struct_sites;
static int g_di_struct_site_count;
static int g_di_struct_site_capacity;

// The same, for enums. A separate table rather than a shared one keyed by kind:
// the two are looked up by different code and a name can only be one of them,
// so sharing would buy nothing and cost a kind check on every lookup.
static DIStructSite *g_di_enum_sites;
static int g_di_enum_site_count;
static int g_di_enum_site_capacity;

// The source-level type name of one field, for the same reason a local has one:
// The type registry stores the *storage* key, and String, List<T>, [T], `T?` and every
// struct are all `ptr` there. Without this a struct's String field reads as an
// anonymous address instead of printing its characters.
//
// Its own table rather than a fourth argument to ir_register_struct_field: that
// function is called by the pinned seed's IR, and changing its arity would
// mean the seed could no longer link.
typedef struct {
    char owner[NAME_LEN];
    char field[NAME_LEN];
    char type[NAME_LEN];
} DIFieldType;
static DIFieldType *g_di_field_types;
static int g_di_field_type_count;
static int g_di_field_type_capacity;

static const char *di_field_type_name(const char *owner, const char *field) {
    for (int i = 0; i < g_di_field_type_count; i++) {
        if (strcmp(g_di_field_types[i].owner, owner) == 0
            && strcmp(g_di_field_types[i].field, field) == 0) {
            return g_di_field_types[i].type;
        }
    }
    return NULL;
}

void ir_debug_field_type(const char *owner, const char *field, const char *type_name) {
    if (!g_di) return;
    grow_table((void **)&g_di_field_types, &g_di_field_type_capacity,
               g_di_field_type_count, sizeof(DIFieldType), 1024,
               "the debug field type table");
    snprintf(g_di_field_types[g_di_field_type_count].owner, NAME_LEN, "%s", owner);
    snprintf(g_di_field_types[g_di_field_type_count].field, NAME_LEN, "%s", field);
    snprintf(g_di_field_types[g_di_field_type_count].type, NAME_LEN, "%s", type_name);
    g_di_field_type_count++;
}

int ir_debug_enabled(void) { return g_di != NULL; }

void ir_debug_location(int file_id, int line, int col);

// The declared signature, buffered between ir_function_begin and
// ir_function_body_start.
//
// It exists because the LLVM function type is not enough. Everything with an
// address is `ptr` there -- a String, a List, a Point, an opaque extern return --
// so a signature read off it says `void *` five times where the source said five
// different things. The frontend knows which is which and says so here; slot 0
// is the return.
//
// Only used when the count matches what LLVM built. It will not match for main,
// whose real argc/argv are prepended by codegen, and a mismatch means the two
// have gone out of step -- in which case the storage types are still true, just
// coarser, and that is what gets emitted.
static char g_di_sig_key[MAX_PENDING_PARAMS + 1][NAME_LEN];
static char g_di_sig_name[MAX_PENDING_PARAMS + 1][NAME_LEN];
static int g_di_sig_count;

static void sig_push(const char *key, const char *name) {
    if (g_di_sig_count > MAX_PENDING_PARAMS) return;
    snprintf(g_di_sig_key[g_di_sig_count], NAME_LEN, "%s", key ? key : "");
    snprintf(g_di_sig_name[g_di_sig_count], NAME_LEN, "%s", name ? name : "");
    g_di_sig_count++;
}

void ir_debug_signature(const char *ret_key, const char *ret_name) {
    if (!g_di) return;
    g_di_sig_count = 0;
    sig_push(ret_key, ret_name);
}

void ir_debug_signature_param(const char *key, const char *name) {
    if (!g_di || g_di_sig_count == 0) return;
    sig_push(key, name);
}

static LLVMMetadataRef di_file(int file_id) {
    if (!g_di) return NULL;
    if (file_id < 0 || file_id >= diag_file_count()) return NULL;
    if (file_id >= g_di_file_capacity) {
        int capacity = diag_file_count() + 64;
        LLVMMetadataRef *grown = (LLVMMetadataRef *)calloc((size_t)capacity, sizeof(*grown));
        if (!grown) backend_fail("-g: out of memory", NULL);
        if (g_di_file_capacity) {
            memcpy(grown, g_di_files, (size_t)g_di_file_capacity * sizeof(*grown));
        }
        tmp_free(g_di_files);
        g_di_files = grown;
        g_di_file_capacity = capacity;
    }
    if (g_di_files[file_id]) return g_di_files[file_id];

    const char *path = diag_file_path_cstr(file_id);
    g_di_files[file_id] = LLVMDIBuilderCreateFile(g_di, path, strlen(path),
                                                  g_di_dir, strlen(g_di_dir));
    return g_di_files[file_id];
}

// Types
//
// Two facts are needed per binding and the frontend has one of each: the
// *storage* key it already passes to every builder here ("i32", "ptr",
// "struct:Foo"), which is authoritative about size, and the source-level type
// name sema recorded ("Int", "String", "Point"), which is what the reader typed.
// The key decides the shape; the name only refines a pointer, and only when the
// two agree about there being a pointer.

static LLVMMetadataRef di_cached(const char *key) {
    for (int i = 0; i < g_di_type_count; i++) {
        if (strcmp(g_di_types[i].key, key) == 0) return g_di_types[i].type;
    }
    return NULL;
}

static LLVMMetadataRef di_cache(const char *key, LLVMMetadataRef type) {
    if (g_di_type_count >= MAX_DI_TYPES) return type;
    strncpy(g_di_types[g_di_type_count].key, key, NAME_LEN - 1);
    g_di_types[g_di_type_count].key[NAME_LEN - 1] = '\0';
    g_di_types[g_di_type_count].type = type;
    g_di_type_count++;
    return type;
}

static LLVMMetadataRef di_basic(const char *name, uint64_t bits, unsigned encoding) {
    LLVMMetadataRef hit = di_cached(name);
    if (hit) return hit;
    return di_cache(name, LLVMDIBuilderCreateBasicType(g_di, name, strlen(name),
                                                       bits, encoding, LLVMDIFlagZero));
}

// An address whose pointee this layer will not claim to know. Not a lie and not
// nothing: the reader still gets the address, which is what a `ptr` is.
static LLVMMetadataRef di_opaque_ptr(void) {
    LLVMMetadataRef hit = di_cached("$ptr");
    if (hit) return hit;
    return di_cache("$ptr", LLVMDIBuilderCreatePointerType(g_di, NULL, 64, 0, 0, "", 0));
}

static LLVMMetadataRef di_struct_type(const char *name);
static LLVMMetadataRef di_enum_type(const char *name);

// `struct:Foo` in a local's slot means a *pointer* to Foo -- storageType()
// collapses it before the alloca is made -- so the pointee is looked up and the
// pointer built around it.
static LLVMMetadataRef di_pointer_to(const char *pointee_key, LLVMMetadataRef pointee) {
    char key[NAME_LEN];
    snprintf(key, sizeof(key), "$p:%s", pointee_key);
    LLVMMetadataRef hit = di_cached(key);
    if (hit) return hit;
    if (!pointee) return di_opaque_ptr();
    return di_cache(key, LLVMDIBuilderCreatePointerType(g_di, pointee, 64, 0, 0, "", 0));
}

// The fat String, described as the pair it is rather than as an address.
//
// This has to exist as its own case. `struct:prismio.str` answers the generic
// `struct:` test below, which looks the name up among the *frontend's* structs,
// finds nothing -- `prismio.str` is codegen's own type and was never registered
// -- and falls back to an opaque pointer. A debugger then reads eight bytes of a
// sixteen-byte value and calls it an address, which is worse than saying nothing.
//
// The pointer half keeps the lowercase `char` pointee, for the reason spelled
// out under `ptr` below: lldb picks its summary from the base type's *name*, so
// this is what still makes the characters print. It moved from the String itself
// to the String's first member when the representation changed, and it is the
// same statement of fact -- the buffer is NUL-terminated (FFI 7.1).
//
// Sizes and offsets come from the pinned layout, not from constants, so a
// cross build describes the target's pair and not the host's.
static LLVMMetadataRef di_string_type(void) {
    LLVMMetadataRef hit = di_cached("$str");
    if (hit) return hit;
    if (!g_di_layout) return NULL;

    LLVMTypeRef ty = named_struct("prismio.str");
    LLVMTypeRef half[2] = { LLVMStructGetTypeAtIndex(ty, 0),
                            LLVMStructGetTypeAtIndex(ty, 1) };
    LLVMMetadataRef fty[2] = {
        di_pointer_to("$char", di_basic("char", 8, PRISMIO_DW_ATE_signed_char)),
        di_basic("I64", 64, PRISMIO_DW_ATE_signed)
    };
    const char *fname[2] = { "ptr", "len" };

    LLVMMetadataRef members[2];
    for (unsigned i = 0; i < 2; i++) {
        members[i] = LLVMDIBuilderCreateMemberType(
            g_di, g_di_cu, fname[i], strlen(fname[i]), NULL, 0,
            LLVMABISizeOfType(g_di_layout, half[i]) * 8,
            LLVMABIAlignmentOfType(g_di_layout, half[i]) * 8,
            LLVMOffsetOfElement(g_di_layout, ty, i) * 8,
            LLVMDIFlagZero, fty[i]);
    }

    return di_cache("$str", LLVMDIBuilderCreateStructType(
        g_di, g_di_cu, "String", 6, NULL, 0,
        LLVMABISizeOfType(g_di_layout, ty) * 8,
        LLVMABIAlignmentOfType(g_di_layout, ty) * 8,
        LLVMDIFlagZero, NULL, members, 2, 0, NULL, "", 0));
}

// M4.1's value aggregate. Like String, Slice<T> is a compiler-owned named type
// rather than a source struct and must be described before the generic
// `struct:` path mistakes it for a pointer to an unknown declaration.
static LLVMMetadataRef di_slice_type(void) {
    LLVMMetadataRef hit = di_cached("$slice");
    if (hit) return hit;
    if (!g_di_layout) return NULL;

    LLVMTypeRef ty = named_struct("prismio.slice");
    LLVMTypeRef half[3] = { LLVMStructGetTypeAtIndex(ty, 0),
                            LLVMStructGetTypeAtIndex(ty, 1),
                            LLVMStructGetTypeAtIndex(ty, 2) };
    LLVMMetadataRef fty[3] = {
        di_opaque_ptr(),
        di_basic("Int", 32, PRISMIO_DW_ATE_signed),
        di_basic("Int", 32, PRISMIO_DW_ATE_signed)
    };
    const char *fname[3] = { "handle", "offset", "length" };

    LLVMMetadataRef members[3];
    for (unsigned i = 0; i < 3; i++) {
        members[i] = LLVMDIBuilderCreateMemberType(
            g_di, g_di_cu, fname[i], strlen(fname[i]), NULL, 0,
            LLVMABISizeOfType(g_di_layout, half[i]) * 8,
            LLVMABIAlignmentOfType(g_di_layout, half[i]) * 8,
            LLVMOffsetOfElement(g_di_layout, ty, i) * 8,
            LLVMDIFlagZero, fty[i]);
    }

    return di_cache("$slice", LLVMDIBuilderCreateStructType(
        g_di, g_di_cu, "Slice", 5, NULL, 0,
        LLVMABISizeOfType(g_di_layout, ty) * 8,
        LLVMABIAlignmentOfType(g_di_layout, ty) * 8,
        LLVMDIFlagZero, NULL, members, 3, 0, NULL, "", 0));
}

static LLVMMetadataRef di_type_for(const char *key, const char *name);

// A `[T]` view as the debugger sees it: the elements' address and their count.
static LLVMMetadataRef di_array_view_type(void) {
    LLVMMetadataRef hit = di_cached("$arrayview");
    if (hit) return hit;
    if (!g_di_layout) return NULL;

    LLVMTypeRef ty = named_struct("prismio.view");
    LLVMMetadataRef fty[2] = {
        di_opaque_ptr(),
        di_basic("Int", 32, PRISMIO_DW_ATE_signed)
    };
    const char *fname[2] = { "data", "length" };

    LLVMMetadataRef members[2];
    for (unsigned i = 0; i < 2; i++) {
        LLVMTypeRef half = LLVMStructGetTypeAtIndex(ty, i);
        members[i] = LLVMDIBuilderCreateMemberType(
            g_di, g_di_cu, fname[i], strlen(fname[i]), NULL, 0,
            LLVMABISizeOfType(g_di_layout, half) * 8,
            LLVMABIAlignmentOfType(g_di_layout, half) * 8,
            LLVMOffsetOfElement(g_di_layout, ty, i) * 8,
            LLVMDIFlagZero, fty[i]);
    }

    return di_cache("$arrayview", LLVMDIBuilderCreateStructType(
        g_di, g_di_cu, "Array", 5, NULL, 0,
        LLVMABISizeOfType(g_di_layout, ty) * 8,
        LLVMABIAlignmentOfType(g_di_layout, ty) * 8,
        LLVMDIFlagZero, NULL, members, 2, 0, NULL, "", 0));
}

// A scalar's `T?` as the debugger sees it: `present` and `value`, named from the
// source type when the frontend sent one (`Int?`).
static LLVMMetadataRef di_value_optional_type(const char *key, const char *name) {
    LLVMMetadataRef hit = di_cached(key);
    if (hit) return hit;
    if (!g_di_layout) return NULL;

    LLVMTypeRef ty = type_from_key(key);
    LLVMMetadataRef fty[2] = {
        di_basic("Bool", 8, PRISMIO_DW_ATE_boolean),
        di_type_for(key + 4, NULL)
    };
    if (!fty[1]) return NULL;
    const char *fname[2] = { "present", "value" };

    LLVMMetadataRef members[2];
    for (unsigned i = 0; i < 2; i++) {
        LLVMTypeRef field = LLVMStructGetTypeAtIndex(ty, i);
        members[i] = LLVMDIBuilderCreateMemberType(
            g_di, g_di_cu, fname[i], strlen(fname[i]), NULL, 0,
            LLVMABISizeOfType(g_di_layout, field) * 8,
            LLVMABIAlignmentOfType(g_di_layout, field) * 8,
            LLVMOffsetOfElement(g_di_layout, ty, i) * 8,
            LLVMDIFlagZero, fty[i]);
    }

    const char *label = (name && *name) ? name : "Optional";
    return di_cache(key, LLVMDIBuilderCreateStructType(
        g_di, g_di_cu, label, strlen(label), NULL, 0,
        LLVMABISizeOfType(g_di_layout, ty) * 8,
        LLVMABIAlignmentOfType(g_di_layout, ty) * 8,
        LLVMDIFlagZero, NULL, members, 2, 0, NULL, "", 0));
}

static LLVMMetadataRef di_data_element_type(void) {
    LLVMMetadataRef hit = di_cached("$data_element");
    if (hit) return hit;
    if (!g_di_layout) return NULL;

    LLVMTypeRef ty = named_struct("prismio.data_element");
    LLVMTypeRef half[2] = { LLVMStructGetTypeAtIndex(ty, 0),
                            LLVMStructGetTypeAtIndex(ty, 1) };
    LLVMMetadataRef fty[2] = {
        di_opaque_ptr(),
        di_basic("Int", 32, PRISMIO_DW_ATE_signed)
    };
    const char *fname[2] = { "view", "index" };

    LLVMMetadataRef members[2];
    for (unsigned i = 0; i < 2; i++) {
        members[i] = LLVMDIBuilderCreateMemberType(
            g_di, g_di_cu, fname[i], strlen(fname[i]), NULL, 0,
            LLVMABISizeOfType(g_di_layout, half[i]) * 8,
            LLVMABIAlignmentOfType(g_di_layout, half[i]) * 8,
            LLVMOffsetOfElement(g_di_layout, ty, i) * 8,
            LLVMDIFlagZero, fty[i]);
    }

    return di_cache("$data_element", LLVMDIBuilderCreateStructType(
        g_di, g_di_cu, "DataElement", 11, NULL, 0,
        LLVMABISizeOfType(g_di_layout, ty) * 8,
        LLVMABIAlignmentOfType(g_di_layout, ty) * 8,
        LLVMDIFlagZero, NULL, members, 2, 0, NULL, "", 0));
}

// The storage key alone. `name` refines only the pointer case, and only towards
// something this layer can show to be true.
static LLVMMetadataRef di_type_for(const char *key, const char *name) {
    if (!key || !*key) return NULL;
    if (strcmp(key, "void") == 0) return NULL;
    if (strcmp(key, "i1") == 0) return di_basic("Bool", 8, PRISMIO_DW_ATE_boolean);
    if (strcmp(key, "i8") == 0) return di_basic("Char", 8, PRISMIO_DW_ATE_signed_char);
    if (strcmp(key, "i16") == 0) return di_basic("I16", 16, PRISMIO_DW_ATE_signed);
    if (strcmp(key, "i32") == 0) {
        // Every Prismio enum lowers to i32, so the storage key alone cannot tell
        // `NodeKind` from `Int` -- only the source-level name can, and only when
        // the frontend had one to send. With it, `p kind` prints STRUCT_DECL
        // instead of 12, which on a compiler written around NodeKind, TypeKind
        // and TokenType is most of what a debugger is for.
        if (name && *name && ir_named_type_kind_cstr(name) == 2) {
            LLVMMetadataRef e = di_enum_type(name);
            if (e) return e;
        }
        return di_basic("Int", 32, PRISMIO_DW_ATE_signed);
    }
    if (strcmp(key, "i64") == 0) return di_basic("I64", 64, PRISMIO_DW_ATE_signed);
    if (strcmp(key, "double") == 0) return di_basic("Float", 64, PRISMIO_DW_ATE_float);
    if (strcmp(key, "float") == 0) return di_basic("F32", 32, PRISMIO_DW_ATE_float);
    if (strcmp(key, "half") == 0) return di_basic("F16", 16, PRISMIO_DW_ATE_float);
    if (strcmp(key, "bfloat") == 0) return di_basic("BF16", 16, PRISMIO_DW_ATE_float);
    if (strcmp(key, "fp128") == 0) return di_basic("F128", 128, PRISMIO_DW_ATE_float);
    // `Int<24>` and the other widths with no name of their own. The key does not
    // say signed or unsigned, so the debugger sees the signed reading.
    unsigned wide_bits = key_int_width(key);
    if (wide_bits) {
        char label[32];
        snprintf(label, sizeof(label), "Int<%u>", wide_bits);
        return di_basic(label, wide_bits, PRISMIO_DW_ATE_signed);
    }

    // Before the generic struct case: a String is a value, not an address of one.
    if (strcmp(key, "struct:prismio.str") == 0) return di_string_type();
    if (strcmp(key, "struct:prismio.slice") == 0) return di_slice_type();
    if (strcmp(key, "struct:prismio.view") == 0) return di_array_view_type();
    if (strcmp(key, "struct:prismio.data_element") == 0) return di_data_element_type();
    if (strncmp(key, "struct:", 7) == 0) {
        return di_pointer_to(key + 7, di_struct_type(key + 7));
    }
    if (strcmp(key, "ptrptr") == 0) return di_pointer_to("$ptr", di_opaque_ptr());

    // An array field is the struct's own storage, so it is described as the
    // elements it holds. The element is named by its storage key alone: a `U8`
    // shows as `Char`, as an `i8` binding does.
    if (strncmp(key, "arr:", 4) == 0) {
        LLVMMetadataRef hit = di_cached(key);
        if (hit) return hit;
        LLVMMetadataRef elem = di_type_for(strchr(key + 4, ':') + 1, NULL);
        if (!elem || !g_di_layout) return NULL;
        LLVMTypeRef arr = type_from_key(key);
        LLVMMetadataRef range =
            LLVMDIBuilderGetOrCreateSubrange(g_di, 0, (int64_t)LLVMGetArrayLength2(arr));
        return di_cache(key, LLVMDIBuilderCreateArrayType(
            g_di, LLVMABISizeOfType(g_di_layout, arr) * 8,
            LLVMABIAlignmentOfType(g_di_layout, arr) * 8, elem, &range, 1));
    }

    if (strncmp(key, "opt:", 4) == 0) return di_value_optional_type(key, name);

    if (strcmp(key, "ptr") == 0) {
        // A Prismio String is a NUL-terminated char* -- str_concat, str_equals
        // and every runtime string function treat it as one -- so saying `char *`
        // is a statement of fact, and it is what makes a debugger print the
        // contents instead of the address.
        if (name && strcmp(name, "String") == 0) {
            // Lowercase `char`, and the case is load-bearing rather than a
            // style choice. lldb auto-prints a `char *` as its characters and
            // prints a `signed char *` as an address, and it decides which by
            // the base type's *name*: with "Char" here, `frame variable s`
            // rendered `(signed char *) 0x1000042fc` and docs/DEBUGGING.md's
            // promise that a String prints its contents was false. Measured
            // both ways on lldb 22.1.8.
            //
            // Only the String pointee. An `i8` binding is Prismio's `Char` and
            // keeps that name below, because it is a Char and not a C char.
            return di_pointer_to("$char", di_basic("char", 8, PRISMIO_DW_ATE_signed_char));
        }
        // A struct-typed binding whose key was already collapsed to `ptr`.
        if (name && *name && ir_is_struct_type_name_cstr(name)) {
            return di_pointer_to(name, di_struct_type(name));
        }
        // A List, an Optional, an array, an opaque extern return. Each is an
        // address of something this layer has no layout for.
        return di_opaque_ptr();
    }
    return NULL;
}

// The same mapping driven by what LLVM built rather than by what the frontend
// said. Used for a function's signature, where the storage types are all this
// layer has and all a DWARF consumer needs.
static LLVMMetadataRef di_type_for_llvm(LLVMTypeRef ty) {
    switch (LLVMGetTypeKind(ty)) {
    case LLVMVoidTypeKind: return NULL;
    case LLVMDoubleTypeKind: return di_type_for("double", NULL);
    case LLVMFloatTypeKind: return di_type_for("float", NULL);
    case LLVMHalfTypeKind: return di_type_for("half", NULL);
    case LLVMBFloatTypeKind: return di_type_for("bfloat", NULL);
    case LLVMFP128TypeKind: return di_type_for("fp128", NULL);
    case LLVMPointerTypeKind: return di_opaque_ptr();
    case LLVMIntegerTypeKind: {
        char key[16];
        snprintf(key, sizeof(key), "i%u", LLVMGetIntTypeWidth(ty));
        return di_type_for(key, NULL);
    }
    default: return NULL;
    }
}

// The composite for a registered struct, built from the type LLVM really
// created rather than from the declaration.
//
// The field *names* come from src/symbols/type_registry.psm in registration order, and
// generateStructDecl registers them in the physical order aif_layout_field
// chose -- so index i is the same field in both, and a permuted layout is
// described correctly without this having to know a search ran.
//
// A split type is the case worth reading. The hot record is `hot_count` fields
// plus a link pointer; the rest live in a separate `Foo.cold` allocation. There
// is no offset in the hot record that names a cold field, so none is invented:
// the composite gets its hot members, a `__cold` member for the link, and a
// second composite for what the link points at. `p obj->__cold->field` is a
// longer thing to type than `p obj->field`, and it is the truth.
// DW_TAG_enumeration_type: the name, and every enumerator with its value.
//
// Enums lower to i32 and every variant's value is one, so the size is fixed and
// there is no layout to read -- which is why this needs none of the machinery
// di_struct_type does, and no replaceable placeholder either: an enumerator
// cannot refer back to its own type.
//
// An enum with no registered variants gets no type rather than an empty one. A
// DW_TAG_enumeration_type with no enumerators tells a debugger the value has a
// name it cannot find, which reads worse than plain `Int`.
static LLVMMetadataRef di_enum_type(const char *name) {
    char key[NAME_LEN];
    snprintf(key, sizeof(key), "$e:%s", name);
    LLVMMetadataRef hit = di_cached(key);
    if (hit) return hit;

    int total = ir_get_enum_variant_count_cstr(name);
    if (total <= 0) return NULL;
    if (total > 512) total = 512;

    LLVMMetadataRef site_file = NULL;
    unsigned site_line = 0;
    for (int i = 0; i < g_di_enum_site_count; i++) {
        if (strcmp(g_di_enum_sites[i].name, name) != 0) continue;
        site_file = di_file(g_di_enum_sites[i].file);
        if (g_di_enum_sites[i].line > 0) site_line = (unsigned)g_di_enum_sites[i].line;
        break;
    }

    LLVMMetadataRef *values =
        (LLVMMetadataRef *)malloc(sizeof(LLVMMetadataRef) * (size_t)total);
    if (!values) return NULL;
    // The width an enum is stored at; an enum with no stated representation is
    // the i32 it has always been.
    const char *repr_key = ir_enum_repr_key_cstr(name);
    unsigned repr_bits = (*repr_key == 'i') ? (unsigned)atoi(repr_key + 1) : 32;
    int repr_unsigned = ir_enum_repr_unsigned_cstr(name);
    char repr_name[16];
    if (*repr_key) snprintf(repr_name, sizeof(repr_name), "%s%u", repr_unsigned ? "UInt" : "Int", repr_bits);
    else snprintf(repr_name, sizeof(repr_name), "Int");

    unsigned count = 0;
    for (int i = 0; i < total; i++) {
        const char *vname = ir_get_enum_variant_name_at_cstr(name, i);
        if (!vname || !*vname) continue;
        values[count++] = LLVMDIBuilderCreateEnumerator(
            g_di, vname, strlen(vname),
            ir_get_enum_variant_value_at_cstr(name, i), repr_unsigned);
    }

    LLVMMetadataRef type = NULL;
    if (count > 0) {
        type = LLVMDIBuilderCreateEnumerationType(
            g_di, g_di_cu, name, strlen(name), site_file, site_line,
            repr_bits, repr_bits, values, count,
            di_basic(repr_name, repr_bits,
                     repr_unsigned ? PRISMIO_DW_ATE_unsigned : PRISMIO_DW_ATE_signed));
    }
    tmp_free(values);
    if (!type) return NULL;
    return di_cache(key, type);
}

static LLVMMetadataRef di_struct_type(const char *name) {
    char key[NAME_LEN];
    snprintf(key, sizeof(key), "$s:%s", name);
    LLVMMetadataRef hit = di_cached(key);
    if (hit) return hit;

    StructType *s = NULL;
    for (int i = 0; i < g_struct_count; i++) {
        if (strcmp(g_structs[i].name, name) == 0) { s = &g_structs[i]; break; }
    }
    if (!s || !g_di_layout || LLVMIsOpaqueStruct(s->type)) return NULL;

    LLVMMetadataRef site_file = NULL;
    unsigned site_line = 0;
    for (int i = 0; i < g_di_struct_site_count; i++) {
        if (strcmp(g_di_struct_sites[i].name, name) != 0) continue;
        site_file = di_file(g_di_struct_sites[i].file);
        if (g_di_struct_sites[i].line > 0) site_line = (unsigned)g_di_struct_sites[i].line;
        break;
    }

    // Cached before the members are built: a struct that contains a pointer to
    // its own type would otherwise recurse forever.
    LLVMMetadataRef placeholder = LLVMDIBuilderCreateReplaceableCompositeType(
        g_di, PRISMIO_DW_TAG_structure_type, name, strlen(name), g_di_cu,
        site_file, site_line, 0, 0, 0, LLVMDIFlagZero, "", 0);
    di_cache(key, placeholder);

    int total = ir_get_struct_field_count_cstr(name);
    int hot = s->hot_count > 0 ? s->hot_count : total;

    LLVMMetadataRef members[66];
    unsigned count = 0;
    for (int i = 0; i < hot && i < total && count < 64; i++) {
        const char *fname = ir_get_struct_field_name_at_cstr(name, i);
        const char *ftype = ir_get_struct_field_type_at_cstr(name, i);
        LLVMMetadataRef fty = di_type_for(ftype, di_field_type_name(name, fname));
        if (!fty) continue;
        LLVMTypeRef llvm_field = LLVMStructGetTypeAtIndex(s->type, (unsigned)i);
        members[count++] = LLVMDIBuilderCreateMemberType(
            g_di, placeholder, fname, strlen(fname), site_file, 0,
            LLVMABISizeOfType(g_di_layout, llvm_field) * 8,
            LLVMABIAlignmentOfType(g_di_layout, llvm_field) * 8,
            LLVMOffsetOfElement(g_di_layout, s->type, (unsigned)i) * 8,
            LLVMDIFlagZero, fty);
    }

    if (s->hot_count > 0 && s->cold && count < 65) {
        char cold_name[NAME_LEN];
        snprintf(cold_name, sizeof(cold_name), "%s.cold", name);
        LLVMMetadataRef cold_members[64];
        unsigned cold_count = 0;
        for (int i = hot; i < total && cold_count < 64; i++) {
            const char *fname = ir_get_struct_field_name_at_cstr(name, i);
            const char *ftype = ir_get_struct_field_type_at_cstr(name, i);
            LLVMMetadataRef fty = di_type_for(ftype, di_field_type_name(name, fname));
            if (!fty) continue;
            LLVMTypeRef llvm_field = LLVMStructGetTypeAtIndex(s->cold, (unsigned)(i - hot));
            cold_members[cold_count++] = LLVMDIBuilderCreateMemberType(
                g_di, g_di_cu, fname, strlen(fname), site_file, 0,
                LLVMABISizeOfType(g_di_layout, llvm_field) * 8,
                LLVMABIAlignmentOfType(g_di_layout, llvm_field) * 8,
                LLVMOffsetOfElement(g_di_layout, s->cold, (unsigned)(i - hot)) * 8,
                LLVMDIFlagZero, fty);
        }
        LLVMMetadataRef cold_ty = LLVMDIBuilderCreateStructType(
            g_di, g_di_cu, cold_name, strlen(cold_name), site_file, site_line,
            LLVMABISizeOfType(g_di_layout, s->cold) * 8,
            LLVMABIAlignmentOfType(g_di_layout, s->cold) * 8,
            LLVMDIFlagZero, NULL, cold_members, cold_count, 0, NULL, "", 0);

        LLVMTypeRef link = LLVMStructGetTypeAtIndex(s->type, (unsigned)hot);
        members[count++] = LLVMDIBuilderCreateMemberType(
            g_di, placeholder, "__cold", 6, site_file, 0,
            LLVMABISizeOfType(g_di_layout, link) * 8,
            LLVMABIAlignmentOfType(g_di_layout, link) * 8,
            LLVMOffsetOfElement(g_di_layout, s->type, (unsigned)hot) * 8,
            LLVMDIFlagZero, LLVMDIBuilderCreatePointerType(g_di, cold_ty, 64, 0, 0, "", 0));
    }

    LLVMMetadataRef real = LLVMDIBuilderCreateStructType(
        g_di, g_di_cu, name, strlen(name), site_file, site_line,
        LLVMABISizeOfType(g_di_layout, s->type) * 8,
        LLVMABIAlignmentOfType(g_di_layout, s->type) * 8,
        LLVMDIFlagZero, NULL, members, count, 0, NULL, "", 0);
    LLVMMetadataReplaceAllUsesWith(placeholder, real);

    for (int i = 0; i < g_di_type_count; i++) {
        if (strcmp(g_di_types[i].key, key) == 0) g_di_types[i].type = real;
    }
    return real;
}

// Lifecycle

// What a -g build needs on the module: member offsets from the layout the object
// is built with, and a triple. The layout is there from ir_module_start, or from
// a named target (ir_module_set_target), so a cross-compiled -g build reads
// offsets from the *target*: a struct { Int, String, I64 } reports its String
// member at offset 64 on a 64-bit host and at offset 32 for wasm32.
//
// The implicit host stamps no triple on a plain build. -g stamps it, in the
// spelling the object is compiled for -- host_codegen_triple's
// `arm64-apple-macosx11.0`, not LLVMGetDefaultTargetTriple's
// `arm64-apple-darwin27.0.0` -- because that is what the runtime bitcode and
// every .plib carry. With the kernel's spelling, the library merge warned
// "Linking two modules of different target triples" once per module.
static void pin_data_layout(void) {
    const char *existing = LLVMGetDataLayoutStr(g_module);
    if (!existing || !*existing) {
        // No layout means no member offsets, and the composites are skipped
        // rather than guessed. Line tables and scalar locals are unaffected.
        return;
    }
    const char *triple_now = LLVMGetTarget(g_module);
    if (!triple_now || !*triple_now) {
        char host[256];
        host_codegen_triple(host, sizeof(host));
        LLVMSetTarget(g_module, host);
    }
    g_di_layout = LLVMGetModuleDataLayout(g_module);
}

void ir_debug_begin(const char *producer, const char *main_path, int is_optimized) {
    if (!g_module) backend_fail("-g: no module to attach debug info to", NULL);
    if (g_di) return;

    if (g_di_file_capacity) {
        memset(g_di_files, 0, (size_t)g_di_file_capacity * sizeof(*g_di_files));
    }
    g_di_type_count = 0;
    g_di_scope_file_count = 0;
    g_di_struct_site_count = 0;
    g_di_enum_site_count = 0;
    g_di_field_type_count = 0;
    g_di_sig_count = 0;
    g_di_depth = 0;

    char *cwd = current_directory();
    snprintf(g_di_dir, sizeof(g_di_dir), "%s", cwd ? cwd : ".");
    if (cwd) rt_free(cwd);

    g_di = LLVMCreateDIBuilder(g_module);
    pin_data_layout();

    LLVMMetadataRef file = LLVMDIBuilderCreateFile(g_di, main_path, strlen(main_path),
                                                   g_di_dir, strlen(g_di_dir));
    // DW_LANG_C99 rather than a Prismio of our own. DWARF's language codes are
    // registered, Prismio has none, and the code is not decoration: lldb and gdb
    // pick an expression parser and a formatter from it. C99 is the one whose
    // value model -- machine integers, NUL-terminated char*, flat structs -- is
    // what a Prismio binary actually contains.
    g_di_cu = LLVMDIBuilderCreateCompileUnit(
        g_di, LLVMDWARFSourceLanguageC99, file, producer, strlen(producer),
        is_optimized ? 1 : 0, "", 0, 0, "", 0, LLVMDWARFEmissionFull, 0, 0, 0, "", 0, "", 0);

    g_di_empty_expr = LLVMDIBuilderCreateExpression(g_di, NULL, 0);

    // "Debug Info Version" is what makes the backend read any of this; without
    // it every !dbg node is dropped on the way to the object. The DWARF version
    // is pinned at 4 rather than left to the target's default so that two hosts
    // produce the same thing, and at 4 rather than 5 because every lldb, gdb and
    // dsymutil in service reads 4. Raise it when something needs a 5-only form.
    LLVMTypeRef i32 = LLVMInt32TypeInContext(g_ctx);
    LLVMAddModuleFlag(g_module, LLVMModuleFlagBehaviorWarning, "Dwarf Version", 13,
                      LLVMValueAsMetadata(LLVMConstInt(i32, 4, 0)));
    LLVMAddModuleFlag(g_module, LLVMModuleFlagBehaviorWarning, "Debug Info Version", 18,
                      LLVMValueAsMetadata(LLVMConstInt(i32, 3, 0)));
}

void ir_debug_end(void) {
    if (!g_di) return;
    LLVMDIBuilderFinalize(g_di);
}

static void debug_dispose(void) {
    if (!g_di) return;
    LLVMDisposeDIBuilder(g_di);
    g_di = NULL;
    g_di_cu = NULL;
    g_di_layout = NULL;
    g_di_depth = 0;
}

static void debug_clear_location(void) {
    if (!g_di) return;
    LLVMSetCurrentDebugLocation2(g_builder, NULL);
    LLVMSetCurrentDebugLocation2(g_alloca_builder, NULL);
}

// Scopes and locations

// The scope a location in `file` should hang from. Same file as the enclosing
// scope: the scope itself. A different one: a DILexicalBlockFile over it, so the
// line is attributed to the file it was written in.
static LLVMMetadataRef scope_in_file(int file) {
    LLVMMetadataRef scope = g_di_scopes[g_di_depth - 1].scope;
    if (file == g_di_scopes[g_di_depth - 1].file) return scope;

    LLVMMetadataRef f = di_file(file);
    if (!f) return scope;

    for (int i = 0; i < g_di_scope_file_count; i++) {
        if (g_di_scope_files[i].scope == scope && g_di_scope_files[i].file == file) {
            return g_di_scope_files[i].derived;
        }
    }
    LLVMMetadataRef derived = LLVMDIBuilderCreateLexicalBlockFile(g_di, scope, f, 0);
    if (g_di_scope_file_count < MAX_DI_SCOPE_FILES) {
        g_di_scope_files[g_di_scope_file_count].scope = scope;
        g_di_scope_files[g_di_scope_file_count].file = file;
        g_di_scope_files[g_di_scope_file_count].derived = derived;
        g_di_scope_file_count++;
    }
    return derived;
}

void ir_debug_function_begin(const char *name, const char *linkage_name,
                             int file_id, int line) {
    if (!g_di || !g_function) return;
    g_di_depth = 0;

    LLVMMetadataRef file = di_file(file_id);
    if (!file || line <= 0) return; // no span to point at: no subprogram

    LLVMTypeRef fn_ty = LLVMGlobalGetValueType(g_function);
    LLVMMetadataRef types[MAX_PENDING_PARAMS + 1];
    unsigned n = 0;
    unsigned pc = LLVMCountParamTypes(fn_ty);
    if (pc > MAX_PENDING_PARAMS) pc = MAX_PENDING_PARAMS;

    if (g_di_sig_count == (int)pc + 1) {
        // The declared signature. Preferred because it distinguishes the five
        // different things that are all `ptr` in the LLVM type.
        for (int i = 0; i < g_di_sig_count; i++) {
            types[n++] = di_type_for(g_di_sig_key[i], g_di_sig_name[i]);
        }
    } else {
        // Storage-level, from the function LLVM built. Coarser and still true.
        LLVMTypeRef ret = LLVMGetReturnType(fn_ty);
        types[n++] = LLVMGetTypeKind(ret) == LLVMVoidTypeKind ? NULL : di_type_for_llvm(ret);
        LLVMTypeRef params[MAX_PENDING_PARAMS];
        LLVMGetParamTypes(fn_ty, params);
        for (unsigned i = 0; i < pc; i++) types[n++] = di_type_for_llvm(params[i]);
    }

    // NULL means void, and void is only meaningful at index 0. A parameter this
    // layer could not map would be read as "nothing" in the middle of a
    // signature, so the whole signature is dropped rather than half-stated -- the
    // subprogram, the line table and the locals all survive without it.
    for (unsigned i = 1; i < n; i++) {
        if (!types[i]) { n = 0; break; }
    }

    LLVMMetadataRef sub_ty = LLVMDIBuilderCreateSubroutineType(
        g_di, file, n > 0 ? types : NULL, n, LLVMDIFlagZero);

    LLVMMetadataRef sp = LLVMDIBuilderCreateFunction(
        g_di, file, name, strlen(name), linkage_name, strlen(linkage_name), file,
        (unsigned)line, sub_ty, 0, 1, (unsigned)line, LLVMDIFlagZero, 0);
    LLVMSetSubprogram(g_function, sp);

    g_di_scopes[0].scope = sp;
    g_di_scopes[0].file = file_id;
    g_di_depth = 1;
    ir_debug_location(file_id, line, 1);
}

void ir_debug_function_end(void) {
    if (!g_di) return;
    g_di_depth = 0;
    // Cleared, and this is not tidiness. A stale location outlives the function
    // it belongs to, and the next instruction built would carry a !dbg whose
    // scope is another function's subprogram -- which the verifier rejects, and
    // which would otherwise be a build failure whose cause is three functions
    // back.
    LLVMSetCurrentDebugLocation2(g_builder, NULL);
    LLVMSetCurrentDebugLocation2(g_alloca_builder, NULL);
}

void ir_debug_scope_push(int file_id, int line, int col) {
    if (!g_di || g_di_depth == 0 || g_di_depth >= MAX_DI_SCOPES) return;
    LLVMMetadataRef file = di_file(file_id);
    if (!file) file = LLVMDIScopeGetFile(g_di_scopes[g_di_depth - 1].scope);

    LLVMMetadataRef block = LLVMDIBuilderCreateLexicalBlock(
        g_di, g_di_scopes[g_di_depth - 1].scope, file,
        (unsigned)(line > 0 ? line : 0), (unsigned)(col > 0 ? col : 0));
    g_di_scopes[g_di_depth].scope = block;
    g_di_scopes[g_di_depth].file = file_id;
    g_di_depth++;
}

void ir_debug_scope_pop(void) {
    // Never below the subprogram: generateFunction pops the parameter scope
    // after generateBlock has popped the body's, and one unbalanced pop would
    // leave every later location hanging off nothing.
    if (!g_di || g_di_depth <= 1) return;
    g_di_depth--;
}

void ir_debug_location(int file_id, int line, int col) {
    if (!g_di || g_di_depth == 0) return;
    // A synthesised node -- a desugared `x += 1`, an inserted drop, anything
    // createNode() made without a token -- carries line 0. Claiming line 0 puts
    // the debugger at the top of the file; leaving the previous location
    // standing attributes the instruction to the statement that caused it, which
    // is where it came from.
    if (line <= 0) return;
    if (di_file(file_id) == NULL) return;

    LLVMMetadataRef loc = LLVMDIBuilderCreateDebugLocation(
        g_ctx, (unsigned)line, (unsigned)(col > 0 ? col : 0), scope_in_file(file_id), NULL);
    LLVMSetCurrentDebugLocation2(g_builder, loc);
    LLVMSetCurrentDebugLocation2(g_alloca_builder, loc);
}

// Variables

// `slot` is the alloca's name, the same one ir_alloca() was given and every
// load and store since has resolved through. arg_no is 0 for a local and the
// 1-based parameter position otherwise.
void ir_debug_local(const char *name, const char *slot, const char *type_key,
                    const char *type_name, int file_id, int line, int arg_no) {
    if (!g_di || g_di_depth == 0) return;
    if (line <= 0) return;

    LLVMTypeRef stored = NULL;
    LLVMValueRef storage = lookup_named(g_allocas, g_alloca_count, slot, &stored);
    if (!storage) return; // nothing this layer can name: no entry, no guess

    LLVMMetadataRef file = di_file(file_id);
    if (!file) return;

    LLVMMetadataRef ty = di_type_for(type_key, type_name);
    if (!ty) return;

    LLVMMetadataRef scope = g_di_scopes[g_di_depth - 1].scope;
    LLVMMetadataRef var =
        arg_no > 0
            ? LLVMDIBuilderCreateParameterVariable(g_di, scope, name, strlen(name),
                                                   (unsigned)arg_no, file, (unsigned)line,
                                                   ty, 1, LLVMDIFlagZero)
            : LLVMDIBuilderCreateAutoVariable(g_di, scope, name, strlen(name), file,
                                              (unsigned)line, ty, 1, LLVMDIFlagZero, 0);

    LLVMMetadataRef loc = LLVMDIBuilderCreateDebugLocation(
        g_ctx, (unsigned)line, 0, scope, NULL);
    LLVMBasicBlockRef bb = LLVMGetInsertBlock(g_builder);
    if (!bb) return;
    LLVMDIBuilderInsertDeclareRecordAtEnd(g_di, storage, var, g_di_empty_expr, loc, bb);
}

// A module-level global.
//
// Unlike a local there is no alloca and no insert point: the description hangs
// off the global's own LLVMValueRef as a `!dbg` attachment, and the compile unit
// collects it when the DIBuilder is finalized. So this runs during the module's
// global loop, before any function exists and with no scope stack to read.
//
// Scope is the compile unit rather than a file: `resolveImports` merges every
// module into one unit here, and a Prismio global is visible across that whole
// unit.
//
// **`LocalToUnit` is read off the global rather than assumed.** It used to be a
// literal 0 with a comment saying that is what the linkage says too, and the two
// drifted the moment module-level globals became internal -- leaving debug info
// that called an internal global externally visible. Asking the value removes
// the second place the fact was written down.
void ir_debug_global(const char *name, const char *type_key, const char *type_name,
                     int file_id, int line) {
    if (!g_di) return;
    if (line <= 0) return;

    // Compiler-internal globals (prismio_argc, string literals) never reach this
    // -- only the frontend's VARIABLE_DECL loop calls it -- but a name that does
    // not resolve is still an "I cannot answer that" rather than a guess.
    LLVMValueRef global = LLVMGetNamedGlobal(g_module, name);
    if (!global) return;

    LLVMMetadataRef file = di_file(file_id);
    if (!file) return;

    LLVMMetadataRef ty = di_type_for(type_key, type_name);
    if (!ty) return; // a type this layer has no description for: no entry

    LLVMBool local_to_unit = LLVMGetLinkage(global) == LLVMInternalLinkage
                             || LLVMGetLinkage(global) == LLVMPrivateLinkage;
    LLVMMetadataRef gve = LLVMDIBuilderCreateGlobalVariableExpression(
        g_di, g_di_cu, name, strlen(name), name, strlen(name), file,
        (unsigned)line, ty, local_to_unit, g_di_empty_expr, NULL, 0);
    LLVMGlobalSetMetadata(global, LLVMGetMDKindIDInContext(g_ctx, "dbg", 3), gve);
}

// One enumeration per declared enum, for the same reason ir_debug_struct emits
// one composite per struct: a type a program only passes around is still a type
// `p` should be able to name. The site is recorded first, because di_enum_type
// reads it.
void ir_debug_enum(const char *name, int file_id, int line) {
    if (!g_di) return;
    grow_table((void **)&g_di_enum_sites, &g_di_enum_site_capacity,
               g_di_enum_site_count, sizeof(DIStructSite), 256,
               "the debug enum site table");
    strncpy(g_di_enum_sites[g_di_enum_site_count].name, name, NAME_LEN - 1);
    g_di_enum_sites[g_di_enum_site_count].name[NAME_LEN - 1] = '\0';
    g_di_enum_sites[g_di_enum_site_count].file = file_id;
    g_di_enum_sites[g_di_enum_site_count].line = line;
    g_di_enum_site_count++;
    di_enum_type(name);
}

// One composite per struct, emitted after generateStructDecl has registered
// every type. Nothing references them until a variable does, so this exists to
// make a type visible to `p` even in a program that only passes it around.
void ir_debug_struct(const char *name, int file_id, int line) {
    if (!g_di) return;
    grow_table((void **)&g_di_struct_sites, &g_di_struct_site_capacity,
               g_di_struct_site_count, sizeof(DIStructSite), 256,
               "the debug struct site table");
    strncpy(g_di_struct_sites[g_di_struct_site_count].name, name, NAME_LEN - 1);
    g_di_struct_sites[g_di_struct_site_count].name[NAME_LEN - 1] = '\0';
    g_di_struct_sites[g_di_struct_site_count].file = file_id;
    g_di_struct_sites[g_di_struct_site_count].line = line;
    g_di_struct_site_count++;
    di_struct_type(name);
}

#else // !PRISMIO_DWARF

int ir_debug_enabled(void) { return 0; }

void ir_debug_begin(const char *producer, const char *main_path, int is_optimized) {
    (void)producer; (void)main_path; (void)is_optimized;
    fprintf(stderr,
            "error: -g is not available in this build of the compiler.\n"
            "  Debug info needs the LLVM DebugInfo C API, which is only compiled in\n"
            "  when the backend is built against real llvm-c headers.\n"
            "  Run: python3 tools/setup_llvm.py\n");
    exit(1);
}

void ir_debug_end(void) {}
void ir_debug_signature(const char *k, const char *n) { (void)k; (void)n; }
void ir_debug_signature_param(const char *k, const char *n) { (void)k; (void)n; }
static void debug_dispose(void) {}
static void debug_clear_location(void) {}
void ir_debug_function_begin(const char *n, const char *l, int f, int line) {
    (void)n; (void)l; (void)f; (void)line;
}
void ir_debug_function_end(void) {}
void ir_debug_scope_push(int f, int l, int c) { (void)f; (void)l; (void)c; }
void ir_debug_scope_pop(void) {}
void ir_debug_location(int f, int l, int c) { (void)f; (void)l; (void)c; }
void ir_debug_local(const char *n, const char *s, const char *k, const char *t,
                    int f, int l, int a) {
    (void)n; (void)s; (void)k; (void)t; (void)f; (void)l; (void)a;
}
void ir_debug_global(const char *n, const char *k, const char *t, int f, int l) {
    (void)n; (void)k; (void)t; (void)f; (void)l;
}
void ir_debug_enum(const char *name, int f, int l) { (void)name; (void)f; (void)l; }
void ir_debug_struct(const char *name, int f, int l) { (void)name; (void)f; (void)l; }
void ir_debug_field_type(const char *o, const char *f, const char *t) {
    (void)o; (void)f; (void)t;
}

#endif // PRISMIO_DWARF

// The -O flag: -1 when none was given, 0..3, or IR_OPT_SIZE / IR_OPT_MIN_SIZE
// for -Os / -Oz. It sets the level the program's object step runs at
// (program_opt_level in build_driver.c), and the JIT's.
//
// **It used to run a second pipeline instead.** -O<n> ran `default<O<n>>` over
// the frontend's module before it was written, and the object step then ran its
// own fixed `default<O3>` (0 for -g) regardless. So -O0 was a fully optimised
// build and -O3 optimised twice: the hosted benchmark program built in 0.86 s
// with no flag, 0.89 s at -O0 and 1.15 s at -O3 (2026-10-14).
#define IR_OPT_SIZE 4
#define IR_OPT_MIN_SIZE 5
static int g_opt_level = -1;

void ir_set_opt_level(int level) {
    if (level < 0) level = 0;
    if (level > IR_OPT_MIN_SIZE) level = IR_OPT_MIN_SIZE;
    g_opt_level = level;
}

int ir_requested_opt_level(void) {
    return g_opt_level;
}

// The clang flag for a level, for the PRISMIO_CODEGEN=clang fallback and for
// the build trace.
const char *ir_opt_level_flag(int level) {
    static const char *flags[] = {"-O0", "-O1", "-O2", "-O3", "-Os", "-Oz"};
    if (level < 0 || level > IR_OPT_MIN_SIZE) level = 3;
    return flags[level];
}

// The `default<...>` pipeline for a level. LLVM 23 has no Os or Oz pipeline
// ("Use O2 in conjunction with the optsize attribute instead"), so the size
// levels run O2 over functions mark_functions_for_size has marked.
static const char *pipeline_level(int level) {
    static const char *names[] = {"O0", "O1", "O2", "O3", "O2", "O2"};
    if (level < 0 || level > IR_OPT_MIN_SIZE) level = 3;
    return names[level];
}

// PRISMIO_DUMP_BAD_IR=<file>: where to write the module when it fails verification.
// The verifier names a block and not the function it is in, and the module is gone
// the moment the compiler exits.
static void dump_bad_module(void) {
    const char *path = getenv("PRISMIO_DUMP_BAD_IR");
    if (!path || !*path) return;
    char *werr = NULL;
    if (LLVMPrintModuleToFile(g_module, path, &werr)) {
        fprintf(stderr, "warning: could not write %s: %s\n", path, werr ? werr : "?");
        if (werr) LLVMDisposeMessage(werr);
    } else {
        fprintf(stderr, "the module that failed verification is in %s\n", path);
    }
}

/* Coroutines: an `async fn` that can suspend (docs/ASYNC_SUSPEND_PLAN.md, stage 1).
 *
 * The frontend marks every `async fn` "prismio.async" and emits it as an ordinary
 * function. Here, on the finished module, the ones that can suspend (they reach
 * `pause`) and the ones spawned on a Runtime each get a second body:
 *
 *   f$co(args) -> frame    the function as an LLVM switched-resume coroutine,
 *                          suspended at entry. Its promise is {link, result}, where
 *                          `link` is who is told at the end: the awaiting frame, or
 *                          a spawned task's scope with the low bit set, or nothing.
 *   f(args) -> result      what plain code calls: it drives f$co on this thread.
 *
 * Inside an f$co, a call to another of them transfers to the child and back
 * (symmetric transfer), so a chain of awaits does not grow the stack. A module with
 * nothing that suspends is left as it was. */

#define CORO_DRIVEN 2 /* a link: plain code drives this one and reads the result */

typedef struct {
    LLVMValueRef *at;
    size_t count, cap;
} CoroList;

typedef struct {
    LLVMModuleRef m;
    LLVMContextRef c;
    LLVMBuilderRef b;
    LLVMTypeRef i1, i8, i32, ptr, tok, size;
    LLVMValueRef alloc_fn, free_fn, identity, back, resume, destroy;
    CoroList plain, co; /* parallel: f and its f$co */
    char *cyclic;       /* parallel too: whether its awaits can reach a cycle */
    /* the coroutine being built */
    LLVMValueRef fn, id, hdl, prom;
    LLVMTypeRef promise, result;
    LLVMBasicBlockRef suspend_ret, cleanup, final;
    LLVMValueRef answer, answered; /* what the ramp returns: the frame, and the result */
    LLVMValueRef worker;           /* the slot a `pause(0)` reads its thread from, or NULL */
} Coro;

static void coro_push(CoroList *l, LLVMValueRef v) {
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->at = (LLVMValueRef *)tmp_realloc(l->at, l->cap * sizeof(*l->at));
    }
    l->at[l->count++] = v;
}

static long coro_find(const CoroList *l, LLVMValueRef v) {
    for (size_t i = 0; i < l->count; i++)
        if (l->at[i] == v) return (long)i;
    return -1;
}

static LLVMValueRef coro_callee(LLVMValueRef inst) {
    if (!LLVMIsACallInst(inst)) return NULL;
    LLVMValueRef f = LLVMGetCalledValue(inst);
    return LLVMIsAFunction(f) ? f : NULL;
}

static int coro_named(LLVMValueRef f, const char *name) {
    size_t n;
    return f && strcmp(LLVMGetValueName2(f, &n), name) == 0;
}

/* `std.task.runtime.pause`, the one suspension there is. The frontend says which
 * symbol it is: a program's own `pause` is an ordinary function. */
/* The suspension points: `pause` and `readiness` of std.task.runtime. A call to one inside
 * a coroutine becomes a call that records the frame, followed by a suspend. */
static char g_coro_pause[FN_NAME_LEN], g_coro_readiness[FN_NAME_LEN];

static int coro_named_as(LLVMValueRef f, const char *symbol) {
    size_t n;
    return f && symbol[0] && strcmp(LLVMGetValueName2(f, &n), symbol) == 0;
}

/* The runtime call that stands for suspension point `f`, or NULL. */
static const char *coro_suspension(LLVMValueRef f) {
    if (coro_named_as(f, g_coro_pause)) return "prismio_aio_suspend_sleep";
    if (coro_named_as(f, g_coro_readiness)) return "prismio_aio_suspend_ready";
    return NULL;
}

/* The channel operation `f` is, as the runtime's task form of it, or NULL. */
static const char *coro_channel_wait(LLVMValueRef f) {
    if (coro_named(f, "chan_send")) return "prismio_aio_chan_send";
    if (coro_named(f, "chan_send_copy")) return "prismio_aio_chan_send_copy";
    if (coro_named(f, "chan_recv")) return "prismio_aio_chan_recv";
    if (coro_named(f, "chan_recv_copy")) return "prismio_aio_chan_recv_copy";
    return NULL;
}

/* Whether a task reaches `f`, so that its channel operations suspend. Elsewhere they are the
 * blocking calls they read as, and the function is left alone. */
static int coro_in_task(LLVMValueRef f) {
    return LLVMGetStringAttributeAtIndex(f, ~0U, "prismio.task", 12) != NULL;
}

static void coro_set_pause(const char *symbol) {
    snprintf(g_coro_pause, sizeof(g_coro_pause), "%s", symbol);
}

static void coro_set_readiness(const char *symbol) {
    snprintf(g_coro_readiness, sizeof(g_coro_readiness), "%s", symbol);
}

static int coro_is_async(LLVMValueRef f) {
    return LLVMGetStringAttributeAtIndex(f, ~0U, "prismio.async", 13) != NULL;
}

static LLVMValueRef coro_declare(Coro *s, const char *name, LLVMTypeRef ret,
                                 LLVMTypeRef *params, unsigned n) {
    LLVMValueRef f = LLVMGetNamedFunction(s->m, name);
    return f ? f : LLVMAddFunction(s->m, name, LLVMFunctionType(ret, params, n, 0));
}

static LLVMValueRef coro_call(Coro *s, LLVMValueRef f, LLVMValueRef *args, unsigned argc) {
    LLVMTypeRef t = LLVMGlobalGetValueType(f);
    int isv = LLVMGetTypeKind(LLVMGetReturnType(t)) == LLVMVoidTypeKind;
    return LLVMBuildCall2(s->b, t, f, args, argc, isv ? "" : "co");
}

static LLVMValueRef coro_intr(Coro *s, const char *name, LLVMTypeRef *ov, size_t n,
                              LLVMValueRef *args, unsigned argc) {
    unsigned id = LLVMLookupIntrinsicID(name, strlen(name));
    return coro_call(s, LLVMGetIntrinsicDeclaration(s->m, id, ov, n), args, argc);
}

static LLVMValueRef coro_false(Coro *s) { return LLVMConstInt(s->i1, 0, 0); }

/* What a ramp answers: the frame and nothing, or no frame and the result, when the body
 * ended without suspending. */
static LLVMTypeRef coro_started_type(Coro *s, LLVMTypeRef result) {
    LLVMTypeRef fields[2] = { s->ptr, result };
    unsigned n = LLVMGetTypeKind(result) == LLVMVoidTypeKind ? 1 : 2;
    return LLVMStructTypeInContext(s->c, fields, n, 0);
}

static LLVMValueRef coro_field(Coro *s, LLVMTypeRef promise, LLVMValueRef p, unsigned i) {
    return LLVMBuildStructGEP2(s->b, promise, p, i, "co.field");
}

static LLVMTypeRef coro_promise_type(Coro *s, LLVMTypeRef result) {
    LLVMTypeRef fields[2] = { s->ptr, result };
    unsigned n = LLVMGetTypeKind(result) == LLVMVoidTypeKind ? 1 : 2;
    return LLVMStructTypeInContext(s->c, fields, n, 0);
}

/* No more than the result needs: the frame's size class is what a task costs. */
static unsigned coro_promise_align(Coro *s, LLVMTypeRef result) {
    LLVMTargetDataRef data = LLVMGetModuleDataLayout(s->m);
    return LLVMABIAlignmentOfType(data, coro_promise_type(s, result));
}

static LLVMValueRef coro_promise_of(Coro *s, LLVMValueRef h, LLVMTypeRef result) {
    LLVMValueRef a[3] = { h, LLVMConstInt(s->i32, coro_promise_align(s, result), 0),
                          coro_false(s) };
    return coro_intr(s, "llvm.coro.promise", NULL, 0, a, 3);
}

/* The block the builder is in goes to the ramp's return: with the frame, or without one and
 * with the result. Two phis rather than one of a struct, which jump threading leaves alone. */
static void coro_answer(Coro *s, LLVMValueRef frame, LLVMValueRef value) {
    LLVMBasicBlockRef from = LLVMGetInsertBlock(s->b);
    LLVMAddIncoming(s->answer, &frame, &from, 1);
    if (!s->answered) return;
    if (!value) value = LLVMGetPoison(s->result);
    LLVMAddIncoming(s->answered, &value, &from, 1);
}

/* Suspend at the builder's position, continuing in `resume`; `to` transfers there. */
static void coro_suspend(Coro *s, LLVMValueRef to, LLVMValueRef pick, int final,
                         LLVMBasicBlockRef resume) {
    LLVMValueRef save = LLVMConstNull(s->tok);
    if (to) {
        LLVMValueRef h = s->hdl;
        save = coro_intr(s, "llvm.coro.save", NULL, 0, &h, 1);
        LLVMValueRef a[3] = { to, s->hdl, pick };
        coro_intr(s, "llvm.coro.await.suspend.handle", NULL, 0, a, 3);
    }
    LLVMValueRef a[2] = { save, LLVMConstInt(s->i1, final, 0) };
    LLVMValueRef r = coro_intr(s, "llvm.coro.suspend", NULL, 0, a, 2);
    coro_answer(s, s->hdl, NULL);
    LLVMValueRef sw = LLVMBuildSwitch(s->b, r, s->suspend_ret, 2);
    LLVMAddCase(sw, LLVMConstInt(s->i8, 0, 0), resume);
    LLVMAddCase(sw, LLVMConstInt(s->i8, 1, 0), s->cleanup);
}

/* A phi naming `old` as a predecessor is rebuilt to name `now`: the C API cannot
 * rewrite an incoming block in place. */
static void coro_retarget_phis(Coro *s, LLVMBasicBlockRef succ,
                               LLVMBasicBlockRef old, LLVMBasicBlockRef now) {
    LLVMValueRef phi = LLVMGetFirstInstruction(succ);
    while (phi && LLVMIsAPHINode(phi)) {
        LLVMValueRef next = LLVMGetNextInstruction(phi);
        unsigned n = LLVMCountIncoming(phi);
        int names = 0;
        for (unsigned k = 0; k < n; k++)
            if (LLVMGetIncomingBlock(phi, k) == old) names = 1;
        if (names) {
            LLVMValueRef *values = (LLVMValueRef *)malloc(n * sizeof(*values));
            LLVMBasicBlockRef *blocks = (LLVMBasicBlockRef *)malloc(n * sizeof(*blocks));
            for (unsigned k = 0; k < n; k++) {
                values[k] = LLVMGetIncomingValue(phi, k);
                blocks[k] = LLVMGetIncomingBlock(phi, k) == old ? now : LLVMGetIncomingBlock(phi, k);
            }
            LLVMPositionBuilderBefore(s->b, phi);
            LLVMValueRef made = LLVMBuildPhi(s->b, LLVMTypeOf(phi), "co.phi");
            LLVMAddIncoming(made, values, blocks, n);
            LLVMReplaceAllUsesWith(phi, made);
            LLVMInstructionEraseFromParent(phi);
            tmp_free(values);
            tmp_free(blocks);
        }
        phi = next;
    }
}

/* Moves everything after `at` into a new block and answers it. */
static LLVMBasicBlockRef coro_split_after(Coro *s, LLVMValueRef at) {
    LLVMBasicBlockRef old = LLVMGetInstructionParent(at);
    LLVMBasicBlockRef now = LLVMAppendBasicBlockInContext(s->c, s->fn, "co.resume");
    LLVMMoveBasicBlockAfter(now, old);
    LLVMValueRef i = LLVMGetNextInstruction(at);
    LLVMPositionBuilderAtEnd(s->b, now);
    while (i) {
        LLVMValueRef next = LLVMGetNextInstruction(i);
        LLVMInstructionRemoveFromParent(i);
        LLVMInsertIntoBuilder(s->b, i);
        i = next;
    }
    LLVMValueRef term = LLVMGetBasicBlockTerminator(now);
    for (unsigned k = 0; term && k < LLVMGetNumSuccessors(term); k++)
        coro_retarget_phis(s, LLVMGetSuccessor(term, k), old, now);
    return now;
}

static int coro_suspends_at(Coro *s, LLVMValueRef inst) {
    LLVMValueRef f = coro_callee(inst);
    if (!f) return 0;
    if (coro_suspension(f) || coro_find(&s->plain, f) >= 0) return 1;
    return coro_channel_wait(f) && coro_in_task(LLVMGetBasicBlockParent(LLVMGetInstructionParent(inst)));
}

/* An arena is a per-thread stack, so one left open across a suspension would be
 * popped by whichever task runs next. Refuses a body where that can happen. */
static int coro_arena_open_at_suspend(Coro *s, LLVMValueRef fn) {
    unsigned n = LLVMCountBasicBlocks(fn);
    LLVMBasicBlockRef *blocks = (LLVMBasicBlockRef *)malloc(n * sizeof(*blocks));
    int *depth = (int *)malloc(n * sizeof(*depth));
    unsigned *work = (unsigned *)malloc(n * sizeof(*work));
    LLVMGetBasicBlocks(fn, blocks);
    for (unsigned i = 0; i < n; i++) depth[i] = -1;
    depth[0] = 0;
    work[0] = 0;
    unsigned pending = 1;
    int bad = 0;
    while (pending) {
        unsigned at = work[--pending];
        int d = depth[at];
        for (LLVMValueRef v = LLVMGetFirstInstruction(blocks[at]); v; v = LLVMGetNextInstruction(v)) {
            LLVMValueRef f = coro_callee(v);
            if (!f) continue;
            if (coro_named(f, "arena_push") || coro_named(f, "rt_arena_hint_push")) d++;
            else if (coro_named(f, "arena_pop") || coro_named(f, "rt_arena_hint_pop")) d--;
            else if (d > 0 && coro_suspends_at(s, v)) bad = 1;
        }
        LLVMValueRef term = LLVMGetBasicBlockTerminator(blocks[at]);
        for (unsigned k = 0; term && k < LLVMGetNumSuccessors(term); k++) {
            LLVMBasicBlockRef succ = LLVMGetSuccessor(term, k);
            for (unsigned j = 0; j < n; j++)
                if (blocks[j] == succ && depth[j] < 0) {
                    depth[j] = d;
                    work[pending++] = j;
                }
        }
    }
    tmp_free(blocks);
    tmp_free(depth);
    tmp_free(work);
    return bad;
}

/* Makes f$co and moves f's body into it, leaving f empty. */
static LLVMValueRef coro_clone(Coro *s, LLVMValueRef f) {
    LLVMTypeRef type = LLVMGlobalGetValueType(f);
    unsigned n = LLVMCountParamTypes(type);
    LLVMTypeRef *params = (LLVMTypeRef *)malloc((n + 1) * sizeof(*params));
    LLVMGetParamTypes(type, params);
    params[n] = s->i1; /* eager: run to the first suspension at once */
    size_t len;
    const char *name = LLVMGetValueName2(f, &len);
    char *made = (char *)malloc(len + 4);
    memcpy(made, name, len);
    memcpy(made + len, "$co", 4);
    LLVMValueRef g = LLVMAddFunction(s->m, made, LLVMFunctionType(
        coro_started_type(s, LLVMGetReturnType(type)), params, n + 1, 0));
    LLVMSetLinkage(g, LLVMInternalLinkage);
    /* An await transfers by tail call, which WebAssembly has only as a feature: without it
     * a deep recursive await overflows. */
    if (ir_target_is_explicit() && strncmp(ir_target_triple(), "wasm32", 6) == 0)
        LLVMAddAttributeAtIndex(g, LLVMAttributeFunctionIndex,
            LLVMCreateStringAttribute(s->c, "target-features", 15, "+tail-call", 10));
    tmp_free(made);
    tmp_free(params);

    /* Every attribute but the ones that are false of a coroutine's ramp. */
    for (unsigned at = 0; at <= n; at++) {
        unsigned idx = at == n ? ~0U : at + 1;
        unsigned count = LLVMGetAttributeCountAtIndex(f, idx);
        if (!count) continue;
        LLVMAttributeRef *attrs = (LLVMAttributeRef *)malloc(count * sizeof(*attrs));
        LLVMGetAttributesAtIndex(f, idx, attrs);
        for (unsigned k = 0; k < count; k++) LLVMAddAttributeAtIndex(g, idx, attrs[k]);
        tmp_free(attrs);
    }
    const char *drop[] = { "willreturn", "memory", "alwaysinline" };
    for (int i = 0; i < 3; i++) {
        unsigned kind = LLVMGetEnumAttributeKindForName(drop[i], strlen(drop[i]));
        LLVMRemoveEnumAttributeAtIndex(g, ~0U, kind);
        LLVMRemoveEnumAttributeAtIndex(f, ~0U, kind);
    }
    LLVMRemoveStringAttributeAtIndex(g, ~0U, "prismio.async", 13);

    for (unsigned i = 0; i < n; i++)
        LLVMReplaceAllUsesWith(LLVMGetParam(f, i), LLVMGetParam(g, i));
    for (LLVMBasicBlockRef bb; (bb = LLVMGetFirstBasicBlock(f)) != NULL;) {
        LLVMRemoveBasicBlockFromParent(bb);
        LLVMAppendExistingBasicBlock(g, bb);
    }
    LLVMMetadataRef debug = LLVMGetSubprogram(f);
    if (debug) {
        LLVMSetSubprogram(g, debug);
        LLVMSetSubprogram(f, NULL);
    }
    return g;
}

/* The index of an async function, or of its coroutine body; -1 for any other. */
static long coro_index(Coro *s, LLVMValueRef f) {
    long at = coro_find(&s->plain, f);
    return at >= 0 ? at : coro_find(&s->co, f);
}

/* Marks every function whose awaits can reach a cycle. Taking away, again and again, those
 * whose every callee is already clear leaves exactly these. */
static void coro_mark_cycles(Coro *s) {
    size_t n = s->co.count;
    s->cyclic = (char *)malloc(n);
    memset(s->cyclic, 1, n);
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t i = n; i-- > 0;) {
            if (!s->cyclic[i]) continue;
            int clear = 1;
            LLVMValueRef fn = s->co.at[i];
            for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb && clear;
                 bb = LLVMGetNextBasicBlock(bb))
                for (LLVMValueRef v = LLVMGetFirstInstruction(bb); v; v = LLVMGetNextInstruction(v)) {
                    LLVMValueRef callee = coro_callee(v);
                    long at = callee ? coro_index(s, callee) : -1;
                    if (at >= 0 && s->cyclic[at]) { clear = 0; break; }
                }
            if (clear) { s->cyclic[i] = 0; changed = 1; }
        }
    }
}

/* Whether `from` can come to await `to`, through any chain of awaits. */
static int coro_reaches(Coro *s, long from, long to) {
    char *seen = (char *)calloc(s->co.count, 1);
    long *work = (long *)malloc(s->co.count * sizeof(*work));
    size_t n = 0;
    int found = 0;
    work[n++] = from;
    seen[from] = 1;
    while (n && !found) {
        LLVMValueRef fn = s->co.at[work[--n]];
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
            for (LLVMValueRef v = LLVMGetFirstInstruction(bb); v; v = LLVMGetNextInstruction(v)) {
                LLVMValueRef callee = coro_callee(v);
                long at = callee ? coro_index(s, callee) : -1;
                if (at == to) found = 1;
                if (at >= 0 && !seen[at]) { seen[at] = 1; work[n++] = at; }
            }
    }
    tmp_free(seen);
    tmp_free(work);
    return found;
}

/* Reads a finished child's result and destroys it. */
static LLVMValueRef coro_take(Coro *s, LLVMValueRef child, LLVMValueRef theirs, LLVMTypeRef result) {
    LLVMValueRef value = NULL;
    if (LLVMGetTypeKind(result) != LLVMVoidTypeKind)
        value = LLVMBuildLoad2(s->b, result, coro_field(s, coro_promise_type(s, result), theirs, 1),
                               "co.result");
    coro_intr(s, "llvm.coro.destroy", NULL, 0, &child, 1);
    return value;
}

/* A channel wait is where a task can move to another thread, its own or a child's: what was
 * remembered of the thread is asked for again. */
static void coro_here(Coro *s) {
    if (!s->worker) return;
    LLVMValueRef here = coro_call(s, coro_declare(s, "prismio_aio_here", s->ptr, NULL, 0), NULL, 0);
    LLVMBuildStore(s->b, here, s->worker);
}

/* A call inside a coroutine to another: create the child, run or transfer to it, and take
 * its result once it has ended. */
static void coro_await(Coro *s, LLVMValueRef call, LLVMValueRef child_fn, LLVMTypeRef result) {
    unsigned argc = LLVMGetNumArgOperands(call);
    LLVMValueRef *args = (LLVMValueRef *)malloc((argc + 1) * sizeof(*args));
    for (unsigned i = 0; i < argc; i++) args[i] = LLVMGetOperand(call, i);
    long mine = coro_index(s, s->fn), its = coro_index(s, child_fn);
    /* Only a child that can come to no cycle may start on its awaiter's stack: a recursive
     * await is a transfer, which from inside a ramp is a nested call, and the frame could
     * then end before its awaiter has linked itself. */
    int elide = !coro_reaches(s, its, mine), eager = elide && !s->cyclic[its];
    args[argc] = LLVMConstInt(s->i1, eager, 0);
    LLVMBasicBlockRef from = LLVMGetInstructionParent(call);
    LLVMBasicBlockRef after = coro_split_after(s, call);
    LLVMPositionBuilderAtEnd(s->b, from);
    LLVMValueRef started = coro_call(s, child_fn, args, argc + 1);
    LLVMInstructionSetDebugLoc(started, LLVMInstructionGetDebugLoc(call));
    tmp_free(args);
    /* The child is destroyed below, before this frame can end, so its frame may be
     * part of this one, and it may run on this stack until it first suspends. Not
     * where the two can recurse into each other. */
    if (elide)
        LLVMAddCallSiteAttribute(started, ~0U, LLVMCreateEnumAttribute(s->c,
            LLVMGetEnumAttributeKindForName("coro_elide_safe", 15), 0));
    int valued = LLVMGetTypeKind(result) != LLVMVoidTypeKind;
    LLVMValueRef child = LLVMBuildExtractValue(s->b, started, 0, "co.child"), ready = NULL;
    if (eager) {
        LLVMBasicBlockRef wait = LLVMInsertBasicBlockInContext(s->c, after, "co.wait");
        if (valued) ready = LLVMBuildExtractValue(s->b, started, 1, "co.ready");
        LLVMBuildCondBr(s->b, LLVMBuildIsNull(s->b, child, "co.ended"), after, wait);
        LLVMPositionBuilderAtEnd(s->b, wait);
    }
    LLVMTypeRef promise = coro_promise_type(s, result);
    LLVMValueRef theirs = coro_promise_of(s, child, result);
    LLVMValueRef link = coro_field(s, promise, theirs, 0);
    LLVMBasicBlockRef resumed = LLVMInsertBasicBlockInContext(s->c, after, "co.resumed");
    LLVMBuildStore(s->b, s->hdl, link);
    coro_suspend(s, eager ? NULL : child, s->identity, 0, resumed);
    LLVMPositionBuilderAtEnd(s->b, resumed);
    coro_here(s);
    LLVMValueRef value = coro_take(s, child, theirs, result);
    LLVMBuildBr(s->b, after);
    if (value && eager) {
        LLVMPositionBuilderBefore(s->b, LLVMGetFirstInstruction(after));
        LLVMValueRef phi = LLVMBuildPhi(s->b, result, "co.value");
        LLVMValueRef values[2] = { ready, value };
        LLVMBasicBlockRef blocks[2] = { from, resumed };
        LLVMAddIncoming(phi, values, blocks, 2);
        value = phi;
    }
    if (value) LLVMReplaceAllUsesWith(call, value);
    LLVMInstructionEraseFromParent(call);
}

/* Whether running on from `v`, in block `at`, reaches a loop before it next suspends or
 * returns: a cycle of blocks, or a call to a function that has one. `state` is 1 for a block
 * on the walk's path, 2 for one done with. */
static int coro_loops_from(Coro *s, LLVMBasicBlockRef *blocks, unsigned n, char *state,
                           unsigned at, LLVMValueRef v, int depth) {
    for (; v; v = LLVMGetNextInstruction(v)) {
        if (coro_suspends_at(s, v)) return 0;
        LLVMValueRef f = coro_callee(v);
        if (!f || depth >= 3 || LLVMIsDeclaration(f)) continue;
        size_t length;
        if (strncmp(LLVMGetValueName2(f, &length), "__aif_", 6) == 0) continue; /* a release */
        unsigned m = LLVMCountBasicBlocks(f);
        LLVMBasicBlockRef *theirs = (LLVMBasicBlockRef *)malloc(m * sizeof(*theirs));
        char *seen = (char *)calloc(m, 1);
        LLVMGetBasicBlocks(f, theirs);
        seen[0] = 1;
        int loops = coro_loops_from(s, theirs, m, seen, 0, LLVMGetFirstInstruction(theirs[0]),
                                    depth + 1);
        tmp_free(theirs);
        tmp_free(seen);
        if (loops) return 1;
    }
    LLVMValueRef term = LLVMGetBasicBlockTerminator(blocks[at]);
    for (unsigned k = 0; term && k < LLVMGetNumSuccessors(term); k++) {
        LLVMBasicBlockRef succ = LLVMGetSuccessor(term, k);
        unsigned j = 0;
        while (j < n && blocks[j] != succ) j++;
        if (j == n || state[j] == 2) continue;
        if (state[j] == 1) return 1;
        state[j] = 1;
        if (coro_loops_from(s, blocks, n, state, j, LLVMGetFirstInstruction(succ), depth)) return 1;
        state[j] = 2;
    }
    return 0;
}

/* The hint a channel operation carries: a loop stands between it and the task's next wait, so
 * there is work to be had by running whoever it wakes on another thread. */
static int coro_work_follows(Coro *s, LLVMValueRef call) {
    LLVMBasicBlockRef own = LLVMGetInstructionParent(call);
    LLVMValueRef fn = LLVMGetBasicBlockParent(own);
    unsigned n = LLVMCountBasicBlocks(fn), at = 0;
    LLVMBasicBlockRef *blocks = (LLVMBasicBlockRef *)malloc(n * sizeof(*blocks));
    char *state = (char *)calloc(n, 1);
    LLVMGetBasicBlocks(fn, blocks);
    while (blocks[at] != own) at++;
    /* The walk starts part way down its own block, which is left unmarked: coming round to
     * it again meets the operation itself and stops there. */
    int follows = coro_loops_from(s, blocks, n, state, at, LLVMGetNextInstruction(call), 0);
    tmp_free(blocks);
    tmp_free(state);
    return follows;
}

/* A channel operation in a task: tried, and tried again after each suspension until it is
 * done. The runtime parks the frame on the channel when it has to wait, in the four words of
 * `co.parked`, the last of which begins with the hint. */
static void coro_channel(Coro *s, LLVMValueRef call, const char *name, int follows) {
    int receives_pointer = strcmp(name, "prismio_aio_chan_recv") == 0;
    unsigned given = LLVMGetNumArgOperands(call), argc = 0;
    LLVMValueRef args[6];
    LLVMTypeRef params[6];
    /* The frame's own slots go in its first block, where the splitting finds them. */
    LLVMPositionBuilderBefore(s->b, LLVMGetFirstInstruction(LLVMGetEntryBasicBlock(s->fn)));
    LLVMValueRef parked = LLVMBuildAlloca(s->b, LLVMArrayType2(s->ptr, 4), "co.parked");
    LLVMValueRef out = receives_pointer ? LLVMBuildAlloca(s->b, s->ptr, "co.received") : NULL;
    args[argc++] = s->hdl;
    args[argc++] = parked;
    for (unsigned k = 0; k < given && argc < 5; k++) args[argc++] = LLVMGetOperand(call, k);
    if (out) args[argc++] = out;
    for (unsigned k = 0; k < argc; k++) params[k] = LLVMTypeOf(args[k]);

    LLVMBasicBlockRef from = LLVMGetInstructionParent(call);
    LLVMBasicBlockRef after = coro_split_after(s, call);
    LLVMBasicBlockRef attempt = LLVMInsertBasicBlockInContext(s->c, after, "co.try");
    LLVMBasicBlockRef park = LLVMInsertBasicBlockInContext(s->c, after, "co.park");
    LLVMBasicBlockRef done = LLVMInsertBasicBlockInContext(s->c, after, "co.done");
    LLVMPositionBuilderAtEnd(s->b, from);
    LLVMBuildBr(s->b, attempt);
    LLVMPositionBuilderAtEnd(s->b, attempt);
    LLVMValueRef three = LLVMConstInt(LLVMInt64TypeInContext(s->c), 3, 0);
    LLVMBuildStore(s->b, LLVMConstInt(s->i8, follows, 0),
                   LLVMBuildGEP2(s->b, s->ptr, parked, &three, 1, "co.follows"));
    LLVMValueRef got = coro_call(s, coro_declare(s, name, s->i32, params, argc), args, argc);
    LLVMInstructionSetDebugLoc(got, LLVMInstructionGetDebugLoc(call));
    LLVMBuildCondBr(s->b, LLVMBuildICmp(s->b, LLVMIntSLT, got, LLVMConstInt(s->i32, 0, 0), "co.waits"),
                    park, done);
    LLVMPositionBuilderAtEnd(s->b, park);
    coro_suspend(s, NULL, NULL, 0, attempt);
    LLVMPositionBuilderAtEnd(s->b, done);
    coro_here(s);
    LLVMValueRef value = out ? LLVMBuildLoad2(s->b, s->ptr, out, "co.message") : got;
    LLVMBuildBr(s->b, after);
    LLVMReplaceAllUsesWith(call, value);
    LLVMInstructionEraseFromParent(call);
}

/* Whether a call is `pause(0)`, written as the number. */
static int coro_yields(LLVMValueRef call) {
    const char *suspension = coro_suspension(coro_callee(call));
    if (!suspension || strcmp(suspension, "prismio_aio_suspend_sleep") != 0) return 0;
    if (LLVMGetNumArgOperands(call) != 1) return 0;
    LLVMValueRef millis = LLVMGetOperand(call, 0);
    return LLVMIsAConstantInt(millis) && LLVMConstIntGetZExtValue(millis) == 0;
}

static void coro_build(Coro *s, LLVMValueRef fn, LLVMTypeRef result) {
    s->fn = fn;
    s->result = result;
    s->promise = coro_promise_type(s, result);
    LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(s->c,
        LLVMGetEnumAttributeKindForName("presplitcoroutine", 17), 0));
    /* Every destroy below follows completion, so no suspension point needs one. */

    CoroList rets = {0}, waits = {0}, allocas = {0};
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (LLVMValueRef v = LLVMGetFirstInstruction(bb); v; v = LLVMGetNextInstruction(v)) {
            if (LLVMIsAReturnInst(v)) coro_push(&rets, v);
            else if (LLVMIsAAllocaInst(v) && LLVMIsAConstantInt(LLVMGetOperand(v, 0)))
                coro_push(&allocas, v);
            else if (coro_suspends_at(s, v)) coro_push(&waits, v);
        }

    LLVMBasicBlockRef body = LLVMGetEntryBasicBlock(fn);
    LLVMBasicBlockRef entry = LLVMInsertBasicBlockInContext(s->c, body, "co.entry");
    s->suspend_ret = LLVMAppendBasicBlockInContext(s->c, fn, "co.ret");
    s->cleanup = LLVMAppendBasicBlockInContext(s->c, fn, "co.cleanup");
    s->final = LLVMAppendBasicBlockInContext(s->c, fn, "co.final");
    LLVMPositionBuilderAtEnd(s->b, s->suspend_ret);
    s->answer = LLVMBuildPhi(s->b, s->ptr, "co.answer");
    s->answered = LLVMGetTypeKind(result) == LLVMVoidTypeKind ? NULL
                      : LLVMBuildPhi(s->b, result, "co.answered");

    LLVMPositionBuilderAtEnd(s->b, entry);
    for (size_t i = 0; i < allocas.count; i++) {
        LLVMInstructionRemoveFromParent(allocas.at[i]);
        LLVMInsertIntoBuilder(s->b, allocas.at[i]);
    }
    s->prom = LLVMBuildAlloca(s->b, s->promise, "co.promise");
    unsigned align = coro_promise_align(s, result);
    LLVMSetAlignment(s->prom, align);
    LLVMValueRef ida[4] = { LLVMConstInt(s->i32, align, 0), s->prom,
                            LLVMConstNull(s->ptr), LLVMConstNull(s->ptr) };
    s->id = coro_intr(s, "llvm.coro.id", NULL, 0, ida, 4);
    /* `coro.alloc` is what lets LLVM leave the allocation out. */
    LLVMBasicBlockRef alloc = LLVMInsertBasicBlockInContext(s->c, body, "co.alloc");
    LLVMBasicBlockRef begin = LLVMInsertBasicBlockInContext(s->c, body, "co.begin");
    LLVMValueRef need = coro_intr(s, "llvm.coro.alloc", NULL, 0, &s->id, 1);
    LLVMBuildCondBr(s->b, need, alloc, begin);
    LLVMPositionBuilderAtEnd(s->b, alloc);
    LLVMValueRef size = coro_intr(s, "llvm.coro.size", &s->size, 1, NULL, 0);
    LLVMValueRef mem = coro_call(s, s->alloc_fn, &size, 1);
    LLVMBuildBr(s->b, begin);
    LLVMPositionBuilderAtEnd(s->b, begin);
    LLVMValueRef memory = LLVMBuildPhi(s->b, s->ptr, "co.memory");
    LLVMValueRef from_values[2] = { LLVMConstNull(s->ptr), mem };
    LLVMBasicBlockRef from_blocks[2] = { entry, alloc };
    LLVMAddIncoming(memory, from_values, from_blocks, 2);
    LLVMValueRef ba[2] = { s->id, memory };
    s->hdl = coro_intr(s, "llvm.coro.begin", NULL, 0, ba, 2);
    LLVMBuildStore(s->b, LLVMConstNull(s->ptr), coro_field(s, s->promise, s->prom, 0));
    LLVMBasicBlockRef lazy = LLVMInsertBasicBlockInContext(s->c, body, "co.lazy");
    LLVMBuildCondBr(s->b, LLVMGetParam(fn, LLVMCountParams(fn) - 1), body, lazy);
    LLVMPositionBuilderAtEnd(s->b, lazy);
    coro_suspend(s, NULL, NULL, 0, body);

    /* A task that yields remembers which worker it is on: asked where it starts to run, and
     * again wherever it may have moved (`coro_here`). */
    LLVMValueRef worker = NULL;
    s->worker = NULL;
    char *follows = (char *)calloc(waits.count + 1, 1);
    for (size_t i = 0; i < waits.count; i++)
        if (coro_channel_wait(coro_callee(waits.at[i])))
            follows[i] = (char)coro_work_follows(s, waits.at[i]);
    for (size_t i = 0; i < waits.count && !worker; i++)
        if (coro_yields(waits.at[i])) {
            LLVMPositionBuilderBefore(s->b, LLVMGetFirstInstruction(entry));
            worker = LLVMBuildAlloca(s->b, s->ptr, "co.worker");
            LLVMPositionBuilderBefore(s->b, LLVMGetFirstInstruction(body));
            LLVMValueRef here = coro_call(s,
                coro_declare(s, "prismio_aio_here", s->ptr, NULL, 0), NULL, 0);
            LLVMBuildStore(s->b, here, worker);
            s->worker = worker;
        }

    for (size_t i = 0; i < waits.count; i++) {
        LLVMValueRef call = waits.at[i];
        LLVMValueRef callee = coro_callee(call);
        const char *suspension = coro_suspension(callee);
        const char *channel = coro_channel_wait(callee);
        if (channel) {
            coro_channel(s, call, channel, follows[i]);
        } else if (suspension) {
            /* The frame, then what the program passed. */
            LLVMTypeRef params[4] = { s->ptr };
            LLVMValueRef args[4] = { s->hdl };
            unsigned argc = LLVMGetNumArgOperands(call);
            for (unsigned k = 0; k < argc && k < 3; k++) {
                args[k + 1] = LLVMGetOperand(call, k);
                params[k + 1] = LLVMTypeOf(args[k + 1]);
            }
            /* `pause(0)` is a push onto the worker's queue. */
            int yields = coro_yields(call);
            LLVMBasicBlockRef from = LLVMGetInstructionParent(call);
            LLVMBasicBlockRef after = coro_split_after(s, call);
            /* `pause` answers whether the task may go on; the descriptor wait answers
             * nothing. */
            LLVMTypeRef answers = LLVMTypeOf(call);
            LLVMBasicBlockRef resumed = after;
            if (LLVMGetTypeKind(answers) != LLVMVoidTypeKind) {
                resumed = LLVMInsertBasicBlockInContext(s->c, after, "co.woken");
                LLVMPositionBuilderAtEnd(s->b, resumed);
                LLVMValueRef going = coro_call(s,
                    coro_declare(s, "prismio_aio_going_on", s->i32, NULL, 0), NULL, 0);
                LLVMValueRef value = LLVMBuildICmp(s->b, LLVMIntNE, going,
                                                   LLVMConstInt(s->i32, 0, 0), "co.going");
                if (LLVMGetIntTypeWidth(answers) > 1)
                    value = LLVMBuildZExt(s->b, value, answers, "");
                LLVMBuildBr(s->b, after);
                LLVMReplaceAllUsesWith(call, value);
            }
            LLVMInstructionEraseFromParent(call);
            LLVMPositionBuilderAtEnd(s->b, from);
            if (yields) {
                LLVMTypeRef two[2] = { s->ptr, s->ptr };
                LLVMValueRef at[2] = { LLVMBuildLoad2(s->b, s->ptr, worker, "co.on"), s->hdl };
                coro_call(s, coro_declare(s, "prismio_aio_yield", LLVMVoidTypeInContext(s->c),
                                          two, 2), at, 2);
            } else {
                coro_call(s, coro_declare(s, suspension, LLVMVoidTypeInContext(s->c), params,
                                          argc + 1), args, argc + 1);
            }
            coro_suspend(s, NULL, NULL, 0, resumed);
        } else {
            long at = coro_find(&s->plain, callee);
            coro_await(s, call, s->co.at[at], LLVMGetReturnType(LLVMGlobalGetValueType(callee)));
        }
    }
    LLVMValueRef ended = NULL;
    if (LLVMGetTypeKind(result) != LLVMVoidTypeKind) {
        LLVMPositionBuilderAtEnd(s->b, s->final);
        ended = LLVMBuildPhi(s->b, result, "co.ended");
    }
    for (size_t i = 0; i < rets.count; i++) {
        LLVMPositionBuilderBefore(s->b, rets.at[i]);
        if (ended) {
            LLVMValueRef v = LLVMGetOperand(rets.at[i], 0);
            LLVMBasicBlockRef in = LLVMGetInstructionParent(rets.at[i]);
            LLVMAddIncoming(ended, &v, &in, 1);
        }
        LLVMBuildBr(s->b, s->final);
        LLVMInstructionEraseFromParent(rets.at[i]);
    }

    /* The end. Whoever awaits this takes over; a task tells its scope; and with nobody
     * told yet (still on the awaiter's stack, or driven by plain code) the link says so. */
    LLVMBasicBlockRef linked = LLVMAppendBasicBlockInContext(s->c, fn, "co.linked");
    LLVMBasicBlockRef tell = LLVMAppendBasicBlockInContext(s->c, fn, "co.tell");
    LLVMBasicBlockRef early = LLVMAppendBasicBlockInContext(s->c, fn, "co.early");
    LLVMBasicBlockRef back = LLVMAppendBasicBlockInContext(s->c, fn, "co.back");
    LLVMBasicBlockRef leave = LLVMAppendBasicBlockInContext(s->c, fn, "co.leave");
    LLVMBasicBlockRef never = LLVMAppendBasicBlockInContext(s->c, fn, "co.never");
    LLVMPositionBuilderAtEnd(s->b, s->final);
    LLVMValueRef slot = coro_field(s, s->promise, s->prom, 0);
    LLVMValueRef link = LLVMBuildLoad2(s->b, s->ptr, slot, "co.link");
    LLVMBuildCondBr(s->b, LLVMBuildIsNull(s->b, link, "co.alone"), early, linked);
    LLVMPositionBuilderAtEnd(s->b, early);
    LLVMTypeRef word = LLVMInt64TypeInContext(s->c);
    LLVMValueRef one = LLVMConstInt(word, 1, 0);
    coro_answer(s, LLVMConstNull(s->ptr), ended);
    LLVMBasicBlockRef drop = LLVMInsertBasicBlockInContext(s->c, linked, "co.drop");
    LLVMValueRef ma[2] = { s->id, s->hdl };
    LLVMValueRef mine = coro_intr(s, "llvm.coro.free", NULL, 0, ma, 2);
    LLVMBuildCondBr(s->b, LLVMBuildIsNull(s->b, mine, "co.elided"), s->suspend_ret, drop);
    LLVMPositionBuilderAtEnd(s->b, drop);
    coro_call(s, s->free_fn, &mine, 1);
    LLVMBuildBr(s->b, s->suspend_ret);
    coro_answer(s, LLVMConstNull(s->ptr), ended);
    LLVMPositionBuilderAtEnd(s->b, linked);
    if (ended) LLVMBuildStore(s->b, ended, coro_field(s, s->promise, s->prom, 1));
    LLVMBasicBlockRef waited = LLVMInsertBasicBlockInContext(s->c, tell, "co.waited");
    LLVMBuildCondBr(s->b, LLVMBuildICmp(s->b, LLVMIntEQ, link,
        LLVMConstIntToPtr(LLVMConstInt(word, CORO_DRIVEN, 0), s->ptr), "co.driven"), leave, waited);
    LLVMPositionBuilderAtEnd(s->b, waited);
    LLVMValueRef bit = LLVMBuildAnd(s->b, LLVMBuildPtrToInt(s->b, link, word, ""), one, "");
    LLVMBuildCondBr(s->b, LLVMBuildICmp(s->b, LLVMIntNE, bit, LLVMConstNull(word), "co.spawned"),
                    tell, back);
    LLVMPositionBuilderAtEnd(s->b, tell);
    LLVMValueRef minus = LLVMConstInt(word, (unsigned long long)-1, 1);
    LLVMValueRef scope = LLVMBuildGEP2(s->b, s->i8, link, &minus, 1, "co.scope");
    LLVMTypeRef two[2] = { s->ptr, s->ptr };
    LLVMValueRef told[2] = { scope, s->hdl };
    coro_call(s, coro_declare(s, "prismio_aio_task_done", LLVMVoidTypeInContext(s->c), two, 2),
              told, 2);
    LLVMBuildBr(s->b, leave);
    LLVMPositionBuilderAtEnd(s->b, leave);
    coro_suspend(s, NULL, NULL, 0, never);
    /* `back` reads the link after the save, so that it takes no place in the frame. */
    LLVMPositionBuilderAtEnd(s->b, back);
    coro_suspend(s, slot, s->back, 1, never);
    LLVMPositionBuilderAtEnd(s->b, never);
    LLVMBuildUnreachable(s->b);

    LLVMPositionBuilderAtEnd(s->b, s->cleanup);
    LLVMValueRef fa[2] = { s->id, s->hdl };
    coro_answer(s, s->hdl, NULL);
    LLVMValueRef frame = coro_intr(s, "llvm.coro.free", NULL, 0, fa, 2);
    LLVMBasicBlockRef release = LLVMInsertBasicBlockInContext(s->c, s->suspend_ret, "co.release");
    LLVMBuildCondBr(s->b, LLVMBuildIsNull(s->b, frame, "co.elided"), s->suspend_ret, release);
    LLVMPositionBuilderAtEnd(s->b, release);
    coro_call(s, s->free_fn, &frame, 1);
    coro_answer(s, s->hdl, NULL);
    LLVMBuildBr(s->b, s->suspend_ret);

    LLVMPositionBuilderAtEnd(s->b, s->suspend_ret);
    LLVMValueRef ea[3] = { s->hdl, coro_false(s), LLVMConstNull(s->tok) };
    coro_intr(s, "llvm.coro.end", NULL, 0, ea, 3);
    LLVMValueRef both = LLVMBuildInsertValue(s->b, LLVMGetPoison(coro_started_type(s, result)),
                                             s->answer, 0, "");
    if (s->answered) both = LLVMBuildInsertValue(s->b, both, s->answered, 1, "");
    LLVMBuildRet(s->b, both);

    tmp_free(rets.at);
    tmp_free(follows);
    tmp_free(waits.at);
    tmp_free(allocas.at);
}

/* The body plain code calls: start the coroutine and drive it on this thread. */
static void coro_driver(Coro *s, LLVMValueRef f, LLVMValueRef g) {
    LLVMTypeRef result = LLVMGetReturnType(LLVMGlobalGetValueType(f));
    unsigned n = LLVMCountParams(f);
    LLVMValueRef *args = (LLVMValueRef *)malloc((n + 1) * sizeof(*args));
    for (unsigned i = 0; i < n; i++) args[i] = LLVMGetParam(f, i);
    args[n] = coro_false(s);
    LLVMPositionBuilderAtEnd(s->b, LLVMAppendBasicBlockInContext(s->c, f, "entry"));
    LLVMSetCurrentDebugLocation2(s->b, NULL);
    LLVMValueRef h = LLVMBuildExtractValue(s->b, coro_call(s, g, args, n + 1), 0, "co.root");
    tmp_free(args);
    LLVMBuildStore(s->b, LLVMConstIntToPtr(LLVMConstInt(LLVMInt64TypeInContext(s->c), CORO_DRIVEN, 0),
                                           s->ptr),
                   coro_field(s, coro_promise_type(s, result), coro_promise_of(s, h, result), 0));
    LLVMTypeRef two[2] = { s->ptr, s->ptr };
    LLVMValueRef drive[2] = { h, s->resume };
    coro_call(s, coro_declare(s, "prismio_aio_run_sync", LLVMVoidTypeInContext(s->c), two, 2),
              drive, 2);
    LLVMValueRef value = NULL;
    if (LLVMGetTypeKind(result) != LLVMVoidTypeKind) {
        LLVMTypeRef promise = coro_promise_type(s, result);
        value = LLVMBuildLoad2(s->b, result,
                               coro_field(s, promise, coro_promise_of(s, h, result), 1), "co.result");
    }
    coro_intr(s, "llvm.coro.destroy", NULL, 0, &h, 1);
    if (value) LLVMBuildRet(s->b, value);
    else LLVMBuildRetVoid(s->b);
}

static LLVMValueRef coro_helper(Coro *s, const char *name, const char *intrinsic) {
    LLVMTypeRef one = s->ptr;
    LLVMValueRef f = LLVMAddFunction(s->m, name,
        LLVMFunctionType(LLVMVoidTypeInContext(s->c), &one, 1, 0));
    LLVMSetLinkage(f, LLVMInternalLinkage);
    LLVMPositionBuilderAtEnd(s->b, LLVMAppendBasicBlockInContext(s->c, f, "entry"));
    LLVMValueRef h = LLVMGetParam(f, 0);
    coro_intr(s, intrinsic, NULL, 0, &h, 1);
    LLVMBuildRetVoid(s->b);
    return f;
}

/* A coroutine has to be split before code generation, at every level. */
static int module_has_coroutines(LLVMModuleRef m) {
    unsigned kind = LLVMGetEnumAttributeKindForName("presplitcoroutine", 17);
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f))
        if (LLVMGetEnumAttributeAtIndex(f, ~0U, kind)) return 1;
    return 0;
}

static int coro_lower(LLVMModuleRef m) {
    CoroList async = {0}, spawns = {0}, targets = {0};
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f))
        if (coro_is_async(f)) coro_push(&async, f);

    Coro s = {0};
    s.m = m;
    int failed = 0;

    /* A marker follows the call it turns into a task. */
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f))
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb))
            for (LLVMValueRef v = LLVMGetFirstInstruction(bb); v; v = LLVMGetNextInstruction(v)) {
                if (!coro_named(coro_callee(v), "prismio_aio_spawn_here")) continue;
                LLVMValueRef call = LLVMGetPreviousInstruction(v);
                while (call && !(coro_callee(call) && coro_is_async(coro_callee(call))))
                    call = LLVMGetPreviousInstruction(call);
                if (!call || !LLVMCountBasicBlocks(coro_callee(call))) {
                    fprintf(stderr, "error: a task on a Runtime has to be an `async fn` "
                                    "declared in this program\n");
                    failed = 1;
                    continue;
                }
                coro_push(&spawns, v);
                coro_push(&targets, call);
                if (coro_find(&s.plain, coro_callee(call)) < 0) coro_push(&s.plain, coro_callee(call));
            }

    /* What a task reaches, by the calls written: the channel operations there suspend. */
    CoroList reached = {0};
    for (size_t i = 0; i < targets.count; i++) {
        LLVMValueRef f = coro_callee(targets.at[i]);
        if (coro_find(&reached, f) < 0) coro_push(&reached, f);
    }
    for (size_t i = 0; i < reached.count; i++) {
        LLVMAddAttributeAtIndex(reached.at[i], ~0U,
            LLVMCreateStringAttribute(LLVMGetModuleContext(m), "prismio.task", 12, "", 0));
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(reached.at[i]); bb; bb = LLVMGetNextBasicBlock(bb))
            for (LLVMValueRef v = LLVMGetFirstInstruction(bb); v; v = LLVMGetNextInstruction(v)) {
                LLVMValueRef callee = coro_callee(v);
                if (callee && coro_is_async(callee) && coro_find(&reached, callee) < 0)
                    coro_push(&reached, callee);
            }
    }

    /* The ones that reach a suspension, to a fixed point. */
    for (int grew = 1; grew;) {
        grew = 0;
        for (size_t i = 0; i < async.count; i++) {
            LLVMValueRef f = async.at[i];
            if (coro_find(&s.plain, f) >= 0 || coro_suspension(f)) continue;
            for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb && !grew;
                 bb = LLVMGetNextBasicBlock(bb))
                for (LLVMValueRef v = LLVMGetFirstInstruction(bb); v; v = LLVMGetNextInstruction(v))
                    if (coro_suspends_at(&s, v)) {
                        coro_push(&s.plain, f);
                        grew = 1;
                        break;
                    }
        }
    }

    if (!failed && s.plain.count) {
        s.c = LLVMGetModuleContext(m);
        s.b = LLVMCreateBuilderInContext(s.c);
        s.i1 = LLVMInt1TypeInContext(s.c);
        s.i8 = LLVMInt8TypeInContext(s.c);
        s.i32 = LLVMInt32TypeInContext(s.c);
        s.ptr = LLVMPointerTypeInContext(s.c, 0);
        s.tok = LLVMTokenTypeInContext(s.c);

        /* A `--verify` build tracks frames as it tracks everything else. */
        LLVMTypeRef word = LLVMInt64TypeInContext(s.c);
        s.alloc_fn = LLVMGetNamedFunction(m, "aif_verify_alloc");
        s.free_fn = LLVMGetNamedFunction(m, s.alloc_fn ? "aif_verify_release" : "rt_free");
        if (!s.alloc_fn) s.alloc_fn = coro_declare(&s, "rt_base_alloc", s.ptr, &word, 1);
        if (!s.free_fn) s.free_fn = coro_declare(&s, "rt_free", LLVMVoidTypeInContext(s.c), &s.ptr, 1);
        LLVMGetParamTypes(LLVMGlobalGetValueType(s.alloc_fn), &s.size);

        LLVMTypeRef two[2] = { s.ptr, s.ptr };
        s.identity = LLVMAddFunction(m, "prismio.coro.identity",
                                     LLVMFunctionType(s.ptr, two, 2, 0));
        LLVMSetLinkage(s.identity, LLVMInternalLinkage);
        LLVMPositionBuilderAtEnd(s.b, LLVMAppendBasicBlockInContext(s.c, s.identity, "entry"));
        LLVMBuildRet(s.b, LLVMGetParam(s.identity, 0));
        s.back = LLVMAddFunction(m, "prismio.coro.back", LLVMFunctionType(s.ptr, two, 2, 0));
        LLVMSetLinkage(s.back, LLVMInternalLinkage);
        LLVMPositionBuilderAtEnd(s.b, LLVMAppendBasicBlockInContext(s.c, s.back, "entry"));
        LLVMBuildRet(s.b, LLVMBuildLoad2(s.b, s.ptr, LLVMGetParam(s.back, 0), "to"));
        s.resume = coro_helper(&s, "prismio.coro.resume", "llvm.coro.resume");
        s.destroy = coro_helper(&s, "prismio.coro.destroy", "llvm.coro.destroy");

        for (size_t i = 0; i < s.plain.count && !failed; i++)
            if (coro_arena_open_at_suspend(&s, s.plain.at[i])) {
                size_t len;
                const char *name = LLVMGetValueName2(s.plain.at[i], &len);
                const char *suffix = strstr(name, "__");
                fprintf(stderr, "error[P4001]: `%.*s` would hold an arena across an `await`, which "
                                "is not supported yet\n",
                        (int)(suffix ? suffix - name : (long)len), name);
                failed = 1;
            }
        if (!failed) {
            for (size_t i = 0; i < s.plain.count; i++)
                coro_push(&s.co, coro_clone(&s, s.plain.at[i]));
            coro_mark_cycles(&s);
            for (size_t i = 0; i < s.co.count; i++) {
                LLVMSetCurrentDebugLocation2(s.b, NULL);
                coro_build(&s, s.co.at[i],
                           LLVMGetReturnType(LLVMGlobalGetValueType(s.plain.at[i])));
            }
            for (size_t i = 0; i < s.plain.count; i++)
                coro_driver(&s, s.plain.at[i], s.co.at[i]);

            /* Each marked call: make the frame, tie it to the scope, queue it. */
            for (size_t i = 0; i < spawns.count; i++) {
                LLVMValueRef call = targets.at[i], marker = spawns.at[i];
                long at = coro_find(&s.plain, coro_callee(call));
                unsigned argc = LLVMGetNumArgOperands(call);
                LLVMValueRef *args = (LLVMValueRef *)malloc((argc + 1) * sizeof(*args));
                args[argc] = coro_false(&s);
                for (unsigned k = 0; k < argc; k++) args[k] = LLVMGetOperand(call, k);
                LLVMValueRef scope = LLVMGetOperand(marker, 0);
                LLVMPositionBuilderBefore(s.b, marker);
                LLVMSetCurrentDebugLocation2(s.b, LLVMInstructionGetDebugLoc(call)
                    ? LLVMInstructionGetDebugLoc(call) : NULL);
                LLVMValueRef h = LLVMBuildExtractValue(s.b, coro_call(&s, s.co.at[at], args, argc + 1),
                                                       0, "co.task");
                tmp_free(args);
                LLVMTypeRef result = LLVMGetReturnType(LLVMGlobalGetValueType(s.plain.at[at]));
                LLVMValueRef one = LLVMConstInt(LLVMInt64TypeInContext(s.c), 1, 0);
                LLVMValueRef tagged = LLVMBuildGEP2(s.b, s.i8, scope, &one, 1, "co.tagged");
                LLVMBuildStore(s.b, tagged, coro_field(&s, coro_promise_type(&s, result),
                                                       coro_promise_of(&s, h, result), 0));
                LLVMTypeRef four[4] = { s.ptr, s.ptr, s.ptr, s.ptr };
                LLVMValueRef queue[4] = { scope, h, s.resume, s.destroy };
                coro_call(&s, coro_declare(&s, "prismio_aio_spawn",
                                           LLVMVoidTypeInContext(s.c), four, 4), queue, 4);
                LLVMInstructionEraseFromParent(marker);
                LLVMInstructionEraseFromParent(call);
            }
            LLVMValueRef marker = LLVMGetNamedFunction(m, "prismio_aio_spawn_here");
            if (marker && !LLVMGetFirstUse(marker)) LLVMDeleteFunction(marker);
        }
        LLVMDisposeBuilder(s.b);
    }

    for (size_t i = 0; i < async.count; i++)
        LLVMRemoveStringAttributeAtIndex(async.at[i], ~0U, "prismio.async", 13);
    for (size_t i = 0; i < reached.count; i++)
        LLVMRemoveStringAttributeAtIndex(reached.at[i], ~0U, "prismio.task", 12);
    for (size_t i = 0; i < s.co.count; i++)
        LLVMRemoveStringAttributeAtIndex(s.co.at[i], ~0U, "prismio.task", 12);
    tmp_free(reached.at);
    g_coro_pause[0] = '\0';
    tmp_free(async.at);
    tmp_free(spawns.at);
    tmp_free(targets.at);
    tmp_free(s.plain.at);
    tmp_free(s.co.at);
    tmp_free(s.cyclic);
    return failed;
}

int ir_write_file(const char *filename) {
    char *err = NULL;

    if (resolve_function_addresses() != 0) return 1;
    if (coro_lower(g_module) != 0) return 1;

    if (LLVMVerifyModule(g_module, LLVMReturnStatusAction, &err)) {
        fprintf(stderr, "error: generated module failed verification\n");
        if (err) fprintf(stderr, "%s\n", err);
        if (err) LLVMDisposeMessage(err);
        dump_bad_module();
        return 1;
    }
    if (err) LLVMDisposeMessage(err);

    char *werr = NULL;
    if (LLVMPrintModuleToFile(g_module, filename, &werr)) {
        fprintf(stderr, "error: could not write %s: %s\n", filename, werr ? werr : "?");
        if (werr) LLVMDisposeMessage(werr);
        return 1;
    }
    return 0;
}

// -Os and -Oz: what clang writes on every function it defines at those levels.
// The pipeline's own heuristics (inlining, unrolling) read `optsize`; `minsize`
// is also what turns on AArch64's machine outliner, which a speed build must
// not have: on the hosted benchmarks it took 9.2% off `__text` and cost 4.1%
// geomean time, `sort_strings` 43% (2026-10-14).
static void mark_functions_for_size(LLVMModuleRef m, int minimum) {
    unsigned optsize = LLVMGetEnumAttributeKindForName("optsize", 7);
    unsigned minsize = LLVMGetEnumAttributeKindForName("minsize", 7);
    LLVMContextRef ctx = LLVMGetModuleContext(m);
    LLVMAttributeRef a_opt = LLVMCreateEnumAttribute(ctx, optsize, 0);
    LLVMAttributeRef a_min = LLVMCreateEnumAttribute(ctx, minsize, 0);
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        if (LLVMCountBasicBlocks(f) == 0) continue;
        LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex, a_opt);
        if (minimum) LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex, a_min);
    }
}

// `build -o x.ll`: the IR is the output, so the -O level applies to it here.
// It is the program's module alone -- the standard library's bitcode is merged
// only on the way to an object -- and no target machine is passed, so these are
// the target-independent passes. On the way to an object or the JIT the level
// is applied later, once, to the merged module.
int ir_write_output_file(const char *filename) {
    if (resolve_function_addresses() != 0) return 1;
    if (coro_lower(g_module) != 0) return 1;
    if (g_opt_level > 0) {
        if (g_opt_level >= IR_OPT_SIZE) {
            mark_functions_for_size(g_module, g_opt_level == IR_OPT_MIN_SIZE);
        }
        char pipeline[24];
        snprintf(pipeline, sizeof(pipeline), "default<%s>", pipeline_level(g_opt_level));
        LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
        LLVMErrorRef err = LLVMRunPasses(g_module, pipeline, NULL, options);
        LLVMDisposePassBuilderOptions(options);
        if (err) {
            char *msg = LLVMGetErrorMessage(err);
            fprintf(stderr, "error: optimization pipeline failed: %s\n", msg ? msg : "?");
            LLVMDisposeErrorMessage(msg);
            return 1;
        }
    }
    return ir_write_file(filename);
}

void ir_print(void) {
    char *s = LLVMPrintModuleToString(g_module);
    if (s) {
        printf("%s", s);
        LLVMDisposeMessage(s);
    }
}

// `prismio run --jit`
// `run` otherwise pays a full clang compile plus a link on every invocation to
// produce an executable it deletes moments later. The module is already in
// memory by the time compileSource asks for a build, so this hands it to LLJIT
// instead and calls `main` in this process.
// **Off by default and behind its own flag, deliberately.** Nothing here is on
// the emission path: codegen produces the same module either way, and a build
// that writes an object is untouched. This adds an execution path, not an
// emission one, which is why it cannot move any program's IR.
// Compiled in only on the real-headers path, for the reason given over the
// DIBuilder block in prismio_llvm.h: the linker checks names and not
// signatures, and this API is opaque handles passed by pointer.

#ifdef PRISMIO_LLVM_REAL_HEADERS

// Defined by generated code: the compiler's own `main` fills this process's copy
// (generateFunction, src/ir/module.psm). Referenced, never defined, so this
// stays a backend-only symbol reference and nothing changes about what a user
// binary links.
extern int prismio_argc;
extern char **prismio_argv;

// The arguments `prismio run` was given after `--`, held by build_driver.c for
// whichever runner starts the program.
extern char **compiler_pending_arguments(int *count);

// Reports an LLVMErrorRef and consumes it. Always returns 1 so callers can
// `return jit_failed(...)`.
static int jit_failed(const char *what, LLVMErrorRef err) {
    char *message = LLVMGetErrorMessage(err);   // consumes err
    fprintf(stderr, "ERROR: --jit: %s: %s\n", what, message ? message : "(no detail)");
    if (message) LLVMDisposeErrorMessage(message);
    return 1;
}

// Defined in lang_runtime.c, which every build of this compiler links. Declared
// here rather than included for the same reason prismio_argc is above.
extern char *str_with_capacity(int length);

// What the generator the JIT resolves against actually finds when it is asked
// for one of this process's own symbols.
typedef enum {
    // The name did not resolve at all. Whether it can is not the same question
    // on every platform, and is the whole of why `run --jit` fails on Windows
    // and nowhere else: a Mach-O executable exports its symbols to a `dlsym` by
    // default; an ELF one does when it was linked `-rdynamic`, which
    // tools/bootstrap.py passes for exactly this reason; build_driver.c exports
    // the native objects' symbols by list instead (unix_export_flags), falling
    // back to `-rdynamic`; a COFF executable exports nothing at all unless it was
    // linked with an export table, so `GetProcAddress` over the running .exe
    // finds none of the runtime a jitted module calls.
    JIT_PROCESS_OPAQUE = 0,
    // It resolved, to something that is not the copy this process calls.
    JIT_PROCESS_FOREIGN,
    JIT_PROCESS_OURS,
} JitProcessSymbols;

// **What ORC reports when a lookup fails names the module's own functions**, not
// the runtime ones it could not find -- `print__U64`, `println__String` and the
// rest fail to materialize because their dependencies did -- which reads as a
// codegen fault rather than a link one. So the question is asked directly here
// instead of inferred from that list.
//
// The address is compared, not merely tested for zero. Visibility alone left the
// more dangerous answer unasked: a name that resolves to *another* loaded
// module's copy is found, reports visible, and then corrupts the heap -- which
// is the failure the `malloc`/`free` definitions further down exist to prevent,
// seen from the other side, and which until now had no diagnostic at all.
//
// `str_with_capacity` rather than a console symbol: it is the seam every String
// producer allocates through, so it cannot quietly become dead the way
// `prismio_rt_println` did when std/io.psm stopped calling it.
static JitProcessSymbols jit_process_symbols(LLVMOrcLLJITRef jit) {
    LLVMOrcExecutorAddress address = 0;
    LLVMErrorRef err = LLVMOrcLLJITLookup(jit, &address, "str_with_capacity");
    if (err) {
        LLVMConsumeError(err);
        return JIT_PROCESS_OPAQUE;
    }
    if (address == 0) return JIT_PROCESS_OPAQUE;
    return address == (LLVMOrcExecutorAddress)(uintptr_t)(void *)&str_with_capacity
               ? JIT_PROCESS_OURS
               : JIT_PROCESS_FOREIGN;
}

// jit_failed, plus what the symbol list means given what the process turned out
// to be. The note follows the error rather than replacing it: the list is still
// the evidence, and this says how to read it.
static int jit_failed_unresolved(const char *what, LLVMErrorRef err,
                                 JitProcessSymbols symbols) {
    int status = jit_failed(what, err);
    if (symbols == JIT_PROCESS_OPAQUE) {
        fprintf(stderr,
                "note: --jit: this process exports none of its own symbols, so the "
                "runtime a jitted module calls cannot be resolved out of it. The "
                "symbols named above are the module's own; they failed because "
                "their dependencies did.\n");
    } else if (symbols == JIT_PROCESS_FOREIGN) {
        fprintf(stderr,
                "note: --jit: `str_with_capacity` resolved to a copy that is not "
                "this process's own, so a jitted module would allocate through a "
                "different runtime than the one handing it its values.\n");
    }
    return status;
}

// M1.1 -- the curated inlinable module, in process
// build_driver.c owns the decision to merge and the caching; this file owns the
// LLVM. That split is the same one everywhere else here: the driver drives
// clang, the backend touches the C API.
// **Why this is not a shell-out to llvm-extract and llvm-link.** Both ship with
// LLVM and both were used to develop this, but prismio_llvm.h exists because the
// official Windows installer ships LLVM-C.lib and the DLL and very little else,
// and CI runs three platforms. A feature that silently does nothing on one of
// them is worse than a feature that is off. The C API is already a hard
// dependency of this binary, so doing it here adds nothing to install.
// The output is byte-identical to `llvm-extract --func=... | sed 's/^define/&
// available_externally/'` on this runtime, which is how the port was checked.

// Empty a function without disturbing anything that referred to it.
//
// The C API has no Function::deleteBody, and the obvious loop -- erase basic
// blocks front to back -- breaks on any loop in the CFG: a back edge is a
// terminator in a later block naming an earlier one, so the earlier block still
// has a use when it is erased. Doing it in three passes avoids needing to know
// the CFG at all: drop the values first, then the instructions (which is what
// removes the block-to-block references, since a terminator *is* an
// instruction), and only then the now-unreferenced blocks.
static void ir_delete_function_body(LLVMValueRef fn) {
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb;
         bb = LLVMGetNextBasicBlock(bb)) {
        for (LLVMValueRef inst = LLVMGetFirstInstruction(bb); inst;
             inst = LLVMGetNextInstruction(inst)) {
            LLVMTypeRef ty = LLVMTypeOf(inst);
            if (LLVMGetTypeKind(ty) != LLVMVoidTypeKind) {
                LLVMReplaceAllUsesWith(inst, LLVMGetUndef(ty));
            }
        }
    }
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb;
         bb = LLVMGetNextBasicBlock(bb)) {
        LLVMValueRef inst = LLVMGetFirstInstruction(bb);
        while (inst) {
            LLVMValueRef next = LLVMGetNextInstruction(inst);
            LLVMInstructionEraseFromParent(inst);
            inst = next;
        }
    }
    while (LLVMGetFirstBasicBlock(fn)) {
        LLVMDeleteBasicBlock(LLVMGetFirstBasicBlock(fn));
    }
}

// 1 for a named root, 2 for a private cold block Clang outlined from that root.
// The latter must keep its internal body: the root calls it after -O2, but no
// runtime object exports it. Treating it as an external declaration is the same
// undefined-symbol bug the curated closure rule exists to prevent.
static int ir_curated_function_kind(const char *name,
                                    const char *const *names, int count) {
    for (int i = 0; i < count; i++) {
        if (strcmp(name, names[i]) == 0) return 1;
        size_t n = strlen(names[i]);
        if (strncmp(name, names[i], n) == 0 && strncmp(name + n, ".cold.", 6) == 0) {
            return 2;
        }
    }
    return 0;
}

// Ready DataView metadata does not change before the view is consumed. Marking
// the lookup loads invariant gives LICM that language/runtime fact without an
// `llvm.assume` instruction inside every source loop. The latter did hoist the
// bases, but the loop vectorizer then rejected the assumption call itself.
static void ir_mark_data_view_lookup_loads_invariant(LLVMContextRef ctx,
                                                     LLVMValueRef fn) {
    unsigned kind = LLVMGetMDKindIDInContext(ctx, "invariant.load",
                                             strlen("invariant.load"));
    LLVMMetadataRef empty = LLVMMDNodeInContext2(ctx, NULL, 0);
    LLVMValueRef metadata = LLVMMetadataAsValue(ctx, empty);
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(fn); block;
         block = LLVMGetNextBasicBlock(block)) {
        for (LLVMValueRef inst = LLVMGetFirstInstruction(block); inst;
             inst = LLVMGetNextInstruction(inst)) {
            if (LLVMGetInstructionOpcode(inst) == LLVMLoad) {
                LLVMSetMetadata(inst, kind, metadata);
            }
        }
    }
}

static int is_elem_size_load(LLVMContextRef ctx, LLVMValueRef inst) {
    if (LLVMGetInstructionOpcode(inst) != LLVMLoad) return 0;
    if (LLVMTypeOf(inst) != LLVMInt32TypeInContext(ctx)) return 0;
    LLVMValueRef ptr = LLVMGetOperand(inst, 0);
    if (!ptr || LLVMGetInstructionOpcode(ptr) != LLVMGetElementPtr) return 0;
    int num_ops = LLVMGetNumOperands(ptr);
    for (int i = 1; i < num_ops; i++) {
        LLVMValueRef idx = LLVMGetOperand(ptr, i);
        if (LLVMIsAConstantInt(idx)) {
            unsigned long long val = LLVMConstIntGetZExtValue(idx);
            if (val == 36 || (num_ops == 3 && i == 2 && val == 6)) {
                return 1;
            }
        }
    }
    return 0;
}

static void ir_tag_list_mutator_decl(LLVMContextRef ctx, LLVMValueRef fn) {
    unsigned k_mem = LLVMGetEnumAttributeKindForName("memory", 6);
    if (k_mem) {
        LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(ctx, k_mem, 15));
    }
    unsigned k_nounwind = LLVMGetEnumAttributeKindForName("nounwind", 8);
    if (k_nounwind) {
        LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(ctx, k_nounwind, 0));
    }
    unsigned k_willreturn = LLVMGetEnumAttributeKindForName("willreturn", 10);
    if (k_willreturn) {
        LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(ctx, k_willreturn, 0));
    }
    unsigned k_cap = LLVMGetEnumAttributeKindForName("captures", 8);
    if (k_cap) {
        LLVMAddAttributeAtIndex(fn, 1, LLVMCreateEnumAttribute(ctx, k_cap, 0));
    }
    unsigned k_nonnull = LLVMGetEnumAttributeKindForName("nonnull", 7);
    if (k_nonnull) {
        LLVMAddAttributeAtIndex(fn, 1, LLVMCreateEnumAttribute(ctx, k_nonnull, 0));
    }
}

// A string literal, as clang writes one: constant bytes whose address nobody may
// compare. A curated body that names one takes a copy of it into the program, since
// the runtime object exports no symbol for it.
static int ir_is_string_literal_global(LLVMValueRef g) {
    LLVMValueRef init = LLVMGetInitializer(g);
    return init && LLVMGetLinkage(g) == LLVMPrivateLinkage && LLVMIsGlobalConstant(g)
        && LLVMGetUnnamedAddress(g) == LLVMGlobalUnnamedAddr
        && LLVMIsAConstantDataSequential(init);
}

// Read `runtime_ir`, keep the named functions as `available_externally` bodies
// plus their compiler-generated private cold blocks, reduce everything else to
// a declaration, drop what nothing refers to, and write the result to
// `out_path`. Returns 0 on success.
//
// `available_externally` is the whole point: the body is there for the inliner
// and emits no code, so a call the inliner declines still resolves to the
// runtime archive and nothing is defined twice.
int ir_curate_module(const char *runtime_ir, const char *const *names, int count,
                     const char *out_path) {
    LLVMContextRef ctx = LLVMContextCreate();
    LLVMMemoryBufferRef buf = NULL;
    char *err = NULL;

    if (LLVMCreateMemoryBufferWithContentsOfFile(runtime_ir, &buf, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        LLVMContextDispose(ctx);
        return 1;
    }

    LLVMModuleRef m = NULL;
    // Takes the buffer either way, so it must not be disposed here -- the same
    // ownership rule the JIT path documents.
    if (LLVMParseIRInContext(ctx, buf, &m, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        LLVMContextDispose(ctx);
        return 1;
    }

    for (LLVMValueRef fn = LLVMGetFirstFunction(m); fn; fn = LLVMGetNextFunction(fn)) {
        if (!LLVMGetFirstBasicBlock(fn)) continue;  // already a declaration
        size_t len = 0;
        const char *name = LLVMGetValueName2(fn, &len);
        int curated = ir_curated_function_kind(name, names, count);
        if (curated == 1) {
            if (strcmp(name, "list_len") == 0) {
                for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(fn); block;
                     block = LLVMGetNextBasicBlock(block)) {
                    for (LLVMValueRef inst = LLVMGetFirstInstruction(block); inst;
                         inst = LLVMGetNextInstruction(inst)) {
                        if (LLVMGetInstructionOpcode(inst) == LLVMLoad
                                && LLVMTypeOf(inst) == LLVMInt32TypeInContext(ctx)) {
                            tag_list_count_range(ctx, inst);
                        }
                    }
                }
            }
            if (strcmp(name, "list_get_inline_scalar") == 0
                    || strcmp(name, "list_set_inline_scalar") == 0
                    || strcmp(name, "list_push_inline_scalar") == 0
                    || strcmp(name, "list_get_inline") == 0
                    || strcmp(name, "list_str_data") == 0
                    || strcmp(name, "list_str_word") == 0
                    || strcmp(name, "list_push_str") == 0
                    || strcmp(name, "list_set_str") == 0) {
                unsigned kind = LLVMGetMDKindIDInContext(ctx, "invariant.load", 14);
                LLVMMetadataRef empty = LLVMMDNodeInContext2(ctx, NULL, 0);
                LLVMValueRef inv_md = LLVMMetadataAsValue(ctx, empty);
                for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(fn); block;
                     block = LLVMGetNextBasicBlock(block)) {
                    for (LLVMValueRef inst = LLVMGetFirstInstruction(block); inst;
                         inst = LLVMGetNextInstruction(inst)) {
                        if (is_elem_size_load(ctx, inst)) {
                            LLVMSetMetadata(inst, kind, inv_md);
                            tag_list_count_range(ctx, inst);
                        }
                    }
                }
            }
            if (strcmp(name, "data_view_check_index") == 0
                    || strcmp(name, "data_view_column") == 0
                    || strcmp(name, "data_view_len") == 0) {
                ir_mark_data_view_lookup_loads_invariant(ctx, fn);
            }
            LLVMSetLinkage(fn, LLVMAvailableExternallyLinkage);
        } else if (curated == 2) {
            // Keep the internal definition and linkage. If the root inlines,
            // this helper is emitted only in that program and cannot collide
            // with any runtime symbol.
        } else {
            ir_delete_function_body(fn);
            LLVMSetLinkage(fn, LLVMExternalLinkage);
        }
    }

    // A `static` in C is `internal` here, and an internal *declaration* is not
    // valid IR. These become external declarations, which is sound only because
    // nothing curated references them -- run_curated_closure_test is what
    // asserts that, and the dead-declaration sweep below removes them anyway
    // whenever it holds. A string literal is the exception: it keeps its bytes
    // (ir_is_string_literal_global), so a curated body may print a message.
    for (LLVMValueRef g = LLVMGetFirstGlobal(m); g; g = LLVMGetNextGlobal(g)) {
        if (LLVMGetInitializer(g) && !ir_is_string_literal_global(g)) {
            LLVMSetInitializer(g, NULL);
            LLVMSetLinkage(g, LLVMExternalLinkage);
        }
    }

    // What llvm-extract gets from GlobalDCE. Without it the module carries every
    // declaration in the runtime -- valid, but roughly four times the bytes for
    // the merge to parse on every build. A fixpoint because deleting one
    // declaration can be what makes the next one unreferenced.
    int removed = 1;
    while (removed) {
        removed = 0;
        for (LLVMValueRef fn = LLVMGetFirstFunction(m); fn; ) {
            LLVMValueRef next = LLVMGetNextFunction(fn);
            if (!LLVMGetFirstBasicBlock(fn) && !LLVMGetFirstUse(fn)) {
                size_t len = 0;
                const char *name = LLVMGetValueName2(fn, &len);
                int curated = ir_curated_function_kind(name, names, count);
                if (!curated) { LLVMDeleteFunction(fn); removed = 1; }
            }
            fn = next;
        }
        for (LLVMValueRef g = LLVMGetFirstGlobal(m); g; ) {
            LLVMValueRef next = LLVMGetNextGlobal(g);
            if ((!LLVMGetInitializer(g) || ir_is_string_literal_global(g)) && !LLVMGetFirstUse(g)) {
                LLVMDeleteGlobal(g);
                removed = 1;
            }
            g = next;
        }
    }

    for (LLVMValueRef fn = LLVMGetFirstFunction(m); fn; fn = LLVMGetNextFunction(fn)) {
        if (!LLVMGetFirstBasicBlock(fn)) {
            size_t len = 0;
            const char *name = LLVMGetValueName2(fn, &len);
            if (strcmp(name, "list_push_inline_scalar_slow") == 0
                    || strcmp(name, "list_inline_grow") == 0
                    || strcmp(name, "list_push_grow") == 0
                    || strcmp(name, "list_set_elem_owner") == 0
                    || strcmp(name, "list_set_elem_releaser") == 0
                    || strcmp(name, "list_set") == 0
                    || strcmp(name, "list_push") == 0) {
                ir_tag_list_mutator_decl(ctx, fn);
            }
            if (strcmp(name, "list_new") == 0
                    || strcmp(name, "list_new_inline") == 0
                    || strcmp(name, "list_new_with_capacity") == 0
                    || strcmp(name, "list_new_with_capacity_inline") == 0
                    || strcmp(name, "list_new_filled_inline") == 0) {
                unsigned k_noalias = LLVMGetEnumAttributeKindForName("noalias", 7);
                if (k_noalias) {
                    LLVMAddAttributeAtIndex(fn, 0u, LLVMCreateEnumAttribute(ctx, k_noalias, 0));
                }
                unsigned k_mem = LLVMGetEnumAttributeKindForName("memory", 6);
                if (k_mem) {
                    LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(ctx, k_mem, 12));
                }
                unsigned k_nounwind = LLVMGetEnumAttributeKindForName("nounwind", 8);
                if (k_nounwind) {
                    LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(ctx, k_nounwind, 0));
                }
                unsigned k_willreturn = LLVMGetEnumAttributeKindForName("willreturn", 10);
                if (k_willreturn) {
                    LLVMAddAttributeAtIndex(fn, ~0U, LLVMCreateEnumAttribute(ctx, k_willreturn, 0));
                }
            }
        }
    }

    int failed = 0;
    if (LLVMVerifyModule(m, LLVMReturnStatusAction, &err) != 0) {
        fprintf(stderr, "ERROR: curated module failed verification: %s\n",
                err ? err : "(no detail)");
        failed = 1;
    }
    if (err) { LLVMDisposeMessage(err); err = NULL; }

    if (!failed && LLVMPrintModuleToFile(m, out_path, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        failed = 1;
    }

    LLVMDisposeModule(m);
    LLVMContextDispose(ctx);
    return failed;
}

// Link `src_ir` into `dest_ir` and write the result. Returns 0 on success.
//
// LLVMLinkModules2 consumes the source module, so it must not be disposed here
// on success -- the same ownership shape as LLVMParseIRInContext above.
static void clear_packaging_target_attributes(LLVMModuleRef library);

int ir_link_modules(const char *dest_ir, const char *src_ir, const char *out_path) {
    LLVMContextRef ctx = LLVMContextCreate();
    LLVMMemoryBufferRef dbuf = NULL, sbuf = NULL;
    LLVMModuleRef dm = NULL, sm = NULL;
    char *err = NULL;

    if (LLVMCreateMemoryBufferWithContentsOfFile(dest_ir, &dbuf, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        LLVMContextDispose(ctx);
        return 1;
    }
    if (LLVMParseIRInContext(ctx, dbuf, &dm, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        LLVMContextDispose(ctx);
        return 1;
    }
    if (LLVMCreateMemoryBufferWithContentsOfFile(src_ir, &sbuf, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        LLVMDisposeModule(dm);
        LLVMContextDispose(ctx);
        return 1;
    }
    if (LLVMParseIRInContext(ctx, sbuf, &sm, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        LLVMDisposeModule(dm);
        LLVMContextDispose(ctx);
        return 1;
    }

    int failed = 0;
    // The curated bodies carry the packaging machine's CPU and feature strings, and the program's
    // functions carry none, so the inliner answers "conflicting attributes" for every one of them.
    // The target is the final compile's to choose, as it is for the runtime modules above.
    clear_packaging_target_attributes(sm);
    if (strncmp(LLVMGetTarget(dm), "wasm", 4) == 0) LLVMSetTarget(sm, LLVMGetTarget(dm));
    if (LLVMLinkModules2(dm, sm) != 0) {
        fprintf(stderr, "ERROR: could not merge the curated runtime module\n");
        failed = 1;  // sm is consumed even on failure
    }

    if (!failed && LLVMPrintModuleToFile(dm, out_path, &err) != 0) {
        if (err) LLVMDisposeMessage(err);
        failed = 1;
    }
    LLVMDisposeModule(dm);
    LLVMContextDispose(ctx);
    return failed;
}

static void copy_attributes_at_index(LLVMValueRef from, LLVMValueRef to,
                                     LLVMAttributeIndex index) {
    unsigned count = LLVMGetAttributeCountAtIndex(from, index);
    if (!count) return;

    LLVMAttributeRef* attributes =
        (LLVMAttributeRef*)malloc(sizeof(LLVMAttributeRef) * count);
    if (!attributes) return;
    LLVMGetAttributesAtIndex(from, index, attributes);
    for (unsigned i = 0; i < count; i++) {
        LLVMAddAttributeAtIndex(to, index, attributes[i]);
    }
    tmp_free(attributes);
}

// The program module owns the language-level declaration contract. LLVM's
// linker quite reasonably prefers the attributes on an incoming definition,
// but clang cannot infer Prismio facts such as rt_free being the matching
// deallocator for malloc. Preserve those facts on the definition before the
// declaration is replaced. This is intentionally generic: PLIB functions keep
// their ownership/alias contracts by the same rule, without maintaining a list
// of privileged runtime names.
static void preserve_program_declaration_contracts(LLVMModuleRef program,
                                                   LLVMModuleRef library) {
    for (LLVMValueRef declaration = LLVMGetFirstFunction(program); declaration;
         declaration = LLVMGetNextFunction(declaration)) {
        if (LLVMCountBasicBlocks(declaration) != 0) continue;

        size_t name_len = 0;
        const char* name = LLVMGetValueName2(declaration, &name_len);
        if (!name || !name_len) continue;

        LLVMValueRef definition = LLVMGetNamedFunction(library, name);
        if (!definition || LLVMCountBasicBlocks(definition) == 0) continue;
        if (LLVMCountParams(declaration) != LLVMCountParams(definition)) continue;

        copy_attributes_at_index(declaration, definition,
                                 LLVMAttributeFunctionIndex);
        copy_attributes_at_index(declaration, definition,
                                 LLVMAttributeReturnIndex);
        unsigned params = LLVMCountParams(declaration);
        for (unsigned i = 1; i <= params; i++) {
            copy_attributes_at_index(declaration, definition, i);
        }
    }
}

// Packaged C bitcode is target-shaped but not target-owned. Clang stamps every
// C function with the CPU/features of the packaging machine; retaining those
// strings after merging makes LLVM reject otherwise profitable inlining into
// attribute-less Prismio functions as "conflicting attributes". The final
// clang invocation already selects the build target for the combined module,
// so discard only these per-function code-generation choices and let that one
// invocation apply a coherent target policy to the whole program.
static void clear_packaging_target_attributes(LLVMModuleRef library) {
    static const char* const keys[] = {
        "target-cpu", "target-features", "tune-cpu",
    };
    for (LLVMValueRef function = LLVMGetFirstFunction(library); function;
         function = LLVMGetNextFunction(function)) {
        for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            LLVMRemoveStringAttributeAtIndex(
                function, LLVMAttributeFunctionIndex, keys[i],
                (unsigned)strlen(keys[i]));
        }
    }
}

// Remember which definitions arrived through PLIB/runtime modules. They cannot
// be pruned one module at a time: a later runtime module may still refer to a
// symbol from an earlier one. The final runtime merge removes imported
// definitions with no IR users, then repeats because deleting one wrapper can
// make its callees dead. Reachable definitions retain external linkage, so this
// does not feed a stronger visibility promise into LLVM's inliner.
static void mark_imported_definitions(LLVMModuleRef library) {
    static const char key[] = "prismio-imported";
    LLVMContextRef context = LLVMGetModuleContext(library);
    for (LLVMValueRef function = LLVMGetFirstFunction(library); function;
         function = LLVMGetNextFunction(function)) {
        if (LLVMCountBasicBlocks(function) == 0) continue;
        LLVMAddAttributeAtIndex(
            function, LLVMAttributeFunctionIndex,
            LLVMCreateStringAttribute(context, key, sizeof(key) - 1, "", 0));
    }
}

static void prune_unused_imported_definitions(LLVMModuleRef module) {
    static const char key[] = "prismio-imported";
    int removed = 1;
    while (removed) {
        removed = 0;
        for (LLVMValueRef function = LLVMGetFirstFunction(module); function; ) {
            LLVMValueRef next = LLVMGetNextFunction(function);
            LLVMAttributeRef marker = LLVMGetStringAttributeAtIndex(
                function, LLVMAttributeFunctionIndex, key, sizeof(key) - 1);
            if (marker && LLVMCountBasicBlocks(function) != 0
                    && !LLVMGetFirstUse(function)) {
                LLVMDeleteFunction(function);
                removed = 1;
            }
            function = next;
        }
    }
    for (LLVMValueRef function = LLVMGetFirstFunction(module); function;
         function = LLVMGetNextFunction(function)) {
        LLVMRemoveStringAttributeAtIndex(
            function, LLVMAttributeFunctionIndex, key, sizeof(key) - 1);
    }
}

// RtList's inline-element stride is immutable: typed lists receive it in their
// constructor, and untyped lists remain boxed with a zero stride. The old
// curated-runtime path attached that fact only inside a hand-written list of
// hot accessors. Full runtime bitcode can state it structurally instead:
// recognize every load of the field in every imported body. This lets
// LICM/loop-unswitching hoist the layout choice without deciding in advance
// which runtime functions deserve optimization.
static void mark_runtime_structural_invariants(LLVMContextRef ctx,
                                               LLVMModuleRef runtime) {
    unsigned invariant_kind =
        LLVMGetMDKindIDInContext(ctx, "invariant.load", 14);
    LLVMMetadataRef empty = LLVMMDNodeInContext2(ctx, NULL, 0);
    LLVMValueRef invariant = LLVMMetadataAsValue(ctx, empty);

    for (LLVMValueRef function = LLVMGetFirstFunction(runtime); function;
         function = LLVMGetNextFunction(function)) {
        for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block;
             block = LLVMGetNextBasicBlock(block)) {
            for (LLVMValueRef instruction = LLVMGetFirstInstruction(block);
                 instruction;
                 instruction = LLVMGetNextInstruction(instruction)) {
                if (!is_elem_size_load(ctx, instruction)) continue;
                LLVMSetMetadata(instruction, invariant_kind, invariant);
                tag_list_count_range(ctx, instruction);
            }
        }
    }
}

// A precompiled module is an optimisation-bearing library interface, not merely
// another implementation object. Give eligible concrete functions the same
// modest hint at that boundary and leave the final decision to LLVM's cost
// model. A zero cost limit admits the whole source-level PLIB; runtime
// callers use a uniform small-function limit. This avoids
// the greedy bottom-up failure where a small runtime helper first expands into
// a std function, making the more valuable std-to-program inline miss the
// ordinary threshold. `inlinehint` raises that threshold; it is neither
// `alwaysinline` nor a hand-maintained list of blessed functions.
static unsigned function_interface_cost(LLVMValueRef function,
                                        unsigned stop_after) {
    unsigned cost = 0;
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block;
         block = LLVMGetNextBasicBlock(block)) {
        for (LLVMValueRef instruction = LLVMGetFirstInstruction(block);
             instruction;
             instruction = LLVMGetNextInstruction(instruction)) {
            // A call carries substantially more expansion/call-graph risk than
            // arithmetic or a field access. This is only an eligibility filter;
            // LLVM's real target-aware inline cost model still decides later.
            LLVMOpcode opcode = LLVMGetInstructionOpcode(instruction);
            cost += (opcode == LLVMCall || opcode == LLVMInvoke) ? 16u : 1u;
            if (stop_after && cost > stop_after) return cost;
        }
    }
    return cost;
}

static int function_calls_named(LLVMValueRef function, const char *wanted) {
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block;
         block = LLVMGetNextBasicBlock(block)) {
        for (LLVMValueRef instruction = LLVMGetFirstInstruction(block);
             instruction;
             instruction = LLVMGetNextInstruction(instruction)) {
            LLVMOpcode opcode = LLVMGetInstructionOpcode(instruction);
            if (opcode != LLVMCall && opcode != LLVMInvoke) continue;
            LLVMValueRef callee = LLVMGetCalledValue(instruction);
            if (!callee) continue;
            size_t name_len = 0;
            const char *name = LLVMGetValueName2(callee, &name_len);
            if (name && strlen(wanted) == name_len
                    && memcmp(name, wanted, name_len) == 0) return 1;
        }
    }
    return 0;
}

static void mark_library_interface_functions(LLVMModuleRef program,
                                             LLVMModuleRef library,
                                             unsigned cost_limit) {
    unsigned kind = LLVMGetEnumAttributeKindForName("inlinehint", 10);
    if (!kind) return;
    for (LLVMValueRef function = LLVMGetFirstFunction(library); function;
         function = LLVMGetNextFunction(function)) {
        if (LLVMCountBasicBlocks(function) == 0) continue;
        // Environment inspection and TLS-address selection are process/thread
        // policy, not arithmetic to expose to a caller. Their calls remain
        // dynamic after inlining, while the expanded control flow changes the
        // greedy inliner's later decisions and register allocation. Preserve a
        // boundary for any imported wrapper with either semantic shape; this is
        // deliberately a property of the IR, not a list of benchmark or runtime
        // function names.
        if (function_calls_named(function, "getenv")
                || function_calls_named(function,
                                        "llvm.threadlocal.address.p0")) {
            unsigned noinline_kind =
                LLVMGetEnumAttributeKindForName("noinline", 8);
            if (noinline_kind) {
                LLVMAddAttributeAtIndex(
                    function, LLVMAttributeFunctionIndex,
                    LLVMCreateEnumAttribute(
                        LLVMGetModuleContext(library), noinline_kind, 0));
            }
            continue;
        }
        unsigned cost = function_interface_cost(function, cost_limit);
        if (cost_limit && cost > cost_limit) continue;
        LLVMAttributeRef hint =
            LLVMCreateEnumAttribute(LLVMGetModuleContext(library), kind, 0);
        LLVMAddAttributeAtIndex(function, LLVMAttributeFunctionIndex, hint);

        size_t name_len = 0;
        const char* name = LLVMGetValueName2(function, &name_len);
        LLVMValueRef declaration =
            name && name_len ? LLVMGetNamedFunction(program, name) : NULL;
        if (declaration) {
            LLVMAddAttributeAtIndex(declaration, LLVMAttributeFunctionIndex,
                                    hint);
        }
    }
}

// A workload build gives every extern the runtime does not provide a body that
// calls `rt_workload_stub` (generateExternStub, src/ir/module.psm), so a
// workload cannot reach the file system, the environment or its input. Some of
// those names are the runtime's own capabilities -- `read_file`, `proc_*`,
// `io_stdin_*` -- and the runtime module defines them too. Two definitions of
// one name do not link: "symbol multiply defined", and the workload silently
// fell back to the static profile. Every workload importing std.fs or
// std.process did, and std.io.input would have made it every one reading input.
//
// The stub has to win. `available_externally` is the linkage that says "this
// body is a copy of one defined elsewhere", so the linker keeps the program's
// and discards the runtime's.
static void yield_to_workload_stubs(LLVMModuleRef program, LLVMModuleRef library) {
    for (LLVMValueRef function = LLVMGetFirstFunction(library); function;
         function = LLVMGetNextFunction(function)) {
        if (LLVMCountBasicBlocks(function) == 0) continue;
        size_t name_len = 0;
        const char *name = LLVMGetValueName2(function, &name_len);
        if (!name || !name_len) continue;
        LLVMValueRef stub = LLVMGetNamedFunction(program, name);
        if (!stub || LLVMCountBasicBlocks(stub) == 0) continue;
        if (!function_calls_named(stub, "rt_workload_stub")) continue;
        LLVMSetLinkage(function, LLVMAvailableExternallyLinkage);
    }
}

// Link every selected PLIB/runtime bitcode module in one LLVM context. Parsing
// and printing the growing program once per input made a module-wise package
// accidentally quadratic in serialization work; a large program crossed the
// text-IR boundary sixteen times before optimization. The artifacts remain
// independently replaceable and independently validated on disk, but linking
// them is one transaction and the final clang invocation sees the same graph.
// The merged module of a build, kept in memory for ir_emit_object rather than
// printed to `out_path` and parsed straight back. For the benchmark suite that
// round trip was 5 MB of text; for the compiler, 16 MB. `out_path` still names
// it, so ir_emit_object can tell it is the module it was asked for.
static int g_hold_merged = 0;
static LLVMContextRef g_held_ctx = NULL;
static LLVMModuleRef g_held_module = NULL;
static char *g_held_path = NULL;

void ir_hold_merged_module(int on) { g_hold_merged = on ? 1 : 0; }

// A held module nothing took -- a build that failed before emission.
void ir_release_held_module(void) {
    if (g_held_module) LLVMDisposeModule(g_held_module);
    if (g_held_ctx) LLVMContextDispose(g_held_ctx);
    tmp_free(g_held_path);
    g_held_module = NULL;
    g_held_ctx = NULL;
    g_held_path = NULL;
}

#ifdef PRISMIO_LLVM_BRIDGE
static int link_library_modules_lazy(LLVMContextRef ctx, LLVMModuleRef dm,
                                     const char *const *src_irs,
                                     const int *link_modes, int module_count);
#else
static int link_library_modules_whole(LLVMContextRef ctx, LLVMModuleRef dm,
                                      const char *const *src_irs,
                                      const int *link_modes, int module_count);
#endif

int ir_link_library_modules(const char *dest_ir,
                            const char *const *src_irs,
                            const int *link_modes, int module_count,
                            const char *out_path) {
    LLVMContextRef ctx = LLVMContextCreate();
    LLVMMemoryBufferRef dbuf = NULL;
    LLVMModuleRef dm = NULL;
    char *err = NULL;

    if (LLVMCreateMemoryBufferWithContentsOfFile(dest_ir, &dbuf, &err) != 0) {
        fprintf(stderr, "ERROR: could not read program IR %s: %s\n", dest_ir,
                err ? err : "(no detail)");
        if (err) LLVMDisposeMessage(err);
        LLVMContextDispose(ctx);
        return 1;
    }
    if (LLVMParseIRInContext(ctx, dbuf, &dm, &err) != 0) {
        fprintf(stderr, "ERROR: could not parse program IR %s: %s\n", dest_ir,
                err ? err : "(no detail)");
        if (err) LLVMDisposeMessage(err);
        LLVMContextDispose(ctx);
        return 1;
    }
    int failed;
#ifdef PRISMIO_LLVM_BRIDGE
    failed = link_library_modules_lazy(ctx, dm, src_irs, link_modes, module_count);
#else
    failed = link_library_modules_whole(ctx, dm, src_irs, link_modes, module_count);
#endif

    if (!failed) prune_unused_imported_definitions(dm);
    if (!failed && g_hold_merged) {
        ir_release_held_module();
        g_held_path = (char *)malloc(strlen(out_path) + 1);
        if (g_held_path) {
            strcpy(g_held_path, out_path);
            g_held_ctx = ctx;
            g_held_module = dm;
            return 0;
        }
    }
    if (!failed && LLVMPrintModuleToFile(dm, out_path, &err) != 0) {
        fprintf(stderr, "ERROR: could not write merged program IR: %s\n",
                err ? err : "(no detail)");
        if (err) LLVMDisposeMessage(err);
        failed = 1;
    }
    LLVMDisposeModule(dm);
    LLVMContextDispose(ctx);
    return failed;
}

// The passes every library module gets before it is linked, whichever way it was
// read. Each is per function and reads only attributes or that function's own
// body, so on a lazily read module they see exactly the functions materialised.
static void prepare_library_module(LLVMContextRef ctx, LLVMModuleRef dm,
                                   LLVMModuleRef sm, int link_mode) {
    preserve_program_declaration_contracts(dm, sm);
    clear_packaging_target_attributes(sm);
    yield_to_workload_stubs(dm, sm);
    mark_imported_definitions(sm);
    // Apply one structural policy to both PLIB and runtime boundaries.
    // Large or call-heavy helpers remain visible to ordinary LTO, but do
    // not change the greedy inliner's order merely because they were
    // shipped as bitcode rather than source/archive code.
    mark_library_interface_functions(dm, sm, 192u);
    if (link_mode != 1) mark_runtime_structural_invariants(ctx, sm);
}

#ifndef PRISMIO_LLVM_BRIDGE
static int link_library_modules_whole(LLVMContextRef ctx, LLVMModuleRef dm,
                                      const char *const *src_irs,
                                      const int *link_modes, int module_count) {
    char *err = NULL;
    int failed = 0;
    for (int i = 0; i < module_count && !failed; i++) {
        const char *role = link_modes[i] == 1
            ? "standard-library" : "runtime";
        LLVMMemoryBufferRef sbuf = NULL;
        LLVMModuleRef sm = NULL;
        if (LLVMCreateMemoryBufferWithContentsOfFile(src_irs[i], &sbuf, &err) != 0) {
            fprintf(stderr, "ERROR: Prismio %s module is unreadable: %s\n"
                    "       Reinstall Prismio and try again.\n",
                    role, src_irs[i]);
            if (err) { LLVMDisposeMessage(err); err = NULL; }
            failed = 1;
            break;
        }
        if (LLVMParseIRInContext(ctx, sbuf, &sm, &err) != 0) {
            fprintf(stderr, "ERROR: Prismio %s module is invalid: %s\n"
                    "       Reinstall Prismio and try again.\n",
                    role, src_irs[i]);
            if (err) { LLVMDisposeMessage(err); err = NULL; }
            failed = 1;
            break;
        }

        prepare_library_module(ctx, dm, sm, link_modes[i]);
        // clang spells `wasm32-wasip3` with the vendor filled in, and the two
        // name one target: without this every module merged warns about it.
        if (strncmp(LLVMGetTarget(dm), "wasm", 4) == 0) LLVMSetTarget(sm, LLVMGetTarget(dm));
        if (LLVMLinkModules2(dm, sm) != 0) {
            fprintf(stderr, "ERROR: could not link Prismio %s module %s\n"
                    "       Reinstall Prismio and try again.\n",
                    role, src_irs[i]);
            failed = 1;  // sm is consumed even when linking fails
        }
    }
    return failed;
}
#else
// Only what the program reaches is read, materialised and linked.
//
// Read whole, the C runtime is 266 definitions parsed and linked into every
// program and then mostly deleted by prune_unused_imported_definitions: 3.5 ms of
// parsing and 2 ms of linking for a program that prints one line, which calls a
// handful of them. So each module is read lazily -- prototypes only -- and the
// needed set is computed across all of them before anything is linked:
//
//   * the roots are the program's declarations that have a use, and every
//     appending global (`llvm.used`, constructors) a library carries;
//   * a needed function is materialised and every function or global its body
//     names joins, looking through constant expressions; a needed global brings
//     what its initializer names.
//
// LinkOnlyNeeded then links what the destination *declares*, so every needed
// symbol is declared in the program first. That is what lets a module take a
// function only a later module calls: linked one at a time, the runtime's
// `str_*` helpers would be skipped before the plib that calls them arrived.
//
// A declaration the program never uses, of something a library defines, is
// deleted rather than linked. The frontend declares runtime entry points it may
// not call, and reading them whole linked and then pruned those.
//
// The merged module has the same functions and globals as the whole-module merge
// and not the same order: IRMover lays functions out in the order it discovers
// them, and discovery used to run through bodies that are now never read. That is
// a different, deterministic layout, which measured as noise (benchmark geomean
// 1.0007 against 1.0154 for two runs of one compiler, 2026-10-14). A local symbol
// is never declared in the program: it is linked with whatever reaches it, and a
// declaration would make the linker rename the library's definition (`f.16`).
typedef struct {
    const char* name;      // owned by the LLVM value; stable while it lives
    size_t len;
    LLVMValueRef value;    // the library's definition
    int module;
    int needed;
} LibrarySymbol;

typedef struct {
    LibrarySymbol* slots;
    size_t cap;
    size_t count;
    LLVMValueRef* work;
    size_t work_count, work_cap;
} LibrarySymbols;

static unsigned long long library_symbol_hash(const char* name, size_t len) {
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) { h ^= (unsigned char)name[i]; h *= 1099511628211ULL; }
    return h;
}

static LibrarySymbol* library_symbol_find(LibrarySymbols* table, const char* name, size_t len) {
    if (!table->cap || !len) return NULL;
    size_t i = (size_t)(library_symbol_hash(name, len) & (table->cap - 1));
    while (table->slots[i].name) {
        LibrarySymbol* s = &table->slots[i];
        if (s->len == len && memcmp(s->name, name, len) == 0) return s;
        i = (i + 1) & (table->cap - 1);
    }
    return NULL;
}

// The first definition wins, as it does when modules are linked in order.
static void library_symbol_add(LibrarySymbols* table, LLVMValueRef value, int module) {
    size_t len = 0;
    const char* name = LLVMGetValueName2(value, &len);
    if (!name || !len || library_symbol_find(table, name, len)) return;
    size_t i = (size_t)(library_symbol_hash(name, len) & (table->cap - 1));
    while (table->slots[i].name) i = (i + 1) & (table->cap - 1);
    table->slots[i] = (LibrarySymbol){name, len, value, module, 0};
    table->count++;
}

// A local symbol is linked with whatever reaches it, and is never named from the
// program; declaring it there would make it a second, external symbol of the same
// name, and the linker would rename the library's own definition (`f.16`).
static int library_symbol_is_local(LLVMValueRef global) {
    LLVMLinkage linkage = LLVMGetLinkage(global);
    return linkage == LLVMInternalLinkage || linkage == LLVMPrivateLinkage;
}

static void library_symbol_need(LibrarySymbols* table, LLVMValueRef global) {
    size_t len = 0;
    const char* name = LLVMGetValueName2(global, &len);
    LibrarySymbol* s = library_symbol_find(table, name, len);
    if (!s || s->needed) return;
    s->needed = 1;
    if (table->work_count == table->work_cap) {
        table->work_cap = table->work_cap ? table->work_cap * 2 : 256;
        table->work = (LLVMValueRef*)tmp_realloc(table->work, table->work_cap * sizeof(LLVMValueRef));
    }
    table->work[table->work_count++] = s->value;
}

// Every global a value names: itself, or what a constant built from globals --
// a GEP, a cast, a struct or array of pointers -- is built from.
static void library_symbols_named_by(LibrarySymbols* table, LLVMValueRef value, int depth) {
    if (!value || depth > 32) return;
    if (LLVMIsAGlobalValue(value)) { library_symbol_need(table, value); return; }
    if (!LLVMIsAConstantExpr(value) && !LLVMIsAConstantStruct(value)
            && !LLVMIsAConstantArray(value) && !LLVMIsAConstantVector(value)) return;
    int n = LLVMGetNumOperands(value);
    for (int k = 0; k < n; k++) library_symbols_named_by(table, LLVMGetOperand(value, k), depth + 1);
}

static int library_symbols_close(LibrarySymbols* table) {
    while (table->work_count > 0) {
        LLVMValueRef value = table->work[--table->work_count];
        if (LLVMIsAGlobalVariable(value)) {
            library_symbols_named_by(table, LLVMGetInitializer(value), 0);
            continue;
        }
        if (!LLVMIsAFunction(value)) continue;
        char* error = NULL;
        if (prismio_llvm_materialize(value, &error) != 0) {
            fprintf(stderr, "ERROR: Prismio library function could not be read: %s\n"
                    "       Reinstall Prismio and try again.\n", error ? error : "?");
            tmp_free(error);
            return 1;
        }
        for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(value); block;
             block = LLVMGetNextBasicBlock(block)) {
            for (LLVMValueRef inst = LLVMGetFirstInstruction(block); inst;
                 inst = LLVMGetNextInstruction(inst)) {
                int n = LLVMGetNumOperands(inst);
                for (int k = 0; k < n; k++) library_symbols_named_by(table, LLVMGetOperand(inst, k), 0);
            }
        }
    }
    return 0;
}

// Lazily when it is bitcode; a module in text is read whole, and materialising
// one of its functions is then a no-op.
static LLVMModuleRef read_library_module(LLVMContextRef ctx, const char* path, const char* role) {
    LLVMMemoryBufferRef buffer = NULL;
    LLVMModuleRef module = NULL;
    char* err = NULL;
    if (LLVMCreateMemoryBufferWithContentsOfFile(path, &buffer, &err) != 0) {
        fprintf(stderr, "ERROR: Prismio %s module is unreadable: %s\n"
                "       Reinstall Prismio and try again.\n", role, path);
        if (err) LLVMDisposeMessage(err);
        return NULL;
    }
    const char* bytes = LLVMGetBufferStart(buffer);
    int bitcode = LLVMGetBufferSize(buffer) >= 4 && bytes[0] == 'B' && bytes[1] == 'C';
    if (bitcode ? LLVMGetBitcodeModuleInContext2(ctx, buffer, &module) != 0
                : LLVMParseIRInContext(ctx, buffer, &module, &err) != 0) {
        fprintf(stderr, "ERROR: Prismio %s module is invalid: %s\n"
                "       Reinstall Prismio and try again.\n", role, path);
        if (err) LLVMDisposeMessage(err);
        return NULL;
    }
    return module;
}

static int link_library_modules_lazy(LLVMContextRef ctx, LLVMModuleRef dm,
                                     const char *const *src_irs,
                                     const int *link_modes, int module_count) {
    LLVMModuleRef* modules = (LLVMModuleRef*)calloc((size_t)module_count + 1, sizeof(LLVMModuleRef));
    LibrarySymbols table = {0};
    int failed = modules == NULL;
    size_t globals = 0;
    for (int i = 0; i < module_count && !failed; i++) {
        modules[i] = read_library_module(ctx, src_irs[i], link_modes[i] == 1 ? "standard-library" : "runtime");
        if (!modules[i]) { failed = 1; break; }
        for (LLVMValueRef f = LLVMGetFirstFunction(modules[i]); f; f = LLVMGetNextFunction(f)) globals++;
        for (LLVMValueRef g = LLVMGetFirstGlobal(modules[i]); g; g = LLVMGetNextGlobal(g)) globals++;
    }
    if (!failed) {
        table.cap = 64;
        while (table.cap < globals * 2) table.cap *= 2;
        table.slots = (LibrarySymbol*)calloc(table.cap, sizeof(LibrarySymbol));
        failed = table.slots == NULL;
    }
    for (int i = 0; i < module_count && !failed; i++) {
        for (LLVMValueRef f = LLVMGetFirstFunction(modules[i]); f; f = LLVMGetNextFunction(f)) {
            if (!LLVMIsDeclaration(f)) library_symbol_add(&table, f, i);
        }
        for (LLVMValueRef g = LLVMGetFirstGlobal(modules[i]); g; g = LLVMGetNextGlobal(g)) {
            if (!LLVMIsDeclaration(g)) library_symbol_add(&table, g, i);
        }
    }

    if (!failed) {
        // A program definition is never replaced (yield_to_workload_stubs), so a
        // library definition of the same name is not needed for it.
        for (LLVMValueRef f = LLVMGetFirstFunction(dm); f; ) {
            LLVMValueRef next = LLVMGetNextFunction(f);
            size_t len = 0;
            const char* name = LLVMGetValueName2(f, &len);
            LibrarySymbol* s = library_symbol_find(&table, name, len);
            if (s && !LLVMIsDeclaration(f)) {
                s->needed = 1;    // never linked, never a root
            } else if (s && !LLVMGetFirstUse(f)) {
                LLVMDeleteFunction(f);
            } else if (s) {
                library_symbol_need(&table, f);
            }
            f = next;
        }
        for (LLVMValueRef g = LLVMGetFirstGlobal(dm); g; g = LLVMGetNextGlobal(g)) {
            if (LLVMIsDeclaration(g)) library_symbol_need(&table, g);
        }
        for (int i = 0; i < module_count; i++) {
            for (LLVMValueRef g = LLVMGetFirstGlobal(modules[i]); g; g = LLVMGetNextGlobal(g)) {
                if (LLVMGetLinkage(g) == LLVMAppendingLinkage) {
                    library_symbols_named_by(&table, LLVMGetInitializer(g), 0);
                }
            }
        }
        failed = library_symbols_close(&table);
    }

    // Declared in the program, in library order, so LinkOnlyNeeded takes each one.
    for (int i = 0; i < module_count && !failed; i++) {
        for (LLVMValueRef f = LLVMGetFirstFunction(modules[i]); f; f = LLVMGetNextFunction(f)) {
            size_t len = 0;
            const char* name = LLVMGetValueName2(f, &len);
            LibrarySymbol* s = library_symbol_find(&table, name, len);
            if (!s || s->value != f || !s->needed || library_symbol_is_local(f)
                    || LLVMGetNamedFunction(dm, name)) continue;
            LLVMAddFunction(dm, name, LLVMGlobalGetValueType(f));
        }
        for (LLVMValueRef g = LLVMGetFirstGlobal(modules[i]); g; g = LLVMGetNextGlobal(g)) {
            size_t len = 0;
            const char* name = LLVMGetValueName2(g, &len);
            LibrarySymbol* s = library_symbol_find(&table, name, len);
            if (!s || s->value != g || !s->needed || library_symbol_is_local(g)
                    || LLVMGetNamedGlobal(dm, name)) continue;
            LLVMAddGlobal(dm, LLVMGlobalGetValueType(g), name);
        }
    }

    for (int i = 0; i < module_count; i++) {
        if (failed) {
            if (modules[i]) LLVMDisposeModule(modules[i]);
            continue;
        }
        prepare_library_module(ctx, dm, modules[i], link_modes[i]);
        int linked = prismio_llvm_link_only_needed(dm, modules[i]);
        if (linked != 0) {
            fprintf(stderr, "ERROR: could not link Prismio %s module %s\n"
                    "       Reinstall Prismio and try again.\n",
                    link_modes[i] == 1 ? "standard-library" : "runtime", src_irs[i]);
            failed = 1;  // consumed even when linking fails
        }
    }
    tmp_free(table.slots);
    tmp_free(table.work);
    tmp_free(modules);
    return failed;
}
#endif

// Runs `main` of the module in `ir_path` -- the program's IR with the imported
// standard-library bitcode already merged in (compiler_jit_run, build_driver.c).
//
// **It used to run the backend's own in-memory module**, which is the program
// and nothing else. A build merges each imported `.plib`'s non-generic bitcode
// into that module before it optimises; the JIT did not, so a program using
// `std.map.hash` failed with `Symbols not found: [ _mapInitialCapacity__Void, ... ]`
// -- every standard-library function that is compiled once and shipped rather
// than instantiated in the program. Reading the merged file is also what keeps
// `--jit` off the emission path: codegen does not know the JIT exists.
int ir_jit_run_file(const char *ir_path, const char *program_name) {
    // The JIT emits code for this process, so the *native* target and its
    // assembly printer are what it needs. ensure_targets() registers target
    // infos and MCs for cross-compilation and deliberately no printers, so
    // calling it is not enough here.
    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    LLVMMemoryBufferRef source = NULL;
    char *read_error = NULL;
    if (LLVMCreateMemoryBufferWithContentsOfFile(ir_path, &source, &read_error) != 0) {
        fprintf(stderr, "ERROR: --jit: could not read %s: %s\n", ir_path,
                read_error ? read_error : "(no detail)");
        if (read_error) LLVMDisposeMessage(read_error);
        return 1;
    }

    LLVMOrcLLJITRef jit = NULL;
    LLVMErrorRef err = LLVMOrcCreateLLJIT(&jit, NULL);
    if (err) {
        LLVMDisposeMemoryBuffer(source);
        return jit_failed("could not create an LLJIT", err);
    }

    // Into a context of its own, which the ThreadSafeContext then adopts.
    // `LLVMOrcCreateNewThreadSafeContextFromLLVMContext` *takes ownership* of
    // what it is given, so handing it the backend's `g_ctx` would leave the
    // module teardown at shutdown disposing a context the JIT already owns.
    // There is no way back from a ThreadSafeContext to its LLVMContext in LLVM
    // 22 -- `LLVMOrcThreadSafeContextGetContext` is gone -- so this is also the
    // only order that works: make the context, parse into it, then wrap it.
    LLVMContextRef jit_ctx = LLVMContextCreate();
    LLVMModuleRef jitted = NULL;
    char *parse_error = NULL;
    // Takes the buffer either way, so it must not be disposed here.
    if (LLVMParseIRInContext(jit_ctx, source, &jitted, &parse_error) != 0) {
        fprintf(stderr, "ERROR: --jit: could not read the module: %s\n",
                parse_error ? parse_error : "(no detail)");
        if (parse_error) LLVMDisposeMessage(parse_error);
        LLVMContextDispose(jit_ctx);
        LLVMOrcDisposeLLJIT(jit);
        return 1;
    }

    // -O<n> optimises what the JIT compiles; with no flag it runs unoptimised,
    // as it always has. The ORC default compile layer runs no IR passes, so a
    // module with coroutines is split here even at -O0.
    if (g_opt_level > 0 || module_has_coroutines(jitted)) {
        if (g_opt_level >= IR_OPT_SIZE) {
            mark_functions_for_size(jitted, g_opt_level == IR_OPT_MIN_SIZE);
        }
        char pipeline[24];
        snprintf(pipeline, sizeof(pipeline), "default<%s>", pipeline_level(g_opt_level));
        LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
        LLVMErrorRef perr = LLVMRunPasses(jitted, pipeline, NULL, options);
        LLVMDisposePassBuilderOptions(options);
        if (perr) {
            LLVMContextDispose(jit_ctx);
            LLVMOrcDisposeLLJIT(jit);
            return jit_failed("the optimisation pipeline failed", perr);
        }
    }

    LLVMOrcThreadSafeContextRef tsc =
        LLVMOrcCreateNewThreadSafeContextFromLLVMContext(jit_ctx);
    LLVMOrcThreadSafeModuleRef tsm = LLVMOrcCreateNewThreadSafeModule(jitted, tsc);
    LLVMOrcDisposeThreadSafeContext(tsc);

    // Every `extern` the module names -- the string helpers, the allocator, the
    // list shims -- is already in this process, because the compiler links the
    // runtime it also hands to user programs. The generator resolves against
    // the process rather than a table of names and addresses maintained here: a
    // second copy of the runtime's surface would drift from the first, and the
    // failure of a drifted entry is an unresolved symbol at lookup time, which
    // is exactly what the generator reports anyway.
    LLVMOrcJITDylibRef jd = LLVMOrcLLJITGetMainJITDylib(jit);
    LLVMOrcDefinitionGeneratorRef generator = NULL;
    err = LLVMOrcCreateDynamicLibrarySearchGeneratorForProcess(
        &generator, LLVMOrcLLJITGetGlobalPrefix(jit), NULL, NULL);
    if (err) {
        LLVMOrcDisposeThreadSafeModule(tsm);
        LLVMOrcDisposeLLJIT(jit);
        return jit_failed("could not resolve this process's symbols", err);
    }
    LLVMOrcJITDylibAddGenerator(jd, generator);

    // **Both ends of an allocation have to be the same allocator, and resolving
    // them by name does not make them one.** A jitted module calls `malloc` and
    // `free` directly -- codegen emits them for every owned String -- while the
    // functions that hand it those strings, `str_with_capacity` and the rest,
    // are the compiler's own and allocate through the compiler's C runtime. The
    // generator above resolves the module's two by searching the process, and
    // what it finds is whichever loaded module exports them first.
    //
    // On Windows that is not the same heap. `run --jit` got as far as printing
    // and then died with STATUS_HEAP_CORRUPTION (0xC0000374), which is what a
    // block allocated by one CRT and released by another looks like -- the
    // failure prismio_runtime.h's `rt_base_alloc`/`rt_free` seam exists to
    // prevent everywhere else, arriving through the one door that had no seam.
    //
    // Defined rather than searched for, so the module gets the addresses this
    // process itself calls. Not a table of the runtime's surface -- it is the
    // two halves of the allocator, which is the pairing the whole ownership
    // model is written against. A definition takes precedence over a generator,
    // so this wins wherever the search would have differed and agrees with it
    // where it would not.
    LLVMOrcCSymbolMapPair allocator[2];
    allocator[0].Name = LLVMOrcLLJITMangleAndIntern(jit, "malloc");
    allocator[0].Sym.Address = (LLVMOrcExecutorAddress)(uintptr_t)(void *)&malloc;
    allocator[1].Name = LLVMOrcLLJITMangleAndIntern(jit, "free");
    allocator[1].Sym.Address = (LLVMOrcExecutorAddress)(uintptr_t)(void *)libc_free_fn;
    for (int i = 0; i < 2; i++) {
        allocator[i].Sym.Flags.GenericFlags =
            LLVMJITSymbolGenericFlagsExported | LLVMJITSymbolGenericFlagsCallable;
        allocator[i].Sym.Flags.TargetFlags = 0;
    }
    err = LLVMOrcJITDylibDefine(jd, LLVMOrcAbsoluteSymbols(allocator, 2));
    if (err) {
        LLVMOrcDisposeThreadSafeModule(tsm);
        LLVMOrcDisposeLLJIT(jit);
        return jit_failed("could not define the allocator for the jitted module", err);
    }

    // Asked before the module goes in, while a lookup is still answering for
    // the generator alone rather than for a materialization that has already
    // failed.
    JitProcessSymbols process_symbols = jit_process_symbols(jit);

    err = LLVMOrcLLJITAddLLVMIRModule(jit, jd, tsm);
    if (err) {
        // The module is consumed even on failure; disposing it here would be a
        // double free.
        LLVMOrcDisposeLLJIT(jit);
        return jit_failed_unresolved("could not add the module to the JIT", err,
                                     process_symbols);
    }

    LLVMOrcExecutorAddress entry_address = 0;
    err = LLVMOrcLLJITLookup(jit, &entry_address, "main");
    if (err) {
        LLVMOrcDisposeLLJIT(jit);
        return jit_failed_unresolved("could not find `main` in the jitted module",
                                     err, process_symbols);
    }

    // **There are two prismio_argc, and a jitted program must never read the
    // compiler's.** Generated code *defines* `@prismio_argc`, so the jitted
    // module gets its own copy, its `main` fills that one, and std.process's
    // `extern let` resolves to it. A declaration that resolves out of this
    // process instead -- a module added without the definition beside it --
    // would find the *compiler's* copy, which holds `prismio run --jit
    // prog.psm`. Setting the compiler's copy too makes that case read the
    // program's arguments rather than quietly reporting the compiler's.
    //
    // The program's own name and then whatever followed `--` on the command
    // line -- exactly the vector compiler_spawn_wait gives the built binary,
    // because `--jit` is a way of running the same program, not a different
    // calling convention.
    int extra = 0;
    char **pending = compiler_pending_arguments(&extra);
    char **jit_argv = (char **)malloc((size_t)(extra + 2) * sizeof(char *));
    if (!jit_argv) {
        LLVMOrcDisposeLLJIT(jit);
        fprintf(stderr, "error: out of memory starting the jitted program\n");
        return 1;
    }
    jit_argv[0] = (char *)(program_name ? program_name : "prismio");
    for (int i = 0; i < extra; i++) jit_argv[i + 1] = pending[i];
    jit_argv[extra + 1] = NULL;

    int saved_argc = prismio_argc;
    char **saved_argv = prismio_argv;
    prismio_argc = extra + 1;
    prismio_argv = jit_argv;

    int (*entry)(int, char **) = (int (*)(int, char **))(uintptr_t)entry_address;
    int status = entry(extra + 1, jit_argv);

    // Restored rather than left pointing at an array that is about to be freed:
    // the compiler keeps running after this returns.
    prismio_argc = saved_argc;
    prismio_argv = saved_argv;
    tmp_free(jit_argv);

    LLVMOrcDisposeLLJIT(jit);
    return status;
}

// Code generation, in process
// `prismio build` used to finish by handing the merged module to `clang -O3 -c`
// as textual IR. That made every user build depend on a clang of *exactly* this
// LLVM version -- textual IR is versioned input, and a clang one release older
// rejects attributes this one writes -- which is the one piece of LLVM no user
// machine has. The compiler already carries the whole of LLVM, so it now does
// the same work itself.
//
// "The same work" is checked, not assumed: for a `.ll` input the clang driver
// hands cc1 a triple, a CPU and the optimisation level, and nothing else that
// reaches code generation -- -mframe-pointer, -funwind-tables and -tune-cpu are
// frontend options that only shape functions clang writes from C. This
// reproduces those three, and the pass pipeline options cc1 derives from -O3.

// The CPU the clang driver picks when none is named. Not the host's: a program
// built here has to run on the machine it is copied to.
static const char *default_target_cpu(const char *triple) {
    int apple = strstr(triple, "-apple-") != NULL;
    if (strncmp(triple, "arm64", 5) == 0 || strncmp(triple, "aarch64", 7) == 0) {
        return apple ? "apple-m1" : "generic";
    }
    if (strncmp(triple, "x86_64", 6) == 0) return apple ? "penryn" : "x86-64";
    if (triple[0] == 'i' && strncmp(triple + 2, "86", 2) == 0) {
        return apple ? "yonah" : "pentium4";
    }
    if (strncmp(triple, "riscv64", 7) == 0) return "generic-rv64";
    if (strncmp(triple, "riscv32", 7) == 0) return "generic-rv32";
    return "generic";
}

// What `--freestanding` changes about the object, as opposed to the link
// (build_driver.c). Set once from the command line before any module is
// emitted and only read afterwards, including by the codegen partition threads.
//
// **Static, not position-independent.** PIC is what the clang driver defaults to
// on every hosted target, because a hosted executable may be loaded anywhere. A
// kernel is linked at the address its linker script names and has no dynamic
// loader to apply a GOT, so a PIC object would reference one nothing fills in.
static int g_freestanding = 0;
static int g_no_red_zone = 0;
static char g_target_features[512] = "";
static LLVMCodeModel g_code_model = LLVMCodeModelDefault;

void ir_set_freestanding(int on) { g_freestanding = on ? 1 : 0; }
void ir_set_no_red_zone(int on) { g_no_red_zone = on ? 1 : 0; }

// An LLVM feature string, `+feature,-feature`, as llc's `-mattr` takes it. An
// x86_64 kernel passes `-sse,-sse2,-mmx,+soft-float`: the interrupt path does not
// save vector registers, so code that used one would corrupt the interrupted
// thread. Returns 1 when it does not fit.
int ir_set_target_features(const char *features) {
    size_t n = features ? strlen(features) : 0;
    if (n >= sizeof(g_target_features)) return 1;
    if (n) memcpy(g_target_features, features, n);
    g_target_features[n] = '\0';
    return 0;
}

// `default`, `small`, `kernel`, `medium` or `large`. Returns 1 for anything else; the
// caller reports it, so the list of names lives in one place.
int ir_set_code_model(const char *name) {
    if (strcmp(name, "default") == 0) g_code_model = LLVMCodeModelDefault;
    else if (strcmp(name, "small") == 0) g_code_model = LLVMCodeModelSmall;
    else if (strcmp(name, "kernel") == 0) g_code_model = LLVMCodeModelKernel;
    else if (strcmp(name, "medium") == 0) g_code_model = LLVMCodeModelMedium;
    else if (strcmp(name, "large") == 0) g_code_model = LLVMCodeModelLarge;
    else return 1;
    return 0;
}

static LLVMRelocMode object_reloc_mode(int wasm) {
    return (wasm || g_freestanding) ? LLVMRelocStatic : LLVMRelocPIC;
}

// `noredzone` on every function the module defines. The red zone is the 128
// bytes below %rsp that the System V ABI lets a leaf function use without moving
// the stack pointer; an interrupt handler runs on that same stack and writes
// over it. It is a function attribute, so it has to be on the definitions, not
// only on the target machine.
static void mark_functions_noredzone(LLVMModuleRef m) {
    unsigned kind = LLVMGetEnumAttributeKindForName("noredzone", 9);
    if (kind == 0) return;
    LLVMContextRef ctx = LLVMGetModuleContext(m);
    LLVMAttributeRef attr = LLVMCreateEnumAttribute(ctx, kind, 0);
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        if (LLVMCountBasicBlocks(f) == 0) continue;
        LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex, attr);
    }
}

// The machine-code level for an -O level, as clang's driver maps them.
static LLVMCodeGenOptLevel codegen_opt_level(int opt_level) {
    if (opt_level == 0) return LLVMCodeGenLevelNone;
    if (opt_level == 1) return LLVMCodeGenLevelLess;
    if (opt_level == 3) return LLVMCodeGenLevelAggressive;
    return LLVMCodeGenLevelDefault;
}

// The macOS a host build targets: MACOSX_DEPLOYMENT_TARGET when set, as clang
// honours it, otherwise PRISMIO_MACOS_FLOOR. The linker (link_program_object)
// and a target's native C (compile_native_sources) are told the same version,
// so object and executable cannot disagree.
//
// **Not the running system.** That was the default until 2026-10-02, and it
// stamped every program -- and the released compiler, which is one -- with the
// build machine's macOS: a toolchain packaged on macOS 27 would not start on
// 26. 11.0 is the first macOS on Apple silicon, and what Rust's arm64 target
// assumes too. tools/toolchain_layout.psm builds the runtime bitcode and the .plib code
// for the same version, since a merge of modules with different triples warns.
#define PRISMIO_MACOS_FLOOR "11.0"

static void host_macos_version(char *out, size_t size) {
    const char *env = getenv("MACOSX_DEPLOYMENT_TARGET");
    snprintf(out, size, "%s", env && *env ? env : PRISMIO_MACOS_FLOOR);
}

const char *ir_host_macos_version(void) {
    static char version[32];
    if (!version[0]) host_macos_version(version, sizeof(version));
    return version;
}

// The triple clang would compile a host build for. LLVM's default names the
// kernel (arm64-apple-darwin25.5.0); clang names the OS and its version
// (arm64-apple-macosx26.5), which is what ends up in LC_BUILD_VERSION.
static void host_codegen_triple(char *out, size_t size) {
    char *def = LLVMGetDefaultTargetTriple();
    const char *darwin = strstr(def, "-apple-darwin");
    if (darwin) {
        snprintf(out, size, "%.*s-apple-macosx%s", (int)(darwin - def), def,
                 ir_host_macos_version());
    } else {
        snprintf(out, size, "%s", def);
    }
    LLVMDisposeMessage(def);
}

static void ensure_codegen_initialized(void) {
    static int done = 0;
    if (done) return;
#ifdef PRISMIO_TARGETS
    ensure_targets();
#define PRISMIO_INIT_ASM(T) \
    LLVMInitialize##T##AsmPrinter(); \
    LLVMInitialize##T##AsmParser();
    PRISMIO_LLVM_TARGET_LIST(PRISMIO_INIT_ASM)
#undef PRISMIO_INIT_ASM
#else
    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();
    LLVMInitializeNativeAsmParser();
#endif
    // `-mllvm -enable-nontrivial-unswitch`, which compile_ir_to_object passed
    // to clang and documents. A process-wide option, set once.
    //
    // PRISMIO_LLVM_ARGS appends LLVM's own options, as rustc's `-C llvm-args`
    // does: `PRISMIO_LLVM_ARGS="-align-loops=64"`. A measurement switch for
    // codegen experiments, not a supported mode -- an option LLVM does not know
    // is reported by LLVM and ends the process.
    static char args_copy[1024];
    const char *argv[34] = { "prismio", "-enable-nontrivial-unswitch" };
    int argc = 2;
    const char *extra = getenv("PRISMIO_LLVM_ARGS");
    // LLVM 23's AArch64 backend lowers a branch on two `and`/`or`-ed conditions as
    // one branch on both computed together, unless its cost model says split. With
    // one condition a single bit test it still merged, so `if (bit == 0 and h != t)`
    // cost `ubfx; cmp; csinc; tbnz` on every pass instead of `tbnz` alone half the
    // time; LLVM 22, and so rustc, split it. A bias of 8 (default 6) splits that
    // shape and nothing else in the freestanding suite: ring_buffer 4,429,696 ->
    // 3,753,472 instructions, Rust's count. On the hosted suite 11 of 140 functions
    // change and the timings do not (geomean 0.999, an identical-binary control
    // 1.001), nor does compiling the compiler (+0.1% cycles, inside its spread).
    // An option LLVM sees twice is an error, so PRISMIO_LLVM_ARGS may override it.
    if (!extra || !strstr(extra, "aarch64-br-merging-cbz-tbnz-bias")) {
        argv[argc++] = "-aarch64-br-merging-cbz-tbnz-bias=8";
    }
    // Partial inlining on a freestanding target: a function that opens with a guard and returns
    // early (`if (lo >= hi) { return }`) has its guard inlined into callers, and its body
    // outlined, so a call that takes the early return costs a compare. It also moves the
    // frame setup out of the guard's way: with a bounds check in the body, `quick` saved
    // three register pairs *before* `lo >= hi` and restored them on the way out of every
    // trivial call. Measured 2026-12-09 on the freestanding suite: fibonacci 348.6 M ->
    // 308.9 M, quicksort 11.35 M -> 11.08 M, the other eighteen unchanged, .text +0.1 KB.
    // Off for a hosted target, which has not been measured.
    if (g_freestanding && (!extra || !strstr(extra, "enable-partial-inlining"))) {
        argv[argc++] = "-enable-partial-inlining";
    }
    // Partial unrolling on a freestanding target is the bridge's HotLoopUnroll
    // pass (pipeline_policies, llvm_bridge.cpp), loop by loop. It used to be
    // -unroll-allow-partial -unroll-max-count=4 for the whole module: 0.876x of C's
    // instructions at 1.98x C's .text, because set-up loops unrolled too and loops
    // LoopVectorize had interleaved four ways unrolled four ways again. Where there
    // is no bridge (Windows, prismio_llvm.h) the module-wide setting is still the
    // only way to unroll at all, so it stays there.
#ifndef PRISMIO_LLVM_BRIDGE
    if (g_freestanding && (!extra || !strstr(extra, "unroll-allow-partial"))) {
        argv[argc++] = "-unroll-allow-partial";
    }
    if (g_freestanding && (!extra || !strstr(extra, "unroll-max-count"))) {
        argv[argc++] = "-unroll-max-count=4";
    }
#endif
    if (extra && *extra) {
        snprintf(args_copy, sizeof(args_copy), "%s", extra);
        for (char *tok = strtok(args_copy, " \t"); tok && argc < 34; tok = strtok(NULL, " \t")) {
            argv[argc++] = tok;
        }
    }
    LLVMParseCommandLineOptions(argc, argv, NULL);
    done = 1;
}

// ---------------------------------------------------------------------------
// Parallel machine-code emission.
//
// Machine code is half of a large build's compile time (2.1 s of the compiler's
// own 4.4 s at the time of writing, 0.43 s of the benchmark suite's 1.0 s), and
// it was one thread. Instruction selection and register allocation are
// per-function, so the work is embarrassingly parallel -- but LLVM's backend is
// not thread-safe within one LLVMContext, so each thread needs a module of its
// own.
//
// This is the split LLVM's own LTO code generator makes (LTOCodeGenerator's
// parallel codegen over SplitModule), and the order matters: the **whole
// program is optimised first, as one module**, and only then partitioned. That
// is the difference from rustc's codegen units, which split before optimising
// and so give up cross-unit inlining; here every inlining, IPO and
// vectorisation decision has already been made on the whole program, and the
// partitions only decide which thread lowers which function. The instructions
// selected for a function do not depend on which object file it lands in.
//
// The optimised module is written once as bitcode; each thread parses it into
// its own context, turns every function another partition owns into a
// declaration, and emits its object. A local symbol referenced across a
// partition boundary becomes a hidden global -- still invisible outside the
// executable -- with the same name.

// Below this many instructions per partition a split costs more than it
// saves: each thread re-parses the whole module (about 5 ms per 10k
// instructions here). The benchmark suite, ~50k instructions, measured 430 ms
// whole, 247 ms in 2 partitions and 120 ms in 8.
#define CODEGEN_MIN_PARTITION_INSTRUCTIONS 5000
#define CODEGEN_MAX_PARTITIONS 8
// A secondary thread's default stack is 512 KB on macOS and 1 MB on Windows,
// and LLVM's code generator recurses: llvm::thread asks for 8 MB for exactly
// this reason. The default was not a clean overflow but a corrupt one -- a
// frame past the guard page wrote into memory another partition was parsing,
// and that build spun forever inside the bitcode reader.
#define CODEGEN_THREAD_STACK (16u * 1024u * 1024u)

static const char partition_key[] = "prismio-partition";

static int codegen_thread_budget(void) {
    const char *env = getenv("PRISMIO_CODEGEN_THREADS");
    if (env && *env) {
        int n = atoi(env);
        return n < 1 ? 1 : (n > 64 ? 64 : n);
    }
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    int n = (int)info.dwNumberOfProcessors;
#else
    int n = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (n < 1) n = 1;
    return n > CODEGEN_MAX_PARTITIONS ? CODEGEN_MAX_PARTITIONS : n;
}

static unsigned function_instruction_count(LLVMValueRef f) {
    unsigned n = 0;
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(f); b; b = LLVMGetNextBasicBlock(b)) {
        for (LLVMValueRef i = LLVMGetFirstInstruction(b); i; i = LLVMGetNextInstruction(i)) n++;
    }
    return n;
}

static int is_local_linkage(LLVMLinkage linkage) {
    return linkage == LLVMInternalLinkage || linkage == LLVMPrivateLinkage;
}

// Whether every alias can follow its function into a partition: a visible alias of
// a function defined here, which is what `export fn` makes. The others that see the
// symbol get a declaration (declare_foreign_aliases). Any other shape keeps the
// module whole. **One alias used to keep the whole module whole**, so the compiler,
// whose runtime calls back into it through `export fn`, lowered on one thread:
// 18 s of its build, against 5 s split.
static int aliases_partitionable(LLVMModuleRef m) {
    for (LLVMValueRef a = LLVMGetFirstGlobalAlias(m); a; a = LLVMGetNextGlobalAlias(a)) {
#ifdef PRISMIO_LLVM_BRIDGE
        LLVMValueRef target = LLVMAliasGetAliasee(a);
        if (!LLVMIsAFunction(target) || LLVMIsDeclaration(target)) return 0;
        if (is_local_linkage(LLVMGetLinkage(a))) return 0;
#else
        return 0;
#endif
    }
    return 1;
}

// How many partitions this module is worth, or 1 to emit it as it is.
//
// **A -g or -O0 build is partitioned too.** Each partition keeps the compile
// unit and the subprograms of the functions it emits, so the program carries one
// compile unit per partition, all named for the source, which is how an LTO
// partitioned link looks to dsymutil and lldb. Kept whole until 2026-10-14 on the
// belief that the debug map wanted one object; the compiler's own -g build spent
// 561 ms of 2.23 s emitting on one thread.
static int codegen_partition_count(LLVMModuleRef m, int opt_level) {
    (void)opt_level;
    if (LLVMGetFirstGlobalIFunc(m) || !aliases_partitionable(m)) return 1;
    size_t asm_len = 0;
    LLVMGetModuleInlineAsm(m, &asm_len);
    if (asm_len) return 1;
    int budget = codegen_thread_budget();
    if (budget < 2) return 1;
    unsigned long total = 0;
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        if (!LLVMIsDeclaration(f)) total += function_instruction_count(f);
    }
    unsigned long parts = total / CODEGEN_MIN_PARTITION_INSTRUCTIONS;
    // PRISMIO_CODEGEN_THREADS=<n> is a measurement switch: exactly n partitions
    // whatever the module's size, and 1 for the whole-module emission.
    const char *forced = getenv("PRISMIO_CODEGEN_THREADS");
    if (forced && *forced) parts = (unsigned long)budget;
    if (parts < 2) return 1;
    return parts > (unsigned long)budget ? budget : (int)parts;
}

// The partition a function belongs to, read back from the attribute
// assign_partitions wrote; -1 for a declaration.
static int function_partition(LLVMValueRef f) {
    LLVMAttributeRef a = LLVMGetStringAttributeAtIndex(
        f, LLVMAttributeFunctionIndex, partition_key, sizeof(partition_key) - 1);
    if (!a) return -1;
    unsigned len = 0;
    const char *v = LLVMGetStringAttributeValue(a, &len);
    int n = 0;
    for (unsigned i = 0; i < len; i++) n = n * 10 + (v[i] - '0');
    return n;
}

static void set_function_partition(LLVMValueRef f, int partition) {
    char text[16];
    int len = snprintf(text, sizeof(text), "%d", partition);
    LLVMAddAttributeAtIndex(
        f, LLVMAttributeFunctionIndex,
        LLVMCreateStringAttribute(LLVMGetModuleContext(LLVMGetGlobalParent(f)), partition_key,
                                  sizeof(partition_key) - 1, text, (unsigned)len));
}

typedef struct {
    LLVMValueRef function;
    unsigned weight;
    unsigned order;
} PartitionItem;

static int partition_item_heavier_first(const void *a, const void *b) {
    const PartitionItem *x = (const PartitionItem *)a;
    const PartitionItem *y = (const PartitionItem *)b;
    if (x->weight != y->weight) return x->weight > y->weight ? -1 : 1;
    return x->order < y->order ? -1 : (x->order > y->order ? 1 : 0);
}

// Heaviest function first onto the lightest partition: deterministic, so the
// same module always splits the same way, and balanced to within one function.
static int assign_partitions(LLVMModuleRef m, int partitions) {
    unsigned count = 0;
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        if (!LLVMIsDeclaration(f)) count++;
    }
    PartitionItem *items = (PartitionItem *)calloc(count ? count : 1, sizeof(PartitionItem));
    unsigned long *load = (unsigned long *)calloc((size_t)partitions, sizeof(unsigned long));
    if (!items || !load) { tmp_free(items); tmp_free(load); return 1; }
    unsigned k = 0;
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        if (LLVMIsDeclaration(f)) continue;
        items[k].function = f;
        items[k].weight = function_instruction_count(f) + 1;
        items[k].order = k;
        k++;
    }
    qsort(items, count, sizeof(PartitionItem), partition_item_heavier_first);
    for (unsigned i = 0; i < count; i++) {
        int lightest = 0;
        for (int p = 1; p < partitions; p++) {
            if (load[p] < load[lightest]) lightest = p;
        }
        load[lightest] += items[i].weight;
        set_function_partition(items[i].function, lightest);
    }
    tmp_free(items);
    tmp_free(load);
    return 0;
}

// The partition every user of `value` is in: -1 if none, -2 if more than one or
// if any user is not an instruction (a constant can be copied anywhere).
static int users_partition(LLVMValueRef value) {
    int seen = -1;
    for (LLVMUseRef u = LLVMGetFirstUse(value); u; u = LLVMGetNextUse(u)) {
        LLVMValueRef user = LLVMGetUser(u);
        if (!LLVMIsAInstruction(user)) return -2;
        int p = function_partition(LLVMGetBasicBlockParent(LLVMGetInstructionParent(user)));
        if (seen == -1) seen = p;
        else if (seen != p) return -2;
    }
    return seen;
}

static void promote_to_hidden_global(LLVMValueRef value, unsigned index) {
    size_t len = 0;
    LLVMGetValueName2(value, &len);
    if (len == 0) {
        char name[48];
        snprintf(name, sizeof(name), "__prismio.part.anon.%u", index);
        LLVMSetValueName2(value, name, strlen(name));
    }
    LLVMSetLinkage(value, LLVMExternalLinkage);
    LLVMSetVisibility(value, LLVMHiddenVisibility);
    LLVMSetUnnamedAddress(value, LLVMNoUnnamedAddr);
}

// Every local a partition other than its owner's reaches has to become a
// symbol the linker can resolve. Constants a function in another partition
// reads are copied instead -- each partition keeps its own -- which leaves
// literal and table placement exactly as the whole-module emission had it.
static void promote_cross_partition_locals(LLVMModuleRef m) {
    unsigned index = 0;
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f), index++) {
        if (LLVMIsDeclaration(f) || !is_local_linkage(LLVMGetLinkage(f))) continue;
        int users = users_partition(f);
        if (users == -1 || users == function_partition(f)) continue;
        promote_to_hidden_global(f, index);
    }
    for (LLVMValueRef g = LLVMGetFirstGlobal(m); g; g = LLVMGetNextGlobal(g), index++) {
        if (LLVMIsDeclaration(g) || !is_local_linkage(LLVMGetLinkage(g))) continue;
        if (LLVMIsGlobalConstant(g)) continue;
        if (users_partition(g) >= -1) continue;
        promote_to_hidden_global(g, index);
    }
}

// A body another partition emits, reduced to a declaration: what
// Function::deleteBody does, which the C API does not offer.
//
// **Three passes, and the order is the correctness.** A block is an operand of
// every branch that targets it, so no block may be deleted while any
// instruction of the function remains. An earlier version emptied and deleted
// one block at a time; a branch in a later block still pointed at the freed
// block, and erasing that branch wrote into its use list. Release LLVM does not
// assert on it. With one thread the memory was rarely reused in time; with
// eight, another partition's IR was allocated there and the damage surfaced as
// PHIs, attributes and terminators corrupted in functions nobody had touched.
static void delete_function_body(LLVMValueRef f) {
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(f); b; b = LLVMGetNextBasicBlock(b)) {
        for (LLVMValueRef i = LLVMGetFirstInstruction(b); i; i = LLVMGetNextInstruction(i)) {
            if (LLVMGetFirstUse(i)) LLVMReplaceAllUsesWith(i, LLVMGetPoison(LLVMTypeOf(i)));
        }
    }
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(f); b; b = LLVMGetNextBasicBlock(b)) {
        LLVMValueRef i;
        while ((i = LLVMGetFirstInstruction(b)) != NULL) LLVMInstructionEraseFromParent(i);
    }
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(f); b; b = LLVMGetFirstBasicBlock(f)) {
        LLVMDeleteBasicBlock(b);
    }
    if (LLVMHasPersonalityFn(f)) LLVMSetPersonalityFn(f, NULL);
}

typedef struct {
    const char *bitcode;
    size_t bitcode_size;
    int partition;
    const char *triple;
    const char *cpu;
    int opt_level;
    int optimize;       // run the second half of the IR pipeline here (split_pipeline)
    int wasm;
    char obj_path[1200];
    char error[512];
    int failed;
} PartitionJob;

#ifdef PRISMIO_LLVM_BRIDGE
// One half of `<prefix>,default<O<n>>` for an -O level, with cc1's tuning:
// unrolling, interleaving and both vectorizers from -O2 up; -Oz leaves the loop
// vectorizer off (shouldEnableVectorizerAtOLevel). See prismio_llvm_run_default_half.
// Prismio's passes in LLVM's pipeline (PRISMIO_POLICY_*, llvm_bridge.cpp) for a
// build at `opt_level`. COVERED_FILLS at every optimising level, on every target;
// SELF_RECURSION_UNFOLD from -O2 on every target, and not where a build asks for size.
// HOT_LOOP_UNROLL on a freestanding target, whose `generic` CPU LLVM never unrolls
// partially: a hosted target's unrolling is LLVM's own cost model, and -Os/-Oz
// unroll nothing. PRISMIO_COVERED_FILLS=0, PRISMIO_SELF_UNFOLD=0 and
// PRISMIO_UNROLL_POLICY=0 turn them off, to measure them. NARROW_COMPARES (a compare of
// two widened counters on their truncations) is on with HOT_LOOP_UNROLL; PRISMIO_NARROW_COMPARES=0.
static int env_off(const char *name) {
    const char *v = getenv(name);
    return v && v[0] == '0' && v[1] == '\0';
}

static int pipeline_policies(int opt_level) {
    int policies = 0;
    if (opt_level >= 1 && !env_off("PRISMIO_COVERED_FILLS")) policies |= PRISMIO_POLICY_COVERED_FILLS;
    if (opt_level >= 1 && !env_off("PRISMIO_LIST_HEADERS")) policies |= PRISMIO_POLICY_LIST_HEADERS;
    if (opt_level >= 2 && opt_level < IR_OPT_SIZE && !env_off("PRISMIO_SELF_UNFOLD"))
        policies |= PRISMIO_POLICY_SELF_RECURSION_UNFOLD;
    if (g_freestanding && opt_level >= 2 && opt_level < IR_OPT_SIZE) {
        if (!env_off("PRISMIO_UNROLL_POLICY")) policies |= PRISMIO_POLICY_HOT_LOOP_UNROLL;
        if (!env_off("PRISMIO_NARROW_COMPARES")) policies |= PRISMIO_POLICY_NARROW_COMPARES;
    }
    return policies;
}

static int run_pipeline_half(LLVMModuleRef m, LLVMTargetMachineRef tm, const char *prefix,
                             int opt_level, int half, char *error, size_t error_size) {
    int vectorize = opt_level >= 2;
    char *msg = NULL;
    int level = opt_level >= IR_OPT_SIZE ? 2 : opt_level;
    if (prismio_llvm_run_default_half(m, tm, prefix, level, half, vectorize, vectorize,
                                      vectorize && opt_level != IR_OPT_MIN_SIZE, vectorize,
                                      pipeline_policies(opt_level), &msg) != 0) {
        snprintf(error, error_size, "%s", msg ? msg : "the optimisation pipeline failed");
        tmp_free(msg);
        return 1;
    }
    return 0;
}
#endif

#ifdef PRISMIO_LLVM_BRIDGE
// Run while the functions still carry their partition, and before the module is
// verified, optimised or lowered: an alias of a body another partition owns is not
// valid IR there.
static void declare_foreign_aliases(LLVMModuleRef m, int partition) {
    LLVMValueRef a = LLVMGetFirstGlobalAlias(m);
    while (a) {
        LLVMValueRef next = LLVMGetNextGlobalAlias(a);
        if (function_partition(LLVMAliasGetAliasee(a)) != partition) {
            prismio_llvm_alias_to_declaration(a);
        }
        a = next;
    }
}
#endif

static int emit_one_partition(PartitionJob *job) {
    LLVMContextRef ctx = LLVMContextCreate();
    LLVMMemoryBufferRef buf = LLVMCreateMemoryBufferWithMemoryRange(
        job->bitcode, job->bitcode_size, "prismio-partition", 0);
    LLVMModuleRef m = NULL;
#ifdef PRISMIO_LLVM_BRIDGE
    // Lazily, and only this partition's bodies are read. Every partition used to
    // parse the whole module and then delete seven-eighths of it: on the
    // compiler's own build that was ~120 ms of parse and ~50 of deletion per
    // partition before any code was emitted, and at -g, where the module is
    // larger and emission cheaper, ~200 ms of parse against ~110 of emission.
    // The module owns `buf` from here on.
    if (LLVMGetBitcodeModuleInContext2(ctx, buf, &m) != 0) {
        snprintf(job->error, sizeof(job->error), "could not re-read the optimised module");
        LLVMContextDispose(ctx);
        return 1;
    }
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        int owner = function_partition(f);
        if (owner < 0) continue;
        if (owner != job->partition) {
            prismio_llvm_drop_body(f);
            continue;
        }
        char *merr = NULL;
        if (prismio_llvm_materialize(f, &merr) != 0) {
            snprintf(job->error, sizeof(job->error), "could not read a function: %.400s",
                     merr ? merr : "?");
            tmp_free(merr);
            LLVMDisposeModule(m);
            LLVMContextDispose(ctx);
            return 1;
        }
    }
    declare_foreign_aliases(m, job->partition);
#else
    if (LLVMParseBitcodeInContext2(ctx, buf, &m) != 0) {
        snprintf(job->error, sizeof(job->error), "could not re-read the optimised module");
        LLVMDisposeMemoryBuffer(buf);
        LLVMContextDispose(ctx);
        return 1;
    }
    LLVMDisposeMemoryBuffer(buf);
#endif

    // Bodies other partitions own become declarations. Then, and only once
    // every such body is gone, the locals among them go too: nothing left in
    // this partition calls them, or promote_cross_partition_locals would have
    // made them global. Deleting one as soon as its own body went left it
    // behind whenever a later foreign body still called it -- an internal
    // declaration, which is invalid IR.
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        int owner = function_partition(f);
        LLVMRemoveStringAttributeAtIndex(f, LLVMAttributeFunctionIndex,
                                         partition_key, sizeof(partition_key) - 1);
        if (owner < 0 || owner == job->partition) continue;
        delete_function_body(f);
        if (!is_local_linkage(LLVMGetLinkage(f))) LLVMSetLinkage(f, LLVMExternalLinkage);
    }
    LLVMValueRef f = LLVMGetFirstFunction(m);
    while (f) {
        LLVMValueRef next = LLVMGetNextFunction(f);
        if (LLVMIsDeclaration(f) && is_local_linkage(LLVMGetLinkage(f))) {
            if (LLVMGetFirstUse(f)) {
                snprintf(job->error, sizeof(job->error),
                         "a local function another partition owns is still called here");
                LLVMDisposeModule(m);
                LLVMContextDispose(ctx);
                return 1;
            }
            LLVMDeleteFunction(f);
        }
        f = next;
    }
    // A global with a symbol is defined once, by partition 0; the others
    // declare it. Locals stay in every partition and globaldce keeps the ones
    // each partition reads.
    LLVMValueRef g = LLVMGetFirstGlobal(m);
    while (g) {
        LLVMValueRef next = LLVMGetNextGlobal(g);
        LLVMLinkage linkage = LLVMGetLinkage(g);
        if (job->partition != 0 && !LLVMIsDeclaration(g) && !is_local_linkage(linkage)) {
            if (linkage == LLVMAppendingLinkage) {
                LLVMDeleteGlobal(g);
            } else {
                LLVMSetInitializer(g, NULL);
                LLVMSetLinkage(g, LLVMExternalLinkage);
            }
        }
        g = next;
    }

    LLVMTargetRef target = NULL;
    char *err = NULL;
    int failed = 0;
    // PRISMIO_CODEGEN_VERIFY: check each partition's module before it is
    // lowered. A measurement switch for work on the split itself.
    if (getenv("PRISMIO_CODEGEN_VERIFY")) {
        char *msg = NULL;
        if (LLVMVerifyModule(m, LLVMReturnStatusAction, &msg)) {
            snprintf(job->error, sizeof(job->error), "invalid partition: %.400s",
                     msg ? msg : "?");
            failed = 1;
        }
        if (msg) LLVMDisposeMessage(msg);
    }
    if (LLVMGetTargetFromTriple(job->triple, &target, &err) != 0) {
        snprintf(job->error, sizeof(job->error), "%s", err ? err : "unknown target");
        if (err) LLVMDisposeMessage(err);
        LLVMDisposeModule(m);
        LLVMContextDispose(ctx);
        return 1;
    }
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
        target, job->triple, job->cpu, g_target_features,
        codegen_opt_level(job->opt_level),
        object_reloc_mode(job->wasm), g_code_model);

#ifdef PRISMIO_LLVM_BRIDGE
    if (!failed && job->optimize) {
        failed = run_pipeline_half(m, tm, "", job->opt_level, 2, job->error, sizeof(job->error));
    }
#endif
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    LLVMErrorRef perr = failed ? NULL : LLVMRunPasses(m, "globaldce", tm, options);
    LLVMDisposePassBuilderOptions(options);
    if (perr) {
        char *msg = LLVMGetErrorMessage(perr);
        snprintf(job->error, sizeof(job->error), "%s", msg ? msg : "globaldce failed");
        LLVMDisposeErrorMessage(msg);
        failed = 1;
    }
    if (!failed && LLVMTargetMachineEmitToFile(tm, m, job->obj_path, LLVMObjectFile, &err) != 0) {
        snprintf(job->error, sizeof(job->error), "%s", err ? err : "code generation failed");
        if (err) LLVMDisposeMessage(err);
        failed = 1;
    }
    LLVMDisposeTargetMachine(tm);
    LLVMDisposeModule(m);
    LLVMContextDispose(ctx);
    return failed;
}

#ifdef _WIN32
static DWORD WINAPI partition_thread(LPVOID arg) {
    PartitionJob *job = (PartitionJob *)arg;
    job->failed = emit_one_partition(job);
    return 0;
}
#else
static void *partition_thread(void *arg) {
    PartitionJob *job = (PartitionJob *)arg;
    job->failed = emit_one_partition(job);
    return NULL;
}
#endif

void ir_partition_object_path(const char *obj_path, int partition, char *out, size_t size) {
    if (partition == 0) snprintf(out, size, "%s", obj_path);
    else snprintf(out, size, "%s.p%d.o", obj_path, partition);
}

// `obj_path` receives partition 0; partition k > 0 goes to the path
// ir_partition_object_path names, and the driver links them all.
static int emit_partitioned(LLVMModuleRef m, int partitions, const char *triple,
                            const char *cpu, int opt_level, int optimize, int wasm,
                            const char *obj_path) {
    if (assign_partitions(m, partitions) != 0) return 1;
    promote_cross_partition_locals(m);
    LLVMMemoryBufferRef bitcode = LLVMWriteBitcodeToMemoryBuffer(m);
    if (!bitcode) return 1;

    PartitionJob *jobs = (PartitionJob *)calloc((size_t)partitions, sizeof(PartitionJob));
    if (!jobs) { LLVMDisposeMemoryBuffer(bitcode); return 1; }
    for (int p = 0; p < partitions; p++) {
        jobs[p].bitcode = LLVMGetBufferStart(bitcode);
        jobs[p].bitcode_size = LLVMGetBufferSize(bitcode);
        jobs[p].partition = p;
        jobs[p].triple = triple;
        jobs[p].cpu = cpu;
        jobs[p].opt_level = opt_level;
        jobs[p].optimize = optimize;
        jobs[p].wasm = wasm;
        ir_partition_object_path(obj_path, p, jobs[p].obj_path, sizeof(jobs[p].obj_path));
    }

    // Partition 0 on this thread, the rest on their own. A thread that cannot
    // start runs its partition here instead: slower, not wrong.
#ifdef _WIN32
    HANDLE *threads = (HANDLE *)calloc((size_t)partitions, sizeof(HANDLE));
#else
    pthread_t *threads = (pthread_t *)calloc((size_t)partitions, sizeof(pthread_t));
#endif
    int *started = (int *)calloc((size_t)partitions, sizeof(int));
    for (int p = 1; p < partitions && threads && started; p++) {
#ifdef _WIN32
        threads[p] = CreateThread(NULL, CODEGEN_THREAD_STACK, partition_thread, &jobs[p],
                                  STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        started[p] = threads[p] != NULL;
#else
        pthread_attr_t attr;
        started[p] = 0;
        if (pthread_attr_init(&attr) == 0) {
            if (pthread_attr_setstacksize(&attr, CODEGEN_THREAD_STACK) == 0) {
                started[p] = pthread_create(&threads[p], &attr, partition_thread,
                                            &jobs[p]) == 0;
            }
            pthread_attr_destroy(&attr);
        }
#endif
    }
    jobs[0].failed = emit_one_partition(&jobs[0]);
    for (int p = 1; p < partitions; p++) {
        if (threads && started && started[p]) {
#ifdef _WIN32
            WaitForSingleObject(threads[p], INFINITE);
            CloseHandle(threads[p]);
#else
            pthread_join(threads[p], NULL);
#endif
        } else {
            jobs[p].failed = emit_one_partition(&jobs[p]);
        }
    }

    int failed = 0;
    for (int p = 0; p < partitions; p++) {
        if (!jobs[p].failed) continue;
        fprintf(stderr, "ERROR: code generation failed (partition %d): %s\n", p, jobs[p].error);
        failed = 1;
    }
    if (failed) {
        for (int p = 0; p < partitions; p++) remove(jobs[p].obj_path);
    }
    tmp_free(started);
    tmp_free(threads);
    tmp_free(jobs);
    LLVMDisposeMemoryBuffer(bitcode);
    return failed;
}

// PRISMIO_BUILD_TRACE's stages inside ir_emit_object, which build_driver.c
// otherwise reports as one number: the IR pipeline and machine-code emission
// are different costs with different fixes.
static int emit_trace_enabled(void) {
    const char *v = getenv("PRISMIO_BUILD_TRACE");
    return v && v[0] != '\0' && !(v[0] == '0' && v[1] == '\0');
}

static double emit_trace_ms(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}

static void emit_trace_stage(const char *stage, double t0) {
    if (!emit_trace_enabled()) return;
    fprintf(stderr, "[build trace]   %-22s %8.1f ms\n", stage, emit_trace_ms() - t0);
}

// **A function the code generator calls is a root the module does not show.** F16 and BF16
// conversions on Windows x86-64 become `__extendhfsf2` and its kind in instruction
// selection, which runs after globaldce; the runtime defines them there (lang_runtime.c)
// and they must still be external when selection asks for them.
static int is_codegen_libcall(const char *name, size_t len) {
    static const char *const names[] = {
        "__extendhfsf2", "__extendhfdf2", "__truncsfhf2", "__truncdfhf2",
        "__truncsfbf2", "__truncdfbf2",
        "__divti3", "__udivti3", "__modti3", "__umodti3",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strlen(names[i]) == len && memcmp(names[i], name, len) == 0) return 1;
    return 0;
}

// Fresh struct returns, by value
//
// A function that returns a struct returns a pointer to a box it allocated. Where it has two
// `return`s, inlining leaves its caller holding "one of two allocations", and LLVM removes
// neither. Such a function is split in two: a worker with the body, which hands the fields
// back in registers, and a wrapper with the old name that calls it and boxes them. Inlined,
// the wrapper is one allocation next to the caller's release, which LLVM does remove.
//
// A function is split only when every pointer it returns is a box nothing else can hold:
// one it allocated here, or got from another such function, and did nothing with but read
// and write its fields. The decision is made on the unoptimised module, so it needs nothing
// from the front end. A `--verify` build allocates through the ledger's pair and has none.
#define BOX_MAX_LEAVES 8
#define BOX_MAX_BYTES 64

typedef struct {
    LLVMValueRef fn;
    LLVMTypeRef type; // the struct it boxes; NULL while unknown
    int ok;
} BoxFn;

static int box_leaves(LLVMTypeRef t) {
    switch (LLVMGetTypeKind(t)) {
    case LLVMIntegerTypeKind: case LLVMFloatTypeKind: case LLVMDoubleTypeKind:
    case LLVMHalfTypeKind: case LLVMPointerTypeKind:
        return 1;
    case LLVMStructTypeKind: {
        if (LLVMIsOpaqueStruct(t)) return BOX_MAX_LEAVES + 1;
        int n = 0;
        for (unsigned i = 0; i < LLVMCountStructElementTypes(t); i++) {
            n += box_leaves(LLVMStructGetTypeAtIndex(t, i));
            if (n > BOX_MAX_LEAVES) break;
        }
        return n;
    }
    default:
        return BOX_MAX_LEAVES + 1;
    }
}

static int box_named(LLVMValueRef v, const char *name) {
    if (!LLVMIsACallInst(v)) return 0;
    LLVMValueRef callee = LLVMGetCalledValue(v);
    if (!callee || !LLVMIsAFunction(callee)) return 0;
    size_t len = 0;
    return strcmp(LLVMGetValueName2(callee, &len), name) == 0;
}

static BoxFn *box_find(BoxFn *fns, int count, LLVMValueRef fn) {
    for (int i = 0; i < count; i++)
        if (fns[i].fn == fn) return &fns[i];
    return NULL;
}

// A field address of the box is only loaded from and stored to.
static int box_field_uses_ok(LLVMValueRef address) {
    for (LLVMUseRef u = LLVMGetFirstUse(address); u; u = LLVMGetNextUse(u)) {
        LLVMValueRef user = LLVMGetUser(u);
        if (LLVMIsALoadInst(user)) continue;
        if (LLVMIsAStoreInst(user) && LLVMGetOperand(user, 0) != address) continue;
        if (LLVMIsAGetElementPtrInst(user) && box_field_uses_ok(user)) continue;
        return 0;
    }
    return 1;
}

// A release ends the box and keeps no copy of the pointer.
static int box_released_by(LLVMValueRef call, LLVMValueRef box) {
    if (!LLVMIsACallInst(call) || LLVMGetNumArgOperands(call) != 1 || LLVMGetOperand(call, 0) != box) return 0;
    LLVMValueRef callee = LLVMGetCalledValue(call);
    if (!callee || !LLVMIsAFunction(callee)) return 0;
    size_t len = 0;
    const char *name = LLVMGetValueName2(callee, &len);
    return strcmp(name, "rt_free") == 0 || strncmp(name, "__aif_release_", 14) == 0;
}

// The box goes nowhere but back to the caller.
static int box_stays_private(LLVMValueRef box) {
    for (LLVMUseRef u = LLVMGetFirstUse(box); u; u = LLVMGetNextUse(u)) {
        LLVMValueRef user = LLVMGetUser(u);
        if (LLVMIsAReturnInst(user) || box_released_by(user, box)) continue;
        if (LLVMIsAGetElementPtrInst(user) && LLVMGetOperand(user, 0) == box && box_field_uses_ok(user))
            continue;
        return 0;
    }
    return 1;
}

static int box_is_simple_struct(LLVMTypeRef t, LLVMTargetDataRef layout) {
    return LLVMGetTypeKind(t) == LLVMStructTypeKind && !LLVMIsOpaqueStruct(t)
        && LLVMCountStructElementTypes(t) > 0 && box_leaves(t) <= BOX_MAX_LEAVES
        && LLVMABISizeOfType(layout, t) <= BOX_MAX_BYTES;
}

// Whether every `return` of `f` hands back a private box, learning the struct on the way.
static int box_check(BoxFn *fns, int count, BoxFn *f, LLVMTargetDataRef layout) {
    int returns = 0;
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f->fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        LLVMValueRef end = LLVMGetBasicBlockTerminator(bb);
        if (!end || !LLVMIsAReturnInst(end)) continue;
        returns++;
        LLVMValueRef box = LLVMGetOperand(end, 0);
        if (!LLVMIsACallInst(box) || !box_stays_private(box)) return 0;
        LLVMTypeRef type = NULL;
        if (box_named(box, "rt_base_alloc")) {
            for (LLVMUseRef u = LLVMGetFirstUse(box); u; u = LLVMGetNextUse(u)) {
                LLVMValueRef user = LLVMGetUser(u);
                if (!LLVMIsAGetElementPtrInst(user)) continue;
                LLVMTypeRef seen = LLVMGetGEPSourceElementType(user);
                if (type && seen != type) return 0;
                type = seen;
            }
            if (!type || !box_is_simple_struct(type, layout)) return 0;
            LLVMValueRef size = LLVMGetOperand(box, 0);
            if (size != LLVMSizeOf(type)
                && !(LLVMIsAConstantInt(size) && LLVMConstIntGetZExtValue(size) == LLVMABISizeOfType(layout, type)))
                return 0;
        } else {
            BoxFn *from = box_find(fns, count, LLVMGetCalledValue(box));
            if (!from || !from->ok) return 0;
            type = from->type;
            if (!type) continue; // recursion, or a callee not yet typed
        }
        if (f->type && f->type != type) return 0;
        f->type = type;
    }
    return returns > 0;
}

static void box_split(LLVMModuleRef m, LLVMBuilderRef b, BoxFn *f, LLVMValueRef alloc_fn, LLVMValueRef free_fn) {
    LLVMContextRef ctx = LLVMGetModuleContext(m);
    LLVMValueRef outer = f->fn;
    size_t len = 0;
    const char *name = LLVMGetValueName2(outer, &len);
    char *worker_name = (char *)malloc(len + 8);
    memcpy(worker_name, name, len);
    memcpy(worker_name + len, ".value", 7);

    unsigned n = LLVMCountParams(outer);
    LLVMTypeRef outer_ty = LLVMGlobalGetValueType(outer);
    LLVMTypeRef *params = (LLVMTypeRef *)malloc(sizeof(LLVMTypeRef) * (n ? n : 1));
    LLVMValueRef *args = (LLVMValueRef *)malloc(sizeof(LLVMValueRef) * (n ? n : 1));
    LLVMGetParamTypes(outer_ty, params);
    LLVMTypeRef worker_ty = LLVMFunctionType(f->type, params, n, 0);
    LLVMValueRef worker = LLVMAddFunction(m, worker_name, worker_ty);
    LLVMSetLinkage(worker, LLVMInternalLinkage);
    LLVMSetFunctionCallConv(worker, LLVMGetFunctionCallConv(outer));

    // The function's and parameters' attributes go with the body; the return's do not, the
    // worker returning something else. Inlining is decided afresh for it.
    unsigned always = LLVMGetEnumAttributeKindForName("alwaysinline", 12);
    unsigned never = LLVMGetEnumAttributeKindForName("noinline", 8);
    for (unsigned slot = 0; slot <= n; slot++) {
        LLVMAttributeIndex index = slot == 0 ? ~0U : slot;
        unsigned count = LLVMGetAttributeCountAtIndex(outer, index);
        if (!count) continue;
        LLVMAttributeRef *attrs = (LLVMAttributeRef *)malloc(sizeof(LLVMAttributeRef) * count);
        LLVMGetAttributesAtIndex(outer, index, attrs);
        for (unsigned i = 0; i < count; i++) {
            if (slot == 0 && LLVMIsEnumAttribute(attrs[i]) && LLVMGetEnumAttributeKind(attrs[i]) == always)
                continue;
            LLVMAddAttributeAtIndex(worker, index, attrs[i]);
        }
        tmp_free(attrs);
    }
    if (LLVMHasPersonalityFn(outer)) LLVMSetPersonalityFn(worker, LLVMGetPersonalityFn(outer));

    LLVMBasicBlockRef bb;
    while ((bb = LLVMGetFirstBasicBlock(outer)) != NULL) {
        LLVMRemoveBasicBlockFromParent(bb);
        LLVMAppendExistingBasicBlock(worker, bb);
    }
    for (unsigned i = 0; i < n; i++) {
        args[i] = LLVMGetParam(outer, i);
        LLVMReplaceAllUsesWith(args[i], LLVMGetParam(worker, i));
    }

    unsigned fields = LLVMCountStructElementTypes(f->type);
    for (bb = LLVMGetFirstBasicBlock(worker); bb; bb = LLVMGetNextBasicBlock(bb)) {
        LLVMValueRef end = LLVMGetBasicBlockTerminator(bb);
        if (!end || !LLVMIsAReturnInst(end)) continue;
        LLVMValueRef box = LLVMGetOperand(end, 0);
        LLVMPositionBuilderBefore(b, end);
        LLVMValueRef value = LLVMGetUndef(f->type);
        for (unsigned i = 0; i < fields; i++) {
            LLVMValueRef at = LLVMBuildStructGEP2(b, f->type, box, i, "");
            LLVMValueRef field = LLVMBuildLoad2(b, LLVMStructGetTypeAtIndex(f->type, i), at, "");
            value = LLVMBuildInsertValue(b, value, field, i, "");
        }
        LLVMBuildCall2(b, LLVMGlobalGetValueType(free_fn), free_fn, &box, 1, "");
        LLVMBuildRet(b, value);
        LLVMInstructionEraseFromParent(end);
    }

    LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(ctx, outer, "entry"));
    LLVMValueRef value = LLVMBuildCall2(b, worker_ty, worker, args, n, "");
    LLVMSetInstructionCallConv(value, LLVMGetFunctionCallConv(worker));
    LLVMTypeRef word;
    LLVMGetParamTypes(LLVMGlobalGetValueType(alloc_fn), &word);
    LLVMValueRef size = LLVMConstInt(word, LLVMABISizeOfType(LLVMGetModuleDataLayout(m), f->type), 0);
    LLVMValueRef box = LLVMBuildCall2(b, LLVMGlobalGetValueType(alloc_fn), alloc_fn, &size, 1, "");
    tag_alloc_callsite(box, "rt_base_alloc");
    for (unsigned i = 0; i < fields; i++) {
        LLVMValueRef at = LLVMBuildStructGEP2(b, f->type, box, i, "");
        LLVMBuildStore(b, LLVMBuildExtractValue(b, value, i, ""), at);
    }
    LLVMBuildRet(b, box);
    if (!LLVMGetEnumAttributeAtIndex(outer, ~0U, never))
        LLVMAddAttributeAtIndex(outer, ~0U, LLVMCreateEnumAttribute(ctx, always, 0));

    tmp_free(worker_name);
    tmp_free(params);
    tmp_free(args);
}

// `PRISMIO_BOX_RETURNS=0` turns it off, the control a measurement compares against.
static void split_box_returns(LLVMModuleRef m, LLVMTargetMachineRef tm) {
    const char *off = getenv("PRISMIO_BOX_RETURNS");
    if (off && off[0] == '0') return;
    LLVMValueRef alloc_fn = LLVMGetNamedFunction(m, "rt_base_alloc");
    LLVMValueRef free_fn = LLVMGetNamedFunction(m, "rt_free");
    if (!alloc_fn || !free_fn) return;

    // `let r = ...; return r` goes through a stack slot until this runs.
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    LLVMErrorRef perr = LLVMRunPasses(m, "function(mem2reg)", tm, options);
    LLVMDisposePassBuilderOptions(options);
    if (perr) {
        LLVMConsumeError(perr);
        return;
    }

    int count = 0;
    for (LLVMValueRef fn = LLVMGetFirstFunction(m); fn; fn = LLVMGetNextFunction(fn)) count++;
    BoxFn *fns = (BoxFn *)malloc(sizeof(BoxFn) * (count ? count : 1));
    int n = 0;
    for (LLVMValueRef fn = LLVMGetFirstFunction(m); fn; fn = LLVMGetNextFunction(fn)) {
        if (LLVMIsDeclaration(fn)) continue;
        LLVMTypeRef ty = LLVMGlobalGetValueType(fn);
        if (LLVMGetTypeKind(LLVMGetReturnType(ty)) != LLVMPointerTypeKind || LLVMIsFunctionVarArg(ty)) continue;
        // Debug info names one body per function; a coroutine's returns are not its caller's values.
        if (LLVMGetSubprogram(fn) || LLVMGetStringAttributeAtIndex(fn, ~0U, "presplitcoroutine", 17)) continue;
        if (LLVMGetEnumAttributeAtIndex(fn, ~0U, LLVMGetEnumAttributeKindForName("presplitcoroutine", 17))) continue;
        fns[n].fn = fn;
        fns[n].type = NULL;
        fns[n].ok = 1;
        n++;
    }

    // Assume every candidate qualifies and remove those that do not, until nothing changes:
    // a function that forwards another's box depends on that one.
    LLVMTargetDataRef layout = LLVMGetModuleDataLayout(m);
    for (int changed = 1; changed;) {
        changed = 0;
        for (int i = 0; i < n; i++) {
            if (!fns[i].ok) continue;
            LLVMTypeRef before = fns[i].type;
            if (!box_check(fns, n, &fns[i], layout)) {
                fns[i].ok = 0;
                changed = 1;
            } else if (fns[i].type != before) {
                changed = 1;
            }
        }
    }

    LLVMBuilderRef b = LLVMCreateBuilderInContext(LLVMGetModuleContext(m));
    for (int i = 0; i < n; i++)
        if (fns[i].ok && fns[i].type) box_split(m, b, &fns[i], alloc_fn, free_fn);
    LLVMDisposeBuilder(b);
    tmp_free(fns);
}

// A closed executable's only root is `main`, so everything else it defines can
// be internal -- what an LTO link's internalize step does. Before this, every
// function the program module defined was external: the std functions compiled
// from source into it (`strCapitalize`, `strPadCenter`, ...) and the tables
// they reach were optimised at -O3, code-generated and kept by the linker
// whether anything called them or not. The benchmark suite carried 136 `str*`
// functions and 70 KB of Unicode case tables it never used.
//
// Internal linkage is also what lets the optimiser treat a single-caller
// function as the caller's own code, and globaldce drops the rest before the
// expensive passes see it. Measured over the benchmark suite against external
// linkage: string_search 0.55x (the search specialised on its constant needle),
// string_join 0.72x, binary_search 0.86x.
//
// **The cost is a slow path split out on purpose.** LLVM inlines an internal
// function's *only* call whatever its size, so a cold half kept apart so its hot
// half can inline into a caller's loop gets folded straight back: `mapInsert`
// into `mapSet` (key_value_update 1.28x), `list_set` into
// `list_set_inline_scalar` (quicksort 1.13x). Size used to keep them apart; now
// `cold fn` in Prismio and PRISMIO_NOINLINE in the runtime say so, and a new split
// needs the same.
//
// Only for a program whose every caller is inside this module. A target with
// native sources, linked objects or exportDynamic may be called by name from
// code the module cannot see, and the driver does not ask for this then.
static void internalize_executable(LLVMModuleRef m) {
    for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
        if (LLVMIsDeclaration(f)) continue;
        size_t len = 0;
        const char *name = LLVMGetValueName2(f, &len);
        if (len == 4 && memcmp(name, "main", 4) == 0) continue;
        if (len >= 5 && memcmp(name, "llvm.", 5) == 0) continue;
        if (is_codegen_libcall(name, len)) continue;
        // A wasm `export fn`: the linker takes the export name from the function's
        // own symbol, and ignores it on a local one.
        if (LLVMGetStringAttributeAtIndex(f, LLVMAttributeFunctionIndex, "wasm-export-name", 16)) continue;
        LLVMLinkage linkage = LLVMGetLinkage(f);
        if (linkage == LLVMInternalLinkage || linkage == LLVMPrivateLinkage
                || linkage == LLVMAvailableExternallyLinkage) continue;
        LLVMSetLinkage(f, LLVMInternalLinkage);
        LLVMSetVisibility(f, LLVMDefaultVisibility);
        LLVMSetDLLStorageClass(f, LLVMDefaultStorageClass);
    }
    for (LLVMValueRef g = LLVMGetFirstGlobal(m); g; g = LLVMGetNextGlobal(g)) {
        if (LLVMIsDeclaration(g)) continue;
        size_t len = 0;
        const char *name = LLVMGetValueName2(g, &len);
        if (len >= 5 && memcmp(name, "llvm.", 5) == 0) continue;
        LLVMLinkage linkage = LLVMGetLinkage(g);
        if (linkage == LLVMInternalLinkage || linkage == LLVMPrivateLinkage
                || linkage == LLVMAvailableExternallyLinkage
                || linkage == LLVMAppendingLinkage) continue;
        LLVMSetLinkage(g, LLVMInternalLinkage);
        LLVMSetVisibility(g, LLVMDefaultVisibility);
        LLVMSetDLLStorageClass(g, LLVMDefaultStorageClass);
    }
}

// Whether the IR pipeline runs split (prismio_llvm_run_default_half): its first
// half on the whole program, its second in each codegen partition, on that
// partition's thread. The second half is the module optimisation pipeline --
// loop rotation, vectorisation, unrolling and their cleanups, one function at a
// time -- and was ~650 ms of the compiler's 3.4 s pipeline, all on one thread.
// Every inlining decision is still made on the whole program.
//
// It is not byte-identical to one `default<O3>`: the analyses the first half
// leaves cached (InstCombine's last-run tracking among them) cannot cross into
// another thread's context, so the second half recomputes them and InstCombine
// runs where it would have been skipped. Measured 2026-10-14 on 47 hosted
// workloads at 10x their size: geomean 0.995 against 1.000 for an identical-binary
// control, every result equal. A program too small to partition keeps the single
// pipeline and its exact output. PRISMIO_SPLIT_PIPELINE=0 turns it off.
static int split_pipeline_enabled(int opt_level) {
#ifdef PRISMIO_LLVM_BRIDGE
    if (opt_level == 0) return 0;
    const char *v = getenv("PRISMIO_SPLIT_PIPELINE");
    return !(v && v[0] == '0' && v[1] == '\0');
#else
    (void)opt_level;
    return 0;
#endif
}

// The triple a PLIB section or a build for `triple` ("" or NULL for the host) is compiled
// for. `--target x86_64-apple-macos` names no version; clang's driver fills in the
// deployment target, and so does this.
static void chosen_triple(const char *triple, char *out, size_t size) {
    if (!triple || !*triple) {
        host_codegen_triple(out, size);
        return;
    }
    size_t n = strlen(triple);
    int versionless_macos = (n >= 6 && strcmp(triple + n - 6, "-macos") == 0)
        || (n >= 7 && strcmp(triple + n - 7, "-macosx") == 0);
    if (versionless_macos) {
        snprintf(out, size, "%.*s-macosx%s", (int)(n - (triple[n - 1] == 'x' ? 7 : 6)),
                 triple, ir_host_macos_version());
    } else if (strncmp(triple, "wasm", 4) == 0) {
        // As set_module_triple: unnormalized, `wasm32-wasip3` has no OS.
        char *normalized = LLVMNormalizeTargetTriple(triple);
        snprintf(out, size, "%s", normalized);
        LLVMDisposeMessage(normalized);
    } else {
        snprintf(out, size, "%s", triple);
    }
}

// Compile the IR in `ir_path` to an object file. `triple` is the target the
// user named, or NULL for the host. `opt_level` is 0..3, IR_OPT_SIZE or
// IR_OPT_MIN_SIZE (program_opt_level in build_driver.c). `internalize` is set for a
// program with no caller outside this module; see internalize_executable.
// Returns 0 on success.
int ir_emit_object(const char *ir_path, const char *obj_path, const char *triple,
                   int opt_level, int internalize, int *extra_objects) {
    *extra_objects = 0;
    ensure_codegen_initialized();

    char chosen[256];
    chosen_triple(triple, chosen, sizeof(chosen));

    double t_parse = emit_trace_ms();
    LLVMContextRef ctx = NULL;
    LLVMMemoryBufferRef buf = NULL;
    LLVMModuleRef m = NULL;
    char *err = NULL;
    if (g_held_module && g_held_path && strcmp(g_held_path, ir_path) == 0) {
        ctx = g_held_ctx;
        m = g_held_module;
        g_held_ctx = NULL;
        g_held_module = NULL;
        tmp_free(g_held_path);
        g_held_path = NULL;
    } else if ((ctx = LLVMContextCreate()) == NULL
        || LLVMCreateMemoryBufferWithContentsOfFile(ir_path, &buf, &err) != 0
        || LLVMParseIRInContext(ctx, buf, &m, &err) != 0) {
        fprintf(stderr, "ERROR: could not read %s: %s\n", ir_path, err ? err : "?");
        if (err) LLVMDisposeMessage(err);
        LLVMContextDispose(ctx);
        return 1;
    }
    emit_trace_stage("parse merged IR", t_parse);

    LLVMTargetRef target = NULL;
    if (LLVMGetTargetFromTriple(chosen, &target, &err) != 0) {
        fprintf(stderr, "ERROR: LLVM does not know the target %s: %s\n", chosen,
                err ? err : "?");
        if (err) LLVMDisposeMessage(err);
        LLVMDisposeModule(m);
        LLVMContextDispose(ctx);
        return 1;
    }

    // PIC everywhere clang's driver defaults to it, which is every hosted
    // target; wasm has no dynamic loader to be position-independent for.
    int wasm = strncmp(chosen, "wasm", 4) == 0;
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
        target, chosen, default_target_cpu(chosen), g_target_features,
        codegen_opt_level(opt_level),
        object_reloc_mode(wasm), g_code_model);
    if (g_no_red_zone) mark_functions_noredzone(m);

    // clang overrides the module's triple with its own (the -Woverride-module
    // note in compile_ir_to_object), and so does this. The layout is the one
    // the frontend stamped, which the target suite checks equals this target's.
    LLVMSetTarget(m, chosen);
    const char *layout = LLVMGetDataLayoutStr(m);
    if (!layout || !*layout) {
        LLVMTargetDataRef td = LLVMCreateTargetDataLayout(tm);
        char *rep = LLVMCopyStringRepOfTargetData(td);
        LLVMSetDataLayout(m, rep);
        LLVMDisposeMessage(rep);
        LLVMDisposeTargetData(td);
    }

    // PRISMIO_SAVE_IR=<file> writes the module the pipeline is about to run on:
    // the whole program, libraries merged. A measurement switch, for timing
    // `opt` and `llc` stages on exactly what a build compiles.
    const char *save_ir = getenv("PRISMIO_SAVE_IR");
    if (save_ir && *save_ir && LLVMPrintModuleToFile(m, save_ir, &err) != 0) {
        fprintf(stderr, "warning: PRISMIO_SAVE_IR: %s\n", err ? err : "?");
        if (err) { LLVMDisposeMessage(err); err = NULL; }
    }

    // globaldce first, so nothing unreachable from `main` is optimised at all.
    if (internalize) internalize_executable(m);
    // wasi-libc's startup calls `__main_argc_argv`, the name clang gives a `main`
    // that takes its arguments. Renamed after internalizing, which keeps `main`.
    if (triple && strncmp(triple, "wasm", 4) == 0 && strstr(triple, "wasi")) {
        LLVMValueRef entry = LLVMGetNamedFunction(m, "main");
        if (entry && !LLVMIsDeclaration(entry)) LLVMSetValueName2(entry, "__main_argc_argv", 16);
    }
    if (opt_level >= IR_OPT_SIZE) mark_functions_for_size(m, opt_level == IR_OPT_MIN_SIZE);
    if (opt_level > 0) split_box_returns(m, tm);
    int failed = 0;
    double t_opt = emit_trace_ms();
    // Split only a program that will be partitioned: counted after globaldce,
    // before optimisation, which is the larger of the two counts.
    int split = split_pipeline_enabled(opt_level);
    if (split && internalize) {
        LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
        LLVMErrorRef perr = LLVMRunPasses(m, "globaldce", tm, options);
        LLVMDisposePassBuilderOptions(options);
        if (perr) {
            LLVMConsumeError(perr);
            split = 0;
        }
    }
    if (split) split = codegen_partition_count(m, opt_level) > 1;
#ifdef PRISMIO_LLVM_BRIDGE
    // A program with a policy (pipeline_policies) runs the bridge's whole pipeline,
    // which is default<O3> with Prismio's passes at their extension points, even
    // when it is too small to partition.
    if (!split && pipeline_policies(opt_level)) {
        char error[512];
        failed = run_pipeline_half(m, tm, internalize ? "globaldce" : "", opt_level, 0,
                                   error, sizeof(error));
        if (failed) fprintf(stderr, "ERROR: the optimisation pipeline failed: %s\n", error);
    } else
#endif
    if (!split) {
        // cc1's pipeline tuning at -O2 and above: unrolling and interleaving on,
        // both vectorizers on. SLP is the one PipelineTuningOptions defaults off.
        // -Os and -Oz count as -O2 here, as in clang, except that -Oz leaves the
        // loop vectorizer off (shouldEnableVectorizerAtOLevel).
        char pipeline[48];
        snprintf(pipeline, sizeof(pipeline), "%sdefault<%s>",
                 internalize ? "globaldce," : "", pipeline_level(opt_level));
        LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
        int vectorize = opt_level >= 2;
        LLVMPassBuilderOptionsSetLoopUnrolling(options, vectorize);
        LLVMPassBuilderOptionsSetLoopInterleaving(options, vectorize);
        LLVMPassBuilderOptionsSetLoopVectorization(options, vectorize && opt_level != IR_OPT_MIN_SIZE);
        LLVMPassBuilderOptionsSetSLPVectorization(options, vectorize);
        LLVMErrorRef perr = LLVMRunPasses(m, pipeline, tm, options);
        LLVMDisposePassBuilderOptions(options);
        if (perr) {
            char *msg = LLVMGetErrorMessage(perr);
            fprintf(stderr, "ERROR: the optimisation pipeline failed: %s\n", msg ? msg : "?");
            LLVMDisposeErrorMessage(msg);
            failed = 1;
        }
    }
#ifdef PRISMIO_LLVM_BRIDGE
    else {
        char error[512];
        failed = run_pipeline_half(m, tm, "", opt_level, 1, error, sizeof(error));
        if (failed) fprintf(stderr, "ERROR: the optimisation pipeline failed: %s\n", error);
    }
#endif
    emit_trace_stage("IR pipeline", t_opt);

    int partitions = failed ? 1 : codegen_partition_count(m, opt_level);
#ifdef PRISMIO_LLVM_BRIDGE
    // Split, and the optimised module came out too small to partition after all:
    // the second half runs here, on the whole module.
    if (!failed && split && partitions <= 1) {
        char error[512];
        failed = run_pipeline_half(m, tm, "", opt_level, 2, error, sizeof(error));
        if (failed) fprintf(stderr, "ERROR: the optimisation pipeline failed: %s\n", error);
    }
#endif
    if (partitions > 1) {
        double t_emit = emit_trace_ms();
        failed = emit_partitioned(m, partitions, chosen, default_target_cpu(chosen),
                                  opt_level, split, wasm, obj_path);
        if (emit_trace_enabled()) {
            fprintf(stderr, "[build trace]   %d codegen partitions\n", partitions);
        }
        emit_trace_stage("machine code (parallel)", t_emit);
        if (!failed) *extra_objects = partitions - 1;
    } else if (!failed) {
        char *path = (char *)malloc(strlen(obj_path) + 1);
        strcpy(path, obj_path);
        double t_emit = emit_trace_ms();
        int emit_failed = LLVMTargetMachineEmitToFile(tm, m, path, LLVMObjectFile, &err) != 0;
        emit_trace_stage("machine code", t_emit);
        if (emit_failed) {
            fprintf(stderr, "ERROR: code generation failed: %s\n", err ? err : "?");
            if (err) LLVMDisposeMessage(err);
            failed = 1;
        }
        tmp_free(path);
    }

    LLVMDisposeTargetMachine(tm);
    LLVMDisposeModule(m);
    LLVMContextDispose(ctx);
    return failed;
}

// A macOS version written with all three components, as clang writes it into a module.
static void pad_macos_version(char *triple, size_t size) {
    const char *version = strstr(triple, "-apple-macosx");
    if (!version) return;
    version += strlen("-apple-macosx");
    if (!*version) return;
    int dots = 0;
    for (const char *c = version; *c; c++) dots += *c == '.';
    for (; dots < 2; dots++) strncat(triple, ".0", size - strlen(triple) - 1);
}

// One `--emit plib` section: the textual IR at `ir_path` as the bitcode a build for
// `triple` links, which is what `clang -emit-llvm -c` makes of the same file -- the
// target's triple and layout, the O0 pipeline (it only inlines what the module marks
// always-inline) and use-list order kept. `*data` is released with tmp_free().
int ir_library_bitcode(const char *ir_path, const char *triple, unsigned char **data,
                       size_t *size) {
    ensure_codegen_initialized();
    *data = NULL;
    *size = 0;

    char chosen[256];
    chosen_triple(triple, chosen, sizeof(chosen));
    pad_macos_version(chosen, sizeof(chosen));

    LLVMContextRef ctx = LLVMContextCreate();
    LLVMMemoryBufferRef source = NULL;
    LLVMModuleRef m = NULL;
    char *err = NULL;
    if (!ctx || LLVMCreateMemoryBufferWithContentsOfFile(ir_path, &source, &err) != 0
        || LLVMParseIRInContext(ctx, source, &m, &err) != 0) {
        fprintf(stderr, "ERROR: could not read %s: %s\n", ir_path, err ? err : "?");
        if (err) LLVMDisposeMessage(err);
        if (ctx) LLVMContextDispose(ctx);
        return 1;
    }

    LLVMTargetRef target = NULL;
    if (LLVMGetTargetFromTriple(chosen, &target, &err) != 0) {
        fprintf(stderr, "ERROR: LLVM does not know the target %s: %s\n", chosen,
                err ? err : "?");
        if (err) LLVMDisposeMessage(err);
        LLVMDisposeModule(m);
        LLVMContextDispose(ctx);
        return 1;
    }
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
        target, chosen, default_target_cpu(chosen), "", LLVMCodeGenLevelNone,
        object_reloc_mode(strncmp(chosen, "wasm", 4) == 0), LLVMCodeModelDefault);
    LLVMSetTarget(m, chosen);
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
    char *rep = LLVMCopyStringRepOfTargetData(layout);
    LLVMSetDataLayout(m, rep);
    LLVMDisposeMessage(rep);
    LLVMDisposeTargetData(layout);

    int failed = 0;
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    // The verifier too, as clang runs it: without it the bitcode records the use lists
    // in another order than clang's, byte for byte.
    LLVMErrorRef perr = LLVMRunPasses(m, "default<O0>,verify", tm, options);
    LLVMDisposePassBuilderOptions(options);
    if (perr) {
        char *message = LLVMGetErrorMessage(perr);
        fprintf(stderr, "ERROR: could not prepare %s: %s\n", ir_path, message);
        LLVMDisposeErrorMessage(message);
        failed = 1;
    }
    if (!failed) {
#ifdef PRISMIO_LLVM_BRIDGE
        LLVMMemoryBufferRef bitcode = prismio_llvm_write_bitcode(m);
#else
        LLVMMemoryBufferRef bitcode = LLVMWriteBitcodeToMemoryBuffer(m);
#endif
        size_t length = bitcode ? LLVMGetBufferSize(bitcode) : 0;
        unsigned char *copy = length ? (unsigned char *)malloc(length) : NULL;
        if (copy) {
            memcpy(copy, LLVMGetBufferStart(bitcode), length);
            *data = copy;
            *size = length;
        } else {
            failed = 1;
        }
        if (bitcode) LLVMDisposeMemoryBuffer(bitcode);
    }

    LLVMDisposeTargetMachine(tm);
    LLVMDisposeModule(m);
    LLVMContextDispose(ctx);
    return failed;
}

#else

// No real headers, no code generation: the caller falls back to clang.
int ir_library_bitcode(const char *ir_path, const char *triple, unsigned char **data,
                       size_t *size) {
    (void)ir_path; (void)triple;
    *data = NULL;
    *size = 0;
    fprintf(stderr, "ERROR: --emit plib needs an LLVM with the C headers installed.\n");
    return 1;
}

int ir_emit_object(const char *ir_path, const char *obj_path, const char *triple,
                   int opt_level, int internalize, int *extra_objects) {
    (void)ir_path; (void)obj_path; (void)triple; (void)opt_level; (void)internalize;
    *extra_objects = 0;
    return -1;
}

void ir_partition_object_path(const char *obj_path, int partition, char *out, size_t size) {
    snprintf(out, size, "%s", obj_path);
    (void)partition;
}

const char *ir_host_macos_version(void) { return ""; }

// Without code generation there is nothing for these to change, and a flag that
// is accepted and then ignored is worse than one that is refused.
void ir_set_freestanding(int on) { (void)on; }
void ir_set_no_red_zone(int on) { (void)on; }
int ir_set_target_features(const char *features) { (void)features; return 1; }
int ir_set_code_model(const char *name) { (void)name; return 1; }

void ir_hold_merged_module(int on) { (void)on; }
void ir_release_held_module(void) {}

int ir_jit_run_file(const char *ir_path, const char *program_name) {
    (void)ir_path;
    (void)program_name;
    fprintf(stderr,
            "ERROR: --jit needs an LLVM with the C headers installed.\n"
            "       This build was compiled against the fallback declarations in\n"
            "       runtime/prismio_llvm.h, which deliberately do not cover Orc or\n"
            "       LLJIT. Build without --jit, or install LLVM's llvm-c headers\n"
            "       (tools/setup_llvm.py checks for them).\n");
    return 1;
}

#endif
