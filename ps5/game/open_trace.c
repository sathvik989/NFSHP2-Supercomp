/* Every file a PC run opens (H146 part 3): an LD_PRELOAD library that writes one line per open into
 * $NFS_OPEN_TRACE ("r|w <errno or 0> <path>", relative paths as given with the working folder's line "cwd <path>"
 * first). It sees the calls --wrap does not reach on the PC (the C++ and Rust libraries' own opens).
 *   cc -O2 -fPIC -shared -o open_trace.so open_trace.c -ldl
 *   NFS_OPEN_TRACE=/tmp/opened.txt LD_PRELOAD=.../open_trace.so ps2run ...
 * ps5/game/check_data.py reads the file. No allocation, one write() a line. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_out = -2;

static void note(const char *path, int writes, int error) {
    if (g_out == -2) {
        const char *file = getenv("NFS_OPEN_TRACE");
        int (*real_open)(const char *, int, ...) = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open");
        g_out = file && *file && real_open ? real_open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666) : -1;
        if (g_out >= 0) {
            char line[4200], cwd[4096];
            if (getcwd(cwd, sizeof cwd)) {
                const int n = snprintf(line, sizeof line, "cwd %s\n", cwd);
                if (n > 0 && write(g_out, line, (size_t)n) < 0) {}
            }
        }
    }
    if (g_out < 0 || !path) return;
    char line[4200];
    const int n = snprintf(line, sizeof line, "%c %d %s\n", writes ? 'w' : 'r', error, path);
    if (n > 0 && write(g_out, line, (size_t)(n < (int)sizeof line ? n : (int)sizeof line - 1)) < 0) {}
}

#define OPEN(name)                                                                         \
    int name(const char *path, int flags, ...) {                                           \
        static int (*real)(const char *, int, ...);                                        \
        if (!real) real = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, #name);        \
        mode_t mode = 0;                                                                   \
        if (flags & (O_CREAT | O_TMPFILE)) {                                               \
            va_list a;                                                                     \
            va_start(a, flags);                                                            \
            mode = (mode_t)va_arg(a, int);                                                 \
            va_end(a);                                                                     \
        }                                                                                  \
        const int fd = real(path, flags, mode);                                            \
        const int error = fd < 0 ? errno : 0;                                              \
        note(path, (flags & O_ACCMODE) != O_RDONLY, error);                                \
        errno = error ? error : errno;                                                     \
        return fd;                                                                         \
    }
OPEN(open)
OPEN(open64)

#define OPENAT(name)                                                                       \
    int name(int dir, const char *path, int flags, ...) {                                  \
        static int (*real)(int, const char *, int, ...);                                   \
        if (!real) real = (int (*)(int, const char *, int, ...))dlsym(RTLD_NEXT, #name);   \
        mode_t mode = 0;                                                                   \
        if (flags & (O_CREAT | O_TMPFILE)) {                                               \
            va_list a;                                                                     \
            va_start(a, flags);                                                            \
            mode = (mode_t)va_arg(a, int);                                                 \
            va_end(a);                                                                     \
        }                                                                                  \
        const int fd = real(dir, path, flags, mode);                                       \
        const int error = fd < 0 ? errno : 0;                                              \
        if (!(flags & O_DIRECTORY)) note(path, (flags & O_ACCMODE) != O_RDONLY, error);    \
        errno = error ? error : errno;                                                     \
        return fd;                                                                         \
    }
OPENAT(openat)
OPENAT(openat64)

#define FOPEN(name)                                                                        \
    FILE *name(const char *path, const char *mode) {                                       \
        static FILE *(*real)(const char *, const char *);                                  \
        if (!real) real = (FILE *(*)(const char *, const char *))dlsym(RTLD_NEXT, #name);  \
        FILE *const f = real(path, mode);                                                  \
        const int error = f ? 0 : errno;                                                   \
        note(path, mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')), error); \
        errno = error ? error : errno;                                                     \
        return f;                                                                          \
    }
FOPEN(fopen)
FOPEN(fopen64)
