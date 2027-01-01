#ifndef PRISMIO_RUNTIME_H
#define PRISMIO_RUNTIME_H

// Runtime state that follows the executing task rather than the process. C11's
// spelling works with clang/gcc; clang-cl accepts the MSVC spelling on the one
// target where `_Thread_local` is not consistently available in the C runtime.
//
// A freestanding program has one core and no `spawn`, so per-thread state is
// process state: no TLS register to set up, and nothing for a kernel to provide.
#if defined(PRISMIO_FREESTANDING)
#define PRISMIO_THREAD_LOCAL
#elif defined(_MSC_VER)
#define PRISMIO_THREAD_LOCAL __declspec(thread)
#else
#define PRISMIO_THREAD_LOCAL _Thread_local
#endif

// What a compiler generation emits, against what the runtime it links defines.
//
// Removing a runtime symbol codegen used to emit does not fail where it is
// removed. It fails one generation later, in the *previous* compiler, which is
// still emitting the call and now links a runtime without the definition -- an
// undefined-symbol list naming generated functions, with nothing in it pointing
// at the removal. That is the `list_set_elem_inline` regression: the immutable
// list-layout constructor landed, the compatibility export went away, and
// `prismio build` in this repository stopped being able to build its own
// replacement.
//
// So the pairing has a version, and the launcher asks for it before it forwards
// a command to a project-local compiler (`--internal-host-abi`, checked in
// compiler_check_host_abi). A compiler that answers with a different token, or
// is old enough not to know the question, is rebuilt from source before it is
// used.
//
// **Bump this in the same commit that breaks the pairing**, and only then. It is
// not a build stamp: a bump costs every project a stage-0 rebuild of its host,
// so an ordinary runtime or codegen edit -- one where each generation still
// links what the other emits -- leaves it alone.
//
//   1  through 0.1.0. Typed lists received their inline element stride after
//      construction, from `list_set_elem_inline`.
//   2  the stride is a constructor argument (`list_new_inline`) and the setter
//      is gone from packaged runtime bitcode. It survives only under
//      PRISMIO_BOOTSTRAP_COMPAT, in compilers built from repository sources,
//      which is what lets generation 1 build generation 2.
//   3  LLVM 23. A host built for LLVM 22 still answers this question -- it
//      needs no LLVM to -- but refuses to compile once the loaded LLVM is 23
//      (check_llvm_version), so the launcher has to rebuild it rather than
//      forward to it.
#define PRISMIO_HOST_ABI "3"

// The verify allocator seam.
//
// See the note at the top of lang_runtime.c: strings are affine, so codegen
// emits a release for every owned String, and the allocation at the other end of
// that pairing has to come from the allocator the verify ledger tracks. **Both
// ends have to swap together** -- otherwise a *correct* release reports as "a
// pointer that was never live", which is a violation rather than a leak and
// therefore reads as unsoundness where there is none.
//
// That invariant was stated in lang_runtime.c and applied only there.
// program_support.c returns owned strings too -- read_file, get_directory,
// join_path, current_directory, executable_directory, list_modules,
// command_quote_arg, seven of them -- and allocated every one with a bare
// malloc, so `--verify` could not see a single filesystem allocation and
// reported every release of one as a violation. Measured before the fix: a
// program calling `currentDirectory()` and `listModules()` read 11 allocated,
// 11 released, 1 violation, and the violated pointer was the getcwd result.
//
// It lives in this header rather than in each .c so the next file to return an
// owned String cannot repeat the omission. lang_runtime.c defines the same two
// macros before its own includes; the guard lets that stand rather than fighting
// over which one wins.
//
// Only allocations **returned to Prismio** go through it. An internal temporary
// that this runtime frees itself must stay on plain malloc/free: routing one
// through the ledger would record an allocation that no generated release ever
// pairs with, which reads as a leak. And the mirror of that, one-way since the slab:
// a block from `rt_base_alloc` is released by `rt_free` and resized by
// `rt_base_realloc`, never by libc (`tmp_free` below). A libc block may still reach
// `rt_free`, which hands anything outside the slab to `free`.
#ifndef rt_base_alloc
#ifndef PRISMIO_FREESTANDING
#include <stdlib.h>
#endif
#include <stddef.h>
#ifdef PRISMIO_AIF_VERIFY
void* aif_verify_alloc(size_t size);
void* aif_verify_realloc(void* p, size_t size);
size_t aif_verify_usable_size(void* p);
int    aif_verify_is_live(const void* p);
void  aif_verify_release(void* p);
// Arms the ledger. Declared here with the other two rather than beside the one
// caller, so the whole seam is one block that swaps together.
void  aif_verify_arm(void);
// The line a task is started from, kept for its thread: a block made there is reported with it.
void* aif_verify_spawner(void);
void  aif_verify_adopt(void* spawner);
void  aif_verify_disown(void* spawner);
#define rt_base_alloc(n) aif_verify_alloc(n)
#define rt_base_realloc(p, n) aif_verify_realloc((p), (n))
#define rt_free(p)       aif_verify_release(p)
#else
// Functions rather than macros over malloc/free, because the ordinary build has an
// allocator of its own behind them: a slab of small blocks on 64-bit POSIX -- see
// rt_base_alloc in lang_runtime.c for why, and for what makes it safe.
//
// **These are also the symbols codegen emits for every object allocation and every
// release** (`g_alloc_fn`/`g_free_fn` in llvm-api-backend.c). That is what puts a
// program's blocks and this runtime's own into the same allocator; a release emitted
// as libc `free` would hand libc a slab block, which is corruption, not a leak. The
// verify branch above keeps its own pairing for the same reason, and `--verify`
// overrides both names to match it (src/driver/compile.psm).
void* rt_base_alloc(size_t size);
void* rt_base_realloc(void* p, size_t size);
int str_int_inline_words(int value, uint64_t words[2]);
void  rt_free(void* p);
#endif
#endif

// The other half of the rule above: a block from the seam is released by `rt_free` and
// resized by `rt_base_realloc` and by nothing else, because with a slab allocator behind
// the seam it is not a libc block (docs/ALLOCATOR_PLAN.md). Libc's own spellings are for
// memory this runtime got from `malloc`, `calloc`, `strdup`, `getcwd` and the like, and
// the files that have been converted write them `tmp_free` / `tmp_realloc` and poison the
// bare names (`#pragma GCC poison free realloc`, after their includes), so a call that
// does not say which world its pointer is from does not compile. A macro defined before
// the pragma is still expandable after it.
// A freestanding build has them too: prismio_freestanding.h's `free` is the program's
// `prismio_free`, the same world as its `rt_free`.
#define tmp_free(p) free(p)
#define tmp_realloc(p, n) realloc((p), (n))

// Program support: the half of the old driver.c that a *compiled Prismio program*
// can legitimately call at its own runtime. Implemented in program_support.c and
// destined for the installed program_support bitcode module.
//
// The dividing line is "would a user's program ever call this?". Command-line
// access and plain file/path helpers: yes -- tests/test_19_runtime_split.psm
// already externs executable_directory, join_path, command_quote_arg and
// file_exists, and src/main.psm externs read_file, get_directory and delete_file.
// Driving llc/clang to produce an executable: no, that is the compiler's job and
// lives in build_driver.c (backend.lib).
//
// build_driver.c includes this header because the build orchestration reuses these
// helpers; the dependency runs backend -> runtime and never the other way.

// --- file and path helpers ---
int file_exists(const char* path);
char* read_file(const char* path);
char* get_directory(const char* path);
char* join_path(const char* directory, const char* filename);
char* current_directory(void);
int delete_file(const char* path);
char* list_modules(const char* directory);

// Directory containing the running executable. executable_directory() falls back
// to "." so callers always get a usable string; prismio_executable_directory()
// returns NULL when the location genuinely cannot be determined, which the
// toolchain-source search in build_driver.c needs in order to try its next
// candidate. Both return malloc'd memory.
char* executable_directory(void);
char* prismio_executable_directory(void);

// --- command helpers ---
char* command_quote_arg(const char* arg);
int execute_command(const char* command);

// --- subprocesses: an argument vector, never a shell line ---
// What std.process wraps as `Process`, and what the driver starts every program
// and project command step with. The modes are one spelling on both sides of the
// seam: std/process.psm passes the same three integers.
#define PRISMIO_STDIO_INHERIT 0
#define PRISMIO_STDIO_PIPE    1
#define PRISMIO_STDIO_DISCARD 2

// Every field is 64-bit so that no padding separates this declaration from the
// one in std/process.psm; the handle needs the width anyway, since a Windows
// HANDLE is a pointer.
typedef struct {
    int64_t handle;
    int64_t stdin_fd;
    int64_t stdout_fd;
    int64_t stderr_fd;
    int64_t error;
} PrismioSpawnOut;

void proc_spawn_begin(const char* program);
void proc_spawn_arg(const char* argument);
int  proc_spawn_run(int stdin_mode, int stdout_mode, int stderr_mode, PrismioSpawnOut* out);
int  proc_wait(int64_t handle);

// `proc_try_wait` answers this while the child has not exited: a status is 0..255 (128 + a
// signal), so -2 cannot be one, and -1 stays "could not be waited for".
#define PRISMIO_STILL_RUNNING (-2)
int  proc_try_wait(int64_t handle);

// Moves `from` over `to`, replacing one that is there -- on Windows too, where plain
// `rename` refuses. 0 on success. Defined in program_support.c.
int  fs_rename(const char* from, const char* to);

// --- REQUIREMENTS 15: tasks and channels ---
// prismio_task_* are compiler-emitted: `spawn f(x)` and `join t` lower to them,
// so no program declares them by hand. The chan_* set is ordinary FFI surface a
// program externs for itself, because a channel is a library, not syntax.
//
// A task's arguments and its word result each cross in one slot. A pointer holds all of
// them on a 64-bit target; where it is four bytes a double or an int64 does not fit, so
// the slot is 64 bits there. src/ir/types.psm (`taskWordType`) says the same.
#if UINTPTR_MAX > 0xFFFFFFFFu
typedef void* prismio_task_word;
#else
typedef unsigned long long prismio_task_word;
#endif

// SPEC 11 item 10 is what shapes the split: a task *owns* its arguments and a
// channel *moves* its messages, so nothing the solver tiers is ever reachable
// from two tasks at once -- which is what keeps T3's count non-atomic.
void* prismio_task_spawn(void* fn, int rkind, int nargs,
                         prismio_task_word a0, prismio_task_word a1, prismio_task_word a2);
int   prismio_task_join(void* handle);
prismio_task_word prismio_task_join_p(void* handle);
void  prismio_task_join_v(void* handle);
void  prismio_task_release(void* handle);
void* prismio_task_box(const void* value);

// async/await. `prismio_future_new` builds a task and leaves it unstarted; awaiting it
// (`prismio_task_join*`) runs it inline, and `prismio_task_start` puts it on a thread.
// A `scope { }` is `prismio_scope_new` ... `prismio_scope_end`, and a spawn inside it
// registers with it (`prismio_scope_spawn`) so the end can wait.
void* prismio_future_new(void* fn, int rkind, int nargs,
                         prismio_task_word a0, prismio_task_word a1, prismio_task_word a2);
void* prismio_task_start(void* scope, void* handle);
void* prismio_scope_new(void);
void* prismio_scope_spawn(void* scope, void* fn, int rkind, int nargs,
                          prismio_task_word a0, prismio_task_word a1, prismio_task_word a2);
void  prismio_scope_end(void* scope);

// Called around native task startup. The fast path stays process-local until a
// program actually spawns, while every runtime-created worker gets isolated
// arena state before it can execute generated code.
void  prismio_memory_threads_enable(void);
void  prismio_memory_thread_enter(void);
// Drains that worker's allocator caches. An inline spawn fallback deliberately
// does not call it because it is still executing on the parent's thread.
void  prismio_memory_thread_cleanup(void);

void* chan_new(int capacity);
int   chan_send(void* handle, void* msg);
void* chan_recv(void* handle);
int   chan_send_copy(void* handle, const void* src, int size);
int   chan_recv_copy(void* handle, void* dst, int size);
void* chan_share(void* handle);
void  chan_close(void* handle);
int   chan_len(void* handle);
void  chan_free(void* handle);

// --- LAYOUT 2/3: the measured access profile ---
// Present in every binary and called only from a workload driver, which is an
// instrumented build the compiler produces, runs and discards. A shipped program
// contains no call to any of these -- see the block comment in lang_runtime.c for
// why that, rather than a -D, is what keeps W4 true.
void rt_profile_begin(void);
void rt_profile_end(void);
void rt_profile_field(const char* type, const char* field, int is_write);
void rt_profile_range(const char* type, const char* field, long long value);
void rt_profile_alloc(const char* type);
void rt_profile_release(const char* type);
int  rt_profile_dump(const char* path, const char* workload, int runs);

// W3: the body every extern the sandbox cannot provide is given instead of a
// link to whatever libc exports. Warns once per symbol and returns 0.
long long rt_workload_stub(const char* name);


// The threading primitives, in the header because two runtime sources need them.
//
// They were local to program_support.c, which owned the only user -- the channel
// and its condition variables. `--verify`'s live-pointer table is the second:
// v0.1's channels let two tasks allocate at once, and an unlocked ledger then
// races its own hash chains. Measured on `g9_tuned.psm` before the lock: three
// runs of one binary read 17909/18002, 17909/18008 and 17863/18004 allocated
// against released, with 0 leaked and 0 violations each time. The invariants held
// and the counts did not, which is the shape of a data race and not of a leak.
//
// One spelling, per C_CODE_STYLE.md's rule for a constant shared across the seam.
#if defined(PRISMIO_FREESTANDING)
// One core and no threads: a lock is nothing to take. A kernel that runs the
// runtime on several cores needs spinlocks here, over the atomics it now has.
#define PRISMIO_MUTEX_T            int
#define PRISMIO_MUTEX_INIT(m)      ((void)(m))
#define PRISMIO_MUTEX_DESTROY(m)   ((void)(m))
#define PRISMIO_MUTEX_LOCK(m)      ((void)(m))
#define PRISMIO_MUTEX_UNLOCK(m)    ((void)(m))
#elif defined(_WIN32)
#define PRISMIO_THREAD_T           HANDLE
#define PRISMIO_MUTEX_T            CRITICAL_SECTION
#define PRISMIO_COND_T             CONDITION_VARIABLE
#define PRISMIO_MUTEX_INIT(m)      InitializeCriticalSection(m)
#define PRISMIO_MUTEX_DESTROY(m)   DeleteCriticalSection(m)
#define PRISMIO_MUTEX_LOCK(m)      EnterCriticalSection(m)
#define PRISMIO_MUTEX_UNLOCK(m)    LeaveCriticalSection(m)
#define PRISMIO_COND_INIT(c)       InitializeConditionVariable(c)
#define PRISMIO_COND_DESTROY(c)    ((void)(c))
#define PRISMIO_COND_WAIT(c, m)    SleepConditionVariableCS(c, m, INFINITE)
#define PRISMIO_COND_SIGNAL(c)     WakeConditionVariable(c)
#define PRISMIO_COND_BROADCAST(c)  WakeAllConditionVariable(c)
#define PRISMIO_YIELD()            SwitchToThread()
#else
#include <pthread.h>
#include <sched.h>
#define PRISMIO_THREAD_T           pthread_t
#define PRISMIO_MUTEX_T            pthread_mutex_t
#define PRISMIO_COND_T             pthread_cond_t
#define PRISMIO_MUTEX_INIT(m)      pthread_mutex_init(m, NULL)
#define PRISMIO_MUTEX_DESTROY(m)   pthread_mutex_destroy(m)
#define PRISMIO_MUTEX_LOCK(m)      pthread_mutex_lock(m)
#define PRISMIO_MUTEX_UNLOCK(m)    pthread_mutex_unlock(m)
#define PRISMIO_COND_INIT(c)       pthread_cond_init(c, NULL)
#define PRISMIO_COND_DESTROY(c)    pthread_cond_destroy(c)
#define PRISMIO_COND_WAIT(c, m)    pthread_cond_wait(c, m)
#define PRISMIO_COND_SIGNAL(c)     pthread_cond_signal(c)
#define PRISMIO_COND_BROADCAST(c)  pthread_cond_broadcast(c)
#define PRISMIO_YIELD()            sched_yield()
#endif


#endif
