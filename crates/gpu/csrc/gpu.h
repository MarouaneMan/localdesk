// GPU side of the capture path.
//
// DMA-BUF -> EGLImage -> GL texture (a view on GNOME's buffer) -> glCopyImageSubData into one
// of GPU_SLOTS GL-allocated textures -> CUDA reads that slot as a CUarray.
// CUDA refuses to register the DMA-BUF texture itself, so the one GPU copy is needed.
//
// Threads: gpu_open and gpu_import use the GL context and must run on the same thread (the
// capture thread). gpu_lock_latest / gpu_unlock / gpu_download may be called from any thread.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gpu_ctx gpu_ctx;

#define GPU_MAX_PLANES 4
#define GPU_SLOTS 3

typedef struct {
    int fd[GPU_MAX_PLANES];
    uint32_t offset[GPU_MAX_PLANES];
    uint32_t stride[GPU_MAX_PLANES];
    int n_planes;
    uint32_t width, height;
    uint32_t fourcc;   // DRM fourcc, e.g. XR24 for PipeWire's BGRx
    uint64_t modifier; // DRM_FORMAT_MOD_INVALID if none
} gpu_dmabuf;

typedef struct {
    int slot;
    void *array; // CUarray, valid while the slot is locked
    uint32_t width, height;
    uint64_t seq; // increases by one per imported frame
} gpu_frame;

// Result codes.
#define GPU_OK 0
#define GPU_ERR -1
#define GPU_BUSY -2 // no free slot (readers hold them); the frame was dropped

// Opens an EGL device display on the GPU of CUDA device 0, a surfaceless GL context (left
// current on the calling thread) and the CUDA primary context. verbose=1 prints details to
// stderr. Returns NULL with a message in err on failure.
gpu_ctx *gpu_open(int verbose, char *err, size_t errlen);

// Modifiers EGL can import for this DRM fourcc (not external-only). Returns the count, or -1.
int gpu_modifiers(gpu_ctx *g, uint32_t fourcc, uint64_t *out, int max);

// Copies one DMA-BUF into a free slot and publishes it as the latest frame. When this returns
// the GL copy has finished, so the caller can give the DMA-BUF back to its producer.
// EGLImages and textures are cached per fd. Capture thread only.
int gpu_import(gpu_ctx *g, const gpu_dmabuf *in, gpu_frame *out, char *err, size_t errlen);

// Drops the cached EGLImage/texture for a DMA-BUF fd PipeWire is about to remove (fd numbers
// get reused). Capture thread only.
void gpu_forget(gpu_ctx *g, int fd);

// Locks the latest frame so gpu_import won't overwrite it. Returns GPU_OK, or GPU_BUSY if
// no frame was imported yet. Every successful lock needs one gpu_unlock.
int gpu_lock_latest(gpu_ctx *g, gpu_frame *out);
void gpu_unlock(gpu_ctx *g, int slot);

// Debug only: copies a locked slot to host memory, as 4 bytes per pixel.
int gpu_download(gpu_ctx *g, int slot, void *dst, size_t pitch, char *err, size_t errlen);

// Releases the GL context from the capture thread, so gpu_close can run on another thread.
void gpu_release_thread(gpu_ctx *g);

// Frees everything. No slot may be locked.
void gpu_close(gpu_ctx *g);

#ifdef __cplusplus
}
#endif
