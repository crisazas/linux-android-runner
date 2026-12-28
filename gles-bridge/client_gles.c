#define _GNU_SOURCE
#include "gles_defs.h"
#include "client_ring.h"
#include "gen/gles_ops_gen.h"

#include <stdlib.h>
#include <string.h>

/* Include all auto-generated GLES 3.2 functions */
#include "gen/gles_client_gen.c"

/* ---------- Pixel & type helpers ---------- */

static uint32_t gl_bytes_per_pixel(GLenum format, GLenum type) {
    switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        return 2;
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8:
        return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
        return 8;
    default:
        break;
    }
    uint32_t comp = 4;
    switch (format) {
    case GL_RED:
    case GL_RED_INTEGER:
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_DEPTH_COMPONENT:
    case GL_STENCIL_INDEX:
        comp = 1; break;
    case GL_RG:
    case GL_RG_INTEGER:
    case GL_LUMINANCE_ALPHA:
        comp = 2; break;
    case GL_RGB:
    case GL_RGB_INTEGER:
        comp = 3; break;
    default:
        comp = 4; break;
    }
    uint32_t bpc = 1;
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        bpc = 1; break;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_HALF_FLOAT:
    case GL_HALF_FLOAT_OES:
        bpc = 2; break;
    default:
        bpc = 4; break;
    }
    return comp * bpc;
}

static uint32_t gl_type_size(GLenum type) {
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_HALF_FLOAT:
    case GL_HALF_FLOAT_OES: return 2;
    default: return 4;
    }
}

static uint8_t *pack_client_pixels_3d(
    const void *src_ptr,
    GLsizei width, GLsizei height, GLsizei depth,
    GLenum format, GLenum type,
    const lar_ctx_shadow_t *st,
    uint32_t *out_bytes,
    int *out_needs_free
) {
    *out_needs_free = 0;
    *out_bytes = 0;
    if (!src_ptr || width <= 0 || height <= 0 || depth <= 0) return NULL;
    uint32_t bpp = gl_bytes_per_pixel(format, type);
    uint32_t row_bytes = (uint32_t)width * bpp;
    int align = st ? st->unpack_alignment : 4;
    if (align < 1) align = 1;
    int row_len = (st && st->unpack_row_length > 0) ? st->unpack_row_length : width;
    int skip_px = st ? st->unpack_skip_pixels : 0;
    int skip_rows = st ? st->unpack_skip_rows : 0;
    int img_h = (st && st->unpack_image_height > 0) ? st->unpack_image_height : height;
    int skip_imgs = st ? st->unpack_skip_images : 0;

    uint32_t src_row_stride = (uint32_t)row_len * bpp;
    src_row_stride = (src_row_stride + (uint32_t)(align - 1)) & ~(uint32_t)(align - 1);

    uint64_t total_tight = (uint64_t)row_bytes * (uint64_t)height * (uint64_t)depth;
    if (total_tight > 64u * 1024u * 1024u) return NULL;

    if (skip_px == 0 && skip_rows == 0 && skip_imgs == 0 &&
        src_row_stride == row_bytes && (depth == 1 || img_h == height)) {
        *out_bytes = (uint32_t)total_tight;
        return (uint8_t *)src_ptr;
    }

    uint8_t *dst = (uint8_t *)malloc((size_t)total_tight);
    if (!dst) return NULL;
    *out_needs_free = 1;
    *out_bytes = (uint32_t)total_tight;

    const uint8_t *base = (const uint8_t *)src_ptr;
    uint64_t img_stride = (uint64_t)src_row_stride * (uint64_t)img_h;
    uint8_t *out = dst;
    for (int z = 0; z < depth; z++) {
        const uint8_t *slice = base + (uint64_t)(skip_imgs + z) * img_stride;
        for (int y = 0; y < height; y++) {
            const uint8_t *row = slice + (uint64_t)(skip_rows + y) * src_row_stride + (uint64_t)skip_px * bpp;
            memcpy(out, row, row_bytes);
            out += row_bytes;
        }
    }
    return dst;
}

/* ---------- Buffer / VAO / PixelStore shadow state ---------- */

static uint32_t get_bound_buffer_for_target(const lar_ctx_shadow_t *st, GLenum target) {
    if (!st) return 0;
    switch (target) {
    case GL_ARRAY_BUFFER:              return st->bound_array_buf;
    case GL_ELEMENT_ARRAY_BUFFER: {
        const lar_vao_state_t *v = lar_ctx_get_vao((lar_ctx_shadow_t *)st, st->bound_vao, false);
        return v ? v->elem_buf : 0;
    }
    case GL_PIXEL_UNPACK_BUFFER:       return st->bound_unpack_buf;
    case GL_PIXEL_PACK_BUFFER:         return st->bound_pack_buf;
    case GL_COPY_READ_BUFFER:          return st->bound_copy_read_buf;
    case GL_COPY_WRITE_BUFFER:         return st->bound_copy_write_buf;
    case GL_UNIFORM_BUFFER:            return st->bound_uniform_buf;
    case GL_TRANSFORM_FEEDBACK_BUFFER: return st->bound_tf_buf;
    case GL_SHADER_STORAGE_BUFFER:     return st->bound_ssbo_buf;
    case GL_TEXTURE_BUFFER:            return st->bound_tex_buf;
    default:                           return 0;
    }
}

__attribute__((visibility("default")))
void glBindBuffer(GLenum target, GLuint buffer) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st) {
        switch (target) {
        case GL_ARRAY_BUFFER:              st->bound_array_buf = buffer; break;
        case GL_ELEMENT_ARRAY_BUFFER: {
            lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, true);
            if (v) v->elem_buf = buffer;
            break;
        }
        case GL_PIXEL_UNPACK_BUFFER:       st->bound_unpack_buf = buffer; break;
        case GL_PIXEL_PACK_BUFFER:         st->bound_pack_buf = buffer; break;
        case GL_COPY_READ_BUFFER:          st->bound_copy_read_buf = buffer; break;
        case GL_COPY_WRITE_BUFFER:         st->bound_copy_write_buf = buffer; break;
        case GL_UNIFORM_BUFFER:            st->bound_uniform_buf = buffer; break;
        case GL_TRANSFORM_FEEDBACK_BUFFER: st->bound_tf_buf = buffer; break;
        case GL_SHADER_STORAGE_BUFFER:     st->bound_ssbo_buf = buffer; break;
        case GL_TEXTURE_BUFFER:            st->bound_tex_buf = buffer; break;
        default: break;
        }
    }
    struct __attribute__((packed)) { uint32_t target; uint32_t buffer; } a = { target, buffer };
    lar_ring_send_async(LAR_OP_GL_BIND_BUFFER, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glDeleteBuffers(GLsizei n, const GLuint *buffers) {
    if (n <= 0 || !buffers) return;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st) {
        for (GLsizei i = 0; i < n; i++) {
            uint32_t id = buffers[i];
            if (id == 0) continue;
            if (st->bound_array_buf == id)      st->bound_array_buf = 0;
            if (st->bound_unpack_buf == id)     st->bound_unpack_buf = 0;
            if (st->bound_pack_buf == id)       st->bound_pack_buf = 0;
            if (st->bound_copy_read_buf == id)  st->bound_copy_read_buf = 0;
            if (st->bound_copy_write_buf == id) st->bound_copy_write_buf = 0;
            if (st->bound_uniform_buf == id)    st->bound_uniform_buf = 0;
            if (st->bound_tf_buf == id)         st->bound_tf_buf = 0;
            if (st->bound_ssbo_buf == id)       st->bound_ssbo_buf = 0;
            if (st->bound_tex_buf == id)        st->bound_tex_buf = 0;
            if (st->default_vao.elem_buf == id) st->default_vao.elem_buf = 0;
            for (uint32_t v = 0; v < st->vao_count; v++) {
                if (st->vaos[v].elem_buf == id) st->vaos[v].elem_buf = 0;
            }
            for (int m = 0; m < LAR_MAX_MAPPED; m++) {
                if (st->mapped[m].in_use && st->mapped[m].buffer_id == id) {
                    free(st->mapped[m].data);
                    st->mapped[m].in_use = false;
                    st->mapped[m].data = NULL;
                    st->mapped[m].buffer_id = 0;
                }
            }
        }
    }
    int32_t cnt = n;
    lar_ring_send_async2(LAR_OP_GL_DELETE_BUFFERS, &cnt, sizeof(cnt), buffers, (uint32_t)n * 4u);
}

__attribute__((visibility("default")))
void glBindVertexArray(GLuint array) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st) {
        st->bound_vao = array;
        if (array != 0) lar_ctx_get_vao(st, array, true);
    }
    uint32_t a = array;
    lar_ring_send_async(LAR_OP_GL_BIND_VERTEX_ARRAY, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glDeleteVertexArrays(GLsizei n, const GLuint *arrays) {
    if (n <= 0 || !arrays) return;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st) {
        for (GLsizei i = 0; i < n; i++) {
            if (st->bound_vao == arrays[i]) st->bound_vao = 0;
            for (uint32_t j = 0; j < st->vao_count; j++) {
                if (st->vaos[j].id == arrays[i]) {
                    st->vaos[j] = st->vaos[--st->vao_count];
                    break;
                }
            }
        }
    }
    int32_t cnt = n;
    lar_ring_send_async2(LAR_OP_GL_DELETE_VERTEX_ARRAYS, &cnt, sizeof(cnt), arrays, (uint32_t)n * 4u);
}

__attribute__((visibility("default")))
void glEnableVertexAttribArray(GLuint index) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st && index < LAR_MAX_ATTRIBS) {
        lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, true);
        if (v) v->attribs[index].enabled = true;
    }
    uint32_t idx = index;
    lar_ring_send_async(LAR_OP_GL_ENABLE_VERTEX_ATTRIB_ARRAY, &idx, sizeof(idx));
}

__attribute__((visibility("default")))
void glDisableVertexAttribArray(GLuint index) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st && index < LAR_MAX_ATTRIBS) {
        lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, false);
        if (v) v->attribs[index].enabled = false;
    }
    uint32_t idx = index;
    lar_ring_send_async(LAR_OP_GL_DISABLE_VERTEX_ATTRIB_ARRAY, &idx, sizeof(idx));
}

__attribute__((visibility("default")))
void glVertexAttribDivisor(GLuint index, GLuint divisor) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st && index < LAR_MAX_ATTRIBS) {
        lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, true);
        if (v) v->attribs[index].divisor = divisor;
    }
    struct __attribute__((packed)) { uint32_t index; uint32_t divisor; } a = { index, divisor };
    lar_ring_send_async(LAR_OP_GL_VERTEX_ATTRIB_DIVISOR, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glPixelStorei(GLenum pname, GLint param) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st) {
        switch (pname) {
        case GL_UNPACK_ALIGNMENT:    st->unpack_alignment = param; break;
        case GL_UNPACK_ROW_LENGTH:   st->unpack_row_length = param; break;
        case GL_UNPACK_SKIP_PIXELS:  st->unpack_skip_pixels = param; break;
        case GL_UNPACK_SKIP_ROWS:    st->unpack_skip_rows = param; break;
        case GL_UNPACK_IMAGE_HEIGHT: st->unpack_image_height = param; break;
        case GL_UNPACK_SKIP_IMAGES:  st->unpack_skip_images = param; break;
        case GL_PACK_ALIGNMENT:      st->pack_alignment = param; break;
        case GL_PACK_ROW_LENGTH:     st->pack_row_length = param; break;
        case GL_PACK_SKIP_PIXELS:    st->pack_skip_pixels = param; break;
        case GL_PACK_SKIP_ROWS:      st->pack_skip_rows = param; break;
        default: break;
        }
    }
    struct __attribute__((packed)) { uint32_t pname; int32_t param; } a = { pname, param };
    lar_ring_send_async(LAR_OP_GL_PIXEL_STOREI, &a, sizeof(a));
}

/* ---------- Vertex attrib pointers & client-side array support ---------- */

__attribute__((visibility("default")))
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_vbo = st ? (st->bound_array_buf != 0) : true;
    if (st && index < LAR_MAX_ATTRIBS) {
        lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, true);
        if (v) {
            lar_attrib_state_t *at = &v->attribs[index];
            at->is_client_ptr = (!has_vbo && pointer != NULL);
            at->is_int = false;
            at->normalized = normalized != 0;
            at->size = size;
            at->type = type;
            at->stride = stride;
            at->ptr = pointer;
        }
    }
    if (!has_vbo && pointer != NULL) {
        /* Deferred until draw call (client-side vertex array) */
        return;
    }
    struct __attribute__((packed)) {
        uint32_t index;
        int32_t size;
        uint32_t type;
        uint8_t normalized;
        int32_t stride;
        uint64_t offset;
    } a = { index, size, type, normalized, stride, (uint64_t)(uintptr_t)pointer };
    lar_ring_send_async(LAR_OP_GL_VERTEX_ATTRIB_POINTER, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const void *pointer) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_vbo = st ? (st->bound_array_buf != 0) : true;
    if (st && index < LAR_MAX_ATTRIBS) {
        lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, true);
        if (v) {
            lar_attrib_state_t *at = &v->attribs[index];
            at->is_client_ptr = (!has_vbo && pointer != NULL);
            at->is_int = true;
            at->size = size;
            at->type = type;
            at->stride = stride;
            at->ptr = pointer;
        }
    }
    if (!has_vbo && pointer != NULL) return;
    struct __attribute__((packed)) {
        uint32_t index;
        int32_t size;
        uint32_t type;
        int32_t stride;
        uint64_t offset;
    } a = { index, size, type, stride, (uint64_t)(uintptr_t)pointer };
    lar_ring_send_async(LAR_OP_GL_VERTEX_ATTRIB_I_POINTER, &a, sizeof(a));
}

static void upload_client_arrays_if_needed(lar_ctx_shadow_t *st, uint32_t vertex_count, uint32_t instance_count) {
    if (!st || vertex_count == 0) return;
    lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, false);
    if (!v) return;
    for (uint32_t i = 0; i < LAR_MAX_ATTRIBS; i++) {
        lar_attrib_state_t *at = &v->attribs[i];
        if (!at->enabled || !at->is_client_ptr || !at->ptr) continue;
        uint32_t elem_sz = (uint32_t)at->size * gl_type_size(at->type);
        uint32_t stride = (at->stride > 0) ? (uint32_t)at->stride : elem_sz;
        uint32_t count = (at->divisor > 0 && instance_count > 0)
            ? ((instance_count + at->divisor - 1u) / at->divisor)
            : vertex_count;
        uint32_t bytes = (count > 0) ? ((count - 1u) * stride + elem_sz) : 0u;
        if (bytes == 0 || bytes > LAR_GLES_BIG_PAYLOAD_MAX) continue;
        struct __attribute__((packed)) {
            uint32_t index;
            int32_t size;
            uint32_t type;
            uint8_t normalized;
            uint8_t is_int;
            int32_t stride;
            uint32_t bytes;
        } hdr = { i, at->size, at->type, at->normalized ? 1u : 0u, at->is_int ? 1u : 0u, (int32_t)stride, bytes };
        lar_ring_send_async2(LAR_OP_GL_CLIENT_ARRAY_UPLOAD, &hdr, sizeof(hdr), at->ptr, bytes);
    }
}

__attribute__((visibility("default")))
void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st && count > 0) upload_client_arrays_if_needed(st, (uint32_t)(first + count), 1);
    struct __attribute__((packed)) { uint32_t mode; int32_t first; int32_t count; } a = { mode, first, count };
    lar_ring_send_async(LAR_OP_GL_DRAW_ARRAYS, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instancecount) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st && count > 0) upload_client_arrays_if_needed(st, (uint32_t)(first + count), (uint32_t)instancecount);
    struct __attribute__((packed)) { uint32_t mode; int32_t first; int32_t count; int32_t inst; } a = { mode, first, count, instancecount };
    lar_ring_send_async(LAR_OP_GL_DRAW_ARRAYS_INSTANCED, &a, sizeof(a));
}

static uint32_t find_max_index(GLsizei count, GLenum type, const void *indices) {
    uint32_t max_i = 0;
    if (type == GL_UNSIGNED_BYTE) {
        const uint8_t *p = (const uint8_t *)indices;
        for (GLsizei i = 0; i < count; i++) if (p[i] > max_i) max_i = p[i];
    } else if (type == GL_UNSIGNED_SHORT) {
        const uint16_t *p = (const uint16_t *)indices;
        for (GLsizei i = 0; i < count; i++) if (p[i] > max_i) max_i = p[i];
    } else {
        const uint32_t *p = (const uint32_t *)indices;
        for (GLsizei i = 0; i < count; i++) if (p[i] > max_i) max_i = p[i];
    }
    return max_i;
}

__attribute__((visibility("default")))
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    if (count <= 0) return;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    lar_vao_state_t *v = st ? lar_ctx_get_vao(st, st->bound_vao, false) : NULL;
    bool has_ibo = (v && v->elem_buf != 0);
    if (!has_ibo && indices != NULL) {
        uint32_t max_v = find_max_index(count, type, indices) + 1u;
        upload_client_arrays_if_needed(st, max_v, 1);
        uint32_t ibytes = (uint32_t)count * gl_type_size(type);
        struct __attribute__((packed)) {
            uint32_t mode;
            int32_t count;
            uint32_t type;
            int32_t inst;
            uint32_t ibytes;
        } hdr = { mode, count, type, 1, ibytes };
        lar_ring_send_async2(LAR_OP_GL_CLIENT_INDEX_DRAW, &hdr, sizeof(hdr), indices, ibytes);
        return;
    }
    struct __attribute__((packed)) { uint32_t mode; int32_t count; uint32_t type; uint64_t offset; } a = {
        mode, count, type, (uint64_t)(uintptr_t)indices
    };
    lar_ring_send_async(LAR_OP_GL_DRAW_ELEMENTS, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void *indices, GLsizei instancecount) {
    if (count <= 0 || instancecount <= 0) return;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    lar_vao_state_t *v = st ? lar_ctx_get_vao(st, st->bound_vao, false) : NULL;
    bool has_ibo = (v && v->elem_buf != 0);
    if (!has_ibo && indices != NULL) {
        uint32_t max_v = find_max_index(count, type, indices) + 1u;
        upload_client_arrays_if_needed(st, max_v, (uint32_t)instancecount);
        uint32_t ibytes = (uint32_t)count * gl_type_size(type);
        struct __attribute__((packed)) {
            uint32_t mode;
            int32_t count;
            uint32_t type;
            int32_t inst;
            uint32_t ibytes;
        } hdr = { mode, count, type, instancecount, ibytes };
        lar_ring_send_async2(LAR_OP_GL_CLIENT_INDEX_DRAW, &hdr, sizeof(hdr), indices, ibytes);
        return;
    }
    struct __attribute__((packed)) {
        uint32_t mode; int32_t count; uint32_t type; uint64_t offset; int32_t inst;
    } a = { mode, count, type, (uint64_t)(uintptr_t)indices, instancecount };
    lar_ring_send_async(LAR_OP_GL_DRAW_ELEMENTS_INSTANCED, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void *indices) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    lar_vao_state_t *v = st ? lar_ctx_get_vao(st, st->bound_vao, false) : NULL;
    if (!(v && v->elem_buf != 0) && indices != NULL) {
        glDrawElements(mode, count, type, indices);
        return;
    }
    struct __attribute__((packed)) {
        uint32_t mode; uint32_t start; uint32_t end; int32_t count; uint32_t type; uint64_t offset;
    } a = { mode, start, end, count, type, (uint64_t)(uintptr_t)indices };
    lar_ring_send_async(LAR_OP_GL_DRAW_RANGE_ELEMENTS, &a, sizeof(a));
}

/* ---------- Buffer data & MapBufferRange ---------- */

__attribute__((visibility("default")))
void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    if (size < 0) return;
    if (!data || (uint64_t)size <= LAR_GLES_BIG_PAYLOAD_MAX) {
        struct __attribute__((packed)) {
            uint32_t target; int64_t size; uint32_t usage; uint8_t has_data;
        } hdr = { target, (int64_t)size, usage, data ? 1u : 0u };
        lar_ring_send_async2(LAR_OP_GL_BUFFER_DATA, &hdr, sizeof(hdr), data, data ? (uint32_t)size : 0u);
        return;
    }
    /* Allocate empty buffer then stream chunks via glBufferSubData */
    struct __attribute__((packed)) {
        uint32_t target; int64_t size; uint32_t usage; uint8_t has_data;
    } hdr = { target, (int64_t)size, usage, 0u };
    lar_ring_send_async(LAR_OP_GL_BUFFER_DATA, &hdr, sizeof(hdr));
    const uint8_t *p = (const uint8_t *)data;
    int64_t off = 0, rem = (int64_t)size;
    while (rem > 0) {
        uint32_t chunk = (rem > (int64_t)LAR_GLES_BIG_PAYLOAD_MAX) ? LAR_GLES_BIG_PAYLOAD_MAX : (uint32_t)rem;
        struct __attribute__((packed)) { uint32_t target; int64_t offset; int64_t size; } sh = { target, off, chunk };
        lar_ring_send_async2(LAR_OP_GL_BUFFER_SUB_DATA, &sh, sizeof(sh), p + off, chunk);
        off += chunk;
        rem -= chunk;
    }
}

__attribute__((visibility("default")))
void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    if (size <= 0 || !data) return;
    const uint8_t *p = (const uint8_t *)data;
    int64_t off = (int64_t)offset, rem = (int64_t)size;
    while (rem > 0) {
        uint32_t chunk = (rem > (int64_t)LAR_GLES_BIG_PAYLOAD_MAX) ? LAR_GLES_BIG_PAYLOAD_MAX : (uint32_t)rem;
        struct __attribute__((packed)) { uint32_t target; int64_t offset; int64_t size; } sh = { target, off, chunk };
        lar_ring_send_async2(LAR_OP_GL_BUFFER_SUB_DATA, &sh, sizeof(sh), p, chunk);
        p += chunk;
        off += chunk;
        rem -= chunk;
    }
}

__attribute__((visibility("default")))
void *glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    if (length <= 0) return NULL;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (!st) return NULL;
    uint32_t buf_id = get_bound_buffer_for_target(st, target);
    /* Prevent duplicate active mappings of the same buffer object */
    for (int i = 0; i < LAR_MAX_MAPPED; i++) {
        if (st->mapped[i].in_use &&
            ((buf_id != 0 && st->mapped[i].buffer_id == buf_id) ||
             (buf_id == 0 && st->mapped[i].target == target))) {
            free(st->mapped[i].data);
            st->mapped[i].in_use = false;
            st->mapped[i].data = NULL;
            st->mapped[i].buffer_id = 0;
        }
    }
    int slot = -1;
    for (int i = 0; i < LAR_MAX_MAPPED; i++) {
        if (!st->mapped[i].in_use) { slot = i; break; }
    }
    if (slot < 0) return NULL;
    void *buf = malloc((size_t)length);
    if (!buf) return NULL;

    bool need_read = (access & GL_MAP_READ_BIT) ||
                     !(access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT));
    if (need_read) {
        uint8_t *dst = (uint8_t *)buf;
        int64_t off = (int64_t)offset, rem = (int64_t)length;
        while (rem > 0) {
            uint32_t chunk = (rem > (int64_t)LAR_GLES_REPLY_BUF_SIZE) ? LAR_GLES_REPLY_BUF_SIZE : (uint32_t)rem;
            struct __attribute__((packed)) { uint32_t target; int64_t offset; uint32_t size; } rq = { target, off, chunk };
            lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_READ_BUFFER_DATA, &rq, sizeof(rq));
            if (shm && shm->reply_len >= chunk) {
                memcpy(dst, shm->reply_data, chunk);
            }
            dst += chunk;
            off += chunk;
            rem -= chunk;
        }
    }
    st->mapped[slot] = (lar_mapped_buf_t){
        .in_use = true, .buffer_id = buf_id, .target = target, .offset = (int64_t)offset,
        .length = (int64_t)length, .access = access, .data = buf
    };
    return buf;
}

static int find_mapped_slot(const lar_ctx_shadow_t *st, GLenum target) {
    uint32_t buf_id = get_bound_buffer_for_target(st, target);
    if (buf_id != 0) {
        for (int i = 0; i < LAR_MAX_MAPPED; i++) {
            if (st->mapped[i].in_use && st->mapped[i].buffer_id == buf_id) return i;
        }
    }
    for (int i = 0; i < LAR_MAX_MAPPED; i++) {
        if (st->mapped[i].in_use && st->mapped[i].target == target) return i;
    }
    return -1;
}

__attribute__((visibility("default")))
void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (!st || length <= 0) return;
    int i = find_mapped_slot(st, target);
    if (i >= 0) {
        glBufferSubData(target, (GLintptr)(st->mapped[i].offset + offset), length,
                        (const uint8_t *)st->mapped[i].data + offset);
    }
}

__attribute__((visibility("default")))
GLboolean glUnmapBuffer(GLenum target) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (!st) return GL_FALSE;
    int i = find_mapped_slot(st, target);
    if (i >= 0) {
        if ((st->mapped[i].access & GL_MAP_WRITE_BIT) &&
            !(st->mapped[i].access & GL_MAP_FLUSH_EXPLICIT_BIT)) {
            glBufferSubData(target, (GLintptr)st->mapped[i].offset,
                            (GLsizeiptr)st->mapped[i].length, st->mapped[i].data);
        }
        free(st->mapped[i].data);
        st->mapped[i].in_use = false;
        st->mapped[i].data = NULL;
        st->mapped[i].buffer_id = 0;
        return GL_TRUE;
    }
    return GL_FALSE;
}

/* ---------- Texture uploads & ReadPixels ---------- */

__attribute__((visibility("default")))
void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
                  GLint border, GLenum format, GLenum type, const void *pixels) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    if (has_pbo || !pixels) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, internalformat, width, height, border, format, type,
                  0u, has_pbo ? 1u : 0u, (uint64_t)(uintptr_t)pixels };
        lar_ring_send_async(LAR_OP_GL_TEX_IMAGE_2D, &hdr, sizeof(hdr));
        return;
    }
    uint32_t bytes = 0; int needs_free = 0;
    uint8_t *packed = pack_client_pixels_3d(pixels, width, height, 1, format, type, st, &bytes, &needs_free);
    if (!packed || bytes <= LAR_GLES_BIG_PAYLOAD_MAX) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, internalformat, width, height, border, format, type,
                  packed ? 1u : 0u, 0u, 0ULL };
        lar_ring_send_async2(LAR_OP_GL_TEX_IMAGE_2D, &hdr, sizeof(hdr), packed, bytes);
    } else {
        /* Allocate texture empty, then stream horizontal strips via TexSubImage2D */
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, internalformat, width, height, border, format, type, 0u, 0u, 0ULL };
        lar_ring_send_async(LAR_OP_GL_TEX_IMAGE_2D, &hdr, sizeof(hdr));
        uint32_t row_b = (uint32_t)width * gl_bytes_per_pixel(format, type);
        int rows_per_chunk = (int)(LAR_GLES_BIG_PAYLOAD_MAX / (row_b ? row_b : 1u));
        if (rows_per_chunk < 1) rows_per_chunk = 1;
        for (int y = 0; y < height; y += rows_per_chunk) {
            int ch = (y + rows_per_chunk > height) ? (height - y) : rows_per_chunk;
            struct __attribute__((packed)) {
                uint32_t target; int32_t level; int32_t xoff; int32_t yoff;
                int32_t width; int32_t height; uint32_t format; uint32_t type;
                uint8_t is_pbo; uint64_t pbo_off;
            } sh = { target, level, 0, y, width, ch, format, type, 0u, 0ULL };
            lar_ring_send_async2(LAR_OP_GL_TEX_SUB_IMAGE_2D, &sh, sizeof(sh),
                                 packed + (size_t)y * row_b, (uint32_t)ch * row_b);
        }
    }
    if (needs_free) free(packed);
}

__attribute__((visibility("default")))
void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    if (has_pbo) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff;
            int32_t width; int32_t height; uint32_t format; uint32_t type;
            uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, xoffset, yoffset, width, height, format, type, 1u, (uint64_t)(uintptr_t)pixels };
        lar_ring_send_async(LAR_OP_GL_TEX_SUB_IMAGE_2D, &hdr, sizeof(hdr));
        return;
    }
    if (!pixels || width <= 0 || height <= 0) return;
    uint32_t bytes = 0; int needs_free = 0;
    uint8_t *packed = pack_client_pixels_3d(pixels, width, height, 1, format, type, st, &bytes, &needs_free);
    if (!packed) return;
    if (bytes <= LAR_GLES_BIG_PAYLOAD_MAX) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff;
            int32_t width; int32_t height; uint32_t format; uint32_t type;
            uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, xoffset, yoffset, width, height, format, type, 0u, 0ULL };
        lar_ring_send_async2(LAR_OP_GL_TEX_SUB_IMAGE_2D, &hdr, sizeof(hdr), packed, bytes);
    } else {
        uint32_t row_b = (uint32_t)width * gl_bytes_per_pixel(format, type);
        int rows_per_chunk = (int)(LAR_GLES_BIG_PAYLOAD_MAX / (row_b ? row_b : 1u));
        if (rows_per_chunk < 1) rows_per_chunk = 1;
        for (int y = 0; y < height; y += rows_per_chunk) {
            int ch = (y + rows_per_chunk > height) ? (height - y) : rows_per_chunk;
            struct __attribute__((packed)) {
                uint32_t target; int32_t level; int32_t xoff; int32_t yoff;
                int32_t width; int32_t height; uint32_t format; uint32_t type;
                uint8_t is_pbo; uint64_t pbo_off;
            } sh = { target, level, xoffset, yoffset + y, width, ch, format, type, 0u, 0ULL };
            lar_ring_send_async2(LAR_OP_GL_TEX_SUB_IMAGE_2D, &sh, sizeof(sh),
                                 packed + (size_t)y * row_b, (uint32_t)ch * row_b);
        }
    }
    if (needs_free) free(packed);
}

__attribute__((visibility("default")))
void glTexImage3D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth,
                  GLint border, GLenum format, GLenum type, const void *pixels) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    if (has_pbo || !pixels) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t depth; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, internalformat, width, height, depth, border, format, type,
                  0u, has_pbo ? 1u : 0u, (uint64_t)(uintptr_t)pixels };
        lar_ring_send_async(LAR_OP_GL_TEX_IMAGE_3D, &hdr, sizeof(hdr));
        return;
    }
    uint32_t bytes = 0; int needs_free = 0;
    uint8_t *packed = pack_client_pixels_3d(pixels, width, height, depth, format, type, st, &bytes, &needs_free);
    if (!packed || bytes <= LAR_GLES_BIG_PAYLOAD_MAX) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t depth; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, internalformat, width, height, depth, border, format, type,
                  packed ? 1u : 0u, 0u, 0ULL };
        lar_ring_send_async2(LAR_OP_GL_TEX_IMAGE_3D, &hdr, sizeof(hdr), packed, bytes);
    } else {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t depth; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, internalformat, width, height, depth, border, format, type, 0u, 0u, 0ULL };
        lar_ring_send_async(LAR_OP_GL_TEX_IMAGE_3D, &hdr, sizeof(hdr));
        uint32_t slice_b = (uint32_t)width * (uint32_t)height * gl_bytes_per_pixel(format, type);
        for (int z = 0; z < depth; z++) {
            struct __attribute__((packed)) {
                uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t zoff;
                int32_t width; int32_t height; int32_t depth; uint32_t format; uint32_t type;
                uint8_t is_pbo; uint64_t pbo_off;
            } sh = { target, level, 0, 0, z, width, height, 1, format, type, 0u, 0ULL };
            lar_ring_send_async2(LAR_OP_GL_TEX_SUB_IMAGE_3D, &sh, sizeof(sh),
                                 packed + (size_t)z * slice_b, slice_b);
        }
    }
    if (needs_free) free(packed);
}

__attribute__((visibility("default")))
void glTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
                     GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const void *pixels) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    if (has_pbo) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t zoff;
            int32_t width; int32_t height; int32_t depth; uint32_t format; uint32_t type;
            uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, xoffset, yoffset, zoffset, width, height, depth, format, type,
                  1u, (uint64_t)(uintptr_t)pixels };
        lar_ring_send_async(LAR_OP_GL_TEX_SUB_IMAGE_3D, &hdr, sizeof(hdr));
        return;
    }
    if (!pixels || width <= 0 || height <= 0 || depth <= 0) return;
    uint32_t bytes = 0; int needs_free = 0;
    uint8_t *packed = pack_client_pixels_3d(pixels, width, height, depth, format, type, st, &bytes, &needs_free);
    if (!packed) return;
    if (bytes <= LAR_GLES_BIG_PAYLOAD_MAX) {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t zoff;
            int32_t width; int32_t height; int32_t depth; uint32_t format; uint32_t type;
            uint8_t is_pbo; uint64_t pbo_off;
        } hdr = { target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, 0u, 0ULL };
        lar_ring_send_async2(LAR_OP_GL_TEX_SUB_IMAGE_3D, &hdr, sizeof(hdr), packed, bytes);
    } else {
        uint32_t slice_b = (uint32_t)width * (uint32_t)height * gl_bytes_per_pixel(format, type);
        for (int z = 0; z < depth; z++) {
            struct __attribute__((packed)) {
                uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t zoff;
                int32_t width; int32_t height; int32_t depth; uint32_t format; uint32_t type;
                uint8_t is_pbo; uint64_t pbo_off;
            } sh = { target, level, xoffset, yoffset, zoffset + z, width, height, 1, format, type, 0u, 0ULL };
            lar_ring_send_async2(LAR_OP_GL_TEX_SUB_IMAGE_3D, &sh, sizeof(sh),
                                 packed + (size_t)z * slice_b, slice_b);
        }
    }
    if (needs_free) free(packed);
}

__attribute__((visibility("default")))
void glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height,
                            GLint border, GLsizei imageSize, const void *data) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    struct __attribute__((packed)) {
        uint32_t target; int32_t level; uint32_t internalformat; int32_t width; int32_t height;
        int32_t border; int32_t imageSize; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
    } hdr = { target, level, internalformat, width, height, border, imageSize,
              (!has_pbo && data && imageSize > 0) ? 1u : 0u, has_pbo ? 1u : 0u, (uint64_t)(uintptr_t)data };
    lar_ring_send_async2(LAR_OP_GL_COMPRESSED_TEX_IMAGE_2D, &hdr, sizeof(hdr),
                         hdr.has_data ? data : NULL, hdr.has_data ? (uint32_t)imageSize : 0u);
}

__attribute__((visibility("default")))
void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                               GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const void *data) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    struct __attribute__((packed)) {
        uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t width; int32_t height;
        uint32_t format; int32_t imageSize; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
    } hdr = { target, level, xoffset, yoffset, width, height, format, imageSize,
              (!has_pbo && data && imageSize > 0) ? 1u : 0u, has_pbo ? 1u : 0u, (uint64_t)(uintptr_t)data };
    lar_ring_send_async2(LAR_OP_GL_COMPRESSED_TEX_SUB_IMAGE_2D, &hdr, sizeof(hdr),
                         hdr.has_data ? data : NULL, hdr.has_data ? (uint32_t)imageSize : 0u);
}

__attribute__((visibility("default")))
void glCompressedTexImage3D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height,
                            GLsizei depth, GLint border, GLsizei imageSize, const void *data) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    struct __attribute__((packed)) {
        uint32_t target; int32_t level; uint32_t internalformat; int32_t width; int32_t height;
        int32_t depth; int32_t border; int32_t imageSize; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
    } hdr = { target, level, internalformat, width, height, depth, border, imageSize,
              (!has_pbo && data && imageSize > 0) ? 1u : 0u, has_pbo ? 1u : 0u, (uint64_t)(uintptr_t)data };
    lar_ring_send_async2(LAR_OP_GL_COMPRESSED_TEX_IMAGE_3D, &hdr, sizeof(hdr),
                         hdr.has_data ? data : NULL, hdr.has_data ? (uint32_t)imageSize : 0u);
}

__attribute__((visibility("default")))
void glCompressedTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
                               GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const void *data) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_unpack_buf != 0);
    struct __attribute__((packed)) {
        uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t zoff;
        int32_t width; int32_t height; int32_t depth; uint32_t format; int32_t imageSize;
        uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
    } hdr = { target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize,
              (!has_pbo && data && imageSize > 0) ? 1u : 0u, has_pbo ? 1u : 0u, (uint64_t)(uintptr_t)data };
    lar_ring_send_async2(LAR_OP_GL_COMPRESSED_TEX_SUB_IMAGE_3D, &hdr, sizeof(hdr),
                         hdr.has_data ? data : NULL, hdr.has_data ? (uint32_t)imageSize : 0u);
}

__attribute__((visibility("default")))
void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels) {
    if (width <= 0 || height <= 0) return;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    bool has_pbo = (st && st->bound_pack_buf != 0);
    if (has_pbo) {
        struct __attribute__((packed)) {
            int32_t x; int32_t y; int32_t w; int32_t h; uint32_t fmt; uint32_t ty; uint8_t is_pbo; uint64_t pbo_off;
        } req = { x, y, width, height, format, type, 1u, (uint64_t)(uintptr_t)pixels };
        lar_ring_send_async(LAR_OP_GL_READ_PIXELS, &req, sizeof(req));
        return;
    }
    if (!pixels) return;
    uint32_t bpp = gl_bytes_per_pixel(format, type);
    uint32_t tight_row = (uint32_t)width * bpp;
    int align = st ? st->pack_alignment : 4;
    if (align < 1) align = 1;
    int row_len = (st && st->pack_row_length > 0) ? st->pack_row_length : width;
    int skip_px = st ? st->pack_skip_pixels : 0;
    int skip_rows = st ? st->pack_skip_rows : 0;
    uint32_t dst_stride = ((uint32_t)row_len * bpp + (uint32_t)(align - 1)) & ~(uint32_t)(align - 1);

    int rows_per_chunk = (int)(LAR_GLES_REPLY_BUF_SIZE / (tight_row ? tight_row : 1u));
    if (rows_per_chunk < 1) rows_per_chunk = 1;
    for (int ry = 0; ry < height; ry += rows_per_chunk) {
        int ch = (ry + rows_per_chunk > height) ? (height - ry) : rows_per_chunk;
        struct __attribute__((packed)) {
            int32_t x; int32_t y; int32_t w; int32_t h; uint32_t fmt; uint32_t ty; uint8_t is_pbo; uint64_t pbo_off;
        } req = { x, y + ry, width, ch, format, type, 0u, 0ULL };
        lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_READ_PIXELS, &req, sizeof(req));
        if (!shm || shm->reply_len < (uint32_t)ch * tight_row) break;
        if (skip_px == 0 && skip_rows == 0 && dst_stride == tight_row) {
            memcpy((uint8_t *)pixels + (size_t)ry * tight_row, shm->reply_data, (size_t)ch * tight_row);
        } else {
            for (int row = 0; row < ch; row++) {
                memcpy((uint8_t *)pixels + (size_t)(skip_rows + ry + row) * dst_stride + (size_t)skip_px * bpp,
                       shm->reply_data + (size_t)row * tight_row, tight_row);
            }
        }
    }
}

/* ---------- Shader / Program / Introspection ---------- */

__attribute__((visibility("default")))
void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    if (count <= 0 || !string) return;
    size_t total = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (!string[i]) continue;
        size_t l = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
        total += l;
    }
    char *joined = (char *)malloc(total + 1);
    if (!joined) return;
    size_t off = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (!string[i]) continue;
        size_t l = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
        memcpy(joined + off, string[i], l);
        off += l;
    }
    joined[total] = '\0';
    struct __attribute__((packed)) { uint32_t shader; uint32_t len; } hdr = { shader, (uint32_t)total };
    lar_ring_send_async2(LAR_OP_GL_SHADER_SOURCE, &hdr, sizeof(hdr), joined, (uint32_t)(total + 1));
    free(joined);
}

static void handle_info_log(uint16_t op, GLuint obj, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    struct __attribute__((packed)) { uint32_t obj; int32_t bufSize; } req = { obj, bufSize };
    lar_gles_shm_t *shm = lar_ring_call_sync(op, &req, sizeof(req));
    if (!shm) {
        if (length) *length = 0;
        if (infoLog && bufSize > 0) infoLog[0] = '\0';
        return;
    }
    uint32_t n = shm->reply_len;
    if (length) *length = (GLsizei)shm->reply_u64;
    if (infoLog && bufSize > 0) {
        uint32_t cpy = n < (uint32_t)bufSize ? n : (uint32_t)bufSize - 1u;
        if (cpy > 0) memcpy(infoLog, shm->reply_data, cpy);
        infoLog[cpy] = '\0';
    }
}

__attribute__((visibility("default")))
void glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    handle_info_log(LAR_OP_GL_GET_SHADER_INFO_LOG, shader, bufSize, length, infoLog);
}

__attribute__((visibility("default")))
void glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    handle_info_log(LAR_OP_GL_GET_PROGRAM_INFO_LOG, program, bufSize, length, infoLog);
}

__attribute__((visibility("default")))
void glGetShaderSource(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *source) {
    handle_info_log(LAR_OP_GL_GET_SHADER_SOURCE, shader, bufSize, length, source);
}

__attribute__((visibility("default")))
void glGetActiveAttrib(GLuint program, GLuint index, GLsizei bufSize, GLsizei *length, GLint *size, GLenum *type, GLchar *name) {
    struct __attribute__((packed)) { uint32_t program; uint32_t index; int32_t bufSize; } req = { program, index, bufSize };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_ACTIVE_ATTRIB, &req, sizeof(req));
    if (!shm) return;
    if (size) *size = (GLint)shm->reply_u64;
    if (type) *type = (GLenum)shm->reply_u64_2;
    if (length) *length = (GLsizei)shm->reply_u64_3;
    if (name && bufSize > 0) {
        uint32_t cpy = shm->reply_len < (uint32_t)bufSize ? shm->reply_len : (uint32_t)bufSize - 1u;
        if (cpy > 0) memcpy(name, shm->reply_data, cpy);
        name[cpy] = '\0';
    }
}

__attribute__((visibility("default")))
void glGetActiveUniform(GLuint program, GLuint index, GLsizei bufSize, GLsizei *length, GLint *size, GLenum *type, GLchar *name) {
    struct __attribute__((packed)) { uint32_t program; uint32_t index; int32_t bufSize; } req = { program, index, bufSize };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_ACTIVE_UNIFORM, &req, sizeof(req));
    if (!shm) return;
    if (size) *size = (GLint)shm->reply_u64;
    if (type) *type = (GLenum)shm->reply_u64_2;
    if (length) *length = (GLsizei)shm->reply_u64_3;
    if (name && bufSize > 0) {
        uint32_t cpy = shm->reply_len < (uint32_t)bufSize ? shm->reply_len : (uint32_t)bufSize - 1u;
        if (cpy > 0) memcpy(name, shm->reply_data, cpy);
        name[cpy] = '\0';
    }
}

__attribute__((visibility("default")))
void glGetActiveUniformBlockName(GLuint program, GLuint uniformBlockIndex, GLsizei bufSize, GLsizei *length, GLchar *uniformBlockName) {
    struct __attribute__((packed)) { uint32_t program; uint32_t index; int32_t bufSize; } req = { program, uniformBlockIndex, bufSize };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_ACTIVE_UNIFORM_BLOCK_NAME, &req, sizeof(req));
    if (!shm) return;
    if (length) *length = (GLsizei)shm->reply_u64;
    if (uniformBlockName && bufSize > 0) {
        uint32_t cpy = shm->reply_len < (uint32_t)bufSize ? shm->reply_len : (uint32_t)bufSize - 1u;
        if (cpy > 0) memcpy(uniformBlockName, shm->reply_data, cpy);
        uniformBlockName[cpy] = '\0';
    }
}

__attribute__((visibility("default")))
void glGetActiveUniformBlockiv(GLuint program, GLuint uniformBlockIndex, GLenum pname, GLint *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t program; uint32_t index; uint32_t pname; } req = { program, uniformBlockIndex, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_ACTIVE_UNIFORM_BLOCKIV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetUniformIndices(GLuint program, GLsizei uniformCount, const GLchar *const *uniformNames, GLuint *uniformIndices) {
    if (uniformCount <= 0 || !uniformNames || !uniformIndices) return;
    size_t total = 0;
    for (GLsizei i = 0; i < uniformCount; i++) {
        total += (uniformNames[i] ? strlen(uniformNames[i]) : 0) + 1;
    }
    char *packed = (char *)malloc(total);
    if (!packed) return;
    size_t off = 0;
    for (GLsizei i = 0; i < uniformCount; i++) {
        const char *s = uniformNames[i] ? uniformNames[i] : "";
        size_t l = strlen(s) + 1;
        memcpy(packed + off, s, l);
        off += l;
    }
    struct __attribute__((packed)) { uint32_t program; int32_t count; uint32_t total; } hdr = { program, uniformCount, (uint32_t)total };
    lar_gles_shm_t *shm = lar_ring_call_sync2(LAR_OP_GL_GET_UNIFORM_INDICES, &hdr, sizeof(hdr), packed, (uint32_t)total);
    free(packed);
    if (shm && shm->reply_len >= (uint32_t)uniformCount * 4u) {
        memcpy(uniformIndices, shm->reply_data, (size_t)uniformCount * 4u);
    }
}

__attribute__((visibility("default")))
void glGetActiveUniformsiv(GLuint program, GLsizei uniformCount, const GLuint *uniformIndices, GLenum pname, GLint *params) {
    if (uniformCount <= 0 || !uniformIndices || !params) return;
    struct __attribute__((packed)) { uint32_t program; int32_t count; uint32_t pname; } hdr = { program, uniformCount, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync2(LAR_OP_GL_GET_ACTIVE_UNIFORMSIV, &hdr, sizeof(hdr), uniformIndices, (uint32_t)uniformCount * 4u);
    if (shm && shm->reply_len >= (uint32_t)uniformCount * 4u) {
        memcpy(params, shm->reply_data, (size_t)uniformCount * 4u);
    }
}

__attribute__((visibility("default")))
void glGetUniformfv(GLuint program, GLint location, GLfloat *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t program; int32_t location; } req = { program, location };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_UNIFORM_FV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetUniformiv(GLuint program, GLint location, GLint *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t program; int32_t location; } req = { program, location };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_UNIFORM_IV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetUniformuiv(GLuint program, GLint location, GLuint *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t program; int32_t location; } req = { program, location };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_UNIFORM_UIV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glTransformFeedbackVaryings(GLuint program, GLsizei count, const GLchar *const *varyings, GLenum bufferMode) {
    if (count < 0) return;
    size_t total = 0;
    for (GLsizei i = 0; i < count; i++) total += (varyings && varyings[i] ? strlen(varyings[i]) : 0) + 1;
    char *packed = total ? (char *)malloc(total) : NULL;
    size_t off = 0;
    for (GLsizei i = 0; i < count; i++) {
        const char *s = (varyings && varyings[i]) ? varyings[i] : "";
        size_t l = strlen(s) + 1;
        if (packed) memcpy(packed + off, s, l);
        off += l;
    }
    struct __attribute__((packed)) { uint32_t program; int32_t count; uint32_t mode; uint32_t total; } hdr = {
        program, count, bufferMode, (uint32_t)total
    };
    lar_ring_send_async2(LAR_OP_GL_TRANSFORM_FEEDBACK_VARYINGS, &hdr, sizeof(hdr), packed, (uint32_t)total);
    free(packed);
}

__attribute__((visibility("default")))
void glGetTransformFeedbackVarying(GLuint program, GLuint index, GLsizei bufSize, GLsizei *length, GLsizei *size, GLenum *type, GLchar *name) {
    struct __attribute__((packed)) { uint32_t program; uint32_t index; int32_t bufSize; } req = { program, index, bufSize };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_TRANSFORM_FEEDBACK_VARYING, &req, sizeof(req));
    if (!shm) return;
    if (size) *size = (GLsizei)shm->reply_u64;
    if (type) *type = (GLenum)shm->reply_u64_2;
    if (length) *length = (GLsizei)shm->reply_u64_3;
    if (name && bufSize > 0) {
        uint32_t cpy = shm->reply_len < (uint32_t)bufSize ? shm->reply_len : (uint32_t)bufSize - 1u;
        if (cpy > 0) memcpy(name, shm->reply_data, cpy);
        name[cpy] = '\0';
    }
}

__attribute__((visibility("default")))
void glGetProgramBinary(GLuint program, GLsizei bufSize, GLsizei *length, GLenum *binaryFormat, void *binary) {
    struct __attribute__((packed)) { uint32_t program; int32_t bufSize; } req = { program, bufSize };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_PROGRAM_BINARY, &req, sizeof(req));
    if (!shm) { if (length) *length = 0; return; }
    if (binaryFormat) *binaryFormat = (GLenum)shm->reply_u64;
    if (length) *length = (GLsizei)shm->reply_len;
    if (binary && shm->reply_len > 0 && bufSize > 0) {
        uint32_t cpy = shm->reply_len < (uint32_t)bufSize ? shm->reply_len : (uint32_t)bufSize;
        memcpy(binary, shm->reply_data, cpy);
    }
}

__attribute__((visibility("default")))
void glProgramBinary(GLuint program, GLenum binaryFormat, const void *binary, GLsizei length) {
    if (!binary || length <= 0 || (uint32_t)length > LAR_GLES_BIG_PAYLOAD_MAX) return;
    struct __attribute__((packed)) { uint32_t program; uint32_t fmt; int32_t len; } hdr = { program, binaryFormat, length };
    lar_ring_send_async2(LAR_OP_GL_PROGRAM_BINARY, &hdr, sizeof(hdr), binary, (uint32_t)length);
}

__attribute__((visibility("default")))
void glGetShaderPrecisionFormat(GLenum shadertype, GLenum precisiontype, GLint *range, GLint *precision) {
    struct __attribute__((packed)) { uint32_t st; uint32_t pt; } req = { shadertype, precisiontype };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_SHADER_PRECISION_FORMAT, &req, sizeof(req));
    if (shm && shm->reply_len >= 12u) {
        int32_t out[3];
        memcpy(out, shm->reply_data, 12u);
        if (range) { range[0] = out[0]; range[1] = out[1]; }
        if (precision) *precision = out[2];
    }
}

__attribute__((visibility("default")))
void glGetAttachedShaders(GLuint program, GLsizei maxCount, GLsizei *count, GLuint *shaders) {
    struct __attribute__((packed)) { uint32_t program; int32_t maxCount; } req = { program, maxCount };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_ATTACHED_SHADERS, &req, sizeof(req));
    if (!shm) { if (count) *count = 0; return; }
    GLsizei c = (GLsizei)shm->reply_u64;
    if (count) *count = c;
    if (shaders && c > 0 && shm->reply_len >= (uint32_t)c * 4u) {
        memcpy(shaders, shm->reply_data, (size_t)c * 4u);
    }
}

/* ---------- Framebuffer 0 aware commands ---------- */

__attribute__((visibility("default")))
void glBindFramebuffer(GLenum target, GLuint framebuffer) {
    struct __attribute__((packed)) { uint32_t target; uint32_t fbo; } a = { target, framebuffer };
    lar_ring_send_async(LAR_OP_GL_BIND_FRAMEBUFFER, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers) {
    if (n <= 0 || !framebuffers) return;
    int32_t cnt = n;
    lar_ring_send_async2(LAR_OP_GL_DELETE_FRAMEBUFFERS, &cnt, sizeof(cnt), framebuffers, (uint32_t)n * 4u);
}

__attribute__((visibility("default")))
void glDrawBuffers(GLsizei n, const GLenum *bufs) {
    if (n <= 0 || !bufs) return;
    int32_t cnt = n;
    lar_ring_send_async2(LAR_OP_GL_DRAW_BUFFERS, &cnt, sizeof(cnt), bufs, (uint32_t)n * 4u);
}

__attribute__((visibility("default")))
void glReadBuffer(GLenum src) {
    uint32_t s = src;
    lar_ring_send_async(LAR_OP_GL_READ_BUFFER, &s, sizeof(s));
}

__attribute__((visibility("default")))
void glInvalidateFramebuffer(GLenum target, GLsizei numAttachments, const GLenum *attachments) {
    if (numAttachments <= 0 || !attachments) return;
    struct __attribute__((packed)) { uint32_t target; int32_t count; } hdr = { target, numAttachments };
    lar_ring_send_async2(LAR_OP_GL_INVALIDATE_FRAMEBUFFER, &hdr, sizeof(hdr), attachments, (uint32_t)numAttachments * 4u);
}

__attribute__((visibility("default")))
void glInvalidateSubFramebuffer(GLenum target, GLsizei numAttachments, const GLenum *attachments,
                                GLint x, GLint y, GLsizei width, GLsizei height) {
    if (numAttachments <= 0 || !attachments) return;
    struct __attribute__((packed)) {
        uint32_t target; int32_t count; int32_t x; int32_t y; int32_t w; int32_t h;
    } hdr = { target, numAttachments, x, y, width, height };
    lar_ring_send_async2(LAR_OP_GL_INVALIDATE_SUB_FRAMEBUFFER, &hdr, sizeof(hdr), attachments, (uint32_t)numAttachments * 4u);
}

/* ---------- Cached glGetString / glGetStringi & state getters ---------- */

static char *fetch_gl_string(GLenum name) {
    uint32_t n = name;
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_STRING, &n, sizeof(n));
    if (!shm || shm->reply_len == 0) return strdup("");
    char *s = (char *)malloc(shm->reply_len + 1);
    if (!s) return NULL;
    memcpy(s, shm->reply_data, shm->reply_len);
    s[shm->reply_len] = '\0';
    return s;
}

__attribute__((visibility("default")))
const GLubyte *glGetString(GLenum name) {
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (!st) {
        static char fallback[256];
        uint32_t n = name;
        lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_STRING, &n, sizeof(n));
        if (!shm || shm->reply_len == 0) return NULL;
        uint32_t cpy = shm->reply_len < 255u ? shm->reply_len : 255u;
        memcpy(fallback, shm->reply_data, cpy);
        fallback[cpy] = '\0';
        return (const GLubyte *)fallback;
    }
    char **slot = NULL;
    switch (name) {
    case GL_VENDOR:                   slot = &st->str_vendor; break;
    case GL_RENDERER:                 slot = &st->str_renderer; break;
    case GL_VERSION:                  slot = &st->str_version; break;
    case GL_SHADING_LANGUAGE_VERSION: slot = &st->str_glsl; break;
    case GL_EXTENSIONS:               slot = &st->str_extensions; break;
    default: return NULL;
    }
    if (!*slot) *slot = fetch_gl_string(name);
    return (const GLubyte *)(*slot);
}

__attribute__((visibility("default")))
const GLubyte *glGetStringi(GLenum name, GLuint index) {
    if (name != GL_EXTENSIONS) return NULL;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st && st->ext_count > 0 && (int32_t)index < st->ext_count && st->ext_list[index]) {
        return (const GLubyte *)st->ext_list[index];
    }
    struct __attribute__((packed)) { uint32_t name; uint32_t index; } req = { name, index };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_STRINGI, &req, sizeof(req));
    if (!shm || shm->reply_len == 0) return NULL;
    if (st) {
        if ((int32_t)index >= st->ext_count) {
            int32_t new_cnt = (int32_t)index + 64;
            char **nl = (char **)realloc(st->ext_list, (size_t)new_cnt * sizeof(char *));
            if (nl) {
                memset(nl + st->ext_count, 0, (size_t)(new_cnt - st->ext_count) * sizeof(char *));
                st->ext_list = nl;
                st->ext_count = new_cnt;
            }
        }
        if ((int32_t)index < st->ext_count) {
            char *copy = (char *)malloc(shm->reply_len + 1);
            if (copy) {
                memcpy(copy, shm->reply_data, shm->reply_len);
                copy[shm->reply_len] = '\0';
                st->ext_list[index] = copy;
                return (const GLubyte *)copy;
            }
        }
    }
    static char tmp[128];
    uint32_t cpy = shm->reply_len < 127u ? shm->reply_len : 127u;
    memcpy(tmp, shm->reply_data, cpy);
    tmp[cpy] = '\0';
    return (const GLubyte *)tmp;
}

__attribute__((visibility("default")))
void glGetIntegerv(GLenum pname, GLint *data) {
    if (!data) return;
    uint32_t p = pname;
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_INTEGERV, &p, sizeof(p));
    if (shm && shm->reply_len >= 4u) memcpy(data, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetInteger64v(GLenum pname, GLint64 *data) {
    if (!data) return;
    uint32_t p = pname;
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_INTEGER64V, &p, sizeof(p));
    if (shm && shm->reply_len >= 8u) memcpy(data, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetFloatv(GLenum pname, GLfloat *data) {
    if (!data) return;
    uint32_t p = pname;
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_FLOATV, &p, sizeof(p));
    if (shm && shm->reply_len >= 4u) memcpy(data, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetBooleanv(GLenum pname, GLboolean *data) {
    if (!data) return;
    uint32_t p = pname;
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_BOOLEANV, &p, sizeof(p));
    if (shm && shm->reply_len >= 1u) memcpy(data, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetIntegeri_v(GLenum target, GLuint index, GLint *data) {
    if (!data) return;
    struct __attribute__((packed)) { uint32_t target; uint32_t index; } req = { target, index };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_INTEGERI_V, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(data, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetInteger64i_v(GLenum target, GLuint index, GLint64 *data) {
    if (!data) return;
    struct __attribute__((packed)) { uint32_t target; uint32_t index; } req = { target, index };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_INTEGER64I_V, &req, sizeof(req));
    if (shm && shm->reply_len >= 8u) memcpy(data, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetBooleani_v(GLenum target, GLuint index, GLboolean *data) {
    if (!data) return;
    struct __attribute__((packed)) { uint32_t target; uint32_t index; } req = { target, index };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_BOOLEANI_V, &req, sizeof(req));
    if (shm && shm->reply_len >= 1u) memcpy(data, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetBufferParameteriv(GLenum target, GLenum pname, GLint *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t target; uint32_t pname; } req = { target, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_BUFFER_PARAMETERIV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, 4u);
}

__attribute__((visibility("default")))
void glGetBufferParameteri64v(GLenum target, GLenum pname, GLint64 *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t target; uint32_t pname; } req = { target, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_BUFFER_PARAMETERI64V, &req, sizeof(req));
    if (shm && shm->reply_len >= 8u) memcpy(params, shm->reply_data, 8u);
}

__attribute__((visibility("default")))
void glGetInternalformativ(GLenum target, GLenum internalformat, GLenum pname, GLsizei count, GLint *params) {
    if (!params || count <= 0) return;
    struct __attribute__((packed)) { uint32_t target; uint32_t fmt; uint32_t pname; int32_t count; } req = {
        target, internalformat, pname, count
    };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_INTERNALFORMATIV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) {
        uint32_t cpy = shm->reply_len < (uint32_t)count * 4u ? shm->reply_len : (uint32_t)count * 4u;
        memcpy(params, shm->reply_data, cpy);
    }
}

__attribute__((visibility("default")))
void glGetVertexAttribfv(GLuint index, GLenum pname, GLfloat *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t index; uint32_t pname; } req = { index, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_VERTEX_ATTRIB_FV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetVertexAttribiv(GLuint index, GLenum pname, GLint *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t index; uint32_t pname; } req = { index, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_VERTEX_ATTRIB_IV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetVertexAttribIiv(GLuint index, GLenum pname, GLint *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t index; uint32_t pname; } req = { index, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_VERTEX_ATTRIB_IIV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetVertexAttribIuiv(GLuint index, GLenum pname, GLuint *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t index; uint32_t pname; } req = { index, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_VERTEX_ATTRIB_IUIV, &req, sizeof(req));
    if (shm && shm->reply_len >= 4u) memcpy(params, shm->reply_data, shm->reply_len);
}

__attribute__((visibility("default")))
void glGetVertexAttribPointerv(GLuint index, GLenum pname, void **pointer) {
    if (!pointer) return;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st && index < LAR_MAX_ATTRIBS) {
        lar_vao_state_t *v = lar_ctx_get_vao(st, st->bound_vao, false);
        if (v) { *pointer = (void *)v->attribs[index].ptr; return; }
    }
    (void)pname;
    *pointer = NULL;
}

/* ---------- GLES 3.0 Sync objects ---------- */

__attribute__((visibility("default")))
GLsync glFenceSync(GLenum condition, GLbitfield flags) {
    struct __attribute__((packed)) { uint32_t cond; uint32_t flags; } req = { condition, flags };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_FENCE_SYNC, &req, sizeof(req));
    return shm ? (GLsync)(uintptr_t)shm->reply_u64 : NULL;
}

__attribute__((visibility("default")))
void glDeleteSync(GLsync sync) {
    uint64_t id = (uint64_t)(uintptr_t)sync;
    if (id) lar_ring_send_async(LAR_OP_GL_DELETE_SYNC, &id, sizeof(id));
}

__attribute__((visibility("default")))
GLenum glClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    struct __attribute__((packed)) { uint64_t id; uint32_t flags; uint64_t timeout; } req = {
        (uint64_t)(uintptr_t)sync, flags, timeout
    };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_CLIENT_WAIT_SYNC, &req, sizeof(req));
    return shm ? (GLenum)shm->reply_u64 : GL_ALREADY_SIGNALED;
}

__attribute__((visibility("default")))
void glWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    struct __attribute__((packed)) { uint64_t id; uint32_t flags; uint64_t timeout; } req = {
        (uint64_t)(uintptr_t)sync, flags, timeout
    };
    lar_ring_send_async(LAR_OP_GL_WAIT_SYNC, &req, sizeof(req));
}

__attribute__((visibility("default")))
GLboolean glIsSync(GLsync sync) {
    uint64_t id = (uint64_t)(uintptr_t)sync;
    if (!id) return GL_FALSE;
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_IS_SYNC, &id, sizeof(id));
    return shm ? (GLboolean)shm->reply_u64 : GL_FALSE;
}

__attribute__((visibility("default")))
void glGetSynciv(GLsync sync, GLenum pname, GLsizei count, GLsizei *length, GLint *values) {
    struct __attribute__((packed)) { uint64_t id; uint32_t pname; int32_t count; } req = {
        (uint64_t)(uintptr_t)sync, pname, count
    };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_SYNCIV, &req, sizeof(req));
    if (!shm) { if (length) *length = 0; return; }
    if (length) *length = (GLsizei)shm->reply_u64;
    if (values && count > 0 && shm->reply_len >= 4u) {
        uint32_t cpy = shm->reply_len < (uint32_t)count * 4u ? shm->reply_len : (uint32_t)count * 4u;
        memcpy(values, shm->reply_data, cpy);
    }
}

/* ---------- GL_OES_EGL_image (Firefox WebGL Zero-Copy!) ---------- */

__attribute__((visibility("default")))
void glEGLImageTargetTexture2DOES(GLenum target, GLeglImageOES image) {
    struct __attribute__((packed)) { uint32_t target; uint64_t img_id; } a = {
        target, (uint64_t)(uintptr_t)image
    };
    lar_ring_send_async(LAR_OP_GL_EGL_IMAGE_TARGET_TEX2D, &a, sizeof(a));
}

__attribute__((visibility("default")))
void glEGLImageTargetRenderbufferStorageOES(GLenum target, GLeglImageOES image) {
    struct __attribute__((packed)) { uint32_t target; uint64_t img_id; } a = {
        target, (uint64_t)(uintptr_t)image
    };
    lar_ring_send_async(LAR_OP_GL_EGL_IMAGE_TARGET_RBO, &a, sizeof(a));
}

/* ---------- Safe GLES 3.2 / KHR / EXT / OES stubs & aliases ---------- */

__attribute__((visibility("default")))
void glShaderBinary(GLsizei count, const GLuint *shaders, GLenum binaryFormat, const void *binary, GLsizei length) {
    (void)count; (void)shaders; (void)binaryFormat; (void)binary; (void)length;
}
__attribute__((visibility("default")))
void glDebugMessageCallback(GLDEBUGPROC cb, const void *userParam) { (void)cb; (void)userParam; }
__attribute__((visibility("default")))
void glDebugMessageControl(GLenum s, GLenum t, GLenum sev, GLsizei c, const GLuint *ids, GLboolean en) {
    (void)s; (void)t; (void)sev; (void)c; (void)ids; (void)en;
}
__attribute__((visibility("default")))
void glDebugMessageInsert(GLenum s, GLenum t, GLuint id, GLenum sev, GLsizei l, const GLchar *buf) {
    (void)s; (void)t; (void)id; (void)sev; (void)l; (void)buf;
}
__attribute__((visibility("default")))
void glPushDebugGroup(GLenum s, GLuint id, GLsizei l, const GLchar *m) { (void)s; (void)id; (void)l; (void)m; }
__attribute__((visibility("default")))
void glObjectLabel(GLenum id, GLuint name, GLsizei l, const GLchar *lab) { (void)id; (void)name; (void)l; (void)lab; }
__attribute__((visibility("default")))
void glGetObjectLabel(GLenum id, GLuint name, GLsizei bs, GLsizei *l, GLchar *lab) {
    (void)id; (void)name; if (l) *l = 0; if (lab && bs > 0) lab[0] = '\0';
}
__attribute__((visibility("default")))
GLuint glGetDebugMessageLog(GLuint count, GLsizei bs, GLenum *s, GLenum *t, GLuint *ids, GLenum *sev, GLsizei *lens, GLchar *log) {
    (void)count; (void)bs; (void)s; (void)t; (void)ids; (void)sev; (void)lens; (void)log; return 0;
}
__attribute__((visibility("default")))
void glReadnPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t, GLsizei bs, void *data) {
    (void)bs; glReadPixels(x, y, w, h, f, t, data);
}
__attribute__((visibility("default")))
void glGetQueryObjectui64vEXT(GLuint id, GLenum pname, GLuint64 *params) {
    if (!params) return;
    struct __attribute__((packed)) { uint32_t id; uint32_t pname; } req = { id, pname };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_GL_GET_QUERY_OBJECT_UI64V, &req, sizeof(req));
    *params = shm ? shm->reply_u64 : 0ULL;
}
__attribute__((visibility("default")))
void glGetQueryObjecti64vEXT(GLuint id, GLenum pname, GLint64 *params) {
    GLuint64 v = 0;
    glGetQueryObjectui64vEXT(id, pname, &v);
    if (params) *params = (GLint64)v;
}
__attribute__((visibility("default")))
void glGetQueryObjectivEXT(GLuint id, GLenum pname, GLint *params) {
    GLuint v = 0;
    glGetQueryObjectuiv(id, pname, &v);
    if (params) *params = (GLint)v;
}
__attribute__((visibility("default")))
void glQueryCounterEXT(GLuint id, GLenum target) {
    struct __attribute__((packed)) { uint32_t id; uint32_t target; } req = { id, target };
    lar_ring_send_async(LAR_OP_GL_QUERY_COUNTER, &req, sizeof(req));
}
__attribute__((visibility("default")))
void glDiscardFramebufferEXT(GLenum target, GLsizei numAttachments, const GLenum *attachments) {
    glInvalidateFramebuffer(target, numAttachments, attachments);
}
__attribute__((visibility("default")))
void *glMapBufferOES(GLenum target, GLenum access) {
    (void)access;
    GLint sz = 0;
    glGetBufferParameteriv(target, 0x8764 /* GL_BUFFER_SIZE */, &sz);
    if (sz <= 0) return NULL;
    return glMapBufferRange(target, 0, sz, GL_MAP_WRITE_BIT | GL_MAP_READ_BIT);
}
__attribute__((visibility("default")))
void glGetBufferPointerv(GLenum target, GLenum pname, void **params) {
    (void)pname;
    if (!params) return;
    lar_ctx_shadow_t *st = lar_ring_get_current_shadow();
    if (st) {
        int i = find_mapped_slot(st, target);
        if (i >= 0) {
            *params = st->mapped[i].data;
            return;
        }
    }
    *params = NULL;
}
__attribute__((visibility("default")))
void glGetPointerv(GLenum pname, void **params) {
    (void)pname;
    if (params) *params = NULL;
}
__attribute__((visibility("default")))
void glObjectPtrLabel(const void *ptr, GLsizei length, const GLchar *label) {
    (void)ptr; (void)length; (void)label;
}
__attribute__((visibility("default")))
void glGetObjectPtrLabel(const void *ptr, GLsizei bufSize, GLsizei *length, GLchar *label) {
    (void)ptr;
    if (length) *length = 0;
    if (label && bufSize > 0) label[0] = '\0';
}
__attribute__((visibility("default")))
void glInsertEventMarkerEXT(GLsizei length, const GLchar *marker) { (void)length; (void)marker; }
__attribute__((visibility("default")))
void glPushGroupMarkerEXT(GLsizei length, const GLchar *marker) { (void)length; (void)marker; }
__attribute__((visibility("default")))
void glPopGroupMarkerEXT(void) {}
__attribute__((visibility("default")))
void glGetnUniformfv(GLuint program, GLint location, GLsizei bufSize, GLfloat *params) {
    (void)bufSize; glGetUniformfv(program, location, params);
}
__attribute__((visibility("default")))
void glGetnUniformiv(GLuint program, GLint location, GLsizei bufSize, GLint *params) {
    (void)bufSize; glGetUniformiv(program, location, params);
}
__attribute__((visibility("default")))
void glGetnUniformuiv(GLuint program, GLint location, GLsizei bufSize, GLuint *params) {
    (void)bufSize; glGetUniformuiv(program, location, params);
}
__attribute__((visibility("default")))
void glDrawBuffer(GLenum buf) { glDrawBuffers(1, &buf); }
__attribute__((visibility("default")))
void glClearDepth(double d) { glClearDepthf((GLfloat)d); }
__attribute__((visibility("default")))
void glDepthRange(double n, double f) { glDepthRangef((GLfloat)n, (GLfloat)f); }

/* ---------- Comprehensive proc lookup table for eglGetProcAddress ---------- */

static const lar_proc_entry_t g_lar_custom_procs[] = {
    { "glBindBuffer", (void *)glBindBuffer },
    { "glDeleteBuffers", (void *)glDeleteBuffers },
    { "glBindVertexArray", (void *)glBindVertexArray },
    { "glBindVertexArrayOES", (void *)glBindVertexArray },
    { "glGenVertexArrays", (void *)glGenVertexArrays },
    { "glGenVertexArraysOES", (void *)glGenVertexArrays },
    { "glDeleteVertexArrays", (void *)glDeleteVertexArrays },
    { "glDeleteVertexArraysOES", (void *)glDeleteVertexArrays },
    { "glIsVertexArray", (void *)glIsVertexArray },
    { "glIsVertexArrayOES", (void *)glIsVertexArray },
    { "glEnableVertexAttribArray", (void *)glEnableVertexAttribArray },
    { "glDisableVertexAttribArray", (void *)glDisableVertexAttribArray },
    { "glVertexAttribDivisor", (void *)glVertexAttribDivisor },
    { "glVertexAttribDivisorANGLE", (void *)glVertexAttribDivisor },
    { "glVertexAttribDivisorEXT", (void *)glVertexAttribDivisor },
    { "glVertexAttribPointer", (void *)glVertexAttribPointer },
    { "glVertexAttribIPointer", (void *)glVertexAttribIPointer },
    { "glPixelStorei", (void *)glPixelStorei },
    { "glDrawArrays", (void *)glDrawArrays },
    { "glDrawArraysInstanced", (void *)glDrawArraysInstanced },
    { "glDrawArraysInstancedANGLE", (void *)glDrawArraysInstanced },
    { "glDrawArraysInstancedEXT", (void *)glDrawArraysInstanced },
    { "glDrawElements", (void *)glDrawElements },
    { "glDrawElementsInstanced", (void *)glDrawElementsInstanced },
    { "glDrawElementsInstancedANGLE", (void *)glDrawElementsInstanced },
    { "glDrawElementsInstancedEXT", (void *)glDrawElementsInstanced },
    { "glDrawRangeElements", (void *)glDrawRangeElements },
    { "glBufferData", (void *)glBufferData },
    { "glBufferSubData", (void *)glBufferSubData },
    { "glMapBufferRange", (void *)glMapBufferRange },
    { "glMapBufferRangeEXT", (void *)glMapBufferRange },
    { "glFlushMappedBufferRange", (void *)glFlushMappedBufferRange },
    { "glFlushMappedBufferRangeEXT", (void *)glFlushMappedBufferRange },
    { "glUnmapBuffer", (void *)glUnmapBuffer },
    { "glUnmapBufferOES", (void *)glUnmapBuffer },
    { "glMapBufferOES", (void *)glMapBufferOES },
    { "glTexImage2D", (void *)glTexImage2D },
    { "glTexSubImage2D", (void *)glTexSubImage2D },
    { "glTexImage3D", (void *)glTexImage3D },
    { "glTexImage3DOES", (void *)glTexImage3D },
    { "glTexSubImage3D", (void *)glTexSubImage3D },
    { "glTexSubImage3DOES", (void *)glTexSubImage3D },
    { "glCompressedTexImage2D", (void *)glCompressedTexImage2D },
    { "glCompressedTexSubImage2D", (void *)glCompressedTexSubImage2D },
    { "glCompressedTexImage3D", (void *)glCompressedTexImage3D },
    { "glCompressedTexSubImage3D", (void *)glCompressedTexSubImage3D },
    { "glReadPixels", (void *)glReadPixels },
    { "glReadnPixels", (void *)glReadnPixels },
    { "glReadnPixelsEXT", (void *)glReadnPixels },
    { "glReadnPixelsKHR", (void *)glReadnPixels },
    { "glShaderSource", (void *)glShaderSource },
    { "glShaderBinary", (void *)glShaderBinary },
    { "glGetShaderInfoLog", (void *)glGetShaderInfoLog },
    { "glGetProgramInfoLog", (void *)glGetProgramInfoLog },
    { "glGetShaderSource", (void *)glGetShaderSource },
    { "glGetActiveAttrib", (void *)glGetActiveAttrib },
    { "glGetActiveUniform", (void *)glGetActiveUniform },
    { "glGetActiveUniformBlockName", (void *)glGetActiveUniformBlockName },
    { "glGetActiveUniformBlockiv", (void *)glGetActiveUniformBlockiv },
    { "glGetUniformIndices", (void *)glGetUniformIndices },
    { "glGetActiveUniformsiv", (void *)glGetActiveUniformsiv },
    { "glGetUniformfv", (void *)glGetUniformfv },
    { "glGetUniformiv", (void *)glGetUniformiv },
    { "glGetUniformuiv", (void *)glGetUniformuiv },
    { "glTransformFeedbackVaryings", (void *)glTransformFeedbackVaryings },
    { "glGetTransformFeedbackVarying", (void *)glGetTransformFeedbackVarying },
    { "glGetProgramBinary", (void *)glGetProgramBinary },
    { "glGetProgramBinaryOES", (void *)glGetProgramBinary },
    { "glProgramBinary", (void *)glProgramBinary },
    { "glProgramBinaryOES", (void *)glProgramBinary },
    { "glGetShaderPrecisionFormat", (void *)glGetShaderPrecisionFormat },
    { "glGetAttachedShaders", (void *)glGetAttachedShaders },
    { "glBindFramebuffer", (void *)glBindFramebuffer },
    { "glDeleteFramebuffers", (void *)glDeleteFramebuffers },
    { "glDrawBuffers", (void *)glDrawBuffers },
    { "glDrawBuffersEXT", (void *)glDrawBuffers },
    { "glReadBuffer", (void *)glReadBuffer },
    { "glInvalidateFramebuffer", (void *)glInvalidateFramebuffer },
    { "glInvalidateSubFramebuffer", (void *)glInvalidateSubFramebuffer },
    { "glDiscardFramebufferEXT", (void *)glDiscardFramebufferEXT },
    { "glBlitFramebuffer", (void *)glBlitFramebuffer },
    { "glBlitFramebufferANGLE", (void *)glBlitFramebuffer },
    { "glBlitFramebufferNV", (void *)glBlitFramebuffer },
    { "glRenderbufferStorageMultisample", (void *)glRenderbufferStorageMultisample },
    { "glRenderbufferStorageMultisampleANGLE", (void *)glRenderbufferStorageMultisample },
    { "glRenderbufferStorageMultisampleEXT", (void *)glRenderbufferStorageMultisample },
    { "glTexStorage2D", (void *)glTexStorage2D },
    { "glTexStorage2DEXT", (void *)glTexStorage2D },
    { "glTexStorage3D", (void *)glTexStorage3D },
    { "glTexStorage3DEXT", (void *)glTexStorage3D },
    { "glGetString", (void *)glGetString },
    { "glGetStringi", (void *)glGetStringi },
    { "glGetIntegerv", (void *)glGetIntegerv },
    { "glGetInteger64v", (void *)glGetInteger64v },
    { "glGetFloatv", (void *)glGetFloatv },
    { "glGetBooleanv", (void *)glGetBooleanv },
    { "glGetIntegeri_v", (void *)glGetIntegeri_v },
    { "glGetInteger64i_v", (void *)glGetInteger64i_v },
    { "glGetBooleani_v", (void *)glGetBooleani_v },
    { "glGetBufferParameteriv", (void *)glGetBufferParameteriv },
    { "glGetBufferParameteri64v", (void *)glGetBufferParameteri64v },
    { "glGetInternalformativ", (void *)glGetInternalformativ },
    { "glGetVertexAttribfv", (void *)glGetVertexAttribfv },
    { "glGetVertexAttribiv", (void *)glGetVertexAttribiv },
    { "glGetVertexAttribIiv", (void *)glGetVertexAttribIiv },
    { "glGetVertexAttribIuiv", (void *)glGetVertexAttribIuiv },
    { "glGetVertexAttribPointerv", (void *)glGetVertexAttribPointerv },
    { "glFenceSync", (void *)glFenceSync },
    { "glDeleteSync", (void *)glDeleteSync },
    { "glClientWaitSync", (void *)glClientWaitSync },
    { "glWaitSync", (void *)glWaitSync },
    { "glIsSync", (void *)glIsSync },
    { "glGetSynciv", (void *)glGetSynciv },
    { "glEGLImageTargetTexture2DOES", (void *)glEGLImageTargetTexture2DOES },
    { "glEGLImageTargetRenderbufferStorageOES", (void *)glEGLImageTargetRenderbufferStorageOES },
    { "glGenQueriesEXT", (void *)glGenQueries },
    { "glDeleteQueriesEXT", (void *)glDeleteQueries },
    { "glIsQueryEXT", (void *)glIsQuery },
    { "glBeginQueryEXT", (void *)glBeginQuery },
    { "glEndQueryEXT", (void *)glEndQuery },
    { "glGetQueryivEXT", (void *)glGetQueryiv },
    { "glGetQueryObjectuivEXT", (void *)glGetQueryObjectuiv },
    { "glGetQueryObjectiv", (void *)glGetQueryObjectivEXT },
    { "glGetQueryObjectivEXT", (void *)glGetQueryObjectivEXT },
    { "glGetQueryObjectui64v", (void *)glGetQueryObjectui64vEXT },
    { "glGetQueryObjectui64vEXT", (void *)glGetQueryObjectui64vEXT },
    { "glGetQueryObjecti64v", (void *)glGetQueryObjecti64vEXT },
    { "glGetQueryObjecti64vEXT", (void *)glGetQueryObjecti64vEXT },
    { "glQueryCounter", (void *)glQueryCounterEXT },
    { "glQueryCounterEXT", (void *)glQueryCounterEXT },
    { "glGetBufferPointerv", (void *)glGetBufferPointerv },
    { "glMapBuffer", (void *)glMapBufferOES },
    { "glGetPointerv", (void *)glGetPointerv },
    { "glObjectPtrLabel", (void *)glObjectPtrLabel },
    { "glGetObjectPtrLabel", (void *)glGetObjectPtrLabel },
    { "glInsertEventMarkerEXT", (void *)glInsertEventMarkerEXT },
    { "glPushGroupMarkerEXT", (void *)glPushGroupMarkerEXT },
    { "glPopGroupMarkerEXT", (void *)glPopGroupMarkerEXT },
    { "glGetnUniformfv", (void *)glGetnUniformfv },
    { "glGetnUniformiv", (void *)glGetnUniformiv },
    { "glGetnUniformuiv", (void *)glGetnUniformuiv },
    { "glDrawBuffer", (void *)glDrawBuffer },
    { "glClearDepth", (void *)glClearDepth },
    { "glDepthRange", (void *)glDepthRange },
    { "glGetGraphicsResetStatusEXT", (void *)glGetGraphicsResetStatus },
    { "glGetGraphicsResetStatusKHR", (void *)glGetGraphicsResetStatus },
    { "glDebugMessageCallback", (void *)glDebugMessageCallback },
    { "glDebugMessageCallbackKHR", (void *)glDebugMessageCallback },
    { "glDebugMessageControl", (void *)glDebugMessageControl },
    { "glDebugMessageControlKHR", (void *)glDebugMessageControl },
    { "glDebugMessageInsert", (void *)glDebugMessageInsert },
    { "glDebugMessageInsertKHR", (void *)glDebugMessageInsert },
    { "glPushDebugGroup", (void *)glPushDebugGroup },
    { "glPushDebugGroupKHR", (void *)glPushDebugGroup },
    { "glPopDebugGroup", (void *)glPopDebugGroup },
    { "glPopDebugGroupKHR", (void *)glPopDebugGroup },
    { "glObjectLabel", (void *)glObjectLabel },
    { "glObjectLabelKHR", (void *)glObjectLabel },
    { "glGetObjectLabel", (void *)glGetObjectLabel },
    { "glGetObjectLabelKHR", (void *)glGetObjectLabel },
    { "glGetDebugMessageLog", (void *)glGetDebugMessageLog },
    { "glGetDebugMessageLogKHR", (void *)glGetDebugMessageLog },
    { NULL, NULL }
};

static void *lookup_exact_proc(const char *name) {
    for (size_t i = 0; g_lar_custom_procs[i].name; i++) {
        if (strcmp(g_lar_custom_procs[i].name, name) == 0) return g_lar_custom_procs[i].fn;
    }
    for (size_t i = 0; g_lar_gen_procs[i].name; i++) {
        if (strcmp(g_lar_gen_procs[i].name, name) == 0) return g_lar_gen_procs[i].fn;
    }
    return NULL;
}

__attribute__((visibility("default")))
void *lar_gles_lookup_proc(const char *name) {
    if (!name) return NULL;
    void *fn = lookup_exact_proc(name);
    if (fn) return fn;

    /* Automatically resolve EXT/OES/KHR/ANGLE/ARB/NV/APPLE aliases to core GLES 3.2 symbols */
    static const char *const suffixes[] = {
        "ANGLE", "APPLE", "EXT", "OES", "KHR", "ARB", "NV", "OVR", "IMG", "QCOM", "ARM", NULL
    };
    size_t len = strlen(name);
    char base[128];
    if (len < sizeof(base)) {
        for (int i = 0; suffixes[i]; i++) {
            size_t slen = strlen(suffixes[i]);
            if (len > slen && strcmp(name + len - slen, suffixes[i]) == 0) {
                memcpy(base, name, len - slen);
                base[len - slen] = '\0';
                fn = lookup_exact_proc(base);
                if (fn) return fn;
            }
        }
    }
    return NULL;
}
