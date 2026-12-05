#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include "cuda_dl.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <cuda.h>
#include <cudaGL.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef EGL_CUDA_DEVICE_NV
#define EGL_CUDA_DEVICE_NV 0x323A
#endif
#ifndef EGL_NO_CONFIG_KHR
#define EGL_NO_CONFIG_KHR ((EGLConfig)0)
#endif
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#define MAX_CACHED 16

#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif

// GL entry points, loaded with eglGetProcAddress (no libOpenGL link needed).
typedef void (*PFN_glGenTextures)(GLsizei, GLuint *);
typedef void (*PFN_glDeleteTextures)(GLsizei, const GLuint *);
typedef void (*PFN_glBindTexture)(GLenum, GLuint);
typedef void (*PFN_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (*PFN_glTexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
typedef void (*PFN_glGenFramebuffers)(GLsizei, GLuint *);
typedef void (*PFN_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void (*PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void (*PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*PFN_glCheckFramebufferStatus)(GLenum);
typedef void (*PFN_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint,
                                      GLbitfield, GLenum);
typedef void (*PFN_glFinish)(void);
typedef GLenum (*PFN_glGetError)(void);
typedef void (*PFN_glEGLImageTargetTexture2DOES)(GLenum, void *);

typedef struct {
    int fd;
    EGLImageKHR image;
    GLuint tex; // view on the DMA-BUF
} src_buf;

typedef struct {
    GLuint tex; // GL-allocated, RGBA8
    CUgraphicsResource res;
    CUarray array; // set while mapped
    int mapped;
    int locks; // readers holding this slot
} slot;

struct gpu_ctx {
    int verbose;
    EGLDisplay dpy;
    EGLContext glctx;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_modifiers;
    PFN_glGenTextures gen_textures;
    PFN_glDeleteTextures delete_textures;
    PFN_glBindTexture bind_texture;
    PFN_glTexParameteri tex_parameteri;
    PFN_glTexStorage2D tex_storage_2d;
    PFN_glGenFramebuffers gen_framebuffers;
    PFN_glDeleteFramebuffers delete_framebuffers;
    PFN_glBindFramebuffer bind_framebuffer;
    PFN_glFramebufferTexture2D framebuffer_texture_2d;
    PFN_glCheckFramebufferStatus check_framebuffer_status;
    PFN_glBlitFramebuffer blit_framebuffer;
    GLuint read_fbo, draw_fbo;
    PFN_glFinish finish;
    PFN_glGetError get_error;
    PFN_glEGLImageTargetTexture2DOES image_target_texture;

    CUdevice dev;
    CUcontext cu;

    src_buf cache[MAX_CACHED];
    int n_cached;

    // Slot state below is shared with reader threads, guarded by mu.
    pthread_mutex_t mu;
    slot slots[GPU_SLOTS];
    int native;              // slots follow the input size (no scaling)
    uint32_t slot_w, slot_h; // 0 = slots not created
    int latest;              // -1 = no frame yet
    uint64_t seq;
    int imported_once;
};

static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (!err || !len) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
}

static const char *cu_name(CUresult r) {
    const char *s = NULL;
    cuGetErrorName(r, &s);
    return s ? s : "?";
}

static int has_ext(const char *list, const char *ext) {
    if (!list) return 0;
    size_t n = strlen(ext);
    for (const char *p = list; (p = strstr(p, ext)); p += n)
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0)) return 1;
    return 0;
}

static int create_slots(gpu_ctx *g, uint32_t w, uint32_t h, char *err, size_t errlen);

#define CU_TRY(call)                                                              \
    do {                                                                          \
        CUresult r_ = (call);                                                     \
        if (r_ != CUDA_SUCCESS) {                                                 \
            seterr(err, errlen, "%s failed: %s", #call, cu_name(r_));             \
            goto fail;                                                            \
        }                                                                         \
    } while (0)

#define LOAD(field, type, name)                                                   \
    do {                                                                          \
        g->field = (type)eglGetProcAddress(name);                                 \
        if (!g->field) {                                                          \
            seterr(err, errlen, "%s not found", name);                            \
            goto fail;                                                            \
        }                                                                         \
    } while (0)

gpu_ctx *gpu_open(int verbose, uint32_t width, uint32_t height, char *err, size_t errlen) {
    if ((!width) != (!height) || width > 8192 || height > 8192) {
        seterr(err, errlen, "bad output size %ux%u", width, height);
        return NULL;
    }
    char why[200];
    if (ld_cuda_load(why, sizeof why)) {
        seterr(err, errlen, "no NVIDIA driver (libcuda.so.1: %s)", why);
        return NULL;
    }
    gpu_ctx *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->verbose = verbose;
    g->native = !width;
    g->latest = -1;
    pthread_mutex_init(&g->mu, NULL);

    CU_TRY(cuInit(0));
    CU_TRY(cuDeviceGet(&g->dev, 0));
    CU_TRY(cuDevicePrimaryCtxRetain(&g->cu, g->dev));
    CU_TRY(cuCtxSetCurrent(g->cu));

    if (!has_ext(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS), "EGL_EXT_platform_device")) {
        seterr(err, errlen, "EGL_EXT_platform_device missing");
        goto fail;
    }
    PFNEGLQUERYDEVICESEXTPROC query_devices =
        (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICEATTRIBEXTPROC query_attrib =
        (PFNEGLQUERYDEVICEATTRIBEXTPROC)eglGetProcAddress("eglQueryDeviceAttribEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_string =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!query_devices || !query_attrib || !query_string || !get_platform_display) {
        seterr(err, errlen, "EGL device functions missing");
        goto fail;
    }

    // The EGL device that is CUDA device 0 (EGL_NV_device_cuda).
    EGLDeviceEXT devs[16];
    EGLint n = 0;
    if (!query_devices(16, devs, &n)) n = 0;
    EGLDeviceEXT chosen = NULL;
    for (EGLint i = 0; i < n && !chosen; i++) {
        EGLAttrib cuda_dev = -1;
        if (has_ext(query_string(devs[i], EGL_EXTENSIONS), "EGL_NV_device_cuda") &&
            query_attrib(devs[i], EGL_CUDA_DEVICE_NV, &cuda_dev) && cuda_dev == (EGLAttrib)g->dev)
            chosen = devs[i];
    }
    if (!chosen) {
        seterr(err, errlen, "no EGL device matches CUDA device 0");
        goto fail;
    }

    g->dpy = get_platform_display(EGL_PLATFORM_DEVICE_EXT, chosen, NULL);
    EGLint major, minor;
    if (g->dpy == EGL_NO_DISPLAY || !eglInitialize(g->dpy, &major, &minor)) {
        seterr(err, errlen, "eglInitialize on the device display failed: 0x%x", eglGetError());
        goto fail;
    }
    const char *ext = eglQueryString(g->dpy, EGL_EXTENSIONS);
    static const char *needed[] = {"EGL_EXT_image_dma_buf_import_modifiers",
                                   "EGL_KHR_surfaceless_context", "EGL_KHR_no_config_context"};
    for (size_t i = 0; i < sizeof needed / sizeof *needed; i++) {
        if (!has_ext(ext, needed[i])) {
            seterr(err, errlen, "%s missing on the device display", needed[i]);
            goto fail;
        }
    }
    LOAD(create_image, PFNEGLCREATEIMAGEKHRPROC, "eglCreateImageKHR");
    LOAD(destroy_image, PFNEGLDESTROYIMAGEKHRPROC, "eglDestroyImageKHR");
    LOAD(query_modifiers, PFNEGLQUERYDMABUFMODIFIERSEXTPROC, "eglQueryDmaBufModifiersEXT");

    // Surfaceless desktop-GL context, current on this (the capture) thread.
    if (!eglBindAPI(EGL_OPENGL_API)) {
        seterr(err, errlen, "eglBindAPI(EGL_OPENGL_API) failed: 0x%x", eglGetError());
        goto fail;
    }
    g->glctx = eglCreateContext(g->dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, NULL);
    if (g->glctx == EGL_NO_CONTEXT ||
        !eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->glctx)) {
        seterr(err, errlen, "GL context creation failed: 0x%x", eglGetError());
        goto fail;
    }
    LOAD(gen_textures, PFN_glGenTextures, "glGenTextures");
    LOAD(delete_textures, PFN_glDeleteTextures, "glDeleteTextures");
    LOAD(bind_texture, PFN_glBindTexture, "glBindTexture");
    LOAD(tex_parameteri, PFN_glTexParameteri, "glTexParameteri");
    LOAD(tex_storage_2d, PFN_glTexStorage2D, "glTexStorage2D");
    LOAD(gen_framebuffers, PFN_glGenFramebuffers, "glGenFramebuffers");
    LOAD(delete_framebuffers, PFN_glDeleteFramebuffers, "glDeleteFramebuffers");
    LOAD(bind_framebuffer, PFN_glBindFramebuffer, "glBindFramebuffer");
    LOAD(framebuffer_texture_2d, PFN_glFramebufferTexture2D, "glFramebufferTexture2D");
    LOAD(check_framebuffer_status, PFN_glCheckFramebufferStatus, "glCheckFramebufferStatus");
    LOAD(blit_framebuffer, PFN_glBlitFramebuffer, "glBlitFramebuffer");
    LOAD(finish, PFN_glFinish, "glFinish");
    LOAD(get_error, PFN_glGetError, "glGetError");
    LOAD(image_target_texture, PFN_glEGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES");

    g->gen_framebuffers(1, &g->read_fbo);
    g->gen_framebuffers(1, &g->draw_fbo);
    if (!g->native) {
        pthread_mutex_lock(&g->mu);
        int rc = create_slots(g, width, height, err, errlen);
        pthread_mutex_unlock(&g->mu);
        if (rc) goto fail;
    }

    if (verbose) {
        char name[128] = "?";
        cuDeviceGetName(name, sizeof name, g->dev);
        fprintf(stderr, "gpu: %s, EGL %d.%d device display, surfaceless GL context\n", name, major,
                minor);
    }
    return g;

fail:
    gpu_close(g);
    return NULL;
}

int gpu_modifiers(gpu_ctx *g, uint32_t fourcc, uint64_t *out, int max) {
    EGLint n = 0;
    if (!g->query_modifiers(g->dpy, (EGLint)fourcc, 0, NULL, NULL, &n)) return -1;
    if (n > 64) n = 64;
    EGLuint64KHR mods[64];
    EGLBoolean external[64];
    if (!g->query_modifiers(g->dpy, (EGLint)fourcc, n, mods, external, &n)) return -1;
    int count = 0;
    for (EGLint i = 0; i < n && count < max; i++)
        if (!external[i]) out[count++] = mods[i]; // external-only can't be a GL_TEXTURE_2D
    return count;
}

// GL + CUDA teardown of the slots. Caller holds mu, GL current, no locks.
static void destroy_slots(gpu_ctx *g) {
    for (int i = 0; i < GPU_SLOTS; i++) {
        slot *s = &g->slots[i];
        if (s->mapped) cuGraphicsUnmapResources(1, &s->res, 0);
        if (s->res) cuGraphicsUnregisterResource(s->res);
        if (s->tex) g->delete_textures(1, &s->tex);
        memset(s, 0, sizeof *s);
    }
    g->slot_w = g->slot_h = 0;
    g->latest = -1;
}

// Caller holds mu, GL current.
static int create_slots(gpu_ctx *g, uint32_t w, uint32_t h, char *err, size_t errlen) {
    for (int i = 0; i < GPU_SLOTS; i++) {
        slot *s = &g->slots[i];
        g->gen_textures(1, &s->tex);
        g->bind_texture(GL_TEXTURE_2D, s->tex);
        g->tex_storage_2d(GL_TEXTURE_2D, 1, GL_RGBA8, (GLsizei)w, (GLsizei)h);
        GLenum e = g->get_error();
        g->bind_texture(GL_TEXTURE_2D, 0);
        if (e != GL_NO_ERROR) {
            seterr(err, errlen, "glTexStorage2D(RGBA8 %ux%u) failed: 0x%x", w, h, e);
            goto fail;
        }
        CU_TRY(cuGraphicsGLRegisterImage(&s->res, s->tex, GL_TEXTURE_2D,
                                         CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY));
    }
    g->slot_w = w;
    g->slot_h = h;
    if (g->verbose) fprintf(stderr, "gpu: %d slots of %ux%u RGBA8, registered with CUDA\n", GPU_SLOTS, w, h);
    return 0;
fail:
    destroy_slots(g);
    return -1;
}

static src_buf *get_src(gpu_ctx *g, const gpu_dmabuf *in, char *err, size_t errlen) {
    for (int i = 0; i < g->n_cached; i++)
        if (g->cache[i].fd == in->fd[0]) return &g->cache[i];
    if (g->n_cached == MAX_CACHED) {
        seterr(err, errlen, "more than %d distinct DMA-BUF fds", MAX_CACHED);
        return NULL;
    }
    static const EGLint fd_k[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                                  EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
    static const EGLint off_k[] = {EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                                   EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
    static const EGLint pitch_k[] = {EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                     EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
    static const EGLint lo_k[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                                  EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
    static const EGLint hi_k[] = {EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                                  EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
    EGLint a[64];
    int k = 0;
    a[k++] = EGL_WIDTH;                a[k++] = (EGLint)in->width;
    a[k++] = EGL_HEIGHT;               a[k++] = (EGLint)in->height;
    a[k++] = EGL_LINUX_DRM_FOURCC_EXT; a[k++] = (EGLint)in->fourcc;
    for (int p = 0; p < in->n_planes && p < GPU_MAX_PLANES; p++) {
        a[k++] = fd_k[p];    a[k++] = in->fd[p];
        a[k++] = off_k[p];   a[k++] = (EGLint)in->offset[p];
        a[k++] = pitch_k[p]; a[k++] = (EGLint)in->stride[p];
        if (in->modifier != DRM_FORMAT_MOD_INVALID) {
            a[k++] = lo_k[p]; a[k++] = (EGLint)(in->modifier & 0xffffffff);
            a[k++] = hi_k[p]; a[k++] = (EGLint)(in->modifier >> 32);
        }
    }
    a[k++] = EGL_NONE;

    EGLImageKHR image = g->create_image(g->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
    if (!image) {
        seterr(err, errlen, "eglCreateImageKHR(fd %d) failed: 0x%x", in->fd[0], eglGetError());
        return NULL;
    }
    GLuint tex = 0;
    g->gen_textures(1, &tex);
    g->bind_texture(GL_TEXTURE_2D, tex);
    g->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    g->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g->image_target_texture(GL_TEXTURE_2D, image);
    GLenum e = g->get_error();
    g->bind_texture(GL_TEXTURE_2D, 0);
    if (e != GL_NO_ERROR) {
        g->delete_textures(1, &tex);
        g->destroy_image(g->dpy, image);
        seterr(err, errlen, "glEGLImageTargetTexture2DOES failed: 0x%x", e);
        return NULL;
    }
    if (g->verbose) fprintf(stderr, "gpu: imported DMA-BUF fd %d as texture %u\n", in->fd[0], tex);
    src_buf *c = &g->cache[g->n_cached++];
    c->fd = in->fd[0];
    c->image = image;
    c->tex = tex;
    return c;
}

int gpu_import(gpu_ctx *g, const gpu_dmabuf *in, gpu_frame *out, char *err, size_t errlen) {
    CU_TRY(cuCtxSetCurrent(g->cu));
    if (eglGetCurrentContext() != g->glctx &&
        !eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->glctx)) {
        seterr(err, errlen, "eglMakeCurrent failed: 0x%x", eglGetError());
        return GPU_ERR;
    }
    src_buf *src = get_src(g, in, err, errlen);
    if (!src) return GPU_ERR;

    // Pick a slot that is neither the latest frame nor held by a reader.
    pthread_mutex_lock(&g->mu);
    // NV12 (4:2:0) needs an even size: an odd screen size loses its last row or column.
    uint32_t want_w = in->width & ~1u, want_h = in->height & ~1u;
    if (g->native && (g->slot_w != want_w || g->slot_h != want_h)) {
        for (int i = 0; i < GPU_SLOTS; i++) {
            if (g->slots[i].locks) {
                pthread_mutex_unlock(&g->mu);
                return GPU_BUSY; // size changed while a reader holds a slot
            }
        }
        destroy_slots(g);
        if (create_slots(g, want_w, want_h, err, errlen)) {
            pthread_mutex_unlock(&g->mu);
            return GPU_ERR;
        }
    }
    int w = -1;
    for (int i = 0; i < GPU_SLOTS && w < 0; i++)
        if (i != g->latest && g->slots[i].locks == 0) w = i;
    pthread_mutex_unlock(&g->mu);
    if (w < 0) return GPU_BUSY;
    // Readers only lock the latest slot, so slot w stays ours until we publish it.
    slot *s = &g->slots[w];

    // GL may not touch the texture while CUDA has it mapped.
    if (s->mapped) {
        CU_TRY(cuGraphicsUnmapResources(1, &s->res, 0));
        s->mapped = 0;
        s->array = NULL;
    }
    // The one GPU pass: blit (bilinear scale) DMA-BUF texture -> slot texture. The blit
    // converts by channel, so the slot holds R, G, B, 1 bytes (GL_RGBA8), not GNOME's BGRx.
    g->bind_framebuffer(GL_READ_FRAMEBUFFER, g->read_fbo);
    g->framebuffer_texture_2d(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src->tex, 0);
    g->bind_framebuffer(GL_DRAW_FRAMEBUFFER, g->draw_fbo);
    g->framebuffer_texture_2d(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
    GLenum rs = g->check_framebuffer_status(GL_READ_FRAMEBUFFER);
    GLenum ds = g->check_framebuffer_status(GL_DRAW_FRAMEBUFFER);
    if (rs != GL_FRAMEBUFFER_COMPLETE || ds != GL_FRAMEBUFFER_COMPLETE) {
        seterr(err, errlen, "framebuffer incomplete: read 0x%x, draw 0x%x", rs, ds);
        return GPU_ERR;
    }
    int same = g->slot_w == in->width && g->slot_h == in->height;
    g->blit_framebuffer(0, 0, (GLint)in->width, (GLint)in->height, 0, 0, (GLint)g->slot_w,
                        (GLint)g->slot_h, GL_COLOR_BUFFER_BIT, same ? GL_NEAREST : GL_LINEAR);
    // Detach so GL holds no reference to the slot while CUDA maps it.
    g->framebuffer_texture_2d(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    g->framebuffer_texture_2d(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    g->bind_framebuffer(GL_READ_FRAMEBUFFER, 0);
    g->bind_framebuffer(GL_DRAW_FRAMEBUFFER, 0);
    GLenum e = g->get_error();
    if (e != GL_NO_ERROR) {
        seterr(err, errlen, "glBlitFramebuffer %ux%u -> %ux%u failed: 0x%x", in->width,
               in->height, g->slot_w, g->slot_h, e);
        return GPU_ERR;
    }
    // Wait for the copy so the DMA-BUF can go back to GNOME right after we return.
    g->finish();

    CU_TRY(cuGraphicsMapResources(1, &s->res, 0));
    s->mapped = 1;
    CU_TRY(cuGraphicsSubResourceGetMappedArray(&s->array, s->res, 0, 0));

    pthread_mutex_lock(&g->mu);
    g->latest = w;
    g->seq++;
    out->slot = w;
    out->array = s->array;
    out->width = g->slot_w;
    out->height = g->slot_h;
    out->seq = g->seq;
    pthread_mutex_unlock(&g->mu);

    if (g->verbose && !g->imported_once) {
        CUDA_ARRAY_DESCRIPTOR d;
        if (cuArrayGetDescriptor(&d, s->array) == CUDA_SUCCESS)
            fprintf(stderr, "gpu: first frame in slot %d: CUarray %zux%zu, %u channels, format 0x%x\n",
                    w, d.Width, d.Height, d.NumChannels, (unsigned)d.Format);
    }
    g->imported_once = 1;
    return GPU_OK;
fail:
    return GPU_ERR;
}

void gpu_forget(gpu_ctx *g, int fd) {
    for (int i = 0; i < g->n_cached; i++) {
        if (g->cache[i].fd != fd) continue;
        if (eglGetCurrentContext() != g->glctx)
            eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->glctx);
        g->delete_textures(1, &g->cache[i].tex);
        g->destroy_image(g->dpy, g->cache[i].image);
        g->cache[i] = g->cache[--g->n_cached];
        return;
    }
}

int gpu_lock_latest(gpu_ctx *g, gpu_frame *out) {
    pthread_mutex_lock(&g->mu);
    int i = g->latest;
    if (i < 0) {
        pthread_mutex_unlock(&g->mu);
        return GPU_BUSY;
    }
    g->slots[i].locks++;
    out->slot = i;
    out->array = g->slots[i].array;
    out->width = g->slot_w;
    out->height = g->slot_h;
    out->seq = g->seq;
    pthread_mutex_unlock(&g->mu);
    return GPU_OK;
}

void gpu_unlock(gpu_ctx *g, int slot_index) {
    if (slot_index < 0 || slot_index >= GPU_SLOTS) return;
    pthread_mutex_lock(&g->mu);
    if (g->slots[slot_index].locks > 0) g->slots[slot_index].locks--;
    pthread_mutex_unlock(&g->mu);
}

int gpu_download(gpu_ctx *g, int slot_index, void *dst, size_t pitch, char *err, size_t errlen) {
    if (slot_index < 0 || slot_index >= GPU_SLOTS) {
        seterr(err, errlen, "bad slot %d", slot_index);
        return GPU_ERR;
    }
    pthread_mutex_lock(&g->mu);
    slot s = g->slots[slot_index];
    uint32_t w = g->slot_w, h = g->slot_h;
    pthread_mutex_unlock(&g->mu);
    if (!s.locks || !s.array) {
        seterr(err, errlen, "slot %d is not locked", slot_index);
        return GPU_ERR;
    }
    CU_TRY(cuCtxSetCurrent(g->cu));
    CUDA_MEMCPY2D m = {0};
    m.srcMemoryType = CU_MEMORYTYPE_ARRAY;
    m.srcArray = s.array;
    m.dstMemoryType = CU_MEMORYTYPE_HOST;
    m.dstHost = dst;
    m.dstPitch = pitch;
    m.WidthInBytes = (size_t)w * 4;
    m.Height = h;
    CU_TRY(cuMemcpy2D(&m));
    return GPU_OK;
fail:
    return GPU_ERR;
}

void gpu_release_thread(gpu_ctx *g) {
    if (g && g->dpy) eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

void gpu_close(gpu_ctx *g) {
    if (!g) return;
    if (g->cu) cuCtxSetCurrent(g->cu);
    if (g->glctx) {
        eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->glctx);
        pthread_mutex_lock(&g->mu);
        destroy_slots(g);
        pthread_mutex_unlock(&g->mu);
        if (g->read_fbo) g->delete_framebuffers(1, &g->read_fbo);
        if (g->draw_fbo) g->delete_framebuffers(1, &g->draw_fbo);
        for (int i = 0; i < g->n_cached; i++) {
            g->delete_textures(1, &g->cache[i].tex);
            g->destroy_image(g->dpy, g->cache[i].image);
        }
        eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(g->dpy, g->glctx);
    }
    if (g->dpy) eglTerminate(g->dpy);
    if (g->cu) cuDevicePrimaryCtxRelease(g->dev);
    pthread_mutex_destroy(&g->mu);
    free(g);
}

void gpu_size(gpu_ctx *g, uint32_t *width, uint32_t *height) {
    pthread_mutex_lock(&g->mu); // a native-size stream recreates the slots on a resize
    *width = g->slot_w;
    *height = g->slot_h;
    pthread_mutex_unlock(&g->mu);
}

// For enc.c: the CUDA context and a locked slot's CUarray.
CUcontext gpu_cuda_ctx(gpu_ctx *g) { return g->cu; }

int gpu_verbose(gpu_ctx *g) { return g->verbose; }

CUarray gpu_slot_array(gpu_ctx *g, int slot_index, uint32_t *width, uint32_t *height) {
    if (slot_index < 0 || slot_index >= GPU_SLOTS) return NULL;
    pthread_mutex_lock(&g->mu);
    CUarray a = g->slots[slot_index].locks ? g->slots[slot_index].array : NULL;
    *width = g->slot_w;
    *height = g->slot_h;
    pthread_mutex_unlock(&g->mu);
    return a;
}
