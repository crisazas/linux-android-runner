#!/usr/bin/env bash
set -euo pipefail

# Reproducibly cross-compile upstream libepoxy + virglrenderer (pure Android EGL, no GBM)
# into a standalone PIE binary (`libvirgl_server.so`) that bridges Linux Mesa `GALLIUM_DRIVER=virpipe`
# onto ANY Android device's native hardware OpenGL ES 3.2 GPU (Mali, Xclipse, PowerVR, Adreno).

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/libvirgl_server.so"
BUILD_ROOT="${VIRGL_BUILD_ROOT:-/tmp/lar-virgl-build}"

if [[ -f "${OUT}" && "${FORCE_REBUILD_VIRGL:-0}" != "1" ]]; then
  echo "[build-virgl] Using cached ${OUT} ($(stat -c%s "${OUT}") bytes)"
  exit 0
fi

# Locate Android NDK (prefer NDK 28/29 from ANDROID_NDK_HOME or ANDROID_HOME/ndk)
NDK_DIR="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
if [[ -z "${NDK_DIR}" ]]; then
  NDK_DIR="$(ls -d "${ANDROID_HOME:-${ANDROID_SDK_ROOT:-${HOME}/Android/Sdk}}/ndk/"* 2>/dev/null | sort -V | tail -n 1 || true)"
fi
if [[ -z "${NDK_DIR}" || ! -d "${NDK_DIR}" ]]; then
  echo "ERROR: Android NDK not found. Set ANDROID_NDK_HOME." >&2
  exit 1
fi

BIN="${NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin"
CLANG="${BIN}/aarch64-linux-android30-clang"
CLANGXX="${BIN}/aarch64-linux-android30-clang++"
PREFIX="${BUILD_ROOT}/install"

mkdir -p "${BUILD_ROOT}" "${PREFIX}/lib/pkgconfig" "$(dirname "${OUT}")"

if [[ ! -d "${BUILD_ROOT}/libepoxy" ]]; then
  git clone --depth 1 https://github.com/anholt/libepoxy.git "${BUILD_ROOT}/libepoxy"
fi
if [[ ! -d "${BUILD_ROOT}/virglrenderer" ]]; then
  git clone --depth 1 https://gitlab.freedesktop.org/virgl/virglrenderer.git "${BUILD_ROOT}/virglrenderer"
fi

# Patch virglrenderer for pure Android EGL (no GBM / DRM render node required)
python3 - "${BUILD_ROOT}/virglrenderer" << 'PY'
import os, sys

root = sys.argv[1]
meson_p = os.path.join(root, "meson.build")
s = open(meson_p).read()
old = "if with_host_windows or with_host_darwin"
new = "if with_host_windows or with_host_darwin or host_machine.system() == 'android'"
if old in s and new not in s:
    open(meson_p, "w").write(s.replace(old, new, 1))

winsys_p = os.path.join(root, "src/vrend/vrend_winsys.c")
s2 = open(winsys_p).read()
if "#elif defined(HAVE_EPOXY_EGL_H)" not in s2:
    s2 = s2.replace(
"""      use_context = CONTEXT_EGL;
#else
      (void)preferred_fd;""",
"""      use_context = CONTEXT_EGL;
#elif defined(HAVE_EPOXY_EGL_H)
      (void)preferred_fd;
      egl = virgl_egl_init(EGL_DEFAULT_DISPLAY,
                           flags & VIRGL_RENDERER_USE_SURFACELESS,
                           flags & VIRGL_RENDERER_USE_GLES);
      if (!egl)
         return -1;
      use_context = CONTEXT_EGL;
#else
      (void)preferred_fd;""",
        1,
    )
    s2 = s2.replace(
"""      if (gbm) {
         virgl_gbm_fini(gbm);
         gbm = NULL;
      }
   } else if (use_context == CONTEXT_EGL_EXTERNAL) {
      free(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   }
#endif""",
"""      if (gbm) {
         virgl_gbm_fini(gbm);
         gbm = NULL;
      }
   } else if (use_context == CONTEXT_EGL_EXTERNAL) {
      free(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   }
#elif defined(HAVE_EPOXY_EGL_H)
   if (use_context == CONTEXT_EGL) {
      virgl_egl_destroy(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   } else if (use_context == CONTEXT_EGL_EXTERNAL) {
      free(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   }
#endif""",
        1,
    )
    open(winsys_p, "w").write(s2)

# Keep vtest socket alive on benign guest GL command errors (matching QEMU virtio-gpu),
# rather than disconnecting the client and triggering Mesa virpipe abort().
vtest_p = os.path.join(root, "vtest/vtest_renderer.c")
s3 = open(vtest_p).read()
old_submit = """   cbuf = malloc(length_dw * 4);
   if (!cbuf) {
      return -1;
   }

   ret = ctx->input->read(ctx->input, cbuf, length_dw * 4);
   if (ret != (int)length_dw * 4) {
      free(cbuf);
      return -1;
   }

   ret = virgl_renderer_submit_cmd(cbuf, ctx->ctx_id, length_dw);

   free(cbuf);
   if (ret)
      return -1;"""
new_submit = """   static uint32_t *lar_cbuf = NULL;
   static size_t lar_cbuf_cap = 0;
   size_t need_bytes = (size_t)length_dw * 4;
   if (need_bytes > lar_cbuf_cap) {
      size_t next = (need_bytes + 65535u) & ~65535u;
      uint32_t *nb = (uint32_t *)realloc(lar_cbuf, next);
      if (!nb)
         return -1;
      lar_cbuf = nb;
      lar_cbuf_cap = next;
   }
   cbuf = lar_cbuf;

   ret = ctx->input->read(ctx->input, cbuf, length_dw * 4);
   if (ret != (int)length_dw * 4) {
      return -1;
   }

   ret = virgl_renderer_submit_cmd(cbuf, ctx->ctx_id, length_dw);

   if (ret) {
      /* Command packet was fully framed and consumed; keep the vtest socket alive. */
      vtest_create_implicit_fence(&renderer);
      return 0;
   }"""
if old_submit in s3:
    open(vtest_p, "w").write(s3.replace(old_submit, new_submit, 1))

# Log command name on unexpected dispatch failures for easier diagnostics, and enlarge
# client Unix socket buffers (4 MiB) to avoid fragmentation on large GPU batches.
vserv_p = os.path.join(root, "vtest/vtest_server.c")
s4 = open(vserv_p).read()
old_disp = "   if (ret < 0) {\n      return VTEST_CLIENT_ERROR_COMMAND_DISPATCH;\n   }"
new_disp = '   if (ret < 0) {\n      fprintf(stderr, "vtest dispatch error: cmd=%s len=%u ret=%d\\n", cmd->name, header[0], ret);\n      return VTEST_CLIENT_ERROR_COMMAND_DISPATCH;\n   }'
if old_disp in s4:
    s4 = s4.replace(old_disp, new_disp, 1)
old_acc = """      int new_fd = accept(server.socket, NULL, NULL);
      if (new_fd < 0) {
         perror("Failed to accept socket.");
         exit(1);
      }"""
new_acc = """      int new_fd = accept(server.socket, NULL, NULL);
      if (new_fd < 0) {
         perror("Failed to accept socket.");
         exit(1);
      }
      {
         int sock_buf = 4 * 1024 * 1024;
         setsockopt(new_fd, SOL_SOCKET, SO_SNDBUF, &sock_buf, sizeof(sock_buf));
         setsockopt(new_fd, SOL_SOCKET, SO_RCVBUF, &sock_buf, sizeof(sock_buf));
      }"""
if old_acc in s4 and "SO_SNDBUF" not in s4:
    s4 = s4.replace(old_acc, new_acc, 1)
# Drain immediately ready commands in a tight batch instead of bouncing back through
# select() + vtest_poll_context() on every single 8-byte header.
old_disp_loop = """      ret = vtest_client_dispatch_commands(client);
      if (ret) {"""
new_disp_loop = """      for (int lar_batch = 0; lar_batch < 32; lar_batch++) {
         ret = vtest_client_dispatch_commands(client);
         if (ret)
            break;
         struct pollfd pfd = { .fd = client->in_fd, .events = POLLIN };
         if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN))
            break;
      }
      if (ret) {"""
if old_disp_loop in s4 and "lar_batch" not in s4:
    if "#include <poll.h>" not in s4:
        s4 = "#include <poll.h>\n" + s4
    s4 = s4.replace(old_disp_loop, new_disp_loop, 1)
open(vserv_p, "w").write(s4)

# Pipeline vtest_resource_busy_wait (allow up to 4 in-flight GPU batches instead of
# draining Mali-G68 to idle ~200x/sec) and coalesce reply into a single write syscall.
s3 = open(vtest_p).read()
old_bw_loop = """   do {
      busy = renderer.implicit_fence_completed !=
             renderer.implicit_fence_submitted;
      if (!busy || !(flags & VCMD_BUSY_WAIT_FLAG_WAIT))
         break;

      /* TODO this is bad when there are multiple clients */
      fd = virgl_renderer_get_poll_fd();
      if (fd != -1) {
         vtest_wait_for_fd_read(fd);
      }
      virgl_renderer_poll();
   } while (true);"""
new_bw_loop = """   /* All vtest TRANSFER_PUT2/GET2/SUBMIT_CMD copy out of/into res->iov synchronously
    * before returning, so res->iov is immediately coherent for guest reuse. Only throttle
    * when >4 GPU batches are in flight so Mali-G68 stays pipelined instead of stalling. */
   do {
      uint32_t in_flight = renderer.implicit_fence_submitted - renderer.implicit_fence_completed;
      busy = (in_flight > 4);
      if (!busy || !(flags & VCMD_BUSY_WAIT_FLAG_WAIT))
         break;

      fd = virgl_renderer_get_poll_fd();
      if (fd != -1) {
         vtest_wait_for_fd_read(fd);
      }
      virgl_renderer_poll();
   } while (true);"""
if old_bw_loop in s3:
    s3 = s3.replace(old_bw_loop, new_bw_loop, 1)
open(vtest_p, "w").write(s3)
old_bw = """   hdr_buf[VTEST_CMD_LEN] = 1;
   hdr_buf[VTEST_CMD_ID] = VCMD_RESOURCE_BUSY_WAIT;
   reply_buf[0] = busy ? 1 : 0;

   ret = vtest_block_write(ctx->out_fd, hdr_buf, sizeof(hdr_buf));
   if (ret < 0) {
      return ret;
   }

   ret = vtest_block_write(ctx->out_fd, reply_buf, sizeof(reply_buf));
   if (ret < 0) {
      return ret;
   }"""
new_bw = """   uint32_t combined_reply[VTEST_HDR_SIZE + 1] = {
      [VTEST_CMD_LEN] = 1,
      [VTEST_CMD_ID] = VCMD_RESOURCE_BUSY_WAIT,
      [VTEST_CMD_DATA_START] = busy ? 1 : 0,
   };
   (void)hdr_buf;
   (void)reply_buf;
   ret = vtest_block_write(ctx->out_fd, combined_reply, sizeof(combined_reply));
   if (ret < 0) {
      return ret;
   }"""
if old_bw in s3:
    open(vtest_p, "w").write(s3.replace(old_bw, new_bw, 1))

# Generate thread-safe Android AHardwareBuffer sideband IPC helper (lar_ahb_ipc.h)
# used by both VirGL GLES scanout (zero-copy AFBC AHB, no glReadPixels) and Venus Vulkan WSI.
lar_ipc_p = os.path.join(root, "src/lar_ahb_ipc.h")
open(lar_ipc_p, "w").write("""#ifndef LAR_AHB_IPC_H
#define LAR_AHB_IPC_H

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define LAR_AHB_OP_REGISTER   1u
#define LAR_AHB_OP_UNREGISTER 2u
#define LAR_AHB_OP_SET_FENCE  3u

#define LAR_AHB_SHM_MAGIC0 0x5A52414Cu /* 'LARZ' */
#define LAR_AHB_SHM_MAGIC1 0x31424841u /* 'AHB1' */

typedef struct __attribute__((packed)) {
   uint32_t op;
   uint32_t flags;
   uint64_t token_id;
   uint32_t width;
   uint32_t height;
   uint64_t gen;
} lar_ahb_msg_t;

typedef struct __attribute__((packed)) {
   uint32_t magic0;
   uint32_t magic1;
   uint64_t token_id;
   uint32_t width;
   uint32_t height;
   uint32_t generation;
   uint32_t flags;
} lar_ahb_shm_magic_t;

typedef struct {
   pthread_mutex_t lock;
   int fd;
   uint64_t next_token;
} lar_ahb_client_t;

static inline bool lar_ahb_send_all(int fd, const void *buf, size_t len) {
   const uint8_t *p = (const uint8_t *)buf;
   while (len > 0) {
      ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
      if (n < 0) {
         if (errno == EINTR) continue;
         return false;
      }
      if (n == 0) return false;
      p += (size_t)n;
      len -= (size_t)n;
   }
   return true;
}

static inline bool lar_ahb_recv_all(int fd, void *buf, size_t len) {
   uint8_t *p = (uint8_t *)buf;
   while (len > 0) {
      ssize_t n = recv(fd, p, len, 0);
      if (n < 0) {
         if (errno == EINTR) continue;
         return false;
      }
      if (n == 0) return false;
      p += (size_t)n;
      len -= (size_t)n;
   }
   return true;
}

static inline int lar_ahb_ensure_connected_locked(lar_ahb_client_t *c) {
   if (c->fd >= 0) return c->fd;
   const char *path = getenv("LAR_AHB_SOCK");
   if (!path || !path[0]) return -1;
   int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
   if (fd < 0) return -1;
   struct sockaddr_un addr;
   memset(&addr, 0, sizeof(addr));
   addr.sun_family = AF_UNIX;
   if (strlen(path) >= sizeof(addr.sun_path)) {
      close(fd);
      return -1;
   }
   strcpy(addr.sun_path, path);
   if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
      close(fd);
      return -1;
   }
   c->fd = fd;
   return fd;
}

static inline void lar_ahb_disconnect_locked(lar_ahb_client_t *c) {
   if (c->fd >= 0) {
      close(c->fd);
      c->fd = -1;
   }
}

static inline uint64_t lar_ahb_register(lar_ahb_client_t *c,
                                        AHardwareBuffer *ahb,
                                        uint32_t width,
                                        uint32_t height,
                                        uint32_t flags) {
   if (!ahb) return 0;
   pthread_mutex_lock(&c->lock);
   int fd = lar_ahb_ensure_connected_locked(c);
   if (fd < 0) {
      pthread_mutex_unlock(&c->lock);
      return 0;
   }
   uint64_t tok = ++c->next_token;
   lar_ahb_msg_t msg = {
      .op = LAR_AHB_OP_REGISTER,
      .flags = flags,
      .token_id = tok,
      .width = width,
      .height = height,
      .gen = 0,
   };
   uint8_t ack = 0;
   if (!lar_ahb_send_all(fd, &msg, sizeof(msg)) ||
       AHardwareBuffer_sendHandleToUnixSocket(ahb, fd) != 0 ||
       !lar_ahb_recv_all(fd, &ack, 1) || ack != 1) {
      lar_ahb_disconnect_locked(c);
      pthread_mutex_unlock(&c->lock);
      return 0;
   }
   pthread_mutex_unlock(&c->lock);
   return tok;
}

static inline void lar_ahb_unregister(lar_ahb_client_t *c, uint64_t token_id) {
   if (!token_id) return;
   pthread_mutex_lock(&c->lock);
   if (c->fd >= 0) {
      lar_ahb_msg_t msg = {
         .op = LAR_AHB_OP_UNREGISTER,
         .flags = 0,
         .token_id = token_id,
         .width = 0,
         .height = 0,
         .gen = 0,
      };
      uint8_t ack = 0;
      if (!lar_ahb_send_all(c->fd, &msg, sizeof(msg)) ||
          !lar_ahb_recv_all(c->fd, &ack, 1)) {
         lar_ahb_disconnect_locked(c);
      }
   }
   pthread_mutex_unlock(&c->lock);
}

static inline bool lar_ahb_set_fence(lar_ahb_client_t *c,
                                     uint64_t token_id,
                                     uint64_t gen,
                                     int fence_fd) {
   if (!token_id) return false;
   pthread_mutex_lock(&c->lock);
   int fd = c->fd;
   if (fd < 0) {
      pthread_mutex_unlock(&c->lock);
      return false;
   }
   lar_ahb_msg_t msg = {
      .op = LAR_AHB_OP_SET_FENCE,
      .flags = (fence_fd >= 0) ? 1u : 0u,
      .token_id = token_id,
      .width = 0,
      .height = 0,
      .gen = gen,
   };
   struct iovec iov = { .iov_base = &msg, .iov_len = sizeof(msg) };
   struct msghdr mh;
   memset(&mh, 0, sizeof(mh));
   mh.msg_iov = &iov;
   mh.msg_iovlen = 1;
   union {
      char buf[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
   } u;
   if (fence_fd >= 0) {
      memset(&u, 0, sizeof(u));
      mh.msg_control = u.buf;
      mh.msg_controllen = sizeof(u.buf);
      struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(cm), &fence_fd, sizeof(int));
   }
   ssize_t n;
   do {
      n = sendmsg(fd, &mh, MSG_NOSIGNAL);
   } while (n < 0 && errno == EINTR);
   bool ok = (n == (ssize_t)sizeof(msg));
   if (!ok) {
      lar_ahb_disconnect_locked(c);
   }
   pthread_mutex_unlock(&c->lock);
   return ok;
}

#endif /* __ANDROID__ */
#endif /* LAR_AHB_IPC_H */
""")

# Patch Venus vkr_image.h/.c and vkr_device_memory.h/.c for zero-copy Android AHardwareBuffer
# (2D AHB for WSI swapchain images + BLOB fallback for generic Vulkan buffers)
vkimg_h = os.path.join(root, "src/venus/vkr_image.h")
si_h = open(vkimg_h).read()
if "lar_width" not in si_h:
    si_h = si_h.replace(
        "struct vkr_image {\n   struct vkr_object base;\n};",
        "struct vkr_image {\n   struct vkr_object base;\n   uint32_t lar_width;\n   uint32_t lar_height;\n   VkFormat lar_format;\n   VkImageTiling lar_tiling;\n};",
        1,
    )
    open(vkimg_h, "w").write(si_h)

vkimg_c = os.path.join(root, "src/venus/vkr_image.c")
si_c = open(vkimg_c).read()
if "lar_width" not in si_c:
    si_c = si_c.replace(
        "   vkr_image_create_and_add(dispatch->data, args);",
        "   struct vkr_image *lar_img = vkr_image_create_and_add(dispatch->data, args);\n   if (lar_img && args->pCreateInfo) {\n      lar_img->lar_width = args->pCreateInfo->extent.width;\n      lar_img->lar_height = args->pCreateInfo->extent.height;\n      lar_img->lar_format = args->pCreateInfo->format;\n      lar_img->lar_tiling = args->pCreateInfo->tiling;\n   }",
        1,
    )
    open(vkimg_c, "w").write(si_c)

vkmem_h = os.path.join(root, "src/venus/vkr_device_memory.h")
sm_h = open(vkmem_h).read()
if "lar_ahb_token" not in sm_h:
    sm_h = sm_h.replace(
        "   struct AHardwareBuffer *ahb;",
        "   struct AHardwareBuffer *ahb;\n   uint64_t lar_ahb_token;",
        1,
    )
    open(vkmem_h, "w").write(sm_h)

vkmem_p = os.path.join(root, "src/venus/vkr_device_memory.c")
s5 = open(vkmem_p).read()
if "lar_ahb_ipc.h" not in s5:
    if '#include "vkr_image.h"' not in s5:
        s5 = s5.replace('#include "vkr_physical_device.h"', '#include "vkr_image.h"\n#include "vkr_physical_device.h"\n#include "lar_ahb_ipc.h"', 1)
    if "lar_ahb_token" not in s5:
        s5 = s5.replace("   uint32_t valid_fd_types;", "   uint32_t valid_fd_types;\n   uint64_t lar_ahb_token;", 1)
        s5 = s5.replace("   mem->ahb = blob_info.ahb.buffer;", "   mem->ahb = blob_info.ahb.buffer;\n   mem->lar_ahb_token = blob_info.lar_ahb_token;", 1)
        s5 = s5.replace(
            "   if (mem->ahb)\n      vkr_ahb_release(mem->ahb);",
            "   if (mem->ahb)\n      vkr_ahb_release(mem->ahb);\n#ifdef __ANDROID__\n   if (mem->lar_ahb_token) {\n      lar_ahb_unregister(&vkr_lar_ahb_client, mem->lar_ahb_token);\n      mem->lar_ahb_token = 0;\n   }\n#endif",
            1,
        )
    ahb_helper = """#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <dlfcn.h>

static lar_ahb_client_t vkr_lar_ahb_client = {
   .lock = PTHREAD_MUTEX_INITIALIZER,
   .fd = -1,
   .next_token = (2ULL << 40),
};

typedef struct {
   int version;
   int numFds;
   int numInts;
   int data[];
} vkr_android_native_handle_t;

typedef const vkr_android_native_handle_t *(*vkr_pfn_ahb_get_native_handle)(
   const AHardwareBuffer *);

static VkResult
vkr_fix_alloc_info_with_ahb_import(struct vkr_device *dev,
                                   VkMemoryAllocateInfo *alloc_info,
                                   struct vkr_blob_mem_info *local_info)
{
   static vkr_pfn_ahb_get_native_handle pfn_get_nh = NULL;
   static bool pfn_probed = false;
   if (!pfn_probed) {
      void *lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
      if (lib)
         pfn_get_nh = (vkr_pfn_ahb_get_native_handle)dlsym(
            lib, "AHardwareBuffer_getNativeHandle");
      pfn_probed = true;
   }
   if (!pfn_get_nh)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   if (alloc_info->allocationSize > UINT32_MAX)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   AHardwareBuffer *ahb = NULL;
   int raw_fd = -1;
   off_t dma_buf_size = -1;
   uint64_t reg_token = 0;

   /* Fast path: when dedicating memory to a 2D RGBA/BGRA WSI swapchain image whose linear
    * Vulkan rowPitch matches Android Gralloc's 2D AHardwareBuffer stride, allocate a 2D
    * R8G8B8A8 AHB and register its inode with wayland-bridge for zero-copy EGLImageKHR. */
   const VkMemoryDedicatedAllocateInfo *ded =
      vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
   if (ded && ded->image != VK_NULL_HANDLE) {
      struct vkr_image *img = vkr_image_from_handle(ded->image);
      if (img && img->lar_width >= 64 && img->lar_height >= 64 &&
          (img->lar_format == VK_FORMAT_R8G8B8A8_UNORM ||
           img->lar_format == VK_FORMAT_R8G8B8A8_SRGB ||
           img->lar_format == VK_FORMAT_B8G8R8A8_UNORM ||
           img->lar_format == VK_FORMAT_B8G8R8A8_SRGB)) {
         VkImageSubresource subres = {
            .aspectMask = (img->lar_tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
                             ? VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT
                             : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .arrayLayer = 0,
         };
         VkSubresourceLayout layout;
         memset(&layout, 0, sizeof(layout));
         dev->proc_table.GetImageSubresourceLayout(
            dev->base.handle.device, img->base.handle.image, &subres, &layout);

         const AHardwareBuffer_Desc desc2d = {
            .width = img->lar_width,
            .height = img->lar_height,
            .layers = 1,
            .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
            .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                     AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                     AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                     AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
         };
         AHardwareBuffer *ahb2d = NULL;
         if (AHardwareBuffer_allocate(&desc2d, &ahb2d) == 0 && ahb2d) {
            AHardwareBuffer_Desc actual;
            memset(&actual, 0, sizeof(actual));
            AHardwareBuffer_describe(ahb2d, &actual);
            const vkr_android_native_handle_t *nh2d = pfn_get_nh(ahb2d);
            int fd2d = (nh2d && nh2d->numFds > 0) ? nh2d->data[0] : -1;
            off_t sz2d = (fd2d >= 0) ? lseek(fd2d, 0, SEEK_END) : -1;
            if (fd2d >= 0 && sz2d >= (off_t)alloc_info->allocationSize &&
                (layout.rowPitch == 0 || (uint64_t)actual.stride * 4ULL == (uint64_t)layout.rowPitch)) {
               reg_token = lar_ahb_register(&vkr_lar_ahb_client, ahb2d,
                                            img->lar_width, img->lar_height, 1u);
               if (reg_token) {
                  ahb = ahb2d;
                  raw_fd = fd2d;
                  dma_buf_size = sz2d;
               } else {
                  AHardwareBuffer_release(ahb2d);
               }
            } else {
               AHardwareBuffer_release(ahb2d);
            }
         }
      }
   }

   if (!ahb) {
      const uint32_t req_size = align(alloc_info->allocationSize, getpagesize());
      const AHardwareBuffer_Desc desc = {
         .width = req_size,
         .height = 1,
         .layers = 1,
         .format = AHARDWAREBUFFER_FORMAT_BLOB,
         .usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                  AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                  AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER,
      };
      if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      const vkr_android_native_handle_t *nh = pfn_get_nh(ahb);
      raw_fd = (nh && nh->numFds > 0) ? nh->data[0] : -1;
      if (raw_fd < 0) {
         AHardwareBuffer_release(ahb);
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }

      dma_buf_size = lseek(raw_fd, 0, SEEK_END);
      if (dma_buf_size < 0 || (uint64_t)dma_buf_size < alloc_info->allocationSize) {
         AHardwareBuffer_release(ahb);
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
   }

   int export_fd = os_dupfd_cloexec(raw_fd);
   int vk_fd = os_dupfd_cloexec(raw_fd);
   AHardwareBuffer_release(ahb);
   if (export_fd < 0 || vk_fd < 0) {
      if (export_fd >= 0)
         close(export_fd);
      if (vk_fd >= 0)
         close(vk_fd);
      if (reg_token)
         lar_ahb_unregister(&vkr_lar_ahb_client, reg_token);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   const VkResult result = vkr_select_dma_buf_mem_type_index(dev, vk_fd, alloc_info);
   if (result != VK_SUCCESS) {
      close(vk_fd);
      close(export_fd);
      if (reg_token)
         lar_ahb_unregister(&vkr_lar_ahb_client, reg_token);
      return result;
   }

   alloc_info->allocationSize = (VkDeviceSize)dma_buf_size;
   local_info->udmabuf_fd = export_fd;
   local_info->lar_ahb_token = reg_token;
   local_info->fd = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = alloc_info->pNext,
      .fd = vk_fd,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   alloc_info->pNext = &local_info->fd;
   vkr_sanitize_forced_import_info(alloc_info);
   local_info->valid_fd_types = 1 << VIRGL_RESOURCE_FD_DMABUF;
   return VK_SUCCESS;
}
#endif /* __ANDROID__ */

static VkResult
vkr_fix_export_info("""
    if "vkr_fix_alloc_info_with_ahb_import" in s5:
        start_idx = s5.index("#ifdef __ANDROID__\n#include <android/hardware_buffer.h>")
        end_idx = s5.index("static VkResult\nvkr_fix_export_info(")
        s5 = s5[:start_idx] + ahb_helper + s5[end_idx + len("static VkResult\nvkr_fix_export_info("):]
    else:
        assert "static VkResult\nvkr_fix_export_info(" in s5
        s5 = s5.replace("static VkResult\nvkr_fix_export_info(", ahb_helper, 1)

    old_exp = """   /* TODO: support AHB export allocation */
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;"""
    new_exp = """#ifdef __ANDROID__
   if (physical_dev->EXT_external_memory_dma_buf)
      return vkr_fix_alloc_info_with_ahb_import(dev, alloc_info, local_info);
#endif
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;"""
    if old_exp in s5:
        s5 = s5.replace(old_exp, new_exp, 1)

    old_map = """   if (physical_dev->use_host_ptr_import)
      return vkr_fix_alloc_info_with_host_ptr_import(dev, alloc_info, local_info);"""
    new_map = """   if (physical_dev->use_host_ptr_import)
      return vkr_fix_alloc_info_with_host_ptr_import(dev, alloc_info, local_info);

#ifdef __ANDROID__
   if (!support_export && physical_dev->EXT_external_memory_dma_buf)
      return vkr_fix_alloc_info_with_ahb_import(dev, alloc_info, local_info);
#endif"""
    if old_map in s5 and "if (!support_export && physical_dev->EXT_external_memory_dma_buf)" not in s5:
        s5 = s5.replace(old_map, new_map, 1)
    open(vkmem_p, "w").write(s5)

# Optimize vrend_renderer.c hot readback/upload paths for ARM64 Android GPUs:
# 1) ARM64 NEON vld4q_u8/vst4q_u8 BGRA<->RGBA swizzle (16 pixels per iteration)
# 2) Direct in-place memfd readback + reusable scratch buffer (eliminates 10+ MB
#    calloc/mmap + zero-page-fault + munmap + memcpy churn on every single frame)
vrend_p = os.path.join(root, "src/vrend/vrend_renderer.c")
s6 = open(vrend_p).read()
if "lar_rb_scratch" not in s6:
    old_swiz = """static void vrend_swizzle_data_bgra(uint64_t size, void *data) {
   const size_t bpp = 4;
   const size_t num_pixels = size / bpp;
   for (size_t i = 0; i < num_pixels; ++i) {
      unsigned char *pixel = ((unsigned char*)data) + i * bpp;
      unsigned char first  = *pixel;
      *pixel = *(pixel + 2);
      *(pixel + 2) = first;
   }
}"""
    new_swiz = """#ifdef __aarch64__
#include <arm_neon.h>
#endif

static void vrend_swizzle_data_bgra(uint64_t size, void *data) {
   const size_t bpp = 4;
   const size_t num_pixels = size / bpp;
   uint8_t *p = (uint8_t *)data;
   size_t i = 0;
#ifdef __aarch64__
   for (; i + 16 <= num_pixels; i += 16, p += 64) {
      uint8x16x4_t v = vld4q_u8(p);
      uint8x16_t tmp = v.val[0];
      v.val[0] = v.val[2];
      v.val[2] = tmp;
      vst4q_u8(p, v);
   }
#endif
   for (; i < num_pixels; ++i, p += bpp) {
      uint8_t first = p[0];
      p[0] = p[2];
      p[2] = first;
   }
}

static char *lar_rb_scratch = NULL;
static size_t lar_rb_scratch_cap = 0;
static char *lar_get_rb_scratch(size_t need) {
   if (need > lar_rb_scratch_cap) {
      size_t next = (need + 65535u) & ~65535u;
      char *nb = (char *)realloc(lar_rb_scratch, next);
      if (!nb)
         return NULL;
      lar_rb_scratch = nb;
      lar_rb_scratch_cap = next;
   }
   return lar_rb_scratch;
}"""
    assert old_swiz in s6
    s6 = s6.replace(old_swiz, new_swiz, 1)

    old_rb_alloc = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format))
      need_temp = true;

   if (need_temp) {
      send_size = util_format_get_nblocks(res->base.format, info->box->width, info->box->height);
      send_size *= info->box->depth;
      send_size *= util_format_get_blocksize(res->base.format);

      /* glReadnPixels only supports a buffer size of GLsizei = uint32_t, anything larger
       * is bogous */
      if (send_size > UINT_MAX) {
         virgl_error("Readback size out of range %"PRIu64"\\n", send_size);
         return EINVAL;
      }

      data = calloc(1, send_size);
      if (!data) {
         virgl_error("Memory allocation failed for %"PRIu64"\\n", send_size);
         return ENOMEM;
      }
   } else {"""
    new_rb_alloc = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {
      int packed_stride = util_format_get_nblocksx(res->base.format, u_minify(res->base.width0, info->level));
      int eff_stride = row_stride ? row_stride : packed_stride;
      if (num_iovs > 1 || separate_invert || eff_stride != (int)info->box->width || info->box->depth > 1)
         need_temp = true;
   }

   if (need_temp) {
      send_size = util_format_get_nblocks(res->base.format, info->box->width, info->box->height);
      send_size *= info->box->depth;
      send_size *= util_format_get_blocksize(res->base.format);

      /* glReadnPixels only supports a buffer size of GLsizei = uint32_t, anything larger
       * is bogous */
      if (send_size > UINT_MAX) {
         virgl_error("Readback size out of range %"PRIu64"\\n", send_size);
         return EINVAL;
      }

      data = lar_get_rb_scratch((size_t)send_size);
      if (!data) {
         virgl_error("Memory allocation failed for %"PRIu64"\\n", send_size);
         return ENOMEM;
      }
   } else {"""
    assert old_rb_alloc in s6
    s6 = s6.replace(old_rb_alloc, new_rb_alloc, 1)

    old_rb_swiz = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {
      VREND_DEBUG(dbg_bgra, ctx, "manually swizzling rgba->bgra on readback since gles+bgra\\n");
      vrend_swizzle_data_bgra(send_size, data);
   }"""
    new_rb_swiz = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {
      uint64_t swiz_bytes = (uint64_t)util_format_get_nblocks(res->base.format, info->box->width, info->box->height) *
                            info->box->depth * util_format_get_blocksize(res->base.format);
      if (swiz_bytes > send_size)
         swiz_bytes = send_size;
      VREND_DEBUG(dbg_bgra, ctx, "manually swizzling rgba->bgra on readback since gles+bgra\\n");
      vrend_swizzle_data_bgra(swiz_bytes, data);
   }"""
    assert old_rb_swiz in s6
    s6 = s6.replace(old_rb_swiz, new_rb_swiz, 1)

    old_rb_free1 = """   if (!read_pixels) {
      if (need_temp)
         free(data);"""
    new_rb_free1 = """   if (!read_pixels) {"""
    assert old_rb_free1 in s6
    s6 = s6.replace(old_rb_free1, new_rb_free1, 1)

    old_rb_free2 = """   if (need_temp) {
      write_transfer_data(&res->base, iov, num_iovs, data,
                          info->stride, info->box, info->level, info->offset,
                          separate_invert);
      free(data);
   }"""
    new_rb_free2 = """   if (need_temp) {
      write_transfer_data(&res->base, iov, num_iovs, data,
                          info->stride, info->box, info->level, info->offset,
                          separate_invert);
   }"""
    assert old_rb_free2 in s6
    s6 = s6.replace(old_rb_free2, new_rb_free2, 1)

    # Cache the readback FBO across frames and avoid per-frame glGetError/glGetIntegerv sync stalls
    old_rp = """static bool do_readpixels(struct vrend_resource *res,
                          int idx, uint32_t level, uint32_t layer,
                          GLint x, GLint y,
                          GLsizei width, GLsizei height,
                          GLenum format, GLenum type,
                          GLsizei bufSize, void *data)
{
   GLuint fb_id;
   GLint old_draw_fbo, old_read_fbo;
   GLenum err;

   glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw_fbo);
   glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read_fbo);
   glGenFramebuffers(1, &fb_id);
   glBindFramebuffer(GL_FRAMEBUFFER, fb_id);

   vrend_fb_bind_texture(res, idx, level, layer);"""
    new_rp = """static GLuint lar_cached_read_fbo = 0;

static bool do_readpixels(struct vrend_resource *res,
                          int idx, uint32_t level, uint32_t layer,
                          GLint x, GLint y,
                          GLsizei width, GLsizei height,
                          GLenum format, GLenum type,
                          GLsizei bufSize, void *data)
{
   GLuint fb_id;
   GLint old_draw_fbo, old_read_fbo;
   GLenum err = GL_NO_ERROR;

   glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw_fbo);
   glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read_fbo);
   if (!lar_cached_read_fbo)
      glGenFramebuffers(1, &lar_cached_read_fbo);
   fb_id = lar_cached_read_fbo;
   glBindFramebuffer(GL_FRAMEBUFFER, fb_id);

   vrend_fb_bind_texture(res, idx, level, layer);"""
    assert old_rp in s6
    s6 = s6.replace(old_rp, new_rp, 1)

    old_rp_end = """   err = glGetError();
   glDeleteFramebuffers(1, &fb_id);
   glBindFramebuffer(GL_DRAW_FRAMEBUFFER, old_draw_fbo);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fbo);"""
    new_rp_end = """   (void)fb_id;
   glBindFramebuffer(GL_DRAW_FRAMEBUFFER, old_draw_fbo);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fbo);"""
    assert old_rp_end in s6
    s6 = s6.replace(old_rp_end, new_rp_end, 1)

    open(vrend_p, "w").write(s6)

# Patch vrend_renderer.h + vrend_renderer.c for TRUE ZERO-COPY AHardwareBuffer scanout:
# Back VIRGL_BIND_DISPLAY_TARGET / VIRGL_BIND_SCANOUT 2D RGBA/BGRA textures with an
# Android AHardwareBuffer (USAGE_GPU_SAMPLED_IMAGE | USAGE_GPU_FRAMEBUFFER, AFBC-ready!),
# register it once over LAR_AHB_SOCK, and bypass glReadPixels completely with an Android
# EGL_SYNC_NATIVE_FENCE_ANDROID + 32-byte LARZ/AHB1 header.
vrend_h = os.path.join(root, "src/vrend/vrend_renderer.h")
s6h = open(vrend_h).read()
if "lar_ahb_id" not in s6h:
    s6h = s6h.replace(
        "   bool gbm_direct_transfer;",
        "   bool gbm_direct_transfer;\n#ifdef __ANDROID__\n   void *lar_ahb;\n   uint64_t lar_ahb_id;\n   uint32_t lar_ahb_gen;\n#endif",
        1,
    )
    open(vrend_h, "w").write(s6h)

s6 = open(vrend_p).read()
if "vrend_resource_lar_ahb_init" not in s6:
    lar_vrend_helpers = """#ifdef __ANDROID__
#include <android/log.h>
#include "lar_ahb_ipc.h"
#ifndef EGL_NATIVE_BUFFER_ANDROID
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_IMAGE_PRESERVED_KHR
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#endif

static lar_ahb_client_t vrend_lar_ahb_client = {
   .lock = PTHREAD_MUTEX_INITIALIZER,
   .fd = -1,
   .next_token = (1ULL << 40),
};

typedef EGLClientBuffer (*lar_pfn_eglGetNativeClientBufferANDROID)(const AHardwareBuffer *);
typedef EGLint (*lar_pfn_eglDupNativeFenceFDANDROID)(EGLDisplay, EGLSyncKHR);

static lar_pfn_eglGetNativeClientBufferANDROID lar_eglGetNativeClientBufferANDROID = NULL;
static lar_pfn_eglDupNativeFenceFDANDROID lar_eglDupNativeFenceFDANDROID = NULL;
static bool lar_egl_procs_probed = false;

static void lar_probe_egl_procs(void) {
   if (lar_egl_procs_probed) return;
   lar_eglGetNativeClientBufferANDROID =
      (lar_pfn_eglGetNativeClientBufferANDROID)eglGetProcAddress("eglGetNativeClientBufferANDROID");
   lar_eglDupNativeFenceFDANDROID =
      (lar_pfn_eglDupNativeFenceFDANDROID)eglGetProcAddress("eglDupNativeFenceFDANDROID");
   lar_egl_procs_probed = true;
}

static bool lar_format_is_scanout_rgba8(enum virgl_formats fmt, bool *out_opaque) {
   switch (fmt) {
   case VIRGL_FORMAT_B8G8R8A8_UNORM:
   case VIRGL_FORMAT_B8G8R8A8_SRGB:
   case VIRGL_FORMAT_R8G8B8A8_UNORM:
   case VIRGL_FORMAT_R8G8B8A8_SRGB:
      if (out_opaque) *out_opaque = false;
      return true;
   case VIRGL_FORMAT_B8G8R8X8_UNORM:
   case VIRGL_FORMAT_B8G8R8X8_SRGB:
   case VIRGL_FORMAT_R8G8B8X8_UNORM:
   case VIRGL_FORMAT_R8G8B8X8_SRGB:
      if (out_opaque) *out_opaque = true;
      return true;
   default:
      return false;
   }
}

static void vrend_resource_lar_ahb_init(struct vrend_resource *gr, enum virgl_formats format) {
   if (!vrend_state.use_gles || !has_feature(feat_egl_image))
      return;
   if (gr->base.target != PIPE_TEXTURE_2D || gr->base.last_level != 0 ||
       gr->base.nr_samples > 1 || gr->base.depth0 != 1 || gr->base.array_size != 1)
      return;
   if (gr->base.width0 < 64 || gr->base.height0 < 64)
      return;
   if (!(gr->base.bind & (VIRGL_BIND_DISPLAY_TARGET | VIRGL_BIND_SCANOUT)))
      return;
   if (!lar_format_is_scanout_rgba8(format, NULL))
      return;

   lar_probe_egl_procs();
   if (!lar_eglGetNativeClientBufferANDROID)
      return;
   EGLDisplay dpy = eglGetCurrentDisplay();
   if (dpy == EGL_NO_DISPLAY)
      return;

   AHardwareBuffer_Desc desc = {
      .width = gr->base.width0,
      .height = gr->base.height0,
      .layers = 1,
      .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
      .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER,
   };
   AHardwareBuffer *ahb = NULL;
   if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb)
      return;

   EGLClientBuffer cb = lar_eglGetNativeClientBufferANDROID(ahb);
   if (!cb) {
      AHardwareBuffer_release(ahb);
      return;
   }
   const EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
   EGLImageKHR img = eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, attrs);
   if (img == EGL_NO_IMAGE_KHR) {
      AHardwareBuffer_release(ahb);
      return;
   }

   uint64_t tok = lar_ahb_register(&vrend_lar_ahb_client, ahb, gr->base.width0, gr->base.height0, 0u);
   if (!tok) {
      eglDestroyImageKHR(dpy, img);
      AHardwareBuffer_release(ahb);
      return;
   }

   gr->lar_ahb = ahb;
   gr->lar_ahb_id = tok;
   gr->lar_ahb_gen = 0;
   gr->egl_image = img;
   gr->storage_bits |= VREND_STORAGE_EGL_IMAGE;
   __android_log_print(ANDROID_LOG_INFO, "VirglZC",
                       "AHB init tok=%llu %ux%u fmt=%u bind=0x%x y0top=%d",
                       (unsigned long long)tok, gr->base.width0, gr->base.height0,
                       (unsigned)format, (unsigned)gr->base.bind, (int)gr->y_0_top);
}

static void vrend_resource_lar_ahb_destroy(struct vrend_resource *res) {
   if (!res->lar_ahb) return;
   if (res->egl_image) {
      EGLDisplay dpy = eglGetCurrentDisplay();
      if (dpy != EGL_NO_DISPLAY)
         eglDestroyImageKHR(dpy, (EGLImageKHR)res->egl_image);
      res->egl_image = NULL;
   }
   if (res->lar_ahb_id) {
      lar_ahb_unregister(&vrend_lar_ahb_client, res->lar_ahb_id);
      res->lar_ahb_id = 0;
   }
   AHardwareBuffer_release((AHardwareBuffer *)res->lar_ahb);
   res->lar_ahb = NULL;
}

static bool vrend_lar_ahb_zero_copy_transfer(struct vrend_resource *res,
                                             const struct iovec *iov,
                                             int num_iovs,
                                             const struct vrend_transfer_info *info) {
   if (!res->lar_ahb || !res->lar_ahb_id || !iov || num_iovs < 1 || !info || !info->box)
      return false;
   if (info->level != 0 || info->box->x != 0)
      return false;
   bool is_full_rect = (info->box->y == 0 &&
                        info->box->width == (int)res->base.width0 &&
                        info->box->height == (int)res->base.height0);
   bool is_tiny_token_rect = (info->box->y == 0 &&
                              info->box->width == 8 &&
                              info->box->height == 1);
   if (!is_full_rect && !is_tiny_token_rect)
      return false;
   if (info->offset + sizeof(lar_ahb_shm_magic_t) > iov[0].iov_len)
      return false;

   EGLDisplay dpy = eglGetCurrentDisplay();
   int fence_fd = -1;
   if (dpy != EGL_NO_DISPLAY && lar_eglDupNativeFenceFDANDROID) {
      EGLSyncKHR sync = eglCreateSyncKHR(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
      if (sync != EGL_NO_SYNC_KHR) {
         glFlush();
         fence_fd = lar_eglDupNativeFenceFDANDROID(dpy, sync);
         eglDestroySyncKHR(dpy, sync);
      }
   }
   if (fence_fd < 0) {
      glFinish();
   }

   uint32_t gen = ++res->lar_ahb_gen;
   bool sent = lar_ahb_set_fence(&vrend_lar_ahb_client, res->lar_ahb_id, (uint64_t)gen, fence_fd);
   if (fence_fd >= 0)
      close(fence_fd);
   if (!sent) {
      /* Sideband socket disconnected; fall back safely to real glReadPixels. */
      return false;
   }

   bool opaque = false;
   lar_format_is_scanout_rgba8(res->base.format, &opaque);
   lar_ahb_shm_magic_t hdr = {
      .magic0 = LAR_AHB_SHM_MAGIC0,
      .magic1 = LAR_AHB_SHM_MAGIC1,
      .token_id = res->lar_ahb_id,
      .width = res->base.width0,
      .height = res->base.height0,
      .generation = gen,
      .flags = (res->y_0_top ? 1u : 0u) | (opaque ? 2u : 0u),
   };
   memcpy((uint8_t *)iov[0].iov_base + info->offset, &hdr, sizeof(hdr));
   return true;
}
#endif /* __ANDROID__ */

static int vrend_resource_alloc_texture("""
    assert "static int vrend_resource_alloc_texture(" in s6
    s6 = s6.replace("static int vrend_resource_alloc_texture(", lar_vrend_helpers, 1)

    old_alloc_hook = """      vrend_resource_d3d_init(gr, format);
      vrend_resource_gbm_init(gr, format);"""
    new_alloc_hook = """      vrend_resource_d3d_init(gr, format);
      vrend_resource_gbm_init(gr, format);
#ifdef __ANDROID__
      if (!gr->egl_image)
         vrend_resource_lar_ahb_init(gr, format);
#endif"""
    assert old_alloc_hook in s6
    s6 = s6.replace(old_alloc_hook, new_alloc_hook, 1)

    old_destroy_hook = """#ifdef WIN32
   if (res->d3d_tex2d)
      res->d3d_tex2d->lpVtbl->Release(res->d3d_tex2d);
#endif"""
    new_destroy_hook = """#ifdef WIN32
   if (res->d3d_tex2d)
      res->d3d_tex2d->lpVtbl->Release(res->d3d_tex2d);
#endif
#ifdef __ANDROID__
   vrend_resource_lar_ahb_destroy(res);
#endif"""
    assert old_destroy_hook in s6
    s6 = s6.replace(old_destroy_hook, new_destroy_hook, 1)

    old_send_hook = """      if (can_readpixels)
         ret = vrend_transfer_send_readpixels(ctx, res, iov, num_iovs, info);"""
    new_send_hook = """#ifdef __ANDROID__
      if (vrend_lar_ahb_zero_copy_transfer(res, iov, num_iovs, info))
         return 0;
#endif
      if (can_readpixels)
         ret = vrend_transfer_send_readpixels(ctx, res, iov, num_iovs, info);"""
    assert old_send_hook in s6
    s6 = s6.replace(old_send_hook, new_send_hook, 1)

    open(vrend_p, "w").write(s6)
PY

cat > "${PREFIX}/lib/pkgconfig/egl.pc" << 'EOF'
Name: egl
Description: Android NDK EGL
Version: 1.5
Libs: -lEGL
Cflags:
EOF

cat > "${PREFIX}/lib/pkgconfig/glesv2.pc" << 'EOF'
Name: glesv2
Description: Android NDK GLESv3
Version: 3.2
Libs: -lGLESv3
Cflags:
EOF

cat > "${BUILD_ROOT}/android-arm64.ini" << EOF
[binaries]
c = '${CLANG}'
cpp = '${CLANGXX}'
ar = '${BIN}/llvm-ar'
strip = '${BIN}/llvm-strip'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-O3', '-fPIC']
c_link_args = ['-Wl,-z,max-page-size=16384', '-landroid']

[properties]
pkg_config_libdir = '${PREFIX}/lib/pkgconfig'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

if [[ ! -f "${PREFIX}/lib/libepoxy.a" ]]; then
  rm -rf "${BUILD_ROOT}/build-epoxy"
  PKG_CONFIG_LIBDIR="${PREFIX}/lib/pkgconfig" meson setup "${BUILD_ROOT}/build-epoxy" "${BUILD_ROOT}/libepoxy" \
    --cross-file "${BUILD_ROOT}/android-arm64.ini" \
    --prefix="${PREFIX}" \
    --default-library=static \
    -Dglx=no -Dx11=false -Degl=yes -Dtests=false -Ddocs=false
  ninja -C "${BUILD_ROOT}/build-epoxy" install
fi

if [[ ! -f "${BUILD_ROOT}/build-virgl/vtest/virgl_test_server" ]]; then
  rm -rf "${BUILD_ROOT}/build-virgl"
  PKG_CONFIG_LIBDIR="${PREFIX}/lib/pkgconfig" meson setup "${BUILD_ROOT}/build-virgl" "${BUILD_ROOT}/virglrenderer" \
    --cross-file "${BUILD_ROOT}/android-arm64.ini" \
    --prefix="${PREFIX}" \
    --default-library=static \
    -Dplatforms=egl -Dvrend=true -Dvenus=true -Dvulkan-dload=true \
    -Drender-server-mode=thread -Drender-server-worker=thread \
    -Dtests=false -Dfuzzer=false -Dcheck-gl-errors=false
fi
ninja -C "${BUILD_ROOT}/build-virgl" vtest/virgl_test_server

"${BIN}/llvm-strip" -s "${BUILD_ROOT}/build-virgl/vtest/virgl_test_server" -o "${OUT}"
chmod 755 "${OUT}"
echo "[build-virgl] Built ${OUT} ($(stat -c%s "${OUT}") bytes)"
