#ifndef PRISMIO_PLATFORM_H
#define PRISMIO_PLATFORM_H

// Platform includes plus the few macros that paper over the differences between
// the Win32 and POSIX APIs the toolchain uses.
//
// Shared by both halves of the former driver.c -- program_support.c (linked into
// every compiled Prismio program) and build_driver.c (linked only into the
// compiler) -- so the two translation units cannot drift apart on things like the
// path separator.

// <stdint.h> is here for the uint32_t that _NSGetExecutablePath() takes on macOS.
// Windows headers drag it in transitively, which is why its absence went unnoticed;
// on Apple platforms nothing else includes it and program_support.c fails to build.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
// Lean, because the full <windows.h> brings in rpcndr.h and objbase.h, which
// define `small`, `hyper`, `boolean` and `interface` as macros: CI's first
// Windows bootstrap in two weeks failed on a local named `small` in
// lang_runtime.c. Nothing here uses the COM, RPC, shell or winsock headers
// that this leaves out.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define PRISMIO_GETPID _getpid
#define PRISMIO_MKDIR(path) _mkdir(path)
#define PRISMIO_RMDIR(path) _rmdir(path)
#define PRISMIO_PATH_SEP '\\'
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
// WASI has one user and no user database, and describes no file system's space.
#ifndef __wasi__
#include <sys/statvfs.h>
#include <pwd.h>
#include <grp.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#define PRISMIO_GETPID getpid
#define PRISMIO_MKDIR(path) mkdir(path, 0777)
#define PRISMIO_RMDIR(path) rmdir(path)
#define PRISMIO_PATH_SEP '/'
#endif

#endif
