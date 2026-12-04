/*
 * host.h - the host operating system under the runtime: Linux (x86-64, arm64) or macOS
 * (x86-64, arm64).  Included first by every runtime and xnskernel source.
 *
 * The runtime is written against Linux; on macOS the few Linux-only interfaces it uses
 * are provided here (memfd_create, the executable's path, the mount table, MSG_NOSIGNAL,
 * O_LARGEFILE, SIGPWR/SIGPOLL ...).  Everything else (POSIX, BSD sockets, SysV IPC,
 * mmap/mprotect, signals) is common to both.
 */
#ifndef GVX_HOST_H
#define GVX_HOST_H

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/mman.h>

#if defined(__APPLE__)
#define HOST_MACOS 1
#define RT_FILE_SHM 1           /* SysV shared memory as mapped files (sol_syscall.c) */
#include <sys/param.h>
#include <sys/mount.h>          /* statfs, getmntinfo */
#include <mach-o/dyld.h>        /* _NSGetExecutablePath */

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0          /* SIGPIPE is what Solaris raises too */
#endif
#ifndef O_LARGEFILE
#define O_LARGEFILE 0
#endif
#ifndef SIGPWR
#define SIGPWR 0                /* no such signal: never delivered */
#endif
#ifndef SIGPOLL
#define SIGPOLL SIGIO
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
/* struct stat's POSIX 2008 timestamp names */
#define st_atim st_atimespec
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec
#ifndef _SC_AVPHYS_PAGES
#define HOST_NO_AVPHYS 1
#endif

/* an anonymous, already-unlinked file */
static inline int memfd_create(const char *name, unsigned flags)
{
    (void)flags;
    char p[1024];
    const char *t = getenv("TMPDIR");
    snprintf(p, sizeof p, "%s/.gvx-%s-XXXXXX", t && *t ? t : "/tmp", name);
    int fd = mkstemp(p);
    if (fd >= 0) unlink(p);
    return fd;
}
#else
#define HOST_LINUX 1
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#endif

/* the key of a SysV IPC object (struct ipc_perm) */
#if defined(__APPLE__)
#define HOST_IPC_KEY(perm) ((perm)._key)
#else
#define HOST_IPC_KEY(perm) ((perm).__key)
#endif

/* the path of the running executable */
static inline int host_self_exe(char *buf, size_t n)
{
#if defined(__APPLE__)
    char tmp[4096];
    uint32_t sz = sizeof tmp;
    if (_NSGetExecutablePath(tmp, &sz) != 0) return -1;
    if (!realpath(tmp, buf)) { snprintf(buf, n, "%s", tmp); }
    return 0;
#else
    ssize_t r = readlink("/proc/self/exe", buf, n - 1);
    if (r <= 0) return -1;
    buf[r] = 0;
    return 0;
#endif
}

#endif
