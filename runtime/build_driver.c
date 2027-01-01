// Build orchestration -- the compiler half of the former driver.c.
//
// Everything here exists to *produce* an executable: locating the toolchain
// sources, naming temporary files, and driving llc and clang. A compiled Prismio
// program never calls any of it, so this translation unit is linked into the
// compiler alongside llvm-api-backend.c, and never into runtime bitcode.
//
// It does depend on the runtime half (prismio_runtime.h) for plain file and path
// helpers. That direction is deliberate and one-way: backend -> runtime.

// `nftw` and `FTW_DEPTH`/`FTW_PHYS`/`FTW_DP` are X/Open, which glibc hides under
// its default feature set -- CI's Linux bootstrap failed here with the names
// undeclared. `_DEFAULT_SOURCE` keeps everything the file already relied on, and
// has to be said again because defining `_XOPEN_SOURCE` alone turns it off. Both
// precede the first system header, which prismio_platform.h includes. macOS and
// Windows declare what they have without either.
#ifdef __linux__
#define _DEFAULT_SOURCE 1
#define _XOPEN_SOURCE 700
#endif

#include "prismio_platform.h"
#include "prismio_runtime.h"
#include <time.h>

// The terminal's progress line, owned by src/common/terminal.psm. A build step reports
// the phase it starts, and anything that writes to the terminal clears the
// line first -- a failed tool's log, or the program `run` hands the terminal to.
void diag_progress_cstr(const char* phase);
void diag_progress_clear(void);
#include <errno.h>
#ifdef _WIN32
#include <sys/stat.h>  // stat and S_IF*; the POSIX branch gets it from prismio_platform.h
#endif
#ifndef _WIN32
#include <ftw.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/file.h>
#endif

// Every libc `free`/`realloc` in this file is spelled `tmp_free`/`tmp_realloc` (prismio_runtime.h),
// because a block from the allocator seam must reach `rt_free` instead. See docs/ALLOCATOR_PLAN.md.
#pragma GCC poison free realloc

// Generated code stores the process arguments here before it enters Prismio
// `main`. Forwarding uses the original vector directly, so quoting cannot change
// an argument and the hosted command keeps the caller's exact CLI contract.
extern int prismio_argc;
extern char** prismio_argv;

// The runtime's sources: what an installed runtime's bitcode is built from, and
// so what `runtime-hash` hashes to tell whether lib/ matches a checkout.
//
// Only the runtime. The compiler's backend used to be listed here too, so that a
// "bootstrap" build mode could compile a compiler from a table every shipped
// compiler carried. A compiler is now an ordinary UMS target that names its own
// C sources (the checkout's build.ums, `native { ... }`), and nothing in this
// binary knows which files make one.
typedef struct {
    const char* name;
} PrismioToolchainFile;

// From llvm-api-backend.c: the target the frontend selected. Read rather than
// copied, so this file and the backend cannot disagree about what is being
// built. See the "Targets" section there.
const char* ir_target_triple(void);
int ir_target_is_explicit(void);

// M1.1's two LLVM operations. They live in llvm-api-backend.c because that is
// where the C API dependency lives; this file drives clang and does not link
// LLVM itself.
int ir_curate_module(const char* runtime_ir, const char* const* names, int count,
                     const char* out_path);
int ir_link_modules(const char* dest_ir, const char* src_ir, const char* out_path);
int ir_link_library_modules(const char* dest_ir,
                            const char* const* src_irs,
                            const int* link_modes, int module_count,
                            const char* out_path);
// IR to an object, in process: 0 on success, 1 on failure, -1 when this
// backend was built without the LLVM headers and cannot (the caller then asks
// clang). See the note above it in llvm-api-backend.c.
int ir_emit_object(const char* ir_path, const char* obj_path, const char* triple,
                   int opt_level, int internalize, int* extra_objects);
// One `--emit plib` section: textual IR to the bitcode clang would write for `triple`.
int ir_library_bitcode(const char* ir_path, const char* triple, unsigned char** data,
                       size_t* size);
// program_support.c: a directory's entries in byte order, one listing at a time.
int fs_list_begin(const char* path);
char* fs_list_name(int index);
void fs_list_end(void);
// Keep the next merged module in memory for ir_emit_object instead of writing
// it (0 turns that off), and dispose of one nothing took.
void ir_hold_merged_module(int on);
void ir_release_held_module(void);
// Where ir_emit_object put partition `partition` of a parallel emission.
void ir_partition_object_path(const char* obj_path, int partition, char* out, size_t size);
const char* ir_host_macos_version(void);

static const PrismioToolchainFile prismio_toolchain_files[] = {
    { "prismio_platform.h" },
    { "prismio_runtime.h" },
    { "lang_runtime.c" },
    { "program_support.c" },
};

#define PRISMIO_TOOLCHAIN_FILE_COUNT \
    ((int)(sizeof(prismio_toolchain_files) / sizeof(prismio_toolchain_files[0])))

static const char* path_file_name(const char* path) {
    const char* last_slash = strrchr(path, '/');
    const char* last_backslash = strrchr(path, '\\');
    const char* separator = last_slash > last_backslash ? last_slash : last_backslash;
    return separator ? separator + 1 : path;
}

static char* path_without_extension(const char* path) {
    const char* filename = path_file_name(path);
    const char* dot = strrchr(filename, '.');
    int len = dot ? (int)(dot - path) : (int)strlen(path);
    char* result = (char*)malloc(len + 1);
    strncpy(result, path, len);
    result[len] = '\0';
    return result;
}

char* compiler_default_exe_path(const char* source_path) {
    char* stem = path_without_extension(source_path);
#ifdef _WIN32
    char* result = (char*)rt_base_alloc(strlen(stem) + 5);
    sprintf(result, "%s.exe", stem);
#else
    char* result = (char*)rt_base_alloc(strlen(stem) + 1);
    sprintf(result, "%s", stem);
#endif
    tmp_free(stem);
    return result;
}

// Builds "<dir><sep>.prismio-<stem>-<suffix>", or the same without the directory
// prefix when the path has none. Shared by the temporary .ll, .obj and unpacked
// source directory names, which previously repeated this logic three times.
static char* compiler_temp_path(const char* base_path, const char* suffix) {
    char* directory = get_directory(base_path);
    const char* filename = path_file_name(base_path);
    const char* dot = strrchr(filename, '.');
    int stem_len = dot ? (int)(dot - filename) : (int)strlen(filename);

    int has_directory = strcmp(directory, ".") != 0;
    int result_len = (has_directory ? (int)strlen(directory) + 1 : 0) +
                     (int)strlen(".prismio-") + stem_len + 1 +
                     (int)strlen(suffix) + 1;
    char* result = (char*)malloc(result_len);

    if (has_directory) {
        sprintf(result, "%s%c.prismio-%.*s-%s", directory, PRISMIO_PATH_SEP,
                stem_len, filename, suffix);
    } else {
        sprintf(result, ".prismio-%.*s-%s", stem_len, filename, suffix);
    }

    rt_free(directory);
    return result;
}

// LAYOUT 3.2. The workload runner needs three temporaries beside the source --
// driver IR, driver executable, and the profile itself -- and they follow the
// same ".prismio-<stem>-<suffix>" convention as every other build temporary so a
// failed build leaves recognisable litter rather than anonymous files.
//
// Unlike compiler_temp_ir_path this does *not* stamp the pid into the name. The
// profile is the one build temporary a user may want to keep and check in
// (LAYOUT 2.2: "checked in beside the manifest"), and a pid in the name would
// make that impossible to predict.
char* compiler_temp_path_for(const char* source_path, const char* suffix) {
    return compiler_temp_path(source_path, suffix);
}

// The same name with the pid in it, for a temporary that must not be shared
// between concurrent builds of one source.
//
// RESULTS-layout §7: the three paths the workload runner used were the only ones
// here without a pid, so two compiles of the same program shared one
// profile.txt. A build that read another process's profile chose a different
// field order, and -- unlike a profile that fails to load -- neither fell back
// nor warned. It made the IR differential, which is this project's definition of
// a safe change, report a false difference under any concurrent load.
//
// LAYOUT §2.2's predictable path is kept: the profile is *published* to it after
// the run (compiler_publish_file), so the artifact a user may check in beside
// the manifest still appears at the name it always had. What changed is that
// nothing reads it.
char* compiler_temp_private_path(const char* source_path, const char* suffix) {
    char stamped[128];
    snprintf(stamped, sizeof(stamped), "%d-%s", PRISMIO_GETPID(), suffix);
    return compiler_temp_path(source_path, stamped);
}

static int write_text_file(const char* path, const char* content);

// Copies `from` onto `to` through a pid-qualified temporary beside it, so a
// concurrent reader of `to` sees either the old file or the new one and never a
// half-written one. Returns 0 on success.
int compiler_publish_file(const char* from, const char* to) {
    char* text = read_file(from);
    if (!text) return 1;

    size_t len = strlen(to) + 32;
    char* tmp = (char*)malloc(len);
    snprintf(tmp, len, "%s.%d.tmp", to, PRISMIO_GETPID());

    int result = write_text_file(tmp, text);
    if (result == 0 && fs_rename(tmp, to) != 0) {
        // Same filesystem by construction -- the temporary is a sibling -- so a
        // failure here is a permission or a disk problem, not EXDEV. Publishing
        // is best-effort either way: the build has its own copy.
        delete_file(tmp);
        result = 1;
    }

    tmp_free(tmp);
    rt_free(text);
    return result;
}

char* compiler_temp_ir_path(const char* source_path) {
    char suffix[32];
    snprintf(suffix, sizeof(suffix), "%d.ll", PRISMIO_GETPID());
    return compiler_temp_path(source_path, suffix);
}

static int ensure_directory_exists(const char* directory) {
    if (!directory || directory[0] == '\0' || strcmp(directory, ".") == 0) {
        return 0;
    }

    char* path = (char*)malloc(strlen(directory) + 1);
    strcpy(path, directory);

    int start = 0;
#ifdef _WIN32
    if (strlen(path) > 2 && path[1] == ':') {
        start = 3;
    }
#endif

    for (int i = start; path[i] != '\0'; i++) {
        if (path[i] == '/' || path[i] == '\\') {
            char saved = path[i];
            path[i] = '\0';
            if (strlen(path) > 0) {
                PRISMIO_MKDIR(path);
            }
            path[i] = saved;
        }
    }

    PRISMIO_MKDIR(path);
    tmp_free(path);
    return 0;
}

int compiler_prepare_output_path(const char* output_path) {
    char* directory = get_directory(output_path);
    int result = ensure_directory_exists(directory);
    rt_free(directory);
    return result;
}

static int accept_if_exists(char* out, int out_size, const char* candidate) {
    if (!file_exists(candidate)) {
        return 0;
    }
    strncpy(out, candidate, out_size - 1);
    out[out_size - 1] = '\0';
    return 1;
}

// Looks for <subdir>/<filename> in a Prismio checkout: relative to the compiler
// executable (so an installed toolchain works from any working directory) and then
// relative to the current directory (so a single-file in-repo build works).
static int find_toolchain_entry(char* out, int out_size, const char* subdir,
                                const char* filename) {
    char candidate[1024];

    char* compiler_dir = prismio_executable_directory();
    if (compiler_dir) {
        snprintf(candidate, sizeof(candidate), "%s%c..%c%s%c%s",
                 compiler_dir, PRISMIO_PATH_SEP, PRISMIO_PATH_SEP, subdir,
                 PRISMIO_PATH_SEP, filename);
        if (accept_if_exists(out, out_size, candidate)) {
            rt_free(compiler_dir);
            return 1;
        }

        snprintf(candidate, sizeof(candidate), "%s%c%s%c%s",
                 compiler_dir, PRISMIO_PATH_SEP, subdir, PRISMIO_PATH_SEP, filename);
        if (accept_if_exists(out, out_size, candidate)) {
            rt_free(compiler_dir);
            return 1;
        }

        rt_free(compiler_dir);
    }

    static const char* prefixes[] = { "", "..", "../..", NULL };
    for (int i = 0; prefixes[i] != NULL; i++) {
        if (prefixes[i][0]) {
            snprintf(candidate, sizeof(candidate), "%s%c%s%c%s", prefixes[i],
                     PRISMIO_PATH_SEP, subdir, PRISMIO_PATH_SEP, filename);
        } else {
            snprintf(candidate, sizeof(candidate), "%s%c%s", subdir,
                     PRISMIO_PATH_SEP, filename);
        }
        if (accept_if_exists(out, out_size, candidate)) {
            return 1;
        }
    }

    return 0;
}

static int find_toolchain_source(char* out, int out_size, const char* filename) {
    return find_toolchain_entry(out, out_size, "runtime", filename);
}

// Locating the LLVM C API
// The backend is built on it, so a build that includes the backend needs LLVM's
// headers to compile and its C API library to link. The two places to look are
// the same two the bootstrap scripts read, in the same order and with the same
// names: PRISMIO_LLVM_DIR overrides, otherwise third_party/llvm-paths.json,
// which tools/setup_llvm.py writes. A third answer would be a third thing to
// keep in step.

// The value of a top-level "key": "value" pair. Not a JSON parser and does not
// pretend to be one: this reads a file this toolchain generated, whose shape is
// fixed by setup_llvm.py. The one escape a Windows path actually produces --
// a doubled backslash -- is undone; anything else is copied through, and a file
// that does not match returns 0 rather than a wrong answer.
static int json_string_field(const char* text, const char* key, char* out, int out_size) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);

    const char* at = strstr(text, pattern);
    if (!at) return 0;
    at = strchr(at + strlen(pattern), ':');
    if (!at) return 0;
    at = strchr(at, '"');
    if (!at) return 0;
    at++;

    int n = 0;
    while (*at && *at != '"' && n < out_size - 1) {
        if (at[0] == '\\' && (at[1] == '\\' || at[1] == '/')) at++;
        out[n++] = *at++;
    }
    if (*at != '"') return 0; // ran off the end: an incomplete value is not a value
    out[n] = '\0';
    return n > 0;
}

// The `-l` *name* is not a constant, which is why it is an output here rather
// than a literal at the link site. Homebrew and the Windows package ship
// `libLLVM-C.dylib` / `LLVM-C.lib`; apt.llvm.org's llvm-N-dev ships `libLLVM.so`
// and no LLVM-C at all, so `-lLLVM-C` fails to link on Ubuntu. setup_llvm.py
// already records the library it validated -- `link_out` is that name reduced to
// what `-l` wants: a leading `lib` dropped, then everything from the first dot.
//
// `link_out` may be NULL for callers that only want the directories.
static void llvm_link_name(const char* file_name, char* out, int out_size) {
    const char* p = file_name;
    if (strncmp(p, "lib", 3) == 0) p += 3;
    int n = 0;
    while (p[n] && p[n] != '.' && n < out_size - 1) { out[n] = p[n]; n++; }
    out[n] = '\0';
    if (n == 0) snprintf(out, out_size, "LLVM-C");
}

// `rsp_out`, when non-NULL, receives the response file setup_llvm.py writes for
// the pinned toolchain -- the static archives and the system libraries they
// need -- or "" for an install adopted with --llvm-dir, which is linked by
// `-L <lib> -l<link>` as before.
static int find_llvm_paths_ex(char* include_out, int include_size, char* lib_out, int lib_size,
                              char* link_out, int link_size, char* rsp_out, int rsp_size) {
    if (link_out && link_size > 0) snprintf(link_out, link_size, "LLVM-C");
    if (rsp_out && rsp_size > 0) rsp_out[0] = '\0';
    const char* root = getenv("PRISMIO_LLVM_DIR");
    if (root && root[0]) {
        snprintf(include_out, include_size, "%s%cinclude", root, PRISMIO_PATH_SEP);
        snprintf(lib_out, lib_size, "%s%clib", root, PRISMIO_PATH_SEP);
        return 1;
    }

    // Search upward from the executable as well as from the working directory.
    // A development compiler normally lives at .prismio/build/<mode>/prismio,
    // while an installed compiler lives at <toolchain>/bin/prismio. Both need
    // to keep finding the same manifest when invoked from an unrelated cwd.
    static const char* relative[] = {
        ".", "..", "../..", "../../..", NULL
    };
    char candidate[1024];
    char* compiler_dir = prismio_executable_directory();
    char* text = NULL;

    for (int i = 0; relative[i] && !text; i++) {
        if (!compiler_dir) break;
        snprintf(candidate, sizeof(candidate), "%s%c%s%cthird_party%cllvm-paths.json",
                 compiler_dir, PRISMIO_PATH_SEP, relative[i],
                 PRISMIO_PATH_SEP, PRISMIO_PATH_SEP);
        if (file_exists(candidate)) text = read_file(candidate);
    }
    if (compiler_dir) rt_free(compiler_dir);

    static const char* prefixes[] = {
        "third_party/llvm-paths.json", "third_party\\llvm-paths.json",
        "../third_party/llvm-paths.json", "..\\third_party\\llvm-paths.json",
        NULL
    };
    for (int i = 0; prefixes[i] && !text; i++) {
        if (file_exists(prefixes[i])) text = read_file(prefixes[i]);
    }

    if (!text) return 0;

    int ok = json_string_field(text, "include", include_out, include_size)
          && json_string_field(text, "lib", lib_out, lib_size);
    if (ok && link_out && link_size > 0) {
        char recorded[256];
        if (json_string_field(text, "link_library", recorded, (int)sizeof(recorded))) {
            llvm_link_name(recorded, link_out, link_size);
        }
    }
    if (ok && rsp_out && rsp_size > 0
        && !json_string_field(text, "link_rsp", rsp_out, rsp_size)) {
        rsp_out[0] = '\0';
    }
    rt_free(text);
    return ok;
}

// The three-argument form every existing caller wants: directories only.
static int find_llvm_paths(char* include_out, int include_size, char* lib_out, int lib_size) {
    return find_llvm_paths_ex(include_out, include_size, lib_out, lib_size, NULL, 0, NULL, 0);
}

// Use the clang that belongs to the LLVM C API linked into this compiler.
//
// Textual IR is versioned input. LLVM 22, for example, emits the
// `nocreateundeforpoison` attribute that a clang 21 parser does not know. The
// setup manifest already records one validated LLVM installation; ignoring its
// bin directory and resolving an unrelated `clang` from PATH made a self-build
// fail only after all frontend work had completed. Fall back to PATH only for a
// legacy manifest/install that has no sibling driver.
//
// g_clang_binary is the same driver unquoted, or "" when the answer was the bare
// `clang` from PATH. The object cache needs the file rather than the command: an
// in-place LLVM upgrade changes neither the runtime sources nor this string, and the
// cache's own note above records that exact gap as one nothing notices.
static char g_clang_binary[1200];

static const char* native_clang_command(void) {
    static int ready = 0;
    static char command[1200];
    if (ready) return command;
    ready = 1;
    snprintf(command, sizeof(command), "clang");
    g_clang_binary[0] = '\0';

    char include_dir[1024] = "";
    char lib_dir[1024] = "";
    if (!find_llvm_paths(include_dir, sizeof(include_dir), lib_dir, sizeof(lib_dir))) {
        return command;
    }

    char* root = get_directory(include_dir);
    char candidate[1200];
#ifdef _WIN32
    snprintf(candidate, sizeof(candidate), "%s%cbin%cclang.exe",
             root, PRISMIO_PATH_SEP, PRISMIO_PATH_SEP);
#else
    snprintf(candidate, sizeof(candidate), "%s%cbin%cclang",
             root, PRISMIO_PATH_SEP, PRISMIO_PATH_SEP);
#endif
    rt_free(root);
    if (!file_exists(candidate)) return command;

    char* quoted = command_quote_arg(candidate);
    if (quoted && strlen(quoted) < sizeof(command)) {
        snprintf(command, sizeof(command), "%s", quoted);
        snprintf(g_clang_binary, sizeof(g_clang_binary), "%s", candidate);
    }
    rt_free(quoted);
    return command;
}

static int write_text_file(const char* path, const char* content) {
    FILE* file = fopen(path, "wb");
    if (!file) {
        return 1;
    }
    fputs(content, file);
    fclose(file);
    return 0;
}

// An installed toolchain looks like
//
//     <prefix>/bin/prismio(.exe)
//     <prefix>/lib/runtime.{lib,a}     linked into every compiled program
//     <prefix>/lib/backend.{lib,a}     linked into the compiler only
//     <prefix>/stdlib/
//
// and is located purely relative to the running executable: no hardcoded prefixes,
// no environment variables, no runtime sources shipped, nothing extracted from the
// binary. Also accepts lib/ sitting directly beside the executable, which is what a
// plain unpacked build tree looks like.
static int find_in_lib_dir(char* out, int out_size, const char* filename) {
    static const char* relative_dirs[] = { ".", "..", NULL };

    char* compiler_dir = prismio_executable_directory();
    if (!compiler_dir) {
        return 0;
    }

    char candidate[1024];
    for (int d = 0; relative_dirs[d] != NULL; d++) {
        snprintf(candidate, sizeof(candidate), "%s%c%s%clib%c%s",
                 compiler_dir, PRISMIO_PATH_SEP, relative_dirs[d],
                 PRISMIO_PATH_SEP, PRISMIO_PATH_SEP, filename);
        if (accept_if_exists(out, out_size, candidate)) {
            rt_free(compiler_dir);
            return 1;
        }
    }

    rt_free(compiler_dir);
    return 0;
}

// Runtime bitcode is deliberately sharded by runtime translation module, and a build merges
// every module the toolchain carries: which files those are is the packaging step's
// business (tools/toolchain_layout.psm), not the compiler's.
#define PRISMIO_RUNTIME_MODULE_MAX 16

#define PRISMIO_PLIB_MAX 128
#define PRISMIO_PLIB_SECTIONS_MAX 16
#define PRISMIO_PLIB_TRIPLE_MAX 127

// One target's code in a PLIB: the module compiled for `triple`, normally and
// under `--verify`. "" is the host the toolchain was packaged on, which is how an
// implicit-target build asks for it -- the same split the runtime makes between
// `lib/runtime/*.bc` and `lib/runtime/<triple>/*.bc`.
typedef struct {
    char triple[PRISMIO_PLIB_TRIPLE_MAX + 1];
    unsigned long long bitcode_offset;
    unsigned long long bitcode_size;
    unsigned long long verify_bitcode_offset;
    unsigned long long verify_bitcode_size;
} PrismioPlibSection;

typedef struct {
    char* module;
    char* path;
    PrismioPlibSection* sections;
    int section_count;
} PrismioPlib;

static PrismioPlib prismio_plibs[PRISMIO_PLIB_MAX];
static int prismio_plib_count;
static char prismio_plib_error[512];

static unsigned read_u32_le(const unsigned char* p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static unsigned long long read_u64_le(const unsigned char* p) {
    unsigned long long value = 0;
    for (int i = 7; i >= 0; i--) value = (value << 8) | p[i];
    return value;
}

static char* plib_empty(void) {
    char* value = (char*)rt_base_alloc(1);
    value[0] = '\0';
    return value;
}

// The section table: `count` entries, each a 20-byte header -- triple, normal and
// verify lengths -- then those three payloads. Returns 0 and fills `out`, or 1
// with prismio_plib_error set. `*end` is the offset just past the last payload,
// which the caller compares against the file size.
static int plib_read_sections(FILE* file, const char* path, unsigned long long offset,
                              unsigned count, PrismioPlibSection* out,
                              unsigned long long* end) {
    for (unsigned i = 0; i < count; i++) {
        unsigned char header[20];
        if (fseek(file, (long)offset, SEEK_SET) != 0
            || fread(header, 1, sizeof(header), file) != sizeof(header)) {
            snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                     "%s is truncated in its section table", path);
            return 1;
        }
        unsigned triple_len = read_u32_le(header);
        unsigned long long code_len = read_u64_le(header + 4);
        unsigned long long verify_len = read_u64_le(header + 12);
        if (triple_len > PRISMIO_PLIB_TRIPLE_MAX
            || code_len == 0 || code_len > 512ULL * 1024ULL * 1024ULL
            || verify_len == 0 || verify_len > 512ULL * 1024ULL * 1024ULL
            || fread(out[i].triple, 1, triple_len, file) != triple_len) {
            snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                     "%s has an invalid section %u", path, i);
            return 1;
        }
        out[i].triple[triple_len] = '\0';
        for (unsigned j = 0; j < i; j++) {
            if (strcmp(out[j].triple, out[i].triple) == 0) {
                snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                         "%s has two sections for target \"%s\"", path, out[i].triple);
                return 1;
            }
        }
        out[i].bitcode_offset = offset + sizeof(header) + triple_len;
        out[i].bitcode_size = code_len;
        out[i].verify_bitcode_offset = out[i].bitcode_offset + code_len;
        out[i].verify_bitcode_size = verify_len;
        offset = out[i].verify_bitcode_offset + verify_len;
    }
    *end = offset;
    return 0;
}

// A module-level Prismio library, PLIB v4:
//
//     "PRPLIB4\n" u32 module_len  u32 meta_len  u64 interface_len  u32 section_count
//     module  meta  interface
//     per section: u32 triple_len  u64 code_len  u64 verify_len
//                  triple  code  verify
//
// The meta is text, one fact per line: the module's header flags (`module prelude
// freestanding`) and each lang item it declares (`lang <id> <name>`), so a program can
// ask the library what it provides without reading any interface. The interface is the
// module's source, which the frontend parses; the section matching the build's target is
// linked later as LLVM bitcode (plib_section_for_target). compiler_plib_write writes it.
#define PRISMIO_PLIB_HEADER 28

typedef struct {
    unsigned module_len;
    unsigned meta_len;
    unsigned long long interface_len;
    unsigned section_count;
} PrismioPlibHeader;

// Opens `path` and reads the header and module name, which must be `expected_module`.
// Returns NULL with prismio_plib_error set. The stream is left at the meta.
static FILE* plib_open(const char* path, const char* expected_module,
                       PrismioPlibHeader* out) {
    prismio_plib_error[0] = '\0';
    FILE* file = fopen(path, "rb");
    if (!file) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error), "cannot open %s", path);
        return NULL;
    }
    unsigned char header[PRISMIO_PLIB_HEADER];
    if (fread(header, 1, sizeof(header), file) != sizeof(header)
        || memcmp(header, "PRPLIB4\n", 8) != 0) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s is not a valid PLIB v4 artifact", path);
        fclose(file);
        return NULL;
    }
    out->module_len = read_u32_le(header + 8);
    out->meta_len = read_u32_le(header + 12);
    out->interface_len = read_u64_le(header + 16);
    out->section_count = read_u32_le(header + 24);
    if (out->module_len == 0 || out->module_len > 255 || out->meta_len > 1024U * 1024U
        || out->interface_len > 64ULL * 1024ULL * 1024ULL
        || out->section_count == 0 || out->section_count > PRISMIO_PLIB_SECTIONS_MAX) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s has an invalid PLIB header", path);
        fclose(file);
        return NULL;
    }
    char module[256];
    if (fread(module, 1, out->module_len, file) != out->module_len) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s is truncated before its module name", path);
        fclose(file);
        return NULL;
    }
    module[out->module_len] = '\0';
    if (strcmp(module, expected_module) != 0) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s contains module %s, expected %s", path, module, expected_module);
        fclose(file);
        return NULL;
    }
    return file;
}

// `length` bytes at the stream's position, as an owned Prismio string; "" with
// prismio_plib_error set when the file ends first.
static char* plib_read_text(FILE* file, const char* path, unsigned long long length,
                            const char* what) {
    char* text = (char*)rt_base_alloc((size_t)length + 1);
    if (!text || fread(text, 1, (size_t)length, file) != length) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s is truncated in its %s", path, what);
        if (!text) return plib_empty();
        text[0] = '\0';
        return text;
    }
    text[length] = '\0';
    return text;
}

// The module's meta lines. Reads nothing else, and registers nothing.
char* compiler_plib_meta(const char* path, const char* expected_module) {
    PrismioPlibHeader header;
    FILE* file = plib_open(path, expected_module, &header);
    if (!file) return plib_empty();
    char* meta = plib_read_text(file, path, header.meta_len, "metadata");
    fclose(file);
    return meta;
}

// The module's source text. Registers nothing: reading a library to answer a question
// about it must not link it into the program (compiler_plib_import does that).
char* compiler_plib_interface(const char* path, const char* expected_module) {
    PrismioPlibHeader header;
    FILE* file = plib_open(path, expected_module, &header);
    if (!file) return plib_empty();
    if (fseek(file, (long)header.meta_len, SEEK_CUR) != 0) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s is truncated in its metadata", path);
        fclose(file);
        return plib_empty();
    }
    char* interface = plib_read_text(file, path, header.interface_len, "interface section");
    fclose(file);
    return interface;
}

// Whether the module carries code for the target this build is producing. 0 also when the
// file cannot be read, which importing it then reports.
int compiler_plib_covers_target(const char* path, const char* expected_module) {
    PrismioPlibHeader header;
    FILE* file = plib_open(path, expected_module, &header);
    if (!file) return 0;
    PrismioPlibSection* sections =
        (PrismioPlibSection*)calloc(header.section_count, sizeof(PrismioPlibSection));
    unsigned long long end = 0;
    unsigned long long start = (unsigned long long)PRISMIO_PLIB_HEADER + header.module_len
        + header.meta_len + header.interface_len;
    int covered = 0;
    if (sections && plib_read_sections(file, path, start, header.section_count, sections, &end) == 0) {
        const char* triple = ir_target_is_explicit() ? ir_target_triple() : "";
        for (unsigned i = 0; i < header.section_count; i++) {
            covered = covered || strcmp(sections[i].triple, triple) == 0;
        }
    }
    tmp_free(sections);
    fclose(file);
    return covered;
}

// An import: the interface for the frontend, and the module's code recorded so that the
// build links it.
char* compiler_plib_import(const char* path, const char* expected_module) {
    PrismioPlibHeader header;
    FILE* file = plib_open(path, expected_module, &header);
    if (!file) return plib_empty();
    if (fseek(file, (long)header.meta_len, SEEK_CUR) != 0) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s is truncated in its metadata", path);
        fclose(file);
        return plib_empty();
    }
    char* interface = plib_read_text(file, path, header.interface_len, "interface section");
    if (prismio_plib_error[0]) {
        fclose(file);
        return interface;
    }

    PrismioPlibSection* sections =
        (PrismioPlibSection*)calloc(header.section_count, sizeof(PrismioPlibSection));
    unsigned long long end = 0;
    unsigned long long start = (unsigned long long)PRISMIO_PLIB_HEADER + header.module_len
        + header.meta_len + header.interface_len;
    int failed = !sections
        || plib_read_sections(file, path, start, header.section_count, sections, &end) != 0;
    if (!sections) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "out of memory reading %s", path);
    }
    if (!failed && (fseek(file, 0, SEEK_END) != 0
                    || (unsigned long long)ftell(file) != end)) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "%s is truncated or has trailing data", path);
        failed = 1;
    }
    fclose(file);
    if (failed) {
        tmp_free(sections);
        interface[0] = '\0';
        return interface;
    }

    for (int i = 0; i < prismio_plib_count; i++) {
        if (strcmp(prismio_plibs[i].module, expected_module) == 0) {
            tmp_free(sections);
            return interface;
        }
    }
    if (prismio_plib_count >= PRISMIO_PLIB_MAX) {
        snprintf(prismio_plib_error, sizeof(prismio_plib_error),
                 "more than %d compiled modules were imported", PRISMIO_PLIB_MAX);
        tmp_free(sections);
        interface[0] = '\0';
        return interface;
    }

    PrismioPlib* entry = &prismio_plibs[prismio_plib_count++];
    entry->module = (char*)malloc(strlen(expected_module) + 1);
    entry->path = (char*)malloc(strlen(path) + 1);
    strcpy(entry->module, expected_module);
    strcpy(entry->path, path);
    entry->sections = sections;
    entry->section_count = (int)header.section_count;
    return interface;
}

char* compiler_plib_error(void) {
    char* copy = (char*)rt_base_alloc(strlen(prismio_plib_error) + 1);
    strcpy(copy, prismio_plib_error);
    return copy;
}

// Forgets every compiled module imported so far. One process builds every target of a
// project, and a target merged the libraries of the ones before it.
void compiler_plib_reset(void) {
    for (int i = 0; i < prismio_plib_count; i++) {
        tmp_free(prismio_plibs[i].module);
        tmp_free(prismio_plibs[i].path);
        tmp_free(prismio_plibs[i].sections);
        memset(&prismio_plibs[i], 0, sizeof(prismio_plibs[i]));
    }
    prismio_plib_count = 0;
}

int compiler_plib_module_registered(const char* module) {
    for (int i = 0; i < prismio_plib_count; i++) {
        if (strcmp(prismio_plibs[i].module, module) == 0) return 1;
    }
    return 0;
}

static int is_runtime_variant(const char* name, int verify) {
    size_t n = strlen(name);
    if (n < 3 || strcmp(name + n - 3, ".bc") != 0) return 0;
    int verifying = n >= 10 && strcmp(name + n - 10, ".verify.bc") == 0;
    return verifying == (verify != 0);
}

static int target_is_wasm(void) {
    return ir_target_is_explicit() && strncmp(ir_target_triple(), "wasm", 4) == 0;
}

int compiler_is_freestanding(void);

// A hosted WebAssembly program, run by a WASI host rather than by JavaScript.
static int target_is_wasi(void) {
    return !compiler_is_freestanding() && target_is_wasm() && strstr(ir_target_triple(), "wasi") != NULL;
}

#ifdef _WIN32
#define PRISMIO_EXE_SUFFIX ".exe"
#else
#define PRISMIO_EXE_SUFFIX ""
#endif

// Every runtime bitcode module in the toolchain's `lib/runtime/` (or, for a named target,
// `lib/runtime/<triple>/`), in byte order of their names so two machines merge them alike.
// Each module ships twice, plain and `--verify`, so one half without the other is a broken
// installation rather than a module that does not exist. Returns how many, or 0 having
// reported what is missing.
static int find_runtime_bitcode(char paths[][1024], int verify) {
    static const char* relative_dirs[] = { ".", "..", NULL };
    char relative[512];
    if (ir_target_is_explicit()) {
        snprintf(relative, sizeof(relative), "lib/runtime/%s", ir_target_triple());
    } else {
        snprintf(relative, sizeof(relative), "lib/runtime");
    }

    int count = 0;
    int incomplete = 0;
    char* compiler_dir = prismio_executable_directory();
    for (int d = 0; compiler_dir && relative_dirs[d] && count == 0 && !incomplete; d++) {
        char directory[1024];
        snprintf(directory, sizeof(directory), "%s%c%s%c%s", compiler_dir, PRISMIO_PATH_SEP,
                 relative_dirs[d], PRISMIO_PATH_SEP, relative);
        int entries = fs_list_begin(directory);
        for (int i = 0; i < entries && count < PRISMIO_RUNTIME_MODULE_MAX; i++) {
            char* name = fs_list_name(i);
            if (is_runtime_variant(name, verify)) {
                snprintf(paths[count++], 1024, "%s%c%s", directory, PRISMIO_PATH_SEP, name);
            } else if (is_runtime_variant(name, !verify)) {
                int stem = (int)strlen(name) - (verify ? 3 : 10);
                char wanted[1024];
                snprintf(wanted, sizeof(wanted), "%s%c%.*s%s.bc", directory, PRISMIO_PATH_SEP,
                         stem, name, verify ? ".verify" : "");
                if (!file_exists(wanted)) {
                    fprintf(stderr,
                            "ERROR: Prismio installation is incomplete or corrupted.\n"
                            "       Missing runtime module: %s/%.*s%s.bc\n"
                            "       Reinstall Prismio and try again.\n",
                            relative, stem, name, verify ? ".verify" : "");
                    incomplete = 1;
                }
            }
            rt_free(name);
        }
        fs_list_end();
    }
    if (compiler_dir) rt_free(compiler_dir);
    if (count == 0 && !incomplete && ir_target_is_explicit()) {
        // A toolchain carries a runtime only for the targets it was packaged with, so
        // nothing is damaged and reinstalling the same one would not help.
        fprintf(stderr,
                "ERROR: this toolchain has no runtime for target `%s`.\n"
                "       Missing runtime module: %s/*.bc\n"
                "       A runtime for another target is added when a toolchain is packaged\n"
                "       (tools/package.py --target <triple> --sysroot <triple>=<path>).\n",
                ir_target_triple(), relative);
        if (target_is_wasm()) {
            fprintf(stderr,
                    "       A WebAssembly module needs none: build it with --freestanding.\n");
        }
    } else if (count == 0 && !incomplete) {
        fprintf(stderr,
                "ERROR: Prismio installation is incomplete or corrupted.\n"
                "       Missing runtime module: %s/*.bc\n"
                "       Reinstall Prismio and try again.\n",
                relative);
    }
    return incomplete ? 0 : count;
}

// Content hashing, not timestamps: a checkout, a copy or a touch all move mtimes
// without changing code, and mtime comparison across machines is unreliable.
// FNV-1a is implemented here rather than shelling out to shasum/certutil so the
// check has no external dependency and gives identical results on every platform.
#define PRISMIO_FNV_OFFSET 1469598103934665603ULL
#define PRISMIO_FNV_PRIME  1099511628211ULL

static unsigned long long fnv1a_bytes(unsigned long long hash, const unsigned char* data) {
    for (const unsigned char* p = data; *p; p++) {
        // Normalize line endings so a CRLF checkout hashes the same as an LF one.
        if (*p == '\r') continue;
        hash ^= (unsigned long long)(*p);
        hash *= PRISMIO_FNV_PRIME;
    }
    return hash;
}

// The same hash over bytes that are not text. Neither of the two things the
// function above does to text is right for a binary: it stops at the first NUL,
// and it drops every 0x0D. An executable hashed that way would compare equal to
// a different executable that differs only in a carriage-return byte, and would
// ignore everything past its first zero -- which for a Mach-O or PE image is
// almost all of it.
static unsigned long long fnv1a_raw(unsigned long long hash,
                                    const unsigned char* data, size_t size) {
    for (size_t i = 0; i < size; i++) {
        hash ^= (unsigned long long)data[i];
        hash *= PRISMIO_FNV_PRIME;
    }
    return hash;
}

// Whether this process may name its objects for `exe_file` without its pid in them.
//
// **A link records where its inputs were**: with debug info a Mach-O executable names every
// object by path, so a pid in the name made two builds of one program differ. The name is
// therefore fixed -- and only one process may hold it for one output at a time. The lock is
// released when the process ends, so a killed build leaves nothing to clean up; a second
// build of the same output at the same moment keeps the pid-qualified names it had before.
static int claim_object_names(const char* exe_file) {
#ifdef _WIN32
    // link.exe is passed /Brepro and records no object name in the image.
    (void)exe_file;
    return 0;
#else
    static unsigned long long held_key = 0;
    static int held = -1;

    char cwd[4096];
    unsigned long long key = PRISMIO_FNV_OFFSET;
    if (exe_file[0] != '/' && getcwd(cwd, sizeof(cwd))) {
        key = fnv1a_bytes(key, (const unsigned char*)cwd);
        key = fnv1a_bytes(key, (const unsigned char*)"/");
    }
    key = fnv1a_bytes(key, (const unsigned char*)exe_file);
    if (held >= 0 && held_key == key) return 1;

    // Not under TMPDIR: two builds with different TMPDIRs must still see each other.
    char directory[64];
    snprintf(directory, sizeof(directory), "/tmp/prismio-locks-%lu", (unsigned long)getuid());
    PRISMIO_MKDIR(directory);
    char path[128];
    snprintf(path, sizeof(path), "%s/%016llx.lock", directory, key);
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return 0;
    }
    if (held >= 0) close(held);
    held = fd;
    held_key = key;
    return 1;
#endif
}

static char* compiler_temp_obj_path(const char* exe_file, const char* role) {
    char suffix[96];
    if (claim_object_names(exe_file)) {
        snprintf(suffix, sizeof(suffix), "%s.obj", role);
    } else {
        snprintf(suffix, sizeof(suffix), "%s-%d.obj", role, PRISMIO_GETPID());
    }
    return compiler_temp_path(exe_file, suffix);
}

// Hash of the sources that make up the runtime bitcode modules, in table order. Returns a malloc'd
// 16-digit hex string, or an empty string when the sources are not on disk (a
// normal installed toolchain, where there is nothing to compare against).
static char* seam_string(const char* text) {
    size_t n = strlen(text) + 1;
    char* copy = (char*)rt_base_alloc(n);
    memcpy(copy, text, n);
    return copy;
}

// `compiler_record_inputs`: the list a project build's record is made from
// (src/project/fresh.psm), one `<kind> <path>` line per thing the driver reads.
static char* g_input_list = NULL;

void compiler_record_inputs(const char* list) {
    tmp_free(g_input_list);
    g_input_list = NULL;
    if (!list || !list[0]) return;
    size_t n = strlen(list) + 1;
    g_input_list = (char*)malloc(n);
    if (g_input_list) memcpy(g_input_list, list, n);
}

static void record_input(const char* kind, const char* path) {
    if (!g_input_list) return;
    FILE* file = fopen(g_input_list, "ab");
    if (!file) return;
    fprintf(file, "%s %s\n", kind, path);
    fclose(file);
}

char* compiler_runtime_source_hash(void) {
    unsigned long long hash = PRISMIO_FNV_OFFSET;
    char path[1024];
    int hashed = 0;

    for (int i = 0; i < PRISMIO_TOOLCHAIN_FILE_COUNT; i++) {
        if (!find_toolchain_source(path, sizeof(path), prismio_toolchain_files[i].name)) {
            char* empty = (char*)rt_base_alloc(1);
            empty[0] = '\0';
            return empty;
        }

        record_input("file", path);
        char* text = read_file(path);
        if (!text) {
            char* empty = (char*)rt_base_alloc(1);
            empty[0] = '\0';
            return empty;
        }

        // Fold the file name in too, so moving code between files is detected.
        hash = fnv1a_bytes(hash, (const unsigned char*)prismio_toolchain_files[i].name);
        hash = fnv1a_bytes(hash, (const unsigned char*)text);
        rt_free(text);
        hashed++;
    }

    char* result = (char*)rt_base_alloc(32);
    if (hashed == 0) {
        result[0] = '\0';
    } else {
        snprintf(result, 32, "%016llx", hash);
    }
    return result;
}

// The hash recorded beside the installed libraries when they were packaged.
// Empty when there is no installed toolchain or it predates hash recording.
char* compiler_installed_runtime_hash(void) {
    char path[1024];
    if (!find_in_lib_dir(path, sizeof(path), "runtime.hash")) {
        char* empty = (char*)rt_base_alloc(1);
        empty[0] = '\0';
        return empty;
    }

    record_input("file", path);
    char* text = read_file(path);
    if (!text) {
        char* empty = (char*)rt_base_alloc(1);
        empty[0] = '\0';
        return empty;
    }

    // Trim trailing whitespace the sidecar may have picked up.
    for (int i = (int)strlen(text) - 1; i >= 0; i--) {
        if (text[i] == '\n' || text[i] == '\r' || text[i] == ' ' || text[i] == '\t') {
            text[i] = '\0';
        } else {
            break;
        }
    }
    return text;
}

// Through execute_command rather than `system` directly, for Windows: `system`
// runs `cmd /c <line>`, and when the line starts with a quote cmd strips the
// first and the last one -- so `"C:\\...\\clang.exe" ... "out.o"` became a broken
// path, reported as "The filename, directory name, or volume label syntax is
// incorrect" by `prismio bootstrap` on CI. execute_command wraps the line in
// `cmd /S /C "..."`, which strips exactly the pair it added. On POSIX the two
// are the same call.
static int run_build_command(const char* command) {
    return execute_command(command);
}

// Per-stage wall-clock, on stderr, when PRISMIO_BUILD_TRACE is set.
//
// The cold-compile regression this exists for was recorded in TODO as a
// whole-build ratio -- "19-28% with PRISMIO_OBJ_CACHE=0" -- which names no stage,
// so every attempt to close it would have been a guess checked by re-timing the
// whole build. Wall clock rather than clock(): every expensive stage below is a
// child process, and clock() counts none of them.
static double build_trace_ms(void) {
#ifdef _WIN32
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart * 1000.0 / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
#endif
}

static int build_trace_enabled(void) {
    const char* v = getenv("PRISMIO_BUILD_TRACE");
    return v && v[0] != '\0' && !(v[0] == '0' && v[1] == '\0');
}

static void build_trace_stage(const char* stage, double t0) {
    if (!build_trace_enabled()) return;
    fprintf(stderr, "[build trace] %-24s %8.1f ms\n", stage, build_trace_ms() - t0);
}

// SPEC 7.3's `--verify`, as seen from the build.
//
// Codegen swaps the allocator and deallocator *names* and changes nothing else.
// That covers everything ir_alloc_object handed out and nothing else -- but AIF
// Level 4 made strings and lists affine, and those are allocated inside
// lang_runtime.c, past the seam. Their release would then be a pointer the
// accounting never saw, which reads as a violation on every string a program
// drops.
//
// So a verify build compiles the runtime from source with PRISMIO_AIF_VERIFY
// defined, which points its own allocator at the same shims. That keeps both
// ends of every pairing on the same side of the swap, and it keeps the property
// worth having: the *generated code* is byte-identical either way.
static int g_verify_mode = 0;

void compiler_set_verify_mode(int on) { g_verify_mode = on ? 1 : 0; }

// `-g`, as seen from the build. The DWARF itself is built by the backend and
// travels inside the .ll; this flag is the two things the *driver* has to do
// differently once it is there.
//
// **-O0 for the program object.** The rest of this file argues for -O2 and the
// measurements behind it stand, but they are measurements of speed, and -g is a
// request for a different thing. At -O2 a Prismio local is promoted out of its
// stack slot in the first hundred milliseconds of the pipeline, and every
// question a debugger can then answer about it is "optimized out". LLVM does not
// lie in that state -- it drops locations rather than keeping stale ones -- so
// the result is not wrong, it is empty, and an empty debugger is what a user
// would report as "-g does not work". Someone who wants both can still ask:
// `prismio build x.psm -O2 -g` runs the IR pipeline inside the compiler and the
// compile unit records isOptimized, so the debugger says so.
//
// **dsymutil on Darwin.** Mach-O keeps DWARF in the object file and puts only a
// debug map in the executable, so `delete_file(program_obj)` below -- which has
// always run -- would take the debug info with it. dsymutil walks the map and
// copies the DWARF into a .dSYM bundle beside the binary, which is where lldb
// looks. On ELF the linker copies the sections into the executable itself and
// there is nothing to do. This is why -g on macOS was not simply "emit the
// metadata": everything downstream of the metadata was already deleting it.
static int g_debug_info = 0;

void compiler_set_debug_info(int on) { g_debug_info = on ? 1 : 0; }

int ir_requested_opt_level(void);
const char* ir_opt_level_flag(int level);

// The level the program's object step runs at: the -O flag when one was given,
// otherwise 3, or 0 for -g. An explicit `-O2 -g` is optimised and debuggable.
static int program_opt_level(void) {
    int requested = ir_requested_opt_level();
    if (requested >= 0) return requested;
    return g_debug_info ? 0 : 3;
}

// Cross-compilation
// The triple is not stored here: llvm-api-backend.c already holds it, because
// that is where LLVM answered the question, and a second copy is a second thing
// that can be stale. This file asks.
// The sysroot is stored here, and is not part of the target record, because it
// is not a property of the triple -- it is where *this machine* keeps the SDK
// for it. Two hosts building the same target legitimately pass different paths,
// and the compiler has no business guessing either one: an SDK it picked itself
// is exactly the kind of "helpfully wrong" that produces a link error someone
// spends an afternoon on.

static char g_sysroot[1024] = "";

void compiler_set_sysroot(const char* path) {
    snprintf(g_sysroot, sizeof(g_sysroot), "%s", path ? path : "");
}

// The clang flags that name the target: either "" or a string ending in a
// space, so a caller can always paste it straight in front of the rest of the
// command. "" is the host case, where clang goes on defaulting exactly as it
// always has and every existing build is byte-for-byte unaffected.
//
// Returned in a caller-owned buffer rather than a static one: it goes into the
// object cache key, and a key built from a buffer a later call can rewrite is a
// key that describes the wrong compile.
static char* target_clang_flags(void) {
    const char* triple = ir_target_is_explicit() ? ir_target_triple() : "";
    int has_sysroot = g_sysroot[0] != '\0';
    if (!triple[0] && !has_sysroot) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }

    char* q_sysroot = has_sysroot ? command_quote_arg(g_sysroot) : NULL;
    int len = (int)strlen(triple) + (q_sysroot ? (int)strlen(q_sysroot) : 0) + 64;
    char* out = (char*)malloc(len);
    snprintf(out, len, "%s%s%s%s%s%s",
             triple[0] ? "--target=" : "", triple, triple[0] ? " " : "",
             has_sysroot ? "-isysroot " : "", q_sysroot ? q_sysroot : "",
             has_sysroot ? " " : "");
    if (q_sysroot) rt_free(q_sysroot);
    return out;
}

// Whether the thing being produced is Mach-O. dsymutil is asked only of a build
// that will have a debug map to walk, and after cross-compilation that is a
// question about the *target*, not about the host this compiler is running on.
static int target_is_mach_o(void) {
    if (!ir_target_is_explicit()) {
#ifdef __APPLE__
        return 1;
#else
        return 0;
#endif
    }
    const char* t = ir_target_triple();
    return strstr(t, "apple") != NULL || strstr(t, "darwin") != NULL;
}

// Ordered native inputs for the next executable link. UMS owns their meaning;
// the driver owns shell-safe spelling. Keeping this as arguments rather than a
// raw flags string means a manifest value can never become a second command or
// smuggle in an unrelated driver option.
//
// Each input is kept twice: spelled for a clang/cc driver, and spelled for
// MSVC's link.exe, which is what links a Windows program (link_program_msvc).
// The two differ in exactly the two inputs that name something indirectly:
// `-lfoo` is `foo.lib`, and `-L dir` is `/LIBPATH:dir`.
static char* g_native_link_args = NULL;
static char* g_native_link_args_msvc = NULL;
static int g_native_link_has_framework = 0;
// A response file names arguments in a clang driver's spelling, which link.exe
// does not read, so a target with one links through the driver on Windows too.
static int g_native_link_needs_driver = 0;
// An object, archive or response file the target links. Code in it may call the
// program's functions by name, which is what keeps them external
// (program_is_closed).
static int g_native_link_has_code = 0;

// Native code a target brings: `native { ... }`, `runtime` and `exportDynamic`.
//
// A target may compile C sources of its own and link them into the program -- a
// codec, a binding to a system library, or the case that made this general: the
// Prismio compiler, which is an ordinary Prismio program whose runtime and
// backend are written in C. Nothing here knows which program it is building. The
// manifest names the sources, include directories, defines, flags and response
// files; the driver compiles each source with the toolchain's clang and links
// the objects in declaration order. See compile_native_sources.
static char** g_native_sources = NULL;
static int g_native_source_count = 0;
static int g_native_source_cap = 0;
// Every compile flag the target declared, quoted, in declaration order.
static char* g_native_flags = NULL;
// The response files among those flags, so the object cache can key on what
// they say rather than only on their names.
static char** g_native_flag_files = NULL;
static int g_native_flag_file_count = 0;
static int g_native_flag_file_cap = 0;
// Whether the installed runtime bitcode is merged into the program. A target
// that declares `runtime = "none"` provides every runtime symbol itself.
static int g_installed_runtime = 1;
// Whether the executable's own symbols are visible to code it loads at run time.
static int g_export_dynamic = 0;
// `--freestanding`: no operating system under the program. The installed runtime
// is not merged (it is libc code), and the link takes no C library, no startup
// files and no `-lm`/`-lpthread`; the program's own native sources and link
// arguments supply the entry point and the linker script. Not reset by
// compiler_link_reset, which is per target and this is per command line.
static int g_freestanding = 0;
// Whether a freestanding program imported a `std` module over `Vec` or `String`,
// said by the import resolver (src/driver/imports.psm). Only then does the build
// merge the freestanding runtime and link libc.c, so a kernel that imports none
// links exactly what it did before either existed. Per target, like the link state.
static int g_freestanding_runtime = 0;
// For the one link in progress: the compiled native objects and the export
// flags, quoted, set by compiler_build_executable around link_program_object.
static const char* g_link_extra = "";
// How many of the program's codegen partitions beyond its first object
// g_link_extra names, for link_with_cached_ld to put back in its line.
static int g_link_partitions = 0;

static void free_string_list(char*** items, int* count, int* cap) {
    for (int i = 0; i < *count; i++) tmp_free((*items)[i]);
    tmp_free(*items);
    *items = NULL;
    *count = 0;
    *cap = 0;
}

static int push_string(char*** items, int* count, int* cap, const char* value) {
    if (*count == *cap) {
        int grown = *cap ? *cap * 2 : 8;
        char** bigger = (char**)tmp_realloc(*items, (size_t)grown * sizeof(char*));
        if (!bigger) return 1;
        *items = bigger;
        *cap = grown;
    }
    size_t n = strlen(value ? value : "") + 1;
    char* copy = (char*)malloc(n);
    if (!copy) return 1;
    memcpy(copy, value ? value : "", n);
    (*items)[(*count)++] = copy;
    return 0;
}

void compiler_link_reset(void) {
    tmp_free(g_native_link_args);
    g_native_link_args = NULL;
    tmp_free(g_native_link_args_msvc);
    g_native_link_args_msvc = NULL;
    g_native_link_has_framework = 0;
    g_native_link_needs_driver = 0;
    g_native_link_has_code = 0;
    free_string_list(&g_native_sources, &g_native_source_count, &g_native_source_cap);
    tmp_free(g_native_flags);
    g_native_flags = NULL;
    free_string_list(&g_native_flag_files, &g_native_flag_file_count, &g_native_flag_file_cap);
    g_installed_runtime = 1;
    g_export_dynamic = 0;
    g_freestanding_runtime = 0;
}

static int append_quoted_argument(char** args, const char* argument) {
    char* quoted = command_quote_arg(argument ? argument : "");
    if (!quoted) return 1;

    size_t old_len = *args ? strlen(*args) : 0;
    size_t quoted_len = strlen(quoted);
    char* grown = (char*)tmp_realloc(*args, old_len + quoted_len + 2);
    if (!grown) {
        rt_free(quoted);
        return 1;
    }
    *args = grown;
    grown[old_len] = ' ';
    memcpy(grown + old_len + 1, quoted, quoted_len + 1);
    rt_free(quoted);
    return 0;
}

static int append_joined_argument(char** args, const char* prefix, const char* value,
                                  const char* suffix) {
    size_t len = strlen(prefix) + strlen(value ? value : "") + strlen(suffix) + 1;
    char* argument = (char*)malloc(len);
    if (!argument) return 1;
    snprintf(argument, len, "%s%s%s", prefix, value ? value : "", suffix);
    int result = append_quoted_argument(args, argument);
    tmp_free(argument);
    return result;
}

static int compiler_link_append_argument(const char* argument) {
    return append_quoted_argument(&g_native_link_args, argument)
        || append_quoted_argument(&g_native_link_args_msvc, argument);
}

static int has_suffix_ignoring_case(const char* text, const char* suffix) {
    size_t n = strlen(text), m = strlen(suffix);
    if (n < m) return 0;
    for (size_t i = 0; i < m; i++) {
        char a = text[n - m + i], b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

int compiler_link_library(const char* name) {
    const char* value = name ? name : "";
    return append_joined_argument(&g_native_link_args, "-l", value, "")
        || append_joined_argument(&g_native_link_args_msvc, "", value,
                                  has_suffix_ignoring_case(value, ".lib") ? "" : ".lib");
}

int compiler_link_search(const char* path) {
    return append_joined_argument(&g_native_link_args, "-L", path, "")
        || append_joined_argument(&g_native_link_args_msvc, "/LIBPATH:", path, "");
}

int compiler_link_file(const char* path) {
    g_native_link_has_code = 1;
    return compiler_link_append_argument(path);
}

int compiler_link_framework(const char* name) {
    g_native_link_has_framework = 1;
    if (compiler_link_append_argument("-framework") != 0) return 1;
    return compiler_link_append_argument(name);
}

int compiler_link_response_file(const char* path) {
    g_native_link_needs_driver = 1;
    g_native_link_has_code = 1;
    return append_joined_argument(&g_native_link_args, "@", path, "")
        || append_joined_argument(&g_native_link_args_msvc, "@", path, "");
}

int compiler_native_source(const char* path) {
    return push_string(&g_native_sources, &g_native_source_count, &g_native_source_cap, path);
}

int compiler_native_include(const char* directory) {
    return append_joined_argument(&g_native_flags, "-I", directory, "");
}

int compiler_native_define(const char* definition) {
    return append_joined_argument(&g_native_flags, "-D", definition, "");
}

int compiler_native_flag(const char* flag) {
    return append_quoted_argument(&g_native_flags, flag);
}

int compiler_native_response_file(const char* path) {
    return push_string(&g_native_flag_files, &g_native_flag_file_count,
                       &g_native_flag_file_cap, path)
        || append_joined_argument(&g_native_flags, "@", path, "");
}

void compiler_set_installed_runtime(int on) { g_installed_runtime = on ? 1 : 0; }
void compiler_set_freestanding(int on) { g_freestanding = on ? 1 : 0; }
int compiler_is_freestanding(void) { return g_freestanding; }

void compiler_use_freestanding_runtime(void) { g_freestanding_runtime = 1; }

// One linker argument as written, for `--link-arg`. The same list a manifest's
// `link { }` block feeds, so the order is the order given. Not counted as linked
// code (compare compiler_link_file): `-T kernel.ld` adds no symbol a Prismio
// function could be called through, so it does not stop `program_is_closed`.
int compiler_link_flag(const char* flag) {
    return compiler_link_append_argument(flag);
}
void compiler_set_export_dynamic(int on) { g_export_dynamic = on ? 1 : 0; }

static int compiler_link_inputs_supported(void) {
    if (g_native_link_has_framework && !target_is_mach_o()) {
        fprintf(stderr,
                "ERROR: framework(...) is available only when building a Mach-O target.\n");
        return 0;
    }
    return 1;
}

// LAYOUT 3.2. A workload driver calls rt_profile_*, and an *installed*
// runtime.lib may predate them -- it is a binary someone built at some point,
// and this feature is newer than some of those points. The link then fails on
// six symbols and W2 turns it into a fallback, so the effect is a workload that
// silently never runs on exactly the machines where the toolchain was installed
// rather than built.
//
// This is the same shape as the verify flag above and is here for the same
// reason: a build mode whose object code needs something the installed library
// cannot be assumed to contain must compile the runtime itself. It differs in
// one way worth stating -- verify compiles from source to change the runtime's
// *behaviour*, this one only to guarantee its *vintage*. Nothing is defined and
// the generated code is unaffected.
//
static int g_workload_mode = 0;

void compiler_set_workload_mode(int on) { g_workload_mode = on ? 1 : 0; }

// IR -> object.
//
// This was `llc <ir> -filetype=obj` for a long time, and that ran the *codegen*
// pipeline only -- isel, scheduling, register allocation. llc does not run the
// IR pipeline, so mem2reg, SROA, GVN, LICM, inlining and vectorisation never
// touched a user program: every local stayed a stack slot and every field read
// was reloaded. Measured at 1.4x-3.0x across the retired corpus (RESULTS-xlang 3.1).
//
// clang runs both pipelines in one process, is already required for the link,
// and takes .ll directly -- which is why compiler_temp_ir_path spells the
// suffix `.ll`. It also drops llc from the user-build path entirely.
//
// -O2 rather than -O3: measured across the corpus, -O3 lands between 0.98x and
// 1.03x of -O2, which is noise, and costs the same compile time
// (aif/evidence/xlang/optlevel.py). -flto is speed-neutral too and worth ~15%
// of binary size, but needs linker plugin support that is not portable enough
// to make a default.
// Both live in the object-cache section below and are used here: the curated
// module is cached on the same key shape and in the same directory as the
// toolchain objects, because it is the same kind of thing -- a build product of
// the runtime sources that no program-specific input can change.
static char* object_cache_dir(void);
static char* object_cache_temp_path(const char* entry);
static int object_cache_disabled(void);
static int object_cache_trace(void);

// M1.1 -- the curated inlinable module
// Every container access in a Prismio loop is a `bl` into the separately
// compiled C runtime, and the optimiser cannot see through it. Measured, that
// seam is worth 1.03x-2.31x across the corpus and 2.00x on g2_tuned
// (aif/evidence/RESULTS-M1-lto.md).
// The fix is Swift's `@inlinable` spelled at IR level: take the hot container
// ops out of the runtime's own IR, rewrite their linkage to
// `available_externally` -- the body is visible to the inliner but emits no
// code -- and link that module into the program's before -O2. Calls that do not
// get inlined still resolve to the runtime archive's copy, so nothing is
// defined twice and the ordinary native link is unchanged.
// **Why not -flto.** It was measured and it does not work here without more
// machinery, for a reason worth recording: the backend emits program functions
// carrying no target attributes at all, while clang stamps `target-cpu` and a
// 33-entry `target-features` on every runtime function, so the LTO inliner
// answers `cost=never: conflicting attributes` before it ever prices the call.
// Making that match needs the *exact* string clang used -- a superset fails, a
// newer CPU fails, and LLVMGetHostCPUName() answers a different chip than clang
// picks on this host. Merging sidesteps all of it, because `clang -O2` on the
// merged module fills its own defaults into the attribute-less functions, and
// does so self-consistently under --target since one invocation supplies both
// halves. The merge is also faster to compile (1.18x against -flto's 1.21x and
// a whole-runtime merge's 1.88x) and needs no linker plugin.
// **The curated set is not a list of whatever looked hot.** A function may be
// curated only if every symbol its body references is *exported* by the runtime
// object. A `static` in lang_runtime.c is absent from that object's symbol
// table, so inlining a body that reads one produces a program referencing a
// symbol nothing defines, and the link fails with "Undefined symbols ...
// _arena_alloc_slot". That is a reproduced failure, not a worry.
// `run_curated_closure_test` asserts the property rather than trusting it.
// `list_push` is the case worth knowing about, because it failed the rule twice
// over and both halves had to be fixed:
//   1. *It referenced three `static`s* -- rt_arena_hint, arena_depth and
//      arena_alloc_slot, all reached through rt_alloc on the growth path.
//   2. *It was too big to inline anyway.* The inliner priced it at cost=675
//      against a threshold of 225 and declined at every site, so adding it to
//      this list changed nothing at all: the emitted call counts were identical
//      with and without it, and the timing differences between those two builds
//      were pure measurement noise.
// Outlining the growth half into `list_push_grow` fixes both at once -- it takes
// the three statics with it, and it drops the remaining fast path from 227 IR
// lines to 69. See the comment on list_push_grow in lang_runtime.c.
// **`list_get_inline` was missing and it is the one codegen actually calls.**
// M1.1 curated `list_get`; M4.2 then added the `_inline` family and taught
// `inlineOpName` (src/ir/expr.psm) to emit those instead wherever the element
// type is statically flat -- and this list was not updated with it. So every
// corpus program with a flat element list paid a real `bl` per element access,
// through a five-line function, with the seam this whole mechanism exists to
// remove sitting right back in the hot loop. g4's movement system was two calls
// per iteration and no vectorization at all.
//
// It satisfies the closure rule trivially: its body references no symbols, only
// fields of RtList.
//
// **Its two struct siblings remain absent by measurement.** Curating
// `list_set_inline` and `list_push_inline` was 0.999x on the corpus for +3.1%
// compiler time, so their waiver is a result rather than an implementation gap.
// **`rt_free` is absent for the same reason, and it was tried.** Codegen emits it
// for every release, so it looked like the obvious next entry; curating it does
// inline the gate into the caller and remove a call per release, and it moved
// nothing. `tokenization` 1.67x against 1.72x uncurated and `tree_traversal`
// 0.953x against 0.960x are both inside this suite's noise. The cost that shows
// on a bulk-free shape is the gate's own load and branch, which inlining keeps;
// only a release that carries the block's size could drop it, and that is an ABI
// change rather than a curation one. Curating it also needs three of
// lang_runtime.c's `static`s exported to satisfy the closure rule, which is real
// surface for no measured gain.
// **`list_get_inline_scalar` belongs here for the same reason and by the same
// test.** It is what codegen emits for every read of a scalar-element list, and
// it satisfies the closure rule as trivially as `list_get_inline` does: its body
// calls nothing, and touches only fields of RtList. Left out, a `List<Int>` read
// pays a real `bl` per element -- measured at **8.9x** on a read loop, which is
// the whole of what putting scalars inline was supposed to buy.
//
// Its scalar write siblings are curated too. `scalar_store` folds into their
// bodies; representation fallback and growth cross the runtime boundary through
// exported
// `list_push_inline_scalar_slow`. That mirrors `list_push_grow`: the copied fast
// path stays cheap enough to inline and no arena-allocation static leaks into a
// program module.
//
// **The `List<String>` accessors are here for the same reason as the scalar
// ones**: they are what codegen emits for every element read and write of a
// String list, and a real `bl` per read is the cost the pair representation
// exists to remove. Growth, view copies and the boxed fallback cross the
// boundary through the exported `list_push_str_slow` and `list_set_str_slow`.
static const char* const PRISMIO_CURATED_OPS[] = {
    "list_get", "list_get_inline", "list_get_inline_scalar",
    "list_set_inline_scalar", "list_push_inline_scalar", "list_set", "list_len",
    "list_set_elem_owner", "list_set_elem_releaser",
    "rc_retain", "rc_release", "list_push",
    "list_str_data", "list_str_word", "list_push_str", "list_set_str",
    "data_view_check_index", "data_view_column", "data_view_len",
    "mem_bytes_data", "mem_bytes_address",
    // The compiler walks its syntax tree through these: a null test and identity casts, each a single instruction.
    // Left out they are calls, and `semaFindAssocConst`, `monoFindTrait` and the other linear searches made two per
    // node, about a third of a self-build.
    "ptr_null", "ptr_is_null", "ptr_to_node", "node_to_ptr", "ptr_to_token", "token_to_ptr", "ptr_to_type",
    "type_to_ptr",
};
#define PRISMIO_CURATED_OP_COUNT \
    ((int)(sizeof(PRISMIO_CURATED_OPS) / sizeof(PRISMIO_CURATED_OPS[0])))
// The cache also depends on transformations performed by ir_curate_module,
// which are not bytes in lang_runtime.c. Bump this whenever that curation
// policy changes; M4.3c added invariant ready-view loads and exposed that the
// old key could otherwise reuse a semantically older curated module forever.
#define PRISMIO_CURATED_SCHEMA "curated-v10-string-literals"

// On by default after the curated-module path became part of the ordinary
// Windows/Linux/macOS suite. `0` remains the measurement and emergency opt-out:
// the same compiler can still produce the old separate-runtime build without a
// revert, which is useful both for attribution and for diagnosing a toolchain.
static int inline_runtime_enabled(void) {
    const char* v = getenv("PRISMIO_INLINE_RUNTIME");
    return !(v && v[0] == '0' && v[1] == '\0');
}

// A cold inline-runtime build already asks clang to parse and optimise
// lang_runtime.c into LLVM IR. Keep that raw module until the runtime object is
// requested later in the same build, so clang can lower it directly instead of
// parsing and optimising the same C translation unit a second time. This is a
// transient within one compiler process, never a cache entry and never shared
// between builds.
static char* g_curated_raw_ir = NULL;

static void discard_curated_raw_ir(void) {
    if (!g_curated_raw_ir) return;
    delete_file(g_curated_raw_ir);
    tmp_free(g_curated_raw_ir);
    g_curated_raw_ir = NULL;
}

// Produce the curated module, or NULL if it cannot be produced for any reason.
//
// NULL is always safe: the caller compiles exactly as it did before. That is the
// same contract object_cache_path has, and for the same reason -- an
// optimisation that can fail a build is worse than no optimisation.
//
// Cached on the content of lang_runtime.c plus the compile flags, because the
// module is a function of both and of nothing else in the program being built.
// It is therefore produced once per toolchain per target and reused by every
// subsequent build, which is what keeps the steady-state cost at one in-process module merge.
static char* build_curated_module(const char* target_flags) {
    discard_curated_raw_ir();
    char lr_source[1024];
    if (!find_toolchain_source(lr_source, sizeof(lr_source), "lang_runtime.c")) return NULL;

    char* text = read_file(lr_source);
    if (!text) return NULL;

    // --verify compiles the runtime with -DPRISMIO_AIF_VERIFY, so its IR
    // differs and a module built for one mode must not serve the other. Same
    // hazard the object cache guards, same fix.
    const char* verify = g_verify_mode ? "-DPRISMIO_AIF_VERIFY " : "";

    unsigned long long hash = PRISMIO_FNV_OFFSET;
    hash = fnv1a_bytes(hash, (const unsigned char*)PRISMIO_CURATED_SCHEMA);
    hash = fnv1a_bytes(hash, (const unsigned char*)target_flags);
    hash = fnv1a_bytes(hash, (const unsigned char*)verify);
    hash = fnv1a_bytes(hash, (const unsigned char*)text);
    for (int i = 0; i < PRISMIO_CURATED_OP_COUNT; i++) {
        hash = fnv1a_bytes(hash, (const unsigned char*)PRISMIO_CURATED_OPS[i]);
    }
    rt_free(text);

    char* dir = object_cache_dir();
    if (!dir) return NULL;
    if (ensure_directory_exists(dir) != 0) { rt_free(dir); return NULL; }

    char name[128];
    snprintf(name, sizeof(name), "curated-%016llx.ll", hash);
    char* entry = join_path(dir, name);
    rt_free(dir);
    if (!entry) return NULL;

    // PRISMIO_OBJ_CACHE=0 has to reach this cache too, and for the same reason
    // it exists for the objects: the key covers the source and the flags but
    // *not* the clang that turned one into the other, so an in-place toolchain
    // upgrade leaves a stale entry that nothing notices. A bypass that skipped
    // only half the build products would be a bypass that does not bypass.
    //
    // It also makes "cold build" mean the same thing here as everywhere else,
    // which is what the compile-time measurement depends on.
    int bypass = object_cache_disabled();
    if (bypass) {
        if (object_cache_trace()) fprintf(stderr, "[objcache off] curated\n");
    } else if (file_exists(entry)) {
        if (object_cache_trace()) fprintf(stderr, "[objcache hit] curated\n");
        return entry;
    } else if (object_cache_trace()) {
        fprintf(stderr, "[objcache miss] curated\n");
    }

    // Built to a pid-qualified sibling and renamed into place, never written at
    // the cache path directly -- two builds racing on one entry would otherwise
    // link a half-written module. See object_cache_temp_path.
    char* tmp_ll = object_cache_temp_path(entry);
    char* tmp_raw = NULL;
    int failed = 0;

    {
        size_t n = strlen(tmp_ll) + 16;
        tmp_raw = (char*)malloc(n);
        if (!tmp_raw) { failed = 1; }
        else snprintf(tmp_raw, n, "%s.raw.bc", tmp_ll);
    }

    char* q_src = failed ? NULL : command_quote_arg(lr_source);
    char* q_tmp = failed ? NULL : command_quote_arg(tmp_ll);
    char* q_raw = failed ? NULL : command_quote_arg(tmp_raw);

    if (!failed) {
        int len = (int)(strlen(q_src) + strlen(q_tmp) + strlen(q_raw)
                        + strlen(target_flags) + 256
                        + PRISMIO_CURATED_OP_COUNT * 64);
        char* command = (char*)malloc(len);
        if (!command) failed = 1;

        // 1. the runtime's own IR, at the same -O2 the runtime object is built
        //    with, so the bodies being inlined are the bodies that would have
        //    been called.
        //
        //    **Bitcode, not textual IR**, because this module is also what the
        //    runtime object is lowered from later in the build. Measured on this
        //    host: the bitcode round trip produces an object *byte-identical* to
        //    `clang -O2 -c lang_runtime.c`, and the textual one does not.
        if (!failed) {
            snprintf(command, len, "%s %s%s-O2 -Wno-deprecated-declarations -emit-llvm -c %s -o %s",
                     native_clang_command(), target_flags, verify, q_src, q_raw);
            double t0 = build_trace_ms();
            if (run_build_command(command) != 0) failed = 1;
            build_trace_stage("curated: runtime IR", t0);
        }

        tmp_free(command);
    }

    // 2. the curated ops out of it, in process. Everything else is reduced to a
    //    declaration and then dropped, which is what makes the module small
    //    enough that the merge costs 1.18x rather than the whole runtime's
    //    1.88x. Byte-identical to what `llvm-extract` produced when this was a
    //    shell-out, which is how the port was checked.
    if (!failed) {
        double t0 = build_trace_ms();
        if (ir_curate_module(tmp_raw, PRISMIO_CURATED_OPS,
                             PRISMIO_CURATED_OP_COUNT, tmp_ll) != 0) {
            failed = 1;
        }
        build_trace_stage("curated: extract", t0);
    }

    // A bypassed cache builds to the temporary and uses it in place; installing
    // it would repopulate the very entry the caller asked to skip.
    if (!failed && bypass) {
        rt_free(q_src); rt_free(q_tmp); rt_free(q_raw);
        g_curated_raw_ir = tmp_raw;
        tmp_raw = NULL;
        rt_free(entry);
        return tmp_ll;
    }

    if (!failed && fs_rename(tmp_ll, entry) != 0) {
        // A failed install is not a failed build: use the temporary this once
        // and pay for it again next time.
        rt_free(q_src); rt_free(q_tmp); rt_free(q_raw);
        g_curated_raw_ir = tmp_raw;
        tmp_raw = NULL;
        rt_free(entry);
        return tmp_ll;
    }

    rt_free(q_src); rt_free(q_tmp); rt_free(q_raw);

    if (failed) {
        if (tmp_raw) { delete_file(tmp_raw); tmp_free(tmp_raw); }
        delete_file(tmp_ll);
        tmp_free(tmp_ll);
        rt_free(entry);
        return NULL;
    }

    g_curated_raw_ir = tmp_raw;
    tmp_raw = NULL;
    tmp_free(tmp_ll);
    return entry;
}

// Merge the curated module into the program's, returning a path to the merged
// IR, or NULL to compile the program's IR unchanged.
static char* merge_curated_into_program(const char* ir_file, const char* target_flags) {
    char* curated = build_curated_module(target_flags);
    if (!curated) return NULL;

    size_t n = strlen(ir_file) + 32;
    char* merged = (char*)malloc(n);
    if (!merged) { rt_free(curated); return NULL; }
    snprintf(merged, n, "%s.merged.ll", ir_file);

    double t0 = build_trace_ms();
    int ok = ir_link_modules(ir_file, curated, merged) == 0;
    build_trace_stage("curated: merge", t0);
    rt_free(curated);

    if (!ok) {
        delete_file(merged);
        tmp_free(merged);
        return NULL;
    }
    return merged;
}

// `PRISMIO_CODEGEN=clang` restores the old route, for comparing the two. It is a
// measurement switch, not a supported mode: it needs the pinned clang.
static int codegen_uses_clang(void) {
    const char* v = getenv("PRISMIO_CODEGEN");
    return v && strcmp(v, "clang") == 0;
}

// `-mmacosx-version-min=<v> `, or "" -- the macOS version a build's objects are
// compiled for (ir_host_macos_version), for the clang that compiles its native C
// or links it. Without it clang uses its SDK's version, and an executable needs
// the newest macOS of any object in it. A host build on a Mac needs it, and so
// does a `--target` that names macOS without a version, which ir_emit_object
// fills in the same way; a triple with a version carries its own.
static void macos_min_flag(char* out, size_t size) {
    out[0] = '\0';
    int wants = 0;
    if (!ir_target_is_explicit()) {
#ifdef __APPLE__
        wants = !codegen_uses_clang();
#endif
    } else {
        const char* triple = ir_target_triple();
        size_t n = strlen(triple);
        wants = (n >= 6 && strcmp(triple + n - 6, "-macos") == 0) ||
                (n >= 7 && strcmp(triple + n - 7, "-macosx") == 0);
    }
    if (wants && ir_host_macos_version()[0]) {
        snprintf(out, size, "-mmacosx-version-min=%s ", ir_host_macos_version());
    }
}

// Whether every caller of the program's functions is in the merged module, so
// all but `main` can be internal (internalize_executable, llvm-api-backend.c).
// C the target compiles or links may call a Prismio function by its symbol, and
// exportDynamic exists so that code loaded at run time can.
//
// A freestanding program is closed whatever C it links. Its boot stub, the failure
// core and the libc core reach Prismio only through `main` and `export` names, and
// an export is an alias, which internalisation leaves external: a kernel's C cannot
// know a mangled name. Left external, every function a checkout compiles from
// `std` source survived to the link, unused ones included, with their references to
// the Float text a freestanding runtime does not have.
static int program_is_closed(void) {
    if (g_export_dynamic) return 0;
    if (g_freestanding) return 1;
    return g_native_source_count == 0 && !g_native_link_has_code;
}

// `*extra_objects` is how many objects beyond `program_obj` the in-process
// emission wrote, one per extra codegen partition (ir_partition_object_path).
static int compile_ir_to_object(const char* ir_file, const char* program_obj,
                                int* extra_objects) {
    *extra_objects = 0;
    // In process first. The clang command below is what this reproduces, flag
    // for flag, and stays as the fallback for a backend built without headers.
    int opt_level = program_opt_level();
    diag_progress_cstr(opt_level == 0 ? "generating code" : "optimizing");
    if (!codegen_uses_clang()) {
        double t0 = build_trace_ms();
        int emitted = ir_emit_object(ir_file, program_obj,
                                     ir_target_is_explicit() ? ir_target_triple() : NULL,
                                     opt_level, program_is_closed(),
                                     extra_objects);
        build_trace_stage("program (whole program, in process)", t0);
        if (emitted >= 0) return emitted;
    }

    char* target = target_clang_flags();
    char* q_ir = command_quote_arg(ir_file);
    char* q_obj = command_quote_arg(program_obj);
    // The driver's own path counts too. Leaving it out went unnoticed while it
    // was Homebrew's 43-character Cellar path; the pinned toolchain's lives in
    // the checkout, and the truncated command lost its closing quote.
    int len = (int)(strlen(native_clang_command()) + strlen(q_ir) + strlen(q_obj)
                    + strlen(target) + 160);
    char* command = (char*)malloc(len);

    // --target as well as the triple already written on the module: clang needs
    // the flag to pick the right assembler and object format.
    //
    // **-Wno-override-module, and the reason it is not a papered-over bug.**
    // The clang *driver* always compiles for the SDK's deployment target --
    // arm64-apple-macosx26.0.0 here -- while a module carries at most what
    // LLVMGetDefaultTargetTriple() gives, arm64-apple-darwin25.5.0. Those never
    // match, so clang always overrides and always warns. Measured: it warns
    // identically against a module with **no triple at all**, which a plain host
    // build emits, so this was never about what we stamp and could not be fixed
    // by stamping better or by stamping nothing.
    //
    // What the warning could in principle have caught is a real ABI
    // disagreement between the triple we describe `-g` offsets against and the
    // one clang codegens for. That is worth keeping, so it is now an assertion
    // instead of a warning: run_target_test requires the data layout we stamp to
    // equal the one clang computes for the same target, for the host and for
    // wasm32. A warning on every build that everyone learns to scroll past is
    // worth less than one test that fails.
    //
    // Flat List access has one loop-invariant fallback branch: inline bodies
    // when elem_size is non-zero, boxed pointers otherwise. LLVM 22's ordinary
    // O2 pipeline hoists the header loads but leaves that branch in every
    // iteration. Non-trivial unswitching versions the loop once and then
    // vectorises each version. On the seven-program gate it is neutral at the
    // median and improves g4 by 11.1%, reproduced at 14.3% in the five-arm run;
    // g5 is too layout-noisy to claim. Every checksum is unchanged. g4's
    // program-O2 stage costs about 6 ms more (56 ms to 62 ms). Two executables
    // grow by 16 KiB, still more than 4x smaller than the Rust controls.
    // **-O3, and the -O2 that used to be here was measured on a compiler that
    // could not vectorise.** The old note recorded -O3 as "between 0.98x and
    // 1.03x of -O2, which is noise, and costs the same compile time". Re-run on
    // the benchmark suite after the loop guard landed, that is no longer true:
    // `tokenization` is **0.64x** at -O3, with knapsack 0.96, convolution 0.96
    // and mergesort 0.97. `prime_sieve` is the one loss at 1.06.
    //
    // It also settles a fairness question: the C++ arm of the cross-language
    // suite is built `-O3` and the Rust arm `opt-level=3`, so an -O2 Prismio was
    // being compared against two rivals at their highest setting.
    //
    // Priced: +16 bytes on the benchmark suite executable, and suite compile
    // time 0.56s -> 0.59s.
    snprintf(command, len,
             "%s %s-Wno-override-module %s -c %s -o %s",
             native_clang_command(), target,
             opt_level == 3 ? "-O3 -mllvm -enable-nontrivial-unswitch"
                            : ir_opt_level_flag(opt_level),
             q_ir, q_obj);
    double t0 = build_trace_ms();
    int result = run_build_command(command);
    build_trace_stage("program (whole program)", t0);
    tmp_free(command);
    tmp_free(target);
    rt_free(q_ir);
    rt_free(q_obj);
    return result;
}

// Who links a program. The object is finished machine code by now, and object
// files do not care which LLVM wrote them, so this is the one step that can use
// the *system's* toolchain -- the way rustc hands its objects to `cc`. The
// system linker is not optional anyway: it comes with the C library and SDK a
// program links against (Xcode's Command Line Tools, a distribution's libc
// development files, Visual Studio's C++ tools).
//
// In order: PRISMIO_CC; the pinned clang, when this compiler runs from a
// checkout that has one (so development builds link exactly as before); then
// `cc`. A cross build needs a driver that takes `--target`, which `cc` is only
// when it is clang. A Windows host build does not come here at all: it links
// with MSVC's link.exe (link_program_msvc) unless PRISMIO_CC says otherwise.
#ifdef __APPLE__
// ` -isysroot <the active SDK>` for the pinned clang, or "". Apple's `cc` finds the SDK
// itself and stamps the executable with its version; the pinned LLVM clang, given no
// sysroot, has no SDK to read and stamps the minimum deployment version instead, so a
// program linked from a checkout said `sdk 11.0` and macOS gave it the older malloc
// (about 2x slower on allocation-heavy code, from identical machine code). The path is
// the one `cc` would use, and a host build only: a --target build names its own sysroot.
static void append_host_sdk(char* command, size_t size) {
    if (ir_target_is_explicit()) return;
    const char* sdkroot = getenv("SDKROOT");
    if (sdkroot && *sdkroot) return;  // clang reads it itself
    FILE* pipe = popen("xcrun --show-sdk-path 2>/dev/null", "r");
    if (!pipe) return;
    char path[1024] = "";
    if (!fgets(path, sizeof(path), pipe)) path[0] = '\0';
    pclose(pipe);
    size_t n = strlen(path);
    while (n > 0 && (path[n - 1] == '\n' || path[n - 1] == '\r')) path[--n] = '\0';
    if (n == 0) return;
    char* quoted = command_quote_arg(path);
    if (!quoted) return;
    size_t used = strlen(command);
    snprintf(command + used, size - used, " -isysroot %s", quoted);
    rt_free(quoted);
}
#endif

static const char* link_driver_command(void) {
    static char command[1200];
    static int ready = 0;
    if (ready) return command;
    ready = 1;
    if (target_is_wasi()) {
        // The linker itself, not clang: wasm-component-ld links with wasm-ld and
        // wraps the result as a component. The toolchain's own copy first.
        if (!find_toolchain_entry(command, sizeof(command), "bin", "wasm-component-ld" PRISMIO_EXE_SUFFIX)) {
            snprintf(command, sizeof(command), "wasm-component-ld");
        }
        return command;
    }
    const char* env = getenv("PRISMIO_CC");
    native_clang_command();
    if (env && *env) {
        snprintf(command, sizeof(command), "%s", env);
    } else if (g_clang_binary[0]) {
        snprintf(command, sizeof(command), "%s", native_clang_command());
#ifdef __APPLE__
        append_host_sdk(command, sizeof(command));
#endif
    } else {
#ifdef _WIN32
        snprintf(command, sizeof(command), "clang");
#else
        snprintf(command, sizeof(command), ir_target_is_explicit() ? "clang" : "cc");
#endif
    }
    return command;
}

#ifdef _WIN32
// Linking a Windows program with MSVC's link.exe
//
// This step used to run `clang` as the link driver, which meant a Windows user
// needed LLVM installed to build a program, while macOS and Linux needed only the
// system's `cc`. clang never did the linking itself: it found Visual Studio and
// the Windows SDK and ran their link.exe. The libraries it links against
// (libcmt, kernel32, the UCRT) come only from there, so a Windows machine that
// can link a C program has link.exe already, and running it directly removes the
// one piece of LLVM a user build still needed.
//
// What follows is the part of clang's MSVC toolchain the link used: find the
// tools, find the SDK, and pass the same arguments clang did -- `-out:`,
// `-defaultlib:libcmt -defaultlib:oldnames`, `-nologo` and the library paths.
//
// **A developer prompt is taken as it is.** vcvars sets VCToolsInstallDir, and
// LIB with every library directory; clang adds no -libpath when LIB is set, and
// neither does this. Outside one -- the usual case, and CI's -- the tools come
// from vswhere, which every Visual Studio 2017+ and Build Tools install carries,
// and the SDK from the newest `Windows Kits\10\Lib\10.*` that has this
// architecture's kernel32.lib and ucrt.lib. Not from the registry, which is
// what clang also consults: an SDK installed outside Program Files is found
// only through WindowsSdkDir, that is, from a developer prompt.

static const char* msvc_target_arch(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    return "x64";
#else
    return "x86";
#endif
}

static void trim_trailing_space(char* text) {
    for (int i = (int)strlen(text) - 1; i >= 0; i--) {
        if (text[i] != '\n' && text[i] != '\r' && text[i] != ' ' && text[i] != '\t') break;
        text[i] = '\0';
    }
}

// The VC tools directory, `...\VC\Tools\MSVC\<version>`, or 0.
static int msvc_tools_dir(char* out, size_t size, const char* exe_file) {
    const char* env = getenv("VCToolsInstallDir");
    if (env && *env) {
        snprintf(out, size, "%s", env);
        trim_trailing_space(out);
        size_t n = strlen(out);
        if (n > 0 && (out[n - 1] == '\\' || out[n - 1] == '/')) out[n - 1] = '\0';
        return 1;
    }

    const char* program_files = getenv("ProgramFiles(x86)");
    if (!program_files || !*program_files) program_files = "C:\\Program Files (x86)";
    char vswhere[1024];
    snprintf(vswhere, sizeof(vswhere),
             "%s\\Microsoft Visual Studio\\Installer\\vswhere.exe", program_files);
    if (!file_exists(vswhere)) return 0;

    char* answer_path = compiler_temp_path(exe_file, "vswhere.txt");
    char* q_vswhere = command_quote_arg(vswhere);
    char* q_answer = command_quote_arg(answer_path);
    char command[2560];
    snprintf(command, sizeof(command),
             "%s -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.%s "
             "-property installationPath > %s",
             q_vswhere, strcmp(msvc_target_arch(), "arm64") == 0 ? "ARM64" : "x86.x64",
             q_answer);
    rt_free(q_vswhere);
    rt_free(q_answer);
    char* install = execute_command(command) == 0 ? read_file(answer_path) : NULL;
    delete_file(answer_path);
    tmp_free(answer_path);
    if (!install) return 0;
    char* newline = strpbrk(install, "\r\n");
    if (newline) *newline = '\0';
    if (!install[0]) { tmp_free(install); return 0; }

    char version_path[1400];
    snprintf(version_path, sizeof(version_path),
             "%s\\VC\\Auxiliary\\Build\\Microsoft.VCToolsVersion.default.txt", install);
    char* version = read_file(version_path);
    if (version) {
        trim_trailing_space(version);
        snprintf(out, size, "%s\\VC\\Tools\\MSVC\\%s", install, version);
        rt_free(version);
    }
    tmp_free(install);
    return version != NULL;
}

// `10.0.26100.0` against `10.0.22621.0`, part by part.
static int compare_dotted_versions(const char* a, const char* b) {
    while (*a || *b) {
        long x = strtol(a, (char**)&a, 10);
        long y = strtol(b, (char**)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
        if ((*a && (*a < '0' || *a > '9')) || (*b && (*b < '0' || *b > '9'))) break;
    }
    return 0;
}

// The Windows 10+ SDK's `Lib\<version>` directory, or 0.
static int windows_sdk_lib_dir(char* out, size_t size) {
    const char* arch = msvc_target_arch();
    char root[1024];
    const char* env_dir = getenv("WindowsSdkDir");
    if (env_dir && *env_dir) {
        snprintf(root, sizeof(root), "%s", env_dir);
    } else {
        const char* program_files = getenv("ProgramFiles(x86)");
        if (!program_files || !*program_files) program_files = "C:\\Program Files (x86)";
        snprintf(root, sizeof(root), "%s\\Windows Kits\\10", program_files);
    }
    size_t n = strlen(root);
    if (n > 0 && (root[n - 1] == '\\' || root[n - 1] == '/')) root[n - 1] = '\0';

    char pattern[1100];
    snprintf(pattern, sizeof(pattern), "%s\\Lib\\10.*", root);
    WIN32_FIND_DATAA entry;
    HANDLE search = FindFirstFileA(pattern, &entry);
    if (search == INVALID_HANDLE_VALUE) return 0;
    char best[MAX_PATH] = "";
    do {
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        char kernel32[1400], ucrt[1400];
        snprintf(kernel32, sizeof(kernel32), "%s\\Lib\\%s\\um\\%s\\kernel32.lib",
                 root, entry.cFileName, arch);
        snprintf(ucrt, sizeof(ucrt), "%s\\Lib\\%s\\ucrt\\%s\\ucrt.lib",
                 root, entry.cFileName, arch);
        if (!file_exists(kernel32) || !file_exists(ucrt)) continue;
        if (!best[0] || compare_dotted_versions(entry.cFileName, best) > 0) {
            snprintf(best, sizeof(best), "%s", entry.cFileName);
        }
    } while (FindNextFileA(search, &entry));
    FindClose(search);
    if (!best[0]) return 0;
    snprintf(out, size, "%s\\Lib\\%s", root, best);
    return 1;
}

static int link_program_msvc(const char* program_obj, const char* exe_file) {
    const char* arch = msvc_target_arch();
    char tools[1024];
    if (!msvc_tools_dir(tools, sizeof(tools), exe_file)) {
        diag_progress_clear();
        fprintf(stderr,
                "ERROR: linking a Windows program needs Microsoft's C++ build tools, and\n"
                "       none were found. Install Visual Studio or its Build Tools with the\n"
                "       \"Desktop development with C++\" workload, or set PRISMIO_CC to a\n"
                "       linker driver such as clang.\n");
        return 1;
    }
    const char* host = strcmp(arch, "arm64") == 0 ? "Hostarm64"
                     : strcmp(arch, "x64") == 0 ? "Hostx64" : "Hostx86";
    char link_exe[1200];
    snprintf(link_exe, sizeof(link_exe), "%s\\bin\\%s\\%s\\link.exe", tools, host, arch);
    if (!file_exists(link_exe)) {
        diag_progress_clear();
        fprintf(stderr, "ERROR: the C++ build tools at %s have no %s link.exe\n", tools, arch);
        return 1;
    }

    char* libpaths = NULL;
    const char* lib_env = getenv("LIB");
    if (!lib_env || !*lib_env) {
        char sdk[1200];
        if (!windows_sdk_lib_dir(sdk, sizeof(sdk))) {
            diag_progress_clear();
            fprintf(stderr,
                    "ERROR: linking a Windows program needs the Windows SDK, and none with\n"
                    "       %s libraries was found under Windows Kits\\10. Install it with\n"
                    "       the \"Desktop development with C++\" workload.\n", arch);
            return 1;
        }
        char dir[1400];
        snprintf(dir, sizeof(dir), "%s\\lib\\%s", tools, arch);
        int failed = append_joined_argument(&libpaths, "-libpath:", dir, "");
        snprintf(dir, sizeof(dir), "%s\\ucrt\\%s", sdk, arch);
        failed |= append_joined_argument(&libpaths, "-libpath:", dir, "");
        snprintf(dir, sizeof(dir), "%s\\um\\%s", sdk, arch);
        failed |= append_joined_argument(&libpaths, "-libpath:", dir, "");
        if (failed) { tmp_free(libpaths); return 1; }
    }

    char* q_link = command_quote_arg(link_exe);
    char* q_obj = command_quote_arg(program_obj);
    char* out_arg = NULL;
    append_joined_argument(&out_arg, "-out:", exe_file, "");
    const char* native = g_native_link_args_msvc ? g_native_link_args_msvc : "";
    size_t len = strlen(q_link) + strlen(q_obj) + (out_arg ? strlen(out_arg) : 0)
                 + (libpaths ? strlen(libpaths) : 0) + strlen(g_link_extra)
                 + strlen(native) + 128;
    char* command = (char*)malloc(len);
    int result = 1;
    if (command && out_arg) {
        // -Brepro: without it link.exe stamps the wall clock into every PE header,
        // so relinking identical objects gives different bytes. The local toolchain
        // keys each stdlib .plib on the compiler binary's hash, and on Windows an
        // unchanged `prismio build` rebuilt all of them -- ld64 and lld on the other
        // platforms were already deterministic, which is why only Windows missed.
        // -STACK:16 MiB. A Windows executable's main thread gets 1 MiB unless the
        // image says otherwise, where macOS and Linux give 8 -- and the compiler is
        // deeply recursive: a seed-built compiler died with a stack overflow
        // (0xC00000FD) on its first real input, with no message. It is address
        // space reserved, not memory committed. tools/bootstrap.py sets the same
        // value for the generations it links itself.
        snprintf(command, len,
                 "%s%s -defaultlib:libcmt -defaultlib:oldnames -nologo -Brepro -STACK:16777216%s %s%s%s",
                 q_link, out_arg, libpaths ? libpaths : "", q_obj, g_link_extra, native);
        result = run_build_command(command);
    }
    tmp_free(command);
    tmp_free(out_arg);
    tmp_free(libpaths);
    rt_free(q_link);
    rt_free(q_obj);
    return result;
}
#endif

// Whether the C library keeps `sin`, `sqrt` and the rest in a separate libm,
// and threads in a separate libpthread. glibc and musl do, and clang links
// neither by default: the benchmark suite's fft and raytracer failed CI's first
// Linux link with `undefined reference to cos`. Darwin's libSystem and the
// Windows CRT carry them, and wasm targets get them from their own libc.
//
// libpthread is the one a new glibc hides. Since 2.34 the threads live in libc
// and libpthread is an empty stub, so a program links on the machines this was
// built on and fails on Ubuntu 20.04, Debian 11 or RHEL 8, whose glibc keeps
// `pthread_create` and `pthread_once` -- both of which the runtime calls -- in
// libpthread alone.
static int target_splits_libc(void) {
    if (!ir_target_is_explicit()) {
#if defined(__APPLE__) || defined(_WIN32)
        return 0;
#else
        return 1;
#endif
    }
    const char* t = ir_target_triple();
    return strstr(t, "linux") != NULL || strstr(t, "bsd") != NULL;
}

// The runtime has already been linked into the program's LLVM module before
// optimisation. The native link therefore receives one program object plus any
// explicit UMS inputs; there is no opaque runtime archive at this boundary.
// A list of strings: a linker line being cached, and the libraries a link key looks up.
typedef struct {
    char** items;
    int count;
    int cap;
} LinkArgs;

static void link_args_push(LinkArgs* args, const char* text, size_t len) {
    if (args->count == args->cap) {
        args->cap = args->cap ? args->cap * 2 : 32;
        args->items = (char**)tmp_realloc(args->items, (size_t)args->cap * sizeof(char*));
    }
    char* copy = (char*)malloc(len + 1);
    memcpy(copy, text, len);
    copy[len] = '\0';
    args->items[args->count++] = copy;
}

static void link_args_free(LinkArgs* args) {
    free_string_list(&args->items, &args->count, &args->cap);
}

static int host_identity(const char* path, char* out, size_t size);

#ifndef _WIN32
static int spawn_and_wait(const char* program, char** arguments, int count,
                          const char* directory, int quiet);

// The link without the two processes in front of it.
//
// A link through the driver is `system()` -> `/bin/sh` -> `cc` -> `ld`, and on a
// program that prints one line that was 25 ms of a 46 ms build: `ld` itself takes
// 16.5, and the shell and the driver deciding what to hand it take the rest, the
// same answer every time. So the driver is asked once, with `-###`, and its `ld`
// line is kept in a cache of its own with the object and the output replaced by
// markers. The binary is byte-identical either way; only the processes differ.
//
// **The line names the SDK, the linker and the compiler runtime archive by path,
// and an Xcode update moves them.** Every absolute path in it is recorded with its
// identity (host_identity: device, inode, size, mtime) and a hit is used only when
// all of them still match. A miss or a mismatch asks the driver again.
//
// Only for a link the driver's line can describe completely: a Mach-O program with
// no native objects, link arguments or exports of its own, or a freestanding one
// whose arguments are all in the key (link_program_object). Anything else, and any
// failure here, takes the driver path, which is also the one that reports errors.
#define LINK_OBJECT_MARK "<prismio-link-object>"
#define LINK_OUTPUT_MARK "<prismio-link-output>"

// The last command a `-###` run printed, which for a link is `ld`'s: clang writes
// each one on a line of its own, indented by a space, every argument quoted with
// `"` and `\` escaped. 0 when there is no such line.
static int link_args_from_driver_output(const char* text, LinkArgs* out) {
    const char* line = NULL;
    for (const char* p = text; *p; ) {
        if (p[0] == ' ' && p[1] == '"') line = p + 1;
        const char* nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    if (!line) return 0;
    char token[4096];
    for (const char* p = line; *p && *p != '\n'; ) {
        if (*p == ' ') { p++; continue; }
        if (*p != '"') return 0;
        size_t n = 0;
        for (p++; *p && *p != '"'; p++) {
            if (*p == '\\' && p[1]) p++;
            if (*p == '\n' || n + 1 >= sizeof(token)) return 0;
            token[n++] = *p;
        }
        if (*p != '"') return 0;
        p++;
        link_args_push(out, token, n);
    }
    return out->count > 0;
}

// Beside the object cache rather than in it: an ordinary build writes nothing
// there, and run_runtime_object_from_ir_test reads an empty object cache as the
// proof that no runtime C was compiled. PRISMIO_LINK_CACHE=0 links through the
// driver every time.
static char* link_cache_path(const char* driver_command) {
    const char* off = getenv("PRISMIO_LINK_CACHE");
    if (off && off[0] == '0' && off[1] == '\0') return NULL;
    const char* base = getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
    char* dir = join_path(base, "prismio-link-cache");
    if (!dir || ensure_directory_exists(dir) != 0) { rt_free(dir); return NULL; }
    // The variables that steer the driver to another toolchain, SDK or deployment
    // version are part of what it was asked.
    unsigned long long key = fnv1a_bytes(PRISMIO_FNV_OFFSET, (const unsigned char*)driver_command);
    const char* steering[] = {"DEVELOPER_DIR", "SDKROOT", "MACOSX_DEPLOYMENT_TARGET"};
    for (size_t i = 0; i < sizeof(steering) / sizeof(steering[0]); i++) {
        const char* value = getenv(steering[i]);
        key = fnv1a_bytes(key, (const unsigned char*)steering[i]);
        key = fnv1a_bytes(key, (const unsigned char*)(value ? value : ""));
    }
    char name[64];
    snprintf(name, sizeof(name), "link-%016llx.args", key);
    char* path = join_path(dir, name);
    rt_free(dir);
    return path;
}

// A cached line whose every recorded path is still the file it was, or 0.
static int link_cache_read(const char* path, LinkArgs* out) {
    char* text = file_exists(path) ? read_file(path) : NULL;
    if (!text) return 0;
    int valid = strncmp(text, "prismio-ld 1\n", 13) == 0;
    for (char* p = text + 13; valid && *p; ) {
        char* nl = strchr(p, '\n');
        if (!nl) { valid = 0; break; }
        *nl = '\0';
        if (p[0] == 'a' && p[1] == ' ') {
            link_args_push(out, p + 2, strlen(p + 2));
        } else if (p[0] == 's' && p[1] == ' ') {
            char* tab = strchr(p + 2, '\t');
            char now[160];
            if (!tab) { valid = 0; break; }
            *tab = '\0';
            if (!host_identity(p + 2, now, sizeof(now))) snprintf(now, sizeof(now), "absent");
            valid = strcmp(now, tab + 1) == 0;
        } else {
            valid = 0;
        }
        p = nl + 1;
    }
    rt_free(text);
    return valid && out->count > 0;
}

static void link_cache_write(const char* path, const LinkArgs* args) {
    size_t size = 256;
    for (int i = 0; i < args->count; i++) size += 2 * strlen(args->items[i]) + 200;
    char* text = (char*)malloc(size);
    if (!text) return;
    size_t at = (size_t)snprintf(text, size, "prismio-ld 1\n");
    for (int i = 0; i < args->count; i++) {
        at += (size_t)snprintf(text + at, size - at, "a %s\n", args->items[i]);
    }
    // `xcode-select --switch` moves this link, and with it the toolchain `cc` picks,
    // without touching any path the line names.
    const char* selected = "/var/db/xcode_select_link";
    for (int i = -1; i < args->count; i++) {
        const char* item = i < 0 ? selected : args->items[i];
        char identity[160];
        if (item[0] != '/') continue;
        if (!host_identity(item, identity, sizeof(identity))) {
            if (i >= 0) continue;
            // Absent until a selection is made, and making one has to be noticed.
            snprintf(identity, sizeof(identity), "absent");
        }
        at += (size_t)snprintf(text + at, size - at, "s %s\t%s\n", item, identity);
    }
    // Written beside the entry and moved into place: two builds racing on one
    // entry must not read half a line.
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)PRISMIO_GETPID());
    if (write_text_file(tmp, text) != 0 || fs_rename(tmp, path) != 0) delete_file(tmp);
    tmp_free(text);
}

// `keyed` is the link the driver would run with the object and the output spelled
// as the two markers, which is what the cache is keyed on; `real` is the same
// line with the real paths, which is what `-###` is asked about, since the driver
// refuses an input that does not exist. 0 when the program is linked.
static int link_with_cached_ld(const char* keyed, const char* real,
                               const char* program_obj, const char* exe_file) {
    char* cache = link_cache_path(keyed);
    if (!cache) return 1;
    LinkArgs args = {0};
    if (!link_cache_read(cache, &args)) {
        link_args_free(&args);
        char suffix[64];
        snprintf(suffix, sizeof(suffix), "link-plan-%d.txt", (int)PRISMIO_GETPID());
        char* log = compiler_temp_path(exe_file, suffix);
        size_t len = strlen(real) + (log ? strlen(log) : 0) + 32;
        char* command = (char*)malloc(len);
        int asked = log && command
            && snprintf(command, len, "%s -### > %s 2>&1", real, log) > 0
            && run_build_command(command) == 0;
        char* text = asked ? read_file(log) : NULL;
        int parsed = text && link_args_from_driver_output(text, &args);
        int has_object = 0, has_output = 0, object_at = -1, partitions = 0;
        for (int i = 0; parsed && i < args.count; i++) {
            const char* mark = NULL;
            // The other partitions follow the first object, last partition first
            // (the order the build prepends them to g_link_extra), and are put back
            // after its marker in that order; a line that has them anywhere else is
            // not kept.
            int partition = 0;
            for (int p = 1; p <= g_link_partitions && !partition; p++) {
                char path[1200];
                ir_partition_object_path(program_obj, p, path, sizeof(path));
                if (strcmp(args.items[i], path) == 0) partition = p;
            }
            if (partition) {
                partitions++;
                if (partition != g_link_partitions - partitions + 1 || i != object_at + partitions) {
                    parsed = 0;
                }
                continue;
            }
            if (strcmp(args.items[i], program_obj) == 0) {
                mark = LINK_OBJECT_MARK;
                has_object++;
                object_at = i;
            }
            else if (strcmp(args.items[i], exe_file) == 0) { mark = LINK_OUTPUT_MARK; has_output++; }
            // A path the line also spells inside another argument could not be
            // substituted back, so such a line is not kept.
            else if (strstr(args.items[i], program_obj) || strstr(args.items[i], exe_file)) parsed = 0;
            if (mark) {
                tmp_free(args.items[i]);
                args.items[i] = (char*)malloc(strlen(mark) + 1);
                strcpy(args.items[i], mark);
            }
        }
        if (parsed && partitions > 0) {
            // Drop the partitions' own paths: the cached line names the object once.
            for (int i = object_at + 1; i <= object_at + partitions; i++) tmp_free(args.items[i]);
            memmove(args.items + object_at + 1, args.items + object_at + 1 + partitions,
                    (size_t)(args.count - object_at - 1 - partitions) * sizeof(char*));
            args.count -= partitions;
        }
        if (parsed && has_object == 1 && has_output == 1 && partitions == g_link_partitions) {
            link_cache_write(cache, &args);
        } else {
            link_args_free(&args);
        }
        rt_free(text);
        if (log) delete_file(log);
        tmp_free(log);
        tmp_free(command);
    }
    if (args.count == 0) {
        rt_free(cache);
        return 1;
    }

    int argc = args.count + g_link_partitions;
    char** argv = (char**)malloc((size_t)argc * sizeof(char*));
    char (*partition_paths)[1200] = g_link_partitions > 0
        ? malloc((size_t)g_link_partitions * sizeof(*partition_paths)) : NULL;
    int at = 0;
    for (int i = 0; i < args.count; i++) {
        const char* item = args.items[i];
        if (strcmp(item, LINK_OBJECT_MARK) == 0) {
            argv[at++] = (char*)program_obj;
            for (int p = g_link_partitions; p >= 1; p--) {
                ir_partition_object_path(program_obj, p, partition_paths[p - 1],
                                         sizeof(partition_paths[p - 1]));
                argv[at++] = partition_paths[p - 1];
            }
            continue;
        }
        if (strcmp(item, LINK_OUTPUT_MARK) == 0) item = exe_file;
        argv[at++] = (char*)item;
    }
    double t0 = build_trace_ms();
    int status = spawn_and_wait(argv[0], argv + 1, at - 1, NULL, 1);
    build_trace_stage("link (ld)", t0);
    // Not this program's fault, as far as anything here can tell, so the driver
    // links it and says why if it cannot -- and a line that failed is not kept.
    if (status != 0) delete_file(cache);
    rt_free(cache);
    tmp_free(argv);
    tmp_free(partition_paths);
    link_args_free(&args);
    return status == 0 ? 0 : 1;
}
#endif

// The driver line that links `program_obj` into `exe_file`, malloc'd.
// A WASI program: the toolchain's `lib/wasi/<triple>/` holds wasi-libc's startup
// object and library and compiler-rt's builtins, so the machine needs no SDK.
static char* wasi_link_command(const char* program_obj, const char* exe_file) {
    static const char* files[] = { "crt1-command.o", "libc.a", "builtins.a" };
    char subdir[256];
    char paths[3][1024];
    snprintf(subdir, sizeof(subdir), "lib/wasi/%s", ir_target_triple());
    for (int i = 0; i < 3; i++) {
        if (!find_toolchain_entry(paths[i], sizeof(paths[i]), subdir, files[i])) {
            fprintf(stderr,
                    "ERROR: this toolchain has no C library for target `%s`.\n"
                    "       Missing: %s/%s\n", ir_target_triple(), subdir, files[i]);
            paths[i][0] = '\0';
        }
    }
    char wasm_ld[1024];
    // In a checkout, the pinned LLVM's: an older system wasm-ld does not know
    // wasi-libc's cooperative-threading flag.
    char* q_ld = find_toolchain_entry(wasm_ld, sizeof(wasm_ld), "bin", "wasm-ld" PRISMIO_EXE_SUFFIX)
                 || find_toolchain_entry(wasm_ld, sizeof(wasm_ld), "third_party/llvm/bin",
                                         "wasm-ld" PRISMIO_EXE_SUFFIX)
                     ? command_quote_arg(wasm_ld) : NULL;
    char* q_driver = command_quote_arg(link_driver_command());
    char* q_crt = command_quote_arg(paths[0]);
    char* q_libc = command_quote_arg(paths[1]);
    char* q_builtins = command_quote_arg(paths[2]);
    char* q_obj = command_quote_arg(program_obj);
    char* q_exe = command_quote_arg(exe_file);
    const char* native = g_native_link_args ? g_native_link_args : "";
    size_t len = strlen(q_driver) + strlen(q_crt) + strlen(q_libc) + strlen(q_builtins)
               + strlen(q_obj) + strlen(q_exe) + strlen(native) + strlen(g_link_extra)
               + (q_ld ? strlen(q_ld) : 0) + 192;
    char* command = (char*)malloc(len);
    // wasi-libc for 0.3 switches stacks cooperatively, and the linker sets up
    // its thread-locals only when told so.
    const char* threads = strstr(ir_target_triple(), "wasip3") ? " --cooperative-threading" : "";
    // As for a bare module above: the stack first, so overflowing it traps.
    snprintf(command, len, "%s%s%s%s --stack-first -z stack-size=1048576 %s %s%s%s %s %s -o %s",
             q_driver, q_ld ? " --wasm-ld-path " : "", q_ld ? q_ld : "", threads,
             q_crt, q_obj, native, g_link_extra, q_libc, q_builtins, q_exe);
    if (q_ld) rt_free(q_ld);
    rt_free(q_driver);
    rt_free(q_crt);
    rt_free(q_libc);
    rt_free(q_builtins);
    rt_free(q_obj);
    rt_free(q_exe);
    return command;
}

// A bare wasm module with a `wasm-ld` to hand is linked by it directly, with what
// clang would have passed. `--link-arg` is spelled for the compiler driver, so a
// build that has one still goes through clang.
static char* wasm_link_command(const char* wasm_ld, const char* program_obj, const char* exe_file) {
    char* q_ld = command_quote_arg(wasm_ld);
    char* q_obj = command_quote_arg(program_obj);
    char* q_exe = command_quote_arg(exe_file);
    size_t len = strlen(q_ld) + strlen(q_obj) + strlen(q_exe) + strlen(g_link_extra) + 128;
    char* command = (char*)malloc(len);
    // The flags are explained where clang is given them, below.
    snprintf(command, len, "%s --no-entry --export-if-defined=main --stack-first "
             "-z stack-size=1048576 %s%s -o %s", q_ld, q_obj, g_link_extra, q_exe);
    rt_free(q_ld);
    rt_free(q_obj);
    rt_free(q_exe);
    return command;
}

static char* driver_link_command(const char* program_obj, const char* exe_file) {
    if (target_is_wasi()) return wasi_link_command(program_obj, exe_file);
    char wasm_ld[1024];
    if (g_freestanding && target_is_wasm() && !g_native_link_args
            && find_toolchain_entry(wasm_ld, sizeof(wasm_ld), "bin", "wasm-ld" PRISMIO_EXE_SUFFIX)) {
        return wasm_link_command(wasm_ld, program_obj, exe_file);
    }
    char* q_obj = command_quote_arg(program_obj);
    char* q_exe = command_quote_arg(exe_file);
    char* target = target_clang_flags();
    const char* native = g_native_link_args ? g_native_link_args : "";
    // A build for macOS states the deployment version its object was compiled
    // for, rather than letting the driver default to its SDK's.
    char min_os[64];
    macos_min_flag(min_os, sizeof(min_os));
    // The 16 MiB stack link_program_msvc gives every program it links, for the
    // links that go through a driver instead. A project host is one of them -- it
    // has native sources and exports -- and at Windows' default 1 MiB it overflowed
    // (0xC00000FD) compiling the first standard library module, which left the
    // host built and unable to build anything else.
    const char* stack = "";
#ifdef _WIN32
    if (!ir_target_is_explicit() || strstr(ir_target_triple(), "windows") != NULL) {
        stack = " -Wl,/STACK:16777216";
    }
#endif
    const char* driver = link_driver_command();
    int len = (int)(strlen(driver) + strlen(min_os) + strlen(q_obj) + strlen(q_exe) +
                    strlen(target) + strlen(native) + strlen(g_link_extra) +
                    strlen(stack) + 128);
    char* command = (char*)malloc(len);

    // -dead_strip: ld64 keeps every function of every object it is given unless
    // told otherwise, and neither the runtime's nor a target's native C is
    // pruned before it gets there. Exported symbols (exportDynamic) are roots,
    // so nothing a loaded module could resolve is removed.
    // -fixup_chains: ld64 turns chained fixups on by itself only for newer
    // deployment targets, and at ours it binds lazily instead. Lazy binding is
    // `__la_symbol_ptr`, `__stub_helper` and `__dyld_private`, which give `__DATA`
    // file contents and so a whole 16 KiB page: hello was 50,504 bytes, 33,960
    // with chained fixups (C's is 33,424), its `__DATA` left with only zero-fill.
    // dyld has read them since before the macOS floor (ld64 back-deployed them
    // to iOS 13.4), and ld64 obeys the flag at any deployment target.
    // Freestanding: no C library and no startup files, a static image, and lld.
    // The system linker on a macOS or Linux host links for that host's format and
    // cannot place an ELF kernel at the address its script names; lld takes
    // `--target` and the script the same way on every host. `--ld-path=` through
    // `--link-arg` picks one that is not on PATH.
    // A wasm module has no entry point of its own: the host calls its exports, so
    // `main` is one when the program has it. The stack goes first in memory, where
    // overflowing it traps instead of overwriting globals, and wasm-ld's 64 KiB
    // default is too small for an array on it. A later `--link-arg` overrides.
    const char* mode = !g_freestanding ? ""
        : target_is_wasm()
            ? "-nostdlib -fuse-ld=lld -Wl,--no-entry -Wl,--export-if-defined=main "
              "-Wl,--stack-first -Wl,-z,stack-size=1048576 "
            : "-nostdlib -static -fuse-ld=lld ";
    snprintf(command, len, "%s %s%s%s%s%s%s%s -o %s%s%s",
             driver, target, min_os, mode, q_obj, g_link_extra, native, stack, q_exe,
             (!g_freestanding && target_splits_libc()) ? " -lm -lpthread" : "",
             (!g_freestanding && target_is_mach_o()) ? " -Wl,-dead_strip -Wl,-fixup_chains" : "");
    tmp_free(target);
    rt_free(q_obj);
    rt_free(q_exe);
    return command;
}

// `--emit-link-key=<file>`: one hash over everything this build hands the linker, so that two
// builds with equal keys link the same program (the design record, K3; see tools/testkit/__init__.py).
static char* g_link_key_path = NULL;

void compiler_set_link_key(const char* path) {
    tmp_free(g_link_key_path);
    g_link_key_path = NULL;
    if (!path || !path[0]) return;
    size_t n = strlen(path) + 1;
    g_link_key_path = (char*)malloc(n);
    if (g_link_key_path) memcpy(g_link_key_path, path, n);
}

static char* object_cache_dir(void);
static char* g_export_rsp;

typedef struct {
    unsigned long long hash;
    const char* program_obj;
    const char* exe_file;
    LinkArgs search;
    LinkArgs libraries;
    // Note each file for the build record instead of hashing it.
    int record;
} LinkKey;

static void link_key_text(LinkKey* key, const char* text) {
    // With the terminator, so that two tokens are not one token spelled differently.
    key->hash = fnv1a_raw(key->hash, (const unsigned char*)text, strlen(text) + 1);
}

// The bytes of a regular file; 0 when `path` is not one.
static int link_key_file(LinkKey* key, const char* path) {
    struct stat st;
    if (stat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) return 0;
    if (key->record) {
        // The cache's objects are derived from sources already listed, and the
        // export list is written and removed by this link.
        char* cache = object_cache_dir();
        int derived = strncmp(path, cache, strlen(cache)) == 0
            || (g_export_rsp && strcmp(path, g_export_rsp) == 0);
        rt_free(cache);
        if (!derived) record_input("file", path);
        return 1;
    }
    FILE* file = fopen(path, "rb");
    if (!file) return 0;
    unsigned char buffer[16384];
    size_t got;
    unsigned long long size = 0;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        key->hash = fnv1a_raw(key->hash, buffer, got);
        size += got;
    }
    fclose(file);
    char length[32];
    snprintf(length, sizeof(length), "%llu", size);
    link_key_text(key, length);
    return 1;
}

static void link_key_line(LinkKey* key, const char* line, int depth);

// One word of the link: its text, or -- where it names a file -- the file's bytes, since a
// temporary's path is not part of what is linked.
static void link_key_word(LinkKey* key, const char* word, int depth) {
    if (key->record) {
        // This build's own temporaries.
        if (strcmp(word, key->exe_file) == 0 || strcmp(word, key->program_obj) == 0) return;
        for (int p = 1; p <= g_link_partitions; p++) {
            char path[1200];
            ir_partition_object_path(key->program_obj, p, path, sizeof(path));
            if (strcmp(word, path) == 0) return;
        }
    }
    if (strcmp(word, key->exe_file) == 0) {
        link_key_text(key, "<output>");
        return;
    }
    if (strcmp(word, key->program_obj) == 0) {
        link_key_text(key, "<object>");
        link_key_file(key, word);
        return;
    }
    for (int p = 1; p <= g_link_partitions; p++) {
        char path[1200];
        ir_partition_object_path(key->program_obj, p, path, sizeof(path));
        if (strcmp(word, path) == 0) {
            link_key_text(key, "<partition>");
            link_key_file(key, word);
            return;
        }
    }
    if (word[0] == '@' && depth == 0) {
        char* text = read_file(word + 1);
        if (text) {
            if (key->record) link_key_file(key, word + 1);
            link_key_text(key, "<response>");
            link_key_line(key, text, 1);
            rt_free(text);
            return;
        }
    }
    if (strncmp(word, "-Wl,", 4) == 0) {
        link_key_text(key, "-Wl");
        char* copy = (char*)malloc(strlen(word + 4) + 1);
        if (!copy) return;
        strcpy(copy, word + 4);
        char* part = copy;
        while (part) {
            char* comma = strchr(part, ',');
            if (comma) *comma = '\0';
            link_key_word(key, part, depth);
            part = comma ? comma + 1 : NULL;
        }
        tmp_free(copy);
        return;
    }
    if (word[0] == '-' && word[1] == 'L' && word[2]) link_args_push(&key->search, word + 2, strlen(word + 2));
    if (word[0] == '-' && word[1] == 'l' && word[2]) link_args_push(&key->libraries, word + 2, strlen(word + 2));
    if (word[0] != '-' && link_key_file(key, word)) return;
    link_key_text(key, word);
    // A directory the link searches or builds against (an SDK): its own identity.
    char identity[160];
    struct stat st;
    if (stat(word, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR
            && host_identity(word, identity, sizeof(identity))) {
        link_key_text(key, identity);
        if (key->record) record_input("file", word);
    }
}

// Splits a command line the way command_quote_arg wrote it.
static void link_key_line(LinkKey* key, const char* line, int depth) {
    char* word = (char*)malloc(strlen(line) + 1);
    if (!word) return;
    const char* p = line;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        size_t n = 0;
        char quote = 0;
        for (; *p && (quote || (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')); p++) {
            if ((*p == '"' || *p == '\'') && (!quote || quote == *p)) {
                quote = quote ? 0 : *p;
                continue;
            }
#ifdef _WIN32
            if (*p == '\\' && p[1] == '"') p++;
#else
            if (*p == '\\' && quote != '\'' && p[1]) p++;
#endif
            word[n++] = *p;
        }
        word[n] = '\0';
        link_key_word(key, word, depth);
    }
    tmp_free(word);
}

// The linker itself: the driver the command starts, and what selects the toolchain behind it.
static void link_key_linker(LinkKey* key, const char* driver) {
    char identity[160];
    if (host_identity(driver, identity, sizeof(identity))) {
        link_key_text(key, identity);
        if (key->record) record_input("file", driver);
    }
#ifndef _WIN32
    const char* search = getenv("PATH");
    while (!strchr(driver, '/') && search && *search) {
        const char* end = strchr(search, ':');
        size_t length = end ? (size_t)(end - search) : strlen(search);
        char candidate[4096];
        snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length, search, driver);
        if (access(candidate, X_OK) == 0) {
            link_key_text(key, candidate);
            if (host_identity(candidate, identity, sizeof(identity))) link_key_text(key, identity);
            if (key->record) record_input("file", candidate);
            break;
        }
        search = end ? end + 1 : NULL;
    }
    if (host_identity("/var/db/xcode_select_link", identity, sizeof(identity))) {
        link_key_text(key, identity);
        if (key->record) record_input("file", "/var/db/xcode_select_link");
    }
#endif
    const char* steering[] = {"DEVELOPER_DIR", "SDKROOT", "MACOSX_DEPLOYMENT_TARGET", "PRISMIO_CC", "LIB"};
    for (size_t i = 0; i < sizeof(steering) / sizeof(steering[0]); i++) {
        const char* value = getenv(steering[i]);
        link_key_text(key, steering[i]);
        link_key_text(key, value ? value : "");
    }
}

// Everything one link command reads, walked into `key`.
static void walk_link(LinkKey* key, const char* command) {
    link_key_text(key, "prismio-link-key 1");
    link_key_text(key, ir_target_is_explicit() ? ir_target_triple() : "host");
    link_key_line(key, command, 0);
    link_key_linker(key, link_driver_command());
    // A library named with -l is a file the linker will read from one of the -L directories.
    const char* shapes[] = {"%s/lib%s.a", "%s/lib%s.dylib", "%s/lib%s.so", "%s/lib%s.tbd", "%s/%s.lib"};
    for (int l = 0; l < key->libraries.count; l++) {
        for (int d = 0; d < key->search.count; d++) {
            for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
                char path[4096];
                snprintf(path, sizeof(path), shapes[s], key->search.items[d], key->libraries.items[l]);
                if (!link_key_file(key, path) && key->record) record_input("absent", path);
            }
        }
    }
    link_args_free(&key->search);
    link_args_free(&key->libraries);
}

static int write_link_key(const char* command, const char* program_obj, const char* exe_file) {
    LinkKey key = {0};
    key.hash = PRISMIO_FNV_OFFSET;
    key.program_obj = program_obj;
    key.exe_file = exe_file;
    walk_link(&key, command);
    char text[64];
    snprintf(text, sizeof(text), "%016llx\n", key.hash);
    return write_text_file(g_link_key_path, text);
}

static void record_link_inputs(const char* command, const char* program_obj, const char* exe_file) {
    if (!g_input_list) return;
    LinkKey key = {0};
    key.hash = PRISMIO_FNV_OFFSET;
    key.program_obj = program_obj;
    key.exe_file = exe_file;
    key.record = 1;
    walk_link(&key, command);
}

static int link_program_object(const char* program_obj, const char* exe_file) {
    char* command = driver_link_command(program_obj, exe_file);
    record_link_inputs(command, program_obj, exe_file);
    if (g_link_key_path && write_link_key(command, program_obj, exe_file) != 0) {
        fprintf(stderr, "ERROR: cannot write the link key to %s\n", g_link_key_path);
        tmp_free(command);
        return 1;
    }
#ifdef _WIN32
    // Native objects, a response file and an export table are all spelled for a
    // clang driver, so a target with any of them links through one.
    int needs_driver = g_native_source_count > 0 || g_native_link_needs_driver ||
                       g_export_dynamic;
    const char* chosen = getenv("PRISMIO_CC");
    if ((!chosen || !*chosen) && !ir_target_is_explicit() && !needs_driver) {
        tmp_free(command);
        return link_program_msvc(program_obj, exe_file);
    }
#endif
#ifndef _WIN32
    // With no native objects and no exports, g_link_extra is the program's other
    // codegen partitions or nothing. The key leaves them out -- their paths are
    // temporary -- and link_with_cached_ld puts them back after the object.
    int plain = !g_freestanding && target_is_mach_o() && g_native_source_count == 0
        && !g_native_link_args && !g_native_link_has_code && !g_export_dynamic
        && (g_link_extra[0] == '\0' || g_link_partitions > 0);
    // A freestanding link (an ELF through lld) is the same shape with a different
    // key. `--link-arg` is the whole point of such a program, so its arguments and
    // the runtime core objects stay *in* the key where a hosted link leaves them out;
    // what keeps the key stable is that none of them is a path this build made up.
    // The driver costs ~9 ms there (clang 16.1 ms, `ld.lld` alone 6.8) on a
    // build whose frontend is ~24 ms, for the same bytes.
    int plain_freestanding = g_freestanding && g_link_partitions == 0 && !g_export_dynamic
        && !strstr(g_link_extra, ".prismio-")
        && !(g_native_link_args && strstr(g_native_link_args, ".prismio-"));
    if (plain || plain_freestanding) {
        const char* extra = g_link_extra;
        if (!plain_freestanding) g_link_extra = "";
        char* keyed = driver_link_command(LINK_OBJECT_MARK, LINK_OUTPUT_MARK);
        g_link_extra = extra;
        int linked = keyed && link_with_cached_ld(keyed, command, program_obj, exe_file) == 0;
        tmp_free(keyed);
        if (linked) {
            tmp_free(command);
            return 0;
        }
    }
#endif
    double t0 = build_trace_ms();
    int result = run_build_command(command);
    build_trace_stage("link (driver)", t0);
    tmp_free(command);
    return result;
}

// The section compiled for the target this build is producing, or NULL.
//
// **A PLIB section for another target is never a fallback.** Before sections were
// per target, a `--target x86_64-apple-macos` build on an arm64 host merged the
// arm64 bitcode of every non-generic `std` function: LLVM warned that the triples
// and data layouts differed, adopted the arm64 triple for the merged module, and
// the build went on. For a 32-bit target the pointer width differs as well. A
// missing section is therefore an installation error, exactly as a missing
// `lib/runtime/<triple>/` module is.
static const PrismioPlibSection* plib_section_for_target(const PrismioPlib* plib) {
    const char* triple = ir_target_is_explicit() ? ir_target_triple() : "";
    for (int i = 0; i < plib->section_count; i++) {
        if (strcmp(plib->sections[i].triple, triple) == 0) return &plib->sections[i];
    }
    return NULL;
}

static int extract_plib_bitcode(const PrismioPlib* plib, const char* output) {
    const PrismioPlibSection* section = plib_section_for_target(plib);
    if (!section) {
        fprintf(stderr,
                "ERROR: Prismio installation is incomplete or corrupted.\n"
                "       Missing standard-library bitcode for %s in %s\n"
                "       Reinstall Prismio and try again.\n",
                ir_target_triple(), plib->path);
        return 1;
    }
    FILE* input = fopen(plib->path, "rb");
    FILE* out = NULL;
    unsigned long long offset = g_verify_mode
        ? section->verify_bitcode_offset : section->bitcode_offset;
    unsigned long long size = g_verify_mode
        ? section->verify_bitcode_size : section->bitcode_size;
    if (!input || fseek(input, (long)offset, SEEK_SET) != 0) goto failed;
    out = fopen(output, "wb");
    if (!out) goto failed;

    unsigned char buffer[16384];
    unsigned long long left = size;
    while (left > 0) {
        size_t want = left < sizeof(buffer) ? (size_t)left : sizeof(buffer);
        size_t got = fread(buffer, 1, want, input);
        if (got != want || fwrite(buffer, 1, got, out) != got) goto failed;
        left -= got;
    }
    if (fclose(out) != 0) { out = NULL; goto failed; }
    out = NULL;
    fclose(input);
    return 0;

failed:
    if (out) fclose(out);
    if (input) fclose(input);
    delete_file(output);
    fprintf(stderr,
            "ERROR: compiled standard-library artifact is unreadable: %s\n"
            "       Reinstall Prismio and try again.\n", plib->path);
    return 1;
}

// Extract selected PLIB sections, validate every independently shipped runtime
// module, then merge the complete library graph in one LLVM context. Keeping
// artifacts module-wise is a distribution concern; reparsing and reprinting the
// growing program once per artifact was unnecessary compile-time work.
static int freestanding_runtime_bitcode(const char* exe_file, char** bitcode, int* cached);

static char* merge_libraries_into_program(const char* ir_file,
                                          const char* exe_file) {
    char runtime[PRISMIO_RUNTIME_MODULE_MAX][1024];
    // A freestanding program never merges the installed runtime, so the check
    // for a per-triple copy of it (find_runtime_bitcode) is not reached either:
    // there is no `lib/runtime/x86_64-unknown-none-elf/` and there must not need
    // to be one.
    int runtime_count = 0;
    if (g_installed_runtime && !g_freestanding) {
        runtime_count = find_runtime_bitcode(runtime, g_verify_mode);
        if (runtime_count == 0) return NULL;
    }

    // A freestanding program merges its own build of the runtime instead, so a
    // kernel can have `Vec`, `String` and std.mem; whatever it never calls is
    // pruned below with the rest of the imported definitions.
    char* fs_runtime = NULL;
    int fs_cached = 0;
    // A wasm module always does: `Vec` and `String` need no import, so no import
    // can say whether it uses them.
    if (g_installed_runtime && g_freestanding && (g_freestanding_runtime || target_is_wasm())
            && freestanding_runtime_bitcode(exe_file, &fs_runtime, &fs_cached) != 0) {
        return NULL;
    }
    int fs_count = fs_runtime ? 1 : 0;

    int module_count = prismio_plib_count + runtime_count + fs_count;
    const char** modules =
        (const char**)calloc((size_t)module_count, sizeof(const char*));
    int* modes = (int*)calloc((size_t)module_count, sizeof(int));
    char** extracted = prismio_plib_count > 0
        ? (char**)calloc((size_t)prismio_plib_count, sizeof(char*)) : NULL;
    if ((module_count > 0 && (!modules || !modes)) || (prismio_plib_count > 0 && !extracted)) {
        tmp_free(modules);
        tmp_free(modes);
        tmp_free(extracted);
        return NULL;
    }

    int failed = 0;
    for (int i = 0; i < prismio_plib_count; i++) {
        char suffix[96];
        snprintf(suffix, sizeof(suffix), "plib-%d-%d.bc", PRISMIO_GETPID(), i);
        extracted[i] = compiler_temp_path(exe_file, suffix);
        if (!extracted[i]
                || extract_plib_bitcode(&prismio_plibs[i], extracted[i]) != 0) {
            failed = 1;
            break;
        }
        modules[i] = extracted[i];
        modes[i] = 1;
    }
    for (int i = 0; i < runtime_count; i++) {
        modules[prismio_plib_count + i] = runtime[i];
        modes[prismio_plib_count + i] = 0;
        record_input("file", runtime[i]);
    }
    if (runtime_count > 0) {
        // A module added beside them changes the directory.
        char* directory = get_directory(runtime[0]);
        record_input("file", directory);
        rt_free(directory);
    }
    if (fs_runtime) {
        modules[prismio_plib_count + runtime_count] = fs_runtime;
        modes[prismio_plib_count + runtime_count] = 0;
    }

    char suffix[96];
    snprintf(suffix, sizeof(suffix), "libraries-%d.ll", PRISMIO_GETPID());
    char* merged = compiler_temp_path(exe_file, suffix);
    if (!merged) failed = 1;
    if (!failed) {
        double t0 = build_trace_ms();
        failed = ir_link_library_modules(
            ir_file, modules, modes, module_count, merged);
        build_trace_stage("library bitcode merge", t0);
    }

    for (int i = 0; i < prismio_plib_count; i++) {
        if (!extracted[i]) continue;
        delete_file(extracted[i]);
        tmp_free(extracted[i]);
    }
    tmp_free(extracted);
    tmp_free(modules);
    tmp_free(modes);
    if (fs_runtime) {
        if (!fs_cached) delete_file(fs_runtime);
        rt_free(fs_runtime);
    }

    if (failed) {
        if (merged) {
            delete_file(merged);
            tmp_free(merged);
        }
        return NULL;
    }
    return merged;
}

// Toolchain object cache
// Every build compiles the toolchain sources from scratch and deletes the
// objects afterwards. Measured on this host: lang_runtime.c and
// program_support.c cost 203 ms of a 411 ms build of a 34-line program, so
// **half of every small build is recompiling code that did not change**. It is
// the same object every time -- the runtime does not depend on the program.
// The key is the content of the source plus the exact compile command, hashed
// with the same FNV-1a used for the staleness check above, for the reason given
// there: mtimes move on a checkout or a copy and content does not. Flags are in
// the key because `--verify` compiles the same file to a different object
// (-DPRISMIO_AIF_VERIFY), and an object built for one mode linked into the other
// is exactly the "half the allocations are outside the accounting" failure the
// verify path already guards against.
// **What the key does not cover: an in-place upgrade of clang itself.** The same
// source and the same flags through a different compiler produce a different
// object, and nothing here notices. Set `PRISMIO_OBJ_CACHE=0` to bypass the
// cache after a toolchain upgrade, or delete the directory. Spawning
// `clang --version` to fold into the key was measured at 28 ms -- 14% of what
// the cache saves -- and was not worth paying on every build.

static int object_cache_disabled(void) {
    const char* v = getenv("PRISMIO_OBJ_CACHE");
    return v && v[0] == '0' && v[1] == '\0';
}

// Prints one line per toolchain object saying whether it came from the cache.
// The test that this cache works asks for exactly this, because "the build was
// faster" is not an observation a test can make reliably on a shared host.
static int object_cache_trace(void) {
    const char* v = getenv("PRISMIO_OBJ_CACHE_TRACE");
    return v && v[0] != '\0' && !(v[0] == '0' && v[1] == '\0');
}

// PRISMIO_OBJ_CACHE_DIR *is* the directory when it is set, rather than a parent
// to append a name to. The bootstrap scripts read the same variable and use it
// directly, and two readings of one variable is how the two caches would end up
// in two places while both reporting hits.
static char* object_cache_dir(void) {
    const char* override = getenv("PRISMIO_OBJ_CACHE_DIR");
    if (override && override[0]) {
        char* copy = (char*)malloc(strlen(override) + 1);
        strcpy(copy, override);
        return copy;
    }

    const char* base;
#ifdef _WIN32
    base = getenv("TEMP");
    if (!base || !base[0]) base = getenv("TMP");
    if (!base || !base[0]) base = ".";
#else
    base = getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
#endif
    // Shared across every build on the host, which is the point: a test suite
    // building 119 programs compiles the runtime once rather than 119 times.
    return join_path(base, "prismio-objcache");
}

// FNV-1a of a file's bytes; `*ok` is 0 when the file cannot be read.
static unsigned long long file_content_hash(const char* path, int* ok) {
    FILE* file = fopen(path, "rb");
    if (!file) { *ok = 0; return 0; }
    unsigned long long hash = PRISMIO_FNV_OFFSET;
    unsigned char buffer[16384];
    size_t got;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        for (size_t i = 0; i < got; i++) {
            hash ^= buffer[i];
            hash *= PRISMIO_FNV_PRIME;
        }
    }
    *ok = ferror(file) == 0;
    fclose(file);
    return hash;
}

static char* hex_string(unsigned long long value) {
    char text[24];
    snprintf(text, sizeof(text), "%016llx", value);
    return seam_string(text);
}

// Compare resolved paths, including Windows reparse points. _fullpath alone
// only canonicalizes the spelling and cannot establish source provenance.
static char* compiler_resolved_path(const char* path) {
#ifdef _WIN32
    HANDLE handle = CreateFileA(path, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "prismio: cannot open %s to resolve it (error %lu)\n", path, GetLastError());
        return NULL;
    }
    // Ask with a buffer and grow to what the call says it needs: a size asked with no
    // buffer is not relied on to count the terminator.
    DWORD size = MAX_PATH;
    char* result = NULL;
    for (int attempt = 0; attempt < 2; attempt++) {
        result = (char*)malloc((size_t)size + 1);
        if (!result) break;
        DWORD used = GetFinalPathNameByHandleA(handle, result, size + 1, FILE_NAME_NORMALIZED);
        if (used > 0 && used <= size) break;
        if (used == 0) {
            fprintf(stderr, "prismio: cannot resolve %s (error %lu)\n", path, GetLastError());
        }
        tmp_free(result);
        result = NULL;
        if (used == 0) break;
        size = used;
    }
    CloseHandle(handle);
    return result;
#else
    return realpath(path, NULL);
#endif
}

int compiler_path_within(const char* root, const char* path) {
    if (!root || !root[0] || !path || !path[0]) return 0;
    char* directory = compiler_resolved_path(root);
    char* file = compiler_resolved_path(path);
    int contained = 0;
    if (directory && file) {
        size_t length = strlen(directory);
        size_t path_length = strlen(file);
        if (length > 0 && path_length > length) {
#ifdef _WIN32
            contained = _strnicmp(directory, file, length) == 0
                && (directory[length - 1] == '\\' || file[length] == '\\');
#else
            contained = strncmp(directory, file, length) == 0
                && (directory[length - 1] == '/' || file[length] == '/');
#endif
        }
    }
    tmp_free(directory);
    tmp_free(file);
    return contained;
}

// The last answer is kept with the identity it was read at: a project build asks about
// the compiler itself, tens of megabytes, once or twice for every target.
char* compiler_content_hash(const char* path) {
    static char last_key[1400];
    static unsigned long long last_hash;
    struct stat st;
    char key[1400];
    key[0] = '\0';
    if (stat(path, &st) == 0) {
#if defined(__APPLE__)
        long long nanoseconds = (long long)st.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
        long long nanoseconds = 0;
#else
        long long nanoseconds = (long long)st.st_mtim.tv_nsec;
#endif
        snprintf(key, sizeof(key), "%llu %lld %lld %lld %s", (unsigned long long)st.st_ino,
                 (long long)st.st_size, (long long)st.st_mtime, nanoseconds, path);
    }
    if (key[0] && st.st_size > (1 << 20) && strcmp(key, last_key) == 0) {
        return hex_string(last_hash);
    }
    int ok = 1;
    unsigned long long hash = file_content_hash(path, &ok);
    if (!ok) return seam_string("");
    if (key[0] && st.st_size > (1 << 20)) {
        snprintf(last_key, sizeof(last_key), "%s", key);
        last_hash = hash;
    }
    return hex_string(hash);
}

char* compiler_text_hash(const char* text) {
    return hex_string(fnv1a_bytes(PRISMIO_FNV_OFFSET, (const unsigned char*)text));
}

// Every `PRISMIO_` variable except the ones that only report, and the others that
// steer clang and the linker. Unknown names are in: a variable this list has never
// heard of may change what is built. Order-independent, as the environment is.
char* compiler_environment_hash(void) {
#ifdef _WIN32
    char** variables = _environ;
#else
    extern char** environ;
    char** variables = environ;
#endif
    static const char* reporting[] = {
        "PRISMIO_BUILD_TRACE=", "PRISMIO_BUILD_CACHE_TRACE=", "PRISMIO_OBJ_CACHE_TRACE=",
        "PRISMIO_TOOLCHAIN_CACHE", "PRISMIO_INTERNAL_HOSTED=", "PRISMIO_TEST_",
    };
    static const char* steering[] = {
        "DEVELOPER_DIR=", "SDKROOT=", "MACOSX_DEPLOYMENT_TARGET=", "CC=", "LIB=", "INCLUDE=",
    };
    unsigned long long sum = 0;
    for (char** item = variables; item && *item; item++) {
        int counted = strncmp(*item, "PRISMIO_", 8) == 0;
        for (size_t i = 0; counted && i < sizeof(reporting) / sizeof(reporting[0]); i++) {
            if (strncmp(*item, reporting[i], strlen(reporting[i])) == 0) counted = 0;
        }
        for (size_t i = 0; i < sizeof(steering) / sizeof(steering[0]); i++) {
            if (strncmp(*item, steering[i], strlen(steering[i])) == 0) counted = 1;
        }
        if (counted) sum += fnv1a_bytes(PRISMIO_FNV_OFFSET, (const unsigned char*)*item);
    }
    return hex_string(sum);
}

// A program a build runs, noted by the file it resolves to.
static void record_program(const char* command) {
    char name[1200];
    const char* start = command[0] == '"' || command[0] == '\'' ? command + 1 : command;
    snprintf(name, sizeof(name), "%s", start);
    char* end = strchr(name, command == start ? ' ' : command[0]);
    if (end) *end = '\0';
    if (strchr(name, '/') || strchr(name, '\\')) {
        record_input("file", name);
        return;
    }
    const char* search = getenv("PATH");
    while (search && *search) {
#ifdef _WIN32
        const char separator = ';';
        const char* suffix = ".exe";
#else
        const char separator = ':';
        const char* suffix = "";
#endif
        const char* stop = strchr(search, separator);
        size_t length = stop ? (size_t)(stop - search) : strlen(search);
        char candidate[4096];
        snprintf(candidate, sizeof(candidate), "%.*s/%s%s", (int)length, search, name, suffix);
        struct stat st;
        if (stat(candidate, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG) {
            record_input("file", candidate);
            return;
        }
        search = stop ? stop + 1 : NULL;
    }
    record_input("unknown", name);
}

// The cache entry for one native source, or NULL when the source cannot be read
// or the cache directory cannot be made. A NULL is always safe: the caller
// compiles as it did before.
//
// The key is the source's bytes, the exact flags, and the contents of every
// response file those flags name -- a response file is flags too, and editing
// one changes what every source compiles to without changing any name in the
// command. The headers a source includes are not in the key, because nothing
// can know them before the compile runs: clang reports them afterwards (-MD),
// and the entry records each with its hash in `<entry>.deps`, which
// native_deps_current checks on every hit.
static char* native_object_entry(const char* role, const char* source_path,
                                 const char* flags) {
    int ok = 1;
    unsigned long long source_hash = file_content_hash(source_path, &ok);
    if (!ok) return NULL;

    unsigned long long hash = PRISMIO_FNV_OFFSET;
    hash = fnv1a_bytes(hash, (const unsigned char*)role);
    hash = fnv1a_bytes(hash, (const unsigned char*)flags);
    char source_key[32];
    snprintf(source_key, sizeof(source_key), "%016llx", source_hash);
    hash = fnv1a_bytes(hash, (const unsigned char*)source_key);
    for (int i = 0; i < g_native_flag_file_count; i++) {
        unsigned long long file_hash = file_content_hash(g_native_flag_files[i], &ok);
        if (!ok) return NULL;
        snprintf(source_key, sizeof(source_key), "%016llx", file_hash);
        hash = fnv1a_bytes(hash, (const unsigned char*)source_key);
    }

    char* dir = object_cache_dir();
    if (ensure_directory_exists(dir) != 0) {
        rt_free(dir);
        return NULL;
    }

    char name[160];
    snprintf(name, sizeof(name), "%s-%016llx.obj", role, hash);
    char* path = join_path(dir, name);
    rt_free(dir);
    return path;
}

static char* native_deps_path(const char* entry) {
    size_t n = strlen(entry) + sizeof(".deps");
    char* path = (char*)malloc(n);
    if (path) snprintf(path, n, "%s.deps", entry);
    return path;
}

// Whether every file an entry was compiled from still has the bytes it had.
// One line per file: sixteen hex digits, a space, and the path.
static int native_deps_current(const char* entry) {
    char* deps = native_deps_path(entry);
    if (!deps) return 0;
    FILE* file = fopen(deps, "rb");
    tmp_free(deps);
    if (!file) return 0;

    char line[4200];
    int current = 1;
    int lines = 0;
    while (current && fgets(line, sizeof(line), file)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n < 18 || line[16] != ' ') { current = 0; break; }
        unsigned long long recorded = strtoull(line, NULL, 16);
        int ok = 1;
        unsigned long long now = file_content_hash(line + 17, &ok);
        if (!ok || now != recorded) current = 0;
        lines++;
    }
    fclose(file);
    return current && lines > 0;
}

// Turns the make-style dependency list clang wrote (-MD -MF) into `<entry>.deps`.
// The format escapes a space in a path as `\ ` and a dollar as `$$`, and wraps
// long lists with a backslash before the newline; a path containing anything
// else is taken byte for byte. Everything after the first ": " is a prerequisite
// -- the target before it may itself contain a drive letter's colon.
static int native_deps_record(const char* entry, const char* depfile) {
    char* text = read_file(depfile);
    if (!text) return 1;
    const char* p = strstr(text, ": ");
    if (!p) { rt_free(text); return 1; }
    p += 2;

    char* deps = native_deps_path(entry);
    if (!deps) { rt_free(text); return 1; }
    size_t tmp_len = strlen(deps) + 32;
    char* tmp = (char*)malloc(tmp_len);
    if (!tmp) { tmp_free(deps); rt_free(text); return 1; }
    snprintf(tmp, tmp_len, "%s.tmp-%d", deps, PRISMIO_GETPID());
    FILE* out = fopen(tmp, "wb");
    int failed = out == NULL;

    char path[4096];
    int n = 0;
    for (; !failed; p++) {
        char c = *p;
        if (c == '\\' && (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n'))) {
            p += p[1] == '\r' ? 2 : 1;
            c = ' ';
        } else if (c == '\\' && p[1] == ' ') {
            if (n < (int)sizeof(path) - 1) path[n++] = ' ';
            p++;
            continue;
        } else if (c == '$' && p[1] == '$') {
            if (n < (int)sizeof(path) - 1) path[n++] = '$';
            p++;
            continue;
        }
        if (c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (n > 0) {
                path[n] = '\0';
                int ok = 1;
                unsigned long long hash = file_content_hash(path, &ok);
                if (!ok || fprintf(out, "%016llx %s\n", hash, path) < 0) failed = 1;
                n = 0;
            }
            if (c == '\0') break;
            continue;
        }
        if (n < (int)sizeof(path) - 1) path[n++] = c;
    }
    if (out && fclose(out) != 0) failed = 1;
    // `fs_rename` replaces an existing list. Plain `rename` refuses one on Windows,
    // and this one *is* there after a header edit -- the key is the source and the
    // flags, so the same entry is rewritten -- which kept the stale hashes and made
    // every later build a miss.
    if (!failed && fs_rename(tmp, deps) != 0) {
        // Another build recorded the same entry first; its list is as good.
        delete_file(tmp);
    } else if (failed) {
        delete_file(tmp);
    }
    tmp_free(tmp);
    tmp_free(deps);
    rt_free(text);
    return failed;
}

// A sibling of `entry` in the cache directory, which is where the compiler is
// told to write the object before it is renamed into place.
//
// **It has to be a sibling.** The first version compiled next to the *output
// executable* and renamed into $TMPDIR, and `rename()` cannot cross a
// filesystem: on any host where the two differ -- /tmp as tmpfs on Linux, a
// build directory on a second volume -- every install fails with EXDEV, the
// build still succeeds, and the cache silently never populates. Nothing local
// would ever have shown it, because this Mac has one volume.
static char* object_cache_temp_path(const char* entry) {
    const char* file = entry;
    for (const char* p = entry; *p; p++) {
        if (*p == '/' || *p == '\\') file = p + 1;
    }
    size_t dir_len = (size_t)(file - entry);
    size_t len = dir_len + strlen(file) + 32;
    char* tmp = (char*)malloc(len);
    snprintf(tmp, len, "%.*s.tmp-%d-%s", (int)dir_len, entry, PRISMIO_GETPID(), file);
    return tmp;
}

// Compiling a target's native sources
//
// Each source becomes one object, compiled by the toolchain's clang with the
// target's own flags after `-O2` -- the level the runtime has always been built
// at, because this is where a program's hottest C lives -- and `-g` when the
// profile asks for debug info. Objects are cached across builds and across
// projects on content (native_object_entry), so an unchanged source costs a
// lookup rather than a compile.
//
// `objects[i]` receives each object's path and `cached[i]` whether it belongs to
// the cache (and so must outlive the build). Answers 0, or 1 once a compile
// failed.
// The flags every native source of this build compiles with: the target's, then
// what a machine with no OS needs, then what the target declared. Freshly
// allocated.
static char* native_compile_flags(void) {
    char* target = target_clang_flags();
    const char* declared = g_native_flags ? g_native_flags : "";
    // Before the target's own flags, so a target that needs a newer macOS can
    // say so -- the compiler does, for the LLVM it links (tools/setup_llvm.py).
    char min_os[64];
    macos_min_flag(min_os, sizeof(min_os));
    // What compiling C for a machine with no OS means: no hosted library to
    // assume (-ffreestanding), no GOT to load addresses through (-fno-pic), and
    // no stack-protector canary, which reads a guard symbol the C library defines.
    // One section per function and per object, so the link's --gc-sections can drop
    // the failure core's functions a program never calls (panic.c is fourteen of
    // them, 552 bytes in the freestanding suite, of which it calls one), and no
    // unwind tables, which a machine with no unwinder never reads.
    const char* freestanding =
        g_freestanding ? " -ffreestanding -fno-pic -fno-stack-protector"
                         " -ffunction-sections -fdata-sections"
                         " -fno-asynchronous-unwind-tables -fno-unwind-tables" : "";
    size_t flags_len = strlen(target) + strlen(min_os) + strlen(declared) +
                       strlen(freestanding) + 16;
    char* flags = (char*)malloc(flags_len);
    if (flags) {
        snprintf(flags, flags_len, "%s%s-O2%s%s%s", target, min_os, freestanding,
                 g_debug_info ? " -g" : "",
                 declared);
    }
    tmp_free(target);
    return flags;
}

// Compiles one native source with `flags`, through the object cache. `*object` is
// what was produced and `*cached` whether it now lives in the cache (and must not
// be deleted after the link). Answers 0 on success.
// What an object in the cache was compiled from: its recorded headers and source,
// the response files its flags name, and the compiler. An object outside the cache
// has no such list, so the build it is part of cannot be recorded.
static void record_native_inputs(const char* entry, int cached) {
    if (!g_input_list) return;
    char* deps = cached ? native_deps_path(entry) : NULL;
    FILE* file = deps ? fopen(deps, "rb") : NULL;
    tmp_free(deps);
    if (!file) {
        record_input("unknown", "native");
        return;
    }
    char line[4200];
    while (fgets(line, sizeof(line), file)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n >= 18) record_input("file", line + 17);
    }
    fclose(file);
    for (int i = 0; i < g_native_flag_file_count; i++) record_input("file", g_native_flag_files[i]);
    record_program(native_clang_command());
}

// A toolchain carries the freestanding C already compiled for a browser module
// (tools/package.py, beside its own linker), so building one needs no clang. Only
// for a build that asks nothing of the C compiler: its own flags or `-g` compile
// from source as every other target does.
static int find_prebuilt_freestanding(char* out, size_t size, const char* file) {
    if (!g_freestanding || !target_is_wasm() || g_debug_info
            || (g_native_flags && g_native_flags[0])) {
        return 0;
    }
    // Installed under `lib/runtime/`, as every other prebuilt runtime file is.
    char entry[300];
    snprintf(entry, sizeof(entry), "runtime/freestanding/%s/%s", ir_target_triple(), file);
    return find_in_lib_dir(out, (int)size, entry);
}

static int compile_native_source(const char* source, const char* flags, int index,
                                 const char* exe_file, char** object, int* cached) {
    // Already an object: linked as it is, and not this build's to delete.
    size_t source_len = strlen(source);
    if (source_len > 2 && strcmp(source + source_len - 2, ".o") == 0) {
        *object = (char*)malloc(source_len + 1);
        if (!*object) return 1;
        memcpy(*object, source, source_len + 1);
        *cached = 1;
        record_input("file", source);
        return 0;
    }
    char* role = path_without_extension(path_file_name(source));
    char* entry = NULL;
    if (object_cache_disabled()) {
        if (object_cache_trace()) fprintf(stderr, "[objcache off] %s\n", role);
    } else {
        entry = native_object_entry(role, source, flags);
        if (entry && file_exists(entry) && native_deps_current(entry)) {
            if (object_cache_trace()) fprintf(stderr, "[objcache hit] %s\n", role);
            *object = entry;
            *cached = 1;
            record_native_inputs(entry, 1);
            tmp_free(role);
            return 0;
        }
        if (object_cache_trace()) fprintf(stderr, "[objcache miss] %s\n", role);
    }

    // Compiled to a pid-qualified temporary beside the cache entry and moved
    // into place, never written at the entry directly: two builds racing on
    // one entry would otherwise link a half-written object.
    char unique[160];
    snprintf(unique, sizeof(unique), "native%d-%s", index, role);
    char* out = entry ? object_cache_temp_path(entry) : compiler_temp_obj_path(exe_file, unique);
    size_t dep_len = strlen(out) + 3;
    char* dep = (char*)malloc(dep_len);
    char* q_src = command_quote_arg(source);
    char* q_out = command_quote_arg(out);
    char* q_dep = dep ? (snprintf(dep, dep_len, "%s.d", out), command_quote_arg(dep)) : NULL;
    size_t command_len = strlen(native_clang_command()) + strlen(flags) + strlen(q_src)
                         + strlen(q_out) + (q_dep ? strlen(q_dep) : 0) + 64;
    char* command = (char*)malloc(command_len);
    int result = 0;
    if (!dep || !q_dep || !command) {
        result = 1;
    } else {
        snprintf(command, command_len, "%s %s -MD -MF %s -c %s -o %s",
                 native_clang_command(), flags, q_dep, q_src, q_out);
        double t0 = build_trace_ms();
        diag_progress_cstr("compiling native sources");
        if (run_build_command(command) != 0) result = 1;
        build_trace_stage(role, t0);
    }

    if (result == 0 && entry && native_deps_record(entry, dep) == 0 &&
            fs_rename(out, entry) == 0) {
        // A failed install is not a failed build: the temporary is linked
        // and the compile is paid for again next time.
        tmp_free(out);
        out = entry;
        entry = NULL;
        *cached = 1;
    }
    *object = out;
    if (result == 0) record_native_inputs(out, *cached);
    if (dep) { delete_file(dep); tmp_free(dep); }
    rt_free(q_dep);
    rt_free(q_src);
    rt_free(q_out);
    tmp_free(command);
    rt_free(entry);
    tmp_free(role);
    return result;
}

static int compile_native_sources(const char* exe_file, char** objects, int* cached) {
    if (g_native_source_count == 0) return 0;
    char* flags = native_compile_flags();
    if (!flags) return 1;
    int result = 0;
    for (int i = 0; i < g_native_source_count && result == 0; i++) {
        result = compile_native_source(g_native_sources[i], flags, i, exe_file,
                                       &objects[i], &cached[i]);
    }
    tmp_free(flags);
    return result;
}

// The freestanding runtime (runtime/freestanding/runtime.c) as bitcode for this
// program's triple and CPU features, compiled like a native source and cached
// beside them. `*bitcode` stays NULL when the toolchain has no source for it,
// which is not an error: a program that uses no runtime function links without
// one, and one that does gets the linker's undefined-symbol report naming it.
static int freestanding_runtime_bitcode(const char* exe_file, char** bitcode, int* cached) {
    char path[1024];
    if (find_prebuilt_freestanding(path, sizeof(path), "runtime.bc")) {
        size_t n = strlen(path) + 1;
        *bitcode = (char*)malloc(n);
        if (!*bitcode) return 1;
        memcpy(*bitcode, path, n);
        *cached = 1;
        record_input("file", path);
        return 0;
    }
    if (!find_in_lib_dir(path, sizeof(path), "runtime/freestanding/runtime.c")
            && !find_toolchain_entry(path, sizeof(path), "runtime", "freestanding/runtime.c")) {
        return 0;
    }
    char* flags = native_compile_flags();
    if (!flags) return 1;
    size_t len = strlen(flags) + 16;
    char* bitcode_flags = (char*)malloc(len);
    if (!bitcode_flags) { tmp_free(flags); return 1; }
    snprintf(bitcode_flags, len, "%s -emit-llvm", flags);
    tmp_free(flags);
    int result = compile_native_source(path, bitcode_flags, -1, exe_file, bitcode, cached);
    tmp_free(bitcode_flags);
    return result;
}

// The native objects as link arguments, quoted, each after a space.
static char* native_object_arguments(char** objects) {
    char* args = NULL;
    for (int i = 0; i < g_native_source_count; i++) {
        if (objects[i] && append_quoted_argument(&args, objects[i]) != 0) {
            tmp_free(args);
            return NULL;
        }
    }
    if (!args) {
        args = (char*)malloc(1);
        if (args) args[0] = '\0';
    }
    return args;
}

// The defined, external text and data symbols of the target's native objects,
// as `<nm> --defined-only --extern-only --format=posix` prints them: the raw
// text, or NULL when nm did not run. Mach-O names keep their leading `_`.
//
// Two parsing details, both of which cost a CI round in the Windows bootstrap
// before they were understood. nm interleaves a `<file>:` header line per
// object, so a whitespace split would produce `/EXPORT:lang_runtime.obj:` and
// fail the link; the line is matched as `<name> <type>` instead, and a header
// line has no type field so it falls out (native_export_name). And only the
// defined text and data types are taken, so a weak or comdat symbol is skipped
// rather than exported.
static char* native_export_symbols(const char* nm, char** objs, int count,
                                   const char* exe_file) {
    char* list_path = compiler_temp_path(exe_file, "exports.txt");
    if (!list_path) return NULL;

    char* q_nm = command_quote_arg(nm);
    size_t command_size = strlen(list_path) + strlen(q_nm) + 128;
    int any = 0;
    for (int i = 0; i < count; i++) {
        if (!objs[i]) continue;
        command_size += strlen(objs[i]) + 8;
        any = 1;
    }
    char* command = any ? (char*)malloc(command_size) : NULL;
    if (!command) { rt_free(q_nm); tmp_free(list_path); return NULL; }
    int written = snprintf(command, command_size,
                           "%s --defined-only --extern-only --format=posix", q_nm);
    rt_free(q_nm);
    for (int i = 0; i < count; i++) {
        if (!objs[i]) continue;
        char* quoted = command_quote_arg(objs[i]);
        written += snprintf(command + written, command_size - written, " %s", quoted);
        rt_free(quoted);
    }
    char* q_list = command_quote_arg(list_path);
    snprintf(command + written, command_size - written, " > %s", q_list);
    rt_free(q_list);

    int failed = run_build_command(command);
    tmp_free(command);

    char* text = failed ? NULL : read_file(list_path);
    delete_file(list_path);
    tmp_free(list_path);
    return text;
}

// The length of the exportable name `line` (of `len` bytes) begins with, or 0
// when the line is a file header or its symbol type is not one of `types`.
// COFF's text and data are `TDBR`; Mach-O also puts constant data in `S`.
static size_t native_export_name(const char* line, size_t len, const char* types) {
    size_t name_len = 0;
    while (name_len < len && line[name_len] != ' ' && line[name_len] != '\t') name_len++;
    size_t type_at = name_len;
    while (type_at < len && (line[type_at] == ' ' || line[type_at] == '\t')) type_at++;

    int typed = type_at < len && strchr(types, line[type_at]) != NULL
                && (type_at + 1 >= len
                    || line[type_at + 1] == ' ' || line[type_at + 1] == '\t');
    if (name_len == 0 || !typed || line[0] == '.' || line[0] == '$') return 0;
    return name_len;
}

// The export list or response file of the link in progress, removed after it.
static char* g_export_rsp = NULL;

#ifndef _WIN32
// The macOS and Linux half of `exportDynamic`: the native objects' symbols and
// nothing else, as the Windows half below has always done.
//
// **Not `-rdynamic`, which is what this was.** That exports every global symbol
// the executable has, and for the compiler that is the ~44,000 C++ symbols of
// the LLVM it links statically: 22 MB of export trie and string table in a
// 135 MB binary, and every one of those functions a root `-dead_strip` must keep
// whether anything calls it or not. `run --jit` resolves a jitted module's
// runtime calls in this process, and the runtime is the native objects.
//
// Returns the flag to append, or NULL to fall back to `-rdynamic` -- nm missing
// costs size, never correctness.
static char* unix_export_flags(char** objs, int count, const char* exe_file) {
    // The toolchain's own llvm-nm when there is one, beside the clang that
    // compiled the objects; the system's `nm` takes the same flags otherwise.
    char nm[1200] = "nm";
    native_clang_command();
    if (g_clang_binary[0]) {
        char* dir = get_directory(g_clang_binary);
        char candidate[1200];
        snprintf(candidate, sizeof(candidate), "%s%cllvm-nm", dir ? dir : ".", PRISMIO_PATH_SEP);
        rt_free(dir);
        if (file_exists(candidate)) snprintf(nm, sizeof(nm), "%s", candidate);
    }
    char* text = native_export_symbols(nm, objs, count, exe_file);
    if (!text) return NULL;

    int mach_o = target_is_mach_o();
    char* list_path = compiler_temp_path(exe_file, "exports.list");
    FILE* list = list_path ? fopen(list_path, "wb") : NULL;
    if (!list) {
        tmp_free(list_path);
        tmp_free(text);
        return NULL;
    }
    // ld64 reads one (underscored) name per line; GNU ld and lld a version-
    // script-shaped `{ name; ... };`.
    if (!mach_o) fputs("{\n", list);
    int written = 0;
    char* line = text;
    while (*line) {
        char* end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        size_t name_len = native_export_name(line, len, "TDBRS");
        if (name_len > 0) {
            fprintf(list, mach_o ? "%.*s\n" : "  %.*s;\n", (int)name_len, line);
            written++;
        }
        if (!end) break;
        line = end + 1;
    }
    if (!mach_o) fputs("};\n", list);
    fclose(list);
    tmp_free(text);
    if (written == 0) {
        delete_file(list_path);
        tmp_free(list_path);
        return NULL;
    }

    tmp_free(g_export_rsp);
    g_export_rsp = list_path;
    size_t n = strlen(list_path) + 64;
    char* flag = (char*)malloc(n);
    if (!flag) return NULL;
    snprintf(flag, n, mach_o ? "-Wl,-exported_symbols_list,%s" : "-Wl,--dynamic-list=%s", list_path);
    char* quoted = command_quote_arg(flag);
    tmp_free(flag);
    size_t q = quoted ? strlen(quoted) + 2 : 0;
    char* arg = quoted ? (char*)malloc(q) : NULL;
    if (arg) snprintf(arg, q, " %s", quoted);
    rt_free(quoted);
    return arg;
}
#endif

#ifdef _WIN32
// The Windows half of `exportDynamic`.
//
// A COFF executable exports nothing unless it was linked with an export table,
// so without one a program that loads code at run time -- the compiler's
// `run --jit`, resolving a jitted module's externals in its own process -- finds
// none of the symbols it carries and reports `Symbols not found: [ ... ]`. There
// is no flag: `-rdynamic` is not something clang-cl understands.
//
// **Read out of the objects rather than written down.** The target's native
// objects are the surface it means to export; a list kept anywhere else would be
// a second copy of it and would drift silently. native_export_symbols reads
// them.
//
// Best-effort: everything except `run --jit` works without an export table, so a
// missing llvm-nm says so and the link proceeds. Returns a malloc'd string of
// flags to append, or NULL.

static char* windows_export_flags(char** objs, int count, const char* exe_file) {
    char* text = native_export_symbols("llvm-nm", objs, count, exe_file);
    if (!text) {
        fprintf(stderr,
                "NOTE: llvm-nm did not run, so this program is linked without an\n"
                "      export table; code it loads at run time will not find its symbols.\n");
        return NULL;
    }

    // A name can be shorter than the flag that carries it, so the output length
    // is not an upper bound on the flags -- three times it is.
    size_t flags_size = strlen(text) * 3 + 64;
    char* flags = (char*)malloc(flags_size);
    if (!flags) { tmp_free(text); return NULL; }
    flags[0] = '\0';

    size_t used = 0;
    int exported = 0;
    char* line = text;
    while (*line) {
        char* end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);

        size_t name_len = native_export_name(line, len, "TDBR");
        if (name_len > 0) {
            used += (size_t)snprintf(flags + used, flags_size - used,
                                     " -Wl,/EXPORT:%.*s", (int)name_len, line);
            exported++;
        }

        if (!end) break;
        line = end + 1;
    }
    tmp_free(text);

    if (exported == 0) { tmp_free(flags); return NULL; }

    // **Through a response file, not on the command line.** cmd.exe refuses a
    // line longer than 8191 characters, and 191 exports are several thousand on
    // their own: CI's `prismio bootstrap` failed with "The command line is too
    // long." as soon as the quoting in front of it was fixed. clang expands
    // `@file` itself, one argument per whitespace-separated token; the names
    // are C identifiers, so none needs quoting. The file is removed after the
    // link (g_export_rsp).
    char* rsp_path = compiler_temp_path(exe_file, "exports.rsp");
    FILE* rsp = rsp_path ? fopen(rsp_path, "wb") : NULL;
    if (!rsp) {
        tmp_free(rsp_path);
        return flags;
    }
    for (char* c = flags; *c; c++) fputc(*c == ' ' ? '\n' : *c, rsp);
    fclose(rsp);
    tmp_free(flags);
    tmp_free(g_export_rsp);
    g_export_rsp = rsp_path;
    char* q_rsp_path = command_quote_arg(rsp_path);
    size_t arg_len = strlen(q_rsp_path) + 3;
    char* arg = (char*)malloc(arg_len);
    if (arg) snprintf(arg, arg_len, " @%s", q_rsp_path);
    rt_free(q_rsp_path);
    return arg;
}
#endif

// Mach-O only, and a warning rather than a failure if it does not work.
//
// A .dSYM is a copy of debug info that already exists somewhere else, so a
// program that built and linked is a program that runs. Failing the build
// because the bundle could not be written would turn a degraded -g into no
// binary at all. The warning names the tool so the cause is not a mystery.
static void write_dsym(const char* exe_file) {
#ifdef __APPLE__
    char* q_exe = command_quote_arg(exe_file);
    int len = (int)strlen(q_exe) + 64;
    char* command = (char*)malloc(len);
    snprintf(command, len, "dsymutil %s", q_exe);
    if (run_build_command(command) != 0) {
        fprintf(stderr,
                "warning: dsymutil failed; the binary has a debug map but no .dSYM,\n"
                "         so a debugger will find no source lines for it.\n");
    }
    tmp_free(command);
    rt_free(q_exe);
#else
    (void)exe_file; // ELF: the linker copied the debug sections into the binary
#endif
}

int ir_jit_run_file(const char* ir_path, const char* program_name);

// What the pinned seed still calls. The committed seed (bootstrap/seed.ll) is IR for an
// earlier compiler, linked against *these* C sources, so a function it names can
// leave only after the seed is refreshed (tools/refresh_seed.py). Kept, like
// `list_set_elem_inline`, only in a compiler built from repository sources:
// both build.ums and the bootstrap scripts define PRISMIO_BOOTSTRAP_COMPAT, and
// nothing a user program links does. A seed-built generation uses them only to
// build the next generation, which calls none of them. Delete all four with the
// next seed refresh.
#ifdef PRISMIO_BOOTSTRAP_COMPAT
int compiler_spawn_wait(const char* program, const char* directory);

int compiler_run_executable(const char* exe_file) {
    return compiler_spawn_wait(exe_file, "") == 0 ? 0 : 1;
}

// The seed's step runner handed this a tail already quoted for a shell.
int compiler_run_executable_with(const char* exe_file, const char* arguments) {
    char* q_exe = command_quote_arg(exe_file);
    size_t n = strlen(q_exe) + (arguments ? strlen(arguments) : 0) + 2;
    char* line = (char*)malloc(n);
    int result = 1;
    if (line) {
        snprintf(line, n, "%s %s", q_exe, arguments ? arguments : "");
        result = run_build_command(line);
        tmp_free(line);
    }
    rt_free(q_exe);
    return result;
}

int compiler_bootstrap_executable(const char* ir_file, const char* exe_file) {
    (void)ir_file;
    (void)exe_file;
    fprintf(stderr, "ERROR: this compiler predates native targets; build the compiler with "
                    "tools/bootstrap.py, or with `prismio build` in its checkout.\n");
    return 1;
}

int ir_jit_run_main(const char* program_name) {
    (void)program_name;
    fprintf(stderr, "ERROR: --jit needs a compiler built from this tree.\n");
    return 1;
}
#endif


// `run --jit`: the program's IR merged with its imported standard-library
// bitcode, exactly as a build merges it, then run in this process. Not with the
// runtime modules -- this process carries the runtime and exports it, which is
// how the jitted module's runtime calls resolve -- so the merge is the build's
// with `runtime = "none"`.
int compiler_jit_run(const char* ir_file, const char* program_name) {
    int saved = g_installed_runtime;
    g_installed_runtime = 0;
    char* merged = merge_libraries_into_program(ir_file, ir_file);
    g_installed_runtime = saved;
    if (!merged) return 1;
    diag_progress_clear();
    int status = ir_jit_run_file(merged, program_name);
    delete_file(merged);
    tmp_free(merged);
    return status;
}

// Imported PLIB modules and, unless the target declared `runtime = "none"`, every
// runtime bitcode module are merged into the program before final
// optimisation; the target's native sources are compiled beside it and linked
// with the program object.
// The failure core every freestanding program needs, added unless the program
// brought a source of its own for it. Found in an installed toolchain's
// `lib/runtime/freestanding/`, or in a checkout's `runtime/freestanding/`. Not
// finding it is not an error here: a program that never fails does not reference
// it, and one that does gets the linker's undefined-symbol report, which names the
// function.
static void add_freestanding_core_file(const char* name) {
    for (int i = 0; i < g_native_source_count; i++) {
        if (strcmp(path_file_name(g_native_sources[i]), name) == 0) return;
    }
    char lib_entry[128];
    char toolchain_entry[128];
    snprintf(lib_entry, sizeof(lib_entry), "runtime/freestanding/%s", name);
    snprintf(toolchain_entry, sizeof(toolchain_entry), "freestanding/%s", name);
    char path[1024];
    char object[64];
    snprintf(object, sizeof(object), "%.*so", (int)strlen(name) - 1, name);
    if (find_prebuilt_freestanding(path, sizeof(path), object)
        || find_in_lib_dir(path, sizeof(path), lib_entry)
        || find_toolchain_entry(path, sizeof(path), "runtime", toolchain_entry)) {
        compiler_native_source(path);
    }
}

// Both cores: panic.c, and libc.c with the weak `memcpy` family LLVM lowers copies
// to and the freestanding runtime calls. A wasm module also takes libc.c always and
// wasm.c, its allocator and 128-bit arithmetic; wasm-ld drops what nothing calls.
static void add_freestanding_panic_core(void) {
    if (!g_freestanding) return;
    add_freestanding_core_file("panic.c");
    if (g_freestanding_runtime || target_is_wasm()) add_freestanding_core_file("libc.c");
    if (target_is_wasm()) add_freestanding_core_file("wasm.c");
}

static int native_sources_include(const char* name) {
    for (int i = 0; i < g_native_source_count; i++) {
        if (strcmp(path_file_name(g_native_sources[i]), name) == 0) return 1;
    }
    return 0;
}

int compiler_build_executable(const char* ir_file, const char* exe_file) {
    add_freestanding_panic_core();
    if (compiler_prepare_output_path(exe_file) != 0) {
        fprintf(stderr, "ERROR: could not create output directory\n");
        return 1;
    }
    if (!compiler_link_inputs_supported()) return 1;

    // In memory unless clang is the one reading it (PRISMIO_CODEGEN=clang). The
    // path is still made: it is how ir_emit_object recognises the module.
    // A program that links the installed runtime merges its bitcode, so the list and string
    // accessors codegen emits inline. A target with `runtime = "none"` links the runtime as
    // C it compiles itself, and without this its every `Vec` read outside a proven loop is a
    // call into a separate object -- the Prismio compiler, which is such a target, paid 20%
    // on IR emission for it once the AIF engine was written in Prismio. The curated module
    // is the same bodies as `available_externally`, so a call the inliner declines still
    // resolves to the object the target links.
    char* curated_ir = NULL;
    const char* program_ir = ir_file;
    if (!g_installed_runtime && !g_freestanding && inline_runtime_enabled()
            && native_sources_include("lang_runtime.c")) {
        char flags[256];
        macos_min_flag(flags, sizeof(flags));
        curated_ir = merge_curated_into_program(ir_file, flags);
        if (curated_ir) program_ir = curated_ir;
    }
    ir_hold_merged_module(!codegen_uses_clang());
    char* merged_ir = merge_libraries_into_program(program_ir, exe_file);
    ir_hold_merged_module(0);
    if (curated_ir) {
        delete_file(curated_ir);
        tmp_free(curated_ir);
    }
    if (!merged_ir) return 1;

    char* program_obj = compiler_temp_obj_path(exe_file, "program");
    int partition_objects = 0;
    int result = compile_ir_to_object(merged_ir, program_obj, &partition_objects);

    int native_count = g_native_source_count;
    char** objects = native_count > 0 ? (char**)calloc((size_t)native_count, sizeof(char*)) : NULL;
    int* cached = native_count > 0 ? (int*)calloc((size_t)native_count, sizeof(int)) : NULL;
    if (native_count > 0 && (!objects || !cached)) result = 1;
    if (result == 0) result = compile_native_sources(exe_file, objects, cached);

    char* extra = NULL;
    if (result == 0) {
        extra = objects ? native_object_arguments(objects) : NULL;
        if (objects && !extra) result = 1;
    }
    // The program's other codegen partitions link beside its first object,
    // ahead of the native ones, as the one object used to.
    for (int p = 1; p <= partition_objects && result == 0; p++) {
        char path[1200];
        ir_partition_object_path(program_obj, p, path, sizeof(path));
        char* quoted = command_quote_arg(path);
        size_t n = strlen(quoted) + (extra ? strlen(extra) : 0) + 2;
        char* joined = quoted ? (char*)malloc(n) : NULL;
        if (!joined) {
            result = 1;
        } else {
            snprintf(joined, n, " %s%s", quoted, extra ? extra : "");
            tmp_free(extra);
            extra = joined;
        }
        rt_free(quoted);
    }
    if (result == 0 && g_export_dynamic) {
#ifdef _WIN32
        char* exports = windows_export_flags(objects, native_count, exe_file);
        // /Brepro for the reason link_program_msvc passes it, on the driver path
        // it replaces here: a toolchain host's standard library is keyed on the
        // host's bytes, and a wall-clock PE timestamp made every rebuild a miss.
        const char* tail = " -Wl,/Brepro";
#else
        char* exports = unix_export_flags(objects, native_count, exe_file);
        const char* tail = exports ? "" : " -rdynamic";
#endif
        size_t n = (extra ? strlen(extra) : 0) + (exports ? strlen(exports) : 0) + strlen(tail) + 1;
        char* joined = (char*)malloc(n);
        if (joined) {
            snprintf(joined, n, "%s%s%s", extra ? extra : "", exports ? exports : "", tail);
            tmp_free(extra);
            extra = joined;
        } else {
            result = 1;
        }
        tmp_free(exports);
    }

    if (result == 0) {
        g_link_extra = extra ? extra : "";
        g_link_partitions = partition_objects;
#ifdef __APPLE__
        // ld64 writes each object's modification time into the debug map unless told not
        // to, and that time is the only thing left that differs between two identical
        // links. Set for the linker alone: `run` starts the program in this environment.
        int zero_dates = getenv("ZERO_AR_DATE") == NULL && setenv("ZERO_AR_DATE", "1", 0) == 0;
#endif
        result = link_program_object(program_obj, exe_file);
#ifdef __APPLE__
        if (zero_dates) unsetenv("ZERO_AR_DATE");
#endif
        g_link_extra = "";
        g_link_partitions = 0;
    }
    if (g_export_rsp) {
        delete_file(g_export_rsp);
        tmp_free(g_export_rsp);
        g_export_rsp = NULL;
    }

    // Before the object goes away, and only while it is still there to walk. See
    // g_debug_info: on Mach-O the executable carries a debug map, not DWARF, and
    // the DWARF it points at is in the object file the next line deletes.
    if (result == 0 && g_debug_info && target_is_mach_o()) {
        write_dsym(exe_file);
        char dwarf[2048];
        snprintf(dwarf, sizeof(dwarf), "%s.dSYM/Contents/Resources/DWARF/%s", exe_file,
                 path_file_name(exe_file));
        record_input("made", dwarf);
    }

    for (int i = 0; i < native_count && objects; i++) {
        if (objects[i] && !cached[i]) delete_file(objects[i]);
        rt_free(objects[i]);
    }
    tmp_free(objects);
    tmp_free(cached);
    tmp_free(extra);
    delete_file(program_obj);
    for (int p = 1; p <= partition_objects; p++) {
        char path[1200];
        ir_partition_object_path(program_obj, p, path, sizeof(path));
        delete_file(path);
    }
    delete_file(merged_ir);
    ir_release_held_module();
    discard_curated_raw_ir();
    tmp_free(program_obj);
    tmp_free(merged_ir);
    return result;
}

// The path in the *command* position needs more care than one in an argument
// position, which is why this does not just quote and go.
//
// On Windows, `prismio run app.psm -o build/app.exe` failed outright: cmd.exe
// reads `build/app.exe` as the command `build` with the switch `/app.exe`, even
// quoted. It then reported "Program exited with failure" -- blaming the compiled
// program for a mistake the compiler made invoking it. A forward slash in `-o`
// is a completely ordinary thing to write, so normalise instead of rejecting.
//
// Everywhere else the separator is left alone: llc and clang take forward
// slashes happily, and only the command position is parsed by the shell this way.
static char* run_command_path(const char* exe_file) {
    size_t len = strlen(exe_file);
    // Room for a leading "./" (or ".\") if the path has no directory part.
    char* path = (char*)malloc(len + 3);
    if (!path) return NULL;

    int has_separator = 0;
    for (size_t i = 0; i < len; i++) {
        if (exe_file[i] == '/' || exe_file[i] == '\\') has_separator = 1;
    }

    size_t out = 0;
    // A bare name would otherwise be looked up on PATH first, which can run a
    // different program with the same name than the one just built.
    if (!has_separator) {
        path[out++] = '.';
        path[out++] = PRISMIO_PATH_SEP;
    }

    for (size_t i = 0; i < len; i++) {
        char c = exe_file[i];
        path[out++] = (c == '/' || c == '\\') ? PRISMIO_PATH_SEP : c;
    }
    path[out] = '\0';
    return path;
}

static int compiler_hosted_env_begin(char** saved, int* was_set) {
    const char* current = getenv("PRISMIO_INTERNAL_HOSTED");
    *saved = NULL;
    *was_set = current != NULL;
    if (current) {
        *saved = (char*)malloc(strlen(current) + 1);
        if (!*saved) return 1;
        strcpy(*saved, current);
    }
#ifdef _WIN32
    if (_putenv_s("PRISMIO_INTERNAL_HOSTED", "1") != 0) return 1;
#else
    if (setenv("PRISMIO_INTERNAL_HOSTED", "1", 1) != 0) return 1;
#endif
    return 0;
}

static void compiler_hosted_env_end(char* saved, int was_set) {
#ifdef _WIN32
    _putenv_s("PRISMIO_INTERNAL_HOSTED", was_set ? saved : "");
#else
    if (was_set) setenv("PRISMIO_INTERNAL_HOSTED", saved, 1);
    else unsetenv("PRISMIO_INTERNAL_HOSTED");
#endif
    tmp_free(saved);
}

// Read once and then removed from the environment. The marker is an instruction
// to *this* process -- do not route, a launcher is waiting on you -- and every
// program a hosted compiler starts inherited it: a `prismio` that a project
// command or a user's program ran in turn believed it was hosted too, and never
// routed to the project's compiler. The children that do need it (a probe, a
// forward) have it set around their spawn by compiler_hosted_env_begin.
int compiler_is_hosted(void) {
    static int hosted = -1;
    if (hosted >= 0) return hosted;
    const char* value = getenv("PRISMIO_INTERNAL_HOSTED");
    hosted = value && value[0] == '1' && value[1] == '\0';
#ifdef _WIN32
    _putenv_s("PRISMIO_INTERNAL_HOSTED", "");
#else
    unsetenv("PRISMIO_INTERNAL_HOSTED");
#endif
    return hosted;
}

int compiler_is_current_executable(const char* path) {
    if (!path || !path[0]) return 0;
#ifdef _WIN32
    char current[MAX_PATH];
    char candidate[MAX_PATH];
    DWORD current_len = GetModuleFileNameA(NULL, current, MAX_PATH);
    DWORD candidate_len = GetFullPathNameA(path, MAX_PATH, candidate, NULL);
    if (current_len == 0 || current_len >= MAX_PATH ||
        candidate_len == 0 || candidate_len >= MAX_PATH) {
        return 0;
    }
    return _stricmp(current, candidate) == 0;
#else
    char* directory = prismio_executable_directory();
    if (!directory || prismio_argc < 1 || !prismio_argv || !prismio_argv[0]) {
        rt_free(directory);
        return 0;
    }

    const char* leaf = path_file_name(prismio_argv[0]);
    size_t current_len = strlen(directory) + strlen(leaf) + 2;
    char* current = (char*)malloc(current_len);
    if (!current) {
        rt_free(directory);
        return 0;
    }
    snprintf(current, current_len, "%s/%s", directory, leaf);

    struct stat current_stat;
    struct stat candidate_stat;
    int same = stat(current, &current_stat) == 0 &&
               stat(path, &candidate_stat) == 0 &&
               current_stat.st_dev == candidate_stat.st_dev &&
               current_stat.st_ino == candidate_stat.st_ino;
    tmp_free(current);
    rt_free(directory);
    return same;
#endif
}

// Starting another program: an argument vector, a working directory, and its own
// exit status back.
//
// **Everything the driver runs on a user's behalf goes through here** -- the
// program `run` just built, each `run`/`shell` step of a project command, the
// project host a launcher forwards to, and the probes that ask a host whether it
// starts. They used to be shell lines built with command_quote_arg and handed
// to system(), and that failed three ways at once: an argument the user typed
// was shell syntax (`prismio sh '$(whoami)'` ran the substitution), every exit
// status came back as 0 or 1, and Windows' _spawnv joins arguments with spaces
// without quoting them, so a forwarded path with a space in it arrived as two.
// proc_spawn_* already had the answer -- posix_spawnp on one side and
// CreateProcess with CommandLineToArgvW's quoting on the other -- because
// std.process needed it first.
//
// `directory` is changed around the spawn rather than passed to it: posix_spawn's
// chdir action is a non-portable extension, and the driver starts one child at
// a time from the main thread, which is the condition that makes a process-wide
// chdir safe. It is restored before waiting, so nothing the parent does while
// the child runs sees it.
//
// Answers the child's status (128 + the signal, on POSIX, for one that was
// killed), or -1 when the program could not be started at all, having said why
// unless `quiet`.
static int spawn_and_wait(const char* program, char** arguments, int count,
                          const char* directory, int quiet) {
    char* saved = NULL;
    if (directory && directory[0]) {
#ifdef _WIN32
        saved = _getcwd(NULL, 0);
        int moved = saved && _chdir(directory) == 0;
#else
        saved = getcwd(NULL, 0);
        int moved = saved && chdir(directory) == 0;
#endif
        if (!moved) {
            if (!quiet) fprintf(stderr, "error: cannot enter %s: %s\n", directory, strerror(errno));
            tmp_free(saved);
            return -1;
        }
    }

    proc_spawn_begin(program);
    for (int i = 0; i < count; i++) proc_spawn_arg(arguments[i]);
    int output = quiet ? PRISMIO_STDIO_DISCARD : PRISMIO_STDIO_INHERIT;
    if (!quiet) diag_progress_clear();
    PrismioSpawnOut out;
    int started = proc_spawn_run(PRISMIO_STDIO_INHERIT, output, output, &out);

    if (saved) {
#ifdef _WIN32
        (void)_chdir(saved);
#else
        (void)chdir(saved);
#endif
        tmp_free(saved);
    }

    if (started != 0) {
        if (!quiet) {
#ifdef _WIN32
            fprintf(stderr, "error: could not start %s (Windows error %d)\n",
                    program, (int)out.error);
#else
            fprintf(stderr, "error: could not start %s: %s\n", program, strerror((int)out.error));
#endif
        }
        return -1;
    }
    return proc_wait(out.handle);
}

// The argument vector for the next compiler_spawn_wait, built one argument per
// call because a List does not cross the FFI boundary -- the shape proc_spawn_arg
// has for the same reason. Plain malloc: this runtime frees all of it.
static char** g_pending_args = NULL;
static int g_pending_count = 0;
static int g_pending_cap = 0;

static void pending_args_clear(void) {
    for (int i = 0; i < g_pending_count; i++) tmp_free(g_pending_args[i]);
    g_pending_count = 0;
}

void compiler_spawn_arg(const char* argument) {
    if (!argument) return;
    if (g_pending_count == g_pending_cap) {
        int grown = g_pending_cap ? g_pending_cap * 2 : 8;
        char** bigger = (char**)tmp_realloc(g_pending_args, (size_t)grown * sizeof(char*));
        if (!bigger) return;
        g_pending_args = bigger;
        g_pending_cap = grown;
    }
    size_t n = strlen(argument) + 1;
    char* copy = (char*)malloc(n);
    if (!copy) return;
    memcpy(copy, argument, n);
    g_pending_args[g_pending_count++] = copy;
}

// The pending vector itself, for the one runner that is not a process: `--jit`
// calls the program's `main` in this process and hands it the same arguments.
char** compiler_pending_arguments(int* count) {
    *count = g_pending_count;
    return g_pending_args;
}

// Runs `program` with the arguments added since the last call, in `directory`
// ("" keeps this process's). A program named without a separator is looked up
// on PATH, so a caller that means a file it built passes a path with one.
int compiler_spawn_wait(const char* program, const char* directory) {
    int status = spawn_and_wait(program, g_pending_args, g_pending_count, directory, 0);
    pending_args_clear();
    return status;
}

// Whether `name` would be found on PATH -- what picks `py -3` over the `python`
// that Windows may only have as a Microsoft Store stub.
int compiler_program_on_path(const char* name) {
#ifdef _WIN32
    char found[MAX_PATH];
    return SearchPathA(NULL, name, ".exe", MAX_PATH, found, NULL) > 0 ? 1 : 0;
#else
    const char* path = getenv("PATH");
    if (!path || !name || !name[0]) return 0;
    size_t name_len = strlen(name);
    while (*path) {
        const char* end = strchr(path, ':');
        size_t dir_len = end ? (size_t)(end - path) : strlen(path);
        char* candidate = (char*)malloc(dir_len + name_len + 2);
        if (!candidate) return 0;
        snprintf(candidate, dir_len + name_len + 2, "%.*s/%s", (int)dir_len, path, name);
        int runnable = access(candidate, X_OK) == 0;
        tmp_free(candidate);
        if (runnable) return 1;
        if (!end) break;
        path = end + 1;
    }
    return 0;
#endif
}

// The global compiler is a launcher once a project host exists. The command is
// forwarded as an argument vector, so every byte of every argument reaches the
// host unchanged, and the host's exit status is the command's.
int compiler_forward_cli(const char* host) {
    if (!host || !host[0] || prismio_argc < 1 || !prismio_argv) return 1;

    char* saved = NULL;
    int was_set = 0;
    if (compiler_hosted_env_begin(&saved, &was_set) != 0) {
        tmp_free(saved);
        return 1;
    }
    int status = spawn_and_wait(host, prismio_argv + 1, prismio_argc - 1, "", 0);
    compiler_hosted_env_end(saved, was_set);
    return status < 0 ? 1 : status;
}

// Ask another compiler one silent question and report only whether it answered.
//
// The child runs with PRISMIO_INTERNAL_HOSTED set, which is what makes the
// answer that binary's own: without it a probed compiler that is itself a
// launcher would forward the question to a third one and report on that
// instead. Output is discarded because a project build should report the
// selected host, not print a version banner or a diagnostic in its middle.
static int compiler_probe_executable(const char* exe_file, char** arguments, int count) {
    char* normalized = run_command_path(exe_file);
    if (!normalized) return 1;

    char* saved = NULL;
    int was_set = 0;
    if (compiler_hosted_env_begin(&saved, &was_set) != 0) {
        tmp_free(saved);
        tmp_free(normalized);
        return 1;
    }
    int status = spawn_and_wait(normalized, arguments, count, "", 1);
    compiler_hosted_env_end(saved, was_set);
    tmp_free(normalized);
    return status == 0 ? 0 : 1;
}

// A compiler candidate is not allowed to displace the last known-good local
// generation merely because clang linked it. Starting it with the cheapest
// side-effect-free command catches a bad image, a missing dynamic dependency,
// and an architecture mismatch before promotion.
int compiler_check_executable(const char* exe_file) {
    char* arguments[] = { "--version" };
    return compiler_probe_executable(exe_file, arguments, 1);
}

// The token this compiler emits code against. See PRISMIO_HOST_ABI in
// prismio_runtime.h for what a bump means and when to pay for one.
const char* compiler_host_abi(void) {
    return PRISMIO_HOST_ABI;
}

// Whether a project-local compiler emits code the current runtime still
// defines. `--internal-host-abi` is hidden and takes the asking compiler's own
// token -- this runtime's PRISMIO_HOST_ABI, since the asker is the binary this
// file is linked into -- so there are three outcomes and all of them are the
// same answer here:
// the host agrees and exits 0; it disagrees and exits 1; or it predates the
// command entirely, rejects the argument as unknown, and exits 1 -- which is
// exactly the "older than the question" case, reported without the old compiler
// having had to know it would one day be asked.
//
int compiler_check_host_abi(const char* exe_file) {
    char* arguments[] = { "--internal-host-abi", PRISMIO_HOST_ABI };
    return compiler_probe_executable(exe_file, arguments, 2);
}

// A file's bytes, in a block the caller releases with tmp_free().
static int read_binary_file(const char* path, unsigned char** data, size_t* size) {
    *data = NULL;
    *size = 0;
    FILE* file = fopen(path, "rb");
    if (!file) return 1;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return 1;
    }
    long length = ftell(file);
    if (length < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return 1;
    }
    unsigned char* buffer = (unsigned char*)malloc((size_t)length + 1);
    if (!buffer) {
        fclose(file);
        return 1;
    }
    if (length > 0 && fread(buffer, 1, (size_t)length, file) != (size_t)length) {
        tmp_free(buffer);
        fclose(file);
        return 1;
    }
    fclose(file);
    *data = buffer;
    *size = (size_t)length;
    return 0;
}

// The directory holding `path`, canonical: absolute, with `.` and `..` resolved.
//
static void write_u32_le(unsigned char* p, unsigned value) {
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)((value >> (8 * i)) & 0xFF);
}

static void write_u64_le(unsigned char* p, unsigned long long value) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)((value >> (8 * i)) & 0xFF);
}

// The PLIB being assembled by `--emit plib`: one section per target, in the order they are
// added, then compiler_plib_write puts the whole file down.
typedef struct {
    char triple[PRISMIO_PLIB_TRIPLE_MAX + 1];
    unsigned char* code;
    size_t code_size;
    unsigned char* verify_code;
    size_t verify_size;
} PrismioPlibOutput;

static PrismioPlibOutput prismio_plib_output[PRISMIO_PLIB_SECTIONS_MAX];
static int prismio_plib_output_count;

void compiler_plib_begin(void) {
    for (int i = 0; i < prismio_plib_output_count; i++) {
        tmp_free(prismio_plib_output[i].code);
        tmp_free(prismio_plib_output[i].verify_code);
    }
    prismio_plib_output_count = 0;
}

// The textual IR of one module, emitted normally and under `--verify`, assembled into the
// section a build for `triple` ("" for the host) links. Returns 0 on success.
int compiler_plib_add_section(const char* triple, const char* ir_path,
                              const char* verify_ir_path) {
    if (prismio_plib_output_count >= PRISMIO_PLIB_SECTIONS_MAX
        || strlen(triple) > PRISMIO_PLIB_TRIPLE_MAX) {
        fprintf(stderr, "ERROR: too many targets, or too long a target, for one PLIB\n");
        return 1;
    }
    PrismioPlibOutput* section = &prismio_plib_output[prismio_plib_output_count];
    memset(section, 0, sizeof(*section));
    snprintf(section->triple, sizeof(section->triple), "%s", triple);
    if (ir_library_bitcode(ir_path, triple, &section->code, &section->code_size) != 0
        || ir_library_bitcode(verify_ir_path, triple, &section->verify_code,
                              &section->verify_size) != 0) {
        tmp_free(section->code);
        return 1;
    }
    prismio_plib_output_count++;
    return 0;
}

int compiler_promote_executable(const char* candidate_file, const char* active_file);

// Writes the PLIB (compiler_plib_import says its layout) from the sections added since
// compiler_plib_begin. The interface is the source file's bytes: generic bodies have to be
// instantiated against the importing program's concrete types. Returns 0 on success.
int compiler_plib_write(const char* output, const char* module, const char* meta,
                        const char* source_path) {
    unsigned char* interface = NULL;
    size_t interface_size = 0;
    if (prismio_plib_output_count == 0
        || read_binary_file(source_path, &interface, &interface_size) != 0) {
        tmp_free(interface);
        return 1;
    }
    size_t module_len = strlen(module);
    size_t meta_len = strlen(meta);
    unsigned char header[PRISMIO_PLIB_HEADER];
    memcpy(header, "PRPLIB4\n", 8);
    write_u32_le(header + 8, (unsigned)module_len);
    write_u32_le(header + 12, (unsigned)meta_len);
    write_u64_le(header + 16, (unsigned long long)interface_size);
    write_u32_le(header + 24, (unsigned)prismio_plib_output_count);

    // Written beside the output and renamed onto it, so an interrupted write never leaves a
    // module that exists and cannot be read.
    size_t partial_size = strlen(output) + 32;
    char* partial = (char*)malloc(partial_size);
    if (!partial) {
        tmp_free(interface);
        return 1;
    }
    snprintf(partial, partial_size, "%s.%d.part", output, PRISMIO_GETPID());
    int failed = compiler_prepare_output_path(output) != 0;
    FILE* file = failed ? NULL : fopen(partial, "wb");
    if (file) {
        failed = fwrite(header, 1, sizeof(header), file) != sizeof(header)
                 || fwrite(module, 1, module_len, file) != module_len
                 || fwrite(meta, 1, meta_len, file) != meta_len
                 || (interface_size
                     && fwrite(interface, 1, interface_size, file) != interface_size);
        for (int i = 0; i < prismio_plib_output_count && !failed; i++) {
            PrismioPlibOutput* part = &prismio_plib_output[i];
            size_t triple_len = strlen(part->triple);
            unsigned char section[20];
            write_u32_le(section, (unsigned)triple_len);
            write_u64_le(section + 4, (unsigned long long)part->code_size);
            write_u64_le(section + 12, (unsigned long long)part->verify_size);
            failed = fwrite(section, 1, sizeof(section), file) != sizeof(section)
                     || fwrite(part->triple, 1, triple_len, file) != triple_len
                     || fwrite(part->code, 1, part->code_size, file) != part->code_size
                     || fwrite(part->verify_code, 1, part->verify_size, file)
                            != part->verify_size;
        }
        if (fclose(file) != 0) failed = 1;
        if (!failed && compiler_promote_executable(partial, output) != 0) failed = 1;
        if (failed) delete_file(partial);
    } else {
        failed = 1;
    }
    tmp_free(partial);
    tmp_free(interface);
    return failed;
}

// A file's content, hashed (FNV-1a over its bytes), as 16 hex digits; "" when it cannot be
// read. `prismio --internal-file-hash` answers this, so a build step that keys a cache on a
// file -- the compiler binary among them -- has no second definition of the hash.
char* compiler_file_hash(const char* path) {
    unsigned char* data = NULL;
    size_t size = 0;
    char* out = (char*)rt_base_alloc(17);
    out[0] = '\0';
    if (read_binary_file(path, &data, &size) != 0) return out;
    snprintf(out, 17, "%016llx", fnv1a_raw(PRISMIO_FNV_OFFSET, data, size));
    tmp_free(data);
    return out;
}

// Package containers hold named byte ranges. They have no paths supplied by an
// archive: the caller chooses each output path after validating the graph.
static const char package_magic[] = "PRPKG1\n";

int compiler_package_start(const char* path) {
    if (compiler_prepare_output_path(path) != 0) return 1;
    FILE* file = fopen(path, "wb");
    if (!file) return 1;
    int failed = fwrite(package_magic, 1, sizeof(package_magic) - 1, file) != sizeof(package_magic) - 1;
    return fclose(file) != 0 || failed;
}

static int package_copy(FILE* from, FILE* to, unsigned long long size) {
    unsigned char buf[16384];
    while (size > 0) {
        size_t n = size < sizeof(buf) ? (size_t)size : sizeof(buf);
        if (fread(buf, 1, n, from) != n || fwrite(buf, 1, n, to) != n) return 1;
        size -= n;
    }
    return 0;
}

static FILE* package_append_record(const char* path, const char* name, unsigned long long size) {
    size_t len = strlen(name);
    if (!len || len > 255) return NULL;
    FILE* file = fopen(path, "ab");
    if (!file) return NULL;
    unsigned char header[12];
    write_u32_le(header, (unsigned)len);
    write_u64_le(header + 4, size);
    if (fwrite(header, 1, sizeof(header), file) != sizeof(header) || fwrite(name, 1, len, file) != len) {
        fclose(file);
        return NULL;
    }
    return file;
}

int compiler_package_append_text(const char* path, const char* name, const char* text) {
    size_t size = strlen(text);
    FILE* file = package_append_record(path, name, size);
    if (!file) return 1;
    int failed = fwrite(text, 1, size, file) != size;
    return fclose(file) != 0 || failed;
}

int compiler_package_append(const char* path, const char* name, const char* input) {
    FILE* from = fopen(input, "rb");
    if (!from) return 1;
    long size = (fseek(from, 0, SEEK_END) == 0) ? ftell(from) : -1;
    FILE* to = size >= 0 && fseek(from, 0, SEEK_SET) == 0
        ? package_append_record(path, name, (unsigned long long)size) : NULL;
    int failed = !to || package_copy(from, to, (unsigned long long)size) != 0;
    if (to && fclose(to) != 0) failed = 1;
    fclose(from);
    return failed;
}

static FILE* package_record(const char* path, const char* key, unsigned long long* length) {
    FILE* file = fopen(path, "rb");
    if (!file) return NULL;
    char magic[sizeof(package_magic) - 1];
    long end = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (end < (long)sizeof(magic) || fseek(file, 0, SEEK_SET) != 0
        || fread(magic, 1, sizeof(magic), file) != sizeof(magic)
        || memcmp(magic, package_magic, sizeof(magic)) != 0) {
        fclose(file);
        return NULL;
    }
    unsigned char header[12];
    while (fread(header, 1, sizeof(header), file) == sizeof(header)) {
        unsigned size = read_u32_le(header);
        unsigned long long bytes = read_u64_le(header + 4);
        char name[256];
        if (!size || size >= sizeof(name) || fread(name, 1, size, file) != size) break;
        long offset = ftell(file);
        if (offset < 0 || offset > end || bytes > (unsigned long long)(end - offset)) break;
        if (strlen(key) == size && memcmp(name, key, size) == 0) {
            *length = bytes;
            return file;
        }
        if (fseek(file, offset + (long)bytes, SEEK_SET) != 0) break;
    }
    fclose(file);
    return NULL;
}

char* compiler_package_text(const char* path, const char* key) {
    unsigned long long size = 0;
    FILE* file = package_record(path, key, &size);
    if (!file) return plib_empty();
    char* text = size <= 64ULL * 1024 * 1024 ? plib_read_text(file, path, size, key) : plib_empty();
    fclose(file);
    return text;
}

int compiler_package_extract(const char* path, const char* key, const char* output) {
    unsigned long long size = 0;
    FILE* from = package_record(path, key, &size);
    if (!from) return 1;
    FILE* to = compiler_prepare_output_path(output) == 0 ? fopen(output, "wb") : NULL;
    int failed = !to || package_copy(from, to, size) != 0;
    if (to && fclose(to) != 0) failed = 1;
    fclose(from);
    if (failed && to) delete_file(output);
    return failed;
}

void* compiler_package_lock(const char* path) {
    if (compiler_prepare_output_path(path) != 0) return NULL;
    FILE* file = fopen(path, "ab");
    if (!file) return NULL;
#ifdef _WIN32
    OVERLAPPED range = {0};
    HANDLE handle = (HANDLE)_get_osfhandle(_fileno(file));
    int failed = !LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &range);
#else
    int status;
    do { status = flock(fileno(file), LOCK_EX); } while (status != 0 && errno == EINTR);
    int failed = status != 0;
#endif
    if (failed) { fclose(file); return NULL; }
    return file;
}

void compiler_package_unlock(void* lock) {
    if (lock) fclose((FILE*)lock);
}

// Candidate and active are siblings, so this is one same-filesystem operation.
// The child compiler has exited before it gets here, which makes replacement
// valid on Windows too; the UMS side refuses to promote over the executable that
// owns the orchestrating process.
int compiler_promote_executable(const char* candidate_file, const char* active_file) {
#ifdef _WIN32
    return MoveFileExA(candidate_file, active_file,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : 1;
#else
    return rename(candidate_file, active_file) == 0 ? 0 : 1;
#endif
}

// Trusting a project host
//
// `toolchain.host` names a file the launcher will execute on every command,
// `--version` and `check` included -- and the IntelliJ plugin runs `check` when a
// file is opened. A repository that committed an executable at that path had it
// run by opening the project. The generation handshake is no defence: any
// program that exits 0 passes it.
//
// So a host is only run if this machine promoted it. Promotion writes
// `<host>.trusted` beside it with the file's identity: device, inode (the file
// index on Windows), size and modification time to the nanosecond. A clone
// cannot bring a matching stamp, because the inode and the mtime are assigned
// when the checkout writes the file, and a host that is replaced or edited
// after promotion stops matching. **The device number is written and, off
// Windows, not compared** (host_stamp_fields): it names a mount rather than a
// file. macOS has given one volume another number with the file unchanged, and
// a host built here then read as one that was not.
static int host_identity(const char* path, char* out, size_t size) {
#ifdef _WIN32
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                              FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, NULL);  // a directory opens only with this
    if (file == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info;
    int ok = GetFileInformationByHandle(file, &info) != 0;
    CloseHandle(file);
    if (!ok) return 0;
    snprintf(out, size, "%lu %lu %lu %lu %lu %lu %lu",
             (unsigned long)info.dwVolumeSerialNumber,
             (unsigned long)info.nFileIndexHigh, (unsigned long)info.nFileIndexLow,
             (unsigned long)info.nFileSizeHigh, (unsigned long)info.nFileSizeLow,
             (unsigned long)info.ftLastWriteTime.dwHighDateTime,
             (unsigned long)info.ftLastWriteTime.dwLowDateTime);
    return 1;
#else
    struct stat st;
    if (stat(path, &st) != 0) return 0;
#ifdef __APPLE__
    long long nanoseconds = (long long)st.st_mtimespec.tv_nsec;
#else
    long long nanoseconds = (long long)st.st_mtim.tv_nsec;
#endif
    snprintf(out, size, "%llu %llu %lld %lld %lld",
             (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
             (long long)st.st_size, (long long)st.st_mtime, nanoseconds);
    return 1;
#endif
}

// The build cache's view of a project build (src/project/fresh.psm).

// A file or directory's identity without its bytes, "" when it cannot be had. The
// device number is left out, as the host stamp leaves it out of its comparison.
char* compiler_file_stamp(const char* path) {
    char identity[256];
    if (!host_identity(path, identity, sizeof(identity))) return seam_string("");
#ifdef _WIN32
    return seam_string(identity);
#else
    const char* after_device = strchr(identity, ' ');
    return seam_string(after_device ? after_device + 1 : "");
#endif
}

// Whether `path` was modified after `than` was, or either cannot be asked.
int compiler_file_newer(const char* path, const char* than) {
#if defined(_WIN32)
    // `stat`'s `st_mtime` is whole seconds, so every input written in the same second as the
    // build's start stamp read as "changed while building" and a project built right after
    // its files were made was never recorded (ums_build_cache, CI 2026-12-09). The file
    // system's own 100 ns time is what is compared.
    WIN32_FILE_ATTRIBUTE_DATA first, second;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &first) ||
        !GetFileAttributesExA(than, GetFileExInfoStandard, &second)) return 1;
    ULARGE_INTEGER x, y;
    x.LowPart = first.ftLastWriteTime.dwLowDateTime;
    x.HighPart = first.ftLastWriteTime.dwHighDateTime;
    y.LowPart = second.ftLastWriteTime.dwLowDateTime;
    y.HighPart = second.ftLastWriteTime.dwHighDateTime;
    return x.QuadPart >= y.QuadPart;
#else
    struct stat a, b;
    if (stat(path, &a) != 0 || stat(than, &b) != 0) return 1;
#if defined(__APPLE__)
    if (a.st_mtime != b.st_mtime) return a.st_mtime > b.st_mtime;
    return a.st_mtimespec.tv_nsec > b.st_mtimespec.tv_nsec;
#else
    if (a.st_mtime != b.st_mtime) return a.st_mtime > b.st_mtime;
    return a.st_mtim.tv_nsec > b.st_mtim.tv_nsec;
#endif
#endif
}

static char* host_stamp_path(const char* host) {
    size_t n = strlen(host) + sizeof(".trusted");
    char* path = (char*)malloc(n);
    if (path) snprintf(path, n, "%s.trusted", host);
    return path;
}

#define HOST_STAMP_HEADER "prismio-host-stamp 1\n"

// The part of a stamp that has to match, or NULL for text that is not one. The
// format keeps the device number, so an older launcher still reads a new stamp.
static const char* host_stamp_fields(const char* stamp) {
    size_t header = sizeof(HOST_STAMP_HEADER) - 1;
    if (strncmp(stamp, HOST_STAMP_HEADER, header) != 0) return NULL;
#ifdef _WIN32
    return stamp + header;
#else
    return strchr(stamp + header, ' ');
#endif
}

int compiler_host_stamp_write(const char* host) {
    char identity[256];
    if (!host_identity(host, identity, sizeof(identity))) return 1;
    char* path = host_stamp_path(host);
    if (!path) return 1;
    FILE* file = fopen(path, "wb");
    tmp_free(path);
    if (!file) return 1;
    int ok = fprintf(file, "%s%s\n", HOST_STAMP_HEADER, identity) > 0;
    return (fclose(file) == 0 && ok) ? 0 : 1;
}

int compiler_host_stamp_matches(const char* host) {
    char identity[256];
    if (!host_identity(host, identity, sizeof(identity))) return 0;
    char expected[320];
    snprintf(expected, sizeof(expected), "%s%s\n", HOST_STAMP_HEADER, identity);

    char* path = host_stamp_path(host);
    if (!path) return 0;
    FILE* file = fopen(path, "rb");
    tmp_free(path);
    if (!file) return 0;
    char recorded[320];
    size_t n = fread(recorded, 1, sizeof(recorded) - 1, file);
    fclose(file);
    recorded[n] = '\0';
    const char* was = host_stamp_fields(recorded);
    const char* is = host_stamp_fields(expected);
    return was && is && strcmp(was, is) == 0;
}

// Removing a directory tree, for `clean`
//
// Everything under `path` except the executable running this process: a hosted
// `clean` is that executable, Windows refuses to delete it, and the launcher
// removes it once this process has exited. The directory holding it is then left
// with that one file in it, which is not a failure. Symbolic links are removed,
// never followed. Answers 0 when everything else went.
static int remove_tree_failed = 0;

#ifdef _WIN32
static void remove_tree_at(const char* path) {
    size_t n = strlen(path);
    char* pattern = (char*)malloc(n + 3);
    if (!pattern) { remove_tree_failed = 1; return; }
    snprintf(pattern, n + 3, "%s\\*", path);
    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(pattern, &entry);
    tmp_free(pattern);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(entry.cFileName, ".") == 0 || strcmp(entry.cFileName, "..") == 0) continue;
            size_t child_len = n + strlen(entry.cFileName) + 2;
            char* child = (char*)malloc(child_len);
            if (!child) { remove_tree_failed = 1; continue; }
            snprintf(child, child_len, "%s\\%s", path, entry.cFileName);
            int directory = (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                            !(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
            if (directory) {
                remove_tree_at(child);
                _rmdir(child);
            } else if (!compiler_is_current_executable(child) && !DeleteFileA(child)) {
                remove_tree_failed = 1;
            }
            tmp_free(child);
        } while (FindNextFileA(find, &entry));
        FindClose(find);
    }
}
#else
static int remove_tree_entry(const char* path, const struct stat* st, int type,
                             struct FTW* ftw) {
    (void)st;
    (void)ftw;
    if (type == FTW_DP) {
        // A directory still holding the running executable is expected to stay.
        if (rmdir(path) != 0 && errno != ENOTEMPTY && errno != EEXIST) remove_tree_failed = 1;
        return 0;
    }
    if (compiler_is_current_executable(path)) return 0;
    if (unlink(path) != 0) remove_tree_failed = 1;
    return 0;
}
#endif

int compiler_remove_tree(const char* path) {
    if (!path || !path[0]) return 1;
    remove_tree_failed = 0;
#ifdef _WIN32
    DWORD attributes = GetFileAttributesA(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) return 0;
    remove_tree_at(path);
    _rmdir(path);
#else
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (nftw(path, remove_tree_entry, 16, FTW_DEPTH | FTW_PHYS) != 0) return 1;
#endif
    return remove_tree_failed;
}

// LAYOUT 3.2 -- running a workload at build time
// The whole of the sandbox, and it is smaller than the clause makes it sound
// because this language's surface is small. W3 names three effects to stub:
// network, absolute filesystem paths, and environment access. Prismio's runtime
// exposes none of them -- str_*, list_*, print and the allocators, and that is
// the list. What a program *can* do is declare an `extern fn` for any symbol the
// C library happens to export, which is the real hole, and it is closed on the
// other side: codegen gives every extern the runtime does not define a body of
// rt_workload_stub instead of a link (see generateWorkloadStubs). So by the time
// a driver runs, the only foreign code it can reach is the Prismio runtime.
// That leaves what this function owns: argv, the working directory, and time.
//  - **argv is empty.** `process.args` reads the prismio_argv global, which a
//    driver never fills, so a workload cannot branch on the compiler's own command line
//    and produce a profile that depends on how the build was invoked.
//  - **The working directory is the output directory**, not the user's. A
//    relative path a workload opens through a stubbed extern goes nowhere, and
//    the profile lands beside the other build temporaries.
//  - **Time is bounded.** W2 lists "times out" as a fallback case, so it has to
//    be a case that can happen: a workload with an unbounded loop must warn and
//    fall back rather than hang the build forever.
// The timeout is enforced with the platform's own tool rather than by forking:
// `timeout` on Linux, and on macOS the same via a subshell watchdog, because
// coreutils' timeout is not installed by default there. A missing watchdog is
// not fatal -- the run simply is not bounded, which is the pre-existing
// behaviour of every other build command this file issues.
int compiler_run_workload(const char* exe_file, int timeout_seconds) {
    char* normalized = run_command_path(exe_file);
    if (!normalized) return 1;

    char* q_exe = command_quote_arg(normalized);
    int command_len = (int)strlen(q_exe) + 128;
    char* command = (char*)malloc(command_len);

#if defined(_WIN32)
    // No portable watchdog in cmd.exe. Recorded rather than faked: on Windows a
    // workload that hangs hangs the build, and the fix is a job object, which is
    // more platform code than this feature has earned until someone hits it.
    (void)timeout_seconds;
    snprintf(command, command_len, "%s", q_exe);
#else
    // `sh -c 'cmd & p=$!; (sleep N; kill $p) & wait $p'` is the portable form.
    // Using it unconditionally rather than probing for coreutils keeps one code
    // path on both Unixes.
    //
    // **The watchdog's redirections are load-bearing and were not obvious.** The
    // subshell inherits this process's stdout and stderr, which for any caller
    // that captures our output is a pipe. A reader waits for EOF, and EOF needs
    // *every* writer to close -- so a driver that finished in 40 ms still left
    // the reader blocked until the `sleep` expired, turning the timeout into a
    // floor on every workload build instead of a ceiling. It surfaced as the
    // test suite hanging with no process using any CPU.
    snprintf(command, command_len,
             "sh -c '%s & p=$!; { sleep %d; kill $p; } >/dev/null 2>&1 </dev/null & w=$!; "
             "wait $p; s=$?; kill $w 2>/dev/null; exit $s'",
             q_exe, timeout_seconds > 0 ? timeout_seconds : 60);
#endif

    int result = run_build_command(command);

    tmp_free(command);
    rt_free(q_exe);
    tmp_free(normalized);
    return result;
}
