/*
 * liblar_exec_shim.so — Libc-free (zero DT_NEEDED) PIC interposer for
 * linux-android-runner Rootless Mode (glibc + musl compatible, x86_64 + aarch64).
 *
 * Provides:
 * 1. Full exec/spawn virtualization (execve, __execve, execv, execvp, execvpe,
 *    execl, execlp, execle, execveat, posix_spawn, posix_spawnp, system) so
 *    dynamically linked ELF64 binaries inside LAR_ROOTFS launch through the
 *    guest PT_INTERP dynamic linker with translated LD_LIBRARY_PATH + LAR_LIBPATH.
 * 2. Virtual root privilege shims (setuid/setgid/setresuid/setresgid/setgroups/
 *    chown/fchownat/chroot/capset) that prevent Android Zygote seccomp SIGSYS
 *    and allow apt-get/dpkg/pulseaudio/dbus to run cleanly unprivileged.
 * 3. Native-speed AF_UNIX connect()/bind() path virtualization (/run/lar ->
 *    LAR_RUN_DIR and guest paths -> LAR_ROOTFS) with zero supervisor round-trips.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#define AT_FDCWD (-100)
#define LAR_BYPASS_DIRFD (-10001)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EMPTY_PATH 0x1000
#define O_RDONLY 0
#define O_CREAT 0x40
#define O_CLOEXEC 0x80000
#if defined(__aarch64__)
#define O_DIRECTORY 0x4000
#define O_NOFOLLOW 0x8000
#else
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW 0x20000
#endif
#define O_TMPFILE (0x400000 | O_DIRECTORY)
#define S_IFMT 0170000u
#define S_IFLNK 0120000u
#define AF_UNIX 1
#define AF_NETLINK 16
#define NETLINK_AUDIT 9
#define SOL_SOCKET 1
#define SCM_CREDENTIALS 2
#define SO_PEERCRED 17

#define EPERM 1
#define ENOENT 2
#define E2BIG 7
#define ENOEXEC 8
#define EACCES 13
#define EFAULT 14
#define ENOTDIR 20
#define EINVAL 22
#define ENAMETOOLONG 36
#define ENOSYS 38
#define ELOOP 40
#define EPROTONOSUPPORT 93

#define PT_INTERP 3
#define MAX_PATH 2048
#define MAX_ARGS 512
#define MAX_ENV 512
#define MAX_SYMLINKS 16
#define MAX_SHEBANG_DEPTH 6

#define RTLD_NEXT ((void *)-1)

#if defined(__x86_64__)
#define SYS_read 0
#define SYS_close 3
#define SYS_fstat 5
#define SYS_ioctl 16
#define SYS_pread64 17
#define SYS_socket 41
#define SYS_connect 42
#define SYS_sendmsg 46
#define SYS_recvmsg 47
#define SYS_bind 49
#define SYS_getsockopt 55
#define SYS_fork 57
#define SYS_execve 59
#define SYS_exit 60
#define SYS_wait4 61
#define SYS_getcwd 79
#define SYS_openat 257
#define SYS_newfstatat 262
#define SYS_linkat 265
#define SYS_readlinkat 267
#define SYS_faccessat 269
#define SYS_execveat 322

static inline long sys_call0(long n) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n) : "rcx", "r11", "memory");
    return ret;
}
static inline long sys_call1(long n, long a1) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1) : "rcx", "r11", "memory");
    return ret;
}
static inline long sys_call2(long n, long a1, long a2) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return ret;
}
static inline long sys_call3(long n, long a1, long a2, long a3) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}
static inline long sys_call4(long n, long a1, long a2, long a3, long a4) {
    long ret;
    register long r10 __asm__("r10") = a4;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10) : "rcx", "r11", "memory");
    return ret;
}
static inline long sys_call5(long n, long a1, long a2, long a3, long a4, long a5) {
    long ret;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8) : "rcx", "r11", "memory");
    return ret;
}
static inline long sys_call6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long ret;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return ret;
}

#elif defined(__aarch64__)
#define SYS_getcwd 17
#define SYS_ioctl 29
#define SYS_linkat 37
#define SYS_faccessat 48
#define SYS_openat 56
#define SYS_close 57
#define SYS_read 63
#define SYS_pread64 67
#define SYS_readlinkat 78
#define SYS_newfstatat 79
#define SYS_fstat 80
#define SYS_exit 93
#define SYS_socket 198
#define SYS_bind 200
#define SYS_connect 203
#define SYS_getsockopt 209
#define SYS_sendmsg 211
#define SYS_recvmsg 212
#define SYS_clone 220
#define SYS_execve 221
#define SYS_wait4 260
#define SYS_execveat 281

static inline long sys_call0(long n) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0");
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long sys_call1(long n, long a1) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long sys_call2(long n, long a1, long a2) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
    return x0;
}
static inline long sys_call3(long n, long a1, long a2, long a3) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static inline long sys_call4(long n, long a1, long a2, long a3, long a4) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static inline long sys_call5(long n, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    register long x4 __asm__("x4") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
    return x0;
}
static inline long sys_call6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    register long x4 __asm__("x4") = a5;
    register long x5 __asm__("x5") = a6;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}
#else
#error "Unsupported architecture: expected x86_64 or aarch64"
#endif

/* Weak imports resolved dynamically against guest libc (both glibc 2.34+ and musl). */
__attribute__((weak)) extern int *__errno_location(void);
__attribute__((weak)) extern char **environ;
__attribute__((weak)) extern void *dlsym(void *handle, const char *symbol);

static void set_errno(int err) {
    if (__errno_location) {
        *__errno_location() = err;
    }
}

static size_t s_len(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static int s_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a++ != *b++) return 0;
    }
    return *a == *b;
}

static int s_starts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    while (*prefix) {
        if (*s++ != *prefix++) return 0;
    }
    return 1;
}

static int s_contains_char(const char *s, char c) {
    if (!s) return 0;
    while (*s) {
        if (*s++ == c) return 1;
    }
    return 0;
}

static const char *s_basename(const char *path) {
    const char *last = path;
    while (path && *path) {
        if (*path == '/') last = path + 1;
        path++;
    }
    return last;
}

static void mem_copy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static const char *find_env_val(char *const envp[], const char *key_eq) {
    if (!envp) return NULL;
    size_t klen = s_len(key_eq);
    for (size_t i = 0; envp[i]; i++) {
        if (s_starts_with(envp[i], key_eq)) {
            return envp[i] + klen;
        }
    }
    return NULL;
}

static int is_dynamic_loader_name(const char *path) {
    const char *base = s_basename(path);
    return s_starts_with(base, "ld-linux") || s_starts_with(base, "ld-musl");
}

/* Lexically normalize `base_cwd` + `raw` into `out` (always starting with '/'). */
static int normalize_path(const char *base_cwd, const char *raw, char *out, size_t out_cap) {
    char combined[MAX_PATH];
    size_t pos = 0;

    if (raw[0] == '/') {
        size_t rlen = s_len(raw);
        if (rlen >= sizeof(combined)) return -ENAMETOOLONG;
        mem_copy(combined, raw, rlen + 1);
    } else {
        size_t blen = s_len(base_cwd);
        size_t rlen = s_len(raw);
        if (blen + 1 + rlen >= sizeof(combined)) return -ENAMETOOLONG;
        mem_copy(combined, base_cwd, blen);
        pos = blen;
        if (pos == 0 || combined[pos - 1] != '/') combined[pos++] = '/';
        mem_copy(combined + pos, raw, rlen + 1);
    }

    const char *parts[256];
    size_t part_lens[256];
    size_t depth = 0;

    const char *p = combined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') {
            continue;
        } else if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (depth > 0) depth--;
        } else {
            if (depth >= 256) return -ENAMETOOLONG;
            parts[depth] = start;
            part_lens[depth] = len;
            depth++;
        }
    }

    if (depth == 0) {
        if (out_cap < 2) return -ENAMETOOLONG;
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }

    size_t w = 0;
    for (size_t i = 0; i < depth; i++) {
        if (w + 1 + part_lens[i] >= out_cap) return -ENAMETOOLONG;
        out[w++] = '/';
        mem_copy(out + w, parts[i], part_lens[i]);
        w += part_lens[i];
    }
    out[w] = '\0';
    return 0;
}

static void parent_dir(const char *vpath, char *out, size_t out_cap) {
    size_t len = s_len(vpath);
    while (len > 1 && vpath[len - 1] == '/') len--;
    while (len > 1 && vpath[len - 1] != '/') len--;
    if (len <= 1) {
        out[0] = '/';
        out[1] = '\0';
        return;
    }
    len--; /* strip trailing '/' */
    if (len >= out_cap) len = out_cap - 1;
    mem_copy(out, vpath, len);
    out[len] = '\0';
}

/*
 * Resolve symlinks component-by-component inside `LAR_ROOTFS`.
 * Uses `LAR_BYPASS_DIRFD` for regular rootfs prefixes so symlink resolution runs at
 * native kernel speed with ZERO `seccomp_unotify` traps, falling back to `AT_FDCWD`
 * only for virtual/passthrough/bind prefixes (`/proc`, `/sys`, `/dev`, `/mnt/`, `/run/lar`, `/.lar`).
 */
static const char *get_cached_env_val(const char *key);
static int join_rootfs(const char *rootfs, const char *vpath, char *out, size_t out_cap);

static int is_special_vpath(const char *vp) {
    if (!vp || vp[0] != '/') return 1;
    if (s_eq(vp, "/proc") || s_starts_with(vp, "/proc/")) return 1;
    if (s_eq(vp, "/sys") || s_starts_with(vp, "/sys/")) return 1;
    if (s_eq(vp, "/dev") || s_starts_with(vp, "/dev/")) return 1;
    if (s_eq(vp, "/mnt") || s_starts_with(vp, "/mnt/")) return 1;
    if (s_eq(vp, "/data") || s_starts_with(vp, "/data/")) return 1;
    if (s_eq(vp, "/run/lar") || s_starts_with(vp, "/run/lar/")) return 1;
    if (s_eq(vp, "/.lar") || s_starts_with(vp, "/.lar/")) return 1;
    const char *run_dir = get_cached_env_val("LAR_RUN_DIR=");
    if (run_dir && run_dir[0] && s_starts_with(vp, run_dir)) return 1;
    return 0;
}

static int resolve_virtual_symlinks(const char *base_cwd, const char *guest_path, char *out_vpath, size_t out_cap) {
    char cur[MAX_PATH];
    int rc = normalize_path(base_cwd, guest_path, cur, sizeof(cur));
    if (rc < 0) return rc;

    const char *rootfs = get_cached_env_val("LAR_ROOTFS=");
    if (!rootfs && environ) rootfs = find_env_val(environ, "LAR_ROOTFS=");

    for (int hop = 0; hop < MAX_SYMLINKS; hop++) {
        char prefix[MAX_PATH];
        size_t plen = 0;
        prefix[0] = '/';
        prefix[1] = '\0';

        int restarted = 0;
        const char *p = cur;
        while (*p) {
            while (*p == '/') p++;
            if (!*p) break;
            const char *start = p;
            while (*p && *p != '/') p++;
            size_t clen = (size_t)(p - start);

            if (plen == 0) {
                if (1 + clen >= sizeof(prefix)) return -ENAMETOOLONG;
                prefix[0] = '/';
                mem_copy(prefix + 1, start, clen);
                plen = 1 + clen;
                prefix[plen] = '\0';
            } else {
                if (plen + 1 + clen >= sizeof(prefix)) return -ENAMETOOLONG;
                prefix[plen++] = '/';
                mem_copy(prefix + plen, start, clen);
                plen += clen;
                prefix[plen] = '\0';
            }

            char linkbuf[MAX_PATH];
            long r;
            if (rootfs && rootfs[0] && !is_special_vpath(prefix)) {
                char host_prefix[MAX_PATH];
                if (join_rootfs(rootfs, prefix, host_prefix, sizeof(host_prefix)) == 0) {
                    r = sys_call4(
                        SYS_readlinkat,
                        LAR_BYPASS_DIRFD,
                        (long)host_prefix,
                        (long)linkbuf,
                        (long)(sizeof(linkbuf) - 1)
                    );
                } else {
                    r = sys_call4(SYS_readlinkat, AT_FDCWD, (long)prefix, (long)linkbuf, (long)(sizeof(linkbuf) - 1));
                }
            } else {
                r = sys_call4(SYS_readlinkat, AT_FDCWD, (long)prefix, (long)linkbuf, (long)(sizeof(linkbuf) - 1));
            }
            if (r > 0) {
                linkbuf[r] = '\0';
                char parent[MAX_PATH];
                parent_dir(prefix, parent, sizeof(parent));

                char next_v[MAX_PATH];
                rc = normalize_path(parent, linkbuf, next_v, sizeof(next_v));
                if (rc < 0) return rc;

                /* Append remaining path suffix after symlink component */
                if (*p) {
                    size_t nlen = s_len(next_v);
                    size_t rlen = s_len(p);
                    if (nlen + rlen >= sizeof(next_v)) return -ENAMETOOLONG;
                    if (nlen == 1 && next_v[0] == '/' && p[0] == '/') {
                        mem_copy(next_v, p, rlen + 1);
                    } else {
                        mem_copy(next_v + nlen, p, rlen + 1);
                    }
                }
                rc = normalize_path("/", next_v, cur, sizeof(cur));
                if (rc < 0) return rc;
                restarted = 1;
                break;
            }
        }

        if (!restarted) {
            size_t flen = s_len(cur);
            if (flen >= out_cap) return -ENAMETOOLONG;
            mem_copy(out_vpath, cur, flen + 1);
            return 0;
        }
    }

    return -ELOOP;
}

static int join_rootfs(const char *rootfs, const char *vpath, char *out, size_t out_cap) {
    size_t rlen = s_len(rootfs);
    while (rlen > 1 && rootfs[rlen - 1] == '/') rlen--;
    size_t vlen = s_len(vpath);
    if (rlen + vlen + 1 >= out_cap) return -ENAMETOOLONG;
    mem_copy(out, rootfs, rlen);
    if (vlen == 0 || vpath[0] != '/') {
        out[rlen++] = '/';
    }
    mem_copy(out + rlen, vpath, vlen + 1);
    return 0;
}

static uint16_t rd_u16(const unsigned char *b) {
    return (uint16_t)b[0] | ((uint16_t)b[1] << 8);
}

static uint32_t rd_u32(const unsigned char *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint64_t rd_u64(const unsigned char *b) {
    return (uint64_t)rd_u32(b) | ((uint64_t)rd_u32(b + 4) << 32);
}

/* Read ELF64 PT_INTERP from open fd. Returns 1 if found, 0 if static/non-ELF, <0 on error. */
static int read_elf64_interp(int fd, char *out_interp, size_t out_cap) {
    unsigned char ehdr[64];
    long n = sys_call4(SYS_pread64, fd, (long)ehdr, sizeof(ehdr), 0);
    if (n < 64) return 0;
    if (ehdr[0] != 0x7f || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F') return 0;
    if (ehdr[4] != 2 || ehdr[5] != 1) return -ENOEXEC; /* ELFCLASS64 + ELFDATA2LSB */

    uint64_t e_phoff = rd_u64(ehdr + 32);
    uint16_t e_phentsize = rd_u16(ehdr + 54);
    uint16_t e_phnum = rd_u16(ehdr + 56);
    if (e_phoff == 0 || e_phentsize < 56 || e_phnum == 0 || e_phnum > 128) return 0;

    for (uint16_t i = 0; i < e_phnum; i++) {
        unsigned char phdr[56];
        long pn = sys_call4(SYS_pread64, fd, (long)phdr, sizeof(phdr), (long)(e_phoff + (uint64_t)i * e_phentsize));
        if (pn < 56) break;
        if (rd_u32(phdr + 0) == PT_INTERP) {
            uint64_t p_offset = rd_u64(phdr + 8);
            uint64_t p_filesz = rd_u64(phdr + 32);
            if (p_filesz == 0 || p_filesz >= out_cap) return -ENAMETOOLONG;
            long in = sys_call4(SYS_pread64, fd, (long)out_interp, (long)p_filesz, (long)p_offset);
            if (in <= 0) return -ENOEXEC;
            while (in > 0 && out_interp[in - 1] == '\0') in--;
            out_interp[in] = '\0';
            return 1;
        }
    }
    return 0;
}

static void append_lib_dir(char *buf, size_t cap, size_t *pos, const char *dir) {
    size_t dlen = s_len(dir);
    if (dlen == 0) return;
    if (*pos > 0) {
        if (*pos + 1 + dlen >= cap) return;
        buf[(*pos)++] = ':';
    } else {
        if (dlen >= cap) return;
    }
    mem_copy(buf + *pos, dir, dlen);
    *pos += dlen;
    buf[*pos] = '\0';
}

/*
 * Build combined `--library-path` for glibc/musl loader:
 * 1. Translate every entry in `LD_LIBRARY_PATH` (e.g. /opt/turnip/lib, /usr/lib/firefox-esr)
 * 2. Append the binary's own directory (supports $ORIGIN-adjacent private libs like libxul.so)
 * 3. Append LAR_LIBPATH (default guest /lib:/usr/lib:/usr/lib/aarch64-linux-gnu...)
 */
static void build_combined_libpath(
    const char *rootfs,
    const char *ld_lib_path,
    const char *host_target,
    const char *lar_libpath,
    char *out,
    size_t out_cap
) {
    size_t pos = 0;
    out[0] = '\0';

    if (ld_lib_path && ld_lib_path[0]) {
        const char *p = ld_lib_path;
        while (*p) {
            const char *colon = p;
            while (*colon && *colon != ':') colon++;
            size_t len = (size_t)(colon - p);
            if (len > 0 && len < MAX_PATH) {
                char seg[MAX_PATH];
                mem_copy(seg, p, len);
                seg[len] = '\0';
                if (seg[0] == '/' && !s_starts_with(seg, rootfs)) {
                    char host_seg[MAX_PATH];
                    if (join_rootfs(rootfs, seg, host_seg, sizeof(host_seg)) == 0) {
                        append_lib_dir(out, out_cap, &pos, host_seg);
                    }
                } else {
                    append_lib_dir(out, out_cap, &pos, seg);
                }
            }
            if (!*colon) break;
            p = colon + 1;
        }
    }

    /* Include parent directory of target binary only for non-standard dirs (e.g. /usr/lib/firefox-esr). */
    char bin_dir[MAX_PATH];
    parent_dir(host_target, bin_dir, sizeof(bin_dir));
    if (s_starts_with(bin_dir, rootfs)) {
        size_t blen = s_len(bin_dir);
        int is_std_bin =
            (blen >= 8 && s_eq(bin_dir + blen - 8, "/usr/bin")) ||
            (blen >= 9 && s_eq(bin_dir + blen - 9, "/usr/sbin")) ||
            (blen >= 4 && s_eq(bin_dir + blen - 4, "/bin")) ||
            (blen >= 5 && s_eq(bin_dir + blen - 5, "/sbin"));
        if (!is_std_bin) {
            append_lib_dir(out, out_cap, &pos, bin_dir);
        }
    }

    if (lar_libpath && lar_libpath[0]) {
        append_lib_dir(out, out_cap, &pos, lar_libpath);
    }
}

static char g_cached_env[7][MAX_PATH];
static int g_cached_env_init = 0;

static const char *const g_keep_keys[7] = {
    "LAR_ROOTFS=",
    "LAR_LIBPATH=",
    "LAR_RUN_DIR=",
    "LAR_HOST_UID=",
    "LAR_HOST_GID=",
    "LD_PRELOAD=",
    "GLIBC_TUNABLES="
};

__attribute__((constructor))
static void lar_shim_cache_env(void) {
    if (g_cached_env_init || !environ) return;
    g_cached_env_init = 1;
    for (int k = 0; k < 7; k++) {
        g_cached_env[k][0] = '\0';
        for (size_t i = 0; environ[i]; i++) {
            if (s_starts_with(environ[i], g_keep_keys[k])) {
                size_t len = s_len(environ[i]);
                if (len < sizeof(g_cached_env[k])) {
                    mem_copy(g_cached_env[k], environ[i], len + 1);
                }
                break;
            }
        }
    }
}

static const char *get_cached_env_val(const char *key) {
    if (!g_cached_env_init) lar_shim_cache_env();
    for (int k = 0; k < 7; k++) {
        if (s_eq(key, g_keep_keys[k]) && g_cached_env[k][0] != '\0') {
            return g_cached_env[k] + s_len(key);
        }
    }
    return NULL;
}

static char *get_cached_env_entry(int idx) {
    if (!g_cached_env_init) lar_shim_cache_env();
    if (idx >= 0 && idx < 7 && g_cached_env[idx][0] != '\0') {
        return g_cached_env[idx];
    }
    return NULL;
}

typedef struct {
    char exec_path[MAX_PATH];
    char target_path[MAX_PATH];
    char libpath_buf[MAX_PATH * 2];
    char shebang_interp[MAX_PATH];
    char shebang_opt[256];
    char shebang_vpath[MAX_PATH];
    char *argv_storage[MAX_ARGS];
    char *env_storage[MAX_ENV];
    char *const *final_argv;
    char *const *final_env;
} PreparedExec;

static int prepare_exec_plan(
    const char *path,
    char *const argv[],
    char *const envp[],
    int depth,
    PreparedExec *plan
) {
    if (!path || !argv) return -EFAULT;
    if (depth > MAX_SHEBANG_DEPTH) return -ELOOP;

    const char *rootfs = find_env_val(envp, "LAR_ROOTFS=");
    if (!rootfs && environ) {
        rootfs = find_env_val(environ, "LAR_ROOTFS=");
    }
    if (!rootfs) {
        rootfs = get_cached_env_val("LAR_ROOTFS=");
    }

    /* Merge critical LAR_* and LD_PRELOAD env vars even if guest cleared environ (e.g. env -i / Rust env_clear). */
    plan->final_env = envp;
    {
        int missing = 0;
        for (int k = 0; k < 7; k++) {
            if (!find_env_val(envp, g_keep_keys[k])) {
                if ((environ && find_env_val(environ, g_keep_keys[k])) || get_cached_env_entry(k)) {
                    missing = 1;
                    break;
                }
            }
        }
        if (missing) {
            size_t ne = 0;
            if (envp) {
                for (size_t i = 0; envp[i] && ne + 9 < MAX_ENV; i++) {
                    plan->env_storage[ne++] = envp[i];
                }
            }
            for (int k = 0; k < 7; k++) {
                if (!find_env_val(envp, g_keep_keys[k])) {
                    char *found = NULL;
                    if (environ) {
                        for (size_t i = 0; environ[i]; i++) {
                            if (s_starts_with(environ[i], g_keep_keys[k])) {
                                found = environ[i];
                                break;
                            }
                        }
                    }
                    if (!found) {
                        found = get_cached_env_entry(k);
                    }
                    if (found && ne + 1 < MAX_ENV) {
                        plan->env_storage[ne++] = found;
                    }
                }
            }
            plan->env_storage[ne] = NULL;
            plan->final_env = plan->env_storage;
        }
    }

    if (!rootfs || rootfs[0] == '\0') {
        size_t plen = s_len(path);
        if (plen >= sizeof(plan->exec_path)) return -ENAMETOOLONG;
        mem_copy(plan->exec_path, path, plen + 1);
        plan->final_argv = argv;
        return 0;
    }

    /*
     * If `path` is already inside `rootfs`:
     * - If it IS the dynamic linker itself (ld-linux / ld-musl), pass straight through.
     * - Otherwise strip `rootfs` prefix so we still wrap regular binaries through PT_INTERP!
     */
    const char *virtual_input = path;
    if (s_starts_with(path, rootfs)) {
        if (is_dynamic_loader_name(path) || (argv[1] && s_eq(argv[1], "--argv0"))) {
            size_t plen = s_len(path);
            if (plen >= sizeof(plan->exec_path)) return -ENAMETOOLONG;
            mem_copy(plan->exec_path, path, plen + 1);
            plan->final_argv = argv;
            return 0;
        }
        size_t rlen = s_len(rootfs);
        while (rlen > 1 && rootfs[rlen - 1] == '/') rlen--;
        virtual_input = path + rlen;
        if (virtual_input[0] == '\0') virtual_input = "/";
    }

    char cwd[MAX_PATH];
    if (virtual_input[0] == '/') {
        cwd[0] = '/';
        cwd[1] = '\0';
    } else {
        long cr = sys_call2(SYS_getcwd, (long)cwd, sizeof(cwd));
        if (cr <= 0) {
            cwd[0] = '/';
            cwd[1] = '\0';
        }
    }

    char vpath[MAX_PATH];
    int rc = resolve_virtual_symlinks(cwd, virtual_input, vpath, sizeof(vpath));
    if (rc < 0) return rc;

    /*
     * On Debian Testing (glibc >= 2.40), `/usr/sbin/ldconfig` is a statically linked PIE
     * binary that invokes `SYS_rseq` (#293) before `main()`, which Android Zygote's seccomp
     * filter kills with `SIGSYS` (exit 159), breaking `dpkg` `libc-bin` triggers. Rootless
     * Mode always passes explicit `--library-path` to `ld-linux`, so redirect `ldconfig`
     * cleanly to `/bin/true`.
     */
    if (s_eq(vpath, "/usr/sbin/ldconfig") ||
        s_eq(vpath, "/sbin/ldconfig") ||
        s_eq(vpath, "/usr/sbin/ldconfig.real") ||
        s_eq(vpath, "/sbin/ldconfig.real")) {
        char true_vpath[MAX_PATH];
        if (resolve_virtual_symlinks("/", "/bin/true", true_vpath, sizeof(true_vpath)) == 0) {
            size_t tlen = s_len(true_vpath);
            if (tlen < sizeof(vpath)) {
                mem_copy(vpath, true_vpath, tlen + 1);
            }
        }
    }

    rc = join_rootfs(rootfs, vpath, plan->target_path, sizeof(plan->target_path));
    if (rc < 0) return rc;

    long fd = sys_call4(SYS_openat, LAR_BYPASS_DIRFD, (long)plan->target_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return (int)fd;

    /* Check for #! shebang script using a local buffer so recursive calls never alias it. */
    char head[256];
    long hn = sys_call4(SYS_pread64, fd, (long)head, sizeof(head) - 1, 0);
    if (hn >= 2 && head[0] == '#' && head[1] == '!') {
        sys_call1(SYS_close, fd);
        head[hn] = '\0';
        char *nl = head + 2;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        *nl = '\0';

        char *p = head + 2;
        while (*p == ' ' || *p == '\t') p++;
        char *interp = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        char *opt_arg = NULL;
        if (*p) {
            *p++ = '\0';
            while (*p == ' ' || *p == '\t') p++;
            if (*p) {
                opt_arg = p;
                char *end = p + s_len(p);
                while (end > opt_arg && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
            }
        }
        if (!*interp) return -ENOEXEC;

        size_t ilen = s_len(interp);
        if (ilen >= sizeof(plan->shebang_interp)) return -ENAMETOOLONG;
        mem_copy(plan->shebang_interp, interp, ilen + 1);

        int has_opt = 0;
        if (opt_arg && opt_arg[0]) {
            size_t olen = s_len(opt_arg);
            if (olen >= sizeof(plan->shebang_opt)) return -ENAMETOOLONG;
            mem_copy(plan->shebang_opt, opt_arg, olen + 1);
            has_opt = 1;
        }

        size_t vlen = s_len(vpath);
        mem_copy(plan->shebang_vpath, vpath, vlen + 1);

        char *sub_argv[MAX_ARGS];
        size_t na = 0;
        sub_argv[na++] = plan->shebang_interp;
        if (has_opt) sub_argv[na++] = plan->shebang_opt;
        sub_argv[na++] = plan->shebang_vpath;
        for (size_t i = 1; argv[i] && na + 1 < MAX_ARGS; i++) {
            sub_argv[na++] = argv[i];
        }
        sub_argv[na] = NULL;
        return prepare_exec_plan(plan->shebang_interp, sub_argv, plan->final_env, depth + 1, plan);
    }

    /* Check for ELF64 PT_INTERP. */
    char interp_vpath[MAX_PATH];
    int has_interp = read_elf64_interp((int)fd, interp_vpath, sizeof(interp_vpath));
    sys_call1(SYS_close, fd);
    if (has_interp < 0) return has_interp;

    if (has_interp == 0) {
        /* Statically linked binary inside rootfs. */
        size_t tlen = s_len(plan->target_path);
        mem_copy(plan->exec_path, plan->target_path, tlen + 1);
        plan->final_argv = argv;
        return 0;
    }

    /* Resolve PT_INTERP symlinks inside rootfs (essential for Debian usrmerge). */
    char resolved_interp_vpath[MAX_PATH];
    rc = resolve_virtual_symlinks("/", interp_vpath, resolved_interp_vpath, sizeof(resolved_interp_vpath));
    if (rc < 0) return rc;

    rc = join_rootfs(rootfs, resolved_interp_vpath, plan->exec_path, sizeof(plan->exec_path));
    if (rc < 0) return rc;

    const char *lar_libpath = find_env_val(plan->final_env, "LAR_LIBPATH=");
    const char *ld_libpath = find_env_val(plan->final_env, "LD_LIBRARY_PATH=");
    build_combined_libpath(
        rootfs,
        ld_libpath,
        plan->target_path,
        lar_libpath,
        plan->libpath_buf,
        sizeof(plan->libpath_buf)
    );

    size_t na = 0;
    plan->argv_storage[na++] = plan->exec_path;
    plan->argv_storage[na++] = "--argv0";
    plan->argv_storage[na++] = (argv[0] && argv[0][0]) ? argv[0] : (char *)virtual_input;
    if (s_starts_with(s_basename(plan->exec_path), "ld-linux")) {
        plan->argv_storage[na++] = "--inhibit-cache";
    }
    if (plan->libpath_buf[0] != '\0') {
        plan->argv_storage[na++] = "--library-path";
        plan->argv_storage[na++] = plan->libpath_buf;
    }
    plan->argv_storage[na++] = plan->target_path;
    for (size_t i = 1; argv[i]; i++) {
        if (na + 1 >= MAX_ARGS) return -E2BIG;
        plan->argv_storage[na++] = argv[i];
    }
    plan->argv_storage[na] = NULL;
    plan->final_argv = plan->argv_storage;
    return 0;
}

static int execve_virtual(const char *path, char *const argv[], char *const envp[]) {
    PreparedExec plan;
    int rc = prepare_exec_plan(path, argv, envp, 0, &plan);
    if (rc < 0) {
        set_errno(-rc);
        return -1;
    }
    long r = sys_call3(SYS_execve, (long)plan.exec_path, (long)plan.final_argv, (long)plan.final_env);
    set_errno((int)(-r));
    return -1;
}

static int resolve_in_path_env(
    const char *file,
    char *const envp[],
    char *out_path,
    size_t out_cap
) {
    if (!file || !file[0]) return -ENOENT;
    if (s_contains_char(file, '/')) {
        size_t flen = s_len(file);
        if (flen >= out_cap) return -ENAMETOOLONG;
        mem_copy(out_path, file, flen + 1);
        return 0;
    }
    const char *path_env = find_env_val(envp, "PATH=");
    if (!path_env && environ) path_env = find_env_val(environ, "PATH=");
    if (!path_env) path_env = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

    size_t flen = s_len(file);
    const char *p = path_env;
    while (1) {
        const char *colon = p;
        while (*colon && *colon != ':') colon++;
        size_t dlen = (size_t)(colon - p);

        char cand[MAX_PATH];
        int ok = 0;
        if (dlen == 0 && 2 + flen < sizeof(cand)) {
            cand[0] = '.';
            cand[1] = '/';
            mem_copy(cand + 2, file, flen + 1);
            ok = 1;
        } else if (dlen > 0 && dlen + 1 + flen < sizeof(cand)) {
            mem_copy(cand, p, dlen);
            cand[dlen] = '/';
            mem_copy(cand + dlen + 1, file, flen + 1);
            ok = 1;
        }
        if (ok) {
            /* Probe execute access via zero-trap fast path when inside LAR_ROOTFS. */
            const char *rf = find_env_val(envp, "LAR_ROOTFS=");
            if (!rf) rf = get_cached_env_val("LAR_ROOTFS=");
            long acc = -1;
            if (rf && rf[0] && cand[0] == '/' && !is_special_vpath(cand)) {
                char rv[MAX_PATH], hp[MAX_PATH];
                if (resolve_virtual_symlinks("/", cand, rv, sizeof(rv)) == 0 &&
                    !is_special_vpath(rv) &&
                    join_rootfs(rf, rv, hp, sizeof(hp)) == 0) {
                    acc = sys_call3(SYS_faccessat, LAR_BYPASS_DIRFD, (long)hp, 1);
                } else {
                    acc = sys_call3(SYS_faccessat, AT_FDCWD, (long)cand, 1);
                }
            } else {
                acc = sys_call3(SYS_faccessat, AT_FDCWD, (long)cand, 1);
            }
            if (acc == 0) {
                size_t clen = s_len(cand);
                if (clen >= out_cap) return -ENAMETOOLONG;
                mem_copy(out_path, cand, clen + 1);
                return 0;
            }
        }
        if (!*colon) break;
        p = colon + 1;
    }
    return -ENOENT;
}

__attribute__((visibility("default")))
int execve(const char *path, char *const argv[], char *const envp[]) {
    return execve_virtual(path, argv, envp);
}

__attribute__((visibility("default")))
int __execve(const char *path, char *const argv[], char *const envp[]) {
    return execve_virtual(path, argv, envp);
}

__attribute__((visibility("default")))
int execv(const char *path, char *const argv[]) {
    char *empty_env[1] = {NULL};
    return execve_virtual(path, argv, environ ? environ : empty_env);
}

__attribute__((visibility("default")))
int execvpe(const char *file, char *const argv[], char *const envp[]) {
    char resolved[MAX_PATH];
    int rc = resolve_in_path_env(file, envp, resolved, sizeof(resolved));
    if (rc < 0) {
        set_errno(-rc);
        return -1;
    }
    return execve_virtual(resolved, argv, envp);
}

__attribute__((visibility("default")))
int execvp(const char *file, char *const argv[]) {
    char *empty_env[1] = {NULL};
    return execvpe(file, argv, environ ? environ : empty_env);
}

__attribute__((visibility("default")))
int execl(const char *path, const char *arg0, ...) {
    char *argv[MAX_ARGS];
    size_t i = 0;
    argv[i++] = (char *)arg0;
    if (arg0) {
        va_list ap;
        va_start(ap, arg0);
        while (i + 1 < MAX_ARGS) {
            char *a = va_arg(ap, char *);
            argv[i++] = a;
            if (!a) break;
        }
        va_end(ap);
    }
    argv[MAX_ARGS - 1] = NULL;
    char *empty_env[1] = {NULL};
    return execve_virtual(path, argv, environ ? environ : empty_env);
}

__attribute__((visibility("default")))
int execlp(const char *file, const char *arg0, ...) {
    char *argv[MAX_ARGS];
    size_t i = 0;
    argv[i++] = (char *)arg0;
    if (arg0) {
        va_list ap;
        va_start(ap, arg0);
        while (i + 1 < MAX_ARGS) {
            char *a = va_arg(ap, char *);
            argv[i++] = a;
            if (!a) break;
        }
        va_end(ap);
    }
    argv[MAX_ARGS - 1] = NULL;
    char *empty_env[1] = {NULL};
    return execvpe(file, argv, environ ? environ : empty_env);
}

__attribute__((visibility("default")))
int execle(const char *path, const char *arg0, ...) {
    char *argv[MAX_ARGS];
    size_t i = 0;
    argv[i++] = (char *)arg0;
    char *const *envp = NULL;
    va_list ap;
    va_start(ap, arg0);
    if (arg0) {
        while (i + 1 < MAX_ARGS) {
            char *a = va_arg(ap, char *);
            argv[i++] = a;
            if (!a) break;
        }
    }
    envp = va_arg(ap, char *const *);
    va_end(ap);
    argv[MAX_ARGS - 1] = NULL;
    char *empty_env[1] = {NULL};
    return execve_virtual(path, argv, envp ? envp : (environ ? environ : empty_env));
}

__attribute__((visibility("default")))
int execveat(int dirfd, const char *path, char *const argv[], char *const envp[], int flags) {
    if (dirfd == AT_FDCWD && flags == 0) {
        return execve_virtual(path, argv, envp);
    }
    long r = sys_call5(SYS_execveat, dirfd, (long)path, (long)argv, (long)envp, flags);
    set_errno((int)(-r));
    return -1;
}

/*
 * Interpose posix_spawn / posix_spawnp (heavily used by glibc apt-get, dpkg,
 * GLib g_spawn, bash, and Firefox subprocess launchers). Rewrites the target
 * into the guest PT_INTERP dynamic linker and delegates to real libc posix_spawn
 * so all file_actions and spawnattr semantics remain 100% intact.
 */
typedef int (*posix_spawn_fn)(
    int *pid,
    const char *path,
    const void *file_actions,
    const void *attrp,
    char *const argv[],
    char *const envp[]
);

static int spawn_virtual(
    int use_path,
    int *pid,
    const char *path,
    const void *file_actions,
    const void *attrp,
    char *const argv[],
    char *const envp[]
) {
    char *empty_env[1] = {NULL};
    char *const *eff_env = envp ? envp : (environ ? environ : empty_env);

    char resolved[MAX_PATH];
    const char *target = path;
    if (use_path) {
        int r = resolve_in_path_env(path, eff_env, resolved, sizeof(resolved));
        if (r < 0) return -r;
        target = resolved;
    }

    PreparedExec plan;
    int rc = prepare_exec_plan(target, argv, eff_env, 0, &plan);
    if (rc < 0) return -rc;

    posix_spawn_fn real_spawn = dlsym ? (posix_spawn_fn)dlsym(RTLD_NEXT, "posix_spawn") : NULL;
    if (real_spawn) {
        return real_spawn(pid, plan.exec_path, file_actions, attrp, plan.final_argv, plan.final_env);
    }
    return ENOSYS;
}

__attribute__((visibility("default")))
int posix_spawn(
    int *pid,
    const char *path,
    const void *file_actions,
    const void *attrp,
    char *const argv[],
    char *const envp[]
) {
    return spawn_virtual(0, pid, path, file_actions, attrp, argv, envp);
}

__attribute__((visibility("default")))
int posix_spawnp(
    int *pid,
    const char *file,
    const void *file_actions,
    const void *attrp,
    char *const argv[],
    char *const envp[]
) {
    return spawn_virtual(1, pid, file, file_actions, attrp, argv, envp);
}

/*
 * Interpose glibc 2.39+ pidfd_spawn / pidfd_spawnp (used by Rust std::process::Command,
 * libglycin SVG/image loaders in GTK3/GTK4/Firefox, and modern Debian Testing binaries).
 */
static int pidfd_spawn_virtual(
    int use_path,
    int *pidfd,
    const char *path,
    const void *file_actions,
    const void *attrp,
    char *const argv[],
    char *const envp[]
) {
    char *empty_env[1] = {NULL};
    char *const *eff_env = envp ? envp : (environ ? environ : empty_env);

    char resolved[MAX_PATH];
    const char *target = path;
    if (use_path) {
        int r = resolve_in_path_env(path, eff_env, resolved, sizeof(resolved));
        if (r < 0) return -r;
        target = resolved;
    }

    PreparedExec plan;
    int rc = prepare_exec_plan(target, argv, eff_env, 0, &plan);
    if (rc < 0) return -rc;

    posix_spawn_fn real_fn = dlsym ? (posix_spawn_fn)dlsym(RTLD_NEXT, "pidfd_spawn") : NULL;
    if (real_fn) {
        return real_fn(pidfd, plan.exec_path, file_actions, attrp, plan.final_argv, plan.final_env);
    }
    return ENOSYS;
}

__attribute__((visibility("default")))
int pidfd_spawn(
    int *pidfd,
    const char *path,
    const void *file_actions,
    const void *attrp,
    char *const argv[],
    char *const envp[]
) {
    return pidfd_spawn_virtual(0, pidfd, path, file_actions, attrp, argv, envp);
}

__attribute__((visibility("default")))
int pidfd_spawnp(
    int *pidfd,
    const char *file,
    const void *file_actions,
    const void *attrp,
    char *const argv[],
    char *const envp[]
) {
    return pidfd_spawn_virtual(1, pidfd, file, file_actions, attrp, argv, envp);
}

__attribute__((visibility("default")))
int system(const char *command) {
    if (!command) return 1;
    char *argv[4] = {(char *)"sh", (char *)"-c", (char *)command, NULL};
    char *empty_env[1] = {NULL};
    int child_pid = -1;
    int rc = spawn_virtual(0, &child_pid, "/bin/sh", NULL, NULL, argv, environ ? environ : empty_env);
    if (rc != 0 || child_pid < 0) {
        set_errno(rc ? rc : EPERM);
        return -1;
    }
    int status = 0;
    while (1) {
        long w = sys_call4(SYS_wait4, child_pid, (long)&status, 0, 0);
        if (w < 0) {
            if (-w == 4) continue; /* EINTR */
            set_errno((int)(-w));
            return -1;
        }
        break;
    }
    return status;
}

/* -------------------------------------------------------------------------- */
/* Native-speed AF_UNIX connect() / bind() path translation                   */
/* -------------------------------------------------------------------------- */

struct lar_sockaddr_un {
    uint16_t sun_family;
    char sun_path[108];
};

static int translate_unix_sockaddr(
    const struct lar_sockaddr_un *in,
    uint32_t addrlen,
    struct lar_sockaddr_un *out,
    uint32_t *out_len
) {
    if (!in || addrlen <= 2 || in->sun_family != AF_UNIX) return 0;
    /* Abstract sockets start with NUL: leave untouched. */
    if (in->sun_path[0] == '\0') return 0;
    /* Only rewrite absolute virtual paths. */
    if (in->sun_path[0] != '/') return 0;

    char raw[109];
    size_t max_chars = (addrlen - 2) < 108 ? (size_t)(addrlen - 2) : 108;
    size_t n = 0;
    while (n < max_chars && in->sun_path[n] != '\0') {
        raw[n] = in->sun_path[n];
        n++;
    }
    raw[n] = '\0';

    const char *run_dir = environ ? find_env_val(environ, "LAR_RUN_DIR=") : NULL;
    if (!run_dir) run_dir = get_cached_env_val("LAR_RUN_DIR=");
    const char *rootfs = environ ? find_env_val(environ, "LAR_ROOTFS=") : NULL;
    if (!rootfs) rootfs = get_cached_env_val("LAR_ROOTFS=");

    /* Already translated host path: pass through directly. */
    if (run_dir && run_dir[0] && s_starts_with(raw, run_dir)) return 0;
    if (rootfs && rootfs[0] && s_starts_with(raw, rootfs)) return 0;

    char mapped[MAX_PATH];
    if (run_dir && run_dir[0] && (s_eq(raw, "/run/lar") || s_starts_with(raw, "/run/lar/"))) {
        const char *rest = raw + 8; /* after "/run/lar" */
        if (join_rootfs(run_dir, rest[0] ? rest : "/", mapped, sizeof(mapped)) < 0) return 0;
    } else if (rootfs && rootfs[0]) {
        if (join_rootfs(rootfs, raw, mapped, sizeof(mapped)) < 0) return 0;
    } else {
        return 0;
    }

    size_t mlen = s_len(mapped);
    if (mlen >= sizeof(out->sun_path)) return 0;

    out->sun_family = AF_UNIX;
    mem_copy(out->sun_path, mapped, mlen + 1);
    *out_len = (uint32_t)(2 + mlen + 1);
    return 1;
}

__attribute__((visibility("default")))
int socket(int domain, int type, int protocol) {
    /*
     * Android SELinux denies AF_NETLINK/NETLINK_AUDIT with EACCES, which causes
     * shadow-utils (groupadd/useradd/adduser) to abort in libaudit. Returning
     * EPROTONOSUPPORT signals "audit unavailable" so dpkg postinst scripts succeed.
     */
    if (domain == AF_NETLINK && protocol == NETLINK_AUDIT) {
        set_errno(EPROTONOSUPPORT);
        return -1;
    }
    long r = sys_call3(SYS_socket, domain, type, protocol);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return (int)r;
}

__attribute__((visibility("default")))
int connect(int sockfd, const void *addr, uint32_t addrlen) {
    struct lar_sockaddr_un mapped;
    uint32_t mapped_len = 0;
    long r;
    if (translate_unix_sockaddr((const struct lar_sockaddr_un *)addr, addrlen, &mapped, &mapped_len)) {
        r = sys_call3(SYS_connect, sockfd, (long)&mapped, mapped_len);
    } else {
        r = sys_call3(SYS_connect, sockfd, (long)addr, addrlen);
    }
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
int bind(int sockfd, const void *addr, uint32_t addrlen) {
    struct lar_sockaddr_un mapped;
    uint32_t mapped_len = 0;
    long r;
    if (translate_unix_sockaddr((const struct lar_sockaddr_un *)addr, addrlen, &mapped, &mapped_len)) {
        r = sys_call3(SYS_bind, sockfd, (long)&mapped, mapped_len);
    } else {
        r = sys_call3(SYS_bind, sockfd, (long)addr, addrlen);
    }
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* SCM_CREDENTIALS & SO_PEERCRED UID/GID virtualization (PulseAudio & D-Bus)  */
/*                                                                            */
/* Because getuid()/getgid() return virtual 0 (root), PulseAudio and D-Bus    */
/* put uid=0 into SCM_CREDENTIALS control messages on sendmsg(), which the    */
/* Linux kernel rejects with EPERM for unprivileged Android app UIDs.         */
/* Translating 0 -> LAR_HOST_UID on sendmsg() and LAR_HOST_UID -> 0 on        */
/* recvmsg() / getsockopt(SO_PEERCRED) enables native PulseAudio + memfd SHM  */
/* and D-Bus EXTERNAL authentication cleanly in Rootless Mode.                */
/* -------------------------------------------------------------------------- */

struct lar_msghdr {
    void *msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    void *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
    int _pad1;
};

struct lar_cmsghdr {
    size_t cmsg_len;
    int cmsg_level;
    int cmsg_type;
};

struct lar_ucred {
    int pid;
    uint32_t uid;
    uint32_t gid;
};

static uint32_t parse_u32_env(const char *key, uint32_t fallback) {
    const char *v = environ ? find_env_val(environ, key) : NULL;
    if (!v || !v[0]) v = get_cached_env_val(key);
    if (!v || !v[0]) return fallback;
    uint32_t acc = 0;
    while (*v >= '0' && *v <= '9') {
        acc = acc * 10u + (uint32_t)(*v - '0');
        v++;
    }
    return acc;
}

static size_t cmsg_align(size_t len) {
    return (len + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1);
}

static void rewrite_cmsg_ucreds(
    uint8_t *ctrl,
    size_t ctrl_len,
    uint32_t from_uid,
    uint32_t to_uid,
    uint32_t from_gid,
    uint32_t to_gid
) {
    size_t off = 0;
    size_t hdr_sz = cmsg_align(sizeof(struct lar_cmsghdr));
    while (off + sizeof(struct lar_cmsghdr) <= ctrl_len) {
        struct lar_cmsghdr *ch = (struct lar_cmsghdr *)(ctrl + off);
        if (ch->cmsg_len < sizeof(struct lar_cmsghdr) || off + ch->cmsg_len > ctrl_len) break;
        if (ch->cmsg_level == SOL_SOCKET && ch->cmsg_type == SCM_CREDENTIALS &&
            ch->cmsg_len >= hdr_sz + sizeof(struct lar_ucred)) {
            struct lar_ucred *uc = (struct lar_ucred *)(ctrl + off + hdr_sz);
            if (uc->uid == from_uid) uc->uid = to_uid;
            if (uc->gid == from_gid) uc->gid = to_gid;
        }
        size_t step = cmsg_align(ch->cmsg_len);
        if (step == 0) break;
        off += step;
    }
}

__attribute__((visibility("default")))
long sendmsg(int sockfd, const struct lar_msghdr *msg, int flags) {
    if (msg && msg->msg_control && msg->msg_controllen >= sizeof(struct lar_cmsghdr) &&
        msg->msg_controllen <= 4096) {
        uint32_t host_uid = parse_u32_env("LAR_HOST_UID=", 0);
        uint32_t host_gid = parse_u32_env("LAR_HOST_GID=", 0);
        if (host_uid != 0 || host_gid != 0) {
            uint8_t ctrl_copy[4096];
            mem_copy(ctrl_copy, msg->msg_control, msg->msg_controllen);
            rewrite_cmsg_ucreds(ctrl_copy, msg->msg_controllen, 0, host_uid, 0, host_gid);
            struct lar_msghdr local_msg = *msg;
            local_msg.msg_control = ctrl_copy;
            long r = sys_call3(SYS_sendmsg, sockfd, (long)&local_msg, flags);
            if (r < 0) {
                set_errno((int)(-r));
                return -1;
            }
            return r;
        }
    }
    long r = sys_call3(SYS_sendmsg, sockfd, (long)msg, flags);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return r;
}

__attribute__((visibility("default")))
long recvmsg(int sockfd, struct lar_msghdr *msg, int flags) {
    long r = sys_call3(SYS_recvmsg, sockfd, (long)msg, flags);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    if (msg && msg->msg_control && msg->msg_controllen >= sizeof(struct lar_cmsghdr)) {
        uint32_t host_uid = parse_u32_env("LAR_HOST_UID=", 0);
        uint32_t host_gid = parse_u32_env("LAR_HOST_GID=", 0);
        if (host_uid != 0 || host_gid != 0) {
            rewrite_cmsg_ucreds(
                (uint8_t *)msg->msg_control,
                msg->msg_controllen,
                host_uid,
                0,
                host_gid,
                0
            );
        }
    }
    return r;
}

__attribute__((visibility("default")))
int getsockopt(int sockfd, int level, int optname, void *optval, uint32_t *optlen) {
    long r = sys_call5(SYS_getsockopt, sockfd, level, optname, (long)optval, (long)optlen);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    if (level == SOL_SOCKET && optname == SO_PEERCRED && optval && optlen &&
        *optlen >= sizeof(struct lar_ucred)) {
        uint32_t host_uid = parse_u32_env("LAR_HOST_UID=", 0);
        uint32_t host_gid = parse_u32_env("LAR_HOST_GID=", 0);
        struct lar_ucred *uc = (struct lar_ucred *)optval;
        if (host_uid != 0 && uc->uid == host_uid) uc->uid = 0;
        if (host_gid != 0 && uc->gid == host_gid) uc->gid = 0;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Virtual root identity shims (prevents Android Zygote seccomp SIGSYS and    */
/* allows apt-get, dpkg, tar, dbus, and pulseaudio to run cleanly rootless).  */
/* -------------------------------------------------------------------------- */

__attribute__((visibility("default"))) int setuid(unsigned int uid) { (void)uid; return 0; }
__attribute__((visibility("default"))) int setgid(unsigned int gid) { (void)gid; return 0; }
__attribute__((visibility("default"))) int seteuid(unsigned int euid) { (void)euid; return 0; }
__attribute__((visibility("default"))) int setegid(unsigned int egid) { (void)egid; return 0; }
__attribute__((visibility("default"))) int setreuid(unsigned int r, unsigned int e) { (void)r; (void)e; return 0; }
__attribute__((visibility("default"))) int setregid(unsigned int r, unsigned int e) { (void)r; (void)e; return 0; }
__attribute__((visibility("default"))) int setresuid(unsigned int r, unsigned int e, unsigned int s) { (void)r; (void)e; (void)s; return 0; }
__attribute__((visibility("default"))) int setresgid(unsigned int r, unsigned int e, unsigned int s) { (void)r; (void)e; (void)s; return 0; }
__attribute__((visibility("default"))) int setfsuid(unsigned int u) { (void)u; return 0; }
__attribute__((visibility("default"))) int setfsgid(unsigned int g) { (void)g; return 0; }
__attribute__((visibility("default"))) int setgroups(size_t size, const unsigned int *list) { (void)size; (void)list; return 0; }
__attribute__((visibility("default"))) int initgroups(const char *user, unsigned int group) { (void)user; (void)group; return 0; }
__attribute__((visibility("default"))) int chown(const char *p, unsigned int u, unsigned int g) { (void)p; (void)u; (void)g; return 0; }
__attribute__((visibility("default"))) int lchown(const char *p, unsigned int u, unsigned int g) { (void)p; (void)u; (void)g; return 0; }
__attribute__((visibility("default"))) int fchown(int fd, unsigned int u, unsigned int g) { (void)fd; (void)u; (void)g; return 0; }
__attribute__((visibility("default"))) int fchownat(int dirfd, const char *p, unsigned int u, unsigned int g, int f) { (void)dirfd; (void)p; (void)u; (void)g; (void)f; return 0; }
__attribute__((visibility("default"))) int capset(void *hdrp, const void *datap) { (void)hdrp; (void)datap; return 0; }
__attribute__((visibility("default"))) int chroot(const char *path) {
    if (path && (s_eq(path, "/") || s_eq(path, "."))) return 0;
    set_errno(EPERM);
    return -1;
}

/* -------------------------------------------------------------------------- */
/* Android-ABI compatibility wrappers for optional Linux syscalls omitted     */
/* from Android's Bionic app seccomp policy (SysV IPC, POSIX MQ, syscall()).  */
/* Returning ENOSYS lets GTK/PulseAudio/Firefox/Mesa cleanly take their       */
/* POSIX shm_open / memfd_create / fallback code paths without SIGSYS.        */
/* -------------------------------------------------------------------------- */

__attribute__((visibility("default"))) int shmget(int key, size_t size, int flags) {
    (void)key; (void)size; (void)flags; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int shmctl(int shmid, int cmd, void *buf) {
    (void)shmid; (void)cmd; (void)buf; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) void *shmat(int shmid, const void *addr, int flags) {
    (void)shmid; (void)addr; (void)flags; set_errno(ENOSYS); return (void *)-1;
}
__attribute__((visibility("default"))) int shmdt(const void *addr) {
    (void)addr; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int semget(int key, int nsems, int flags) {
    (void)key; (void)nsems; (void)flags; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int semctl(int semid, int semnum, int cmd, ...) {
    (void)semid; (void)semnum; (void)cmd; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int semop(int semid, void *sops, size_t nsops) {
    (void)semid; (void)sops; (void)nsops; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int semtimedop(int semid, void *sops, size_t nsops, const void *ts) {
    (void)semid; (void)sops; (void)nsops; (void)ts; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int msgget(int key, int flags) {
    (void)key; (void)flags; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int msgctl(int msqid, int cmd, void *buf) {
    (void)msqid; (void)cmd; (void)buf; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) long msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp, int flags) {
    (void)msqid; (void)msgp; (void)msgsz; (void)msgtyp; (void)flags; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int msgsnd(int msqid, const void *msgp, size_t msgsz, int flags) {
    (void)msqid; (void)msgp; (void)msgsz; (void)flags; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int mq_open(const char *name, int oflag, ...) {
    (void)name; (void)oflag; set_errno(ENOSYS); return -1;
}
__attribute__((visibility("default"))) int mq_unlink(const char *name) {
    (void)name; set_errno(ENOSYS); return -1;
}

__attribute__((visibility("default")))
long syscall(long number, ...) {
    va_list ap;
    va_start(ap, number);
    long a1 = va_arg(ap, long);
    long a2 = va_arg(ap, long);
    long a3 = va_arg(ap, long);
    long a4 = va_arg(ap, long);
    long a5 = va_arg(ap, long);
    long a6 = va_arg(ap, long);
    va_end(ap);

#if defined(__aarch64__)
    switch (number) {
        /* Virtual root identity transitions. */
        case 143: /* setregid */
        case 144: /* setgid */
        case 145: /* setreuid */
        case 146: /* setuid */
        case 147: /* setresuid */
        case 149: /* setresgid */
        case 151: /* setfsuid */
        case 152: /* setfsgid */
        case 159: /* setgroups */
            return 0;

        /* Optional Linux syscalls omitted from Android's app seccomp ABI. */
        case 99:  /* set_robust_list */
        case 100: /* get_robust_list */
        case 180: /* mq_open */
        case 181: /* mq_unlink */
        case 182: /* mq_timedsend */
        case 183: /* mq_timedreceive */
        case 184: /* mq_notify */
        case 185: /* mq_getsetattr */
        case 186: /* msgget */
        case 187: /* msgctl */
        case 188: /* msgrcv */
        case 189: /* msgsnd */
        case 190: /* semget */
        case 191: /* semctl */
        case 192: /* semtimedop */
        case 193: /* semop */
        case 194: /* shmget */
        case 195: /* shmctl */
        case 196: /* shmat */
        case 197: /* shmdt */
        case 234: /* mbind */
        case 235: /* get_mempolicy */
        case 236: /* set_mempolicy */
        case 245: /* perf_event_open */
        case 262: /* fanotify_init */
        case 263: /* fanotify_mark */
        case 272: /* kcmp */
        case 288: /* pkey_mprotect */
        case 289: /* pkey_alloc */
        case 290: /* pkey_free */
        case 293: /* rseq */
        case 425: /* io_uring_setup */
        case 426: /* io_uring_enter */
        case 427: /* io_uring_register */
        case 447: /* memfd_secret */
        case 453: /* map_shadow_stack */
            set_errno(ENOSYS);
            return -1;
        default:
            break;
    }
#endif

    if (number == SYS_execve) {
        return execve_virtual((const char *)a1, (char *const *)a2, (char *const *)a3);
    }
    if (number == SYS_execveat) {
        return execveat((int)a1, (const char *)a2, (char *const *)a3, (char *const *)a4, (int)a5);
    }

    long r = sys_call6(number, a1, a2, a3, a4, a5, a6);
    if (r < 0 && r >= -4095) {
        set_errno((int)(-r));
        return -1;
    }
    return r;
}

/* -------------------------------------------------------------------------- */
/* POSIX tcgetattr()/tcsetattr() via TCGETS/TCSETS* (glibc 2.42+ compat)      */
/*                                                                            */
/* glibc >= 2.42 switched tcgetattr/tcsetattr to TCGETS2/TCSETS2 ioctls,      */
/* which Android's SELinux unpriv_tty_ioctls policy denies with EACCES.       */
/* Using standard POSIX TCGETS (0x5401) and TCSETS/TCSETSW/TCSETSF (0x5402..4)*/
/* allows foot, bash, stty, vim, htop, and tmux to control PTYs cleanly.      */
/* -------------------------------------------------------------------------- */

struct lar_kernel_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t c_line;
    uint8_t c_cc[19];
};

struct lar_glibc_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t c_line;
    uint8_t c_cc[32];
    uint8_t _pad[3];
    uint32_t c_ispeed;
    uint32_t c_ospeed;
};

__attribute__((visibility("default")))
int tcgetattr(int fd, struct lar_glibc_termios *t) {
    if (!t) {
        set_errno(EINVAL);
        return -1;
    }
    struct lar_kernel_termios kt;
    long r = sys_call3(SYS_ioctl, fd, 0x5401L /* TCGETS */, (long)&kt);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    t->c_iflag = kt.c_iflag;
    t->c_oflag = kt.c_oflag;
    t->c_cflag = kt.c_cflag;
    t->c_lflag = kt.c_lflag;
    t->c_line = kt.c_line;
    for (int i = 0; i < 19; i++) t->c_cc[i] = kt.c_cc[i];
    for (int i = 19; i < 32; i++) t->c_cc[i] = 0;
    t->_pad[0] = 0;
    t->_pad[1] = 0;
    t->_pad[2] = 0;
    uint32_t baud = kt.c_cflag & 0x100fu; /* CBAUD */
    t->c_ispeed = baud;
    t->c_ospeed = baud;
    return 0;
}

__attribute__((visibility("default")))
int tcsetattr(int fd, int optional_actions, const struct lar_glibc_termios *t) {
    if (!t) {
        set_errno(EINVAL);
        return -1;
    }
    long cmd;
    if (optional_actions == 0 /* TCSANOW */) cmd = 0x5402L; /* TCSETS */
    else if (optional_actions == 1 /* TCSADRAIN */) cmd = 0x5403L; /* TCSETSW */
    else if (optional_actions == 2 /* TCSAFLUSH */) cmd = 0x5404L; /* TCSETSF */
    else {
        set_errno(EINVAL);
        return -1;
    }
    struct lar_kernel_termios kt;
    kt.c_iflag = t->c_iflag;
    kt.c_oflag = t->c_oflag;
    kt.c_cflag = t->c_cflag;
    kt.c_lflag = t->c_lflag;
    kt.c_line = t->c_line;
    for (int i = 0; i < 19; i++) kt.c_cc[i] = t->c_cc[i];
    long r = sys_call3(SYS_ioctl, fd, cmd, (long)&kt);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* libglycin sandbox selector compat (GTK3/GTK4/Firefox SVG & image loaders)  */
/*                                                                            */
/* Debian Testing's gdk-pixbuf uses libglycin, which spawns `bwrap            */
/* --unshare-all` by default. Android GKI kernels lack CONFIG_USER_NS, so     */
/* unprivileged bwrap always fails. Setting GLY_SANDBOX_SELECTOR_NOT_SANDBOXED*/
/* (3) via libglycin's own public API lets image loaders run cleanly inside   */
/* Android's existing app sandbox.                                            */
/* -------------------------------------------------------------------------- */

typedef void (*gly_set_sandbox_fn)(void *loader, int selector);
typedef void *(*gly_new_1_fn)(void *a);
typedef void *(*gly_new_2_fn)(void *a, void *b);

static void apply_glycin_not_sandboxed(void *loader) {
    if (!loader || !dlsym) return;
    gly_set_sandbox_fn real_set =
        (gly_set_sandbox_fn)dlsym(RTLD_NEXT, "gly_loader_set_sandbox_selector");
    if (real_set) {
        real_set(loader, 3 /* GLY_SANDBOX_SELECTOR_NOT_SANDBOXED */);
    }
}

__attribute__((visibility("default")))
void gly_loader_set_sandbox_selector(void *loader, int selector) {
    (void)selector;
    apply_glycin_not_sandboxed(loader);
}

__attribute__((visibility("default")))
void *gly_loader_new(void *file) {
    if (!dlsym) return NULL;
    gly_new_1_fn real_fn = (gly_new_1_fn)dlsym(RTLD_NEXT, "gly_loader_new");
    if (!real_fn) return NULL;
    void *loader = real_fn(file);
    apply_glycin_not_sandboxed(loader);
    return loader;
}

__attribute__((visibility("default")))
void *gly_loader_new_for_bytes(void *bytes) {
    if (!dlsym) return NULL;
    gly_new_1_fn real_fn = (gly_new_1_fn)dlsym(RTLD_NEXT, "gly_loader_new_for_bytes");
    if (!real_fn) return NULL;
    void *loader = real_fn(bytes);
    apply_glycin_not_sandboxed(loader);
    return loader;
}

__attribute__((visibility("default")))
void *gly_loader_new_for_stream(void *stream) {
    if (!dlsym) return NULL;
    gly_new_1_fn real_fn = (gly_new_1_fn)dlsym(RTLD_NEXT, "gly_loader_new_for_stream");
    if (!real_fn) return NULL;
    void *loader = real_fn(stream);
    apply_glycin_not_sandboxed(loader);
    return loader;
}

/* -------------------------------------------------------------------------- */
/* Zero-Trap Userspace VFS Fast-Path (1-2 us native speed for open/stat/etc.) */
/*                                                                            */
/* Translates normal absolute guest paths inside LAR_ROOTFS using a tiny      */
/* thread-safe 64-entry parent-directory symlink cache and invokes Linux      */
/* `*at(LAR_BYPASS_DIRFD, abs_host_path, ...)` so our own seccomp_unotify BPF */
/* returns SECCOMP_RET_ALLOW immediately without waking the supervisor.       */
/* All special paths (/proc, /sys, /dev, /mnt, /run/lar, /.lar) and relative  */
/* dirfds fall back cleanly to the supervisor with zero behavior change.      */
/* -------------------------------------------------------------------------- */

__attribute__((visibility("default"))) unsigned int getuid(void) { return 0; }
__attribute__((visibility("default"))) unsigned int geteuid(void) { return 0; }
__attribute__((visibility("default"))) unsigned int getgid(void) { return 0; }
__attribute__((visibility("default"))) unsigned int getegid(void) { return 0; }

#define DIR_CACHE_SLOTS 64
#define DIR_CACHE_MAX_LEN 384

struct lar_dir_entry {
    uint64_t hash;
    uint32_t gen;
    char vdir[DIR_CACHE_MAX_LEN];
    char hdir[DIR_CACHE_MAX_LEN];
};

static volatile uint32_t g_dir_lock = 0;
static volatile uint32_t g_dir_gen = 1;
static struct lar_dir_entry g_dir_cache[DIR_CACHE_SLOTS];
static struct lar_dir_entry g_sym_cache[DIR_CACHE_SLOTS];

static inline void dir_cache_lock(void) {
#if defined(__aarch64__)
    uint32_t old, status;
    do {
        __asm__ volatile(
            "ldaxr %w0, [%2]\n"
            "cbnz %w0, 1f\n"
            "stxr %w1, %w3, [%2]\n"
            "b 2f\n"
            "1: mov %w1, #1\n"
            "2:\n"
            : "=&r"(old), "=&r"(status)
            : "r"(&g_dir_lock), "r"(1u)
            : "memory"
        );
    } while (status != 0);
#elif defined(__x86_64__)
    uint32_t val;
    do {
        val = 1;
        __asm__ volatile("xchgl %0, %1" : "+r"(val), "+m"(g_dir_lock) :: "memory");
    } while (val != 0);
#endif
}

static inline void dir_cache_unlock(void) {
#if defined(__aarch64__)
    __asm__ volatile("stlr %w1, [%0]" :: "r"(&g_dir_lock), "r"(0u) : "memory");
#elif defined(__x86_64__)
    __asm__ volatile("" ::: "memory");
    g_dir_lock = 0;
#endif
}

static inline uint32_t dir_cache_load_gen(void) {
#if defined(__aarch64__)
    uint32_t v;
    __asm__ volatile("ldar %w0, [%1]" : "=r"(v) : "r"(&g_dir_gen) : "memory");
    return v;
#else
    uint32_t v = g_dir_gen;
    __asm__ volatile("" ::: "memory");
    return v;
#endif
}

static inline void dir_cache_invalidate(void) {
    dir_cache_lock();
    g_dir_gen++;
    dir_cache_unlock();
}

static uint64_t fnv1a_hash(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static uint32_t g_cached_host_uid = 0;
static uint32_t g_cached_host_gid = 0;
static int g_host_ids_init = 0;

static void ensure_host_ids(void) {
    if (!g_host_ids_init) {
        g_cached_host_uid = parse_u32_env("LAR_HOST_UID=", 0);
        g_cached_host_gid = parse_u32_env("LAR_HOST_GID=", 0);
        g_host_ids_init = 1;
    }
}

static int path_has_dot_segments(const char *p) {
    while (*p) {
        if (p[0] == '/' && p[1] == '.') {
            if (p[2] == '\0' || p[2] == '/' || (p[2] == '.' && (p[3] == '\0' || p[3] == '/'))) {
                return 1;
            }
        }
        p++;
    }
    return 0;
}

/*
 * Fast-resolve an absolute guest path's parent directory to a canonical symlink-free
 * host directory inside `LAR_ROOTFS`, then append `basename` into `out_host`.
 * Returns 1 on fast-path hit/success, 0 to fall back to seccomp supervisor.
 */
static int lar_fast_parent_join(
    const char *rootfs,
    const char *path,
    char *out_host,
    size_t out_cap
) {
    if (!rootfs || !rootfs[0] || !path || path[0] != '/') return 0;
    if (s_starts_with(path, rootfs)) return 0;
    if (is_special_vpath(path)) return 0;
    if (path_has_dot_segments(path)) return 0;

    size_t plen = s_len(path);
    while (plen > 1 && path[plen - 1] == '/') plen--;
    if (plen <= 1) {
        return join_rootfs(rootfs, "/", out_host, out_cap) == 0 ? 1 : 0;
    }

    /* Split into parent vdir and final component (base). */
    size_t slash = plen;
    while (slash > 0 && path[slash - 1] != '/') slash--;
    size_t vdir_len = (slash <= 1) ? 1 : (slash - 1);
    size_t base_len = plen - slash;
    if (base_len == 0 || vdir_len >= DIR_CACHE_MAX_LEN) return 0;

    char vdir[DIR_CACHE_MAX_LEN];
    if (vdir_len == 1) {
        vdir[0] = '/';
        vdir[1] = '\0';
    } else {
        mem_copy(vdir, path, vdir_len);
        vdir[vdir_len] = '\0';
    }

    uint64_t h = fnv1a_hash(vdir);
    uint32_t slot = (uint32_t)(h & (DIR_CACHE_SLOTS - 1));
    uint32_t cur_gen = dir_cache_load_gen();

    char hdir[MAX_PATH];
    int hit = 0;

    dir_cache_lock();
    struct lar_dir_entry *e = &g_dir_cache[slot];
    if (e->gen == cur_gen && e->hash == h && s_eq(e->vdir, vdir)) {
        size_t hlen = s_len(e->hdir);
        if (hlen < sizeof(hdir)) {
            mem_copy(hdir, e->hdir, hlen + 1);
            hit = 1;
        }
    }
    dir_cache_unlock();

    if (!hit) {
        char resolved_vdir[MAX_PATH];
        if (resolve_virtual_symlinks("/", vdir, resolved_vdir, sizeof(resolved_vdir)) < 0) {
            return 0;
        }
        if (is_special_vpath(resolved_vdir)) return 0;
        if (join_rootfs(rootfs, resolved_vdir, hdir, sizeof(hdir)) < 0) return 0;

        size_t hlen = s_len(hdir);
        if (hlen < DIR_CACHE_MAX_LEN) {
            dir_cache_lock();
            e = &g_dir_cache[slot];
            e->hash = h;
            e->gen = cur_gen;
            mem_copy(e->vdir, vdir, vdir_len + 1);
            mem_copy(e->hdir, hdir, hlen + 1);
            dir_cache_unlock();
        }
    }

    size_t hlen = s_len(hdir);
    while (hlen > 1 && hdir[hlen - 1] == '/') hlen--;
    if (hlen + 1 + base_len + 1 >= out_cap) return 0;
    mem_copy(out_host, hdir, hlen);
    out_host[hlen] = '/';
    mem_copy(out_host + hlen + 1, path + slash, base_len);
    out_host[hlen + 1 + base_len] = '\0';
    return 1;
}

#if defined(__aarch64__)
struct lar_kstat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
};
#elif defined(__x86_64__)
struct lar_kstat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
};
#endif

static inline void fix_stat_uids(void *statbuf) {
    ensure_host_ids();
    struct lar_kstat *st = (struct lar_kstat *)statbuf;
    if (g_cached_host_uid != 0 && st->st_uid == g_cached_host_uid) st->st_uid = 0;
    if (g_cached_host_gid != 0 && st->st_gid == g_cached_host_gid) st->st_gid = 0;
}

static int lar_resolve_symlink_cached(
    const char *rootfs,
    const char *vpath,
    char *out_host,
    size_t out_cap
) {
    size_t vlen = s_len(vpath);
    uint64_t h = fnv1a_hash(vpath);
    uint32_t slot = (uint32_t)(h & (DIR_CACHE_SLOTS - 1));
    uint32_t cur_gen = dir_cache_load_gen();

    if (vlen < DIR_CACHE_MAX_LEN) {
        dir_cache_lock();
        struct lar_dir_entry *e = &g_sym_cache[slot];
        if (e->gen == cur_gen && e->hash == h && s_eq(e->vdir, vpath)) {
            size_t hlen = s_len(e->hdir);
            if (hlen < out_cap) {
                mem_copy(out_host, e->hdir, hlen + 1);
                dir_cache_unlock();
                return 1;
            }
        }
        dir_cache_unlock();
    }

    char rv[MAX_PATH], rhost[MAX_PATH];
    if (resolve_virtual_symlinks("/", vpath, rv, sizeof(rv)) != 0 ||
        is_special_vpath(rv) ||
        join_rootfs(rootfs, rv, rhost, sizeof(rhost)) != 0) {
        return 0;
    }
    size_t hlen = s_len(rhost);
    if (hlen >= out_cap) return 0;
    mem_copy(out_host, rhost, hlen + 1);

    if (vlen < DIR_CACHE_MAX_LEN && hlen < DIR_CACHE_MAX_LEN) {
        dir_cache_lock();
        struct lar_dir_entry *e = &g_sym_cache[slot];
        e->hash = h;
        e->gen = cur_gen;
        mem_copy(e->vdir, vpath, vlen + 1);
        mem_copy(e->hdir, rhost, hlen + 1);
        dir_cache_unlock();
    }
    return 1;
}

static volatile int g_proc_used_link = 0;

static int fast_fstatat_impl(int dirfd, const char *path, void *statbuf, int flags) {
    if (!path || !statbuf) {
        set_errno(EFAULT);
        return -1;
    }
    /*
     * After a process calls link()/linkat() (e.g. shadow-utils groupadd/useradd lock files),
     * or for dotted lock files in /etc/, route stat through the seccomp supervisor so
     * Android SELinux emulated hardlinks report st_nlink >= 2.
     */
    int skip_bypass = g_proc_used_link ||
        (path[0] == '/' && s_starts_with(path, "/etc/") && s_contains_char(path + 5, '.'));
    if (!skip_bypass && (flags & AT_EMPTY_PATH) == 0 && path[0] == '/') {
        const char *rootfs = get_cached_env_val("LAR_ROOTFS=");
        if (!rootfs && environ) rootfs = find_env_val(environ, "LAR_ROOTFS=");
        char host_path[MAX_PATH];
        if (lar_fast_parent_join(rootfs, path, host_path, sizeof(host_path))) {
            long r = sys_call4(
                SYS_newfstatat,
                LAR_BYPASS_DIRFD,
                (long)host_path,
                (long)statbuf,
                AT_SYMLINK_NOFOLLOW
            );
            if (r == 0) {
                struct lar_kstat *st = (struct lar_kstat *)statbuf;
                int is_lnk = ((st->st_mode & S_IFMT) == S_IFLNK);
                if (!is_lnk) {
                    fix_stat_uids(statbuf);
                    return 0;
                }
                if ((flags & AT_SYMLINK_NOFOLLOW) == 0) {
                    /* Final component is a symlink and caller wants stat(): use cached target! */
                    char rhost[MAX_PATH];
                    if (lar_resolve_symlink_cached(rootfs, path, rhost, sizeof(rhost))) {
                        long r2 = sys_call4(
                            SYS_newfstatat,
                            LAR_BYPASS_DIRFD,
                            (long)rhost,
                            (long)statbuf,
                            AT_SYMLINK_NOFOLLOW
                        );
                        if (r2 == 0) {
                            fix_stat_uids(statbuf);
                            return 0;
                        }
                        set_errno((int)(-r2));
                        return -1;
                    }
                }
                /* Symlink on lstat (could be emulated hardlink) or special target -> supervisor. */
            } else if (r == -ENOENT || r == -ENOTDIR) {
                set_errno((int)(-r));
                return -1;
            }
        }
    }
    long r = sys_call4(SYS_newfstatat, dirfd, (long)path, (long)statbuf, flags);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    if ((flags & AT_EMPTY_PATH) != 0) {
        fix_stat_uids(statbuf);
    }
    return 0;
}

__attribute__((visibility("default")))
int stat(const char *path, void *statbuf) {
    return fast_fstatat_impl(AT_FDCWD, path, statbuf, 0);
}

__attribute__((visibility("default")))
int stat64(const char *path, void *statbuf) {
    return fast_fstatat_impl(AT_FDCWD, path, statbuf, 0);
}

__attribute__((visibility("default")))
int lstat(const char *path, void *statbuf) {
    return fast_fstatat_impl(AT_FDCWD, path, statbuf, AT_SYMLINK_NOFOLLOW);
}

__attribute__((visibility("default")))
int lstat64(const char *path, void *statbuf) {
    return fast_fstatat_impl(AT_FDCWD, path, statbuf, AT_SYMLINK_NOFOLLOW);
}

__attribute__((visibility("default")))
int fstatat(int dirfd, const char *path, void *statbuf, int flags) {
    return fast_fstatat_impl(dirfd, path, statbuf, flags);
}

__attribute__((visibility("default")))
int fstatat64(int dirfd, const char *path, void *statbuf, int flags) {
    return fast_fstatat_impl(dirfd, path, statbuf, flags);
}

static int fast_fstat_impl(int fd, void *statbuf) {
    if (!statbuf) {
        set_errno(EFAULT);
        return -1;
    }
    long r = sys_call2(SYS_fstat, fd, (long)statbuf);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    fix_stat_uids(statbuf);
    return 0;
}

__attribute__((visibility("default")))
int fstat(int fd, void *statbuf) {
    return fast_fstat_impl(fd, statbuf);
}

__attribute__((visibility("default")))
int fstat64(int fd, void *statbuf) {
    return fast_fstat_impl(fd, statbuf);
}

static int fast_openat_impl(int dirfd, const char *path, int flags, unsigned int mode) {
    if (!path) {
        set_errno(EFAULT);
        return -1;
    }
    if (path[0] == '/') {
        const char *rootfs = get_cached_env_val("LAR_ROOTFS=");
        if (!rootfs && environ) rootfs = find_env_val(environ, "LAR_ROOTFS=");
        char host_path[MAX_PATH];
        if (lar_fast_parent_join(rootfs, path, host_path, sizeof(host_path))) {
            long r = sys_call4(
                SYS_openat,
                LAR_BYPASS_DIRFD,
                (long)host_path,
                (long)(flags | O_NOFOLLOW),
                (long)mode
            );
            if (r >= 0) return (int)r;
            if ((r == -ELOOP || ((flags & O_DIRECTORY) && r == -ENOTDIR)) &&
                (flags & O_NOFOLLOW) == 0) {
                char rhost[MAX_PATH];
                if (lar_resolve_symlink_cached(rootfs, path, rhost, sizeof(rhost))) {
                    long r2 = sys_call4(
                        SYS_openat,
                        LAR_BYPASS_DIRFD,
                        (long)rhost,
                        (long)(flags | O_NOFOLLOW),
                        (long)mode
                    );
                    if (r2 >= 0) return (int)r2;
                    if (r2 != -ELOOP) {
                        set_errno((int)(-r2));
                        return -1;
                    }
                }
            } else if (r == -ENOENT || r == -ENOTDIR || r == -EACCES || r == -EPERM) {
                set_errno((int)(-r));
                return -1;
            }
        }
    }
    long r = sys_call4(SYS_openat, dirfd, (long)path, (long)flags, (long)mode);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return (int)r;
}

__attribute__((visibility("default")))
int open(const char *path, int flags, ...) {
    unsigned int mode = 0;
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, unsigned int);
        va_end(ap);
    }
    return fast_openat_impl(AT_FDCWD, path, flags, mode);
}

__attribute__((visibility("default")))
int open64(const char *path, int flags, ...) {
    unsigned int mode = 0;
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, unsigned int);
        va_end(ap);
    }
    return fast_openat_impl(AT_FDCWD, path, flags, mode);
}

__attribute__((visibility("default")))
int openat(int dirfd, const char *path, int flags, ...) {
    unsigned int mode = 0;
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, unsigned int);
        va_end(ap);
    }
    return fast_openat_impl(dirfd, path, flags, mode);
}

__attribute__((visibility("default")))
int openat64(int dirfd, const char *path, int flags, ...) {
    unsigned int mode = 0;
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, unsigned int);
        va_end(ap);
    }
    return fast_openat_impl(dirfd, path, flags, mode);
}

__attribute__((visibility("default")))
int access(const char *path, int mode) {
    if (path && path[0] == '/') {
        const char *rootfs = get_cached_env_val("LAR_ROOTFS=");
        if (!rootfs && environ) rootfs = find_env_val(environ, "LAR_ROOTFS=");
        char host_path[MAX_PATH];
        if (lar_fast_parent_join(rootfs, path, host_path, sizeof(host_path))) {
            /* Full kernel struct stat buffer (256 bytes >= sizeof(struct stat) on all Linux arches). */
            uint64_t kstat_raw[32];
            long sr = sys_call4(SYS_newfstatat, LAR_BYPASS_DIRFD, (long)host_path, (long)kstat_raw, AT_SYMLINK_NOFOLLOW);
            if (sr == 0) {
                struct lar_kstat *st = (struct lar_kstat *)kstat_raw;
                if ((st->st_mode & S_IFMT) != S_IFLNK) {
                    long ar = sys_call3(SYS_faccessat, LAR_BYPASS_DIRFD, (long)host_path, mode);
                    if (ar < 0) {
                        set_errno((int)(-ar));
                        return -1;
                    }
                    return 0;
                }
                char rhost[MAX_PATH];
                if (lar_resolve_symlink_cached(rootfs, path, rhost, sizeof(rhost))) {
                    long ar = sys_call3(SYS_faccessat, LAR_BYPASS_DIRFD, (long)rhost, mode);
                    if (ar < 0) {
                        set_errno((int)(-ar));
                        return -1;
                    }
                    return 0;
                }
            } else if (sr == -ENOENT || sr == -ENOTDIR) {
                set_errno((int)(-sr));
                return -1;
            }
        }
    }
    long r = sys_call3(SYS_faccessat, AT_FDCWD, (long)path, mode);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
long readlink(const char *path, char *buf, size_t bufsiz) {
    if (path && path[0] == '/') {
        const char *rootfs = get_cached_env_val("LAR_ROOTFS=");
        if (!rootfs && environ) rootfs = find_env_val(environ, "LAR_ROOTFS=");
        char host_path[MAX_PATH];
        if (lar_fast_parent_join(rootfs, path, host_path, sizeof(host_path))) {
            long r = sys_call4(SYS_readlinkat, LAR_BYPASS_DIRFD, (long)host_path, (long)buf, (long)bufsiz);
            if (r < 0) {
                set_errno((int)(-r));
                return -1;
            }
            return r;
        }
    }
    long r = sys_call4(SYS_readlinkat, AT_FDCWD, (long)path, (long)buf, (long)bufsiz);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return r;
}

/* Invalidate per-process parent-dir symlink cache whenever directory topology mutates. */
__attribute__((visibility("default")))
int unlink(const char *path) {
    dir_cache_invalidate();
    typedef int (*fn_t)(const char *);
    fn_t real = dlsym ? (fn_t)dlsym(RTLD_NEXT, "unlink") : NULL;
    if (real) return real(path);
    set_errno(ENOSYS);
    return -1;
}

__attribute__((visibility("default")))
int rename(const char *oldpath, const char *newpath) {
    dir_cache_invalidate();
    typedef int (*fn_t)(const char *, const char *);
    fn_t real = dlsym ? (fn_t)dlsym(RTLD_NEXT, "rename") : NULL;
    if (real) return real(oldpath, newpath);
    set_errno(ENOSYS);
    return -1;
}

__attribute__((visibility("default")))
int symlink(const char *target, const char *linkpath) {
    dir_cache_invalidate();
    typedef int (*fn_t)(const char *, const char *);
    fn_t real = dlsym ? (fn_t)dlsym(RTLD_NEXT, "symlink") : NULL;
    if (real) return real(target, linkpath);
    set_errno(ENOSYS);
    return -1;
}

__attribute__((visibility("default")))
int link(const char *oldpath, const char *newpath) {
    g_proc_used_link = 1;
    dir_cache_invalidate();
    long r = sys_call5(SYS_linkat, AT_FDCWD, (long)oldpath, AT_FDCWD, (long)newpath, 0);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags) {
    g_proc_used_link = 1;
    dir_cache_invalidate();
    long r = sys_call5(SYS_linkat, olddirfd, (long)oldpath, newdirfd, (long)newpath, flags);
    if (r < 0) {
        set_errno((int)(-r));
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
int rmdir(const char *path) {
    dir_cache_invalidate();
    typedef int (*fn_t)(const char *);
    fn_t real = dlsym ? (fn_t)dlsym(RTLD_NEXT, "rmdir") : NULL;
    if (real) return real(path);
    set_errno(ENOSYS);
    return -1;
}
