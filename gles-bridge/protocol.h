#ifndef LAR_GLES_PROTOCOL_H
#define LAR_GLES_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>

/*
 * Lock-free shared-memory (memfd) ring buffer + Unix socket handshake between:
 *   - Guest (glibc aarch64): libEGL.so.1 / libGLESv2.so.2
 *   - Host  (Bionic aarch64): liblar_gles_server.so (native Android EGL + GLES 3.2)
 *
 * Async void GL commands write directly into the 8 MiB memfd ring with ~30 ns latency
 * and ZERO syscalls unless waking a sleeping server worker. Sync commands wait on
 * a cache-line-aligned atomic reply flag + eventfd fallback (< 5 us roundtrip).
 */

#define LAR_GLES_RING_DATA_SIZE (8u * 1024u * 1024u)   /* 8 MiB power-of-2 ring */
#define LAR_GLES_RING_MASK      (LAR_GLES_RING_DATA_SIZE - 1u)
#define LAR_GLES_REPLY_BUF_SIZE (2u * 1024u * 1024u)   /* 2 MiB sync reply buffer */
#define LAR_GLES_BIG_PAYLOAD_MAX (LAR_GLES_RING_DATA_SIZE / 2u)

#define LAR_GLES_SHM_MAGIC 0x4C474C33u /* 'LGL3' */
#define LAR_GLES_SHM_VERSION 1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t ring_size;
    uint32_t reply_size;

    _Alignas(64) _Atomic uint64_t write_pos;
    _Alignas(64) _Atomic uint64_t read_pos;
    _Alignas(64) _Atomic uint32_t server_sleeping;
    _Alignas(64) _Atomic uint32_t reply_seq;
    _Alignas(64) _Atomic uint32_t client_closed;

    /* Sync reply area (written by server before incrementing reply_seq) */
    _Alignas(64) uint32_t reply_len;
    int32_t reply_status;
    uint64_t reply_u64;
    uint64_t reply_u64_2;
    uint64_t reply_u64_3;
    uint8_t reply_data[LAR_GLES_REPLY_BUF_SIZE];

    /* Contiguous ring buffer data */
    _Alignas(64) uint8_t ring_data[LAR_GLES_RING_DATA_SIZE];
} lar_gles_shm_t;

typedef struct __attribute__((packed)) {
    uint16_t op;
    uint16_t flags; /* bit0 = sync reply requested */
    uint32_t payload_len;
} lar_cmd_hdr_t;

#define LAR_CMD_FLAG_SYNC 1u

/* Handshake message sent over lar-gles.sock with 3 SCM_RIGHTS FDs:
 * [0] = ring memfd, [1] = kick_fd (client -> server eventfd), [2] = reply_fd (server -> client eventfd) */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t pid;
    uint32_t tid;
} lar_gles_hello_t;

/* Control & EGL opcodes (0..99) */
enum {
    LAR_OP_NOP = 0,
    LAR_OP_WRAP = 1,

    /* EGL management opcodes */
    LAR_OP_EGL_INIT = 10,
    LAR_OP_EGL_GET_CONFIGS = 11,
    LAR_OP_EGL_CREATE_CONTEXT = 12,
    LAR_OP_EGL_DESTROY_CONTEXT = 13,
    LAR_OP_EGL_CREATE_WINDOW_SURFACE = 14,
    LAR_OP_EGL_CREATE_PBUFFER_SURFACE = 15,
    LAR_OP_EGL_DESTROY_SURFACE = 16,
    LAR_OP_EGL_MAKE_CURRENT = 17,
    LAR_OP_EGL_SWAP_BUFFERS = 18,
    LAR_OP_EGL_RESIZE_SURFACE = 19,
    LAR_OP_EGL_CREATE_IMAGE_GL_TEX2D = 20,
    LAR_OP_EGL_DESTROY_IMAGE = 21,
    LAR_OP_EGL_CREATE_SYNC = 22,
    LAR_OP_EGL_DESTROY_SYNC = 23,
    LAR_OP_EGL_CLIENT_WAIT_SYNC = 24,
    LAR_OP_EGL_WAIT_SYNC = 25,
    LAR_OP_EGL_GET_SYNC_ATTRIB = 26,

    /* Custom / stateful GLES opcodes (50..99) */
    LAR_OP_GL_SHADER_SOURCE = 50,
    LAR_OP_GL_BUFFER_DATA = 51,
    LAR_OP_GL_BUFFER_SUB_DATA = 52,
    LAR_OP_GL_TEX_IMAGE_2D = 53,
    LAR_OP_GL_TEX_SUB_IMAGE_2D = 54,
    LAR_OP_GL_TEX_IMAGE_3D = 55,
    LAR_OP_GL_TEX_SUB_IMAGE_3D = 56,
    LAR_OP_GL_COMPRESSED_TEX_IMAGE_2D = 57,
    LAR_OP_GL_COMPRESSED_TEX_SUB_IMAGE_2D = 58,
    LAR_OP_GL_COMPRESSED_TEX_IMAGE_3D = 59,
    LAR_OP_GL_COMPRESSED_TEX_SUB_IMAGE_3D = 60,
    LAR_OP_GL_READ_PIXELS = 61,
    LAR_OP_GL_GET_STRING = 62,
    LAR_OP_GL_GET_STRINGI = 63,
    LAR_OP_GL_GET_INTEGERV = 64,
    LAR_OP_GL_GET_INTEGER64V = 65,
    LAR_OP_GL_GET_FLOATV = 66,
    LAR_OP_GL_GET_BOOLEANV = 67,
    LAR_OP_GL_GET_INTEGERI_V = 68,
    LAR_OP_GL_GET_INTEGER64I_V = 69,
    LAR_OP_GL_GET_BOOLEANI_V = 70,
    LAR_OP_GL_VERTEX_ATTRIB_POINTER = 71,
    LAR_OP_GL_VERTEX_ATTRIB_I_POINTER = 72,
    LAR_OP_GL_CLIENT_ARRAY_UPLOAD = 73,
    LAR_OP_GL_CLIENT_INDEX_DRAW = 74,
    LAR_OP_GL_DRAW_ELEMENTS = 75,
    LAR_OP_GL_DRAW_ELEMENTS_INSTANCED = 76,
    LAR_OP_GL_DRAW_RANGE_ELEMENTS = 77,
    LAR_OP_GL_BIND_FRAMEBUFFER = 78,
    LAR_OP_GL_DRAW_BUFFERS = 79,
    LAR_OP_GL_READ_BUFFER = 80,
    LAR_OP_GL_INVALIDATE_FRAMEBUFFER = 81,
    LAR_OP_GL_INVALIDATE_SUB_FRAMEBUFFER = 82,
    LAR_OP_GL_EGL_IMAGE_TARGET_TEX2D = 83,
    LAR_OP_GL_EGL_IMAGE_TARGET_RBO = 84,
    LAR_OP_GL_READ_BUFFER_DATA = 85,
    LAR_OP_GL_GET_SHADER_INFO_LOG = 86,
    LAR_OP_GL_GET_PROGRAM_INFO_LOG = 87,
    LAR_OP_GL_GET_SHADER_SOURCE = 88,
    LAR_OP_GL_GET_ACTIVE_ATTRIB = 89,
    LAR_OP_GL_GET_ACTIVE_UNIFORM = 90,
    LAR_OP_GL_GET_ACTIVE_UNIFORM_BLOCK_NAME = 91,
    LAR_OP_GL_GET_UNIFORM_INDICES = 92,
    LAR_OP_GL_GET_ACTIVE_UNIFORMSIV = 93,
    LAR_OP_GL_GET_UNIFORM_FV = 94,
    LAR_OP_GL_GET_UNIFORM_IV = 95,
    LAR_OP_GL_GET_UNIFORM_UIV = 96,
    LAR_OP_GL_TRANSFORM_FEEDBACK_VARYINGS = 97,
    LAR_OP_GL_GET_TRANSFORM_FEEDBACK_VARYING = 98,
    LAR_OP_GL_GET_PROGRAM_BINARY = 99,
    LAR_OP_GL_PROGRAM_BINARY = 100,
    LAR_OP_GL_GET_BUFFER_PARAMETERIV = 101,
    LAR_OP_GL_GET_BUFFER_PARAMETERI64V = 102,
    LAR_OP_GL_GET_INTERNALFORMATIV = 103,
    LAR_OP_GL_GET_SYNCIV = 104,
    LAR_OP_GL_FENCE_SYNC = 105,
    LAR_OP_GL_DELETE_SYNC = 106,
    LAR_OP_GL_CLIENT_WAIT_SYNC = 107,
    LAR_OP_GL_WAIT_SYNC = 108,
    LAR_OP_GL_IS_SYNC = 109,
    LAR_OP_GL_GET_SHADER_PRECISION_FORMAT = 110,
    LAR_OP_GL_GET_ATTACHED_SHADERS = 111,
    LAR_OP_GL_GET_VERTEX_ATTRIB_FV = 112,
    LAR_OP_GL_GET_VERTEX_ATTRIB_IV = 113,
    LAR_OP_GL_GET_VERTEX_ATTRIB_IIV = 114,
    LAR_OP_GL_GET_VERTEX_ATTRIB_IUIV = 115,
    LAR_OP_GL_GET_VERTEX_ATTRIB_POINTERV = 116,
    LAR_OP_GL_GET_QUERY_OBJECT_UI64V = 117,
    LAR_OP_GL_QUERY_COUNTER = 118,
    LAR_OP_GL_BIND_BUFFER = 119,
    LAR_OP_GL_BIND_VERTEX_ARRAY = 120,
    LAR_OP_GL_DELETE_VERTEX_ARRAYS = 121,
    LAR_OP_GL_ENABLE_VERTEX_ATTRIB_ARRAY = 122,
    LAR_OP_GL_DISABLE_VERTEX_ATTRIB_ARRAY = 123,
    LAR_OP_GL_VERTEX_ATTRIB_DIVISOR = 124,
    LAR_OP_GL_PIXEL_STOREI = 125,
    LAR_OP_GL_DRAW_ARRAYS = 126,
    LAR_OP_GL_DRAW_ARRAYS_INSTANCED = 127,
    LAR_OP_GL_GET_ACTIVE_UNIFORM_BLOCKIV = 128,
    LAR_OP_GL_DELETE_BUFFERS = 129,
    LAR_OP_GL_DELETE_FRAMEBUFFERS = 130,

    /* Auto-generated GLES 3.2 opcodes start at 200 */
    LAR_OP_GEN_BASE = 200
};

/* EGL config record returned by LAR_OP_EGL_GET_CONFIGS */
typedef struct __attribute__((packed)) {
    uint32_t config_id;
    int32_t red_size;
    int32_t green_size;
    int32_t blue_size;
    int32_t alpha_size;
    int32_t depth_size;
    int32_t stencil_size;
    int32_t sample_buffers;
    int32_t samples;
    int32_t surface_type;
    int32_t renderable_type;
    int32_t buffer_size;
    int32_t native_visual_id;
} lar_egl_config_info_t;

/* Swap reply payload */
typedef struct __attribute__((packed)) {
    uint64_t ahb_token;
    uint32_t width;
    uint32_t height;
    uint32_t generation;
    uint32_t flags; /* bit0 = flip_y, bit1 = opaque */
} lar_egl_swap_reply_t;

/* Zero-copy SHM magic header (must match wayland-bridge/src/compositor.rs!) */
#define LAR_AHB_SHM_MAGIC0 0x5A52414Cu /* 'LARZ' */
#define LAR_AHB_SHM_MAGIC1 0x31424841u /* 'AHB1' */

typedef struct __attribute__((packed)) {
    uint32_t magic0;
    uint32_t magic1;
    uint64_t token_id;
    uint32_t width;
    uint32_t height;
    uint32_t generation;
    uint32_t flags;
} lar_ahb_shm_magic_t;

static inline uint32_t lar_align8(uint32_t n) {
    return (n + 7u) & ~7u;
}

#endif /* LAR_GLES_PROTOCOL_H */
