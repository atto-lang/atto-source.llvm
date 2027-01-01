#pragma once

#include <string_view>
#include <unordered_set>

namespace oreslang {

// C library functions the native runtime calls. The runtime is linked into the
// same executable as the program, so a public source function of the same name
// would replace the library's. tests/runtime_libc_names.py compares this list
// with what the runtime objects actually import.
inline bool runtime_imports_libc_name(std::string_view name) {
    for (std::string_view family : {"pthread_", "sched_", "epoll_", "kqueue", "kevent"})
        if (name.substr(0, family.size()) == family) return true;
    static const std::unordered_set<std::string_view> names = {
        "abort", "accept", "accept4", "aligned_alloc", "atexit", "bind", "bzero", "calloc",
        "clock_gettime", "close", "closedir", "connect", "dlclose", "dlerror", "dlopen", "dlsym",
        "dup", "eventfd", "exit", "fclose", "fcntl", "fdopendir", "fflush", "flock", "fopen",
        "fprintf", "fputc", "fputs", "fread", "free", "fstat", "ftruncate", "fsync", "fwrite",
        "getentropy", "getenv", "geteuid", "getpeereid", "getpeername", "getpid", "getrandom",
        "getsockname", "getsockopt", "gettid", "getuid", "listen", "lstat", "malloc",
        "memchr", "memcmp", "memcpy", "memfd_create", "memmem", "memmove", "memset", "mkdir",
        "mkdirat", "mkdtemp", "mmap", "mprotect", "munmap", "nanosleep", "open", "openat",
        "pipe", "pipe2", "poll", "posix_memalign", "prctl", "pread", "printf", "putchar",
        "puts", "pwrite", "raise", "read", "readdir", "readv", "realloc", "recv", "recvmsg",
        "rename", "renameat", "rmdir", "send", "sendmsg", "setsockopt", "shutdown",
        "sigaction", "signal", "snprintf", "socket", "socketpair", "sscanf", "stat", "strchr",
        "strcmp", "strlen", "strncmp", "strnlen", "strrchr", "strstr", "strtol", "syscall",
        "sysconf", "time", "timespec_get", "unlink", "unlinkat", "vfprintf", "vsnprintf",
        "write", "writev"
    };
    return names.count(name) != 0;
}

}  // namespace oreslang
