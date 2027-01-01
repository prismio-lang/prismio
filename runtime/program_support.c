// Program support -- the runtime half of the former driver.c.
//
// Everything here is callable by a compiled Prismio program and belongs in
// its own installed runtime bitcode module. It must not depend on llc, clang, or
// anything else to do with *producing* a program; that all lives in build_driver.c.

#ifdef __linux__
#define _GNU_SOURCE 1 /* accept4 */
#endif
#include "prismio_platform.h"
#include "prismio_runtime.h"
#include <limits.h>

// Every libc `free`/`realloc` in this file is spelled `tmp_free`/`tmp_realloc` (prismio_runtime.h),
// because a block from the allocator seam must reach `rt_free` instead. See docs/ALLOCATOR_PLAN.md.
#pragma GCC poison free realloc

// M4.3's common conversion/access failure path. Defined outside
// lang_runtime.c so its curated bounds-check body does not grow private Clang
// `.cold` dependencies that cannot be linked from the extracted module.
__attribute__((noreturn)) void data_view_fail(const char* message) {
    fprintf(stderr, "runtime error: invalid DataView conversion: %s\n", message);
    exit(1);
}

__attribute__((noreturn)) void data_view_access_fail(int reason) {
    if (reason == 1) data_view_fail("view is not ready for access");
    data_view_fail("element index out of range");
}

int file_exists(const char* path) {
    FILE* file = fopen(path, "r");
    if (file) {
        fclose(file);
        return 1;
    }
    return 0;
}

// `file_exists` above opens the path, which is not a directory test: fopen on a
// directory succeeds on some platforms and fails on others, so it answers a
// different question than this one asks.
//
// Exported rather than static because a package manager has to tell "this path
// dependency names a real directory" from "it does not", and the only other way
// to ask was to call make_directory -- which answers by *creating* it, so a
// mistyped path would silently succeed.
int directory_exists(const char* path) {
    if (!path || !path[0]) return 0;
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return 0;
    return (attrs & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
#else
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 1 : 0;
#endif
}

// Creates `path` and every missing parent, and answers 0 for "it exists now".
//
// A separate entry point rather than a flag on write_file, because a package
// manager needs the directory before it has anything to put in it -- and because
// build_driver.c's ensure_directory_exists, which does the same walk, is static
// to that file and is compiler infrastructure rather than part of the surface a
// program can call.
//
// An existing directory is success: PRISMIO_MKDIR fails with EEXIST and that is
// the outcome the caller asked for. Only the final component is reported on, so
// a parent that already exists never fails the call.
int make_directory(const char* path) {
    if (!path || !path[0]) return 1;

    size_t n = strlen(path);
    char* work = (char*)malloc(n + 1);   // internal temporary; never handed to Prismio
    if (!work) return 1;
    memcpy(work, path, n + 1);

    size_t start = 0;
#ifdef _WIN32
    // "C:\..." -- do not try to create the drive itself.
    if (n > 2 && work[1] == ':') start = 3;
#endif
    if (work[0] == '/' || work[0] == '\\') start = 1;

    for (size_t i = start; work[i] != '\0'; i++) {
        if (work[i] == '/' || work[i] == '\\') {
            char saved = work[i];
            work[i] = '\0';
            if (work[0]) PRISMIO_MKDIR(work);
            work[i] = saved;
        }
    }
    PRISMIO_MKDIR(work);
    tmp_free(work);

    return directory_exists(path) ? 0 : 1;
}

// Writes `content` over `path`, creating it if absent. 0 on success.
//
// Binary on every platform, as `read_file` ("rb") and `append_file` ("ab") are:
// the bytes written are the bytes read back. This was text mode on Windows, which
// wrote each `\n` as `\r\n` -- so a string written and read back came out
// different, and `\r\n` in the content became `\r\r\n`
// (tests/test_194_file_lines on Windows CI).
int write_file(const char* path, const char* content) {
    if (!path || !path[0]) return 1;
    if (!content) content = "";

    FILE* file = fopen(path, "wb");
    if (!file) return 1;

    size_t n = strlen(content);
    size_t written = n ? fwrite(content, 1, n, file) : 0;
    int closed = fclose(file);

    return (written == n && closed == 0) ? 0 : 1;
}

// Returns an empty string on failure, never NULL. Prismio has no null String, so
// every caller checks the result with str_equals(content, "") -- and handing them a
// NULL turned "file not found" into strcmp(NULL, "") and an access violation. That
// made `prismio build missing.psm`, and any `import` naming a file that is not
// there, crash silently instead of reporting the error the code already had ready.
char* read_file(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) {
        char* empty = (char*)rt_base_alloc(1);
        empty[0] = '\0';
        return empty;
    }

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);

    char* buffer = (char*)rt_base_alloc(size + 1);
    if (!buffer) {
        fclose(file);
        char* empty = (char*)rt_base_alloc(1);
        empty[0] = '\0';
        return empty;
    }

    size_t read = fread(buffer, 1, size, file);
    buffer[read] = '\0';

    fclose(file);
    return buffer;
}

int delete_file(const char* path) {
    if (!path || path[0] == '\0') return 0;
    return remove(path) == 0 ? 0 : 1;
}

char* get_directory(const char* path) {
    const char* last_slash = strrchr(path, '/');
    const char* last_backslash = strrchr(path, '\\');

    const char* separator = last_slash > last_backslash ? last_slash : last_backslash;

    if (!separator) {
        char* result = (char*)rt_base_alloc(2);
        strcpy(result, ".");
        return result;
    }

    int len = separator - path;
    char* result = (char*)rt_base_alloc(len + 1);
    strncpy(result, path, len);
    result[len] = '\0';

    return result;
}

// Separators in the result are normalised to the host's, including any the
// caller had already embedded in `filename`. That matters for module paths: a
// dotted import (`import ir.expr`) becomes "ir/expr.psm" in the frontend, which
// knows nothing about the host, and the joined path is then what every
// diagnostic about that module prints. Both separators open a file on Windows,
// so this is about how the path reads, not whether it resolves.
char* join_path(const char* directory, const char* filename) {
    int len = (int)strlen(directory) + 1 + (int)strlen(filename) + 1;
    char* result = (char*)rt_base_alloc(len);
    sprintf(result, "%s%c%s", directory, PRISMIO_PATH_SEP, filename);

    for (char* c = result; *c; c++) {
        if (*c == '/' || *c == '\\') *c = PRISMIO_PATH_SEP;
    }
    return result;
}

// The OS owns the working directory; exposing it as an allocated String keeps
// manifest discovery in native Prismio while limiting this runtime seam to the
// one capability the language cannot implement itself.
char* current_directory(void) {
#ifdef _WIN32
    char* path = _getcwd(NULL, 0);
#else
    char* path = getcwd(NULL, 0);
#endif
    // Copied out of the C library's allocation rather than returned directly.
    // getcwd(NULL, 0) allocates with the system malloc, which the verify ledger
    // does not track, so handing that pointer to Prismio meant the release
    // codegen emits for it reported as a pointer that was never live. The copy
    // costs one small allocation on a path that runs once.
    if (path) {
        char* owned = (char*)rt_base_alloc(strlen(path) + 1);
        strcpy(owned, path);
        tmp_free(path);
        return owned;
    }

    char* fallback = (char*)rt_base_alloc(2);
    strcpy(fallback, ".");
    return fallback;
}

static int compare_names(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

// Records source (.psm) and compiled-library (.plib) modules by stem; ignores
// everything else. A directory containing both forms still names the module
// once, which keeps package imports deterministic during toolchain development.
static void append_module_name(char*** names, int* count, int* capacity,
                               const char* filename) {
    size_t len = strlen(filename);
    if (len <= 4 || (strcmp(filename + len - 4, ".psm") != 0
                    && strcmp(filename + len - 5, ".plib") != 0)) return;
    // A module name is an identifier, so a dotfile is never one. macOS writes an
    // AppleDouble `._name.psm` beside every file it copies to a volume that has no
    // extended attributes (exFAT, a network share, or `tar` unpacked elsewhere),
    // and `import pkg.*` took each for a module: "cannot read imported module
    // `parse.._decl`".
    if (filename[0] == '.') return;

    size_t suffix = strcmp(filename + len - 4, ".psm") == 0 ? 4 : 5;
    size_t stem_len = len - suffix;
    for (int i = 0; i < *count; i++) {
        if (strlen((*names)[i]) == stem_len
            && strncmp((*names)[i], filename, stem_len) == 0) return;
    }

    if (*count == *capacity) {
        *capacity = *capacity ? *capacity * 2 : 16;
        *names = (char**)tmp_realloc(*names, (size_t)*capacity * sizeof(char*));
        if (!*names) {
            fprintf(stderr, "prismio: out of memory listing modules\n");
            exit(1);
        }
    }

    char* stem = (char*)malloc(stem_len + 1);
    memcpy(stem, filename, stem_len);
    stem[stem_len] = '\0';
    (*names)[(*count)++] = stem;
}

// The module names in `directory`, newline-separated, without the .psm suffix.
// Empty string when the directory does not exist or holds no modules -- the
// frontend reports that, because only it knows which `import` asked.
//
// **Sorted, and that is load-bearing.** This backs `import pkg.*`, so the order
// here becomes the order those modules are merged into the AST, which becomes
// the order their functions are emitted into the IR. Readdir order is a
// filesystem artefact that differs between machines and between a fresh checkout
// and a rebuilt one; taking it raw would mean two hosts building byte-different
// compilers from identical sources, breaking the fixpoint check and the seed.
char* list_modules(const char* directory) {
    char** names = NULL;
    int count = 0;
    int capacity = 0;

#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s%c*.*", directory, PRISMIO_PATH_SEP);

    WIN32_FIND_DATAA entry;
    HANDLE search = FindFirstFileA(pattern, &entry);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            append_module_name(&names, &count, &capacity, entry.cFileName);
        } while (FindNextFileA(search, &entry));
        FindClose(search);
    }
#else
    DIR* dir = opendir(directory);
    if (dir) {
        struct dirent* entry;
        while ((entry = readdir(dir)) != NULL) {
            append_module_name(&names, &count, &capacity, entry->d_name);
        }
        closedir(dir);
    }
#endif

    if (count > 1) qsort(names, count, sizeof(char*), compare_names);

    size_t total = 1;
    for (int i = 0; i < count; i++) total += strlen(names[i]) + 1;

    char* result = (char*)rt_base_alloc(total);
    result[0] = '\0';
    for (int i = 0; i < count; i++) {
        if (i > 0) strcat(result, "\n");
        strcat(result, names[i]);
        tmp_free(names[i]);
    }
    tmp_free(names);
    return result;
}

// A directory's entries, handed out one at a time -- what `listDirectory` reads.
//
// Not a newline-joined string, as `list_modules` is: a file name may contain a
// newline on POSIX, and one would split into two entries. `fs_list_begin` reads
// and sorts every name, `fs_list_name` copies one out, `fs_list_end` frees them.
// The names are internal temporaries, so plain `malloc`; only the copies cross.
//
// **One listing at a time in a process**, the constraint `proc_spawn_begin` has
// and for the same reason: `listDirectory` is the only caller and does all three
// in one call.
static char** fs_list_names;
static int    fs_list_count;

void fs_list_end(void) {
    for (int i = 0; i < fs_list_count; i++) tmp_free(fs_list_names[i]);
    tmp_free(fs_list_names);
    fs_list_names = NULL;
    fs_list_count = 0;
}

static int fs_list_push(int* capacity, const char* name) {
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 1;
    if (fs_list_count == *capacity) {
        int grown = *capacity ? *capacity * 2 : 16;
        char** bigger = (char**)tmp_realloc(fs_list_names, (size_t)grown * sizeof(char*));
        if (!bigger) return 0;
        fs_list_names = bigger;
        *capacity = grown;
    }
    size_t length = strlen(name);
    char* copy = (char*)malloc(length + 1);
    if (!copy) return 0;
    memcpy(copy, name, length + 1);
    fs_list_names[fs_list_count++] = copy;
    return 1;
}

// The number of entries, sorted by byte value; -1 when `path` cannot be read as
// a directory. `.` and `..` are not entries.
int fs_list_begin(const char* path) {
    fs_list_end();
    int capacity = 0;
#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*", path);
    WIN32_FIND_DATAA entry;
    HANDLE search = FindFirstFileA(pattern, &entry);
    if (search == INVALID_HANDLE_VALUE) return -1;
    do {
        if (!fs_list_push(&capacity, entry.cFileName)) break;
    } while (FindNextFileA(search, &entry));
    FindClose(search);
#else
    DIR* dir = opendir(path);
    if (!dir) return -1;
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!fs_list_push(&capacity, entry->d_name)) break;
    }
    closedir(dir);
#endif
    if (fs_list_count > 1) qsort(fs_list_names, fs_list_count, sizeof(char*), compare_names);
    return fs_list_count;
}

// Entry `index` of the listing `fs_list_begin` made, and "" outside it --
// allocated either way, so the result is always owned.
char* fs_list_name(int index) {
    const char* name = (index >= 0 && index < fs_list_count) ? fs_list_names[index] : "";
    size_t length = strlen(name);
    char* out = (char*)rt_base_alloc(length + 1);
    if (!out) return NULL;
    memcpy(out, name, length + 1);
    return out;
}

// 0 on success, as `write_file`. `length` bytes of `content` are written; the
// caller passes the count so a view needs no terminated copy.
int fs_append_file(const char* path, const char* content, int length) {
    if (!path || !path[0] || length < 0) return 1;
    FILE* file = fopen(path, "ab");
    if (!file) return 1;
    size_t written = length ? fwrite(content, 1, (size_t)length, file) : 0;
    int closed = fclose(file);
    return (written == (size_t)length && closed == 0) ? 0 : 1;
}

// 0 on success. An existing file at `to` is replaced, on Windows too, where
// plain `rename` refuses one.
int fs_rename(const char* from, const char* to) {
    if (!from || !from[0] || !to || !to[0]) return 1;
#ifdef _WIN32
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : 1;
#else
    return rename(from, to) == 0 ? 0 : 1;
#endif
}

// 0 on success; only an empty directory is removed.
int fs_remove_directory(const char* path) {
    if (!path || !path[0]) return 1;
    return PRISMIO_RMDIR(path) == 0 ? 0 : 1;
}

int fs_symlink(const char* target, const char* link_path) {
    if (!target || !target[0] || !link_path || !link_path[0]) return 1;
#ifdef _WIN32
    DWORD attributes = GetFileAttributesA(target);
    DWORD flags = (attributes != INVALID_FILE_ATTRIBUTES
                   && (attributes & FILE_ATTRIBUTE_DIRECTORY))
                    ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
    return CreateSymbolicLinkA(link_path, target, flags) ? 0 : 1;
#else
    return symlink(target, link_path) == 0 ? 0 : 1;
#endif
}

int fs_readlink_exists(const char* path) {
#ifdef _WIN32
    (void)path;
    return 0;
#else
    if (!path || !path[0]) return 0;
    char buffer[1];
    return readlink(path, buffer, sizeof(buffer)) >= 0 ? 1 : 0;
#endif
}

char* fs_readlink(const char* path) {
    if (!path || !path[0]) {
        char* empty = (char*)rt_base_alloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
#ifdef _WIN32
    char* empty = (char*)rt_base_alloc(1);
    if (empty) empty[0] = '\0';
    return empty;
#else
    size_t capacity = 256;
    for (;;) {
        char* buffer = (char*)malloc(capacity);
        if (!buffer) return NULL;
        ssize_t length = readlink(path, buffer, capacity);
        if (length < 0) {
            tmp_free(buffer);
            char* empty = (char*)rt_base_alloc(1);
            if (empty) empty[0] = '\0';
            return empty;
        }
        if ((size_t)length < capacity) {
            char* result = (char*)rt_base_alloc((size_t)length + 1);
            if (result) {
                memcpy(result, buffer, (size_t)length);
                result[length] = '\0';
            }
            tmp_free(buffer);
            return result;
        }
        tmp_free(buffer);
        capacity *= 2;
    }
#endif
}

int fs_realpath_exists(const char* path) {
    if (!path || !path[0]) return 0;
#ifdef _WIN32
    char* resolved = _fullpath(NULL, path, 0);
#else
    char* resolved = realpath(path, NULL);
#endif
    if (!resolved) return 0;
    tmp_free(resolved);
    return 1;
}

char* fs_realpath(const char* path) {
    if (!path || !path[0]) {
        char* empty = (char*)rt_base_alloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
#ifdef _WIN32
    char* resolved = _fullpath(NULL, path, 0);
#else
    char* resolved = realpath(path, NULL);
#endif
    if (!resolved) {
        char* empty = (char*)rt_base_alloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    size_t length = strlen(resolved);
    char* result = (char*)rt_base_alloc(length + 1);
    if (result) memcpy(result, resolved, length + 1);
    tmp_free(resolved);
    return result;
}

char* fs_hostname(void) {
#ifdef _WIN32
    char buffer[256];
    DWORD length = sizeof(buffer);
    if (!GetComputerNameA(buffer, &length)) return NULL;
#else
    char buffer[256];
    if (gethostname(buffer, sizeof(buffer) - 1) != 0) return NULL;
    buffer[sizeof(buffer) - 1] = '\0';
    size_t length = strlen(buffer);
#endif
    char* result = (char*)rt_base_alloc(length + 1);
    if (!result) return NULL;
    memcpy(result, buffer, length + 1);
    return result;
}

char* proc_groups(void) {
#if defined(_WIN32) || defined(__wasi__)
    char* out = (char*)rt_base_alloc(1);
    if (out) out[0] = '\0';
    return out;
#else
    int count = getgroups(0, NULL);
    if (count < 0) return NULL;
    gid_t* groups = count > 0 ? (gid_t*)malloc((size_t)count * sizeof(gid_t)) : NULL;
    if (count > 0 && !groups) return NULL;
    if (count > 0 && getgroups(count, groups) < 0) {
        tmp_free(groups);
        return NULL;
    }
    size_t capacity = (size_t)(count + 1) * 24 + 1;
    char* out = (char*)rt_base_alloc(capacity);
    if (!out) {
        tmp_free(groups);
        return NULL;
    }
    size_t offset = 0;
    gid_t primary = getgid();
    int written = snprintf(out, capacity, "%u", (unsigned)primary);
    if (written < 0) {
        tmp_free(groups);
        return NULL;
    }
    offset = (size_t)written;
    for (int i = 0; i < count; i++) {
        if (groups[i] == primary) continue;
        written = snprintf(out + offset, capacity - offset, " %u", (unsigned)groups[i]);
        if (written < 0) {
            tmp_free(groups);
            return NULL;
        }
        offset += (size_t)written;
    }
    out[offset] = '\0';
    tmp_free(groups);
    return out;
#endif
}

static char* proc_copy_runtime_text(const char* text) {
    if (!text) return NULL;
    size_t length = strlen(text);
    char* out = (char*)rt_base_alloc(length + 1);
    if (!out) return NULL;
    memcpy(out, text, length + 1);
    return out;
}

char* proc_user_name(int uid) {
#if defined(_WIN32) || defined(__wasi__)
    (void)uid;
    return proc_copy_runtime_text("");
#else
    struct passwd* entry = getpwuid((uid_t)uid);
    return entry ? proc_copy_runtime_text(entry->pw_name) : proc_copy_runtime_text("");
#endif
}

char* proc_login_name(void) {
#ifdef _WIN32
    const char* name = getenv("USERNAME");
    return proc_copy_runtime_text(name ? name : "");
#elif defined(__wasi__)
    const char* name = getenv("USER");
    return proc_copy_runtime_text(name ? name : "");
#else
    const char* name = getlogin();
    if (name && name[0]) return proc_copy_runtime_text(name);
    struct passwd* entry = getpwuid(getuid());
    return entry ? proc_copy_runtime_text(entry->pw_name) : proc_copy_runtime_text("");
#endif
}

typedef struct {
    int64_t block_size;
    int64_t total_blocks;
    int64_t available_blocks;
    int64_t free_blocks;
} FsDiskStatsOut;

int fs_disk_stats(const char* path, FsDiskStatsOut* out) {
#if defined(_WIN32) || defined(__wasi__)
    (void)path;
    (void)out;
    return 0;
#else
    if (!path || !path[0] || !out) return 0;
    struct statvfs stats;
    if (statvfs(path, &stats) != 0) return 0;
    out->block_size = (int64_t)stats.f_frsize;
    out->total_blocks = (int64_t)stats.f_blocks;
    out->available_blocks = (int64_t)stats.f_bavail;
    out->free_blocks = (int64_t)stats.f_bfree;
    return 1;
#endif
}

// What `metadata` answers, written through a pointer the caller owns, as
// `SpawnOut` is -- every field 64-bit, so no padding question arises.
typedef struct {
    int64_t size;
    int64_t modified_nanos;
    int64_t is_directory;
    int64_t is_file;
} FsMetadataOut;

// 1 when `path` exists and `out` was filled, 0 otherwise. `stat` follows a
// symbolic link, so a link answers for what it points at.
int fs_metadata(const char* path, FsMetadataOut* out) {
    if (!path || !path[0] || !out) return 0;
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data)) return 0;
    int directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    int64_t ticks = ((int64_t)data.ftLastWriteTime.dwHighDateTime << 32)
                  | (int64_t)data.ftLastWriteTime.dwLowDateTime;
    out->size = directory ? 0
              : (((int64_t)data.nFileSizeHigh << 32) | (int64_t)data.nFileSizeLow);
    out->modified_nanos = (ticks - 116444736000000000LL) * 100;
    out->is_directory = directory;
    out->is_file = !directory;
#else
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    out->size = (int64_t)st.st_size;
#if defined(__APPLE__)
    out->modified_nanos = (int64_t)st.st_mtimespec.tv_sec * 1000000000LL
                        + (int64_t)st.st_mtimespec.tv_nsec;
#else
    out->modified_nanos = (int64_t)st.st_mtim.tv_sec * 1000000000LL
                        + (int64_t)st.st_mtim.tv_nsec;
#endif
    out->is_directory = S_ISDIR(st.st_mode) ? 1 : 0;
    out->is_file = S_ISREG(st.st_mode) ? 1 : 0;
#endif
    return 1;
}

// The running executable's path, written into `out`; 0 when the platform cannot say.
static int executable_path_into(char* out, size_t size) {
#ifdef _WIN32
    DWORD len = GetModuleFileNameA(NULL, out, (DWORD)size);
    if (len > 0 && len < size) return 1;

    if (__argc > 0 && __argv[0] && __argv[0][0] != '\0' && strlen(__argv[0]) < size) {
        strcpy(out, __argv[0]);
        return 1;
    }
#elif defined(__APPLE__)
    // macOS has no /proc, so the Linux branch below silently fails there.
    char raw_path[1024];
    uint32_t raw_size = sizeof(raw_path);
    if (_NSGetExecutablePath(raw_path, &raw_size) == 0) {
        if (realpath(raw_path, out) != NULL) return 1;
        if (strlen(raw_path) < size) {
            strcpy(out, raw_path);
            return 1;
        }
    }
#else
    ssize_t len = readlink("/proc/self/exe", out, size - 1);
    if (len > 0) {
        out[len] = '\0';
        return 1;
    }
#endif
    return 0;
}

char* prismio_executable_directory(void) {
    char path[1024];
    if (!executable_path_into(path, sizeof(path))) return NULL;
    return get_directory(path);
}

// The full path of this executable, for a program that starts a copy of itself: a name looked
// up on PATH would find whichever `prismio` comes first there, not the one that is running.
// "" when the platform cannot say.
char* executable_path(void) {
    char path[1024];
    size_t length = executable_path_into(path, sizeof(path)) ? strlen(path) : 0;
    char* out = (char*)rt_base_alloc(length + 1);
    if (!out) return NULL;
    if (length > 0) memcpy(out, path, length);
    out[length] = '\0';
    return out;
}

char* executable_directory(void) {
    char* directory = prismio_executable_directory();
    if (directory) {
        return directory;
    }

    char* fallback = (char*)rt_base_alloc(2);
    strcpy(fallback, ".");
    return fallback;
}

// One argument for the shell `system()` hands a line to, as one word.
//
// **It used to escape `"` and nothing else, which is quoting for neither
// shell.** Inside POSIX double quotes `$`, a backtick and `\` stay live, so
// `$(whoami)` ran and a trailing backslash swallowed the closing quote. cmd.exe
// passes the line to the program's CRT, whose rule is that backslashes are
// literal except in the run immediately before a quote, where each is doubled.
// Each branch below is that shell's rule and no more. A shell line is still the
// wrong tool for an argument a user typed: the driver starts those through the
// argument vector below, and this is left for paths the toolchain chose itself.
char* command_quote_arg(const char* arg) {
    int len = (int)strlen(arg);
    char* result = (char*)rt_base_alloc((len * 2) + 3);
    int out = 0;
    result[out++] = '"';
#ifdef _WIN32
    for (int i = 0; i < len; ) {
        int slashes = 0;
        while (i < len && arg[i] == '\\') { slashes++; i++; }
        if (i == len) {
            for (int s = 0; s < slashes * 2; s++) result[out++] = '\\';
            break;
        }
        int doubled = arg[i] == '"' ? slashes * 2 + 1 : slashes;
        for (int s = 0; s < doubled; s++) result[out++] = '\\';
        result[out++] = arg[i++];
    }
#else
    for (int i = 0; i < len; i++) {
        char c = arg[i];
        if (c == '"' || c == '\\' || c == '$' || c == '`') result[out++] = '\\';
        result[out++] = c;
    }
#endif
    result[out++] = '"';
    result[out] = '\0';
    return result;
}

// Which host is running this compiler, not which target it is building for --
// `ir_target_triple` answers the other question. A project command that runs a
// script needs the first: the interpreter on PATH is a property of the machine,
// and on Windows it is `python` where every other platform has `python3`.
int host_is_windows(void) {
#ifdef _WIN32
    return 1;
#else
    return 0;
#endif
}

int execute_command(const char* command) {
#ifdef _WIN32
    int command_len = (int)strlen(command) + 16;
    char* wrapped = (char*)malloc(command_len);
    snprintf(wrapped, command_len, "cmd /S /C \"%s\"", command);
    int result = system(wrapped);
    tmp_free(wrapped);
    return result == 0 ? 0 : 1;
#else
    return system(command) == 0 ? 0 : 1;
#endif
}

// Subprocesses: an argument vector rather than a shell line.
//
// `execute_command` above hands a string to `system`, which is why `quoteArg`
// has to exist and why nothing can read a child's output. What follows is the
// capability `std.process` wraps as `Process`: an argv the shell never sees,
// each of the three streams inherited, piped or discarded, and a handle the
// caller can wait on or kill.
//
// **The vector is accumulated across calls, because a `List<T>` does not cross
// the FFI boundary.** Nothing in the tree passes or returns one; `list_modules`
// joins with newlines and `std.fs` splits, which is wrong for argv because an
// argument may contain any byte. So this is the shape `ir_call_begin` /
// `ir_call_arg` / the call already has in `src/ir/bridge.psm`, for the same
// reason and with the same limitation: **one spawn may be under construction at
// a time in a process.** Two threads building one concurrently interleave into
// one vector. Prismio's concurrency is isolation-based and this is documented in
// `std/process.psm`, but it is a real constraint and not an oversight.
//
// `proc_spawn_arg` copies. The boundary already made a NUL-terminated copy for a
// view (`ir_call_arg_cstr`) and frees it when the call returns, so a pointer
// kept here would dangle by the time the spawn happens.

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <errno.h>
#include <fcntl.h>
// WASI has no processes: no signals, no spawn and nothing to wait for.
#ifndef __wasi__
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#endif
#include <poll.h>
#include <time.h>
extern char** environ;
#endif

// The stream modes and PrismioSpawnOut are declared in prismio_runtime.h, which
// is one of the three places the modes are spelled -- with `std/process.psm` and
// the fixture. The driver starts programs through this same builder, so the
// declarations are shared rather than copied.

static char*  g_spawn_program = NULL;
static char** g_spawn_argv = NULL;
static int    g_spawn_argc = 0;
static int    g_spawn_cap = 0;

static void spawn_builder_reset(void) {
    for (int i = 0; i < g_spawn_argc; i++) tmp_free(g_spawn_argv[i]);
    tmp_free(g_spawn_argv);
    tmp_free(g_spawn_program);
    g_spawn_program = NULL;
    g_spawn_argv = NULL;
    g_spawn_argc = 0;
    g_spawn_cap = 0;
}

// Plain `malloc` throughout the builder, not `rt_base_alloc`: none of it is
// returned to Prismio and this runtime frees all of it itself, which is the
// converse half of the allocator invariant.
static char* spawn_dup(const char* text) {
    size_t n = strlen(text) + 1;
    char* copy = (char*)malloc(n);
    if (copy) memcpy(copy, text, n);
    return copy;
}

void proc_spawn_begin(const char* program) {
    spawn_builder_reset();
    g_spawn_program = spawn_dup(program ? program : "");
}

void proc_spawn_arg(const char* argument) {
    if (!argument) return;
    if (g_spawn_argc == g_spawn_cap) {
        int grown = g_spawn_cap ? g_spawn_cap * 2 : 8;
        char** bigger = (char**)tmp_realloc(g_spawn_argv, (size_t)grown * sizeof(char*));
        if (!bigger) return;
        g_spawn_argv = bigger;
        g_spawn_cap = grown;
    }
    char* copy = spawn_dup(argument);
    if (!copy) return;
    g_spawn_argv[g_spawn_argc++] = copy;
}

// argv as `execvp` wants it: the program at 0, the accumulated arguments after
// it, NULL-terminated. Freed by the caller; the elements are the builder's and
// are not.
static char** spawn_vector(void) {
    char** vector = (char**)malloc((size_t)(g_spawn_argc + 2) * sizeof(char*));
    if (!vector) return NULL;
    vector[0] = g_spawn_program ? g_spawn_program : (char*)"";
    for (int i = 0; i < g_spawn_argc; i++) vector[i + 1] = g_spawn_argv[i];
    vector[g_spawn_argc + 1] = NULL;
    return vector;
}

#ifndef _WIN32

#ifndef __wasi__

// One stream's plumbing. `child` is the descriptor the child should see as
// `target`; `parent` is the end this process keeps, or -1 when there is none.
//
// Returns 0, or the errno that stopped it.
static int spawn_stream(int mode, int target, int writable,
                        posix_spawn_file_actions_t* actions,
                        int* child_end, int* parent_end) {
    *child_end = -1;
    *parent_end = -1;
    if (mode == PRISMIO_STDIO_INHERIT) return 0;

    if (mode == PRISMIO_STDIO_DISCARD) {
        int null_fd = open("/dev/null", writable ? O_WRONLY : O_RDONLY);
        if (null_fd < 0) return errno;
        *child_end = null_fd;
        return posix_spawn_file_actions_adddup2(actions, null_fd, target);
    }

    int ends[2];
    if (pipe(ends) != 0) return errno;
    // A pipe the child writes hands the child `ends[1]` and keeps `ends[0]`;
    // one the child reads is the other way round.
    *child_end = writable ? ends[1] : ends[0];
    *parent_end = writable ? ends[0] : ends[1];
    // **The parent's end must not reach any child**, this one included. A spawned
    // process inherits every descriptor not marked close-on-exec, so without this
    // the child holds its own copy of the write end of its stdin, and
    // `stdin.close()` in the parent never delivers EOF: a child reading to the end
    // of its input hangs, and so does the parent reading its output. The same copy
    // leaks into every later child for as long as this one runs. `pipe2` would
    // set it atomically, and macOS does not have it.
    if (fcntl(*parent_end, F_SETFD, FD_CLOEXEC) != 0) {
        int failure = errno;
        close(ends[0]);
        close(ends[1]);
        *child_end = -1;
        *parent_end = -1;
        return failure;
    }
    return posix_spawn_file_actions_adddup2(actions, *child_end, target);
}

int proc_spawn_run(int stdin_mode, int stdout_mode, int stderr_mode,
                   PrismioSpawnOut* out) {
    if (!out) return -1;
    out->handle = -1;
    out->stdin_fd = -1;
    out->stdout_fd = -1;
    out->stderr_fd = -1;
    out->error = 0;

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        out->error = errno;
        spawn_builder_reset();
        return -1;
    }

    int child_in = -1, child_out = -1, child_err = -1;
    int parent_in = -1, parent_out = -1, parent_err = -1;
    int failure = spawn_stream(stdin_mode, 0, 0, &actions, &child_in, &parent_in);
    if (!failure) failure = spawn_stream(stdout_mode, 1, 1, &actions, &child_out, &parent_out);
    if (!failure) failure = spawn_stream(stderr_mode, 2, 1, &actions, &child_err, &parent_err);

    pid_t child = -1;
    if (!failure) {
        char** vector = spawn_vector();
        if (!vector) {
            failure = ENOMEM;
        } else {
            failure = posix_spawnp(&child, vector[0], &actions, NULL, vector, environ);
            tmp_free(vector);
        }
    }

    posix_spawn_file_actions_destroy(&actions);

    // **The child's ends close here, in every outcome.** A parent holding the
    // write end of the child's stdout pipe never sees EOF on it, so a `readAll`
    // that looks correct hangs forever.
    if (child_in >= 0) close(child_in);
    if (child_out >= 0) close(child_out);
    if (child_err >= 0) close(child_err);

    if (failure) {
        if (parent_in >= 0) close(parent_in);
        if (parent_out >= 0) close(parent_out);
        if (parent_err >= 0) close(parent_err);
        out->error = failure;
        spawn_builder_reset();
        return -1;
    }

    out->handle = (int64_t)child;
    out->stdin_fd = parent_in;
    out->stdout_fd = parent_out;
    out->stderr_fd = parent_err;
    spawn_builder_reset();
    return 0;
}

int proc_wait(int64_t handle) {
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid((pid_t)handle, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

int proc_kill(int64_t handle) {
    return kill((pid_t)handle, SIGKILL) == 0 ? 0 : -1;
}

int proc_try_wait(int64_t handle) {
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid((pid_t)handle, &status, WNOHANG);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) return -1;
    if (waited == 0) return PRISMIO_STILL_RUNNING;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

#else

// Starting a program fails the way a missing one does, with the reason in
// `error`, so `Process.spawn` answers `none` rather than the build refusing.
int proc_spawn_run(int stdin_mode, int stdout_mode, int stderr_mode,
                   PrismioSpawnOut* out) {
    (void)stdin_mode;
    (void)stdout_mode;
    (void)stderr_mode;
    spawn_builder_reset();
    if (!out) return -1;
    out->handle = -1;
    out->stdin_fd = -1;
    out->stdout_fd = -1;
    out->stderr_fd = -1;
    out->error = ENOSYS;
    return -1;
}

int proc_wait(int64_t handle) {
    (void)handle;
    return -1;
}

int proc_kill(int64_t handle) {
    (void)handle;
    return -1;
}

int proc_try_wait(int64_t handle) {
    (void)handle;
    return -1;
}

#endif

char* proc_read_some(int fd, int max) {
    if (max < 1) max = 1;
    char* scratch = fd >= 0 ? (char*)malloc((size_t)max) : NULL;
    ssize_t n = 0;
    if (scratch) {
        do {
            n = read(fd, scratch, (size_t)max);
        } while (n < 0 && errno == EINTR);
    }
    size_t length = n > 0 ? (size_t)n : 0;
    char* out = (char*)rt_base_alloc(length + 1);
    if (out) {
        if (length > 0) memcpy(out, scratch, length);
        out[length] = '\0';
    }
    tmp_free(scratch);
    return out;
}

int proc_exec(void) {
#ifdef __wasi__
    return -1;
#else
    char** vector = spawn_vector();
    if (!vector) return -1;
    execvp(vector[0], vector);
    // Only reached when the exec failed; the vector's elements belong to the
    // builder, so only the vector itself is this function's to free.
    tmp_free(vector);
    return -1;
#endif
}

int proc_write(int fd, const char* bytes, int length) {
    if (fd < 0 || !bytes || length < 0) return -1;
    int written = 0;
    while (written < length) {
        ssize_t n = write(fd, bytes + written, (size_t)(length - written));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        written += (int)n;
    }
    return written;
}

int proc_close(int fd) {
    if (fd < 0) return -1;
    return close(fd) == 0 ? 0 : -1;
}

#else

// The Win32 half. Same five entry points, same meanings, three differences that
// reach the caller and are documented in `std/process.psm` rather than hidden:
// there is no real `exec`, a killed child's status is the code
// `TerminateProcess` was given, and the handle is a `HANDLE` rather than a pid.
//
// **Descriptors, not handles, cross into Prismio.** `_open_osfhandle` wraps the
// parent's pipe end in a CRT `int`, so `Stream` is one type on both platforms and
// `proc_read_all` is one function.

// One argument, quoted the way `CommandLineToArgvW` unquotes.
//
// Not `command_quote_arg`: that one escapes a quote and nothing else, which is
// right for `cmd /C` and wrong here. A backslash is literal *except* in the run
// immediately before a quote, where each one must be doubled -- so `a\` passed
// through the simple quoter becomes `"a\"` and swallows the closing quote.
static void spawn_quote_into(char* out, int* at, const char* argument) {
    // **An argument that needs no quoting is not quoted.** `CommandLineToArgvW`
    // reads both spellings the same, but the programs that parse their own command
    // line do not: `py` recognises `-3` only bare, and handed `"-3"` passed it on to
    // `python.exe`, which refused it; and `cmd /c "echo" "piped"` has its first and
    // last quote stripped by `cmd`, leaving `echo" "piped`, which prints nothing and
    // exits 1. A backslash is literal when no quote follows it, so a bare argument
    // is copied as written.
    int bare = argument[0] != '\0';
    for (int i = 0; bare && argument[i] != '\0'; i++) {
        char c = argument[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '"') bare = 0;
    }
    if (bare) {
        for (int i = 0; argument[i] != '\0'; i++) out[(*at)++] = argument[i];
        return;
    }

    out[(*at)++] = '"';
    for (int i = 0; argument[i] != '\0'; ) {
        int slashes = 0;
        while (argument[i] == '\\') { slashes++; i++; }
        if (argument[i] == '\0') {
            for (int s = 0; s < slashes * 2; s++) out[(*at)++] = '\\';
            break;
        }
        if (argument[i] == '"') {
            for (int s = 0; s < slashes * 2 + 1; s++) out[(*at)++] = '\\';
        } else {
            for (int s = 0; s < slashes; s++) out[(*at)++] = '\\';
        }
        out[(*at)++] = argument[i++];
    }
    out[(*at)++] = '"';
}

// The whole command line. Every argument can at worst double and gain two
// quotes, so `2n + 3` per element bounds it.
static char* spawn_command_line(void) {
    size_t bound = 1;
    const char* program = g_spawn_program ? g_spawn_program : "";
    bound += strlen(program) * 2 + 3;
    for (int i = 0; i < g_spawn_argc; i++) bound += strlen(g_spawn_argv[i]) * 2 + 4;

    char* line = (char*)malloc(bound);
    if (!line) return NULL;
    int at = 0;
    spawn_quote_into(line, &at, program);
    for (int i = 0; i < g_spawn_argc; i++) {
        line[at++] = ' ';
        spawn_quote_into(line, &at, g_spawn_argv[i]);
    }
    line[at] = '\0';
    return line;
}

static int spawn_stream_win(int mode, DWORD standard, int writable,
                            HANDLE* child_end, HANDLE* parent_end) {
    *child_end = INVALID_HANDLE_VALUE;
    *parent_end = INVALID_HANDLE_VALUE;

    SECURITY_ATTRIBUTES inheritable;
    inheritable.nLength = sizeof(inheritable);
    inheritable.lpSecurityDescriptor = NULL;
    inheritable.bInheritHandle = TRUE;

    if (mode == PRISMIO_STDIO_INHERIT) {
        *child_end = GetStdHandle(standard);
        return 0;
    }
    if (mode == PRISMIO_STDIO_DISCARD) {
        HANDLE null_handle = CreateFileA("NUL", writable ? GENERIC_WRITE : GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                                         OPEN_EXISTING, 0, NULL);
        if (null_handle == INVALID_HANDLE_VALUE) return (int)GetLastError();
        *child_end = null_handle;
        return 0;
    }

    HANDLE read_end, write_end;
    if (!CreatePipe(&read_end, &write_end, &inheritable, 0)) return (int)GetLastError();
    // Only the child's end may be inherited. Without this the parent's end is
    // duplicated into the child too, and the read never sees EOF.
    HANDLE keep = writable ? read_end : write_end;
    HANDLE give = writable ? write_end : read_end;
    if (!SetHandleInformation(keep, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(read_end);
        CloseHandle(write_end);
        return (int)GetLastError();
    }
    *child_end = give;
    *parent_end = keep;
    return 0;
}

static int64_t spawn_descriptor(HANDLE handle, int writable) {
    if (handle == INVALID_HANDLE_VALUE) return -1;
    int fd = _open_osfhandle((intptr_t)handle, writable ? 0 : _O_RDONLY);
    if (fd < 0) { CloseHandle(handle); return -1; }
    return (int64_t)fd;
}

int proc_spawn_run(int stdin_mode, int stdout_mode, int stderr_mode,
                   PrismioSpawnOut* out) {
    if (!out) return -1;
    out->handle = -1;
    out->stdin_fd = -1;
    out->stdout_fd = -1;
    out->stderr_fd = -1;
    out->error = 0;

    HANDLE child_in, child_out, child_err;
    HANDLE parent_in, parent_out, parent_err;
    int failure = spawn_stream_win(stdin_mode, STD_INPUT_HANDLE, 0, &child_in, &parent_in);
    if (!failure) failure = spawn_stream_win(stdout_mode, STD_OUTPUT_HANDLE, 1, &child_out, &parent_out);
    if (!failure) failure = spawn_stream_win(stderr_mode, STD_ERROR_HANDLE, 1, &child_err, &parent_err);

    char* line = NULL;
    PROCESS_INFORMATION info;
    memset(&info, 0, sizeof(info));
    if (!failure) {
        line = spawn_command_line();
        if (!line) failure = (int)ERROR_NOT_ENOUGH_MEMORY;
    }
    if (!failure) {
        STARTUPINFOA start;
        memset(&start, 0, sizeof(start));
        start.cb = sizeof(start);
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdInput = child_in;
        start.hStdOutput = child_out;
        start.hStdError = child_err;
        if (!CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &start, &info)) {
            failure = (int)GetLastError();
        }
    }
    tmp_free(line);

    // The child's ends close here in every outcome, for the reason the POSIX
    // half gives: a parent still holding the write end never sees EOF.
    if (stdin_mode != PRISMIO_STDIO_INHERIT && child_in != INVALID_HANDLE_VALUE) CloseHandle(child_in);
    if (stdout_mode != PRISMIO_STDIO_INHERIT && child_out != INVALID_HANDLE_VALUE) CloseHandle(child_out);
    if (stderr_mode != PRISMIO_STDIO_INHERIT && child_err != INVALID_HANDLE_VALUE) CloseHandle(child_err);

    if (failure) {
        if (parent_in != INVALID_HANDLE_VALUE) CloseHandle(parent_in);
        if (parent_out != INVALID_HANDLE_VALUE) CloseHandle(parent_out);
        if (parent_err != INVALID_HANDLE_VALUE) CloseHandle(parent_err);
        out->error = failure;
        spawn_builder_reset();
        return -1;
    }

    CloseHandle(info.hThread);
    out->handle = (int64_t)(intptr_t)info.hProcess;
    out->stdin_fd = spawn_descriptor(parent_in, 1);
    out->stdout_fd = spawn_descriptor(parent_out, 0);
    out->stderr_fd = spawn_descriptor(parent_err, 0);
    spawn_builder_reset();
    return 0;
}

int proc_wait(int64_t handle) {
    HANDLE process = (HANDLE)(intptr_t)handle;
    if (WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0) return -1;
    DWORD status = 0;
    if (!GetExitCodeProcess(process, &status)) { CloseHandle(process); return -1; }
    CloseHandle(process);
    return (int)status;
}

int proc_kill(int64_t handle) {
    return TerminateProcess((HANDLE)(intptr_t)handle, 1) ? 0 : -1;
}

int proc_try_wait(int64_t handle) {
    HANDLE process = (HANDLE)(intptr_t)handle;
    DWORD waited = WaitForSingleObject(process, 0);
    if (waited == WAIT_TIMEOUT) return PRISMIO_STILL_RUNNING;
    if (waited != WAIT_OBJECT_0) return -1;
    DWORD status = 0;
    if (!GetExitCodeProcess(process, &status)) { CloseHandle(process); return -1; }
    CloseHandle(process);
    return (int)status;
}

char* proc_read_some(int fd, int max) {
    if (max < 1) max = 1;
    char* scratch = fd >= 0 ? (char*)malloc((size_t)max) : NULL;
    int n = 0;
    if (scratch) n = _read(fd, scratch, (unsigned int)max);
    size_t length = n > 0 ? (size_t)n : 0;
    char* out = (char*)rt_base_alloc(length + 1);
    if (out) {
        if (length > 0) memcpy(out, scratch, length);
        out[length] = '\0';
    }
    tmp_free(scratch);
    return out;
}

// **Windows has no `execvp`.** `_execvp` starts the new process and exits this one at once with
// status 0, so a parent waiting on the original (an editor holding `prismio lsp`) sees it end
// while the program it asked for runs on unwatched. This runs the program to completion with
// the same standard streams and exits with its status instead: the pid still changes, but
// what a waiting parent sees is the program's own life and exit code.
int proc_exec(void) {
    char** vector = spawn_vector();
    if (!vector) return -1;
    fflush(NULL);
    intptr_t status = _spawnvp(_P_WAIT, vector[0], (const char* const*)vector);
    tmp_free(vector);
    if (status == -1) return -1;
    exit((int)status);
}

int proc_write(int fd, const char* bytes, int length) {
    if (fd < 0 || !bytes || length < 0) return -1;
    int written = 0;
    while (written < length) {
        int n = _write(fd, bytes + written, (unsigned int)(length - written));
        if (n < 0) return -1;
        if (n == 0) break;
        written += n;
    }
    return written;
}

int proc_close(int fd) {
    if (fd < 0) return -1;
    return _close(fd) == 0 ? 0 : -1;
}

#endif

// The environment, and this process's id -- what `process.env`, `setEnv`,
// `removeEnv` and `pid` read.
//
// Presence and value are two calls because the value crosses as an owned String,
// and an owned String has no null: `proc_env_get` answers "" for an unset name,
// and std.process asks `proc_env_has` first to tell that from an empty value.
//
// The C library's environment is process-global and not thread-safe on any
// platform: a `setEnv` racing a read on another task is undefined, as it is in C.
//
// **On Windows these use the Win32 environment, not the CRT's.** `_putenv_s(name,
// "")` does not set an empty value: it removes the variable, so the CRT cannot
// say "set, and empty" at all, and `Some("")` was unreachable
// (tests/test_183_process_env). `SetEnvironmentVariableA` can, and a
// `GetEnvironmentVariableA` of size zero answers the stored length plus one, so
// an empty value is 1 and an unset name is 0.
#ifdef _WIN32
static DWORD win_env_size(const char* name) {
    return (name && *name) ? GetEnvironmentVariableA(name, NULL, 0) : 0;
}

int proc_env_has(const char* name) {
    return win_env_size(name) > 0 ? 1 : 0;
}
#else
int proc_env_has(const char* name) {
    return (name && *name && getenv(name) != NULL) ? 1 : 0;
}
#endif

// `rt_base_alloc` on every path, the empty one included: a literal return would
// make the whole function's result unowned (see `proc_read_all` below).
char* proc_env_get(const char* name) {
#ifdef _WIN32
    DWORD size = win_env_size(name);
    char* out = (char*)rt_base_alloc((size_t)size + 1);
    if (!out) return NULL;
    out[0] = '\0';
    if (size > 0) {
        DWORD got = GetEnvironmentVariableA(name, out, size);
        // Changed between the two calls: answer empty rather than a torn value.
        if (got == 0 || got >= size) out[0] = '\0';
    }
    return out;
#else
    const char* value = (name && *name) ? getenv(name) : NULL;
    if (!value) value = "";
    size_t length = strlen(value);
    char* out = (char*)rt_base_alloc(length + 1);
    if (!out) return NULL;
    memcpy(out, value, length + 1);
    return out;
#endif
}

// 1 on success. A name that is empty or contains `=` is refused, as setenv
// refuses it, on Windows too, where `_putenv_s` would read `A=B` as a name.
int proc_env_set(const char* name, const char* value) {
    if (!name || !*name || strchr(name, '=') || !value) return 0;
#ifdef _WIN32
    return SetEnvironmentVariableA(name, value) ? 1 : 0;
#else
    return setenv(name, value, 1) == 0 ? 1 : 0;
#endif
}

// 1 when the name is unset afterwards, whether or not it was set before.
int proc_env_remove(const char* name) {
    if (!name || !*name || strchr(name, '=')) return 0;
#ifdef _WIN32
    SetEnvironmentVariableA(name, NULL);
    return win_env_size(name) == 0 ? 1 : 0;
#else
    return unsetenv(name) == 0 ? 1 : 0;
#endif
}

char* proc_env_all(void) {
#ifdef _WIN32
    LPCH block = GetEnvironmentStringsA();
    if (!block) return NULL;
    size_t total = 0;
    for (LPCH item = block; *item; item += strlen(item) + 1) {
        total += strlen(item) + 1;
    }
    char* out = (char*)rt_base_alloc(total + 1);
    if (!out) {
        FreeEnvironmentStringsA(block);
        return NULL;
    }
    size_t offset = 0;
    for (LPCH item = block; *item; item += strlen(item) + 1) {
        size_t length = strlen(item);
        memcpy(out + offset, item, length);
        offset += length;
        out[offset++] = '\n';
    }
    out[offset] = '\0';
    FreeEnvironmentStringsA(block);
    return out;
#else
    size_t total = 0;
    for (char** item = environ; item && *item; item++) {
        total += strlen(*item) + 1;
    }
    char* out = (char*)rt_base_alloc(total + 1);
    if (!out) return NULL;
    size_t offset = 0;
    for (char** item = environ; item && *item; item++) {
        size_t length = strlen(*item);
        memcpy(out + offset, *item, length);
        offset += length;
        out[offset++] = '\n';
    }
    out[offset] = '\0';
    return out;
#endif
}

int proc_pid(void) {
#ifdef _WIN32
    return (int)_getpid();
#elif defined(__wasi__)
    return 1;
#else
    return (int)getpid();
#endif
}

// Everything the child wrote, as a String the caller owns.
//
// `rt_base_alloc`, because this crosses back into Prismio and codegen emits a
// release for it. **Never a literal on any path**, including the empty and the
// error one: a static return contributes no allocation site and makes the whole
// function's result unowned, so the paths that did allocate leak.
char* proc_read_all(int fd) {
    size_t capacity = 4096;
    size_t filled = 0;
    char* buffer = (char*)rt_base_alloc(capacity);
    if (!buffer) return NULL;

    if (fd >= 0) {
        for (;;) {
            if (filled + 1 >= capacity) {
                size_t grown = capacity * 2;
                char* bigger = (char*)rt_base_realloc(buffer, grown);
                if (!bigger) { rt_free(buffer); return NULL; }
                buffer = bigger;
                capacity = grown;
            }
#ifdef _WIN32
            int n = _read(fd, buffer + filled, (unsigned int)(capacity - filled - 1));
#else
            ssize_t n = read(fd, buffer + filled, capacity - filled - 1);
            if (n < 0 && errno == EINTR) continue;
#endif
            if (n <= 0) break;
            filled += (size_t)n;
        }
    }
    buffer[filled] = '\0';
    return buffer;
}

// A buffered reader over one descriptor: standard input's, which is std/io/input.psm
// (lines, tokens, bytes and the rest), and a file's, which is `readLines` in std/fs.psm.
// The buffer holds raw bytes; it is the callers that decide what a line or a token is.
//
// **One `read` per buffer, not per line.** A line reader that asked the kernel
// for each line would make a filter slower than `cat`; this one finds the line
// in memory with `memchr` and copies it out, and goes back to the descriptor
// only when the buffer holds no complete line. The buffer grows to fit a line
// longer than it, so a line is never split.
//
// A pending line is `[start, line_end)`, found by `line_reader_has_line` and
// handed out by `line_reader_take_line`. Two calls because the iterator protocol
// asks "is there another?" and "give it to me" separately, and because an owned
// String has no null to mean end of input.
//
// The buffer is internal and freed by this file, so it is plain `malloc`: only
// the line copies cross into Prismio, and those come from `rt_base_alloc`.
#define LINE_READER_CHUNK 65536

typedef struct {
    int    fd;
    char*  buffer;
    size_t capacity;
    size_t start;
    size_t end;
    size_t line_end;
    size_t next;
    int    pending;
    int    eof;
    // Set when the descriptor reported an error rather than the end of input, so a
    // caller that must tell the two apart can (`io_stdin_failed`). Reading stops
    // either way.
    int    failed;
    // The size of the token `io_stdin_has_token` found at `start`, so the `take` that
    // follows does not scan it a second time. Cleared by anything that moves `start`.
    int    token_ready;
    size_t token_length;
} LineReader;

// Moves the unread bytes to the front, makes room for at least one chunk, and
// reads once. Answers the bytes read; 0 once input has ended, and on an error or
// a failed allocation, which a reader can do nothing with but stop.
static size_t line_reader_fill(LineReader* r) {
    if (r->eof) return 0;
    size_t unread = r->end - r->start;
    if (r->start > 0) {
        memmove(r->buffer, r->buffer + r->start, unread);
        r->start = 0;
        r->end = unread;
    }
    if (r->capacity - r->end < LINE_READER_CHUNK) {
        size_t grown = r->capacity ? r->capacity * 2 : LINE_READER_CHUNK;
        while (grown - r->end < LINE_READER_CHUNK) grown *= 2;
        char* bigger = (char*)tmp_realloc(r->buffer, grown);
        if (!bigger) { r->eof = 1; return 0; }
        r->buffer = bigger;
        r->capacity = grown;
    }
    for (;;) {
#ifdef _WIN32
        int n = _read(r->fd, r->buffer + r->end, (unsigned int)(r->capacity - r->end));
#else
        ssize_t n = read(r->fd, r->buffer + r->end, r->capacity - r->end);
        if (n < 0 && errno == EINTR) continue;
#endif
        if (n <= 0) {
            r->eof = 1;
            if (n < 0) r->failed = 1;
            return 0;
        }
        r->end += (size_t)n;
        return (size_t)n;
    }
}

// 1 when a line is pending, reading as much as it takes to find one; 0 at the
// end of input. A last line without a terminator is still a line, and an empty
// input has none. The terminator is `\n` or `\r\n`, and is not part of the line.
static int line_reader_has_line(LineReader* r) {
    if (r->pending) return 1;
    size_t scanned = 0;
    for (;;) {
        char* data = r->buffer + r->start;
        char* newline = r->end > r->start + scanned
            ? (char*)memchr(data + scanned, '\n', r->end - r->start - scanned)
            : NULL;
        if (newline) {
            r->line_end = (size_t)(newline - r->buffer);
            r->next = r->line_end + 1;
            if (r->line_end > r->start && r->buffer[r->line_end - 1] == '\r') {
                r->line_end--;
            }
            r->pending = 1;
            return 1;
        }
        scanned = r->end - r->start;
        if (line_reader_fill(r) == 0) break;
    }
    if (r->end == r->start) return 0;
    r->line_end = r->end;
    r->next = r->end;
    r->pending = 1;
    return 1;
}

// The pending line as a String the caller owns, found first if need be, and ""
// at the end of input -- allocated like any other line, so every path's result
// is owned.
static char* line_reader_take_line(LineReader* r) {
    size_t length = 0;
    if (r && line_reader_has_line(r)) length = r->line_end - r->start;
    char* out = (char*)rt_base_alloc(length + 1);
    if (!out) return NULL;
    if (length > 0) memcpy(out, r->buffer + r->start, length);
    out[length] = '\0';
    if (r && r->pending) {
        r->start = r->next;
        r->pending = 0;
        r->token_ready = 0;
    }
    return out;
}

// This process's standard input, through one reader for the whole process.
//
// **One reader, one cursor.** Lines, tokens, bytes and the rest of the input are all
// taken from this one buffer, so the calls can be mixed and each begins exactly where
// the one before stopped. Reading descriptor 0 directly (`Stream { descriptor: 0 }`)
// bypasses the buffer and skips whatever it already holds.
//
// **Each call is atomic, and a pair of calls is not.** Every `io_stdin_*` entry point
// takes the reader's lock for its whole duration, so two tasks reading at once never
// tear or repeat an item: each line, token or byte goes to exactly one of them. The
// iterator protocol is two calls, though (`has_line`, then `take_line`), so a second
// reader can take the line the first one found; a program with two readers should
// give the input to one task. A reader blocked in `read` holds the lock, and the
// others sleep.
static LineReader io_stdin_reader = { 0 };
static volatile int io_stdin_lock_flag;
// Set (by prismio_task_begin) before the first task's thread exists. Until then there
// is one thread and nothing to exclude, so the lock costs nothing: a line read is
// about 15 ns, and two atomic exchanges per call were a visible fraction of that.
static int io_stdin_threaded;

// The hot calls (a line, a token, a byte) test `io_stdin_threaded` once and run the plain
// body when it is clear, so a single-threaded program pays one predictable branch and the
// body still inlines into its caller.
//
// **The flag is not `volatile`, and that is measured.** Reading 3 million lines was 43.4 ms
// with no lock at all and 56.6 ms with a `volatile` flag tested around each call: a volatile
// load cannot be merged or moved, and it kept the scan for a line from being fused with the copy
// that follows. A plain load is correct here because the flag changes once, in the thread that
// is about to create another (`pthread_create` publishes it), and never changes back.
// `name_locked` is the same call made while holding the lock, out of line so the plain body
// is the only one left to inline into the fast path.
#define IO_STDIN_GUARDED(type, name, call)                                  \
    static __attribute__((noinline)) type name##_locked(void) {             \
        io_stdin_lock();                                                    \
        type guarded_result = call;                                         \
        io_stdin_unlock();                                                  \
        return guarded_result;                                              \
    }

static void io_stdin_lock(void) {
    while (__atomic_exchange_n(&io_stdin_lock_flag, 1, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        Sleep(1);
#else
        struct timespec pause = { 0, 100000 };
        nanosleep(&pause, NULL);
#endif
    }
}

static void io_stdin_unlock(void) {
    __atomic_store_n(&io_stdin_lock_flag, 0, __ATOMIC_RELEASE);
}

IO_STDIN_GUARDED(int, io_stdin_has_line, line_reader_has_line(&io_stdin_reader))

int io_stdin_has_line(void) {
    if (__builtin_expect(io_stdin_threaded, 0)) return io_stdin_has_line_locked();
    return line_reader_has_line(&io_stdin_reader);
}

IO_STDIN_GUARDED(char*, io_stdin_take_line, line_reader_take_line(&io_stdin_reader))

char* io_stdin_take_line(void) {
    if (__builtin_expect(io_stdin_threaded, 0)) return io_stdin_take_line_locked();
    return line_reader_take_line(&io_stdin_reader);
}

// 1 when the input ended because the descriptor failed, not because it was exhausted.
int io_stdin_failed(void) {
    io_stdin_lock();
    int failed = io_stdin_reader.failed;
    io_stdin_unlock();
    return failed;
}

// Everything not yet handed out, to the end of input. A line found by
// `io_stdin_has_line` and not yet taken is part of it.
char* io_stdin_read_all(void) {
    io_stdin_lock();
    LineReader* r = &io_stdin_reader;
    r->pending = 0;
    r->token_ready = 0;
    while (line_reader_fill(r) > 0) {}
    size_t length = r->end - r->start;
    char* out = (char*)rt_base_alloc(length + 1);
    if (out) {
        if (length > 0) memcpy(out, r->buffer + r->start, length);
        out[length] = '\0';
        r->start = r->end;
    }
    io_stdin_unlock();
    return out;
}

// Tokens: runs of anything but space, tab, line feed and carriage return -- the whitespace
// `trim` and `splitWhitespace` in std.string already mean. The byte that ends a token is not
// consumed, so `readToken` then `readLine` gives the rest of that line, as C++'s
// `cin >> x` then `getline` does. Looking for a token skips the whitespace before it,
// including line ends, which is the one thing a probe consumes.
static int is_token_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// 1 with `*length` the size of the next token, which starts at `r->start`; 0 when only
// whitespace is left. Reads as much as it takes, so a token may span any number of
// buffer fills.
static int line_reader_find_token(LineReader* r, size_t* length) {
    r->pending = 0;
    if (r->token_ready) {
        *length = r->token_length;
        return 1;
    }
    for (;;) {
        while (r->start < r->end && is_token_space((unsigned char)r->buffer[r->start])) r->start++;
        if (r->start < r->end) break;
        if (line_reader_fill(r) == 0) return 0;
    }
    size_t scanned = 0;
    for (;;) {
        while (r->start + scanned < r->end
               && !is_token_space((unsigned char)r->buffer[r->start + scanned])) scanned++;
        if (r->start + scanned < r->end) break;
        if (line_reader_fill(r) == 0) break;
    }
    *length = scanned;
    r->token_ready = 1;
    r->token_length = scanned;
    return 1;
}

static int io_stdin_find_token(void) {
    size_t length = 0;
    return line_reader_find_token(&io_stdin_reader, &length);
}

IO_STDIN_GUARDED(int, io_stdin_has_token, io_stdin_find_token())

int io_stdin_has_token(void) {
    if (__builtin_expect(io_stdin_threaded, 0)) return io_stdin_has_token_locked();
    return io_stdin_find_token();
}

// The next token as a String the caller owns, NULL when there is none. Finding and taking
// happen under one hold of the lock, which is what `readToken` needs: asked as
// `io_stdin_has_token` then `io_stdin_take_token`, two tasks could both be told "one left"
// and the second would take an empty String, so a count of the tokens came out one too
// many (x86-64 Linux, CI 2026-11-10; the arm64 machines never interleaved the pair).
// A token with a NUL byte in it ends there as a String; `readByte` and `readBytes` see all of it.
static char* io_stdin_read_token_unlocked(void) {
    LineReader* r = &io_stdin_reader;
    size_t length = 0;
    if (!line_reader_find_token(r, &length)) return NULL;
    char* out = (char*)rt_base_alloc(length + 1);
    if (out) {
        if (length > 0) memcpy(out, r->buffer + r->start, length);
        out[length] = '\0';
        r->start += length;
        r->token_ready = 0;
    }
    return out;
}

IO_STDIN_GUARDED(char*, io_stdin_read_token, io_stdin_read_token_unlocked())

char* io_stdin_read_token(void) {
    if (__builtin_expect(io_stdin_threaded, 0)) return io_stdin_read_token_locked();
    return io_stdin_read_token_unlocked();
}

// The next token as a String the caller owns, "" when there is none (as
// `io_stdin_take_line` answers at the end). The second half of the `tokens()` iterator's
// pair; a caller that wants one token or none uses `io_stdin_read_token`.
static char* io_stdin_take_token_unlocked(void) {
    char* token = io_stdin_read_token_unlocked();
    if (token) return token;
    char* empty = (char*)rt_base_alloc(1);
    if (empty) empty[0] = '\0';
    return empty;
}

IO_STDIN_GUARDED(char*, io_stdin_take_token, io_stdin_take_token_unlocked())

char* io_stdin_take_token(void) {
    if (__builtin_expect(io_stdin_threaded, 0)) return io_stdin_take_token_locked();
    return io_stdin_take_token_unlocked();
}

// The next byte, 0 to 255, or -1 at the end of input.
static int io_stdin_read_byte_unlocked(void) {
    LineReader* r = &io_stdin_reader;
    r->pending = 0;
    r->token_ready = 0;
    if (r->start < r->end || line_reader_fill(r) > 0) return (unsigned char)r->buffer[r->start++];
    return -1;
}

IO_STDIN_GUARDED(int, io_stdin_read_byte, io_stdin_read_byte_unlocked())

int io_stdin_read_byte(void) {
    if (__builtin_expect(io_stdin_threaded, 0)) return io_stdin_read_byte_locked();
    return io_stdin_read_byte_unlocked();
}

extern void mem_bytes_resize(void* bytes, int length);
extern uintptr_t mem_bytes_data(void* bytes);

// Up to `count` bytes (all that remain when `count` is negative) appended to the empty
// `Vec<U8>` `bytes`, which is resized to what was read; answers how many. Fewer than
// asked means the input ended first. Bytes are copied as they are: no NUL or UTF-8
// rule applies, and a line found by `io_stdin_has_line` and not yet taken is counted.
// A single call hands out at most INT_MAX bytes.

int io_stdin_read_into(void* bytes, int count) {
    io_stdin_lock();
    LineReader* r = &io_stdin_reader;
    r->pending = 0;
    r->token_ready = 0;
    size_t want = count >= 0 ? (size_t)count : (size_t)INT_MAX;
    while (r->end - r->start < want && line_reader_fill(r) > 0) {}
    size_t length = r->end - r->start;
    if (length > want) length = want;
    if (length > (size_t)INT_MAX) length = (size_t)INT_MAX;
    if (length > 0) {
        mem_bytes_resize(bytes, (int)length);
        memcpy((unsigned char*)mem_bytes_data(bytes), r->buffer + r->start, length);
        r->start += length;
    }
    io_stdin_unlock();
    return (int)length;
}

// Exactly `count` bytes of standard input as text, or fewer when it ends first: the
// same bytes as `io_stdin_read_into`, as a String, so a header read with `readLine`
// and a body of the length it announced can be read as the text it is. A String ends
// at its first NUL, so a NUL among the bytes cuts the text there.
char* io_stdin_take_text(int count) {
    io_stdin_lock();
    LineReader* r = &io_stdin_reader;
    r->pending = 0;
    r->token_ready = 0;
    size_t want = count > 0 ? (size_t)count : 0;
    while (r->end - r->start < want && line_reader_fill(r) > 0) {}
    size_t length = r->end - r->start;
    if (length > want) length = want;
    char* out = (char*)rt_base_alloc(length + 1);
    if (out) {
        const unsigned char* zero = length ? (const unsigned char*)memchr(r->buffer + r->start, 0, length) : NULL;
        size_t text = zero ? (size_t)(zero - (const unsigned char*)(r->buffer + r->start)) : length;
        if (text > 0) memcpy(out, r->buffer + r->start, text);
        out[text] = '\0';
        r->start += length;
    }
    io_stdin_unlock();
    return out;
}

// Standard input and output carry bytes, not text. Windows translates `\n` to `\r\n` on the
// way out and stops reading at a Ctrl-Z, which corrupts any protocol that counts bytes; the
// CRT's per-descriptor mode is the switch. A no-op everywhere else.
void stdio_binary(void) {
#ifdef _WIN32
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
#endif
}

// Waiting on several descriptors at once, with a timeout: the one primitive a program
// that serves a client and supervises children needs, and the reason it needs no thread.
//
// Descriptor 0 is special in one way. This process's stdin has a buffer (the line
// reader above), and bytes already in it will never make the descriptor readable
// again, so a poll that looked only at the kernel would sleep through a message that
// is already here. Buffered input, and the end of input, count as ready.
//
// The set is built with `poll_clear` and `poll_add` and waited on with `poll_wait`,
// the shape `proc_spawn_begin` and `proc_spawn_arg` already have; like them it is
// process-global and unlocked. At most POLL_MAX descriptors.
#define POLL_MAX 64

static int poll_descriptors[POLL_MAX];
static int poll_count;

static int stdin_has_buffered(void) {
    return io_stdin_reader.end > io_stdin_reader.start || io_stdin_reader.eof;
}

#ifdef _WIN32
// A pipe handle cannot be waited on, so it is polled; a console or a file is always
// "ready" and the read blocks, as it would have.
static int descriptor_ready(int fd) {
    if (fd == 0 && stdin_has_buffered()) return 1;
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE || GetFileType(h) != FILE_TYPE_PIPE) return 1;
    DWORD available = 0;
    if (!PeekNamedPipe(h, NULL, 0, NULL, &available, NULL)) return 1;
    return available > 0;
}

// The wait follows the clock. `Sleep(1)` sleeps one timer tick, about 15.6 ms unless something has raised the
// resolution, so counting the sleeps made a 30 ms wait last nearly half a second.
static int poll_wait_on(const int* fds, int count, int ms) {
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)ms;
    for (;;) {
        for (int i = 0; i < count; i++) {
            if (fds[i] >= 0 && descriptor_ready(fds[i])) return i;
        }
        if (GetTickCount64() >= deadline) return -1;
        Sleep(1);
    }
}
#else
static int poll_wait_on(const int* fds, int count, int ms) {
    for (int i = 0; i < count; i++) {
        if (fds[i] == 0 && stdin_has_buffered()) return i;
    }
    struct pollfd watched[POLL_MAX];
    for (int i = 0; i < count; i++) {
        watched[i].fd = fds[i];
        watched[i].events = POLLIN;
        watched[i].revents = 0;
    }
    for (;;) {
        int n = poll(watched, (nfds_t)count, ms);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        for (int i = 0; i < count; i++) {
            if (watched[i].revents != 0) return i;
        }
        return -1;
    }
}
#endif

void poll_clear(void) {
    poll_count = 0;
}

// The position of the descriptor in the set, or -1 when the set is full.
int poll_add(int fd) {
    if (poll_count >= POLL_MAX) return -1;
    poll_descriptors[poll_count] = fd;
    return poll_count++;
}

// The position of the first descriptor with something to read (or that has hung up,
// which a read reports at once), or -1 when `ms` milliseconds pass with none. A
// negative descriptor is never ready, so a closed stream can stay in the set.
int poll_wait(int ms) {
    return poll_wait_on(poll_descriptors, poll_count, ms < 0 ? 0 : ms);
}

// 1 when reading standard input would not block: `waitForInput` in std/io/input.psm.
int io_stdin_ready(int ms) {
    int only = 0;
    return poll_wait_on(&only, 1, ms < 0 ? 0 : ms) >= 0;
}

// A file's lines: `readLines(path)` in std/fs.psm.
//
// **A handle is an Int, and it names a slot and a generation.** Prismio has no
// destructor to close a file with, so the reader closes itself when it reaches
// the end (`fs_lines_has_line` answering 0), which is how every `for line in`
// loop ends; `close` is for a loop that stops early. A slot freed at the end
// may be reused by the next `readLines`, and an iterator asked again after its
// end must not read someone else's file -- so a handle carries the generation it
// was opened in, and a stale one answers "no more lines".
//
// The table is process-global and unlocked, like stdin's reader. It holds at
// most 65,535 open files, far more than a process's descriptor limit.
#define FS_LINES_SLOT_BITS 16
#define FS_LINES_MAX_SLOTS ((1 << FS_LINES_SLOT_BITS) - 1)

typedef struct {
    LineReader reader;
    int generation;
    int open;
} FsLinesSlot;

static FsLinesSlot* fs_lines_slots;
static int fs_lines_slot_count;

static LineReader* fs_lines_reader(int handle) {
    if (handle < 0) return NULL;
    int slot = handle & FS_LINES_MAX_SLOTS;
    int generation = handle >> FS_LINES_SLOT_BITS;
    if (slot >= fs_lines_slot_count) return NULL;
    FsLinesSlot* s = &fs_lines_slots[slot];
    if (!s->open || s->generation != generation) return NULL;
    return &s->reader;
}

void fs_lines_close(int handle) {
    LineReader* r = fs_lines_reader(handle);
    if (!r) return;
    FsLinesSlot* s = &fs_lines_slots[handle & FS_LINES_MAX_SLOTS];
#ifdef _WIN32
    _close(r->fd);
#else
    close(r->fd);
#endif
    tmp_free(r->buffer);
    memset(r, 0, sizeof(*r));
    s->open = 0;
    // Wraps within 15 bits, so a handle stays a non-negative Int.
    s->generation = (s->generation + 1) & 0x7FFF;
}

// A handle, or -1 when the file cannot be opened for reading.
int fs_lines_open(const char* path) {
#ifdef _WIN32
    int fd = _open(path, _O_RDONLY | _O_BINARY);
#else
    int fd = open(path, O_RDONLY);
#endif
    if (fd < 0) return -1;
    int slot = 0;
    while (slot < fs_lines_slot_count && fs_lines_slots[slot].open) slot++;
    if (slot == fs_lines_slot_count) {
        if (slot >= FS_LINES_MAX_SLOTS) {
#ifdef _WIN32
            _close(fd);
#else
            close(fd);
#endif
            return -1;
        }
        int grown = fs_lines_slot_count ? fs_lines_slot_count * 2 : 8;
        if (grown > FS_LINES_MAX_SLOTS) grown = FS_LINES_MAX_SLOTS;
        FsLinesSlot* bigger = (FsLinesSlot*)tmp_realloc(fs_lines_slots,
                                                    (size_t)grown * sizeof(FsLinesSlot));
        if (!bigger) {
#ifdef _WIN32
            _close(fd);
#else
            close(fd);
#endif
            return -1;
        }
        memset(bigger + fs_lines_slot_count, 0,
               (size_t)(grown - fs_lines_slot_count) * sizeof(FsLinesSlot));
        fs_lines_slots = bigger;
        fs_lines_slot_count = grown;
    }
    FsLinesSlot* s = &fs_lines_slots[slot];
    memset(&s->reader, 0, sizeof(s->reader));
    s->reader.fd = fd;
    s->open = 1;
    return (s->generation << FS_LINES_SLOT_BITS) | slot;
}

// 1 when a line is pending. At the end of the file the reader closes itself,
// and a closed or stale handle has no lines.
int fs_lines_has_line(int handle) {
    LineReader* r = fs_lines_reader(handle);
    if (!r) return 0;
    if (line_reader_has_line(r)) return 1;
    fs_lines_close(handle);
    return 0;
}

// The pending line, owned by the caller; "" once there are none.
char* fs_lines_take_line(int handle) {
    return line_reader_take_line(fs_lines_reader(handle));
}

// The clocks and the sleep behind std/time.psm. Nanoseconds as `int64_t`
// everywhere: 292 years either side of the origin, and a Prismio `Int` is 32
// bits, so nothing narrower holds a timestamp.
//
// **Monotonic is the clock to measure with.** It never steps backwards when the
// wall clock is set, and its origin is unspecified (boot, on Linux) -- which is
// why std.time hands out an `Instant` to subtract rather than a number to read.
//
// Windows has no `clock_gettime`. `QueryPerformanceCounter` counts at a
// frequency fixed at boot, and the conversion splits the count into whole
// seconds and a remainder so `count * 1e9` cannot overflow at a 10 MHz
// frequency after 29 years of uptime. The wall clock is a FILETIME: 100 ns
// ticks since 1601.
int64_t time_monotonic_nanos(void) {
#ifdef _WIN32
    static LARGE_INTEGER frequency;
    if (frequency.QuadPart == 0) QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER count;
    QueryPerformanceCounter(&count);
    int64_t seconds = count.QuadPart / frequency.QuadPart;
    int64_t rest = count.QuadPart % frequency.QuadPart;
    return seconds * 1000000000LL + rest * 1000000000LL / frequency.QuadPart;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
#endif
}

int64_t time_unix_nanos(void) {
#ifdef _WIN32
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    int64_t ticks = ((int64_t)now.dwHighDateTime << 32) | (int64_t)now.dwLowDateTime;
    return (ticks - 116444736000000000LL) * 100;
#else
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
#endif
}

// Sleeps at least `nanos`, and returns at once for zero or less. A signal that
// interrupts `nanosleep` resumes it for what is left, so a program with a
// signal handler still sleeps as long as it asked. `Sleep` takes milliseconds,
// rounded up so a short sleep is not a zero one.
void time_sleep_nanos(int64_t nanos) {
    if (nanos <= 0) return;
#ifdef _WIN32
    int64_t millis = (nanos + 999999) / 1000000;
    while (millis > 0) {
        DWORD step = millis > 0x7fffffffLL ? 0x7fffffffUL : (DWORD)millis;
        Sleep(step);
        millis -= (int64_t)step;
    }
#else
    struct timespec want = { (time_t)(nanos / 1000000000LL), (long)(nanos % 1000000000LL) };
    struct timespec left;
    while (nanosleep(&want, &left) != 0 && errno == EINTR) want = left;
#endif
}

//
// REQUIREMENTS 15, and the shape is fixed by SPEC 11 item 10: *isolation*
// concurrency, no shared mutable heap, no atomic counts on the common path.
// Everything here exists to make that sentence enforceable rather than
// aspirational -- and to give AIF's `T` domain (INFERENCE 2.3) something to
// attach to, which it has never had.
//
// Two primitives, and the split between them is the whole design:
//
//   * A **task** takes ownership of its arguments. `spawn f(x)` moves `x` in;
//     the move checker makes the parent's binding dead, so no second owning
//     reference exists and INFERENCE's T-SPAWN-MOVE lands the value at
//     `Transferred` rather than `CrossThread`. Transferred is the tier
//     isolation exists to produce: the spawn is itself a synchronisation edge,
//     so a release/acquire pair there is sufficient and the *count stays
//     non-atomic*. That is the sentence SPEC 11 item 10 is protecting.
//   * A **channel** carries messages between tasks. The message is moved, not
//     shared -- send hands the pointer over and the sender must not keep it.
//     The channel is the one object both tasks hold at once, which is exactly
//     why it is a runtime object with its own lock rather than a Prismio heap
//     value: nothing the solver tiers is shared, so nothing the solver tiers
//     needs an atomic count.
//
// The arity ceiling is three, and it is a real ceiling rather than a variadic
// call through a mistyped pointer. Calling a one-argument function through a
// three-argument function pointer happens to work on every ABI anyone ships and
// is still undefined; the switch below costs four lines and is defined.

// The threading primitives moved to prismio_runtime.h when `--verify`'s ledger
// became the second user; see the note there.

// A task's result comes back through `join`, so the runtime has to call the
// spawned function through a pointer of its *real* type. Twelve typedefs --
// three return kinds by four arities -- rather than one signature and a cast.
//
// The cast would work on every ABI anyone ships and is still undefined, and
// with return values it stops being merely formal: an i32-returning function
// called through a pointer declared to return void* leaves the upper half of
// the register undefined on exactly the 64-bit targets this compiles for.
#define PRISMIO_RK_INT  0
#define PRISMIO_RK_PTR  1
#define PRISMIO_RK_VOID 2
// Above the return kind: which values are blocks from prismio_task_box, freed with the
// task. src/ir/expr.psm sets the same bits.
#define PRISMIO_RK_KIND         3
#define PRISMIO_RK_BOXED_RESULT 8
#define PRISMIO_RK_BOXED_ARG    16

// A `Float?` or an `I64?` -- sixteen bytes, more than a slot -- on its way in or out.
void* prismio_task_box(const void* value) {
    void* box = malloc(16);
    if (!box) {
        fprintf(stderr, "panic: could not start a task: out of memory\n");
        exit(101);
    }
    memcpy(box, value, 16);
    return box;
}

typedef int   (*PrismioFnI0)(void);
typedef int   (*PrismioFnI1)(prismio_task_word);
typedef int   (*PrismioFnI2)(prismio_task_word, prismio_task_word);
typedef int   (*PrismioFnI3)(prismio_task_word, prismio_task_word, prismio_task_word);
typedef prismio_task_word (*PrismioFnP0)(void);
typedef prismio_task_word (*PrismioFnP1)(prismio_task_word);
typedef prismio_task_word (*PrismioFnP2)(prismio_task_word, prismio_task_word);
typedef prismio_task_word (*PrismioFnP3)(prismio_task_word, prismio_task_word, prismio_task_word);
typedef void  (*PrismioFnV0)(void);
typedef void  (*PrismioFnV1)(prismio_task_word);
typedef void  (*PrismioFnV2)(prismio_task_word, prismio_task_word);
typedef void  (*PrismioFnV3)(prismio_task_word, prismio_task_word, prismio_task_word);

typedef struct {
    PRISMIO_THREAD_T thread;
    void* fn;
    int rkind;
    int nargs;
    prismio_task_word a[3];
    int result_i;
    prismio_task_word result_p;
    int joined;
    int started;
    // 1 when `started` means a thread exists to be waited for, 0 when the task ran
    // inline on whichever thread awaited it (an `async fn` future nobody spawned).
    int threaded;
    // Who is still holding the handle: the binding that got it, and a `scope` that
    // registered it. `prismio_task_release` frees at zero, so a scope's end and a
    // binding's drop may come in either order.
    int refs;
#ifdef PRISMIO_AIF_VERIFY
    void* spawner;
#endif
} PrismioTask;

static void prismio_task_invoke(PrismioTask* t) {
    prismio_task_word* a = t->a;
    if ((t->rkind & PRISMIO_RK_KIND) == PRISMIO_RK_PTR) {
        switch (t->nargs) {
            case 0:  t->result_p = ((PrismioFnP0)t->fn)(); return;
            case 1:  t->result_p = ((PrismioFnP1)t->fn)(a[0]); return;
            case 2:  t->result_p = ((PrismioFnP2)t->fn)(a[0], a[1]); return;
            default: t->result_p = ((PrismioFnP3)t->fn)(a[0], a[1], a[2]); return;
        }
    }
    if ((t->rkind & PRISMIO_RK_KIND) == PRISMIO_RK_VOID) {
        switch (t->nargs) {
            case 0:  ((PrismioFnV0)t->fn)(); return;
            case 1:  ((PrismioFnV1)t->fn)(a[0]); return;
            case 2:  ((PrismioFnV2)t->fn)(a[0], a[1]); return;
            default: ((PrismioFnV3)t->fn)(a[0], a[1], a[2]); return;
        }
    }
    switch (t->nargs) {
        case 0:  t->result_i = ((PrismioFnI0)t->fn)(); return;
        case 1:  t->result_i = ((PrismioFnI1)t->fn)(a[0]); return;
        case 2:  t->result_i = ((PrismioFnI2)t->fn)(a[0], a[1]); return;
        default: t->result_i = ((PrismioFnI3)t->fn)(a[0], a[1], a[2]); return;
    }
}

static void prismio_task_thread(PrismioTask* t) {
    prismio_memory_thread_enter();
#ifdef PRISMIO_AIF_VERIFY
    void* spawner = t->spawner;
    aif_verify_adopt(spawner);
#endif
    prismio_task_invoke(t);
#ifdef PRISMIO_AIF_VERIFY
    aif_verify_disown(spawner);
#endif
    prismio_memory_thread_cleanup();
}

#ifdef _WIN32
static DWORD WINAPI prismio_task_entry(LPVOID arg) {
    prismio_task_thread((PrismioTask*)arg);
    return 0;
}
#else
static void* prismio_task_entry(void* arg) {
    prismio_task_thread((PrismioTask*)arg);
    return NULL;
}
#endif

// Emitted by generate_expression for a SPAWN_EXPR. Returns an opaque handle;
// the language types it `Task<R>`, where R is what `join` yields.
//
// A task that cannot be started is a panic. It used to run **inline**, on the
// argument that a task shares nothing with its parent, so a serial fallback
// gives the same result. A channel breaks that argument: a producer run inline
// blocks on a full channel whose consumer has not been spawned yet, and the
// program deadlocks instead of reporting anything. Exit 101 with the reason,
// as `panic` does, so the failure says what it is.
static void prismio_task_start_failed(const char* reason) {
    fflush(stdout);
    fprintf(stderr, "panic: could not start a task: %s\n", reason);
    exit(101);
}

// A task that exists and has not started. `spawn f(x)` creates one and starts it at
// once; an `async fn` called without `await` creates one and leaves it, so that
// awaiting it runs the body where the await is and spawning it runs the body beside the
// spawner. Nothing is allocated for the arguments: the three slots are the task's own.
static PrismioTask* prismio_task_make(void* fn, int rkind, int nargs,
    prismio_task_word a0, prismio_task_word a1, prismio_task_word a2) {
    PrismioTask* t = (PrismioTask*)calloc(1, sizeof(PrismioTask));
    if (!t) prismio_task_start_failed("out of memory");
    t->fn = fn;
    t->rkind = rkind;
    t->nargs = (nargs < 0) ? 0 : (nargs > 3 ? 3 : nargs);
    t->a[0] = a0;
    t->a[1] = a1;
    t->a[2] = a2;
    t->refs = 1;
    return t;
}

// Puts the task on a thread of its own. Idempotent: starting a task that has started
// is a no-op, which is what makes `spawn fut` safe to write twice.
static int prismio_task_begin(PrismioTask* t) {
    if (t->started) return 0;

    // Publish the switch before the OS can run the new thread. Programs that
    // never spawn retain the direct process-local arena fast path.
    prismio_memory_threads_enable();
    if (!io_stdin_threaded) io_stdin_threaded = 1;  /* first set before a second thread */
#ifdef PRISMIO_AIF_VERIFY
    t->spawner = aif_verify_spawner();
#endif

#ifdef _WIN32
    t->thread = CreateThread(NULL, 0, prismio_task_entry, t, 0, NULL);
    t->started = (t->thread != NULL);
    if (!t->started) prismio_task_start_failed("CreateThread failed");
#else
    int err = pthread_create(&t->thread, NULL, prismio_task_entry, t);
    t->started = (err == 0);
    if (!t->started) prismio_task_start_failed(strerror(err));
#endif
    t->threaded = 1;
    return 1;
}

void* prismio_task_spawn(void* fn, int rkind, int nargs,
    prismio_task_word a0, prismio_task_word a1, prismio_task_word a2) {
    PrismioTask* t = prismio_task_make(fn, rkind, nargs, a0, a1, a2);
    prismio_task_begin(t);
    return t;
}

// `async fn` called and not awaited: the task, not started.
void* prismio_future_new(void* fn, int rkind, int nargs,
    prismio_task_word a0, prismio_task_word a1, prismio_task_word a2) {
    return prismio_task_make(fn, rkind, nargs, a0, a1, a2);
}

// The wait itself, shared by the three typed accessors below. Split out because
// joining twice must not wait on a dead thread: the language does not stop a
// program from doing it -- a handle is copyable -- so the runtime has to.
//
// A task that never started is run here, on this thread, and that is `await` on a
// future: the body executes where the await is, with this thread's stack and arenas,
// exactly as a call would. Nothing waits and nothing is created, which is why awaiting
// a future costs a call and not a thread.
static PrismioTask* prismio_task_await(void* handle) {
    PrismioTask* t = (PrismioTask*)handle;
    if (!t) return NULL;
    if (!t->joined) {
        if (!t->started) {
            t->started = 1;
            prismio_task_invoke(t);
        } else if (t->threaded) {
#ifdef _WIN32
            WaitForSingleObject(t->thread, INFINITE);
            CloseHandle(t->thread);
#else
            pthread_join(t->thread, NULL);
#endif
        }
        t->joined = 1;
    }
    return t;
}

// ---------------------------------------------------------------------------
// scope { }
// ---------------------------------------------------------------------------
//
// A scope is the list of tasks started inside it. Its end waits for all of them, so
// nothing a `scope` started can run after the code around it has moved on -- which is
// what makes it safe for such a task to be given values that the scope's own owner will
// release. The scope holds a reference to each task, so a binding that drops its handle
// early does not free a task the scope is still going to wait for.
typedef struct {
    PrismioTask** tasks;
    int len;
    int cap;
} PrismioScope;

void* prismio_scope_new(void) {
    PrismioScope* sc = (PrismioScope*)calloc(1, sizeof(PrismioScope));
    if (!sc) prismio_task_start_failed("out of memory");
    return sc;
}

static void prismio_scope_add(PrismioScope* sc, PrismioTask* t) {
    if (sc->len == sc->cap) {
        int cap = sc->cap ? sc->cap * 2 : 4;
        PrismioTask** grown = (PrismioTask**)tmp_realloc(sc->tasks, (size_t)cap * sizeof(PrismioTask*));
        if (!grown) prismio_task_start_failed("out of memory");
        sc->tasks = grown;
        sc->cap = cap;
    }
    t->refs++;
    sc->tasks[sc->len++] = t;
}

void* prismio_scope_spawn(void* scope, void* fn, int rkind, int nargs,
    prismio_task_word a0, prismio_task_word a1, prismio_task_word a2) {
    PrismioTask* t = prismio_task_make(fn, rkind, nargs, a0, a1, a2);
    prismio_task_begin(t);
    if (scope) prismio_scope_add((PrismioScope*)scope, t);
    return t;
}

// `spawn fut`: starts a future that was built earlier, and answers with it. The scope,
// when there is one, takes its reference only if this call is what started the task.
void* prismio_task_start(void* scope, void* handle) {
    PrismioTask* t = (PrismioTask*)handle;
    if (!t) return handle;
    if (prismio_task_begin(t) && scope) prismio_scope_add((PrismioScope*)scope, t);
    return handle;
}

void prismio_task_release(void* handle);

void prismio_scope_end(void* scope) {
    PrismioScope* sc = (PrismioScope*)scope;
    if (!sc) return;
    for (int i = 0; i < sc->len; i++) {
        prismio_task_await(sc->tasks[i]);
        prismio_task_release(sc->tasks[i]);
    }
    tmp_free(sc->tasks);
    tmp_free(sc);
}

// Three accessors rather than one returning a word the caller reinterprets.
// Which one is emitted is decided by the callee's declared return type, which
// the compiler knows statically -- so the type the task produced and the type
// read back out are the same by construction rather than by convention.
int prismio_task_join(void* handle) {
    PrismioTask* t = prismio_task_await(handle);
    return t ? t->result_i : 0;
}

prismio_task_word prismio_task_join_p(void* handle) {
    PrismioTask* t = prismio_task_await(handle);
    return t ? t->result_p : 0;
}

void prismio_task_join_v(void* handle) {
    prismio_task_await(handle);
}

// The join is the synchronisation edge, so the handle is dead the moment it
// returns and the caller has nothing left to free by hand.
void prismio_task_release(void* handle) {
    PrismioTask* t = (PrismioTask*)handle;
    if (!t) return;
    if (--t->refs > 0) return;
    for (int i = 0; i < 3; i++) {
        if (t->rkind & (PRISMIO_RK_BOXED_ARG << i)) tmp_free((void*)(uintptr_t)t->a[i]);
    }
    if (t->rkind & PRISMIO_RK_BOXED_RESULT) tmp_free((void*)(uintptr_t)t->result_p);
    tmp_free(t);
}

// A bounded channel: Vyukov's array queue, as crossbeam and Rust's std::sync::mpsc have it.
//
// **A lock on every message is what this replaces, and it was the whole of
// graph_churn_transfer's gap.** Every send and receive took a pthread mutex and signalled
// under it, so a pipeline stage spent more time in `psynch_mutexwait`, `psynch_cvwait` and
// `psynch_mutexdrop` than in its own work. Spinning in front of that lock made one benchmark
// faster and channel_pipeline 7x slower, because small messages then contend for the lock
// once each.
//
// `tail` and `head` count messages for the channel's whole life, each on its own cache line.
// A position's slot is its count modulo the capacity, and the slot's stamp, in front of the
// message so that one cache line carries both, says whose turn it is: `2 * pos` when the
// sender of `pos` may fill it, `2 * pos + 1` when the receiver of `pos` may empty it, and
// `2 * (pos + cap)` when it has gone round to the next sender. Doubled, because with a
// capacity of 1 Vyukov's `pos + 1` means both "full for this receiver" and "empty for the next
// sender". A side claims its position by CAS on its own counter, and the stamp store is what
// publishes the message.
//
// The lock and the two conditions are only for sleeping. A thread backs off for a few
// microseconds first, then sleeps. A side about to sleep counts itself and looks
// again, and a side that published looks at the count, one of them seeing the other (a
// Dekker pair of sequentially consistent accesses, which AArch64 does with `stlr` and `ldar`
// and no barrier); so a message with nobody asleep makes no system call.
//
// The ring is allocated by the first message: a pointer's width for a channel of owning
// messages, and the element's for a plain-data one, which is decided by sema and is one or
// the other for the channel's whole life.
#define CHAN_CACHE_LINE 128
// Set in `tail` by close, so that a claim and a close are one atomic order: no send can
// claim a position after a receiver has seen the channel closed and empty.
#define CHAN_CLOSED ((uint64_t)1 << 63)
// Steps of back-off before a thread sleeps, each a square number of spins up to a limit: the
// schedule std::sync::mpmc settled on, on top of a first pause it does not have.
#define CHAN_SPIN_LIMIT 6
#define CHAN_BACKOFF_STEPS 10
// How long a thread leaves a slot alone after finding it not ready, about a microsecond of
// `isb`. **A look is not free**: it takes the slot's cache line from the side about to write it, so a
// receiver polling as fast as it can makes the sender pay a coherence miss per message and
// neither gets ahead. Long enough a pause and the sender runs on, and the receiver comes back
// to a batch. channel_pipeline in a C model of it: 2.52 ms with no pause, 1.19 at 32 spins, 0.82
// at 128, 1.02 at 256, and Rust's channel, with no pause, is 2.20.
//
// **A batch cannot outgrow the ring, so neither does the pause.** Request and reply over a
// capacity of 1 has nothing to wait for, and 128 spins made its round trip 5x longer. So it is
// two spins a slot, up to the most that paid.
#define CHAN_PAUSE_PER_SLOT 2
#define CHAN_PAUSE_MOST 128

typedef struct {
    uint64_t tail;
    char tail_line[CHAN_CACHE_LINE - sizeof(uint64_t)];
    uint64_t head;
    char head_line[CHAN_CACHE_LINE - sizeof(uint64_t)];
    // Read by every message and written by none, so a sleeper's lock must not share its line.
    unsigned char* ring;
    size_t stride;
    int elem_size;
    int cap;
    // `cap - 1` for a power of two, which most capacities are; 0 means divide.
    uint64_t mask;
    int pause;
    char read_line[CHAN_CACHE_LINE - 2 * sizeof(size_t) - 3 * sizeof(int) - sizeof(uint64_t)];
    int senders_waiting, receivers_waiting;   /* threads and parked tasks */
    struct AioParked* parked[2];              /* tasks, by `sending`; under `lock` */
    PRISMIO_MUTEX_T lock;
    PRISMIO_COND_T not_empty;
    PRISMIO_COND_T not_full;
} PrismioChan;

static inline uint64_t* chan_stamp(const PrismioChan* c, uint64_t pos) {
    size_t slot = (size_t)(c->mask ? pos & c->mask : pos % (uint64_t)c->cap);
    return (uint64_t*)(c->ring + slot * c->stride);
}

static inline void* chan_message(const PrismioChan* c, uint64_t pos) {
    return chan_stamp(c, pos) + 1;
}

static inline void chan_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("isb");
#elif defined(__x86_64__)
    __asm__ volatile("pause");
#endif
}

// Claims the next position to fill: 1 with it in `pos`, 0 when the channel is full, -1
// when it is closed.
static int chan_claim_send(PrismioChan* c, uint64_t* pos) {
    uint64_t t = __atomic_load_n(&c->tail, __ATOMIC_RELAXED);
    for (;;) {
        if (t & CHAN_CLOSED) return -1;
        uint64_t stamp = __atomic_load_n(chan_stamp(c, t), __ATOMIC_ACQUIRE);
        int64_t turn = (int64_t)(stamp - 2 * t);
        if (turn < 0) return 0;
        if (turn == 0 && __atomic_compare_exchange_n(&c->tail, &t, t + 1, 1,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            *pos = t;
            return 1;
        }
        if (turn > 0) t = __atomic_load_n(&c->tail, __ATOMIC_RELAXED);
    }
}

// Claims the next position to empty: 1 with it in `pos`, 0 when no message is ready, -1
// when the channel is closed and drained. A send that has claimed and not yet published
// reads as "not ready": its publish will wake this side.
static int chan_claim_recv(PrismioChan* c, uint64_t* pos) {
    uint64_t h = __atomic_load_n(&c->head, __ATOMIC_RELAXED);
    for (;;) {
        uint64_t stamp = __atomic_load_n(chan_stamp(c, h), __ATOMIC_ACQUIRE);
        int64_t turn = (int64_t)(stamp - (2 * h + 1));
        if (turn < 0) {
            uint64_t t = __atomic_load_n(&c->tail, __ATOMIC_ACQUIRE);
            if ((t & ~CHAN_CLOSED) == h && (t & CHAN_CLOSED)) return -1;
            return 0;
        }
        if (turn == 0 && __atomic_compare_exchange_n(&c->head, &h, h + 1, 1,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            *pos = h;
            return 1;
        }
        if (turn > 0) h = __atomic_load_n(&c->head, __ATOMIC_RELAXED);
    }
}

// Whether the other side has claimed a position and not yet published it, so that what a
// claim is waiting for is already on its way.
static int chan_in_flight(PrismioChan* c, int sending) {
    uint64_t h = __atomic_load_n(&c->head, __ATOMIC_ACQUIRE);
    uint64_t t = __atomic_load_n(&c->tail, __ATOMIC_ACQUIRE) & ~CHAN_CLOSED;
    return sending ? (int64_t)(t - h) < c->cap : t != h;
}

// A claim, waiting for one as long as the channel is full or empty. `claim` is one of the
// two above, and `waiting` and `cond` are the side's own.
//
// **Nobody sleeps while a position is in flight.** A publish wakes one sleeper, and positions
// can be published out of order: with two receivers asleep, the one woken for the second
// message found the first not ready and slept again, and the publish of the first woke only
// one, which left a message queued beside a sleeping receiver. So a sleeper needs the
// channel really empty (or full), and otherwise yields to whoever holds the position.
static int chan_claim(PrismioChan* c, int (*claim)(PrismioChan*, uint64_t*), uint64_t* pos,
                      int* waiting, PRISMIO_COND_T* cond) {
    for (int step = 0;; step++) {
        int got = claim(c, pos);
        if (got != 0) return got;
        if (step <= CHAN_BACKOFF_STEPS) {
            int root = step < CHAN_SPIN_LIMIT ? step : CHAN_SPIN_LIMIT;
            for (int i = 0; i < c->pause + root * root; i++) chan_relax();
        } else {
            PRISMIO_MUTEX_LOCK(&c->lock);
            __atomic_add_fetch(waiting, 1, __ATOMIC_SEQ_CST);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            got = claim(c, pos);
            int in_flight = got == 0 && chan_in_flight(c, claim == chan_claim_send);
            if (got == 0 && !in_flight) PRISMIO_COND_WAIT(cond, &c->lock);
            __atomic_sub_fetch(waiting, 1, __ATOMIC_SEQ_CST);
            PRISMIO_MUTEX_UNLOCK(&c->lock);
            if (got != 0) return got;
            if (in_flight) PRISMIO_YIELD();
            step = CHAN_BACKOFF_STEPS;
        }
    }
}

/* A task waiting on a channel: a link in the channel's list, kept in the task's own frame. */
struct AioWorker;
typedef struct AioParked {
    struct AioParked* next;
    void* frame;
    struct AioWorker* worker;   /* where it parked */
    unsigned char follows;      /* the compiler's: a loop comes before the task's next wait */
    unsigned char leaving;      /* `worker` has not yet returned from suspending it */
} AioParked;
static void aio_wake_parked(struct AioParked* task);

/* Takes one parked task off the channel and queues it. Under the channel's lock. */
static void chan_unpark(PrismioChan* c, int sending) {
    AioParked* task = c->parked[sending];
    if (!task) return;
    c->parked[sending] = task->next;
    __atomic_sub_fetch(sending ? &c->senders_waiting : &c->receivers_waiting, 1, __ATOMIC_SEQ_CST);
    aio_wake_parked(task);
}

/* The lock a task parks and is woken under, held for a few instructions: tried for a while
 * before sleeping on it, which costs far more than the wait. */
static inline void chan_lock(PrismioChan* c) {
#ifndef _WIN32
    for (int i = 0; i < 200; i++) {
        if (pthread_mutex_trylock(&c->lock) == 0) return;
        chan_relax();
    }
#endif
    PRISMIO_MUTEX_LOCK(&c->lock);
}

// A message just went in or came out: wakes one sleeper it lets go, if there is one. Under
// the lock, so a sleeper that looked before the publish is in its wait by now.
static void chan_wake(PrismioChan* c, int* waiting, PRISMIO_COND_T* cond) {
    if (__atomic_load_n(waiting, __ATOMIC_SEQ_CST) == 0) return;
    chan_lock(c);
    chan_unpark(c, cond == &c->not_full);
    PRISMIO_COND_SIGNAL(cond);
    PRISMIO_MUTEX_UNLOCK(&c->lock);
}

static inline int chan_claim_full(PrismioChan* c, uint64_t* pos) {
    return chan_claim(c, chan_claim_send, pos, &c->senders_waiting, &c->not_full);
}

static inline int chan_claim_empty(PrismioChan* c, uint64_t* pos) {
    return chan_claim(c, chan_claim_recv, pos, &c->receivers_waiting, &c->not_empty);
}

static inline void chan_published(PrismioChan* c, uint64_t pos) {
    __atomic_store_n(chan_stamp(c, pos), 2 * pos + 1, __ATOMIC_SEQ_CST);
    chan_wake(c, &c->receivers_waiting, &c->not_empty);
}

static inline void chan_consumed(PrismioChan* c, uint64_t pos) {
    __atomic_store_n(chan_stamp(c, pos), 2 * (pos + (uint64_t)c->cap), __ATOMIC_SEQ_CST);
    chan_wake(c, &c->senders_waiting, &c->not_full);
}

void* chan_new(int capacity) {
    if (capacity < 1) capacity = 1;
    PrismioChan* c = (PrismioChan*)calloc(1, sizeof(PrismioChan));
    if (!c) return NULL;
    c->cap = capacity;
    if ((capacity & (capacity - 1)) == 0) c->mask = (uint64_t)capacity - 1;
    c->pause = capacity < CHAN_PAUSE_MOST / CHAN_PAUSE_PER_SLOT ? capacity * CHAN_PAUSE_PER_SLOT : CHAN_PAUSE_MOST;
    PRISMIO_MUTEX_INIT(&c->lock);
    PRISMIO_COND_INIT(&c->not_empty);
    PRISMIO_COND_INIT(&c->not_full);
    return c;
}

// The ring, for messages of `size` bytes. 0 when it cannot be allocated, which the callers
// report the way a closed channel is reported. The pointer's release publishes the stride
// and the stamps written before it.
static int chan_ring_ready(PrismioChan* c, int size) {
    if (__atomic_load_n(&c->ring, __ATOMIC_ACQUIRE)) return 1;
    PRISMIO_MUTEX_LOCK(&c->lock);
    if (!c->ring) {
        if (size < 1) size = 1;
        size_t stride = sizeof(uint64_t) + (((size_t)size + 7) & ~(size_t)7);
        unsigned char* ring = (unsigned char*)calloc((size_t)c->cap, stride);
        if (ring) {
            for (int i = 0; i < c->cap; i++) *(uint64_t*)(ring + (size_t)i * stride) = 2 * (uint64_t)i;
        }
        c->stride = stride;
        c->elem_size = size;
        __atomic_store_n(&c->ring, ring, __ATOMIC_RELEASE);
    }
    int ready = c->ring != NULL;
    PRISMIO_MUTEX_UNLOCK(&c->lock);
    return ready;
}

// Blocks while the channel is full. Sending on a closed channel drops the
// message and reports 0; the alternative is aborting the program, and a closed
// channel is a race the receiver won rather than a defect in the sender.
int chan_send(void* handle, void* msg) {
    PrismioChan* c = (PrismioChan*)handle;
    if (!c || !chan_ring_ready(c, (int)sizeof(void*))) return 0;
    uint64_t pos;
    if (chan_claim_full(c, &pos) < 0) return 0;
    *(void**)chan_message(c, pos) = msg;
    chan_published(c, pos);
    return 1;
}

// Blocks until a message arrives. Returns NULL once the channel is closed and
// drained, which is how a receiving loop terminates without a sentinel value.
void* chan_recv(void* handle) {
    PrismioChan* c = (PrismioChan*)handle;
    if (!c || !chan_ring_ready(c, (int)sizeof(void*))) return NULL;
    uint64_t pos;
    if (chan_claim_empty(c, &pos) < 0) return NULL;
    void* msg = *(void**)chan_message(c, pos);
    chan_consumed(c, pos);
    return msg;
}

// The plain-data channel: the message is copied into the ring and out again,
// so neither side allocates. `chan_send(c, Msg { val: x })` on a
// `Channel<Msg>` of scalars was a heap box made by the sender and freed by the
// receiver, on another thread -- two of each per message through a two-stage
// pipeline, and the whole of channel_pipeline's gap to C++, which moves the
// value (docs/CHANNELS_PLAN.md). Sema routes a channel here when every field of
// its element type is a scalar (chan_send_copy, chan_recv_copy); a message that
// owns anything still travels as a pointer.

// 1 delivered, 0 dropped because the channel was closed -- chan_send's
// contract. The source stays the sender's: this copies it.
int chan_send_copy(void* handle, const void* src, int size) {
    PrismioChan* c = (PrismioChan*)handle;
    if (!c || !chan_ring_ready(c, size)) return 0;
    uint64_t pos;
    if (chan_claim_full(c, &pos) < 0) return 0;
    memcpy(chan_message(c, pos), src, (size_t)c->elem_size);
    chan_published(c, pos);
    return 1;
}

// 1 with a message copied into `dst`, 0 once the channel is closed and
// drained. A status rather than a pointer, so the destination is the caller's:
// the compiler hands it the value's own storage, which the analysis places on
// the stack when the value stays in the frame.
int chan_recv_copy(void* handle, void* dst, int size) {
    PrismioChan* c = (PrismioChan*)handle;
    if (!c || !chan_ring_ready(c, size)) return 0;
    uint64_t pos;
    if (chan_claim_empty(c, &pos) < 0) return 0;
    memcpy(dst, chan_message(c, pos), (size_t)c->elem_size);
    chan_consumed(c, pos);
    return 1;
}

// Wakes every blocked party. Both claims re-test `tail`'s closed bit, so a broadcast
// is enough and no sleeper can be left holding the old predicate.
void chan_close(void* handle) {
    PrismioChan* c = (PrismioChan*)handle;
    if (!c) return;
    __atomic_fetch_or(&c->tail, CHAN_CLOSED, __ATOMIC_SEQ_CST);
    PRISMIO_MUTEX_LOCK(&c->lock);
    while (c->parked[0]) chan_unpark(c, 0);
    while (c->parked[1]) chan_unpark(c, 1);
    PRISMIO_COND_BROADCAST(&c->not_empty);
    PRISMIO_COND_BROADCAST(&c->not_full);
    PRISMIO_MUTEX_UNLOCK(&c->lock);
}

// SPEC 11 item 10, and this function exists *because* of its second sentence:
// "creating a second owning reference SHALL be a syntactically identifiable
// event." A channel is the one object two tasks are supposed to hold at once,
// and every handle the language can name is affine -- so without an explicit
// duplication there is no way to get one into a task and keep one in the
// parent, and `spawn producer(c)` simply moves the channel away.
//
// So the duplication is spelled out loud. `chan_share` is the event, it is
// visible at the call site, and it is what AIF's aliasing module sees when it
// decides the endpoint is `Shared` rather than `Unique` -- which is what puts
// anything reachable from it at CrossThread, and therefore on an atomic count.
// The alternative, making channel handles quietly copyable, would have bought
// the same programs and lost the only place the analysis could have noticed.
//
// The pointer is returned as-is rather than reference-counted. The contract is
// the one the corpus already follows and the one the join edge makes checkable:
// the creator closes, joins every task it shared with, then frees. A count here
// would have to be atomic, which is the tax this whole design exists to avoid
// paying on anything but the shared object itself.
void* chan_share(void* handle) {
    return handle;
}

// Claimed and not yet emptied. A snapshot of two counters, so a moving channel can read one
// side's claim ahead of the other's.
int chan_len(void* handle) {
    PrismioChan* c = (PrismioChan*)handle;
    if (!c) return 0;
    uint64_t h = __atomic_load_n(&c->head, __ATOMIC_ACQUIRE);
    uint64_t t = __atomic_load_n(&c->tail, __ATOMIC_ACQUIRE) & ~CHAN_CLOSED;
    if (t <= h) return 0;
    return t - h > (uint64_t)c->cap ? c->cap : (int)(t - h);
}

// Freeing a channel someone is still blocked on is a program defect this cannot
// detect. Every caller in the corpus closes, joins, then frees -- the join is
// what makes the free safe, and it is the same edge that makes the counts
// non-atomic.
void chan_free(void* handle) {
    PrismioChan* c = (PrismioChan*)handle;
    if (!c) return;
    PRISMIO_MUTEX_DESTROY(&c->lock);
    PRISMIO_COND_DESTROY(&c->not_empty);
    PRISMIO_COND_DESTROY(&c->not_full);
    tmp_free(c->ring);
    tmp_free(c);
}

// std.term's `colorEnabled`: whether text written to descriptor `fd` (1 or 2)
// should carry ANSI styling. No, when NO_COLOR is set to anything
// (no-color.org), when TERM is `dumb`, and when the descriptor is not a
// terminal -- a pipe or a file would keep the escape bytes as text.
//
// FORCE_COLOR / CLICOLOR_FORCE (not "0") answer yes for a pipe, as they do for
// the compiler's own diagnostics: an IDE run console is a pipe that renders
// ANSI, and it sets one of them. NO_COLOR still wins.
//
// On Windows a console is a terminal but may not interpret the sequences:
// conhost does so only once ENABLE_VIRTUAL_TERMINAL_PROCESSING is on. Asking is
// the moment to turn it on, so a program that checks before styling gets colour
// in a legacy console too, and one where the mode cannot be set gets a no.
#if defined(_WIN32) && !defined(ENABLE_VIRTUAL_TERMINAL_PROCESSING)
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

// Whether `fd` is a terminal, with nothing else asked: the compiler's progress line is rewritten
// in place, which a log that merely renders ANSI (FORCE_COLOR) must not receive.
int prismio_rt_is_terminal(int fd) {
#ifdef _WIN32
    return _isatty(fd) ? 1 : 0;
#else
    return isatty(fd) ? 1 : 0;
#endif
}

int prismio_rt_color_supported(int fd) {
    const char* no_color = getenv("NO_COLOR");
    if (no_color && no_color[0]) return 0;
    const char* force = getenv("FORCE_COLOR");
    if (!(force && force[0])) force = getenv("CLICOLOR_FORCE");
    if (force && force[0] && !(force[0] == '0' && force[1] == '\0')) return 1;
    const char* term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return 0;
#ifdef _WIN32
    if (!_isatty(fd)) return 0;
    HANDLE handle = GetStdHandle(fd == 2 ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (handle == INVALID_HANDLE_VALUE || !GetConsoleMode(handle, &mode)) return 0;
    if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) return 1;
    return SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) ? 1 : 0;
#else
    return isatty(fd) ? 1 : 0;
#endif
}

// The seed's three answers
//
// The committed seed (bootstrap/seed.ll) carries no triple, so it can be compiled on any
// host, and three things libc spells per platform cannot be written into it:
// errno's accessor (`__error`, `__errno_location`, `_errno`), the console write
// (`write`, `_write`, with different word sizes) and EAGAIN (35 on Darwin, 11
// elsewhere). A compiler emitting the seed (PRISMIO_SEED_IR, set by
// tools/refresh_seed.py) calls these instead; see errno_location_symbol in
// llvm-api-backend.c. Nothing else calls them, and a program's own build names
// libc directly, so they cost an ordinary program nothing.
#include <errno.h>

int* rt_seed_errno_location(void) { return &errno; }

int rt_seed_errno_again(void) { return EAGAIN; }

int rt_seed_console_write(int fd, const char* bytes, int count) {
#ifdef _WIN32
    return _write(fd, bytes, (unsigned int)count);
#else
    return (int)write(fd, bytes, (size_t)count);
#endif
}

// ---------------------------------------------------------------------------
// std.fs File: a descriptor, bytes in and out of it, and why the last call failed.
//
// The open flags are this file's own numbers, because O_CREAT and the rest
// differ between systems; std/fs.psm spells the same ones.
// ---------------------------------------------------------------------------

#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#endif

#define PRISMIO_FILE_READ 1
#define PRISMIO_FILE_WRITE 2
#define PRISMIO_FILE_APPEND 4
#define PRISMIO_FILE_CREATE 8
#define PRISMIO_FILE_TRUNCATE 16
#define PRISMIO_FILE_EXCLUSIVE 32

int file_open(const char* path, int mode, int permissions) {
    if (!path) return -1;
    int flags = (mode & PRISMIO_FILE_WRITE)
        ? ((mode & PRISMIO_FILE_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (mode & PRISMIO_FILE_APPEND) flags |= O_APPEND;
    if (mode & PRISMIO_FILE_CREATE) flags |= O_CREAT;
    if (mode & PRISMIO_FILE_TRUNCATE) flags |= O_TRUNC;
    if (mode & PRISMIO_FILE_EXCLUSIVE) flags |= O_EXCL;
#ifdef _WIN32
    return _open(path, flags | _O_BINARY, permissions & (_S_IREAD | _S_IWRITE));
#else
    int fd;
    do {
        fd = open(path, flags, (mode_t)permissions);
    } while (fd < 0 && errno == EINTR);
    return fd;
#endif
}

// One read: what has arrived, up to `count`. 0 is the end of the input.
int file_read(int fd, void* address, int count) {
    if (count < 0) return -1;
#ifdef _WIN32
    return _read(fd, address, (unsigned)count);
#else
    ssize_t n;
    do {
        n = read(fd, address, (size_t)count);
    } while (n < 0 && errno == EINTR);
    return (int)n;
#endif
}

// Every byte or a failure, so a caller never has to write its own retry loop.
int file_write_all(int fd, const void* address, int count) {
    const char* bytes = (const char*)address;
    int written = 0;
    while (written < count) {
#ifdef _WIN32
        int n = _write(fd, bytes + written, (unsigned)(count - written));
#else
        ssize_t n = write(fd, bytes + written, (size_t)(count - written));
        if (n < 0 && errno == EINTR) continue;
#endif
        if (n <= 0) return -1;
        written += (int)n;
    }
    return written;
}

long long file_seek(int fd, long long offset, int origin) {
    int whence = origin == 1 ? SEEK_CUR : (origin == 2 ? SEEK_END : SEEK_SET);
#ifdef _WIN32
    return _lseeki64(fd, offset, whence);
#else
    return (long long)lseek(fd, (off_t)offset, whence);
#endif
}

int file_close(int fd) {
#ifdef _WIN32
    return _close(fd);
#else
    return close(fd);
#endif
}

int file_sync(int fd) {
#ifdef _WIN32
    return _commit(fd);
#else
    return fsync(fd);
#endif
}

int file_last_error(void) {
    return errno;
}

char* file_error_text(int code) {
    return proc_copy_runtime_text(strerror(code));
}

int proc_cpu_count(void) {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    int n = (int)info.dwNumberOfProcessors;
#else
    int n = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    return n < 1 ? 1 : n;
}

/* Coroutine tasks (docs/ASYNC_SUSPEND_PLAN.md, stage 1). One worker thread runs the tasks of every `scope(runtime)`. The compiler turns a
 * function that can suspend into an LLVM coroutine (runtime/llvm-api-backend.c);
 * the frame is opaque here and is resumed and destroyed through the two functions
 * the compiler emits, passed in with each call. Stage 1: one worker, POSIX only. */
#ifndef _WIN32
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <time.h>

typedef void (*PrismioCoroFn)(void *);
/* `spawned` is the opening thread's alone. `left` is that count, once the scope ends, less the
 * tasks that finished; it is negative until then. */
/* A scope's spawns: one writer (the thread that opened it), and the threads of its Runtime
 * reading under `aio_lock`. A frame is there once `end` says so, and the writer takes no lock. */
#define AIO_SPAWNS 509
typedef struct AioSpawns { struct AioSpawns *_Atomic next; atomic_uint end; void *at[AIO_SPAWNS]; } AioSpawns;
typedef struct PrismioAioScope {
    long long spawned;
    AioSpawns *tail;
    unsigned filled;
    /* Also its own, and on its line: a spawn reads them, and the worker writes the other.
     * The scope opened around this one, what names this one when it can be cancelled, and
     * the handle the next spawn was asked for. */
    int want;
    struct PrismioAioScope *outer;
    struct AioRecord *record;
    long long last;
    struct AioGroup *group;             /* the threads that run its tasks */
    int runtime;
    _Alignas(128) atomic_llong left;    /* from here on the workers' */
    AioSpawns *head;
    unsigned begin;
    struct PrismioAioScope *next;       /* under aio_lock */
} PrismioAioScope;
/* Frames in order, a block at a time; a block that has been read is used again. */
#define AIO_CHUNK 509
/* `begin` and `end` are kept apart so that no one load takes both: a pop reads them just after
 * a push wrote one and a pop the other, and two stores do not forward into one load. */
typedef struct AioChunk { struct AioChunk *next; size_t begin, apart, end; void *at[AIO_CHUNK]; } AioChunk;
typedef struct { AioChunk *head, *tail; } AioQueue;
/* Timers of one length are due in the order they were set, so they need no heap. */
#define AIO_LANES 16
#define AIO_LANE_CHUNK 255
typedef struct { long long deadline; void *frame; } PrismioAioTimer;
typedef struct AioLaneChunk { struct AioLaneChunk *next; unsigned begin, end; PrismioAioTimer at[AIO_LANE_CHUNK]; } AioLaneChunk;
typedef struct { long long millis; AioLaneChunk *head, *tail; } AioLane;

/* A Runtime has `threads` workers, each a scheduler of its own: ready queue, timers and
 * poller. **A task leaves the thread it parked on only when a channel wakes it**, so a switch
 * between ready tasks takes no lock. What crosses threads is each scope's blocks of spawns and
 * its count, the spawns a worker has claimed and not started and the one woken task it holds,
 * either of which an idle one takes, and the lists that wake a worker. */
#define AIO_ASLEEP 1            /* the worker waits on its `work` */
#define AIO_ASLEEP_IN_POLLER 2  /* or in its poller, for a socket too */
#define AIO_CHECK_EVERY 61 /* resumes between looks at the spawns and the clock */
#define AIO_FRESH 64       /* spawns claimed at once, where there are several workers */
#define AIO_THREADS 1024

#ifndef __wasi__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#include <sys/eventfd.h>
#endif
#endif

/* A worker's record of a descriptor. It is registered once for each direction and hears of
 * changes only (edge-triggered, as mio and Tokio register), so what arrives with nobody
 * waiting is remembered in `ready`. Bits: 1 for reading, 2 for writing. */
typedef struct {
    void *frame[2];
    int at[2];             /* one past the wait's place in the deadline heap, 0 with none */
    unsigned char registered, ready;
    unsigned char ended;   /* the peer closed or the socket failed: a read has something */
    unsigned char drained; /* the last read took all there was */
} AioFd;
typedef struct { long long deadline; int key; } AioDue; /* key: descriptor * 2 + writing */

struct AioRecord;
typedef struct { struct AioRecord *record; long long deadline; } AioArm;
typedef struct AioGroup AioGroup;

typedef struct AioWorker {
    /* The worker's alone, up to `group`. */
    AioQueue ready;
    AioChunk *spare;                /* blocks of the queue not in use */
    AioLane lanes[AIO_LANES];
    unsigned lanes_used;
    AioLaneChunk *lane_spare;
    PrismioAioTimer *timers;
    size_t timer_count, timer_cap;
    /* The task that reached its end during a resume. One resume ends at most one, since only
     * a spawned task has a scope to tell. */
    void *done_frame;
    PrismioAioScope *done_scope;
    struct AioRecord *current;      /* the running task's record, NULL for one with none */
    unsigned cancels_seen;
    AioFd *fds;
    size_t fd_cap;
    AioDue *due;
    size_t due_count, due_cap;
    int io_waiting;
    int poller;
#ifndef __wasi__
#ifdef __APPLE__
    /* Registrations go in with the next wait, so that making one costs no call of its own. */
    struct kevent changes[64];
    int change_count;
#else
    int signal_fd;
#endif
#endif
    /* Set before the thread starts. */
    AioGroup *group;
    struct AioWorker *next;         /* every worker there is */
    unsigned long long bit;         /* its place in a descriptor's `owners` */
    pthread_cond_t work;
    /* Written by others, the lists under `aio_lock`. */
    _Alignas(128) atomic_int asleep; /* set by the worker, cleared by who wakes it */
    atomic_int requests, closed_any;
    /* Parked tasks another thread let go on, newest first, through their own nodes. */
    _Alignas(128) _Atomic(struct AioParked *) woken;
    AioArm *arms;                   /* scope limits it has yet to set */
    size_t arm_count, arm_cap;
    int *closed;                    /* descriptors another thread closed */
    size_t closed_count, closed_cap;
    /* A woken task this thread holds, to run next or to lose to an idle one: an `AioParked`,
     * with bit 0 set when a peer may take it at once. Only its thread fills it. */
    _Alignas(128) _Atomic(uintptr_t) held;
    atomic_uint steps;              /* tasks resumed, which a peer watches */
    struct AioParked *parking;      /* parked by the task that is running */
    unsigned char follows;          /* the hint of the channel operation that is running */
    unsigned char watches;          /* it is the group's watcher */
    unsigned quiet;                 /* naps it has taken that found nothing held */
    /* Spawns claimed and not started, under `fresh_lock`: its own, and an idle peer's. */
    _Alignas(128) atomic_int fresh_lock;
    atomic_uint fresh_count;
    unsigned fresh_begin;
    void *fresh[AIO_FRESH];
} AioWorker;

/* The workers of one Runtime. It is a Runtime's only while that has a scope open, and then
 * the next one's of the same size, so a program that makes many makes no more threads. */
struct AioGroup {
    int threads;
    AioWorker **workers;
    PrismioAioScope *scopes;        /* the open ones, under aio_lock */
    AioGroup *idle_next;
    atomic_int spawns;              /* set by a spawn, cleared by who looks */
    _Alignas(128) atomic_int watching;  /* set while one idle worker naps over what peers hold */
    _Alignas(128) atomic_int sleepers;
};
typedef struct { int threads, open; AioGroup *group; } AioRuntime;

/* What a spawn reads and what the workers write are on different cache lines. */
static _Alignas(128) pthread_mutex_t aio_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t aio_finished = PTHREAD_COND_INITIALIZER;
static PrismioCoroFn aio_resume, aio_destroy;
static AioWorker *aio_workers;          /* these four under aio_lock */
static unsigned aio_worker_count;
static AioGroup *aio_idle_groups;
static AioRuntime *aio_runtimes;
static size_t aio_runtime_count, aio_runtime_cap;

/* Set while plain code drives a suspending function to completion on its own thread. */
/* `descriptor` is -1 when the wait is for the deadline alone. */
typedef struct { void *frame; long long deadline; int descriptor, writing; } PrismioAioSync;
static _Thread_local PrismioAioSync *aio_sync;
static _Thread_local AioWorker *aio_me; /* NULL on a thread that is no worker */
static atomic_int aio_syncs;            /* threads with `aio_sync` set */

static void *aio_grow(void *block, size_t *cap, size_t item);
static void *aio_block(size_t size);
static void aio_fire(AioWorker *w, void *item);
static void aio_wake_locked(AioWorker *w);

/* ---- Cancellation ------------------------------------------------------------ */

/* What a handle names: a task that was given one, or a scope that can be cancelled and
 * every task spawned in it. A task with neither has no record and is never cancelled.
 *
 * A wait holds the task's record, tagged in bit 0, where it would hold the frame, so that
 * resuming it says which task runs. A handle is an index and a generation: it owns nothing,
 * and one that outlives its task names nobody. */
enum { AIO_WAIT_NONE, AIO_WAIT_TIMER, AIO_WAIT_FD, AIO_WAIT_CHAN };
typedef struct AioRecord {
    struct AioRecord *parent;   /* a task's scope */
    struct AioRecord *free_next;
    void *frame;                /* where the task goes on */
    atomic_int cancelled;
    unsigned generation, index;
    int refs;                   /* its owner and each timer that names it; under aio_lock */
    int live, is_scope;
    _Atomic(AioWorker *) worker; /* where the task started, NULL until it has */
    /* That worker's: where its wait is. */
    int wait, descriptor, writing;
    PrismioChan *channel;
    AioParked *parked;
} AioRecord;
static AioRecord **aio_records;             /* under aio_lock, as are the three below */
static size_t aio_record_count, aio_record_cap;
static AioRecord *aio_record_free;
static atomic_uint aio_cancel_epoch;        /* bumped by every cancel */
static atomic_int aio_recorded;             /* set once any record has been made */
static _Thread_local PrismioAioScope *aio_innermost;

static int aio_is_cancelled(const AioRecord *r) {
    return atomic_load_explicit(&r->cancelled, memory_order_acquire) ||
           (r->parent && atomic_load_explicit(&r->parent->cancelled, memory_order_acquire));
}

/* What a wait by the running task is to hold. */
static inline void *aio_mark(AioWorker *w, void *frame) {
    if (__builtin_expect(!w->current, 1)) return frame;
    w->current->frame = frame;
    return (void *)((uintptr_t)w->current | 1);
}

static AioRecord *aio_record_new(int is_scope, AioRecord *parent) {
    pthread_mutex_lock(&aio_lock);
    AioRecord *r = aio_record_free;
    if (r) aio_record_free = r->free_next;
    else {
        if (aio_record_count == aio_record_cap)
            aio_records = aio_grow(aio_records, &aio_record_cap, sizeof(*aio_records));
        r = aio_block(sizeof(*r));
        r->generation = 1;
        r->index = (unsigned)aio_record_count;
        aio_records[aio_record_count++] = r;
    }
    r->parent = parent;
    r->frame = NULL;
    atomic_init(&r->cancelled, 0);
    r->refs = 1;
    r->live = 1;
    r->is_scope = is_scope;
    r->wait = AIO_WAIT_NONE;
    atomic_store_explicit(&r->worker, NULL, memory_order_relaxed);
    atomic_store_explicit(&aio_recorded, 1, memory_order_relaxed);
    pthread_mutex_unlock(&aio_lock);
    return r;
}

static long long aio_record_id(const AioRecord *r) {
    return (long long)(((unsigned long long)r->generation << 32) | (r->index + 1u));
}

/* Under aio_lock. */
static void aio_record_drop(AioRecord *r) {
    if (--r->refs) return;
    r->free_next = aio_record_free;
    aio_record_free = r;
}

/* The task or scope has ended: its handles name nobody from here on. */
static void aio_record_end(AioRecord *r) {
    pthread_mutex_lock(&aio_lock);
    r->live = 0;
    r->generation++;
    aio_record_drop(r);
    pthread_mutex_unlock(&aio_lock);
}

/* A scope opened by code a task called would wait for tasks on the thread that has
 * to run them. */
static void aio_refuse_on_worker(void) {
    if (!aio_me) return;
    fputs("runtime error: `scope(runtime)` cannot be opened from inside a task yet\n", stderr);
    exit(1);
}

static long long aio_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void aio_nanosleep(long long nanos) {
    if (nanos <= 0) return;
    struct timespec ts = { (time_t)(nanos / 1000000000LL), (long)(nanos % 1000000000LL) };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static void *aio_grow(void *block, size_t *cap, size_t item) {
    size_t next = *cap ? *cap * 2 : 64;
    void *grown = tmp_realloc(block, next * item);
    if (!grown) { fputs("runtime error: out of memory for tasks\n", stderr); exit(1); }
    *cap = next;
    return grown;
}

static void *aio_block(size_t size) {
    void *made = malloc(size);
    if (!made) { fputs("runtime error: out of memory for tasks\n", stderr); exit(1); }
    return made;
}

/* A new last block, from `spare` when it has one. */
static __attribute__((noinline)) AioChunk *aio_extend(AioQueue *q, AioChunk **spare) {
    AioChunk *made = *spare;
    if (made) *spare = made->next;
    else made = aio_block(sizeof(*made));
    made->next = NULL;
    made->begin = made->end = 0;
    if (q->tail) q->tail->next = made;
    else q->head = made;
    q->tail = made;
    return made;
}

/* Puts a frame at the end of a queue. */
static inline void aio_put(AioQueue *q, AioChunk **spare, void *frame) {
    AioChunk *last = q->tail;
    if (__builtin_expect(!last || last->end == AIO_CHUNK, 0)) last = aio_extend(q, spare);
    last->at[last->end++] = frame;
}

/* A block that has been read. A few are kept; the rest go back, so that a burst does not
 * hold its memory. */
static void aio_drained(AioWorker *w, AioChunk *old) {
    unsigned kept = w->spare ? w->spare->begin : 0;
    if (kept >= 8) { tmp_free(old); return; }
    old->begin = kept + 1;
    old->next = w->spare;
    w->spare = old;
}

static inline void *aio_take(AioWorker *w) {
    AioQueue *q = &w->ready;
    AioChunk *first = q->head;
    if (__builtin_expect(!first || first->begin == first->end, 0)) return NULL;
    void *frame = first->at[first->begin++];
    if (__builtin_expect(first->begin == first->end, 0)) {
        if (first->next) {
            q->head = first->next;
            aio_drained(w, first);
        } else if (first->end == AIO_CHUNK) {
            q->head = q->tail = NULL;
            aio_drained(w, first);
        }
    }
    return frame;
}

static inline int aio_none(const AioQueue *q) {
    return !q->head || q->head->begin == q->head->end;
}

static void aio_push_ready(AioWorker *w, void *frame) { aio_put(&w->ready, &w->spare, frame); }

/* A binary min-heap on the deadline. */
static void aio_push_timer(AioWorker *w, long long deadline, void *frame) {
    if (w->timer_count == w->timer_cap)
        w->timers = aio_grow(w->timers, &w->timer_cap, sizeof(*w->timers));
    size_t i = w->timer_count++;
    while (i > 0 && w->timers[(i - 1) / 2].deadline > deadline) {
        w->timers[i] = w->timers[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    w->timers[i] = (PrismioAioTimer){ deadline, frame };
}

static void *aio_pop_timer(AioWorker *w) {
    void *frame = w->timers[0].frame;
    PrismioAioTimer last = w->timers[--w->timer_count];
    size_t i = 0;
    for (;;) {
        size_t child = 2 * i + 1;
        if (child >= w->timer_count) break;
        if (child + 1 < w->timer_count && w->timers[child + 1].deadline < w->timers[child].deadline)
            child++;
        if (last.deadline <= w->timers[child].deadline) break;
        w->timers[i] = w->timers[child];
        i = child;
    }
    if (w->timer_count) w->timers[i] = last;
    return frame;
}

/* Whether a timer of this length found a lane of its own. */
static int aio_push_lane(AioWorker *w, long long millis, long long deadline, void *frame) {
    AioLane *lane = NULL;
    for (unsigned i = 0; i < w->lanes_used; i++)
        if (w->lanes[i].millis == millis) { lane = &w->lanes[i]; break; }
    if (!lane) {
        for (unsigned i = 0; i < w->lanes_used; i++)
            if (!w->lanes[i].head) { lane = &w->lanes[i]; break; }
        if (!lane) {
            if (w->lanes_used == AIO_LANES) return 0;
            lane = &w->lanes[w->lanes_used++];
        }
        lane->millis = millis;
    }
    AioLaneChunk *last = lane->tail;
    if (!last || last->end == AIO_LANE_CHUNK) {
        AioLaneChunk *made = w->lane_spare;
        if (made) w->lane_spare = NULL;
        else made = aio_block(sizeof(*made));
        made->next = NULL;
        made->begin = made->end = 0;
        if (last) last->next = made;
        else lane->head = made;
        lane->tail = last = made;
    }
    last->at[last->end++] = (PrismioAioTimer){ deadline, frame };
    return 1;
}

/* Which timer is next: its lane, or AIO_LANES for the heap; -1 with none set. */
static int aio_next_timer(AioWorker *w, long long *deadline) {
    int best = -1;
    if (w->timer_count) { best = AIO_LANES; *deadline = w->timers[0].deadline; }
    for (unsigned i = 0; i < w->lanes_used; i++) {
        AioLaneChunk *c = w->lanes[i].head;
        if (c && (best < 0 || c->at[c->begin].deadline < *deadline)) {
            best = (int)i;
            *deadline = c->at[c->begin].deadline;
        }
    }
    return best;
}

static void *aio_take_timer(AioWorker *w, int from) {
    if (from == AIO_LANES) return aio_pop_timer(w);
    AioLane *lane = &w->lanes[from];
    AioLaneChunk *c = lane->head;
    void *frame = c->at[c->begin++].frame;
    if (c->begin == c->end) {
        lane->head = c->next;
        if (!c->next) lane->tail = NULL;
        if (w->lane_spare) tmp_free(c);
        else w->lane_spare = c;
    }
    return frame;
}

/* ---- Sockets, and waiting for one -------------------------------------------- */

/* What `std.net` reads: a descriptor or a count, or one of these. */
#define AIO_NET_WOULD_BLOCK (-1)
#define AIO_NET_TIMED_OUT (-2)
#define AIO_NET_REFUSED (-3)
#define AIO_NET_RESET (-4)
#define AIO_NET_IN_USE (-5)
#define AIO_NET_BAD_ADDRESS (-6)
#define AIO_NET_DENIED (-7)
#define AIO_NET_UNSUPPORTED (-8)
#define AIO_NET_TOO_MANY (-9)
#define AIO_NET_OTHER (-1000) /* less the system's own number */

#define AIO_BUDGET 128 /* operations that did not wait before a task gives the thread away */

static _Thread_local int aio_budget;

int prismio_aio_should_yield(void) {
    if (++aio_budget < AIO_BUDGET) return 0;
    aio_budget = 0;
    return 1;
}

#ifndef __wasi__

/* How many times each number has been closed, so that a wait can tell that the socket it
 * was for is gone and the number may be somebody else's. Pages of 1024, made on demand. */
#define AIO_STAMP_PAGES 1024
typedef struct { atomic_uint stamp; atomic_ullong owners; } AioSeen; /* owners: workers */
static _Atomic(AioSeen *) aio_seen[AIO_STAMP_PAGES];

static AioSeen *aio_seen_at(int descriptor) {
    if (descriptor < 0 || descriptor >= AIO_STAMP_PAGES * 1024) return NULL;
    _Atomic(AioSeen *) *held = &aio_seen[descriptor / 1024];
    AioSeen *page = atomic_load_explicit(held, memory_order_acquire);
    if (!page) {
        AioSeen *made = calloc(1024, sizeof(*made));
        if (!made) return NULL;
        if (atomic_compare_exchange_strong(held, &page, made)) page = made;
        else tmp_free(made);
    }
    return &page[descriptor % 1024];
}

int prismio_net_stamp(int descriptor) {
    AioSeen *seen = aio_seen_at(descriptor);
    return seen ? (int)atomic_load_explicit(&seen->stamp, memory_order_acquire) : 0;
}


static void aio_due_set(AioWorker *w, size_t i, AioDue due) {
    w->due[i] = due;
    w->fds[due.key >> 1].at[due.key & 1] = (int)i + 1;
}

/* A binary min-heap on the deadline whose entries know where they are, so that a wait that
 * ends early leaves nothing behind. */
static void aio_due_place(AioWorker *w, size_t i, AioDue due) {
    while (i && w->due[(i - 1) / 2].deadline > due.deadline) {
        aio_due_set(w, i, w->due[(i - 1) / 2]);
        i = (i - 1) / 2;
    }
    for (;;) {
        size_t child = i * 2 + 1;
        if (child >= w->due_count) break;
        if (child + 1 < w->due_count && w->due[child + 1].deadline < w->due[child].deadline)
            child++;
        if (due.deadline <= w->due[child].deadline) break;
        aio_due_set(w, i, w->due[child]);
        i = child;
    }
    aio_due_set(w, i, due);
}

static void aio_due_remove(AioWorker *w, size_t i) {
    w->fds[w->due[i].key >> 1].at[w->due[i].key & 1] = 0;
    AioDue last = w->due[--w->due_count];
    if (i < w->due_count) aio_due_place(w, i, last);
}

static void aio_wake_io(AioWorker *w, int descriptor, int writing) {
    if ((size_t)descriptor >= w->fd_cap) return;
    AioFd *slot = &w->fds[descriptor];
    void *frame = slot->frame[writing];
    if (!frame) return;
    slot->frame[writing] = NULL;
    if (slot->at[writing]) aio_due_remove(w, (size_t)slot->at[writing] - 1);
    w->io_waiting--;
    aio_push_ready(w, frame);
}

/* Whoever waits on a closed number goes on, and the record is cleared for its next owner. */
static void aio_drop_record(AioWorker *w, int descriptor) {
    if ((size_t)descriptor >= w->fd_cap) return;
    aio_wake_io(w, descriptor, 0);
    aio_wake_io(w, descriptor, 1);
    memset(&w->fds[descriptor], 0, sizeof(AioFd));
}

/* Under aio_lock, on the worker: the numbers other threads closed. */
static void aio_drop_closed(AioWorker *w) {
    for (size_t i = 0; i < w->closed_count; i++) aio_drop_record(w, w->closed[i]);
    w->closed_count = 0;
    atomic_store_explicit(&w->closed_any, 0, memory_order_relaxed);
}

static void aio_forget_closed(AioWorker *w) {
    if (__builtin_expect(!atomic_load_explicit(&w->closed_any, memory_order_acquire), 1)) return;
    pthread_mutex_lock(&aio_lock);
    aio_drop_closed(w);
    pthread_mutex_unlock(&aio_lock);
}

/* What the poller says of a descriptor: whoever waits goes on, or the next to wait will. */
static void aio_event(AioWorker *w, int descriptor, int writing, int ended) {
    if ((size_t)descriptor >= w->fd_cap) return;
    AioFd *slot = &w->fds[descriptor];
    if (ended && !writing) slot->ended = 1;
    if (slot->frame[writing]) aio_wake_io(w, descriptor, writing);
    else slot->ready |= (unsigned char)(1 << writing);
}

/* Made with the worker, so that another thread can end its wait. */
static void aio_poller_open(AioWorker *w) {
    int ok;
#ifdef __APPLE__
    w->poller = kqueue();
    struct kevent ev;
    EV_SET(&ev, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    ok = w->poller >= 0 && kevent(w->poller, &ev, 1, NULL, 0, NULL) == 0;
#else
    w->poller = epoll_create1(EPOLL_CLOEXEC);
    w->signal_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = -1 };
    ok = w->poller >= 0 && w->signal_fd >= 0 &&
         epoll_ctl(w->poller, EPOLL_CTL_ADD, w->signal_fd, &ev) == 0;
#endif
    if (!ok) { fputs("runtime error: cannot wait on sockets\n", stderr); exit(1); }
}

/* Ends a wait in the poller, from another thread. */
static void aio_poller_signal(AioWorker *w) {
#ifdef __APPLE__
    struct kevent ev;
    EV_SET(&ev, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    (void)kevent(w->poller, &ev, 1, NULL, 0, NULL);
#else
    uint64_t one = 1;
    ssize_t wrote = write(w->signal_fd, &one, sizeof(one));
    (void)wrote;
#endif
}

static void aio_poll(AioWorker *w, long long nanos);

/* Asks to hear of one direction of `descriptor`, from now until it is closed. */
static void aio_register(AioWorker *w, int descriptor, int writing) {
    AioFd *slot = &w->fds[descriptor];
    slot->registered |= (unsigned char)(1 << writing);
    AioSeen *seen = aio_seen_at(descriptor);
    if (seen) atomic_fetch_or_explicit(&seen->owners, w->bit, memory_order_relaxed);
#ifdef __APPLE__
    if (w->change_count == 64) aio_poll(w, 0);
    EV_SET(&w->changes[w->change_count++], (uintptr_t)descriptor,
           writing ? EVFILT_WRITE : EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
#else
    struct epoll_event ev = { .events = EPOLLET, .data.fd = descriptor };
    if (slot->registered & 1) ev.events |= EPOLLIN | EPOLLRDHUP;
    if (slot->registered & 2) ev.events |= EPOLLOUT;
    if (epoll_ctl(w->poller, EPOLL_CTL_MOD, descriptor, &ev) != 0 &&
        epoll_ctl(w->poller, EPOLL_CTL_ADD, descriptor, &ev) != 0)
        aio_event(w, descriptor, writing, 1); /* the operation will say what is wrong */
#endif
}

/* Wakes the waiters whose descriptor is ready or whose time is up, waiting at most `nanos`
 * for one; negative waits for as long as it takes. A wake that was not owed only makes the
 * task try again. */
static void aio_poll(AioWorker *w, long long nanos) {
#ifdef __APPLE__
    struct kevent events[64];
    struct timespec ts = { (time_t)(nanos / 1000000000LL), (long)(nanos % 1000000000LL) };
    int changes = w->change_count;
    w->change_count = 0;
    int n = kevent(w->poller, w->changes, changes, events, 64, nanos < 0 ? NULL : &ts);
    for (int i = 0; i < n; i++)
        if (events[i].filter != EVFILT_USER)
            aio_event(w, (int)events[i].ident, events[i].filter == EVFILT_WRITE,
                      (events[i].flags & (EV_EOF | EV_ERROR)) != 0);
#else
    struct epoll_event events[64];
    long long millis = nanos < 0 ? -1 : (nanos + 999999) / 1000000;
    int n = epoll_wait(w->poller, events, 64, millis > INT_MAX ? INT_MAX : (int)millis);
    for (int i = 0; i < n; i++) {
        int descriptor = events[i].data.fd;
        if (descriptor < 0) {
            uint64_t drained;
            ssize_t got = read(w->signal_fd, &drained, sizeof(drained));
            (void)got;
            continue;
        }
        uint32_t got = events[i].events;
        int ended = (got & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0;
        if ((got & EPOLLIN) || ended) aio_event(w, descriptor, 0, ended);
        if (got & (EPOLLOUT | EPOLLHUP | EPOLLERR)) aio_event(w, descriptor, 1, ended);
    }
#endif
    if (w->due_count) {
        long long now = aio_now();
        while (w->due_count && w->due[0].deadline <= now)
            aio_wake_io(w, w->due[0].key >> 1, w->due[0].key & 1);
    }
}

/* Blocks this thread until `descriptor` is ready or `deadline` (negative: none) passes. */
static void aio_poll_one(int descriptor, int writing, long long deadline) {
    struct pollfd waited = { descriptor, writing ? POLLOUT : POLLIN, 0 };
    for (;;) {
        int millis = -1;
        if (deadline >= 0) {
            long long left = deadline - aio_now();
            millis = left > 0 ? (int)((left + 999999) / 1000000) : 0;
        }
        if (poll(&waited, 1, millis) >= 0 || errno != EINTR) return;
    }
}

/* `readiness` in plain code. */
void prismio_aio_ready(int descriptor, int writing, long long millis) {
    aio_poll_one(descriptor, writing, millis < 0 ? -1 : aio_now() + millis * 1000000LL);
}

/* `readiness` in a coroutine: the frame suspends right after this call. */
void prismio_aio_suspend_ready(void *frame, int descriptor, int writing, long long millis) {
    long long deadline = millis < 0 ? -1 : aio_now() + millis * 1000000LL;
    AioWorker *w = aio_me;
    if (!w) {
        PrismioAioSync *sync = aio_sync;
        if (sync) {
            sync->frame = frame;
            sync->deadline = deadline;
            sync->descriptor = descriptor;
            sync->writing = writing;
        }
        return;
    }
    writing = writing != 0;
    aio_forget_closed(w);
    if (w->current && aio_is_cancelled(w->current)) {
        aio_push_ready(w, aio_mark(w, frame));
        return;
    }
    /* A second waiter for one direction takes its turn in the queue instead. */
    if (descriptor < 0 || ((size_t)descriptor < w->fd_cap && w->fds[descriptor].frame[writing])) {
        aio_push_ready(w, aio_mark(w, frame));
        return;
    }
    while ((size_t)descriptor >= w->fd_cap) {
        size_t had = w->fd_cap;
        w->fds = aio_grow(w->fds, &w->fd_cap, sizeof(*w->fds));
        memset(w->fds + had, 0, (w->fd_cap - had) * sizeof(*w->fds));
    }
    AioFd *slot = &w->fds[descriptor];
    if (slot->ready & (1 << writing)) { /* it changed since the operation was tried */
        slot->ready &= (unsigned char)~(1 << writing);
        aio_push_ready(w, aio_mark(w, frame));
        return;
    }
    slot->frame[writing] = aio_mark(w, frame);
    if (w->current) {
        w->current->wait = AIO_WAIT_FD;
        w->current->descriptor = descriptor;
        w->current->writing = writing;
    }
    w->io_waiting++;
    if (deadline >= 0) {
        if (w->due_count == w->due_cap)
            w->due = aio_grow(w->due, &w->due_cap, sizeof(*w->due));
        w->due_count++;
        aio_due_place(w, w->due_count - 1, (AioDue){ deadline, descriptor * 2 + writing });
    }
    if (!(slot->registered & (1 << writing))) aio_register(w, descriptor, writing);
}

static int aio_net_error(int error) {
    switch (error) {
    case EAGAIN:
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
    case EINPROGRESS: return AIO_NET_WOULD_BLOCK;
    case ETIMEDOUT: return AIO_NET_TIMED_OUT;
    case ECONNREFUSED: return AIO_NET_REFUSED;
    case ECONNRESET:
    case EPIPE: return AIO_NET_RESET;
    case EADDRINUSE: return AIO_NET_IN_USE;
    case EADDRNOTAVAIL:
    case EAFNOSUPPORT: return AIO_NET_BAD_ADDRESS;
    case EACCES:
    case EPERM: return AIO_NET_DENIED;
    case EMFILE:
    case ENFILE: return AIO_NET_TOO_MANY;
    default: return AIO_NET_OTHER - error;
    }
}

/* Numeric addresses only: a name lookup blocks. */
static socklen_t aio_net_address(const char *host, int port, struct sockaddr_storage *out) {
    memset(out, 0, sizeof(*out));
    if (port < 0 || port > 65535) return 0;
    struct sockaddr_in *v4 = (struct sockaddr_in *)out;
    if (inet_pton(AF_INET, host, &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        v4->sin_port = htons((uint16_t)port);
        return sizeof(*v4);
    }
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)out;
    if (inet_pton(AF_INET6, host, &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons((uint16_t)port);
        return sizeof(*v6);
    }
    return 0;
}

/* A socket that does not block and is closed across `exec`, made as mio makes one. */
static int aio_net_socket(int family) {
#ifdef __linux__
    return socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int made = socket(family, SOCK_STREAM, 0);
    if (made < 0) return made;
    int one = 1;
    if (fcntl(made, F_SETFL, O_NONBLOCK) != 0 || fcntl(made, F_SETFD, FD_CLOEXEC) != 0 ||
        setsockopt(made, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0) {
        int failed = errno;
        close(made);
        errno = failed;
        return -1;
    }
    return made;
#endif
}

static int aio_net_fail(int descriptor) {
    int failed = aio_net_error(errno);
    close(descriptor);
    return failed;
}

int prismio_net_listen(const char *host, int port, int backlog) {
    struct sockaddr_storage address;
    socklen_t size = aio_net_address(host, port, &address);
    if (!size) return AIO_NET_BAD_ADDRESS;
    int made = aio_net_socket(address.ss_family);
    if (made < 0) return aio_net_error(errno);
    int one = 1;
    (void)setsockopt(made, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(made, (struct sockaddr *)&address, size) != 0 ||
        listen(made, backlog) != 0)
        return aio_net_fail(made);
    return made;
}

int prismio_net_accept(int listener) {
    int made;
    do {
#ifdef __linux__
        made = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        made = accept(listener, NULL, NULL);
#endif
    } while (made < 0 && (errno == EINTR || errno == ECONNABORTED));
    if (made < 0) return aio_net_error(errno);
#ifndef __linux__
    /* The BSDs hand down the listener's O_NONBLOCK and SO_NOSIGPIPE. */
    if (fcntl(made, F_SETFD, FD_CLOEXEC) != 0) return aio_net_fail(made);
#endif
    return made;
}

/* Starts a connection; `prismio_net_connected` says how it went. */
int prismio_net_connect(const char *host, int port) {
    struct sockaddr_storage address;
    socklen_t size = aio_net_address(host, port, &address);
    if (!size) return AIO_NET_BAD_ADDRESS;
    int made = aio_net_socket(address.ss_family);
    if (made < 0) return aio_net_error(errno);
    if (connect(made, (struct sockaddr *)&address, size) != 0 && errno != EINPROGRESS &&
        errno != EINTR)
        return aio_net_fail(made);
    return made;
}

int prismio_net_connected(int descriptor) {
    struct pollfd waited = { descriptor, POLLOUT, 0 };
    if (poll(&waited, 1, 0) <= 0) return AIO_NET_WOULD_BLOCK;
    int error = 0;
    socklen_t size = sizeof(error);
    if (getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &error, &size) != 0) error = errno;
    return error ? aio_net_error(error) : 0;
}

int prismio_net_read(int descriptor, size_t address, int count) {
    AioFd *slot = NULL;
    AioWorker *w = aio_me;
    if (w) {
        aio_forget_closed(w);
        if ((size_t)descriptor < w->fd_cap && (w->fds[descriptor].registered & 1))
            slot = &w->fds[descriptor];
    }
    /* A short read leaves the socket empty, so the next one would only be told to wait:
     * wait at once, as Tokio does. Not once the peer has closed, which no event repeats. */
    if (slot && slot->drained) {
        slot->drained = 0;
        if (!(slot->ready & 1) && !slot->ended) return AIO_NET_WOULD_BLOCK;
        slot->ready &= (unsigned char)~1;
    }
    ssize_t got;
    do got = recv(descriptor, (void *)address, (size_t)count, 0);
    while (got < 0 && errno == EINTR);
    if (got < 0) return aio_net_error(errno);
    if (slot && got > 0 && got < count) slot->drained = 1;
    return (int)got;
}

int prismio_net_write(int descriptor, size_t address, int count) {
    ssize_t sent;
#ifdef MSG_NOSIGNAL
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0;
#endif
    do sent = send(descriptor, (const void *)address, (size_t)count, flags);
    while (sent < 0 && errno == EINTR);
    return sent < 0 ? aio_net_error(errno) : (int)sent;
}

void prismio_net_close(int descriptor) {
    if (descriptor < 0) return;
    AioSeen *seen = aio_seen_at(descriptor);
    unsigned long long owners = ~0ULL;
    if (seen) {
        atomic_fetch_add_explicit(&seen->stamp, 1, memory_order_release);
        owners = atomic_exchange_explicit(&seen->owners, 0, memory_order_acq_rel);
    }
    AioWorker *me = aio_me;
    if (me) {
        if ((size_t)descriptor < me->fd_cap) {
            /* A registration still to go in must not name the number's next owner. */
#ifdef __APPLE__
            if (me->change_count) aio_poll(me, 0);
#endif
            aio_drop_record(me, descriptor);
        }
        owners &= ~me->bit;
    }
    if (!owners) { close(descriptor); return; }
    /* Listed and closed under one lock, so that no worker can drop its record in between
     * and then register a number that is about to close. */
    pthread_mutex_lock(&aio_lock);
    for (AioWorker *w = aio_workers; w; w = w->next) {
        if (w == me || !(owners & w->bit)) continue;
        if (w->closed_count == w->closed_cap)
            w->closed = aio_grow(w->closed, &w->closed_cap, sizeof(*w->closed));
        w->closed[w->closed_count++] = descriptor;
        atomic_store_explicit(&w->closed_any, 1, memory_order_release);
        aio_wake_locked(w);
    }
    close(descriptor);
    pthread_mutex_unlock(&aio_lock);
}

int prismio_net_port(int descriptor) {
    struct sockaddr_storage address;
    socklen_t size = sizeof(address);
    if (getsockname(descriptor, (struct sockaddr *)&address, &size) != 0)
        return aio_net_error(errno);
    return ntohs(address.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&address)->sin6_port
                                               : ((struct sockaddr_in *)&address)->sin_port);
}

#else /* __wasi__: no sockets yet */

void prismio_aio_ready(int descriptor, int writing, long long millis) {
    (void)descriptor; (void)writing; (void)millis;
}
void prismio_aio_suspend_ready(void *frame, int descriptor, int writing, long long millis) {
    (void)descriptor; (void)writing; (void)millis;
    if (aio_me) aio_push_ready(aio_me, frame);
}
int prismio_net_listen(const char *host, int port, int backlog) {
    (void)host; (void)port; (void)backlog; return AIO_NET_UNSUPPORTED;
}
int prismio_net_accept(int listener) { (void)listener; return AIO_NET_UNSUPPORTED; }
int prismio_net_connect(const char *host, int port) {
    (void)host; (void)port; return AIO_NET_UNSUPPORTED;
}
int prismio_net_connected(int descriptor) { (void)descriptor; return AIO_NET_UNSUPPORTED; }
int prismio_net_read(int descriptor, size_t address, int count) {
    (void)descriptor; (void)address; (void)count; return AIO_NET_UNSUPPORTED;
}
int prismio_net_write(int descriptor, size_t address, int count) {
    (void)descriptor; (void)address; (void)count; return AIO_NET_UNSUPPORTED;
}
int prismio_net_stamp(int descriptor) { (void)descriptor; return 0; }
void prismio_net_close(int descriptor) { (void)descriptor; }
int prismio_net_port(int descriptor) { (void)descriptor; return AIO_NET_UNSUPPORTED; }

#endif

/* Under aio_lock: ends a worker's wait, if it is in one. */
static void aio_wake_locked(AioWorker *w) {
    int how = atomic_load(&w->asleep);
    if (!how) return;
    atomic_store(&w->asleep, 0);
    atomic_fetch_sub(&w->group->sleepers, 1);
#ifndef __wasi__
    if (how == AIO_ASLEEP_IN_POLLER) aio_poller_signal(w);
    else
#endif
        pthread_cond_signal(&w->work);
}

/* One sleeper of the group, for work any of them can do. */
static __attribute__((noinline)) void aio_wake_one(AioGroup *g) {
    pthread_mutex_lock(&aio_lock);
    for (int i = 0; i < g->threads; i++)
        if (atomic_load_explicit(&g->workers[i]->asleep, memory_order_relaxed)) {
            aio_wake_locked(g->workers[i]);
            break;
        }
    pthread_mutex_unlock(&aio_lock);
}

static inline void aio_fresh_lock(AioWorker *w) {
    for (int spins = 0; atomic_exchange_explicit(&w->fresh_lock, 1, memory_order_acquire); spins++) {
        if (spins < 64) chan_relax();
        else sched_yield();
    }
}

static inline void aio_fresh_unlock(AioWorker *w) {
    atomic_store_explicit(&w->fresh_lock, 0, memory_order_release);
}

/* A spawn `from` claimed and has not started, or NULL. */
static void *aio_fresh_take(AioWorker *from) {
    if (!atomic_load(&from->fresh_count)) return NULL;
    void *item = NULL;
    aio_fresh_lock(from);
    unsigned count = atomic_load_explicit(&from->fresh_count, memory_order_relaxed);
    if (count) {
        item = from->fresh[from->fresh_begin++];
        atomic_store(&from->fresh_count, count - 1);
    }
    aio_fresh_unlock(from);
    return item;
}

static void *aio_steal(AioWorker *w) {
    AioGroup *g = w->group;
    for (int i = 0; i < g->threads; i++) {
        if (g->workers[i] == w) continue;
        void *item = aio_fresh_take(g->workers[i]);
        if (!item) continue;
        /* More where that came from: the next sleeper comes for one too. */
        if (atomic_load(&g->workers[i]->fresh_count) && atomic_load(&g->sleepers)) aio_wake_one(g);
        return item;
    }
    return NULL;
}

/* How many of a scope's spawns are waiting to be claimed, in its first block. Under
 * aio_lock. */
static unsigned aio_spawns_waiting(PrismioAioScope *s) {
    unsigned end = atomic_load(&s->head->end);
    if (s->begin < end) return end - s->begin;
    return s->begin == AIO_SPAWNS && atomic_load(&s->head->next) ? 1 : 0;
}

/* Claims up to `most` of a scope's spawns into `into`. Under aio_lock. */
static unsigned aio_claim(PrismioAioScope *s, void **into, unsigned most) {
    unsigned n = 0;
    for (;;) {
        unsigned end = atomic_load_explicit(&s->head->end, memory_order_acquire);
        while (s->begin < end && n < most) into[n++] = s->head->at[s->begin++];
        if (s->begin < AIO_SPAWNS) break;
        AioSpawns *next = atomic_load_explicit(&s->head->next, memory_order_acquire);
        if (!next) break;
        tmp_free(s->head);
        s->head = next;
        s->begin = 0;
    }
    return n;
}

/* With one worker, some spawns of each scope go to its ready queue. With several, a worker
 * with none claimed takes its share of what waits, where an idle one can take it back. */
static void aio_take_spawns(AioWorker *w) {
    AioGroup *g = w->group;
    if (!atomic_load_explicit(&g->spawns, memory_order_relaxed)) return;
    if (g->threads == 1) {
        void *taken[AIO_CHECK_EVERY];
        pthread_mutex_lock(&aio_lock);
        atomic_store(&g->spawns, 0);
        for (PrismioAioScope *s = g->scopes; s; s = s->next) {
            unsigned n = aio_claim(s, taken, AIO_CHECK_EVERY);
            for (unsigned i = 0; i < n; i++) aio_push_ready(w, taken[i]);
            if (aio_spawns_waiting(s)) atomic_store(&g->spawns, 1);
        }
        pthread_mutex_unlock(&aio_lock);
        return;
    }
    if (atomic_load_explicit(&w->fresh_count, memory_order_relaxed)) return;
    void *taken[AIO_FRESH];
    unsigned count = 0;
    pthread_mutex_lock(&aio_lock);
    unsigned long long waiting = 0;
    atomic_store(&g->spawns, 0);
    for (PrismioAioScope *s = g->scopes; s; s = s->next) waiting += aio_spawns_waiting(s);
    unsigned long long share = waiting / (unsigned)g->threads;
    unsigned most = share > AIO_FRESH ? AIO_FRESH : share ? (unsigned)share : 1;
    for (PrismioAioScope *s = g->scopes; s && count < most; s = s->next)
        count += aio_claim(s, taken + count, most - count);
    for (PrismioAioScope *s = g->scopes; s; s = s->next)
        if (aio_spawns_waiting(s)) { atomic_store(&g->spawns, 1); break; }
    pthread_mutex_unlock(&aio_lock);
    if (!count) return;
    aio_fresh_lock(w);
    memcpy(w->fresh, taken, count * sizeof(*taken));
    w->fresh_begin = 0;
    atomic_store(&w->fresh_count, count);
    aio_fresh_unlock(w);
    if (count > 1 && atomic_load(&g->sleepers)) aio_wake_one(g);
}

static int aio_any_held(AioGroup *g) {
    for (int i = 0; i < g->threads; i++)
        if (atomic_load(&g->workers[i]->held)) return 1;
    return 0;
}

/* A task being handed over, or one merely held with no watcher to mind it. */
static int aio_held_waits(AioGroup *g) {
    for (int i = 0; i < g->threads; i++) {
        uintptr_t bits = atomic_load(&g->workers[i]->held);
        if (bits && ((bits & 1) || !atomic_load(&g->watching))) return 1;
    }
    return 0;
}

/* Whether there is anything for a worker about to sleep. Under aio_lock. */
static int aio_work_waits(AioWorker *w) {
    AioGroup *g = w->group;
    if (atomic_load(&w->woken) || atomic_load(&w->requests)) return 1;
    if (aio_held_waits(g)) return 1;
    for (PrismioAioScope *s = g->scopes; s; s = s->next)
        if (aio_spawns_waiting(s)) return 1;
    for (int i = 0; i < g->threads; i++)
        if (atomic_load(&g->workers[i]->fresh_count)) return 1;
    return 0;
}

/* Nothing is ready: waits for a spawn, a socket or the earliest deadline. */
static void aio_idle(AioWorker *w) {
    pthread_mutex_lock(&aio_lock);
    /* Sequentially consistent, as in a spawn: one of the two sees the other. */
#ifdef __wasi__
    int polling = 0;
#else
    int polling = w->io_waiting != 0;
#endif
    atomic_store(&w->asleep, polling ? AIO_ASLEEP_IN_POLLER : AIO_ASLEEP);
    atomic_fetch_add(&w->group->sleepers, 1);
#ifndef __wasi__
    if (atomic_load_explicit(&w->closed_any, memory_order_relaxed)) aio_drop_closed(w);
    else
#endif
    if (!aio_work_waits(w)) {
        long long due;
        int timed = aio_next_timer(w, &due) >= 0;
#ifndef __wasi__
        if (polling) {
            if (w->due_count && (!timed || w->due[0].deadline < due)) {
                timed = 1;
                due = w->due[0].deadline;
            }
            pthread_mutex_unlock(&aio_lock);
            long long wait = timed ? due - aio_now() : -1;
            aio_poll(w, timed && wait < 0 ? 0 : wait);
            pthread_mutex_lock(&aio_lock);
        } else
#endif
        if (!timed) {
            while (atomic_load_explicit(&w->asleep, memory_order_relaxed))
                pthread_cond_wait(&w->work, &aio_lock);
        } else {
            long long wait = due - aio_now();
            if (wait < 0) wait = 0;
#if defined(__APPLE__)
            struct timespec ts = { (time_t)(wait / 1000000000LL), (long)(wait % 1000000000LL) };
            pthread_cond_timedwait_relative_np(&w->work, &aio_lock, &ts);
#else
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            long long at = (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec + wait;
            ts.tv_sec = (time_t)(at / 1000000000LL);
            ts.tv_nsec = (long)(at % 1000000000LL);
            pthread_cond_timedwait(&w->work, &aio_lock, &ts);
#endif
        }
    }
    /* Unless whoever woke it has done this. */
    if (atomic_load(&w->asleep)) {
        atomic_store(&w->asleep, 0);
        atomic_fetch_sub(&w->group->sleepers, 1);
    }
    pthread_mutex_unlock(&aio_lock);
}

static void aio_finish_done(AioWorker *w) {
    PrismioAioScope *scope = w->done_scope;
    w->done_scope = NULL;
    aio_destroy(w->done_frame);
    /* The one that ended is the one that was resumed. Before the scope is told: its record
     * is the task's parent. */
    if (w->current) aio_record_end(w->current);
    /* The scope is the waiter's to free once this reaches zero. The lock keeps the
     * broadcast from falling between its test and its wait. */
    if (atomic_fetch_sub_explicit(&scope->left, 1, memory_order_acq_rel) == 1) {
        pthread_mutex_lock(&aio_lock);
        pthread_cond_broadcast(&aio_finished);
        pthread_mutex_unlock(&aio_lock);
    }
}

static void aio_take_woken(AioWorker *w);
static void aio_take_requests(AioWorker *w);

/* ---- Moving a woken task ----------------------------------------------------- */

/* A task parked on a channel may go on with another thread than the one it parked on: that
 * keeps tasks that pass messages on one thread, and spreads them where there is work for
 * several. One with a record (a handle, or a scope that can be cancelled) stays where it is,
 * and so does every task on WebAssembly. Nothing else a suspended task holds belongs to a
 * thread: an arena cannot be open across an `await`, and socket registrations and timers are
 * made where the wait is. */
#ifdef __wasi__
#define AIO_MOVES 0
#else
#define AIO_MOVES 1
#endif
/* How long a thread may be on one task before an idle one takes what it holds, how long the
 * watcher naps between looks, and how many looks find nothing before it sleeps. */
#define AIO_GRACE_NS 3000
#define AIO_NAP_NS 30000
#define AIO_QUIET_NAPS 32
#define AIO_HELD(bits) ((AioParked *)((bits) & ~(uintptr_t)1))

/* The frame of a woken task, once the thread that parked it has left it. `w` is the thread
 * that is to queue or run it: on its own, that is already so. */
static void *aio_woken_frame(AioWorker *w, AioParked *task) {
    if (task->worker != w)
        while (__atomic_load_n(&task->leaving, __ATOMIC_ACQUIRE)) chan_relax();
    return task->frame;
}

/* The running task has suspended: one it parked may now be resumed elsewhere. */
static inline void aio_left(AioWorker *w) {
    if (__builtin_expect(!w->parking, 1)) return;
    __atomic_store_n(&w->parking->leaving, 0, __ATOMIC_RELEASE);
    w->parking = NULL;
}

static void *aio_take_held(AioWorker *w) {
    if (!atomic_load_explicit(&w->held, memory_order_relaxed)) return NULL;
    uintptr_t bits = atomic_exchange_explicit(&w->held, 0, memory_order_acquire);
    return bits ? aio_woken_frame(w, AIO_HELD(bits)) : NULL;
}

/* A task a peer holds and is not about to run: at once when it says so, else once the peer
 * has stayed on one task for the grace time. */
static __attribute__((noinline)) void *aio_steal_held(AioWorker *w) {
    AioGroup *g = w->group;
    for (int i = 0; i < g->threads; i++) {
        AioWorker *peer = g->workers[i];
        if (peer == w) continue;
        uintptr_t bits = atomic_load_explicit(&peer->held, memory_order_relaxed);
        if (!bits) continue;
        if (!(bits & 1)) {
            unsigned steps = atomic_load_explicit(&peer->steps, memory_order_relaxed);
            for (long long until = aio_now() + AIO_GRACE_NS; aio_now() < until;) chan_relax();
            if (atomic_load_explicit(&peer->steps, memory_order_relaxed) != steps) continue;
        }
        if (atomic_compare_exchange_strong(&peer->held, &bits, 0))
            return aio_woken_frame(w, AIO_HELD(bits));
    }
    return NULL;
}

/* Runs a task until it next suspends or ends. */
static inline void aio_step(AioWorker *w, void *item) {
    atomic_store_explicit(&w->steps, atomic_load_explicit(&w->steps, memory_order_relaxed) + 1,
                          memory_order_relaxed);
    /* A task with no record writes nothing here. */
    if (__builtin_expect((uintptr_t)item & 1, 0)) {
        AioRecord *r = (AioRecord *)((uintptr_t)item & ~(uintptr_t)1);
        w->current = r;
        atomic_store_explicit(&r->worker, w, memory_order_relaxed);
        r->wait = AIO_WAIT_NONE;
        aio_resume(r->frame);
        if (w->done_scope) aio_finish_done(w);
        w->current = NULL;
    } else {
        aio_resume(item);
        aio_left(w);
        if (__builtin_expect(w->done_scope != NULL, 0)) aio_finish_done(w);
    }
}

/* Looks at what a running queue does not bring: spawns, wakes, requests, sockets, the clock. */
static __attribute__((noinline)) void aio_look(AioWorker *w) {
#ifdef __wasi__
    sched_yield();          /* threads are cooperative: let the spawner run */
#endif
    aio_take_spawns(w);
    /* Behind tasks that keep yielding, one unstarted task gets its turn. */
    if (!aio_none(&w->ready)) {
        void *started = aio_fresh_take(w);
        if (started) aio_push_ready(w, started);
    }
    aio_take_woken(w);
    /* Behind a queue that never empties, the held task joins it. */
    void *held = aio_take_held(w);
    if (held) aio_push_ready(w, held);
    aio_take_requests(w);
#ifndef __wasi__
    aio_forget_closed(w);
    /* With nothing ready, the wait for something is the look. */
    if (w->io_waiting && !aio_none(&w->ready)) aio_poll(w, 0);
#endif
    /* No more at a time than are resumed before the next look, so that many due at once wait
     * where they are and not in the queue as well. */
    long long due;
    int from = aio_next_timer(w, &due);
    if (from >= 0) {
        long long now = aio_now();
        for (int n = 0; n < AIO_CHECK_EVERY && from >= 0 && due <= now; n++) {
            aio_fire(w, aio_take_timer(w, from));
            from = aio_next_timer(w, &due);
        }
    }
}

/* A wake that arrives within this long costs neither side a system call. A task that hands
 * messages to one on another thread waits about this long for each, many times over. */
#define AIO_LINGER_NS 20000

/* Watches for a wake before sleeping: 1 if one came, or a task a peer is handing over. */
static __attribute__((noinline)) int aio_linger(AioWorker *w) {
    if (w->io_waiting) return 0;        /* a socket is only seen from the poller */
    long long until = aio_now() + AIO_LINGER_NS;
    do {
        for (int i = 0; i < 64; i++) {
            if (atomic_load_explicit(&w->woken, memory_order_relaxed)
                || atomic_load_explicit(&w->requests, memory_order_relaxed)) return 1;
            chan_relax();
        }
        for (int i = 0; i < w->group->threads; i++)
            if (atomic_load_explicit(&w->group->workers[i]->held, memory_order_relaxed) & 1) return 1;
    } while (aio_now() < until);
    return 0;
}

/* Gives the watch up, to a sleeper if something is still held. */
static void aio_unwatch(AioWorker *w) {
    AioGroup *g = w->group;
    w->watches = 0;
    atomic_store(&g->watching, 0);
    if (atomic_load(&g->sleepers) && aio_any_held(g)) aio_wake_one(g);
}

/* A task a thread holds without handing it over is looked after by one idle thread, which
 * naps between looks: signalling a sleeper at each hand-off would cost the busy thread a
 * system call every few microseconds. 1 once it has napped, 0 when this thread is to sleep. */
static __attribute__((noinline)) int aio_nap(AioWorker *w) {
    AioGroup *g = w->group;
    if (!AIO_MOVES || g->threads == 1 || w->io_waiting) {
        if (w->watches) aio_unwatch(w);
        return 0;
    }
    if (!w->watches) {
        if (!aio_any_held(g) || atomic_exchange(&g->watching, 1)) return 0;
        w->watches = 1;
        w->quiet = 0;
    }
    if (aio_any_held(g)) w->quiet = 0;
    else if (++w->quiet > AIO_QUIET_NAPS) {
        aio_unwatch(w);
        return 0;
    }
#ifndef _WIN32
    struct timespec nap = { 0, AIO_NAP_NS };
    nanosleep(&nap, NULL);
#endif
    return 1;
}

static void *aio_worker(void *made) {
    AioWorker *w = made;
    aio_me = w;
    prismio_memory_thread_enter();
    for (;;) {
        /* A run of ready tasks, up to the next look, with nothing else asked in between. */
        void *item;
        int left = AIO_CHECK_EVERY;
        if (__builtin_expect(w->watches, 0) && !aio_none(&w->ready)) aio_unwatch(w);
        while (left && ((item = aio_take(w)) || (item = aio_take_held(w)))) {
            aio_step(w, item);
            left--;
        }
        /* Also on a count, so that tasks that keep yielding starve nothing. With spawns still
         * claimed and unstarted there is work in hand. */
        if (!left || !atomic_load_explicit(&w->fresh_count, memory_order_relaxed)) aio_look(w);
        if (!(item = aio_take(w))) item = aio_fresh_take(w);
        if (!item) item = aio_take_held(w);
        if (!item && w->group->threads > 1) {
            item = aio_steal(w);
            if (!item) item = aio_steal_held(w);
        }
        if (item) {
            if (w->watches) aio_unwatch(w);
            aio_step(w, item);
            continue;
        }
        if (!aio_linger(w) && !aio_nap(w)) aio_idle(w);
    }
    return NULL;
}

/* Under aio_lock. The threads never end: an idle group waits for its next Runtime. */
static AioGroup *aio_group_new(int threads) {
    for (AioGroup **at = &aio_idle_groups; *at; at = &(*at)->idle_next)
        if ((*at)->threads == threads) {
            AioGroup *kept = *at;
            *at = kept->idle_next;
            return kept;
        }
    AioGroup *g = aligned_alloc(_Alignof(AioGroup), sizeof(*g));
    AioWorker **workers = g ? aio_block((size_t)threads * sizeof(*workers)) : NULL;
    if (!g) { fputs("runtime error: out of memory for tasks\n", stderr); exit(1); }
    memset(g, 0, sizeof(*g));
    g->threads = threads;
    g->workers = workers;
    atomic_init(&g->sleepers, 0);
    atomic_init(&g->spawns, 0);
    for (int i = 0; i < threads; i++) {
        AioWorker *w = aligned_alloc(_Alignof(AioWorker), sizeof(*w));
        if (!w) { fputs("runtime error: out of memory for tasks\n", stderr); exit(1); }
        memset(w, 0, sizeof(*w));
        w->group = g;
        w->bit = 1ULL << (aio_worker_count++ % 64);
        pthread_cond_init(&w->work, NULL);
#ifndef __wasi__
        aio_poller_open(w);
#endif
        w->next = aio_workers;
        aio_workers = w;
        workers[i] = w;
    }
    /* Before a thread can run, as for a `spawn`: the allocator and stdin take their locked
     * paths only once told there is a second thread. */
    prismio_memory_threads_enable();
    if (!io_stdin_threaded) io_stdin_threaded = 1;  /* first set before a second thread */
    /* Once every worker is listed: each looks at its peers. They wait for the lock. */
    for (int i = 0; i < threads; i++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, aio_worker, workers[i]) != 0) {
            fputs("runtime error: could not start the Runtime's thread\n", stderr);
            exit(1);
        }
        pthread_detach(thread);
    }
    return g;
}

int prismio_aio_runtime_new(int threads) {
    if (threads < 1 || threads > AIO_THREADS) {
        fprintf(stderr, "runtime error: a Runtime has 1 to %d threads, not %d\n", AIO_THREADS,
                threads);
        exit(1);
    }
    pthread_mutex_lock(&aio_lock);
    if (aio_runtime_count == aio_runtime_cap)
        aio_runtimes = aio_grow(aio_runtimes, &aio_runtime_cap, sizeof(*aio_runtimes));
    aio_runtimes[aio_runtime_count] = (AioRuntime){ threads, 0, NULL };
    int slot = (int)++aio_runtime_count;
    pthread_mutex_unlock(&aio_lock);
    return slot;
}

static AioSpawns *aio_new_spawns(void) {
    AioSpawns *made = aio_block(sizeof(*made));
    atomic_init(&made->next, NULL);
    atomic_init(&made->end, 0);
    return made;
}

void *prismio_aio_scope_new(int runtime) {
    aio_refuse_on_worker();
    PrismioAioScope *scope = aligned_alloc(_Alignof(PrismioAioScope), sizeof(*scope));
    if (!scope) { fputs("runtime error: out of memory for tasks\n", stderr); exit(1); }
    scope->spawned = 0;
    atomic_init(&scope->left, 0);
    scope->head = scope->tail = aio_new_spawns();
    scope->filled = scope->begin = 0;
    scope->record = NULL;
    scope->want = 0;
    scope->last = 0;
    scope->outer = aio_innermost;
    aio_innermost = scope;
    pthread_mutex_lock(&aio_lock);
    if (runtime < 1 || (size_t)runtime > aio_runtime_count) {
        fputs("runtime error: not a Runtime\n", stderr);
        exit(1);
    }
    AioRuntime *on = &aio_runtimes[runtime - 1];
    if (!on->open++) on->group = aio_group_new(on->threads);
    scope->runtime = runtime;
    scope->group = on->group;
    scope->next = on->group->scopes;
    on->group->scopes = scope;
    pthread_mutex_unlock(&aio_lock);
    return scope;
}

void prismio_aio_spawn(void *scope, void *frame, PrismioCoroFn resume, PrismioCoroFn destroy) {
    PrismioAioScope *s = scope;
    if (!s->spawned++) {
        pthread_mutex_lock(&aio_lock);
        /* Written once: the worker reads them without the lock. */
        if (!aio_resume) { aio_resume = resume; aio_destroy = destroy; }
        pthread_mutex_unlock(&aio_lock);
    }
    if (s->filled == AIO_SPAWNS) {
        AioSpawns *made = aio_new_spawns();
        atomic_store(&s->tail->next, made);
        s->tail = made;
        s->filled = 0;
    }
    void *item = frame;
    if (__builtin_expect(s->record || s->want, 0)) {
        AioRecord *r = aio_record_new(0, s->record);
        r->frame = frame;
        if (s->want) { s->want = 0; s->last = aio_record_id(r); }
        item = (void *)((uintptr_t)r | 1);
    }
    AioSpawns *tail = s->tail;
    tail->at[s->filled] = item;
    atomic_store(&tail->end, ++s->filled);
    /* After the end: a worker that clears this first sees the spawn, or is told of it. */
    if (!atomic_load(&s->group->spawns)) atomic_store(&s->group->spawns, 1);
    if (__builtin_expect(atomic_load(&s->group->sleepers), 0)) aio_wake_one(s->group);
}

/* Called by a spawned task as it reaches its end; the frame is destroyed once it has
 * suspended for the last time. */
void prismio_aio_task_done(void *scope, void *frame) {
    AioWorker *w = aio_me;
    w->done_frame = frame;
    w->done_scope = scope;
}

void prismio_aio_scope_wait(void *scope) {
    PrismioAioScope *s = scope;
    long long spawned = s->spawned;
    if (atomic_fetch_add_explicit(&s->left, spawned, memory_order_acq_rel) + spawned != 0) {
        pthread_mutex_lock(&aio_lock);
        while (atomic_load_explicit(&s->left, memory_order_acquire) != 0)
            pthread_cond_wait(&aio_finished, &aio_lock);
        pthread_mutex_unlock(&aio_lock);
    }
    pthread_mutex_lock(&aio_lock);
    PrismioAioScope **at = &s->group->scopes;
    while (*at != s) at = &(*at)->next;
    *at = s->next;
    AioRuntime *on = &aio_runtimes[s->runtime - 1];
    if (!--on->open) {
        s->group->idle_next = aio_idle_groups;
        aio_idle_groups = s->group;
        on->group = NULL;
    }
    pthread_mutex_unlock(&aio_lock);
    aio_innermost = s->outer;
    if (s->record) aio_record_end(s->record);
    tmp_free(s->head);
    tmp_free(s);
}

/* The innermost `scope(runtime)` of this thread can be cancelled from here on. Called
 * before anything is spawned in it. */
static AioRecord *aio_scope_record(void) {
    PrismioAioScope *s = aio_innermost;
    if (!s) { fputs("runtime error: no `scope(runtime)` to name\n", stderr); exit(1); }
    if (!s->record) s->record = aio_record_new(1, NULL);
    return s->record;
}

long long prismio_aio_scope_handle(void) { return aio_record_id(aio_scope_record()); }

void prismio_aio_scope_limit(long long millis) {
    AioRecord *r = aio_scope_record();
    long long deadline = aio_now() + (millis > 0 ? millis : 0) * 1000000LL;
    AioWorker *w = aio_innermost->group->workers[0];
    pthread_mutex_lock(&aio_lock);
    if (w->arm_count == w->arm_cap)
        w->arms = aio_grow(w->arms, &w->arm_cap, sizeof(*w->arms));
    r->refs++;
    w->arms[w->arm_count++] = (AioArm){ r, deadline };
    atomic_store(&w->requests, 1);
    aio_wake_locked(w);
    pthread_mutex_unlock(&aio_lock);
}

/* Around a `spawn` whose handle is kept. */
void prismio_aio_handle_wanted(void) { if (aio_innermost) aio_innermost->want = 1; }
long long prismio_aio_handle_spawned(void) { return aio_innermost ? aio_innermost->last : 0; }

/* Under aio_lock. */
static void aio_cancel_record(AioRecord *r) {
    atomic_store_explicit(&r->cancelled, 1, memory_order_release);
    atomic_fetch_add_explicit(&aio_cancel_epoch, 1, memory_order_release);
    /* A scope's tasks may be on any worker. */
    for (AioWorker *w = aio_workers; w; w = w->next) {
        atomic_store(&w->requests, 1);
        aio_wake_locked(w);
    }
}

void prismio_aio_cancel(long long id) {
    unsigned index = (unsigned)(id & 0xffffffffu), generation = (unsigned)((unsigned long long)id >> 32);
    pthread_mutex_lock(&aio_lock);
    if (index && index <= aio_record_count) {
        AioRecord *r = aio_records[index - 1];
        if (r->live && r->generation == generation) aio_cancel_record(r);
    }
    pthread_mutex_unlock(&aio_lock);
}

/* Whether the running task has been cancelled; plain code never is. */
int prismio_aio_cancelled(void) {
    AioWorker *w = aio_me;
    return w && w->current && aio_is_cancelled(w->current);
}

/* Reads a thread-local, which keeps a function from being inlined, so it is apart. */
static __attribute__((noinline)) int aio_still_wanted(void) {
    AioWorker *w = aio_me;
    return !w || !w->current || !aio_is_cancelled(w->current);
}

/* Asked as a `pause` resumes: false for a cancelled task. Part of its caller, and no call is
 * made unless there are records to be cancelled. */
__attribute__((always_inline)) int prismio_aio_going_on(void) {
    if (__builtin_expect(!atomic_load_explicit(&aio_recorded, memory_order_relaxed), 1)) return 1;
    return aio_still_wanted();
}

/* A timer is due. One that names a record may be for a wait that has ended already. */
static void aio_fire(AioWorker *w, void *item) {
    if (__builtin_expect(!((uintptr_t)item & 1), 1)) { aio_push_ready(w, item); return; }
    AioRecord *r = (AioRecord *)((uintptr_t)item & ~(uintptr_t)1);
    pthread_mutex_lock(&aio_lock);
    if (r->live && r->is_scope) aio_cancel_record(r);
    else if (r->live && r->wait == AIO_WAIT_TIMER) {
        r->wait = AIO_WAIT_NONE;
        aio_push_ready(w, item);
    }
    aio_record_drop(r);
    pthread_mutex_unlock(&aio_lock);
}

/* On its worker: ends the wait of a cancelled task, so that it goes on and hears of it. */
static void aio_interrupt(AioWorker *w, AioRecord *r) {
    void *item = (void *)((uintptr_t)r | 1);
    int wait = r->wait;
    r->wait = AIO_WAIT_NONE;
    if (wait == AIO_WAIT_TIMER) {
        aio_push_ready(w, item);
    } else if (wait == AIO_WAIT_CHAN) {
        /* Not on the list once someone has woken it. */
        PrismioChan *c = r->channel;
        PRISMIO_MUTEX_LOCK(&c->lock);
        AioParked **at = &c->parked[r->writing];
        while (*at && *at != r->parked) at = &(*at)->next;
        if (*at) {
            *at = r->parked->next;
            __atomic_sub_fetch(r->writing ? &c->senders_waiting : &c->receivers_waiting, 1,
                               __ATOMIC_SEQ_CST);
            aio_push_ready(w, item);
        }
        PRISMIO_MUTEX_UNLOCK(&c->lock);
    }
#ifndef __wasi__
    else if (wait == AIO_WAIT_FD) {
        if ((size_t)r->descriptor < w->fd_cap && w->fds[r->descriptor].frame[r->writing] == item)
            aio_wake_io(w, r->descriptor, r->writing);
    }
#endif
}

/* Sets the limits other threads asked for and wakes what of its own was cancelled. */
static void aio_take_requests(AioWorker *w) {
    if (!atomic_load_explicit(&w->requests, memory_order_acquire)) return;
    AioRecord **woken = NULL;
    size_t count = 0, cap = 0;
    pthread_mutex_lock(&aio_lock);
    atomic_store(&w->requests, 0);
    for (size_t i = 0; i < w->arm_count; i++)
        aio_push_timer(w, w->arms[i].deadline, (void *)((uintptr_t)w->arms[i].record | 1));
    w->arm_count = 0;
    unsigned epoch = atomic_load_explicit(&aio_cancel_epoch, memory_order_acquire);
    if (epoch != w->cancels_seen) {
        w->cancels_seen = epoch;
        for (size_t i = 0; i < aio_record_count; i++) {
            AioRecord *r = aio_records[i];
            if (atomic_load_explicit(&r->worker, memory_order_relaxed) != w) continue;
            if (!r->live || r->is_scope || r->wait == AIO_WAIT_NONE || !aio_is_cancelled(r)) continue;
            if (count == cap) woken = aio_grow(woken, &cap, sizeof(*woken));
            woken[count++] = r;
        }
    }
    pthread_mutex_unlock(&aio_lock);
    /* Outside the lock: a channel's lock is taken first by whoever wakes from outside. */
    for (size_t i = 0; i < count; i++) aio_interrupt(w, woken[i]);
    tmp_free(woken);
}

/* Leaves a task where its worker looks, and wakes that worker. From any other thread. */
static void aio_send_home(AioParked *task) {
    AioWorker *owner = task->worker;
    AioParked *top = atomic_load_explicit(&owner->woken, memory_order_relaxed);
    do task->next = top;
    while (!atomic_compare_exchange_weak(&owner->woken, &top, task));
    /* Sequentially consistent, as the sleeper's store and look: one of the two sees the
     * other, so the lock is only taken for a worker that is asleep. */
    if (!atomic_load(&owner->asleep)) return;
    pthread_mutex_lock(&aio_lock);
    aio_wake_locked(owner);
    pthread_mutex_unlock(&aio_lock);
}

/* Takes over a task that `me` woke, if this thread is where it had better be: 0 otherwise. */
static int aio_hold(AioWorker *me, AioParked *task) {
    AioGroup *g = me->group;
    uintptr_t bits = (uintptr_t)task;
    if (task->follows || me->follows) {
        /* Work ahead. A woken task with none of its own stays where it was; one with work
         * goes to a thread that is free: its own if that is asleep, else whoever takes it. */
        if (!task->follows) return 0;
        if (task->worker != me && atomic_load(&task->worker->asleep)) return 0;
        if (!atomic_load(&g->sleepers) && !atomic_load(&g->watching)) return 0; /* none free */
        bits |= 1;
    }
    uintptr_t old = atomic_exchange(&me->held, bits);
    if (old) {
        /* One at a time: the one before runs here only if nothing else is waiting to. */
        AioParked *before = AIO_HELD(old);
        if (aio_none(&me->ready)) aio_push_ready(me, aio_woken_frame(me, before));
        else if (before->worker == me) aio_push_ready(me, before->frame);
        else aio_send_home(before);
    }
    if (atomic_load(&g->sleepers) && ((bits & 1) || !atomic_load(&g->watching))) aio_wake_one(g);
    return 1;
}

/* Queues a task that was parked on a channel: with the thread that woke it, or back where it
 * parked. */
static void aio_wake_parked(AioParked *task) {
    AioWorker *owner = task->worker;
    AioWorker *me = aio_me;
    if (AIO_MOVES && me && me->group == owner->group && me->group->threads > 1
        && !((uintptr_t)task->frame & 1) && aio_hold(me, task))
        return;
    if (me == owner) { aio_push_ready(owner, task->frame); return; }
    aio_send_home(task);
}

static void aio_take_woken(AioWorker *w) {
    if (!atomic_load_explicit(&w->woken, memory_order_relaxed)) return;
    AioParked *task = atomic_exchange_explicit(&w->woken, NULL, memory_order_acquire);
    AioParked *first = NULL;
    while (task) {
        AioParked *next = task->next;
        task->next = first;
        first = task;
        task = next;
    }
    /* Each node is its task's again once the task is on the queue: read first. */
    while (first) {
        AioParked *next = first->next;
        aio_push_ready(w, first->frame);
        first = next;
    }
}

/* Claims a position for a task: 1 with it in `pos`, 0 when the channel is closed, -1 when
 * the task has to suspend, parked on the channel or at the back of the ready queue. */
static int aio_chan_claim(PrismioChan* c, int sending, uint64_t* pos, void* frame, AioParked* task) {
    int (*claim)(PrismioChan*, uint64_t*) = sending ? chan_claim_send : chan_claim_recv;
    AioWorker* w = aio_me;
    int* waiting = sending ? &c->senders_waiting : &c->receivers_waiting;
    w->follows = task->follows;
    if (w->current && aio_is_cancelled(w->current)) {
        /* It may have been woken for a message it will not take: another waiter is. */
        chan_wake(c, waiting, sending ? &c->not_full : &c->not_empty);
        return 0; /* as closed: the caller asks which */
    }
    /* A channel that never makes a task wait must still not keep the thread. */
    if (prismio_aio_should_yield()) { aio_push_ready(w, aio_mark(w, frame)); return -1; }
    int got = claim(c, pos);
    if (got != 0) return got > 0;
    chan_lock(c);
    __atomic_add_fetch(waiting, 1, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    got = claim(c, pos);
    if (got == 0 && !chan_in_flight(c, sending)) {
        task->frame = aio_mark(w, frame);
        task->worker = w;
        task->next = NULL;
        task->leaving = AIO_MOVES && !w->current && w->group->threads > 1;
        if (task->leaving) w->parking = task;
        if (w->current) {
            w->current->wait = AIO_WAIT_CHAN;
            w->current->channel = c;
            w->current->writing = sending;
            w->current->parked = task;
        }
        AioParked** at = &c->parked[sending];
        while (*at) at = &(*at)->next;
        *at = task;
        PRISMIO_MUTEX_UNLOCK(&c->lock);
        return -1;
    }
    __atomic_sub_fetch(waiting, 1, __ATOMIC_SEQ_CST);
    PRISMIO_MUTEX_UNLOCK(&c->lock);
    if (got != 0) return got > 0;
    aio_push_ready(w, aio_mark(w, frame)); /* the message is on its way: try again shortly */
    return -1;
}

/* Whether this thread is driving the coroutine for plain code, which may simply block. */
static int aio_driving(void) {
    return atomic_load_explicit(&aio_syncs, memory_order_relaxed) && aio_sync;
}

/* The channel operations of a coroutine. Each answers what its `chan_*` namesake does, or -1
 * to suspend and be called again. `parked` is two words of the frame. */
int prismio_aio_chan_send(void* frame, void* parked, void* handle, void* msg) {
    PrismioChan* c = (PrismioChan*)handle;
    if (aio_driving()) return chan_send(handle, msg);
    if (!c || !chan_ring_ready(c, (int)sizeof(void*))) return 0;
    uint64_t pos;
    int got = aio_chan_claim(c, 1, &pos, frame, parked);
    if (got == 1) {
        *(void**)chan_message(c, pos) = msg;
        chan_published(c, pos);
    }
    return got;
}

int prismio_aio_chan_send_copy(void* frame, void* parked, void* handle, const void* src, int size) {
    PrismioChan* c = (PrismioChan*)handle;
    if (aio_driving()) return chan_send_copy(handle, src, size);
    if (!c || !chan_ring_ready(c, size)) return 0;
    uint64_t pos;
    int got = aio_chan_claim(c, 1, &pos, frame, parked);
    if (got == 1) {
        memcpy(chan_message(c, pos), src, (size_t)c->elem_size);
        chan_published(c, pos);
    }
    return got;
}

/* The message goes to `*out`, NULL once the channel is closed and drained. */
int prismio_aio_chan_recv(void* frame, void* parked, void* handle, void** out) {
    PrismioChan* c = (PrismioChan*)handle;
    *out = NULL;
    if (aio_driving()) { *out = chan_recv(handle); return 1; }
    if (!c || !chan_ring_ready(c, (int)sizeof(void*))) return 1;
    uint64_t pos;
    int got = aio_chan_claim(c, 0, &pos, frame, parked);
    if (got != 1) return got == 0 ? 1 : -1;
    *out = *(void**)chan_message(c, pos);
    chan_consumed(c, pos);
    return 1;
}

int prismio_aio_chan_recv_copy(void* frame, void* parked, void* handle, void* dst, int size) {
    PrismioChan* c = (PrismioChan*)handle;
    if (aio_driving()) return chan_recv_copy(handle, dst, size);
    if (!c || !chan_ring_ready(c, size)) return 0;
    uint64_t pos;
    int got = aio_chan_claim(c, 0, &pos, frame, parked);
    if (got == 1) {
        memcpy(dst, chan_message(c, pos), (size_t)c->elem_size);
        chan_consumed(c, pos);
    }
    return got;
}

/* `pause` in plain code blocks the thread. */
void prismio_aio_sleep(long long millis) {
    aio_nanosleep(millis * 1000000LL);
}

static __attribute__((noinline)) void aio_sleep_task(AioWorker *w, void *frame, long long millis) {
    long long deadline = aio_now() + millis * 1000000LL;
    if (__builtin_expect(w->current != NULL, 0)) {
        if (aio_is_cancelled(w->current)) { aio_push_ready(w, aio_mark(w, frame)); return; }
        frame = aio_mark(w, frame);
        w->current->wait = AIO_WAIT_TIMER;
        pthread_mutex_lock(&aio_lock);
        w->current->refs++;
        pthread_mutex_unlock(&aio_lock);
    }
    if (!aio_push_lane(w, millis, deadline, frame)) aio_push_timer(w, deadline, frame);
}

/* The worker running this thread, NULL on any other. A coroutine that yields asks as it
 * starts and again after each channel wait or `await`, where it may have moved, so its
 * yields read no thread-local. */
void *prismio_aio_here(void) { return aio_me; }

void prismio_aio_suspend_sleep(void *frame, long long millis);
static __attribute__((noinline)) void aio_yield_driven(void *frame) {
    prismio_aio_suspend_sleep(frame, 0);
}

/* `pause(0)` in a coroutine: to the back of the queue. Part of its caller. */
__attribute__((always_inline)) void prismio_aio_yield(void *worker, void *frame) {
    AioWorker *w = worker;
    if (__builtin_expect(!w, 0)) { aio_yield_driven(frame); return; }
    aio_push_ready(w, aio_mark(w, frame));
}

/* `pause` in a coroutine: the frame suspends right after this call. */
void prismio_aio_suspend_sleep(void *frame, long long millis) {
    AioWorker *w = aio_me;
    if (__builtin_expect(!w, 0)) {
        PrismioAioSync *sync = aio_sync;
        if (sync) {
            sync->frame = frame;
            sync->deadline = aio_now() + millis * 1000000LL;
        }
        return;
    }
    if (millis <= 0) aio_push_ready(w, aio_mark(w, frame)); /* a yield: to the back */
    else aio_sleep_task(w, frame, millis);
}

void prismio_aio_run_sync(void *root, PrismioCoroFn resume) {
    PrismioAioSync here = { NULL, 0, -1, 0 };
    PrismioAioSync *outer = aio_sync;
    aio_sync = &here;
    atomic_fetch_add_explicit(&aio_syncs, 1, memory_order_relaxed);
    void *next = root;
    while (next) {
        here.frame = NULL;
        resume(next);
        next = here.frame;
        if (!next) break;
#ifndef __wasi__
        if (here.descriptor >= 0) {
            aio_poll_one(here.descriptor, here.writing, here.deadline);
            here.descriptor = -1;
            continue;
        }
#endif
        aio_nanosleep(here.deadline - aio_now());
    }
    aio_sync = outer;
    atomic_fetch_sub_explicit(&aio_syncs, 1, memory_order_relaxed);
}
#else
/* `std.net` answers "unsupported" here; -8 is its code for it. */
int prismio_aio_should_yield(void) { return 0; }
void prismio_aio_ready(int descriptor, int writing, long long millis) {
    (void)descriptor; (void)writing; (void)millis;
}
int prismio_net_listen(const char *host, int port, int backlog) {
    (void)host; (void)port; (void)backlog; return -8;
}
int prismio_net_accept(int listener) { (void)listener; return -8; }
int prismio_net_connect(const char *host, int port) { (void)host; (void)port; return -8; }
int prismio_net_connected(int descriptor) { (void)descriptor; return -8; }
int prismio_net_read(int descriptor, size_t address, int count) {
    (void)descriptor; (void)address; (void)count; return -8;
}
int prismio_net_write(int descriptor, size_t address, int count) {
    (void)descriptor; (void)address; (void)count; return -8;
}
int prismio_net_stamp(int descriptor) { (void)descriptor; return 0; }
void prismio_net_close(int descriptor) { (void)descriptor; }
int prismio_net_port(int descriptor) { (void)descriptor; return -8; }

static void aio_unsupported(void) {
    fputs("runtime error: tasks on a Runtime are not supported on Windows yet\n", stderr);
    exit(1);
}
static void aio_wake_parked(struct AioParked* task) { (void)task; }
int prismio_aio_chan_send(void* f, void* p, void* c, void* m) {
    (void)f; (void)p; (void)c; (void)m; aio_unsupported(); return 0;
}
int prismio_aio_chan_send_copy(void* f, void* p, void* c, const void* m, int n) {
    (void)f; (void)p; (void)c; (void)m; (void)n; aio_unsupported(); return 0;
}
int prismio_aio_chan_recv(void* f, void* p, void* c, void** o) {
    (void)f; (void)p; (void)c; (void)o; aio_unsupported(); return 0;
}
int prismio_aio_chan_recv_copy(void* f, void* p, void* c, void* d, int n) {
    (void)f; (void)p; (void)c; (void)d; (void)n; aio_unsupported(); return 0;
}
int prismio_aio_runtime_new(int threads) { (void)threads; aio_unsupported(); return 0; }
void *prismio_aio_scope_new(int r) { (void)r; aio_unsupported(); return 0; }
void prismio_aio_spawn(void *s, void *f, void (*r)(void *), void (*d)(void *)) {
    (void)s; (void)f; (void)r; (void)d; aio_unsupported();
}
void prismio_aio_task_done(void *s, void *f) { (void)s; (void)f; aio_unsupported(); }
void prismio_aio_scope_wait(void *s) { (void)s; aio_unsupported(); }
void prismio_aio_suspend_ready(void *frame, int descriptor, int writing, long long millis) {
    (void)frame; (void)descriptor; (void)writing; (void)millis; aio_unsupported();
}
void prismio_aio_sleep(long long millis) { Sleep(millis > 0 ? (DWORD)millis : 0); }
void prismio_aio_suspend_sleep(void *f, long long m) { (void)f; (void)m; aio_unsupported(); }
void *prismio_aio_here(void) { return 0; }
void prismio_aio_yield(void *w, void *f) { (void)w; (void)f; aio_unsupported(); }
void prismio_aio_run_sync(void *r, void (*fn)(void *)) { (void)r; (void)fn; aio_unsupported(); }
long long prismio_aio_scope_handle(void) { aio_unsupported(); return 0; }
void prismio_aio_scope_limit(long long millis) { (void)millis; aio_unsupported(); }
void prismio_aio_handle_wanted(void) { aio_unsupported(); }
long long prismio_aio_handle_spawned(void) { aio_unsupported(); return 0; }
void prismio_aio_cancel(long long id) { (void)id; }
int prismio_aio_cancelled(void) { return 0; }
int prismio_aio_going_on(void) { return 1; }
#endif

// Console output that allocates nothing (std.io). `terminator` is 0 for none.
#ifndef _WIN32
#include <sys/uio.h>
#endif

// A --verify run reports even when printing is all it did, so each entry arms the report.
static void console_armed(void) {
#ifdef PRISMIO_AIF_VERIFY
    aif_verify_arm();
#endif
}

int prismio_console_text(int fd, const char* text, int length, int terminator) {
    console_armed();
    if (terminator == 0) return file_write_all(fd, text, length);
    // Text and newline leave in one write.
    char line[4096];
    if (length < (int)sizeof(line)) {
        memcpy(line, text, (size_t)length);
        line[length] = (char)terminator;
        return file_write_all(fd, line, length + 1);
    }
    char end = (char)terminator;
    int written = 0;
#ifndef _WIN32
    // Too long to copy: hand the kernel both pieces at once. Windows has no writev.
    struct iovec parts[2] = { { (void*)text, (size_t)length }, { &end, 1 } };
    ssize_t n;
    do {
        n = writev(fd, parts, 2);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    written = (int)n;
#endif
    if (written < length && file_write_all(fd, text + written, length - written) < 0) return -1;
    if (written <= length && file_write_all(fd, &end, 1) < 0) return -1;
    return length + 1;
}

int prismio_console_integer(int fd, unsigned long long magnitude, int negative, int terminator) {
    console_armed();
    char buffer[24];   // sign, 20 digits, terminator
    int end = (int)sizeof(buffer);
    int at = end;
    if (terminator != 0) buffer[--at] = (char)terminator;
    do {
        buffer[--at] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude != 0);
    if (negative) buffer[--at] = '-';
    return file_write_all(fd, buffer + at, end - at);
}
