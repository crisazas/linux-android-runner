/*
 * lar_drv_video.c — Universal libc-free (zero DT_NEEDED) Linux VA-API 1.x driver
 * bridging standard Linux video apps (vainfo, ffmpeg, mpv, Firefox, GStreamer)
 * to Android's native hardware VPU (AMediaCodec / Codec2) over `/run/lar/vpu-codec`
 * with zero-copy shared `memfd` NV12 output slots.
 *
 * Works identically on glibc (Debian/Ubuntu/Arch/Fedora) and musl (Alpine) guests,
 * in both Root Mode and Rootless Mode, across any Android 11+ SoC.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_backend_wayland.h>
#include <va/va_dec_av1.h>
#include <va/va_dec_hevc.h>
#include <va/va_dec_vp9.h>
#include <va/va_drmcommon.h>
#include <va/va_version.h>

/* -------------------------------------------------------------------------- */
/* Minimal freestanding Linux syscall layer (zero DT_NEEDED, glibc+musl safe) */
/* -------------------------------------------------------------------------- */

#define LAR_AT_FDCWD (-100)
#define LAR_O_RDONLY 0
#define LAR_O_CLOEXEC 0x80000
#define LAR_EINTR 4
#define LAR_EAGAIN 11

#if defined(__aarch64__)
#define LAR_SYS_dup         23
#define LAR_SYS_openat      56
#define LAR_SYS_close       57
#define LAR_SYS_read        63
#define LAR_SYS_write       64
#define LAR_SYS_sched_yield 124
#define LAR_SYS_socket      198
#define LAR_SYS_connect     203
#define LAR_SYS_recvmsg     212
#define LAR_SYS_munmap      215
#define LAR_SYS_mmap        222

static inline long lar_sys0(long n) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0");
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long lar_sys1(long n, long a1) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long lar_sys2(long n, long a1, long a2) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
    return x0;
}
static inline long lar_sys3(long n, long a1, long a2, long a3) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static inline long lar_sys4(long n, long a1, long a2, long a3, long a4) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static inline long lar_sys6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    register long x4 __asm__("x4") = a5;
    register long x5 __asm__("x5") = a6;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}
#elif defined(__x86_64__)
#define LAR_SYS_read        0
#define LAR_SYS_write       1
#define LAR_SYS_close       3
#define LAR_SYS_mmap        9
#define LAR_SYS_munmap      11
#define LAR_SYS_sched_yield 24
#define LAR_SYS_dup         32
#define LAR_SYS_socket      41
#define LAR_SYS_connect     42
#define LAR_SYS_recvmsg     47
#define LAR_SYS_openat      257

static inline long lar_sys0(long n) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n) : "rcx", "r11", "memory");
    return r;
}
static inline long lar_sys1(long n, long a1) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1) : "rcx", "r11", "memory");
    return r;
}
static inline long lar_sys2(long n, long a1, long a2) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return r;
}
static inline long lar_sys3(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return r;
}
static inline long lar_sys4(long n, long a1, long a2, long a3, long a4) {
    long r;
    register long r10 __asm__("r10") = a4;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}
static inline long lar_sys6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
#else
#error "Unsupported architecture for lar_drv_video.c"
#endif

static void lar_memset(void *dst, int val, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    uint8_t v = (uint8_t)val;
    while (n--) *p++ = v;
}

static void lar_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static int lar_memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

static size_t lar_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

/* Provide hidden compiler helpers in case GCC emits implicit calls under -O2. */
__attribute__((visibility("hidden"))) void *memcpy(void *d, const void *s, size_t n) {
    lar_memcpy(d, s, n);
    return d;
}
__attribute__((visibility("hidden"))) void *memset(void *d, int v, size_t n) {
    lar_memset(d, v, n);
    return d;
}
__attribute__((visibility("hidden"))) void *memmove(void *d, const void *s, size_t n) {
    uint8_t *bd = (uint8_t *)d;
    const uint8_t *bs = (const uint8_t *)s;
    if (bd < bs) {
        for (size_t i = 0; i < n; i++) bd[i] = bs[i];
    } else if (bd > bs) {
        for (size_t i = n; i > 0; i--) bd[i - 1] = bs[i - 1];
    }
    return d;
}

static void *lar_alloc_pages(size_t size, size_t *out_mapped) {
    size_t sz = (size + 4095u) & ~(size_t)4095u;
    if (sz == 0) sz = 4096u;
    long ptr = lar_sys6(LAR_SYS_mmap, 0, (long)sz, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr < 0 && ptr > -4096) {
        if (out_mapped) *out_mapped = 0;
        return NULL;
    }
    if (out_mapped) *out_mapped = sz;
    return (void *)ptr;
}

static void lar_free_pages(void *ptr, size_t mapped) {
    if (ptr && mapped > 0) {
        lar_sys2(LAR_SYS_munmap, (long)ptr, (long)mapped);
    }
}

static void lar_lock(volatile int *l) {
    while (__atomic_test_and_set(l, __ATOMIC_ACQUIRE)) {
        lar_sys0(LAR_SYS_sched_yield);
    }
}

static void lar_unlock(volatile int *l) {
    __atomic_clear(l, __ATOMIC_RELEASE);
}

/* Read an environment variable directly from /proc/self/environ without libc. */
static int lar_getenv_buf(const char *key, char *out, size_t out_cap) {
    long fd = lar_sys4(LAR_SYS_openat, LAR_AT_FDCWD, (long)"/proc/self/environ",
                       LAR_O_RDONLY | LAR_O_CLOEXEC, 0);
    if (fd < 0) return 0;

    size_t key_len = lar_strlen(key);
    char chunk[4096];
    char entry[512];
    size_t elen = 0;
    int found = 0;

    for (;;) {
        long n = lar_sys3(LAR_SYS_read, fd, (long)chunk, (long)sizeof(chunk));
        if (n <= 0) break;
        for (long i = 0; i < n; i++) {
            char c = chunk[i];
            if (c == '\0') {
                entry[elen] = '\0';
                if (elen > key_len && entry[key_len] == '=' &&
                    lar_memcmp(entry, key, key_len) == 0) {
                    size_t vlen = elen - (key_len + 1);
                    if (vlen >= out_cap) vlen = out_cap - 1;
                    lar_memcpy(out, entry + key_len + 1, vlen);
                    out[vlen] = '\0';
                    found = 1;
                    break;
                }
                elen = 0;
            } else if (elen + 1 < sizeof(entry)) {
                entry[elen++] = c;
            }
        }
        if (found) break;
    }

    lar_sys1(LAR_SYS_close, fd);
    return found;
}

/* -------------------------------------------------------------------------- */
/* VPU Bridge IPC Client Protocol (matches wayland-bridge/src/vpu_bridge.rs)  */
/* -------------------------------------------------------------------------- */

#define VPU_MAGIC 0x56505531u

#define VPU_CMD_QUERY_CAPS    1u
#define VPU_CMD_OPEN_SESSION  2u
#define VPU_CMD_DECODE_FRAME  3u
#define VPU_CMD_POLL_OUTPUT   4u
#define VPU_CMD_FLUSH         5u
#define VPU_CMD_CLOSE_SESSION 6u

#define VPU_CODEC_H264 (1u << 0)
#define VPU_CODEC_HEVC (1u << 1)
#define VPU_CODEC_VP9  (1u << 2)
#define VPU_CODEC_AV1  (1u << 3)

#define VPU_STATUS_OK             0
#define VPU_STATUS_NEED_MORE_DATA 1

#define VPU_FLAG_EOS       (1u << 0)
#define VPU_FLAG_KEYFRAME  (1u << 1)
#define VPU_FLAG_NO_OUTPUT (1u << 2)

#define VPU_MAX_SLOTS 32

typedef struct {
    uint64_t pts_us;
    uint32_t width;
    uint32_t height;
    uint32_t y_stride;
    uint32_t uv_stride;
    uint32_t y_offset;
    uint32_t uv_offset;
    uint32_t slot_idx;
} VpuFrameMeta;

static inline void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static inline void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    put_le32(p + 4, (uint32_t)(v >> 32));
}
static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline int32_t get_le32s(const uint8_t *p) {
    return (int32_t)get_le32(p);
}
static inline uint64_t get_le64(const uint8_t *p) {
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static int vpu_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        long n = lar_sys3(LAR_SYS_write, fd, (long)(p + off), (long)(len - off));
        if (n < 0) {
            if (n == -LAR_EINTR || n == -LAR_EAGAIN) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int vpu_read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        long n = lar_sys3(LAR_SYS_read, fd, (long)(p + off), (long)(len - off));
        if (n < 0) {
            if (n == -LAR_EINTR || n == -LAR_EAGAIN) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int vpu_connect_path(const char *path) {
    if (!path || !path[0]) return -1;
    long fd = lar_sys3(LAR_SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    lar_memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = lar_strlen(path);
    if (plen >= sizeof(addr.sun_path)) {
        lar_sys1(LAR_SYS_close, fd);
        return -1;
    }
    lar_memcpy(addr.sun_path, path, plen);

    long rc = lar_sys3(LAR_SYS_connect, fd, (long)&addr, (long)(sizeof(addr.sun_family) + plen + 1));
    if (rc < 0) {
        lar_sys1(LAR_SYS_close, fd);
        return -1;
    }
    return (int)fd;
}

static int vpu_resolve_and_connect(char *resolved_out, size_t resolved_cap) {
    char cand[256];
    int fd = -1;

    if (lar_getenv_buf("LAR_VPU_SOCKET", cand, sizeof(cand)) && cand[0]) {
        fd = vpu_connect_path(cand);
        if (fd >= 0) goto ok;
    }

    char xdg[220];
    if (lar_getenv_buf("XDG_RUNTIME_DIR", xdg, sizeof(xdg)) && xdg[0]) {
        size_t xl = lar_strlen(xdg);
        const char *suf = "/vpu-codec";
        size_t sl = lar_strlen(suf);
        if (xl + sl + 1 < sizeof(cand)) {
            lar_memcpy(cand, xdg, xl);
            lar_memcpy(cand + xl, suf, sl + 1);
            fd = vpu_connect_path(cand);
            if (fd >= 0) goto ok;
        }
    }

    const char *def = "/run/lar/vpu-codec";
    lar_memcpy(cand, def, lar_strlen(def) + 1);
    fd = vpu_connect_path(cand);
    if (fd >= 0) goto ok;

    return -1;

ok:
    if (resolved_out && resolved_cap > 0) {
        size_t n = lar_strlen(cand);
        if (n >= resolved_cap) n = resolved_cap - 1;
        lar_memcpy(resolved_out, cand, n);
        resolved_out[n] = '\0';
    }
    return fd;
}

static int vpu_send_req(int fd, uint16_t cmd, uint16_t flags, const void *payload, uint32_t len) {
    uint8_t hdr[12];
    put_le32(hdr + 0, VPU_MAGIC);
    put_le16(hdr + 4, cmd);
    put_le16(hdr + 6, flags);
    put_le32(hdr + 8, len);
    if (vpu_write_all(fd, hdr, sizeof(hdr)) < 0) return -1;
    if (len > 0 && payload) {
        if (vpu_write_all(fd, payload, len) < 0) return -1;
    }
    return 0;
}

static int vpu_recv_reply(int fd, int32_t *status, uint32_t *aux, void *body, uint32_t body_cap,
                          uint32_t *out_len, int *out_fd) {
    uint8_t hdr[12];
    if (out_fd) *out_fd = -1;

    if (out_fd) {
        struct iovec iov;
        iov.iov_base = hdr;
        iov.iov_len = sizeof(hdr);
        uint8_t cmsg_buf[CMSG_SPACE(sizeof(int))];
        lar_memset(cmsg_buf, 0, sizeof(cmsg_buf));
        struct msghdr msg;
        lar_memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);

        long n;
        do {
            n = lar_sys3(LAR_SYS_recvmsg, fd, (long)&msg, MSG_CMSG_CLOEXEC);
        } while (n == -LAR_EINTR);
        if (n <= 0) return -1;
        if ((size_t)n < sizeof(hdr)) {
            if (vpu_read_all(fd, hdr + n, sizeof(hdr) - (size_t)n) < 0) return -1;
        }
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        if (cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
            int rfd = -1;
            lar_memcpy(&rfd, CMSG_DATA(cmsg), sizeof(int));
            *out_fd = rfd;
        }
    } else {
        if (vpu_read_all(fd, hdr, sizeof(hdr)) < 0) return -1;
    }

    int32_t st = get_le32s(hdr + 0);
    uint32_t ax = get_le32(hdr + 4);
    uint32_t plen = get_le32(hdr + 8);
    if (status) *status = st;
    if (aux) *aux = ax;
    if (out_len) *out_len = plen;

    if (plen > 0) {
        uint32_t to_read = plen <= body_cap ? plen : body_cap;
        if (to_read > 0 && body) {
            if (vpu_read_all(fd, body, to_read) < 0) return -1;
        }
        uint32_t rem = plen - to_read;
        uint8_t drain[256];
        while (rem > 0) {
            uint32_t chunk = rem > sizeof(drain) ? sizeof(drain) : rem;
            if (vpu_read_all(fd, drain, chunk) < 0) return -1;
            rem -= chunk;
        }
    }
    return 0;
}

static void vpu_decode_meta(const uint8_t b[36], VpuFrameMeta *m) {
    m->pts_us = get_le64(b + 0);
    m->width = get_le32(b + 8);
    m->height = get_le32(b + 12);
    m->y_stride = get_le32(b + 16);
    m->uv_stride = get_le32(b + 20);
    m->y_offset = get_le32(b + 24);
    m->uv_offset = get_le32(b + 28);
    m->slot_idx = get_le32(b + 32);
}

/* -------------------------------------------------------------------------- */
/* H.264 Exp-Golomb BitWriter / BitReader & Annex-B SPS/PPS Reconstructor     */
/* -------------------------------------------------------------------------- */

typedef struct {
    uint8_t buf[512];
    uint32_t bit_pos;
} BitWriter;

static void bw_init(BitWriter *bw) {
    lar_memset(bw, 0, sizeof(*bw));
}

static void bw_put_bit(BitWriter *bw, uint32_t bit) {
    if (bw->bit_pos >= sizeof(bw->buf) * 8u) return;
    if (bit & 1u) {
        bw->buf[bw->bit_pos >> 3] |= (uint8_t)(1u << (7u - (bw->bit_pos & 7u)));
    }
    bw->bit_pos++;
}

static void bw_put_bits(BitWriter *bw, uint32_t val, int nbits) {
    for (int i = nbits - 1; i >= 0; i--) {
        bw_put_bit(bw, (val >> i) & 1u);
    }
}

static void bw_put_ue(BitWriter *bw, uint32_t val) {
    uint32_t code = val + 1u;
    int bits = 0;
    uint32_t tmp = code;
    while (tmp > 1u) {
        tmp >>= 1;
        bits++;
    }
    for (int i = 0; i < bits; i++) bw_put_bit(bw, 0);
    bw_put_bits(bw, code, bits + 1);
}

static void bw_put_se(BitWriter *bw, int32_t val) {
    uint32_t mapped = (val <= 0) ? (uint32_t)(-2 * val) : (uint32_t)(2 * val - 1);
    bw_put_ue(bw, mapped);
}

static void bw_rbsp_trailing(BitWriter *bw) {
    bw_put_bit(bw, 1);
    while (bw->bit_pos & 7u) bw_put_bit(bw, 0);
}

/* Wrap raw RBSP bytes into an Annex-B NALU with emulation prevention (00 00 03). */
static uint32_t wrap_annexb_nalu(uint8_t nal_hdr, const uint8_t *rbsp, uint32_t rbsp_len,
                                 uint8_t *out, uint32_t out_cap) {
    if (out_cap < 8) return 0;
    uint32_t o = 0;
    out[o++] = 0x00;
    out[o++] = 0x00;
    out[o++] = 0x00;
    out[o++] = 0x01;
    out[o++] = nal_hdr;

    int zeros = 0;
    for (uint32_t i = 0; i < rbsp_len && o + 2 < out_cap; i++) {
        uint8_t b = rbsp[i];
        if (zeros == 2 && b <= 0x03) {
            out[o++] = 0x03;
            zeros = 0;
        }
        out[o++] = b;
        if (b == 0x00) {
            zeros++;
        } else {
            zeros = 0;
        }
    }
    return o;
}

typedef struct {
    const uint8_t *data;
    uint32_t len;
    uint32_t byte_pos;
    uint32_t bit_off;
    int zeros;
    uint8_t cur_byte;
    int has_byte;
} RbspReader;

static void rr_init(RbspReader *rr, const uint8_t *data, uint32_t len) {
    rr->data = data;
    rr->len = len;
    rr->byte_pos = 0;
    rr->bit_off = 8;
    rr->zeros = 0;
    rr->cur_byte = 0;
    rr->has_byte = 0;
}

static int rr_next_byte(RbspReader *rr, uint8_t *out) {
    while (rr->byte_pos < rr->len) {
        uint8_t b = rr->data[rr->byte_pos++];
        if (rr->zeros == 2 && b == 0x03) {
            rr->zeros = 0;
            continue;
        }
        if (b == 0x00) rr->zeros++;
        else rr->zeros = 0;
        *out = b;
        return 1;
    }
    return 0;
}

static uint32_t rr_get_bit(RbspReader *rr) {
    if (rr->bit_off >= 8) {
        if (!rr_next_byte(rr, &rr->cur_byte)) return 0;
        rr->bit_off = 0;
    }
    uint32_t bit = (rr->cur_byte >> (7u - rr->bit_off)) & 1u;
    rr->bit_off++;
    return bit;
}

static uint32_t rr_get_ue(RbspReader *rr) {
    int lz = 0;
    while (lz < 31 && rr_get_bit(rr) == 0) lz++;
    uint32_t val = 0;
    for (int i = 0; i < lz; i++) {
        val = (val << 1) | rr_get_bit(rr);
    }
    return ((1u << lz) - 1u) + val;
}

/* Extract NAL header byte and pic_parameter_set_id from a raw H.264 slice NALU. */
static void parse_slice_nal_and_pps_id(const uint8_t *slice, uint32_t size,
                                       uint8_t *out_nal_hdr, uint32_t *out_pps_id) {
    *out_nal_hdr = 0x41;
    *out_pps_id = 0;
    if (!slice || size < 2) return;

    uint32_t off = 0;
    if (size >= 4 && slice[0] == 0 && slice[1] == 0 && slice[2] == 0 && slice[3] == 1) {
        off = 4;
    } else if (size >= 3 && slice[0] == 0 && slice[1] == 0 && slice[2] == 1) {
        off = 3;
    }
    if (off + 1 >= size) return;

    *out_nal_hdr = slice[off];
    RbspReader rr;
    rr_init(&rr, slice + off + 1, size - (off + 1));
    (void)rr_get_ue(&rr); /* first_mb_in_slice */
    (void)rr_get_ue(&rr); /* slice_type */
    uint32_t pps_id = rr_get_ue(&rr);
    if (pps_id < 256) {
        *out_pps_id = pps_id;
    }
}

static uint32_t build_h264_sps(VAProfile profile, uint32_t disp_w, uint32_t disp_h,
                               const VAPictureParameterBufferH264 *pic,
                               uint8_t *out, uint32_t out_cap) {
    BitWriter bw;
    bw_init(&bw);

    uint8_t profile_idc = 100;
    uint8_t constraints = 0x00;
    if (profile == VAProfileH264ConstrainedBaseline) {
        profile_idc = 66;
        constraints = 0xE0;
    } else if (profile == VAProfileH264Main) {
        profile_idc = 77;
        constraints = 0x40;
    } else if (profile == VAProfileH264High10) {
        profile_idc = 110;
        constraints = 0x00;
    }

    uint32_t mb_w = (uint32_t)pic->picture_width_in_mbs_minus1 + 1u;
    uint32_t mb_h = (uint32_t)pic->picture_height_in_mbs_minus1 + 1u;
    uint8_t level_idc = (mb_w * mb_h > 8192u) ? 51u : 41u;

    bw_put_bits(&bw, profile_idc, 8);
    bw_put_bits(&bw, constraints, 8);
    bw_put_bits(&bw, level_idc, 8);
    bw_put_ue(&bw, 0); /* seq_parameter_set_id */

    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122) {
        uint32_t cf = pic->seq_fields.bits.chroma_format_idc;
        if (cf == 0) cf = 1;
        bw_put_ue(&bw, cf);
        if (cf == 3) {
            bw_put_bit(&bw, pic->seq_fields.bits.residual_colour_transform_flag);
        }
        bw_put_ue(&bw, pic->bit_depth_luma_minus8);
        bw_put_ue(&bw, pic->bit_depth_chroma_minus8);
        bw_put_bit(&bw, 0); /* qpprime_y_zero_transform_bypass_flag */
        bw_put_bit(&bw, 0); /* seq_scaling_matrix_present_flag */
    }

    bw_put_ue(&bw, pic->seq_fields.bits.log2_max_frame_num_minus4);
    uint32_t poc_type = pic->seq_fields.bits.pic_order_cnt_type;
    bw_put_ue(&bw, poc_type);
    if (poc_type == 0) {
        bw_put_ue(&bw, pic->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4);
    } else if (poc_type == 1) {
        bw_put_bit(&bw, pic->seq_fields.bits.delta_pic_order_always_zero_flag);
        bw_put_se(&bw, 0);
        bw_put_se(&bw, 0);
        bw_put_ue(&bw, 0);
    }

    uint32_t max_refs = pic->num_ref_frames;
    if (max_refs == 0) max_refs = 4;
    bw_put_ue(&bw, max_refs);
    bw_put_bit(&bw, pic->seq_fields.bits.gaps_in_frame_num_value_allowed_flag);

    uint32_t frame_mbs_only = pic->seq_fields.bits.frame_mbs_only_flag;
    uint32_t height_map_units_minus1 = pic->picture_height_in_mbs_minus1;
    if (!frame_mbs_only && mb_h >= 2u) {
        height_map_units_minus1 = (mb_h / 2u) - 1u;
    }

    bw_put_ue(&bw, pic->picture_width_in_mbs_minus1);
    bw_put_ue(&bw, height_map_units_minus1);
    bw_put_bit(&bw, frame_mbs_only);
    if (!frame_mbs_only) {
        bw_put_bit(&bw, pic->seq_fields.bits.mb_adaptive_frame_field_flag);
    }
    bw_put_bit(&bw, pic->seq_fields.bits.direct_8x8_inference_flag);

    uint32_t coded_w = mb_w * 16u;
    uint32_t coded_h = mb_h * 16u;
    if (disp_w > 0 && disp_h > 0 && (disp_w < coded_w || disp_h < coded_h)) {
        uint32_t crop_r = (coded_w > disp_w) ? ((coded_w - disp_w) / 2u) : 0u;
        uint32_t crop_y_unit = 2u * (2u - frame_mbs_only);
        uint32_t crop_b = (coded_h > disp_h) ? ((coded_h - disp_h) / crop_y_unit) : 0u;
        bw_put_bit(&bw, 1);
        bw_put_ue(&bw, 0);
        bw_put_ue(&bw, crop_r);
        bw_put_ue(&bw, 0);
        bw_put_ue(&bw, crop_b);
    } else {
        bw_put_bit(&bw, 0);
    }

    /* Emit VUI bitstream_restriction so hardware decoders (Codec2/MediaCodec)
     * know the exact reorder depth instead of defaulting to MaxDpbFrames (16). */
    uint32_t reorder = (profile == VAProfileH264ConstrainedBaseline) ? 0u : 2u;
    if (reorder > max_refs) reorder = max_refs;
    uint32_t max_buf = max_refs > reorder ? max_refs : reorder;
    if (max_buf < 1u) max_buf = 1u;

    bw_put_bit(&bw, 1); /* vui_parameters_present_flag */
    bw_put_bit(&bw, 0); /* aspect_ratio_info_present_flag */
    bw_put_bit(&bw, 0); /* overscan_info_present_flag */
    bw_put_bit(&bw, 0); /* video_signal_type_present_flag */
    bw_put_bit(&bw, 0); /* chroma_loc_info_present_flag */
    bw_put_bit(&bw, 0); /* timing_info_present_flag */
    bw_put_bit(&bw, 0); /* nal_hrd_parameters_present_flag */
    bw_put_bit(&bw, 0); /* vcl_hrd_parameters_present_flag */
    bw_put_bit(&bw, 0); /* pic_struct_present_flag */
    bw_put_bit(&bw, 1); /* bitstream_restriction_flag */
    bw_put_bit(&bw, 1); /* motion_vectors_over_pic_boundaries_flag */
    bw_put_ue(&bw, 0);  /* max_bytes_per_pic_denom */
    bw_put_ue(&bw, 0);  /* max_bits_per_mb_denom */
    bw_put_ue(&bw, 16); /* log2_max_mv_length_horizontal */
    bw_put_ue(&bw, 16); /* log2_max_mv_length_vertical */
    bw_put_ue(&bw, reorder); /* max_num_reorder_frames */
    bw_put_ue(&bw, max_buf); /* max_dec_frame_buffering */
    bw_rbsp_trailing(&bw);

    return wrap_annexb_nalu(0x67, bw.buf, bw.bit_pos >> 3, out, out_cap);
}

static uint32_t build_h264_pps(uint32_t pps_id,
                               const VAPictureParameterBufferH264 *pic,
                               uint32_t num_ref_l0_def,
                               uint32_t num_ref_l1_def,
                               uint8_t *out, uint32_t out_cap) {
    BitWriter bw;
    bw_init(&bw);

    bw_put_ue(&bw, pps_id);
    bw_put_ue(&bw, 0); /* seq_parameter_set_id */
    bw_put_bit(&bw, pic->pic_fields.bits.entropy_coding_mode_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.pic_order_present_flag);
    bw_put_ue(&bw, 0); /* num_slice_groups_minus1 */
    bw_put_ue(&bw, num_ref_l0_def & 31u);
    bw_put_ue(&bw, num_ref_l1_def & 31u);
    bw_put_bit(&bw, pic->pic_fields.bits.weighted_pred_flag);
    bw_put_bits(&bw, pic->pic_fields.bits.weighted_bipred_idc, 2);
    bw_put_se(&bw, pic->pic_init_qp_minus26);
    bw_put_se(&bw, pic->pic_init_qs_minus26);
    bw_put_se(&bw, pic->chroma_qp_index_offset);
    bw_put_bit(&bw, pic->pic_fields.bits.deblocking_filter_control_present_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.constrained_intra_pred_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.redundant_pic_cnt_present_flag);

    if (pic->pic_fields.bits.transform_8x8_mode_flag ||
        pic->second_chroma_qp_index_offset != pic->chroma_qp_index_offset) {
        bw_put_bit(&bw, pic->pic_fields.bits.transform_8x8_mode_flag);
        bw_put_bit(&bw, 0); /* pic_scaling_matrix_present_flag */
        bw_put_se(&bw, pic->second_chroma_qp_index_offset);
    }

    bw_rbsp_trailing(&bw);
    return wrap_annexb_nalu(0x68, bw.buf, bw.bit_pos >> 3, out, out_cap);
}

/* Wrap raw RBSP bytes into an Annex-B NALU with 2-byte header (HEVC). */
static uint32_t wrap_annexb_nalu2(uint8_t h0, uint8_t h1, const uint8_t *rbsp, uint32_t rbsp_len,
                                  uint8_t *out, uint32_t out_cap) {
    if (out_cap < 10) return 0;
    uint32_t o = 0;
    out[o++] = 0x00;
    out[o++] = 0x00;
    out[o++] = 0x00;
    out[o++] = 0x01;
    out[o++] = h0;
    out[o++] = h1;

    int zeros = 0;
    for (uint32_t i = 0; i < rbsp_len && o + 2 < out_cap; i++) {
        uint8_t b = rbsp[i];
        if (zeros == 2 && b <= 0x03) {
            out[o++] = 0x03;
            zeros = 0;
        }
        out[o++] = b;
        if (b == 0x00) {
            zeros++;
        } else {
            zeros = 0;
        }
    }
    return o;
}

/* -------------------------------------------------------------------------- */
/* HEVC (H.265) VPS / SPS / PPS Annex-B Reconstructor                         */
/* -------------------------------------------------------------------------- */

static void parse_hevc_slice_nal_and_pps_id(const uint8_t *slice, uint32_t size,
                                            uint8_t *out_nal_type, uint32_t *out_pps_id) {
    *out_nal_type = 1;
    *out_pps_id = 0;
    if (!slice || size < 3) return;

    uint32_t off = 0;
    if (size >= 4 && slice[0] == 0 && slice[1] == 0 && slice[2] == 0 && slice[3] == 1) {
        off = 4;
    } else if (size >= 3 && slice[0] == 0 && slice[1] == 0 && slice[2] == 1) {
        off = 3;
    }
    if (off + 2 >= size) return;

    uint8_t nal_type = (slice[off] >> 1) & 0x3Fu;
    *out_nal_type = nal_type;

    RbspReader rr;
    rr_init(&rr, slice + off + 2, size - (off + 2));
    (void)rr_get_bit(&rr); /* first_slice_segment_in_pic_flag */
    if (nal_type >= 16u && nal_type <= 23u) {
        (void)rr_get_bit(&rr); /* no_output_of_prior_pics_flag */
    }
    uint32_t pps_id = rr_get_ue(&rr);
    if (pps_id < 64u) {
        *out_pps_id = pps_id;
    }
}

static void bw_put_hevc_ptl(BitWriter *bw, uint32_t w, uint32_t h) {
    uint8_t level_idc = (w * h > 2097152u) ? 153u : 120u; /* 5.1 for >1080p, 4.0 for <=1080p */
    bw_put_bits(bw, 0, 2);  /* general_profile_space */
    bw_put_bit(bw, 0);      /* general_tier_flag */
    bw_put_bits(bw, 1, 5);  /* general_profile_idc = Main */
    bw_put_bits(bw, 0x40000000u, 32); /* general_profile_compatibility_flag[1] = 1 */
    bw_put_bit(bw, 1);      /* general_progressive_source_flag */
    bw_put_bit(bw, 0);      /* general_interlaced_source_flag */
    bw_put_bit(bw, 1);      /* general_non_packed_constraint_flag */
    bw_put_bit(bw, 1);      /* general_frame_only_constraint_flag */
    bw_put_bits(bw, 0, 12); /* general_reserved_zero_44bits (hi 12) */
    bw_put_bits(bw, 0, 32); /* general_reserved_zero_44bits (lo 32) */
    bw_put_bits(bw, level_idc, 8);
}

static uint32_t build_hevc_vps(const VAPictureParameterBufferHEVC *pic,
                               uint8_t *out, uint32_t out_cap) {
    BitWriter bw;
    bw_init(&bw);

    uint32_t max_dpb_m1 = pic->sps_max_dec_pic_buffering_minus1;
    if (max_dpb_m1 > 15u) max_dpb_m1 = 15u;
    uint32_t reorder = pic->pic_fields.bits.NoPicReorderingFlag ? 0u : 2u;
    if (reorder > max_dpb_m1) reorder = max_dpb_m1;

    bw_put_bits(&bw, 0, 4);      /* vps_video_parameter_set_id */
    bw_put_bit(&bw, 1);          /* vps_base_layer_internal_flag */
    bw_put_bit(&bw, 1);          /* vps_base_layer_available_flag */
    bw_put_bits(&bw, 0, 6);      /* vps_max_layers_minus1 */
    bw_put_bits(&bw, 0, 3);      /* vps_max_sub_layers_minus1 */
    bw_put_bit(&bw, 1);          /* vps_temporal_id_nesting_flag */
    bw_put_bits(&bw, 0xFFFFu, 16);
    bw_put_hevc_ptl(&bw, pic->pic_width_in_luma_samples, pic->pic_height_in_luma_samples);
    bw_put_bit(&bw, 1);          /* vps_sub_layer_ordering_info_present_flag */
    bw_put_ue(&bw, max_dpb_m1);
    bw_put_ue(&bw, reorder);
    bw_put_ue(&bw, 0);           /* vps_max_latency_increase_plus1 */
    bw_put_bits(&bw, 0, 6);      /* vps_max_layer_id */
    bw_put_ue(&bw, 0);           /* vps_num_layer_sets_minus1 */
    bw_put_bit(&bw, 0);          /* vps_timing_info_present_flag */
    bw_put_bit(&bw, 0);          /* vps_extension_flag */
    bw_rbsp_trailing(&bw);

    return wrap_annexb_nalu2(0x40, 0x01, bw.buf, bw.bit_pos >> 3, out, out_cap);
}

static uint32_t build_hevc_sps(uint32_t disp_w, uint32_t disp_h,
                               const VAPictureParameterBufferHEVC *pic,
                               uint8_t *out, uint32_t out_cap) {
    BitWriter bw;
    bw_init(&bw);

    uint32_t pic_w = pic->pic_width_in_luma_samples;
    uint32_t pic_h = pic->pic_height_in_luma_samples;
    uint32_t max_dpb_m1 = pic->sps_max_dec_pic_buffering_minus1;
    if (max_dpb_m1 > 15u) max_dpb_m1 = 15u;
    uint32_t reorder = pic->pic_fields.bits.NoPicReorderingFlag ? 0u : 2u;
    if (reorder > max_dpb_m1) reorder = max_dpb_m1;

    bw_put_bits(&bw, 0, 4); /* sps_video_parameter_set_id */
    bw_put_bits(&bw, 0, 3); /* sps_max_sub_layers_minus1 */
    bw_put_bit(&bw, 1);     /* sps_temporal_id_nesting_flag */
    bw_put_hevc_ptl(&bw, pic_w, pic_h);
    bw_put_ue(&bw, 0);      /* sps_seq_parameter_set_id */

    uint32_t cf = pic->pic_fields.bits.chroma_format_idc;
    if (cf == 0) cf = 1;
    bw_put_ue(&bw, cf);
    if (cf == 3u) {
        bw_put_bit(&bw, pic->pic_fields.bits.separate_colour_plane_flag);
    }
    bw_put_ue(&bw, pic_w);
    bw_put_ue(&bw, pic_h);

    if (disp_w > 0 && disp_h > 0 && (disp_w < pic_w || disp_h < pic_h)) {
        uint32_t crop_r = (pic_w > disp_w) ? ((pic_w - disp_w) / 2u) : 0u;
        uint32_t crop_b = (pic_h > disp_h) ? ((pic_h - disp_h) / 2u) : 0u;
        bw_put_bit(&bw, 1);
        bw_put_ue(&bw, 0);
        bw_put_ue(&bw, crop_r);
        bw_put_ue(&bw, 0);
        bw_put_ue(&bw, crop_b);
    } else {
        bw_put_bit(&bw, 0);
    }

    bw_put_ue(&bw, pic->bit_depth_luma_minus8);
    bw_put_ue(&bw, pic->bit_depth_chroma_minus8);
    bw_put_ue(&bw, pic->log2_max_pic_order_cnt_lsb_minus4);
    bw_put_bit(&bw, 1); /* sps_sub_layer_ordering_info_present_flag */
    bw_put_ue(&bw, max_dpb_m1);
    bw_put_ue(&bw, reorder);
    bw_put_ue(&bw, 0);  /* sps_max_latency_increase_plus1 */

    bw_put_ue(&bw, pic->log2_min_luma_coding_block_size_minus3);
    bw_put_ue(&bw, pic->log2_diff_max_min_luma_coding_block_size);
    bw_put_ue(&bw, pic->log2_min_transform_block_size_minus2);
    bw_put_ue(&bw, pic->log2_diff_max_min_transform_block_size);
    bw_put_ue(&bw, pic->max_transform_hierarchy_depth_inter);
    bw_put_ue(&bw, pic->max_transform_hierarchy_depth_intra);

    bw_put_bit(&bw, pic->pic_fields.bits.scaling_list_enabled_flag);
    if (pic->pic_fields.bits.scaling_list_enabled_flag) {
        bw_put_bit(&bw, 0); /* sps_scaling_list_data_present_flag */
    }
    bw_put_bit(&bw, pic->pic_fields.bits.amp_enabled_flag);
    bw_put_bit(&bw, pic->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.pcm_enabled_flag);
    if (pic->pic_fields.bits.pcm_enabled_flag) {
        bw_put_bits(&bw, pic->pcm_sample_bit_depth_luma_minus1, 4);
        bw_put_bits(&bw, pic->pcm_sample_bit_depth_chroma_minus1, 4);
        bw_put_ue(&bw, pic->log2_min_pcm_luma_coding_block_size_minus3);
        bw_put_ue(&bw, pic->log2_diff_max_min_pcm_luma_coding_block_size);
        bw_put_bit(&bw, pic->pic_fields.bits.pcm_loop_filter_disabled_flag);
    }

    bw_put_ue(&bw, pic->num_short_term_ref_pic_sets);
    for (uint32_t i = 0; i < pic->num_short_term_ref_pic_sets; i++) {
        if (i > 0) bw_put_bit(&bw, 0); /* inter_ref_pic_set_prediction_flag */
        bw_put_ue(&bw, 0); /* num_negative_pics */
        bw_put_ue(&bw, 0); /* num_positive_pics */
    }

    bw_put_bit(&bw, pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag);
    if (pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag) {
        uint32_t poc_bits = (uint32_t)pic->log2_max_pic_order_cnt_lsb_minus4 + 4u;
        bw_put_ue(&bw, pic->num_long_term_ref_pic_sps);
        for (uint32_t i = 0; i < pic->num_long_term_ref_pic_sps; i++) {
            bw_put_bits(&bw, 0, (int)poc_bits);
            bw_put_bit(&bw, 0);
        }
    }

    bw_put_bit(&bw, pic->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.strong_intra_smoothing_enabled_flag);
    bw_put_bit(&bw, 0); /* vui_parameters_present_flag */
    bw_put_bit(&bw, 0); /* sps_extension_present_flag */
    bw_rbsp_trailing(&bw);

    return wrap_annexb_nalu2(0x42, 0x01, bw.buf, bw.bit_pos >> 3, out, out_cap);
}

static uint32_t build_hevc_pps(uint32_t pps_id,
                               const VAPictureParameterBufferHEVC *pic,
                               uint8_t *out, uint32_t out_cap) {
    BitWriter bw;
    bw_init(&bw);

    bw_put_ue(&bw, pps_id);
    bw_put_ue(&bw, 0); /* pps_seq_parameter_set_id */
    bw_put_bit(&bw, pic->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag);
    bw_put_bit(&bw, pic->slice_parsing_fields.bits.output_flag_present_flag);
    bw_put_bits(&bw, pic->num_extra_slice_header_bits, 3);
    bw_put_bit(&bw, pic->pic_fields.bits.sign_data_hiding_enabled_flag);
    bw_put_bit(&bw, pic->slice_parsing_fields.bits.cabac_init_present_flag);
    bw_put_ue(&bw, pic->num_ref_idx_l0_default_active_minus1);
    bw_put_ue(&bw, pic->num_ref_idx_l1_default_active_minus1);
    bw_put_se(&bw, pic->init_qp_minus26);
    bw_put_bit(&bw, pic->pic_fields.bits.constrained_intra_pred_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.transform_skip_enabled_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.cu_qp_delta_enabled_flag);
    if (pic->pic_fields.bits.cu_qp_delta_enabled_flag) {
        bw_put_ue(&bw, pic->diff_cu_qp_delta_depth);
    }
    bw_put_se(&bw, pic->pps_cb_qp_offset);
    bw_put_se(&bw, pic->pps_cr_qp_offset);
    bw_put_bit(&bw, pic->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.weighted_pred_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.weighted_bipred_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.transquant_bypass_enabled_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.tiles_enabled_flag);
    bw_put_bit(&bw, pic->pic_fields.bits.entropy_coding_sync_enabled_flag);

    if (pic->pic_fields.bits.tiles_enabled_flag) {
        uint32_t cols = pic->num_tile_columns_minus1;
        uint32_t rows = pic->num_tile_rows_minus1;
        if (cols > 19u) cols = 19u;
        if (rows > 21u) rows = 21u;
        bw_put_ue(&bw, cols);
        bw_put_ue(&bw, rows);
        bw_put_bit(&bw, 0); /* uniform_spacing_flag = 0 (use explicit arrays) */
        for (uint32_t i = 0; i < cols; i++) bw_put_ue(&bw, pic->column_width_minus1[i]);
        for (uint32_t i = 0; i < rows; i++) bw_put_ue(&bw, pic->row_height_minus1[i]);
        bw_put_bit(&bw, pic->pic_fields.bits.loop_filter_across_tiles_enabled_flag);
    }

    bw_put_bit(&bw, pic->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag);
    int deblock_ctrl = pic->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag ||
                       pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag ||
                       pic->pps_beta_offset_div2 != 0 ||
                       pic->pps_tc_offset_div2 != 0;
    bw_put_bit(&bw, (uint32_t)(deblock_ctrl ? 1 : 0));
    if (deblock_ctrl) {
        bw_put_bit(&bw, pic->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag);
        bw_put_bit(&bw, pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag);
        if (!pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag) {
            bw_put_se(&bw, pic->pps_beta_offset_div2);
            bw_put_se(&bw, pic->pps_tc_offset_div2);
        }
    }
    bw_put_bit(&bw, 0); /* pps_scaling_list_data_present_flag */
    bw_put_bit(&bw, pic->slice_parsing_fields.bits.lists_modification_present_flag);
    bw_put_ue(&bw, pic->log2_parallel_merge_level_minus2);
    bw_put_bit(&bw, pic->slice_parsing_fields.bits.slice_segment_header_extension_present_flag);
    bw_put_bit(&bw, 0); /* pps_extension_present_flag */
    bw_rbsp_trailing(&bw);

    return wrap_annexb_nalu2(0x44, 0x01, bw.buf, bw.bit_pos >> 3, out, out_cap);
}

/* -------------------------------------------------------------------------- */
/* AV1 OBU_SEQUENCE_HEADER Reconstructor                                      */
/* -------------------------------------------------------------------------- */

static uint32_t build_av1_seq_hdr_obu(const VADecPictureParameterBufferAV1 *pic,
                                      uint8_t *out, uint32_t out_cap) {
    if (out_cap < 48) return 0;
    BitWriter bw;
    bw_init(&bw);

    uint32_t w = (uint32_t)pic->frame_width_minus1 + 1u;
    uint32_t h = (uint32_t)pic->frame_height_minus1 + 1u;
    uint32_t level_idx = (w * h > 2097152u) ? 13u : 8u; /* 5.1 vs 4.0 */

    bw_put_bits(&bw, pic->profile & 7u, 3);
    bw_put_bit(&bw, pic->seq_info_fields.fields.still_picture);
    bw_put_bit(&bw, 0); /* reduced_still_picture_header */
    bw_put_bit(&bw, 0); /* timing_info_present_flag */
    bw_put_bit(&bw, 0); /* initial_display_delay_present_flag */
    bw_put_bits(&bw, 0, 5); /* operating_points_cnt_minus_1 */
    bw_put_bits(&bw, 0, 12); /* operating_point_idc[0] */
    bw_put_bits(&bw, level_idx, 5);
    if (level_idx > 7u) {
        bw_put_bit(&bw, 0); /* seq_tier[0] */
    }
    bw_put_bits(&bw, 15, 4); /* frame_width_bits_minus_1 = 15 (16 bits) */
    bw_put_bits(&bw, 15, 4); /* frame_height_bits_minus_1 = 15 (16 bits) */
    bw_put_bits(&bw, pic->frame_width_minus1, 16);
    bw_put_bits(&bw, pic->frame_height_minus1, 16);
    bw_put_bit(&bw, 0); /* frame_id_numbers_present_flag */
    bw_put_bit(&bw, pic->seq_info_fields.fields.use_128x128_superblock);
    bw_put_bit(&bw, pic->seq_info_fields.fields.enable_filter_intra);
    bw_put_bit(&bw, pic->seq_info_fields.fields.enable_intra_edge_filter);
    bw_put_bit(&bw, pic->seq_info_fields.fields.enable_interintra_compound);
    bw_put_bit(&bw, pic->seq_info_fields.fields.enable_masked_compound);
    bw_put_bit(&bw, pic->pic_info_fields.bits.allow_warped_motion);
    bw_put_bit(&bw, pic->seq_info_fields.fields.enable_dual_filter);
    bw_put_bit(&bw, pic->seq_info_fields.fields.enable_order_hint);
    if (pic->seq_info_fields.fields.enable_order_hint) {
        bw_put_bit(&bw, pic->seq_info_fields.fields.enable_jnt_comp);
        bw_put_bit(&bw, pic->pic_info_fields.bits.use_ref_frame_mvs);
    }
    bw_put_bit(&bw, 1); /* seq_choose_screen_content_tools */
    bw_put_bit(&bw, 1); /* seq_choose_integer_mv */
    if (pic->seq_info_fields.fields.enable_order_hint) {
        bw_put_bits(&bw, pic->order_hint_bits_minus_1 & 7u, 3);
    }
    bw_put_bit(&bw, pic->pic_info_fields.bits.use_superres);
    bw_put_bit(&bw, pic->seq_info_fields.fields.enable_cdef);
    uint32_t enable_lr = (pic->loop_restoration_fields.bits.yframe_restoration_type != 0 ||
                          pic->loop_restoration_fields.bits.cbframe_restoration_type != 0 ||
                          pic->loop_restoration_fields.bits.crframe_restoration_type != 0)
                             ? 1u
                             : 0u;
    bw_put_bit(&bw, enable_lr);

    /* color_config() */
    bw_put_bit(&bw, (pic->bit_depth_idx > 0) ? 1u : 0u); /* high_bitdepth */
    if (pic->profile != 1u) {
        bw_put_bit(&bw, pic->seq_info_fields.fields.mono_chrome);
    }
    bw_put_bit(&bw, 0); /* color_description_present_flag */
    bw_put_bit(&bw, pic->seq_info_fields.fields.color_range);
    if (pic->profile == 0u && !pic->seq_info_fields.fields.mono_chrome) {
        bw_put_bits(&bw, 0, 2); /* chroma_sample_position */
    }
    if (!pic->seq_info_fields.fields.mono_chrome) {
        uint32_t sep_uv = (pic->u_dc_delta_q != pic->v_dc_delta_q ||
                           pic->u_ac_delta_q != pic->v_ac_delta_q)
                              ? 1u
                              : 0u;
        bw_put_bit(&bw, sep_uv);
    }
    bw_put_bit(&bw, pic->seq_info_fields.fields.film_grain_params_present);
    bw_rbsp_trailing(&bw);

    uint32_t payload_len = bw.bit_pos >> 3;
    if (payload_len >= 128u || payload_len + 2u > out_cap) return 0;
    out[0] = 0x0Au; /* OBU_SEQUENCE_HEADER (type=1), has_size_field=1 */
    out[1] = (uint8_t)payload_len;
    lar_memcpy(out + 2, bw.buf, payload_len);
    return payload_len + 2u;
}

/* -------------------------------------------------------------------------- */
/* VA-API Driver Object Tables                                                */
/* -------------------------------------------------------------------------- */

#define LAR_MAX_CONFIGS  32
#define LAR_MAX_SURFACES 64
#define LAR_MAX_CONTEXTS 16
#define LAR_MAX_BUFFERS  256
#define LAR_MAX_IMAGES   64
#define LAR_MAX_SLICES   128
#define LAR_PTS_RING     64

typedef struct {
    int in_use;
    VAProfile profile;
    VAEntrypoint entrypoint;
} LarConfig;

typedef struct {
    int in_use;
    uint32_t width;
    uint32_t height;
    uint32_t rt_format;
    VAContextID last_ctx;

    int pending_decode;
    int has_frame;
    uint64_t submit_pts;

    /* Zero-copy shared memfd slot metadata OR detached local NV12 copy */
    uint32_t frame_w;
    uint32_t frame_h;
    uint32_t y_stride;
    uint32_t uv_stride;
    uint32_t y_offset;
    uint32_t uv_offset;

    int uses_slot;
    uint32_t slot_idx;
    uint64_t slot_gen;

    uint8_t *local_nv12;
    size_t local_nv12_mapped;
} LarSurface;

typedef struct {
    int in_use;
    VABufferType type;
    uint32_t size;
    uint32_t num_elements;
    uint8_t *data;
    size_t mapped_size;
    int external_ptr;
} LarBuffer;

typedef struct {
    int in_use;
    VAImage image;
    VABufferID buf_id;
    int is_derived;
} LarImage;

typedef struct {
    uint64_t pts_us;
    VASurfaceID surf_id;
} PtsMapEntry;

typedef struct {
    uint32_t data_off;
    uint32_t data_size;
    uint32_t slice_offset;
    uint32_t slice_size;
    uint8_t num_ref_l0;
    uint8_t num_ref_l1;
} PendingSlice;

typedef struct {
    int in_use;
    VAConfigID config_id;
    VAProfile profile;
    uint32_t codec_id;
    uint32_t width;
    uint32_t height;

    /* Per-context connection & shared NV12 memfd pool from Android vpu_bridge */
    int vpu_fd;
    int session_open;
    int memfd;
    uint8_t *shm_base;
    size_t shm_total;
    uint32_t slot_size;
    uint32_t num_slots;

    uint64_t slot_gen[VPU_MAX_SLOTS];
    VASurfaceID slot_owner[VPU_MAX_SLOTS];

    uint64_t submit_seq;
    PtsMapEntry pts_map[LAR_PTS_RING];

    uint8_t last_vps[256];
    uint32_t last_vps_len;
    uint8_t last_sps[256];
    uint32_t last_sps_len;
    uint8_t last_pps[256];
    uint32_t last_pps_len;

    /* Current picture assembly (BeginPicture -> RenderPicture* -> EndPicture) */
    VASurfaceID cur_target;
    int has_pic_param;
    VAPictureParameterBufferH264 cur_pic_h264;
    VAPictureParameterBufferHEVC cur_pic_hevc;
    VADecPictureParameterBufferVP9 cur_pic_vp9;
    VADecPictureParameterBufferAV1 cur_pic_av1;

    PendingSlice slices[LAR_MAX_SLICES];
    uint32_t num_slices;
    uint32_t param_slice_cursor;

    uint8_t *slice_accum;
    size_t slice_accum_cap;
    size_t slice_accum_len;

    uint8_t *au_buf;
    size_t au_buf_cap;
} LarContext;

typedef struct {
    volatile int lock;
    char socket_path[256];
    uint32_t codec_mask;
    uint32_t max_w;
    uint32_t max_h;

    LarConfig configs[LAR_MAX_CONFIGS];
    LarSurface surfaces[LAR_MAX_SURFACES];
    LarContext contexts[LAR_MAX_CONTEXTS];
    LarBuffer buffers[LAR_MAX_BUFFERS];
    LarImage images[LAR_MAX_IMAGES];
} LarDriver;

static int ensure_buf_cap(uint8_t **ptr, size_t *cap, size_t needed) {
    if (needed <= *cap && *ptr) return 1;
    size_t new_cap = *cap ? *cap : 65536u;
    while (new_cap < needed) new_cap *= 2u;
    size_t mapped = 0;
    uint8_t *nb = (uint8_t *)lar_alloc_pages(new_cap, &mapped);
    if (!nb) return 0;
    if (*ptr && *cap > 0) {
        lar_memcpy(nb, *ptr, *cap);
        lar_free_pages(*ptr, *cap);
    }
    *ptr = nb;
    *cap = mapped;
    return 1;
}

static uint8_t *surface_nv12_ptr(LarDriver *drv, LarSurface *s, uint32_t *out_total) {
    if (out_total) {
        *out_total = s->uv_offset + s->uv_stride * (s->frame_h / 2u);
    }
    if (s->uses_slot && s->last_ctx > 0 && s->last_ctx <= LAR_MAX_CONTEXTS) {
        LarContext *c = &drv->contexts[s->last_ctx - 1];
        if (c->in_use && c->shm_base && s->slot_idx < c->num_slots &&
            c->slot_gen[s->slot_idx] == s->slot_gen) {
            return c->shm_base + (size_t)s->slot_idx * (size_t)c->slot_size;
        }
    }
    return s->local_nv12;
}

/* Detach a surface from a shared memfd slot before that slot is reused by a newer frame. */
static void detach_slot_owner(LarDriver *drv, LarContext *c, uint32_t slot_idx) {
    if (slot_idx >= VPU_MAX_SLOTS) return;
    VASurfaceID owner = c->slot_owner[slot_idx];
    if (owner == 0 || owner > LAR_MAX_SURFACES) return;
    LarSurface *s = &drv->surfaces[owner - 1];
    if (!s->in_use || !s->uses_slot || s->slot_idx != slot_idx ||
        s->slot_gen != c->slot_gen[slot_idx]) {
        c->slot_owner[slot_idx] = 0;
        return;
    }
    uint32_t bytes = s->uv_offset + s->uv_stride * (s->frame_h / 2u);
    if (bytes > 0 && c->shm_base && bytes <= c->slot_size) {
        if (s->local_nv12_mapped < bytes) {
            if (s->local_nv12) lar_free_pages(s->local_nv12, s->local_nv12_mapped);
            s->local_nv12 = (uint8_t *)lar_alloc_pages(bytes, &s->local_nv12_mapped);
        }
        if (s->local_nv12) {
            lar_memcpy(s->local_nv12, c->shm_base + (size_t)slot_idx * (size_t)c->slot_size, bytes);
        }
    }
    s->uses_slot = 0;
    c->slot_owner[slot_idx] = 0;
}

static void attach_decoded_meta(LarDriver *drv, LarContext *c, const VpuFrameMeta *m) {
    if (m->slot_idx >= c->num_slots) return;

    /* Find the VASurfaceID corresponding to m->pts_us. */
    VASurfaceID target = 0;
    for (int i = 0; i < LAR_PTS_RING; i++) {
        if (c->pts_map[i].pts_us == m->pts_us && c->pts_map[i].surf_id != 0) {
            target = c->pts_map[i].surf_id;
            c->pts_map[i].surf_id = 0;
            break;
        }
    }
    if (target == 0 || target > LAR_MAX_SURFACES) {
        /* Fallback: attach to earliest pending surface on this context. */
        uint64_t best_pts = ~0ULL;
        for (int i = 0; i < LAR_MAX_SURFACES; i++) {
            LarSurface *cand = &drv->surfaces[i];
            if (cand->in_use && cand->pending_decode && !cand->has_frame &&
                cand->submit_pts < best_pts) {
                best_pts = cand->submit_pts;
                target = (VASurfaceID)(i + 1);
            }
        }
    }
    if (target == 0 || target > LAR_MAX_SURFACES) return;

    detach_slot_owner(drv, c, m->slot_idx);
    c->slot_gen[m->slot_idx]++;
    c->slot_owner[m->slot_idx] = target;

    LarSurface *s = &drv->surfaces[target - 1];
    s->frame_w = m->width;
    s->frame_h = m->height;
    s->y_stride = m->y_stride;
    s->uv_stride = m->uv_stride;
    s->y_offset = m->y_offset;
    s->uv_offset = m->uv_offset;
    s->uses_slot = 1;
    s->slot_idx = m->slot_idx;
    s->slot_gen = c->slot_gen[m->slot_idx];
    s->pending_decode = 0;
    s->has_frame = 1;
}

static int poll_context_once(LarDriver *drv, LarContext *c, uint32_t wait_ms, uint16_t flags) {
    if (!c->session_open || c->vpu_fd < 0) return -1;
    uint8_t req[4];
    put_le32(req, wait_ms);
    if (vpu_send_req(c->vpu_fd, VPU_CMD_POLL_OUTPUT, flags, req, sizeof(req)) < 0) return -1;

    int32_t st = -1;
    uint8_t body[36];
    uint32_t blen = 0;
    if (vpu_recv_reply(c->vpu_fd, &st, NULL, body, sizeof(body), &blen, NULL) < 0) return -1;
    if (st == VPU_STATUS_OK && blen >= 36) {
        VpuFrameMeta m;
        vpu_decode_meta(body, &m);
        attach_decoded_meta(drv, c, &m);
        return 1;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* VA-API VTable Implementation                                               */
/* -------------------------------------------------------------------------- */

static uint32_t lar_codec_for_profile(VAProfile profile) {
    switch (profile) {
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
            return VPU_CODEC_H264;
        case VAProfileHEVCMain:
            return VPU_CODEC_HEVC;
        case VAProfileVP9Profile0:
            return VPU_CODEC_VP9;
        default:
            return 0;
    }
}

static VAStatus lar_vaQueryConfigProfiles(VADriverContextP ctx, VAProfile *profile_list,
                                          int *num_profiles) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    int n = 0;
    if (drv->codec_mask & VPU_CODEC_H264) {
        profile_list[n++] = VAProfileH264ConstrainedBaseline;
        profile_list[n++] = VAProfileH264Main;
        profile_list[n++] = VAProfileH264High;
    }
    if (drv->codec_mask & VPU_CODEC_HEVC) {
        profile_list[n++] = VAProfileHEVCMain;
    }
    if (drv->codec_mask & VPU_CODEC_VP9) {
        profile_list[n++] = VAProfileVP9Profile0;
    }
    *num_profiles = n;
    return VA_STATUS_SUCCESS;
}

static int lar_profile_supported(LarDriver *drv, VAProfile profile) {
    uint32_t cid = lar_codec_for_profile(profile);
    return cid != 0 && (drv->codec_mask & cid) != 0;
}

static VAStatus lar_vaQueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile,
                                             VAEntrypoint *entrypoint_list, int *num_entrypoints) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (!lar_profile_supported(drv, profile)) {
        *num_entrypoints = 0;
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    entrypoint_list[0] = VAEntrypointVLD;
    *num_entrypoints = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaGetConfigAttributes(VADriverContextP ctx, VAProfile profile,
                                          VAEntrypoint entrypoint, VAConfigAttrib *attrib_list,
                                          int num_attribs) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (!lar_profile_supported(drv, profile)) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    if (entrypoint != VAEntrypointVLD) return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;

    for (int i = 0; i < num_attribs; i++) {
        switch (attrib_list[i].type) {
            case VAConfigAttribRTFormat:
                attrib_list[i].value = VA_RT_FORMAT_YUV420;
                break;
            case VAConfigAttribMaxPictureWidth:
                attrib_list[i].value = drv->max_w;
                break;
            case VAConfigAttribMaxPictureHeight:
                attrib_list[i].value = drv->max_h;
                break;
            default:
                attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
                break;
        }
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaCreateConfig(VADriverContextP ctx, VAProfile profile,
                                   VAEntrypoint entrypoint, VAConfigAttrib *attrib_list,
                                   int num_attribs, VAConfigID *config_id) {
    (void)attrib_list;
    (void)num_attribs;
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (!lar_profile_supported(drv, profile)) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    if (entrypoint != VAEntrypointVLD) return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;

    lar_lock(&drv->lock);
    for (int i = 0; i < LAR_MAX_CONFIGS; i++) {
        if (!drv->configs[i].in_use) {
            drv->configs[i].in_use = 1;
            drv->configs[i].profile = profile;
            drv->configs[i].entrypoint = entrypoint;
            *config_id = (VAConfigID)(i + 1);
            lar_unlock(&drv->lock);
            return VA_STATUS_SUCCESS;
        }
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus lar_vaDestroyConfig(VADriverContextP ctx, VAConfigID config_id) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (config_id == 0 || config_id > LAR_MAX_CONFIGS) return VA_STATUS_ERROR_INVALID_CONFIG;
    lar_lock(&drv->lock);
    drv->configs[config_id - 1].in_use = 0;
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaQueryConfigAttributes(VADriverContextP ctx, VAConfigID config_id,
                                            VAProfile *profile, VAEntrypoint *entrypoint,
                                            VAConfigAttrib *attrib_list, int *num_attribs) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (config_id == 0 || config_id > LAR_MAX_CONFIGS || !drv->configs[config_id - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    *profile = drv->configs[config_id - 1].profile;
    *entrypoint = drv->configs[config_id - 1].entrypoint;
    attrib_list[0].type = VAConfigAttribRTFormat;
    attrib_list[0].value = VA_RT_FORMAT_YUV420;
    *num_attribs = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaQuerySurfaceAttributes(VADriverContextP ctx, VAConfigID config,
                                             VASurfaceAttrib *attrib_list,
                                             unsigned int *num_attribs) {
    (void)config;
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    const unsigned int count = 6;
    if (!attrib_list) {
        *num_attribs = count;
        return VA_STATUS_SUCCESS;
    }
    if (*num_attribs < count) {
        *num_attribs = count;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    lar_memset(attrib_list, 0, sizeof(VASurfaceAttrib) * count);

    attrib_list[0].type = VASurfaceAttribPixelFormat;
    attrib_list[0].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
    attrib_list[0].value.type = VAGenericValueTypeInteger;
    attrib_list[0].value.value.i = (int)VA_FOURCC_NV12;

    attrib_list[1].type = VASurfaceAttribMinWidth;
    attrib_list[1].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[1].value.type = VAGenericValueTypeInteger;
    attrib_list[1].value.value.i = 64;

    attrib_list[2].type = VASurfaceAttribMaxWidth;
    attrib_list[2].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[2].value.type = VAGenericValueTypeInteger;
    attrib_list[2].value.value.i = (int)drv->max_w;

    attrib_list[3].type = VASurfaceAttribMinHeight;
    attrib_list[3].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[3].value.type = VAGenericValueTypeInteger;
    attrib_list[3].value.value.i = 64;

    attrib_list[4].type = VASurfaceAttribMaxHeight;
    attrib_list[4].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[4].value.type = VAGenericValueTypeInteger;
    attrib_list[4].value.value.i = (int)drv->max_h;

    attrib_list[5].type = VASurfaceAttribMemoryType;
    attrib_list[5].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
    attrib_list[5].value.type = VAGenericValueTypeInteger;
    attrib_list[5].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_VA;

    *num_attribs = count;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaCreateSurfaces2(VADriverContextP ctx, unsigned int format,
                                      unsigned int width, unsigned int height,
                                      VASurfaceID *surfaces, unsigned int num_surfaces,
                                      VASurfaceAttrib *attrib_list, unsigned int num_attribs) {
    (void)attrib_list;
    (void)num_attribs;
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (format != VA_RT_FORMAT_YUV420) return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    if (num_surfaces == 0 || !surfaces) return VA_STATUS_ERROR_INVALID_PARAMETER;

    lar_lock(&drv->lock);
    unsigned int created = 0;
    for (int i = 0; i < LAR_MAX_SURFACES && created < num_surfaces; i++) {
        if (!drv->surfaces[i].in_use) {
            LarSurface *s = &drv->surfaces[i];
            lar_memset(s, 0, sizeof(*s));
            s->in_use = 1;
            s->width = width;
            s->height = height;
            s->rt_format = format;
            surfaces[created++] = (VASurfaceID)(i + 1);
        }
    }
    if (created < num_surfaces) {
        for (unsigned int j = 0; j < created; j++) {
            drv->surfaces[surfaces[j] - 1].in_use = 0;
        }
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaCreateSurfaces(VADriverContextP ctx, int width, int height, int format,
                                     int num_surfaces, VASurfaceID *surfaces) {
    return lar_vaCreateSurfaces2(ctx, (unsigned int)format, (unsigned int)width,
                                 (unsigned int)height, surfaces, (unsigned int)num_surfaces,
                                 NULL, 0);
}

static VAStatus lar_vaDestroySurfaces(VADriverContextP ctx, VASurfaceID *surface_list,
                                      int num_surfaces) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    lar_lock(&drv->lock);
    for (int i = 0; i < num_surfaces; i++) {
        VASurfaceID id = surface_list[i];
        if (id > 0 && id <= LAR_MAX_SURFACES) {
            LarSurface *s = &drv->surfaces[id - 1];
            if (s->local_nv12) {
                lar_free_pages(s->local_nv12, s->local_nv12_mapped);
            }
            lar_memset(s, 0, sizeof(*s));
        }
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaCreateContext(VADriverContextP ctx, VAConfigID config_id,
                                    int picture_width, int picture_height, int flag,
                                    VASurfaceID *render_targets, int num_render_targets,
                                    VAContextID *context) {
    (void)flag;
    (void)render_targets;
    (void)num_render_targets;
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (config_id == 0 || config_id > LAR_MAX_CONFIGS || !drv->configs[config_id - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    lar_lock(&drv->lock);
    for (int i = 0; i < LAR_MAX_CONTEXTS; i++) {
        if (!drv->contexts[i].in_use) {
            LarContext *c = &drv->contexts[i];
            lar_memset(c, 0, sizeof(*c));
            c->in_use = 1;
            c->config_id = config_id;
            c->profile = drv->configs[config_id - 1].profile;
            c->codec_id = lar_codec_for_profile(c->profile);
            c->width = (uint32_t)(picture_width > 0 ? picture_width : 1280);
            c->height = (uint32_t)(picture_height > 0 ? picture_height : 720);
            c->vpu_fd = -1;
            c->memfd = -1;
            *context = (VAContextID)(i + 1);
            lar_unlock(&drv->lock);
            return VA_STATUS_SUCCESS;
        }
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static void close_context_resources(LarDriver *drv, LarContext *c) {
    for (int s = 0; s < VPU_MAX_SLOTS; s++) {
        detach_slot_owner(drv, c, (uint32_t)s);
    }
    if (c->vpu_fd >= 0) {
        if (c->session_open) {
            (void)vpu_send_req(c->vpu_fd, VPU_CMD_CLOSE_SESSION, 0, NULL, 0);
            (void)vpu_recv_reply(c->vpu_fd, NULL, NULL, NULL, 0, NULL, NULL);
        }
        lar_sys1(LAR_SYS_close, c->vpu_fd);
        c->vpu_fd = -1;
    }
    if (c->shm_base && c->shm_total > 0) {
        lar_free_pages(c->shm_base, c->shm_total);
        c->shm_base = NULL;
    }
    if (c->memfd >= 0) {
        lar_sys1(LAR_SYS_close, c->memfd);
        c->memfd = -1;
    }
    if (c->slice_accum) {
        lar_free_pages(c->slice_accum, c->slice_accum_cap);
        c->slice_accum = NULL;
    }
    if (c->au_buf) {
        lar_free_pages(c->au_buf, c->au_buf_cap);
        c->au_buf = NULL;
    }
    lar_memset(c, 0, sizeof(*c));
    c->vpu_fd = -1;
    c->memfd = -1;
}

static VAStatus lar_vaDestroyContext(VADriverContextP ctx, VAContextID context) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (context == 0 || context > LAR_MAX_CONTEXTS) return VA_STATUS_ERROR_INVALID_CONTEXT;
    lar_lock(&drv->lock);
    if (drv->contexts[context - 1].in_use) {
        close_context_resources(drv, &drv->contexts[context - 1]);
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaCreateBuffer(VADriverContextP ctx, VAContextID context, VABufferType type,
                                   unsigned int size, unsigned int num_elements, void *data,
                                   VABufferID *buf_id) {
    (void)context;
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    size_t total = (size_t)size * (size_t)(num_elements ? num_elements : 1u);
    if (total == 0) total = 1;

    lar_lock(&drv->lock);
    for (int i = 0; i < LAR_MAX_BUFFERS; i++) {
        if (!drv->buffers[i].in_use) {
            size_t mapped = 0;
            uint8_t *mem = (uint8_t *)lar_alloc_pages(total, &mapped);
            if (!mem) {
                lar_unlock(&drv->lock);
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
            if (data) lar_memcpy(mem, data, total);
            drv->buffers[i].in_use = 1;
            drv->buffers[i].type = type;
            drv->buffers[i].size = size;
            drv->buffers[i].num_elements = num_elements ? num_elements : 1u;
            drv->buffers[i].data = mem;
            drv->buffers[i].mapped_size = mapped;
            drv->buffers[i].external_ptr = 0;
            *buf_id = (VABufferID)(i + 1);
            lar_unlock(&drv->lock);
            return VA_STATUS_SUCCESS;
        }
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus lar_vaBufferSetNumElements(VADriverContextP ctx, VABufferID buf_id,
                                           unsigned int num_elements) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (buf_id == 0 || buf_id > LAR_MAX_BUFFERS || !drv->buffers[buf_id - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    drv->buffers[buf_id - 1].num_elements = num_elements;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaMapBuffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (buf_id == 0 || buf_id > LAR_MAX_BUFFERS || !drv->buffers[buf_id - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    *pbuf = drv->buffers[buf_id - 1].data;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaMapBuffer2(VADriverContextP ctx, VABufferID buf_id, void **pbuf,
                                 uint32_t flags) {
    (void)flags;
    return lar_vaMapBuffer(ctx, buf_id, pbuf);
}

static VAStatus lar_vaUnmapBuffer(VADriverContextP ctx, VABufferID buf_id) {
    (void)ctx;
    (void)buf_id;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaDestroyBuffer(VADriverContextP ctx, VABufferID buffer_id) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (buffer_id == 0 || buffer_id > LAR_MAX_BUFFERS) return VA_STATUS_ERROR_INVALID_BUFFER;
    lar_lock(&drv->lock);
    LarBuffer *b = &drv->buffers[buffer_id - 1];
    if (b->in_use) {
        if (!b->external_ptr && b->data) {
            lar_free_pages(b->data, b->mapped_size);
        }
        lar_memset(b, 0, sizeof(*b));
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaBufferInfo(VADriverContextP ctx, VABufferID buf_id, VABufferType *type,
                                 unsigned int *size, unsigned int *num_elements) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (buf_id == 0 || buf_id > LAR_MAX_BUFFERS || !drv->buffers[buf_id - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    LarBuffer *b = &drv->buffers[buf_id - 1];
    if (type) *type = b->type;
    if (size) *size = b->size;
    if (num_elements) *num_elements = b->num_elements;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaBeginPicture(VADriverContextP ctx, VAContextID context,
                                   VASurfaceID render_target) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (context == 0 || context > LAR_MAX_CONTEXTS || !drv->contexts[context - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (render_target == 0 || render_target > LAR_MAX_SURFACES ||
        !drv->surfaces[render_target - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    lar_lock(&drv->lock);
    LarContext *c = &drv->contexts[context - 1];
    c->cur_target = render_target;
    c->has_pic_param = 0;
    c->num_slices = 0;
    c->param_slice_cursor = 0;
    c->slice_accum_len = 0;
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaRenderPicture(VADriverContextP ctx, VAContextID context,
                                    VABufferID *buffers, int num_buffers) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (context == 0 || context > LAR_MAX_CONTEXTS || !drv->contexts[context - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    lar_lock(&drv->lock);
    LarContext *c = &drv->contexts[context - 1];
    for (int i = 0; i < num_buffers; i++) {
        VABufferID bid = buffers[i];
        if (bid == 0 || bid > LAR_MAX_BUFFERS || !drv->buffers[bid - 1].in_use) continue;
        LarBuffer *b = &drv->buffers[bid - 1];

        if (b->type == VAPictureParameterBufferType) {
            if (c->codec_id == VPU_CODEC_H264 && b->size >= sizeof(VAPictureParameterBufferH264)) {
                lar_memcpy(&c->cur_pic_h264, b->data, sizeof(VAPictureParameterBufferH264));
                c->has_pic_param = 1;
            } else if (c->codec_id == VPU_CODEC_HEVC &&
                       b->size >= sizeof(VAPictureParameterBufferHEVC)) {
                lar_memcpy(&c->cur_pic_hevc, b->data, sizeof(VAPictureParameterBufferHEVC));
                c->has_pic_param = 1;
            } else if (c->codec_id == VPU_CODEC_VP9 &&
                       b->size >= sizeof(VADecPictureParameterBufferVP9)) {
                lar_memcpy(&c->cur_pic_vp9, b->data, sizeof(VADecPictureParameterBufferVP9));
                c->has_pic_param = 1;
            } else if (c->codec_id == VPU_CODEC_AV1 &&
                       b->size >= sizeof(VADecPictureParameterBufferAV1)) {
                lar_memcpy(&c->cur_pic_av1, b->data, sizeof(VADecPictureParameterBufferAV1));
                c->has_pic_param = 1;
            }
        } else if (b->type == VASliceParameterBufferType) {
            const uint8_t *raw = b->data;
            for (unsigned int e = 0; e < b->num_elements && c->num_slices < LAR_MAX_SLICES; e++) {
                PendingSlice *ps = &c->slices[c->num_slices];
                ps->data_off = 0;
                ps->data_size = 0;
                ps->num_ref_l0 = 0;
                ps->num_ref_l1 = 0;
                if (c->codec_id == VPU_CODEC_H264 && b->size >= sizeof(VASliceParameterBufferH264)) {
                    const VASliceParameterBufferH264 *sp =
                        (const VASliceParameterBufferH264 *)(raw + (size_t)e * b->size);
                    ps->slice_offset = sp->slice_data_offset;
                    ps->slice_size = sp->slice_data_size;
                    ps->num_ref_l0 = sp->num_ref_idx_l0_active_minus1;
                    ps->num_ref_l1 = sp->num_ref_idx_l1_active_minus1;
                    c->num_slices++;
                } else if (c->codec_id == VPU_CODEC_HEVC &&
                           b->size >= sizeof(VASliceParameterBufferHEVC)) {
                    const VASliceParameterBufferHEVC *sp =
                        (const VASliceParameterBufferHEVC *)(raw + (size_t)e * b->size);
                    ps->slice_offset = sp->slice_data_offset;
                    ps->slice_size = sp->slice_data_size;
                    ps->num_ref_l0 = sp->num_ref_idx_l0_active_minus1;
                    ps->num_ref_l1 = sp->num_ref_idx_l1_active_minus1;
                    c->num_slices++;
                } else if (c->codec_id == VPU_CODEC_VP9 &&
                           b->size >= sizeof(VASliceParameterBufferVP9)) {
                    const VASliceParameterBufferVP9 *sp =
                        (const VASliceParameterBufferVP9 *)(raw + (size_t)e * b->size);
                    ps->slice_offset = sp->slice_data_offset;
                    ps->slice_size = sp->slice_data_size;
                    c->num_slices++;
                } else if (c->codec_id == VPU_CODEC_AV1 &&
                           b->size >= sizeof(VASliceParameterBufferAV1)) {
                    const VASliceParameterBufferAV1 *sp =
                        (const VASliceParameterBufferAV1 *)(raw + (size_t)e * b->size);
                    ps->slice_offset = sp->slice_data_offset;
                    ps->slice_size = sp->slice_data_size;
                    c->num_slices++;
                }
            }
        } else if (b->type == VASliceDataBufferType) {
            uint32_t dlen = b->size * b->num_elements;
            if (dlen > 0 && ensure_buf_cap(&c->slice_accum, &c->slice_accum_cap,
                                           c->slice_accum_len + dlen)) {
                uint32_t base_off = (uint32_t)c->slice_accum_len;
                lar_memcpy(c->slice_accum + base_off, b->data, dlen);
                c->slice_accum_len += dlen;

                /* Bind this slice data buffer to all slice params waiting for data. */
                while (c->param_slice_cursor < c->num_slices) {
                    PendingSlice *ps = &c->slices[c->param_slice_cursor++];
                    ps->data_off = base_off;
                    ps->data_size = dlen;
                }
            }
        }
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static int open_vpu_session(LarDriver *drv, LarContext *c,
                            const uint8_t *csd0, uint32_t csd0_len,
                            const uint8_t *csd1, uint32_t csd1_len) {
    int fd = vpu_connect_path(drv->socket_path);
    if (fd < 0) fd = vpu_resolve_and_connect(drv->socket_path, sizeof(drv->socket_path));
    if (fd < 0) return 0;

    uint8_t req[20 + 1024];
    if (csd0_len + csd1_len > 1024u) {
        lar_sys1(LAR_SYS_close, fd);
        return 0;
    }
    put_le32(req + 0, c->codec_id);
    put_le32(req + 4, c->width);
    put_le32(req + 8, c->height);
    put_le32(req + 12, csd0_len);
    put_le32(req + 16, csd1_len);
    if (csd0_len) lar_memcpy(req + 20, csd0, csd0_len);
    if (csd1_len) lar_memcpy(req + 20 + csd0_len, csd1, csd1_len);

    if (vpu_send_req(fd, VPU_CMD_OPEN_SESSION, 0, req, 20u + csd0_len + csd1_len) < 0) {
        lar_sys1(LAR_SYS_close, fd);
        return 0;
    }

    int32_t st = -1;
    uint8_t body[12];
    uint32_t blen = 0;
    int memfd = -1;
    if (vpu_recv_reply(fd, &st, NULL, body, sizeof(body), &blen, &memfd) < 0 ||
        st != VPU_STATUS_OK || blen < 12 || memfd < 0) {
        if (memfd >= 0) lar_sys1(LAR_SYS_close, memfd);
        lar_sys1(LAR_SYS_close, fd);
        return 0;
    }

    uint32_t slot_size = get_le32(body + 0);
    uint32_t num_slots = get_le32(body + 4);
    uint32_t total_size = get_le32(body + 8);
    if (num_slots > VPU_MAX_SLOTS) num_slots = VPU_MAX_SLOTS;

    long mapped = lar_sys6(LAR_SYS_mmap, 0, (long)total_size, PROT_READ | PROT_WRITE,
                           MAP_SHARED, memfd, 0);
    if (mapped < 0 && mapped > -4096) {
        lar_sys1(LAR_SYS_close, memfd);
        lar_sys1(LAR_SYS_close, fd);
        return 0;
    }

    c->vpu_fd = fd;
    c->memfd = memfd;
    c->shm_base = (uint8_t *)mapped;
    c->shm_total = total_size;
    c->slot_size = slot_size;
    c->num_slots = num_slots;
    c->session_open = 1;
    return 1;
}

static VAStatus lar_vaEndPicture(VADriverContextP ctx, VAContextID context) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (context == 0 || context > LAR_MAX_CONTEXTS || !drv->contexts[context - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    lar_lock(&drv->lock);
    LarContext *c = &drv->contexts[context - 1];
    if (!c->has_pic_param || !c->slice_accum || c->slice_accum_len == 0) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    uint64_t pts_us = (++c->submit_seq) * 1000ULL;
    size_t pos = 0;
    uint16_t flags = 0;
    int expect_output = 1;

    if (c->codec_id == VPU_CODEC_H264) {
        if (c->num_slices == 0) {
            lar_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        PendingSlice *s0 = &c->slices[0];
        const uint8_t *first_ptr = NULL;
        uint32_t first_len = 0;
        if (s0->data_off + s0->slice_offset < c->slice_accum_len) {
            first_ptr = c->slice_accum + s0->data_off + s0->slice_offset;
            uint32_t avail = (uint32_t)(c->slice_accum_len - (s0->data_off + s0->slice_offset));
            first_len = s0->slice_size <= avail ? s0->slice_size : avail;
        }
        uint8_t nal_hdr = 0x41;
        uint32_t pps_id = 0;
        parse_slice_nal_and_pps_id(first_ptr, first_len, &nal_hdr, &pps_id);
        int is_idr = ((nal_hdr & 0x1Fu) == 5u);
        if (is_idr) flags |= VPU_FLAG_KEYFRAME;

        uint8_t sps[256];
        uint8_t pps[256];
        uint32_t sps_len = build_h264_sps(c->profile, c->width, c->height, &c->cur_pic_h264,
                                          sps, sizeof(sps));
        uint32_t pps_len = build_h264_pps(pps_id, &c->cur_pic_h264, s0->num_ref_l0, s0->num_ref_l1,
                                          pps, sizeof(pps));

        if (!c->session_open) {
            if (!open_vpu_session(drv, c, sps, sps_len, pps, pps_len)) {
                lar_unlock(&drv->lock);
                return VA_STATUS_ERROR_DECODING_ERROR;
            }
        }

        int sps_changed = (sps_len != c->last_sps_len ||
                           lar_memcmp(sps, c->last_sps, sps_len) != 0);
        int pps_changed = (pps_len != c->last_pps_len ||
                           lar_memcmp(pps, c->last_pps, pps_len) != 0);

        size_t max_au = 8u + sps_len + pps_len + c->slice_accum_len + (size_t)c->num_slices * 4u + 16u;
        if (!ensure_buf_cap(&c->au_buf, &c->au_buf_cap, max_au)) {
            lar_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }

        put_le64(c->au_buf + pos, pts_us);
        pos += 8;

        /* Emit SPS only on IDR or true SPS changes (never re-emit SPS mid-GOP when only
         * PPS changes, as Codec2 treats mid-GOP SPS as a sequence reset and drops DPB). */
        if (is_idr || sps_changed) {
            lar_memcpy(c->au_buf + pos, sps, sps_len);
            pos += sps_len;
            lar_memcpy(c->last_sps, sps, sps_len);
            c->last_sps_len = sps_len;
        }
        if (is_idr || sps_changed || pps_changed) {
            lar_memcpy(c->au_buf + pos, pps, pps_len);
            pos += pps_len;
            lar_memcpy(c->last_pps, pps, pps_len);
            c->last_pps_len = pps_len;
        }

        for (uint32_t i = 0; i < c->num_slices; i++) {
            PendingSlice *ps = &c->slices[i];
            size_t start = (size_t)ps->data_off + (size_t)ps->slice_offset;
            if (start >= c->slice_accum_len) continue;
            size_t avail = c->slice_accum_len - start;
            size_t len = ps->slice_size <= avail ? ps->slice_size : avail;
            if (len == 0) continue;

            const uint8_t *sp = c->slice_accum + start;
            int has_sc = (len >= 4 && sp[0] == 0 && sp[1] == 0 && sp[2] == 0 && sp[3] == 1) ||
                         (len >= 3 && sp[0] == 0 && sp[1] == 0 && sp[2] == 1);
            if (!has_sc) {
                c->au_buf[pos++] = 0x00;
                c->au_buf[pos++] = 0x00;
                c->au_buf[pos++] = 0x00;
                c->au_buf[pos++] = 0x01;
            }
            lar_memcpy(c->au_buf + pos, sp, len);
            pos += len;
        }
    } else if (c->codec_id == VPU_CODEC_HEVC) {
        if (c->num_slices == 0) {
            lar_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        PendingSlice *s0 = &c->slices[0];
        const uint8_t *first_ptr = NULL;
        uint32_t first_len = 0;
        if (s0->data_off + s0->slice_offset < c->slice_accum_len) {
            first_ptr = c->slice_accum + s0->data_off + s0->slice_offset;
            uint32_t avail = (uint32_t)(c->slice_accum_len - (s0->data_off + s0->slice_offset));
            first_len = s0->slice_size <= avail ? s0->slice_size : avail;
        }
        uint8_t nal_type = 1;
        uint32_t pps_id = 0;
        parse_hevc_slice_nal_and_pps_id(first_ptr, first_len, &nal_type, &pps_id);
        int is_irap = (nal_type >= 16u && nal_type <= 21u);
        if (is_irap) flags |= VPU_FLAG_KEYFRAME;

        uint8_t vps[256];
        uint8_t sps[256];
        uint8_t pps[256];
        uint32_t vps_len = build_hevc_vps(&c->cur_pic_hevc, vps, sizeof(vps));
        uint32_t sps_len = build_hevc_sps(c->width, c->height, &c->cur_pic_hevc, sps, sizeof(sps));
        uint32_t pps_len = build_hevc_pps(pps_id, &c->cur_pic_hevc, pps, sizeof(pps));

        if (!c->session_open) {
            uint8_t csd[768];
            lar_memcpy(csd, vps, vps_len);
            lar_memcpy(csd + vps_len, sps, sps_len);
            lar_memcpy(csd + vps_len + sps_len, pps, pps_len);
            if (!open_vpu_session(drv, c, csd, vps_len + sps_len + pps_len, NULL, 0)) {
                lar_unlock(&drv->lock);
                return VA_STATUS_ERROR_DECODING_ERROR;
            }
        }

        int vps_changed = (vps_len != c->last_vps_len ||
                           lar_memcmp(vps, c->last_vps, vps_len) != 0);
        int sps_changed = (sps_len != c->last_sps_len ||
                           lar_memcmp(sps, c->last_sps, sps_len) != 0);
        int pps_changed = (pps_len != c->last_pps_len ||
                           lar_memcmp(pps, c->last_pps, pps_len) != 0);

        size_t max_au = 8u + vps_len + sps_len + pps_len + c->slice_accum_len +
                        (size_t)c->num_slices * 4u + 16u;
        if (!ensure_buf_cap(&c->au_buf, &c->au_buf_cap, max_au)) {
            lar_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }

        put_le64(c->au_buf + pos, pts_us);
        pos += 8;

        if (is_irap || vps_changed || sps_changed) {
            lar_memcpy(c->au_buf + pos, vps, vps_len);
            pos += vps_len;
            lar_memcpy(c->au_buf + pos, sps, sps_len);
            pos += sps_len;
            lar_memcpy(c->last_vps, vps, vps_len);
            c->last_vps_len = vps_len;
            lar_memcpy(c->last_sps, sps, sps_len);
            c->last_sps_len = sps_len;
        }
        if (is_irap || vps_changed || sps_changed || pps_changed) {
            lar_memcpy(c->au_buf + pos, pps, pps_len);
            pos += pps_len;
            lar_memcpy(c->last_pps, pps, pps_len);
            c->last_pps_len = pps_len;
        }

        for (uint32_t i = 0; i < c->num_slices; i++) {
            PendingSlice *ps = &c->slices[i];
            size_t start = (size_t)ps->data_off + (size_t)ps->slice_offset;
            if (start >= c->slice_accum_len) continue;
            size_t avail = c->slice_accum_len - start;
            size_t len = ps->slice_size <= avail ? ps->slice_size : avail;
            if (len == 0) continue;

            const uint8_t *sp = c->slice_accum + start;
            int has_sc = (len >= 4 && sp[0] == 0 && sp[1] == 0 && sp[2] == 0 && sp[3] == 1) ||
                         (len >= 3 && sp[0] == 0 && sp[1] == 0 && sp[2] == 1);
            if (!has_sc) {
                c->au_buf[pos++] = 0x00;
                c->au_buf[pos++] = 0x00;
                c->au_buf[pos++] = 0x00;
                c->au_buf[pos++] = 0x01;
            }
            lar_memcpy(c->au_buf + pos, sp, len);
            pos += len;
        }
    } else if (c->codec_id == VPU_CODEC_VP9) {
        if (!c->session_open) {
            if (c->cur_pic_vp9.frame_width > 0 && c->cur_pic_vp9.frame_height > 0) {
                c->width = c->cur_pic_vp9.frame_width;
                c->height = c->cur_pic_vp9.frame_height;
            }
            if (!open_vpu_session(drv, c, NULL, 0, NULL, 0)) {
                lar_unlock(&drv->lock);
                return VA_STATUS_ERROR_DECODING_ERROR;
            }
        }
        int is_key = (c->cur_pic_vp9.pic_fields.bits.frame_type == 0u);
        int show_frame = (c->cur_pic_vp9.pic_fields.bits.show_frame != 0u);
        if (is_key) flags |= VPU_FLAG_KEYFRAME;
        if (!show_frame) {
            flags |= VPU_FLAG_NO_OUTPUT;
            expect_output = 0;
        }

        size_t flen = c->slice_accum_len;
        if (c->num_slices > 0 && c->slices[0].slice_size > 0 &&
            c->slices[0].slice_size <= c->slice_accum_len) {
            flen = c->slices[0].slice_size;
        }
        if (!ensure_buf_cap(&c->au_buf, &c->au_buf_cap, 8u + flen)) {
            lar_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        put_le64(c->au_buf, pts_us);
        lar_memcpy(c->au_buf + 8, c->slice_accum, flen);
        pos = 8u + flen;
    } else if (c->codec_id == VPU_CODEC_AV1) {
        uint8_t seq_obu[64];
        uint32_t seq_len = build_av1_seq_hdr_obu(&c->cur_pic_av1, seq_obu, sizeof(seq_obu));
        if (!c->session_open) {
            if (c->cur_pic_av1.frame_width_minus1 > 0 && c->cur_pic_av1.frame_height_minus1 > 0) {
                c->width = (uint32_t)c->cur_pic_av1.frame_width_minus1 + 1u;
                c->height = (uint32_t)c->cur_pic_av1.frame_height_minus1 + 1u;
            }
            if (!open_vpu_session(drv, c, seq_obu, seq_len, NULL, 0)) {
                lar_unlock(&drv->lock);
                return VA_STATUS_ERROR_DECODING_ERROR;
            }
        }
        int is_key = (c->cur_pic_av1.pic_info_fields.bits.frame_type == 0u);
        int show_frame = (c->cur_pic_av1.pic_info_fields.bits.show_frame != 0u);
        if (is_key) flags |= VPU_FLAG_KEYFRAME;
        if (!show_frame) {
            flags |= VPU_FLAG_NO_OUTPUT;
            expect_output = 0;
        }

        int seq_changed = (seq_len != c->last_sps_len ||
                           lar_memcmp(seq_obu, c->last_sps, seq_len) != 0);
        size_t max_au = 8u + 2u + seq_len + c->slice_accum_len + 16u;
        if (!ensure_buf_cap(&c->au_buf, &c->au_buf_cap, max_au)) {
            lar_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        put_le64(c->au_buf + pos, pts_us);
        pos += 8;

        /* Prepend Temporal Delimiter OBU (0x12 0x00) + Sequence Header on keyframe/change. */
        if (is_key || seq_changed) {
            c->au_buf[pos++] = 0x12u;
            c->au_buf[pos++] = 0x00u;
            if (seq_len > 0) {
                lar_memcpy(c->au_buf + pos, seq_obu, seq_len);
                pos += seq_len;
                lar_memcpy(c->last_sps, seq_obu, seq_len);
                c->last_sps_len = seq_len;
            }
        }
        lar_memcpy(c->au_buf + pos, c->slice_accum, c->slice_accum_len);
        pos += c->slice_accum_len;
    } else {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    /* Register surface <-> pts_us mapping before submitting to VPU. */
    uint32_t ring_idx = (uint32_t)(c->submit_seq % LAR_PTS_RING);
    c->pts_map[ring_idx].pts_us = pts_us;
    c->pts_map[ring_idx].surf_id = expect_output ? c->cur_target : 0;

    LarSurface *surf = &drv->surfaces[c->cur_target - 1];
    surf->last_ctx = context;
    surf->pending_decode = expect_output;
    surf->has_frame = 0;
    surf->submit_pts = pts_us;
    surf->uses_slot = 0;

    if (vpu_send_req(c->vpu_fd, VPU_CMD_DECODE_FRAME, flags, c->au_buf, (uint32_t)pos) < 0) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    int32_t st = -1;
    uint8_t body[36];
    uint32_t blen = 0;
    if (vpu_recv_reply(c->vpu_fd, &st, NULL, body, sizeof(body), &blen, NULL) < 0) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    if (st == VPU_STATUS_OK && blen >= 36) {
        VpuFrameMeta m;
        vpu_decode_meta(body, &m);
        attach_decoded_meta(drv, c, &m);
        /* Drain any additional immediately ready reordered frames without blocking. */
        while (poll_context_once(drv, c, 0, 0) > 0) {}
    }

    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaSyncSurface(VADriverContextP ctx, VASurfaceID render_target) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (render_target == 0 || render_target > LAR_MAX_SURFACES ||
        !drv->surfaces[render_target - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    lar_lock(&drv->lock);
    LarSurface *s = &drv->surfaces[render_target - 1];
    if (!s->pending_decode || s->has_frame) {
        lar_unlock(&drv->lock);
        return VA_STATUS_SUCCESS;
    }

    if (s->last_ctx > 0 && s->last_ctx <= LAR_MAX_CONTEXTS) {
        LarContext *c = &drv->contexts[s->last_ctx - 1];
        if (c->in_use && c->session_open) {
            /* Poll in crisp 2ms steps (up to 60ms) for low-latency wakeup without
             * injecting EOS mid-stream (flushing discards H.264 DPB references). */
            for (int i = 0; i < 30 && !s->has_frame; i++) {
                int r = poll_context_once(drv, c, 2, 0);
                if (r < 0) break;
            }
        }
    }

    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaSyncSurface2(VADriverContextP ctx, VASurfaceID surface, uint64_t timeout_ns) {
    (void)timeout_ns;
    return lar_vaSyncSurface(ctx, surface);
}

static VAStatus lar_vaQuerySurfaceStatus(VADriverContextP ctx, VASurfaceID render_target,
                                         VASurfaceStatus *status) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (render_target == 0 || render_target > LAR_MAX_SURFACES ||
        !drv->surfaces[render_target - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    *status = drv->surfaces[render_target - 1].pending_decode ? VASurfaceRendering : VASurfaceReady;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaQueryImageFormats(VADriverContextP ctx, VAImageFormat *format_list,
                                        int *num_formats) {
    (void)ctx;
    lar_memset(&format_list[0], 0, sizeof(VAImageFormat));
    format_list[0].fourcc = VA_FOURCC_NV12;
    format_list[0].byte_order = VA_LSB_FIRST;
    format_list[0].bits_per_pixel = 12;
    *num_formats = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaCreateImage(VADriverContextP ctx, VAImageFormat *format, int width,
                                  int height, VAImage *image) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (!format || !image || format->fourcc != VA_FOURCC_NV12 || width <= 0 || height <= 0) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }

    uint32_t w = (uint32_t)width;
    uint32_t h = (uint32_t)height;
    uint32_t y_stride = (w + 1u) & ~1u;
    uint32_t y_size = y_stride * ((h + 1u) & ~1u);
    uint32_t total = y_size + y_stride * (((h + 1u) & ~1u) / 2u);

    VABufferID bid = 0;
    VAStatus st = lar_vaCreateBuffer(ctx, 0, VAImageBufferType, total, 1, NULL, &bid);
    if (st != VA_STATUS_SUCCESS) return st;

    lar_lock(&drv->lock);
    for (int i = 0; i < LAR_MAX_IMAGES; i++) {
        if (!drv->images[i].in_use) {
            LarImage *im = &drv->images[i];
            lar_memset(im, 0, sizeof(*im));
            im->in_use = 1;
            im->buf_id = bid;
            im->is_derived = 0;
            im->image.image_id = (VAImageID)(i + 1);
            im->image.format = *format;
            im->image.format.fourcc = VA_FOURCC_NV12;
            im->image.format.byte_order = VA_LSB_FIRST;
            im->image.format.bits_per_pixel = 12;
            im->image.buf = bid;
            im->image.width = (uint16_t)w;
            im->image.height = (uint16_t)h;
            im->image.data_size = total;
            im->image.num_planes = 2;
            im->image.pitches[0] = y_stride;
            im->image.pitches[1] = y_stride;
            im->image.offsets[0] = 0;
            im->image.offsets[1] = y_size;
            *image = im->image;
            lar_unlock(&drv->lock);
            return VA_STATUS_SUCCESS;
        }
    }
    lar_unlock(&drv->lock);
    lar_vaDestroyBuffer(ctx, bid);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus lar_vaDeriveImage(VADriverContextP ctx, VASurfaceID surface, VAImage *image) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (surface == 0 || surface > LAR_MAX_SURFACES || !drv->surfaces[surface - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    /* Ensure the decoded NV12 frame is ready in shared memory before mapping. */
    (void)lar_vaSyncSurface(ctx, surface);

    lar_lock(&drv->lock);
    LarSurface *s = &drv->surfaces[surface - 1];
    uint32_t total = 0;
    uint8_t *nv12 = surface_nv12_ptr(drv, s, &total);
    if (!nv12 || !s->has_frame) {
        /* Surface has not been decoded yet: allocate a clean zeroed NV12 buffer. */
        uint32_t w = (s->width + 1u) & ~1u;
        uint32_t h = (s->height + 1u) & ~1u;
        uint32_t y_size = w * h;
        total = y_size + w * (h / 2u);
        if (s->local_nv12_mapped < total) {
            if (s->local_nv12) lar_free_pages(s->local_nv12, s->local_nv12_mapped);
            s->local_nv12 = (uint8_t *)lar_alloc_pages(total, &s->local_nv12_mapped);
        }
        if (!s->local_nv12) {
            lar_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        lar_memset(s->local_nv12, 16, y_size);
        lar_memset(s->local_nv12 + y_size, 128, w * (h / 2u));
        s->frame_w = w;
        s->frame_h = h;
        s->y_stride = w;
        s->uv_stride = w;
        s->y_offset = 0;
        s->uv_offset = y_size;
        nv12 = s->local_nv12;
    }

    int buf_slot = -1;
    for (int i = 0; i < LAR_MAX_BUFFERS; i++) {
        if (!drv->buffers[i].in_use) {
            buf_slot = i;
            break;
        }
    }
    int img_slot = -1;
    for (int i = 0; i < LAR_MAX_IMAGES; i++) {
        if (!drv->images[i].in_use) {
            img_slot = i;
            break;
        }
    }
    if (buf_slot < 0 || img_slot < 0) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    LarBuffer *b = &drv->buffers[buf_slot];
    b->in_use = 1;
    b->type = VAImageBufferType;
    b->size = total;
    b->num_elements = 1;
    b->data = nv12;
    b->mapped_size = 0;
    b->external_ptr = 1;

    LarImage *im = &drv->images[img_slot];
    lar_memset(im, 0, sizeof(*im));
    im->in_use = 1;
    im->buf_id = (VABufferID)(buf_slot + 1);
    im->is_derived = 1;
    im->image.image_id = (VAImageID)(img_slot + 1);
    im->image.format.fourcc = VA_FOURCC_NV12;
    im->image.format.byte_order = VA_LSB_FIRST;
    im->image.format.bits_per_pixel = 12;
    im->image.buf = im->buf_id;
    im->image.width = (uint16_t)s->frame_w;
    im->image.height = (uint16_t)s->frame_h;
    im->image.data_size = total;
    im->image.num_planes = 2;
    im->image.pitches[0] = s->y_stride;
    im->image.pitches[1] = s->uv_stride;
    im->image.offsets[0] = s->y_offset;
    im->image.offsets[1] = s->uv_offset;
    *image = im->image;

    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaDestroyImage(VADriverContextP ctx, VAImageID image) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (image == 0 || image > LAR_MAX_IMAGES) return VA_STATUS_ERROR_INVALID_IMAGE;

    lar_lock(&drv->lock);
    LarImage *im = &drv->images[image - 1];
    VABufferID bid = 0;
    if (im->in_use) {
        bid = im->buf_id;
        lar_memset(im, 0, sizeof(*im));
    }
    lar_unlock(&drv->lock);

    if (bid != 0) lar_vaDestroyBuffer(ctx, bid);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaGetImage(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                               unsigned int width, unsigned int height, VAImageID image) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (surface == 0 || surface > LAR_MAX_SURFACES || !drv->surfaces[surface - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (image == 0 || image > LAR_MAX_IMAGES || !drv->images[image - 1].in_use) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }

    (void)lar_vaSyncSurface(ctx, surface);

    lar_lock(&drv->lock);
    LarSurface *s = &drv->surfaces[surface - 1];
    LarImage *im = &drv->images[image - 1];
    LarBuffer *dst_b = &drv->buffers[im->buf_id - 1];
    uint32_t total = 0;
    uint8_t *src = surface_nv12_ptr(drv, s, &total);

    if (src && s->has_frame && dst_b->in_use && dst_b->data) {
        uint32_t sx = (uint32_t)(x > 0 ? x : 0);
        uint32_t sy = (uint32_t)(y > 0 ? y : 0);
        uint32_t cw = width;
        uint32_t ch = height;
        if (sx + cw > s->frame_w) cw = s->frame_w > sx ? s->frame_w - sx : 0;
        if (sy + ch > s->frame_h) ch = s->frame_h > sy ? s->frame_h - sy : 0;
        if (cw > im->image.width) cw = im->image.width;
        if (ch > im->image.height) ch = im->image.height;

        for (uint32_t r = 0; r < ch; r++) {
            const uint8_t *sr = src + s->y_offset + (sy + r) * s->y_stride + sx;
            uint8_t *dr = dst_b->data + im->image.offsets[0] + r * im->image.pitches[0];
            lar_memcpy(dr, sr, cw);
        }
        uint32_t cw_uv = cw & ~1u;
        for (uint32_t r = 0; r < ch / 2u; r++) {
            const uint8_t *sr = src + s->uv_offset + (sy / 2u + r) * s->uv_stride + (sx & ~1u);
            uint8_t *dr = dst_b->data + im->image.offsets[1] + r * im->image.pitches[1];
            lar_memcpy(dr, sr, cw_uv);
        }
    }
    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaPutImage(VADriverContextP ctx, VASurfaceID surface, VAImageID image,
                               int src_x, int src_y, unsigned int src_width,
                               unsigned int src_height, int dest_x, int dest_y,
                               unsigned int dest_width, unsigned int dest_height) {
    (void)ctx;
    (void)surface;
    (void)image;
    (void)src_x;
    (void)src_y;
    (void)src_width;
    (void)src_height;
    (void)dest_x;
    (void)dest_y;
    (void)dest_width;
    (void)dest_height;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus lar_vaQuerySubpictureFormats(VADriverContextP ctx, VAImageFormat *format_list,
                                             unsigned int *flags, unsigned int *num_formats) {
    (void)ctx;
    (void)format_list;
    (void)flags;
    if (num_formats) *num_formats = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaQueryDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                             int *num_attributes) {
    (void)ctx;
    (void)attr_list;
    if (num_attributes) *num_attributes = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaGetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                           int num_attributes) {
    (void)ctx;
    (void)attr_list;
    (void)num_attributes;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaSetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                           int num_attributes) {
    (void)ctx;
    (void)attr_list;
    (void)num_attributes;
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaExportSurfaceHandle(VADriverContextP ctx, VASurfaceID surface_id,
                                          uint32_t mem_type, uint32_t flags, void *descriptor) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (!descriptor) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    if (surface_id == 0 || surface_id > LAR_MAX_SURFACES) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    (void)lar_vaSyncSurface(ctx, surface_id);

    lar_lock(&drv->lock);
    LarSurface *s = &drv->surfaces[surface_id - 1];
    if (!s->in_use) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (!s->has_frame || !s->uses_slot || s->last_ctx == 0 || s->last_ctx > LAR_MAX_CONTEXTS) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    LarContext *c = &drv->contexts[s->last_ctx - 1];
    if (!c->in_use || c->memfd < 0 || s->slot_idx >= c->num_slots ||
        c->slot_gen[s->slot_idx] != s->slot_gen) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    long dup_fd = lar_sys1(LAR_SYS_dup, c->memfd);
    if (dup_fd < 0) {
        lar_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    uint32_t slot_base = s->slot_idx * c->slot_size;
    VADRMPRIMESurfaceDescriptor *desc = (VADRMPRIMESurfaceDescriptor *)descriptor;
    lar_memset(desc, 0, sizeof(*desc));
    desc->fourcc = VA_FOURCC_NV12;
    desc->width = s->frame_w;
    desc->height = s->frame_h;
    desc->num_objects = 1;
    desc->objects[0].fd = (int)dup_fd;
    desc->objects[0].size = (uint32_t)c->shm_total;
    desc->objects[0].drm_format_modifier = 0; /* DRM_FORMAT_MOD_LINEAR */

    if (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) {
        desc->num_layers = 1;
        desc->layers[0].drm_format = VA_FOURCC_NV12;
        desc->layers[0].num_planes = 2;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0] = slot_base + s->y_offset;
        desc->layers[0].pitch[0] = s->y_stride;
        desc->layers[0].object_index[1] = 0;
        desc->layers[0].offset[1] = slot_base + s->uv_offset;
        desc->layers[0].pitch[1] = s->uv_stride;
    } else {
        /* VA_EXPORT_SURFACE_SEPARATE_LAYERS (default): R8 + GR88 */
        desc->num_layers = 2;
        desc->layers[0].drm_format = 0x20203852u; /* DRM_FORMAT_R8   ('R8  ') */
        desc->layers[0].num_planes = 1;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0] = slot_base + s->y_offset;
        desc->layers[0].pitch[0] = s->y_stride;
        desc->layers[1].drm_format = 0x38385247u; /* DRM_FORMAT_GR88 ('GR88') */
        desc->layers[1].num_planes = 1;
        desc->layers[1].object_index[0] = 0;
        desc->layers[1].offset[0] = slot_base + s->uv_offset;
        desc->layers[1].pitch[0] = s->uv_stride;
    }

    lar_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus lar_vaUnimplemented(void) {
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus lar_vaTerminate(VADriverContextP ctx) {
    LarDriver *drv = (LarDriver *)ctx->pDriverData;
    if (!drv) return VA_STATUS_SUCCESS;

    for (int i = 0; i < LAR_MAX_CONTEXTS; i++) {
        if (drv->contexts[i].in_use) {
            close_context_resources(drv, &drv->contexts[i]);
        }
    }
    for (int i = 0; i < LAR_MAX_SURFACES; i++) {
        if (drv->surfaces[i].in_use && drv->surfaces[i].local_nv12) {
            lar_free_pages(drv->surfaces[i].local_nv12, drv->surfaces[i].local_nv12_mapped);
        }
    }
    for (int i = 0; i < LAR_MAX_BUFFERS; i++) {
        if (drv->buffers[i].in_use && !drv->buffers[i].external_ptr && drv->buffers[i].data) {
            lar_free_pages(drv->buffers[i].data, drv->buffers[i].mapped_size);
        }
    }

    size_t sz = (sizeof(LarDriver) + 4095u) & ~(size_t)4095u;
    lar_free_pages(drv, sz);
    ctx->pDriverData = NULL;
    return VA_STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Entrypoint & Multi-ABI Version Exports (libva 2.14 .. 2.25)                */
/* -------------------------------------------------------------------------- */

static VAStatus lar_driver_init_common(VADriverContextP ctx) {
    if (!ctx || !ctx->vtable) return VA_STATUS_ERROR_INVALID_CONTEXT;

    size_t mapped = 0;
    LarDriver *drv = (LarDriver *)lar_alloc_pages(sizeof(LarDriver), &mapped);
    if (!drv) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    lar_memset(drv, 0, sizeof(LarDriver));
    for (int i = 0; i < LAR_MAX_CONTEXTS; i++) {
        drv->contexts[i].vpu_fd = -1;
        drv->contexts[i].memfd = -1;
    }

    /* Probe Android VPU bridge capabilities via Unix socket. */
    int fd = vpu_resolve_and_connect(drv->socket_path, sizeof(drv->socket_path));
    if (fd < 0) {
        lar_free_pages(drv, mapped);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    int32_t st = -1;
    uint32_t mask = 0;
    uint8_t body[8];
    uint32_t blen = 0;
    int ok = (vpu_send_req(fd, VPU_CMD_QUERY_CAPS, 0, NULL, 0) == 0 &&
              vpu_recv_reply(fd, &st, &mask, body, sizeof(body), &blen, NULL) == 0 &&
              st == VPU_STATUS_OK && blen >= 8);
    lar_sys1(LAR_SYS_close, fd);
    if (!ok || mask == 0) {
        lar_free_pages(drv, mapped);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    drv->codec_mask = mask;
    drv->max_w = get_le32(body + 0);
    drv->max_h = get_le32(body + 4);
    if (drv->max_w < 1920) drv->max_w = 1920;
    if (drv->max_h < 1080) drv->max_h = 1080;

    ctx->pDriverData = drv;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;
    ctx->max_profiles = 16;
    ctx->max_entrypoints = 2;
    ctx->max_attributes = 8;
    ctx->max_image_formats = 2;
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 1;
    ctx->str_vendor = "LAR Android MediaCodec VPU VA-API Driver 1.0";

    struct VADriverVTable *vt = ctx->vtable;
    vt->vaTerminate = lar_vaTerminate;
    vt->vaQueryConfigProfiles = lar_vaQueryConfigProfiles;
    vt->vaQueryConfigEntrypoints = lar_vaQueryConfigEntrypoints;
    vt->vaGetConfigAttributes = lar_vaGetConfigAttributes;
    vt->vaCreateConfig = lar_vaCreateConfig;
    vt->vaDestroyConfig = lar_vaDestroyConfig;
    vt->vaQueryConfigAttributes = lar_vaQueryConfigAttributes;
    vt->vaCreateSurfaces = lar_vaCreateSurfaces;
    vt->vaDestroySurfaces = lar_vaDestroySurfaces;
    vt->vaCreateContext = lar_vaCreateContext;
    vt->vaDestroyContext = lar_vaDestroyContext;
    vt->vaCreateBuffer = lar_vaCreateBuffer;
    vt->vaBufferSetNumElements = lar_vaBufferSetNumElements;
    vt->vaMapBuffer = lar_vaMapBuffer;
    vt->vaMapBuffer2 = lar_vaMapBuffer2;
    vt->vaUnmapBuffer = lar_vaUnmapBuffer;
    vt->vaDestroyBuffer = lar_vaDestroyBuffer;
    vt->vaBeginPicture = lar_vaBeginPicture;
    vt->vaRenderPicture = lar_vaRenderPicture;
    vt->vaEndPicture = lar_vaEndPicture;
    vt->vaSyncSurface = lar_vaSyncSurface;
    vt->vaSyncSurface2 = lar_vaSyncSurface2;
    vt->vaQuerySurfaceStatus = lar_vaQuerySurfaceStatus;
    vt->vaQueryImageFormats = lar_vaQueryImageFormats;
    vt->vaCreateImage = lar_vaCreateImage;
    vt->vaDeriveImage = lar_vaDeriveImage;
    vt->vaDestroyImage = lar_vaDestroyImage;
    vt->vaGetImage = lar_vaGetImage;
    vt->vaPutImage = lar_vaPutImage;
    vt->vaQuerySubpictureFormats = lar_vaQuerySubpictureFormats;
    vt->vaQueryDisplayAttributes = lar_vaQueryDisplayAttributes;
    vt->vaGetDisplayAttributes = lar_vaGetDisplayAttributes;
    vt->vaSetDisplayAttributes = lar_vaSetDisplayAttributes;
    vt->vaBufferInfo = lar_vaBufferInfo;
    vt->vaCreateSurfaces2 = lar_vaCreateSurfaces2;
    vt->vaQuerySurfaceAttributes = lar_vaQuerySurfaceAttributes;
    vt->vaExportSurfaceHandle = lar_vaExportSurfaceHandle;
    vt->vaCreateSubpicture = (void *)lar_vaUnimplemented;
    vt->vaDestroySubpicture = (void *)lar_vaUnimplemented;
    vt->vaSetSubpictureImage = (void *)lar_vaUnimplemented;
    vt->vaSetSubpictureChromakey = (void *)lar_vaUnimplemented;
    vt->vaSetSubpictureGlobalAlpha = (void *)lar_vaUnimplemented;
    vt->vaAssociateSubpicture = (void *)lar_vaUnimplemented;
    vt->vaDeassociateSubpicture = (void *)lar_vaUnimplemented;
    vt->vaSetImagePalette = (void *)lar_vaUnimplemented;
    vt->vaPutSurface = (void *)lar_vaUnimplemented;
    vt->vaLockSurface = (void *)lar_vaUnimplemented;
    vt->vaUnlockSurface = (void *)lar_vaUnimplemented;
    vt->vaQuerySurfaceError = (void *)lar_vaUnimplemented;

    if (ctx->vtable_wayland) {
        ctx->vtable_wayland->version = VA_WAYLAND_API_VERSION;
        ctx->vtable_wayland->has_prime_sharing = 0;
    }

    return VA_STATUS_SUCCESS;
}

#define EXPORT_VA_INIT(minor)                                               \
    __attribute__((visibility("default"))) VAStatus                         \
    __vaDriverInit_1_##minor(VADriverContextP ctx) {                        \
        return lar_driver_init_common(ctx);                                 \
    }

EXPORT_VA_INIT(14)
EXPORT_VA_INIT(15)
EXPORT_VA_INIT(16)
EXPORT_VA_INIT(17)
EXPORT_VA_INIT(18)
EXPORT_VA_INIT(19)
EXPORT_VA_INIT(20)
EXPORT_VA_INIT(21)
EXPORT_VA_INIT(22)
EXPORT_VA_INIT(23)
EXPORT_VA_INIT(24)
EXPORT_VA_INIT(25)
