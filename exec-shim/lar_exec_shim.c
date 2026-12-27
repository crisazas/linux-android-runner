/*
 * liblar_exec_shim.so — Libc-free (zero DT_NEEDED) PIC execve interposer for
 * linux-android-runner Rootless Mode (musl + glibc compatible, x86_64 + aarch64).
 *
 * Rewrites guest execve/execveat/execv/execvp/execvpe calls so dynamically linked
 * ELF64 binaries inside LAR_ROOTFS are launched through the guest PT_INTERP
 * dynamic linker (`ld-musl` or `ld-linux`) without ptrace.
 */

#include <stddef.h>
#include <stdint.h>

#define AT_FDCWD (-100)
#define O_RDONLY 0
#define O_CLOEXEC 0x80000

#define EPERM 1
#define ENOENT 2
#define E2BIG 7
#define ENOEXEC 8
#define EACCES 13
#define EFAULT 14
#define EINVAL 22
#define ENAMETOOLONG 36
#define ELOOP 40

#define PT_INTERP 3
#define MAX_PATH 2048
#define MAX_ARGS 512
#define MAX_ENV 512
#define MAX_SYMLINKS 16
#define MAX_SHEBANG_DEPTH 6

#if defined(__x86_64__)
#define SYS_read 0
#define SYS_close 3
#define SYS_pread64 17
#define SYS_execve 59
#define SYS_getcwd 79
#define SYS_getuid 102
#define SYS_getgid 104
#define SYS_geteuid 107
#define SYS_getegid 108
#define SYS_openat 257
#define SYS_readlinkat 267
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

#elif defined(__aarch64__)
#define SYS_getcwd 17
#define SYS_openat 56
#define SYS_close 57
#define SYS_read 63
#define SYS_pread64 67
#define SYS_readlinkat 78
#define SYS_getuid 174
#define SYS_geteuid 175
#define SYS_getgid 176
#define SYS_getegid 177
#define SYS_execve 221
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
#else
#error "Unsupported architecture: expected x86_64 or aarch64"
#endif

/* Weak imports resolved dynamically against guest libc (both musl and glibc provide these). */
__attribute__((weak)) extern int *__errno_location(void);
__attribute__((weak)) extern char **environ;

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

static int s_starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (*s++ != *prefix++) return 0;
    }
    return 1;
}

static int s_contains_char(const char *s, char c) {
    while (*s) {
        if (*s++ == c) return 1;
    }
    return 0;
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
 * Resolve symlinks component-by-component inside the virtual namespace using
 * SYS_readlinkat (which our seccomp_unotify supervisor intercepts and virtualizes).
 */
static int resolve_virtual_symlinks(const char *base_cwd, const char *guest_path, char *out_vpath, size_t out_cap) {
    char cur[MAX_PATH];
    int rc = normalize_path(base_cwd, guest_path, cur, sizeof(cur));
    if (rc < 0) return rc;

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
            long r = sys_call4(SYS_readlinkat, AT_FDCWD, (long)prefix, (long)linkbuf, (long)(sizeof(linkbuf) - 1));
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

static int execve_virtual(const char *path, char *const argv[], char *const envp[], int depth) {
    if (!path || !argv) {
        set_errno(EFAULT);
        return -1;
    }
    if (depth > MAX_SHEBANG_DEPTH) {
        set_errno(ELOOP);
        return -1;
    }

    const char *rootfs = find_env_val(envp, "LAR_ROOTFS=");
    if (!rootfs && environ) {
        rootfs = find_env_val(environ, "LAR_ROOTFS=");
    }
    if (!rootfs || rootfs[0] == '\0') {
        long r = sys_call3(SYS_execve, (long)path, (long)argv, (long)envp);
        set_errno((int)(-r));
        return -1;
    }

    /* Already a host path inside rootfs (e.g. direct loader invocation): pass straight through. */
    if (s_starts_with(path, rootfs)) {
        long r = sys_call3(SYS_execve, (long)path, (long)argv, (long)envp);
        set_errno((int)(-r));
        return -1;
    }

    char cwd[MAX_PATH];
    if (path[0] == '/') {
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
    int rc = resolve_virtual_symlinks(cwd, path, vpath, sizeof(vpath));
    if (rc < 0) {
        set_errno(-rc);
        return -1;
    }

    char host_target[MAX_PATH];
    rc = join_rootfs(rootfs, vpath, host_target, sizeof(host_target));
    if (rc < 0) {
        set_errno(-rc);
        return -1;
    }

    long fd = sys_call4(SYS_openat, AT_FDCWD, (long)host_target, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        set_errno((int)(-fd));
        return -1;
    }

    /* Check for #! shebang script. */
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
        if (!*interp) {
            set_errno(ENOEXEC);
            return -1;
        }

        char *new_argv[MAX_ARGS];
        size_t na = 0;
        new_argv[na++] = interp;
        if (opt_arg) new_argv[na++] = opt_arg;
        new_argv[na++] = vpath;
        for (size_t i = 1; argv[i] && na + 1 < MAX_ARGS; i++) {
            new_argv[na++] = argv[i];
        }
        new_argv[na] = NULL;
        return execve_virtual(interp, new_argv, envp, depth + 1);
    }

    /* Check for ELF64 PT_INTERP. */
    char interp_vpath[MAX_PATH];
    int has_interp = read_elf64_interp((int)fd, interp_vpath, sizeof(interp_vpath));
    sys_call1(SYS_close, fd);

    if (has_interp < 0) {
        set_errno(-has_interp);
        return -1;
    }

    /* Preserve LAR_ROOTFS / LAR_LIBPATH / LD_PRELOAD even if guest stripped envp. */
    char *merged_env[MAX_ENV];
    char *const *final_env = envp;
    if (environ && !find_env_val(envp, "LAR_ROOTFS=")) {
        size_t ne = 0;
        if (envp) {
            for (size_t i = 0; envp[i] && ne + 5 < MAX_ENV; i++) {
                merged_env[ne++] = envp[i];
            }
        }
        const char *keep_keys[3] = {"LAR_ROOTFS=", "LAR_LIBPATH=", "LD_PRELOAD="};
        for (int k = 0; k < 3; k++) {
            if (!find_env_val(envp, keep_keys[k])) {
                for (size_t i = 0; environ[i]; i++) {
                    if (s_starts_with(environ[i], keep_keys[k]) && ne + 1 < MAX_ENV) {
                        merged_env[ne++] = environ[i];
                        break;
                    }
                }
            }
        }
        merged_env[ne] = NULL;
        final_env = merged_env;
    }

    if (has_interp == 0) {
        /* Statically linked binary inside rootfs. */
        long r = sys_call3(SYS_execve, (long)host_target, (long)argv, (long)final_env);
        set_errno((int)(-r));
        return -1;
    }

    /* Resolve PT_INTERP symlinks inside rootfs (important for Debian usrmerge). */
    char resolved_interp_vpath[MAX_PATH];
    rc = resolve_virtual_symlinks("/", interp_vpath, resolved_interp_vpath, sizeof(resolved_interp_vpath));
    if (rc < 0) {
        set_errno(-rc);
        return -1;
    }

    char host_interp[MAX_PATH];
    rc = join_rootfs(rootfs, resolved_interp_vpath, host_interp, sizeof(host_interp));
    if (rc < 0) {
        set_errno(-rc);
        return -1;
    }

    const char *libpath = find_env_val(final_env, "LAR_LIBPATH=");
    char *new_argv[MAX_ARGS];
    size_t na = 0;
    new_argv[na++] = host_interp;
    new_argv[na++] = "--argv0";
    new_argv[na++] = (argv[0] && argv[0][0]) ? argv[0] : (char *)path;
    if (libpath && libpath[0] != '\0') {
        new_argv[na++] = "--library-path";
        new_argv[na++] = (char *)libpath;
    }
    new_argv[na++] = host_target;
    for (size_t i = 1; argv[i]; i++) {
        if (na + 1 >= MAX_ARGS) {
            set_errno(E2BIG);
            return -1;
        }
        new_argv[na++] = argv[i];
    }
    new_argv[na] = NULL;

    long r = sys_call3(SYS_execve, (long)host_interp, (long)new_argv, (long)final_env);
    set_errno((int)(-r));
    return -1;
}

__attribute__((visibility("default")))
int execve(const char *path, char *const argv[], char *const envp[]) {
    return execve_virtual(path, argv, envp, 0);
}

__attribute__((visibility("default")))
int __execve(const char *path, char *const argv[], char *const envp[]) {
    return execve_virtual(path, argv, envp, 0);
}

__attribute__((visibility("default")))
int execv(const char *path, char *const argv[]) {
    char *empty_env[1] = {NULL};
    return execve_virtual(path, argv, environ ? environ : empty_env, 0);
}

__attribute__((visibility("default")))
int execvpe(const char *file, char *const argv[], char *const envp[]) {
    if (!file || !file[0]) {
        set_errno(ENOENT);
        return -1;
    }
    if (s_contains_char(file, '/')) {
        return execve_virtual(file, argv, envp, 0);
    }

    const char *path_env = find_env_val(envp, "PATH=");
    if (!path_env && environ) path_env = find_env_val(environ, "PATH=");
    if (!path_env) path_env = "/usr/local/bin:/usr/bin:/bin";

    size_t flen = s_len(file);
    int last_err = ENOENT;
    const char *p = path_env;
    while (1) {
        const char *colon = p;
        while (*colon && *colon != ':') colon++;
        size_t dlen = (size_t)(colon - p);

        char cand[MAX_PATH];
        if (dlen == 0) {
            if (2 + flen < sizeof(cand)) {
                cand[0] = '.';
                cand[1] = '/';
                mem_copy(cand + 2, file, flen + 1);
                execve_virtual(cand, argv, envp, 0);
                if (__errno_location && *__errno_location() != ENOENT) {
                    last_err = *__errno_location();
                }
            }
        } else if (dlen + 1 + flen < sizeof(cand)) {
            mem_copy(cand, p, dlen);
            cand[dlen] = '/';
            mem_copy(cand + dlen + 1, file, flen + 1);
            execve_virtual(cand, argv, envp, 0);
            if (__errno_location && *__errno_location() != ENOENT) {
                last_err = *__errno_location();
            }
        }

        if (!*colon) break;
        p = colon + 1;
    }

    set_errno(last_err);
    return -1;
}

__attribute__((visibility("default")))
int execvp(const char *file, char *const argv[]) {
    char *empty_env[1] = {NULL};
    return execvpe(file, argv, environ ? environ : empty_env);
}

__attribute__((visibility("default")))
int execveat(int dirfd, const char *path, char *const argv[], char *const envp[], int flags) {
    if (dirfd == AT_FDCWD && flags == 0) {
        return execve_virtual(path, argv, envp, 0);
    }
    long r = sys_call5(SYS_execveat, dirfd, (long)path, (long)argv, (long)envp, flags);
    set_errno((int)(-r));
    return -1;
}

/*
 * Android's Zygote app seccomp filter terminates processes calling setuid/setgid
 * with SIGSYS even when dropping privileges to the already-current UID/GID
 * (e.g. Alpine BusyBox compiled with CONFIG_FEATURE_SUID=y).
 * Treat identity-preserving calls as no-ops and reject any UID/GID change with EPERM.
 */
__attribute__((visibility("default")))
int setuid(unsigned int uid) {
    if ((long)uid == sys_call0(SYS_getuid)) return 0;
    set_errno(EPERM);
    return -1;
}

__attribute__((visibility("default")))
int setgid(unsigned int gid) {
    if ((long)gid == sys_call0(SYS_getgid)) return 0;
    set_errno(EPERM);
    return -1;
}

__attribute__((visibility("default")))
int seteuid(unsigned int euid) {
    if ((long)euid == sys_call0(SYS_geteuid)) return 0;
    set_errno(EPERM);
    return -1;
}

__attribute__((visibility("default")))
int setegid(unsigned int egid) {
    if ((long)egid == sys_call0(SYS_getegid)) return 0;
    set_errno(EPERM);
    return -1;
}

__attribute__((visibility("default")))
int setreuid(unsigned int ruid, unsigned int euid) {
    long cur_r = sys_call0(SYS_getuid);
    long cur_e = sys_call0(SYS_geteuid);
    if ((ruid == (unsigned int)-1 || (long)ruid == cur_r) &&
        (euid == (unsigned int)-1 || (long)euid == cur_e)) {
        return 0;
    }
    set_errno(EPERM);
    return -1;
}

__attribute__((visibility("default")))
int setregid(unsigned int rgid, unsigned int egid) {
    long cur_r = sys_call0(SYS_getgid);
    long cur_e = sys_call0(SYS_getegid);
    if ((rgid == (unsigned int)-1 || (long)rgid == cur_r) &&
        (egid == (unsigned int)-1 || (long)egid == cur_e)) {
        return 0;
    }
    set_errno(EPERM);
    return -1;
}
