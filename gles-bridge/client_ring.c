#define _GNU_SOURCE
#include "client_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef SYS_memfd_create
#  if defined(__aarch64__)
#    define SYS_memfd_create 279
#  elif defined(__x86_64__)
#    define SYS_memfd_create 319
#  endif
#endif

#ifndef MFD_CLOEXEC
#  define MFD_CLOEXEC 0x0001u
#endif

static pthread_key_t g_tls_key;
static pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;

static void destroy_tls_conn(void *ptr) {
    lar_tls_conn_t *c = (lar_tls_conn_t *)ptr;
    if (!c) return;
    if (c->shm) {
        atomic_store_explicit(&c->shm->client_closed, 1u, memory_order_release);
        if (c->kick_fd >= 0) {
            uint64_t one = 1;
            ssize_t ignored = write(c->kick_fd, &one, sizeof(one));
            (void)ignored;
        }
        munmap(c->shm, sizeof(lar_gles_shm_t));
    }
    if (c->sock_fd >= 0) close(c->sock_fd);
    if (c->mem_fd >= 0) close(c->mem_fd);
    if (c->kick_fd >= 0) close(c->kick_fd);
    if (c->reply_fd >= 0) close(c->reply_fd);
    free(c);
}

static void init_tls_key(void) {
    pthread_key_create(&g_tls_key, destroy_tls_conn);
}

static int connect_gles_server(lar_tls_conn_t *c) {
    const char *sock_path = getenv("LAR_GLES_SOCK");
    if (!sock_path || !sock_path[0]) {
        sock_path = "/run/lar/lar-gles.sock";
    }

    int mfd = (int)syscall(SYS_memfd_create, "lar-gles-ring", MFD_CLOEXEC);
    if (mfd < 0) return -1;
    if (ftruncate(mfd, (off_t)sizeof(lar_gles_shm_t)) != 0) {
        close(mfd);
        return -1;
    }
    lar_gles_shm_t *shm = (lar_gles_shm_t *)mmap(
        NULL, sizeof(lar_gles_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (shm == MAP_FAILED) {
        close(mfd);
        return -1;
    }
    memset(shm, 0, offsetof(lar_gles_shm_t, ring_data));
    shm->magic = LAR_GLES_SHM_MAGIC;
    shm->version = LAR_GLES_SHM_VERSION;
    shm->ring_size = LAR_GLES_RING_DATA_SIZE;
    shm->reply_size = LAR_GLES_REPLY_BUF_SIZE;

    int kick_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int reply_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (kick_fd < 0 || reply_fd < 0) {
        if (kick_fd >= 0) close(kick_fd);
        if (reply_fd >= 0) close(reply_fd);
        munmap(shm, sizeof(lar_gles_shm_t));
        close(mfd);
        return -1;
    }

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        close(kick_fd);
        close(reply_fd);
        munmap(shm, sizeof(lar_gles_shm_t));
        close(mfd);
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(sfd);
        close(kick_fd);
        close(reply_fd);
        munmap(shm, sizeof(lar_gles_shm_t));
        close(mfd);
        return -1;
    }
    strcpy(addr.sun_path, sock_path);
    if (connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sfd);
        close(kick_fd);
        close(reply_fd);
        munmap(shm, sizeof(lar_gles_shm_t));
        close(mfd);
        return -1;
    }

    lar_gles_hello_t hello = {
        .magic = LAR_GLES_SHM_MAGIC,
        .version = LAR_GLES_SHM_VERSION,
        .pid = (uint32_t)getpid(),
        .tid = (uint32_t)syscall(SYS_gettid),
    };
    struct iovec iov = { .iov_base = &hello, .iov_len = sizeof(hello) };
    union {
        char buf[CMSG_SPACE(sizeof(int) * 3)];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = u.buf;
    mh.msg_controllen = sizeof(u.buf);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * 3);
    int fds[3] = { mfd, kick_fd, reply_fd };
    memcpy(CMSG_DATA(cm), fds, sizeof(fds));

    ssize_t n;
    do {
        n = sendmsg(sfd, &mh, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    uint8_t ack = 0;
    ssize_t r = 0;
    if (n == (ssize_t)sizeof(hello)) {
        do {
            r = recv(sfd, &ack, 1, 0);
        } while (r < 0 && errno == EINTR);
    }
    if (n != (ssize_t)sizeof(hello) || r != 1 || ack != 1) {
        close(sfd);
        close(kick_fd);
        close(reply_fd);
        munmap(shm, sizeof(lar_gles_shm_t));
        close(mfd);
        return -1;
    }

    c->sock_fd = sfd;
    c->mem_fd = mfd;
    c->kick_fd = kick_fd;
    c->reply_fd = reply_fd;
    c->shm = shm;
    c->pending_bytes = 0;
    return 0;
}

__attribute__((visibility("default")))
lar_tls_conn_t *lar_ring_get_conn(void) {
    pthread_once(&g_tls_once, init_tls_key);
    lar_tls_conn_t *c = (lar_tls_conn_t *)pthread_getspecific(g_tls_key);
    if (c && c->shm) return c;
    if (!c) {
        c = (lar_tls_conn_t *)calloc(1, sizeof(*c));
        if (!c) return NULL;
        c->sock_fd = c->mem_fd = c->kick_fd = c->reply_fd = -1;
        pthread_setspecific(g_tls_key, c);
    }
    if (connect_gles_server(c) != 0) {
        return NULL;
    }
    return c;
}

__attribute__((visibility("default")))
void lar_ring_kick(lar_tls_conn_t *c) {
    if (!c || !c->shm) return;
    c->pending_bytes = 0;
    if (atomic_load_explicit(&c->shm->server_sleeping, memory_order_acquire)) {
        uint64_t one = 1;
        ssize_t ignored = write(c->kick_fd, &one, sizeof(one));
        (void)ignored;
    }
}

static uint8_t *ring_reserve(lar_tls_conn_t *c, uint32_t total_len, uint64_t *out_next_wp) {
    lar_gles_shm_t *shm = c->shm;
    uint32_t aligned = lar_align8(total_len);
    uint64_t wp = atomic_load_explicit(&shm->write_pos, memory_order_relaxed);

    for (;;) {
        uint32_t off = (uint32_t)(wp & LAR_GLES_RING_MASK);
        uint32_t tail_space = LAR_GLES_RING_DATA_SIZE - off;
        uint32_t need = aligned;
        bool need_wrap = (tail_space < aligned);
        if (need_wrap) {
            need = tail_space + aligned;
        }
        uint64_t rp = atomic_load_explicit(&shm->read_pos, memory_order_acquire);
        uint64_t used = wp - rp;
        if (used + need <= LAR_GLES_RING_DATA_SIZE - 64u) {
            if (need_wrap) {
                if (tail_space >= sizeof(lar_cmd_hdr_t)) {
                    lar_cmd_hdr_t wrap = {
                        .op = LAR_OP_WRAP,
                        .flags = 0,
                        .payload_len = tail_space - (uint32_t)sizeof(lar_cmd_hdr_t),
                    };
                    memcpy(shm->ring_data + off, &wrap, sizeof(wrap));
                }
                wp += tail_space;
                off = 0;
            }
            *out_next_wp = wp + aligned;
            return shm->ring_data + off;
        }
        /* Ring nearly full: kick server and yield briefly */
        lar_ring_kick(c);
        sched_yield();
    }
}

static void ring_write_packet(
    lar_tls_conn_t *c,
    uint16_t op,
    uint16_t flags,
    const void *p1, uint32_t l1,
    const void *p2, uint32_t l2,
    const void *p3, uint32_t l3,
    bool force_kick
) {
    uint32_t plen = l1 + l2 + l3;
    uint32_t total = (uint32_t)sizeof(lar_cmd_hdr_t) + plen;
    uint64_t next_wp = 0;
    uint8_t *dst = ring_reserve(c, total, &next_wp);

    lar_cmd_hdr_t hdr = {
        .op = op,
        .flags = flags,
        .payload_len = plen,
    };
    memcpy(dst, &hdr, sizeof(hdr));
    dst += sizeof(hdr);
    if (l1 && p1) { memcpy(dst, p1, l1); dst += l1; }
    if (l2 && p2) { memcpy(dst, p2, l2); dst += l2; }
    if (l3 && p3) { memcpy(dst, p3, l3); }

    atomic_store_explicit(&c->shm->write_pos, next_wp, memory_order_release);
    c->pending_bytes += total;
    if (force_kick || c->pending_bytes >= 32768u ||
        atomic_load_explicit(&c->shm->server_sleeping, memory_order_acquire)) {
        lar_ring_kick(c);
    }
}

static lar_gles_shm_t *ring_call_sync_impl(
    uint16_t op,
    const void *p1, uint32_t l1,
    const void *p2, uint32_t l2,
    const void *p3, uint32_t l3
) {
    lar_tls_conn_t *c = lar_ring_get_conn();
    if (!c) return NULL;
    lar_gles_shm_t *shm = c->shm;
    uint32_t expected = atomic_load_explicit(&shm->reply_seq, memory_order_relaxed) + 1u;
    ring_write_packet(c, op, LAR_CMD_FLAG_SYNC, p1, l1, p2, l2, p3, l3, true);

    /* Short spin (~200 us) for sub-5us roundtrips before blocking on reply_fd */
    for (int spin = 0; spin < 4000; spin++) {
        if (atomic_load_explicit(&shm->reply_seq, memory_order_acquire) == expected) {
            return shm;
        }
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }

    while (atomic_load_explicit(&shm->reply_seq, memory_order_acquire) != expected) {
        struct pollfd pfds[2] = {
            { .fd = c->reply_fd, .events = POLLIN },
            { .fd = c->sock_fd, .events = POLLHUP | POLLERR },
        };
        int pr = poll(pfds, 2, 100);
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            uint64_t val;
            ssize_t ignored = read(c->reply_fd, &val, sizeof(val));
            (void)ignored;
        }
        if (pr > 0 && (pfds[1].revents & (POLLHUP | POLLERR))) {
            if (atomic_load_explicit(&shm->reply_seq, memory_order_acquire) == expected) {
                return shm;
            }
            return NULL;
        }
    }
    return shm;
}

__attribute__((visibility("default")))
void lar_ring_send_async(uint16_t op, const void *p1, uint32_t len1) {
    lar_tls_conn_t *c = lar_ring_get_conn();
    if (!c) return;
    ring_write_packet(c, op, 0, p1, len1, NULL, 0, NULL, 0, false);
}

__attribute__((visibility("default")))
void lar_ring_send_async_flush(uint16_t op, const void *p1, uint32_t len1) {
    lar_tls_conn_t *c = lar_ring_get_conn();
    if (!c) return;
    ring_write_packet(c, op, 0, p1, len1, NULL, 0, NULL, 0, true);
}

__attribute__((visibility("default")))
void lar_ring_send_async2(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2) {
    lar_tls_conn_t *c = lar_ring_get_conn();
    if (!c) return;
    ring_write_packet(c, op, 0, p1, len1, p2, len2, NULL, 0, false);
}

__attribute__((visibility("default")))
void lar_ring_send_async3(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2, const void *p3, uint32_t len3) {
    lar_tls_conn_t *c = lar_ring_get_conn();
    if (!c) return;
    ring_write_packet(c, op, 0, p1, len1, p2, len2, p3, len3, false);
}

__attribute__((visibility("default")))
lar_gles_shm_t *lar_ring_call_sync(uint16_t op, const void *p1, uint32_t len1) {
    return ring_call_sync_impl(op, p1, len1, NULL, 0, NULL, 0);
}

__attribute__((visibility("default")))
lar_gles_shm_t *lar_ring_call_sync2(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2) {
    return ring_call_sync_impl(op, p1, len1, p2, len2, NULL, 0);
}

__attribute__((visibility("default")))
lar_gles_shm_t *lar_ring_call_sync3(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2, const void *p3, uint32_t len3) {
    return ring_call_sync_impl(op, p1, len1, p2, len2, p3, len3);
}

/* ---------- Per-context lightweight shadow state ---------- */

__attribute__((visibility("default")))
lar_ctx_shadow_t *lar_ctx_shadow_create(uint64_t host_ctx_id) {
    lar_ctx_shadow_t *s = (lar_ctx_shadow_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->host_ctx_id = host_ctx_id;
    s->unpack_alignment = 4;
    s->pack_alignment = 4;
    return s;
}

__attribute__((visibility("default")))
void lar_ctx_shadow_destroy(lar_ctx_shadow_t *s) {
    if (!s) return;
    free(s->vaos);
    for (int i = 0; i < LAR_MAX_MAPPED; i++) {
        free(s->mapped[i].data);
    }
    free(s->str_vendor);
    free(s->str_renderer);
    free(s->str_version);
    free(s->str_glsl);
    free(s->str_extensions);
    if (s->ext_list) {
        for (int i = 0; i < s->ext_count; i++) free(s->ext_list[i]);
        free(s->ext_list);
    }
    free(s);
}

__attribute__((visibility("default")))
void lar_ring_set_current_shadow(lar_ctx_shadow_t *s) {
    lar_tls_conn_t *c = lar_ring_get_conn();
    if (!c) return;
    c->cur_shadow = s;
    c->cur_ctx_id = s ? s->host_ctx_id : 0;
}

__attribute__((visibility("default")))
lar_ctx_shadow_t *lar_ring_get_current_shadow(void) {
    lar_tls_conn_t *c = lar_ring_get_conn();
    return c ? c->cur_shadow : NULL;
}

__attribute__((visibility("default")))
lar_vao_state_t *lar_ctx_get_vao(lar_ctx_shadow_t *s, uint32_t id, bool create) {
    if (!s) return NULL;
    if (id == 0) return &s->default_vao;
    for (uint32_t i = 0; i < s->vao_count; i++) {
        if (s->vaos[i].id == id) return &s->vaos[i];
    }
    if (!create) return NULL;
    if (s->vao_count == s->vao_cap) {
        uint32_t ncap = s->vao_cap ? s->vao_cap * 2u : 16u;
        lar_vao_state_t *nv = (lar_vao_state_t *)realloc(s->vaos, (size_t)ncap * sizeof(*nv));
        if (!nv) return NULL;
        s->vaos = nv;
        s->vao_cap = ncap;
    }
    lar_vao_state_t *v = &s->vaos[s->vao_count++];
    memset(v, 0, sizeof(*v));
    v->id = id;
    return v;
}
