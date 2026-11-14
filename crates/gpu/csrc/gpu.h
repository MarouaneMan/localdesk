// GPU side of the capture path.
//
// DMA-BUF -> EGLImage -> GL texture (a view on GNOME's buffer) -> glBlitFramebuffer (bilinear
// downscale) into one of GPU_SLOTS GL-allocated textures -> CUDA reads that slot as a CUarray
// -> NVENC encodes it to H.264.
// CUDA refuses to register the DMA-BUF texture itself, so the one GPU pass is needed anyway.
//
// Threads: gpu_open and gpu_import use the GL context and must run on the same thread (the
// capture thread). gpu_lock_latest / gpu_unlock / gpu_download / gpu_enc_* may be called from
// any thread (one thread at a time per gpu_enc).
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
// current on the calling thread) and the CUDA primary context, and creates the slots at
// width x height (every frame is scaled to that size). width = height = 0: no scaling, the
// slots follow the screen size (created on the first frame, recreated if it changes).
// verbose=1 prints details to stderr. Returns NULL with a message in err on failure.
gpu_ctx *gpu_open(int verbose, uint32_t width, uint32_t height, char *err, size_t errlen);

// Current slot size (0x0 in native mode before the first frame).
void gpu_size(gpu_ctx *g, uint32_t *width, uint32_t *height);

// Modifiers EGL can import for this DRM fourcc (not external-only). Returns the count, or -1.
int gpu_modifiers(gpu_ctx *g, uint32_t fourcc, uint64_t *out, int max);

// Scales one DMA-BUF into a free slot and publishes it as the latest frame. When this returns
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

// Debug only: copies a locked slot to host memory, as 4 bytes per pixel (R, G, B, x).
int gpu_download(gpu_ctx *g, int slot, void *dst, size_t pitch, char *err, size_t errlen);

// Releases the GL context from the capture thread, so gpu_close can run on another thread.
void gpu_release_thread(gpu_ctx *g);

// Frees everything. No slot may be locked and every gpu_enc must be closed.
void gpu_close(gpu_ctx *g);

// ---- H.264 encoder (NVENC, libnvidia-encode.so.1 loaded at runtime) ----

typedef struct gpu_enc gpu_enc;

typedef struct {
    const void *data; // Annex B access unit; valid until the next gpu_enc_frame or gpu_enc_close
    size_t size;
    int keyframe;     // IDR (with SPS/PPS in front)
    double encode_ms; // map + encode + bitstream lock
} gpu_packet;

// Rate control. cq = 0: low latency (P4, ultra-low-latency tuning, CBR at `bitrate` with a
// one-frame VBV), for interactive streaming. cq = 1..51: quality (P5, high-quality tuning, VBR
// aiming at constant quality cq, capped at `max_bitrate` with a VBV of two seconds of it), for
// HLS. Both: no B-frames, no lookahead (one frame in, one frame out). fps is the nominal rate
// rate control plans with.
typedef struct {
    uint32_t bitrate;     // bit/s, cq = 0
    uint32_t max_bitrate; // bit/s, cq > 0
    uint32_t cq;
    uint32_t fps;
} gpu_enc_params;

// Opens an encoder for width x height frames of g.
gpu_enc *gpu_enc_open(gpu_ctx *g, uint32_t width, uint32_t height, const gpu_enc_params *p,
                      char *err, size_t errlen);

// Encodes the slot, which the caller holds with gpu_lock_latest; its size must be the
// encoder's. Synchronous: when this returns NVENC no longer reads the slot. force_idr=1 makes
// an IDR.
int gpu_enc_frame(gpu_enc *e, int slot, int force_idr, gpu_packet *out, char *err, size_t errlen);

// Times NVENC had to register a slot's CUarray again because its handle changed.
uint64_t gpu_enc_reregistrations(gpu_enc *e);

void gpu_enc_close(gpu_enc *e);

#ifdef __cplusplus
}
#endif
