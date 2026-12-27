// What the language server asks the operating system about a scratch directory left in the temporary
// directory.

#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

// 1 when `path` is a directory of this user's and not a link, so that what is in it may be removed.
int lsp_scratch_own(const char* path) {
    if (!path) return 0;
#ifdef _WIN32
    DWORD attributes = GetFileAttributesA(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)
        && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat found;
    return lstat(path, &found) == 0 && S_ISDIR(found.st_mode) && found.st_uid == getuid();
#endif
}

// 0 only when it is certain that no process `pid` is running.
int lsp_process_running(int pid) {
    if (pid <= 0) return 1;
#ifdef _WIN32
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!process) return GetLastError() != ERROR_INVALID_PARAMETER;
    DWORD code = 0;
    int ended = GetExitCodeProcess(process, &code) && code != STILL_ACTIVE;
    CloseHandle(process);
    return !ended;
#else
    // EPERM is a process that exists and belongs to someone else.
    return kill((pid_t)pid, 0) == 0 || errno != ESRCH;
#endif
}
