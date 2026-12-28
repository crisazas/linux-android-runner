#ifndef LAR_CLIENT_RING_H
#define LAR_CLIENT_RING_H

#include "protocol.h"
#include <stdbool.h>
#include <stdint.h>

#define LAR_MAX_ATTRIBS 16
#define LAR_MAX_VAOS    1024
#define LAR_MAX_MAPPED  64

typedef struct {
    bool enabled;
    bool is_client_ptr;
    bool is_int;
    bool normalized;
    int32_t size;
    uint32_t type;
    int32_t stride;
    uint32_t divisor;
    const void *ptr;
} lar_attrib_state_t;

typedef struct {
    uint32_t id;
    uint32_t elem_buf;
    lar_attrib_state_t attribs[LAR_MAX_ATTRIBS];
} lar_vao_state_t;

typedef struct {
    bool in_use;
    uint32_t buffer_id;
    uint32_t target;
    int64_t offset;
    int64_t length;
    uint32_t access;
    void *data;
} lar_mapped_buf_t;

typedef struct {
    uint64_t host_ctx_id;
    uint32_t bound_array_buf;
    uint32_t bound_unpack_buf;
    uint32_t bound_pack_buf;
    uint32_t bound_copy_read_buf;
    uint32_t bound_copy_write_buf;
    uint32_t bound_uniform_buf;
    uint32_t bound_tf_buf;
    uint32_t bound_ssbo_buf;
    uint32_t bound_tex_buf;
    uint32_t bound_vao;
    int32_t unpack_alignment;
    int32_t unpack_row_length;
    int32_t unpack_skip_pixels;
    int32_t unpack_skip_rows;
    int32_t unpack_image_height;
    int32_t unpack_skip_images;
    int32_t pack_alignment;
    int32_t pack_row_length;
    int32_t pack_skip_pixels;
    int32_t pack_skip_rows;
    lar_vao_state_t default_vao;
    lar_vao_state_t *vaos;
    uint32_t vao_count;
    uint32_t vao_cap;
    lar_mapped_buf_t mapped[LAR_MAX_MAPPED];

    /* Cached glGetString results (allocated on first query) */
    char *str_vendor;
    char *str_renderer;
    char *str_version;
    char *str_glsl;
    char *str_extensions;
    char **ext_list;
    int32_t ext_count;
} lar_ctx_shadow_t;

typedef struct {
    int sock_fd;
    int mem_fd;
    int kick_fd;
    int reply_fd;
    lar_gles_shm_t *shm;
    uint32_t pending_bytes;
    uint64_t cur_ctx_id;
    lar_ctx_shadow_t *cur_shadow;
} lar_tls_conn_t;

/* Exported from libEGL.so.1 so libGLESv2.so.2 shares the exact same TLS connection */
lar_tls_conn_t *lar_ring_get_conn(void);
void lar_ring_kick(lar_tls_conn_t *c);
void lar_ring_send_async(uint16_t op, const void *p1, uint32_t len1);
void lar_ring_send_async_flush(uint16_t op, const void *p1, uint32_t len1);
void lar_ring_send_async2(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2);
void lar_ring_send_async3(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2, const void *p3, uint32_t len3);
lar_gles_shm_t *lar_ring_call_sync(uint16_t op, const void *p1, uint32_t len1);
lar_gles_shm_t *lar_ring_call_sync2(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2);
lar_gles_shm_t *lar_ring_call_sync3(uint16_t op, const void *p1, uint32_t len1, const void *p2, uint32_t len2, const void *p3, uint32_t len3);

lar_ctx_shadow_t *lar_ctx_shadow_create(uint64_t host_ctx_id);
void lar_ctx_shadow_destroy(lar_ctx_shadow_t *s);
void lar_ring_set_current_shadow(lar_ctx_shadow_t *s);
lar_ctx_shadow_t *lar_ring_get_current_shadow(void);
lar_vao_state_t *lar_ctx_get_vao(lar_ctx_shadow_t *s, uint32_t id, bool create);

/* Lookup GLES proc in libGLESv2.so.2 */
void *lar_gles_lookup_proc(const char *name);

#endif /* LAR_CLIENT_RING_H */
