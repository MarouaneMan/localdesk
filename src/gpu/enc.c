// H.264 encoder on NVENC. Reads the slots' CUarrays (R, G, B, x bytes, which is NVENC's ABGR:
// R in the lowest byte of the word) and converts to YUV inside NVENC (BT.709, limited range). Headers from libffmpeg-nvenc-dev
// (NVENC API 12.1); libnvidia-encode.so.1 comes with the driver and is loaded with dlopen.
//
// Linux NVENC is synchronous: nvEncLockBitstream waits for the frame to be encoded.
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <ffnvcodec/nvEncodeAPI.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal.h"

typedef NVENCSTATUS(NVENCAPI *PFN_create_instance)(NV_ENCODE_API_FUNCTION_LIST *);
typedef NVENCSTATUS(NVENCAPI *PFN_max_version)(uint32_t *);

typedef struct {
    CUarray array; // what was registered
    NV_ENC_REGISTERED_PTR reg;
} enc_slot;

struct gpu_enc {
    gpu_ctx *g;
    CUcontext cu;
    void *lib;
    NV_ENCODE_API_FUNCTION_LIST api;
    void *session;
    NV_ENC_OUTPUT_PTR bitstream;
    uint32_t width, height;
    enc_slot slots[GPU_SLOTS];
    uint64_t frame_idx;
    uint64_t reregistrations;
    unsigned char *out;
    size_t out_cap;
};

static void eseterr(char *err, size_t len, const char *fmt, ...) {
    if (!err || !len) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

// NVENC error with the session's last error string when there is one.
static void nv_err(gpu_enc *e, char *err, size_t errlen, const char *what, NVENCSTATUS st) {
    const char *detail = "";
    if (e->session && e->api.nvEncGetLastErrorString)
        detail = e->api.nvEncGetLastErrorString(e->session);
    eseterr(err, errlen, "%s failed: NVENCSTATUS %d%s%s", what, (int)st,
            detail && *detail ? ": " : "", detail ? detail : "");
}

#define NV_TRY(call, what)                                                       \
    do {                                                                         \
        NVENCSTATUS st_ = (call);                                                \
        if (st_ != NV_ENC_SUCCESS) {                                             \
            nv_err(e, err, errlen, what, st_);                                   \
            goto fail;                                                           \
        }                                                                        \
    } while (0)

static void unregister_slot(gpu_enc *e, enc_slot *s) {
    if (s->reg) e->api.nvEncUnregisterResource(e->session, s->reg);
    s->reg = NULL;
    s->array = NULL;
}

gpu_enc *gpu_enc_open(gpu_ctx *g, uint32_t width, uint32_t height, const gpu_enc_params *p,
                      char *err, size_t errlen) {
    if (!width || !height) {
        eseterr(err, errlen, "bad encoder size %ux%u", width, height);
        return NULL;
    }
    if (!p->fps || p->cq > 51 || (p->cq ? !p->max_bitrate : !p->bitrate)) {
        eseterr(err, errlen, "bad encoder params (bitrate %u, max %u, cq %u, fps %u)", p->bitrate,
                p->max_bitrate, p->cq, p->fps);
        return NULL;
    }
    const int quality = p->cq > 0;
    const GUID preset_guid = quality ? NV_ENC_PRESET_P5_GUID : NV_ENC_PRESET_P4_GUID;
    const NV_ENC_TUNING_INFO tuning =
        quality ? NV_ENC_TUNING_INFO_HIGH_QUALITY : NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    gpu_enc *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->g = g;
    e->cu = gpu_cuda_ctx(g);
    e->width = width;
    e->height = height;
    int pushed = 0;

    e->lib = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!e->lib) {
        eseterr(err, errlen, "dlopen(libnvidia-encode.so.1): %s", dlerror());
        goto fail;
    }
    PFN_max_version max_version = (PFN_max_version)dlsym(e->lib, "NvEncodeAPIGetMaxSupportedVersion");
    PFN_create_instance create = (PFN_create_instance)dlsym(e->lib, "NvEncodeAPICreateInstance");
    if (!max_version || !create) {
        eseterr(err, errlen, "NVENC entry points missing in libnvidia-encode.so.1");
        goto fail;
    }
    uint32_t drv = 0;
    NV_TRY(max_version(&drv), "NvEncodeAPIGetMaxSupportedVersion");
    uint32_t want = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (drv < want) {
        eseterr(err, errlen, "driver supports NVENC API %u.%u, headers need %u.%u", drv >> 4,
                drv & 0xf, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
        goto fail;
    }
    e->api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NV_TRY(create(&e->api), "NvEncodeAPICreateInstance");

    if (cuCtxPushCurrent(e->cu) != CUDA_SUCCESS) {
        eseterr(err, errlen, "cuCtxPushCurrent failed");
        goto fail;
    }
    pushed = 1;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {0};
    open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    open.device = e->cu;
    open.apiVersion = NVENCAPI_VERSION;
    NV_TRY(e->api.nvEncOpenEncodeSessionEx(&open, &e->session), "nvEncOpenEncodeSessionEx");

    NV_ENC_PRESET_CONFIG preset = {0};
    preset.version = NV_ENC_PRESET_CONFIG_VER;
    preset.presetCfg.version = NV_ENC_CONFIG_VER;
    NV_TRY(e->api.nvEncGetEncodePresetConfigEx(e->session, NV_ENC_CODEC_H264_GUID, preset_guid,
                                               tuning, &preset),
           "nvEncGetEncodePresetConfigEx");

    NV_ENC_CONFIG cfg = preset.presetCfg;
    cfg.version = NV_ENC_CONFIG_VER;
    cfg.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
    cfg.gopLength = NVENC_INFINITE_GOPLENGTH; // IDRs only on request (the caller adds a period)
    cfg.frameIntervalP = 1;                   // no B-frames
    NV_ENC_RC_PARAMS *rc = &cfg.rcParams;
    rc->enableLookahead = 0; // synchronous API: every frame must come out right away
    if (quality) {
        // Constant quality, capped: easy frames take what they need, hard ones (camera pans)
        // get up to max_bitrate. averageBitRate 0 lets targetQuality drive.
        rc->rateControlMode = NV_ENC_PARAMS_RC_VBR;
        rc->averageBitRate = 0;
        rc->maxBitRate = p->max_bitrate;
        // One second at the cap: no segment bursts far above it (Wi-Fi to the TV stalls on
        // bursts, not on the average).
        rc->vbvBufferSize = p->max_bitrate;
        rc->vbvInitialDelay = rc->vbvBufferSize;
        rc->targetQuality = (uint8_t)p->cq;
        rc->targetQualityLSB = 0;
        rc->enableAQ = 1; // spatial AQ: more bits for flat areas (grass, sky) that show blocking
    } else {
        rc->rateControlMode = NV_ENC_PARAMS_RC_CBR;
        rc->averageBitRate = p->bitrate;
        rc->maxBitRate = p->bitrate;
        rc->vbvBufferSize = p->bitrate / p->fps; // one frame
        rc->vbvInitialDelay = rc->vbvBufferSize;
    }
    NV_ENC_CONFIG_H264 *h = &cfg.encodeCodecConfig.h264Config;
    h->level = NV_ENC_LEVEL_AUTOSELECT;
    h->idrPeriod = NVENC_INFINITE_GOPLENGTH;
    h->repeatSPSPPS = 1; // SPS/PPS before every IDR
    h->outputAUD = 1;
    h->chromaFormatIDC = 1;
    // What NVENC's RGB -> YUV conversion produces (BT.709 limited; checked against a PNG).
    NV_ENC_CONFIG_H264_VUI_PARAMETERS *vui = &h->h264VUIParameters;
    vui->videoSignalTypePresentFlag = 1;
    vui->videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    vui->videoFullRangeFlag = 0;
    vui->colourDescriptionPresentFlag = 1;
    vui->colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    vui->transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    vui->colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    if (!quality) {
        // Low latency (phone): say in the stream that no frame is ever reordered and one
        // reference is enough, so a decoder outputs each frame as soon as it's decoded. Without
        // the bitstream restriction, a decoder may hold up to the level's DPB size first (Apple's
        // VideoToolbox, behind Safari's WebCodecs, does). The TV stream keeps NVENC's defaults.
        h->maxNumRefFrames = 1;
        vui->bitstreamRestrictionFlag = 1;
    }

    NV_ENC_INITIALIZE_PARAMS init = {0};
    init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init.encodeGUID = NV_ENC_CODEC_H264_GUID;
    init.presetGUID = preset_guid;
    init.tuningInfo = tuning;
    init.encodeWidth = init.darWidth = init.maxEncodeWidth = e->width;
    init.encodeHeight = init.darHeight = init.maxEncodeHeight = e->height;
    // Nominal rate for rate control (low latency: frames actually come when GNOME sends them).
    init.frameRateNum = p->fps;
    init.frameRateDen = 1;
    init.enablePTD = 1;
    init.encodeConfig = &cfg;
    init.bufferFormat = NV_ENC_BUFFER_FORMAT_ABGR;
    NV_TRY(e->api.nvEncInitializeEncoder(e->session, &init), "nvEncInitializeEncoder");

    NV_ENC_CREATE_BITSTREAM_BUFFER bs = {0};
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    NV_TRY(e->api.nvEncCreateBitstreamBuffer(e->session, &bs), "nvEncCreateBitstreamBuffer");
    e->bitstream = bs.bitstreamBuffer;

    cuCtxPopCurrent(NULL);
    if (gpu_verbose(g))
        fprintf(stderr, "enc: NVENC H.264 %ux%u, %s %u bit/s (cq %u), %u fps, driver API %u.%u\n",
                e->width, e->height, quality ? "VBR max" : "CBR",
                quality ? p->max_bitrate : p->bitrate, p->cq, p->fps, drv >> 4, drv & 0xf);
    return e;

fail:
    if (pushed) cuCtxPopCurrent(NULL);
    gpu_enc_close(e);
    return NULL;
}

// Registers the slot's CUarray with NVENC, again if its handle changed since last time.
static NV_ENC_REGISTERED_PTR slot_resource(gpu_enc *e, int slot, char *err, size_t errlen) {
    uint32_t w, h;
    CUarray a = gpu_slot_array(e->g, slot, &w, &h);
    if (!a) {
        eseterr(err, errlen, "slot %d is not locked", slot);
        return NULL;
    }
    if (w != e->width || h != e->height) {
        eseterr(err, errlen, "slot is %ux%u, encoder %ux%u", w, h, e->width, e->height);
        return NULL;
    }
    enc_slot *s = &e->slots[slot];
    if (s->reg && s->array == a) return s->reg;
    if (s->reg) {
        unregister_slot(e, s);
        e->reregistrations++;
    }
    NV_ENC_REGISTER_RESOURCE r = {0};
    r.version = NV_ENC_REGISTER_RESOURCE_VER;
    r.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY;
    r.width = e->width;
    r.height = e->height;
    r.pitch = e->width * 4;
    r.resourceToRegister = a;
    r.bufferFormat = NV_ENC_BUFFER_FORMAT_ABGR;
    r.bufferUsage = NV_ENC_INPUT_IMAGE;
    NV_TRY(e->api.nvEncRegisterResource(e->session, &r), "nvEncRegisterResource(CUarray)");
    s->array = a;
    s->reg = r.registeredResource;
    return s->reg;
fail:
    return NULL;
}

int gpu_enc_frame(gpu_enc *e, int slot, int force_idr, gpu_packet *out, char *err,
                  size_t errlen) {
    if (slot < 0 || slot >= GPU_SLOTS) {
        eseterr(err, errlen, "bad slot %d", slot);
        return GPU_ERR;
    }
    if (cuCtxPushCurrent(e->cu) != CUDA_SUCCESS) {
        eseterr(err, errlen, "cuCtxPushCurrent failed");
        return GPU_ERR;
    }
    double t0 = now_ms();
    int rc = GPU_ERR;
    NV_ENC_MAP_INPUT_RESOURCE map = {0};
    int locked = 0;
    NV_ENC_LOCK_BITSTREAM lock = {0};

    NV_ENC_REGISTERED_PTR reg = slot_resource(e, slot, err, errlen);
    if (!reg) goto fail;
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = reg;
    NV_TRY(e->api.nvEncMapInputResource(e->session, &map), "nvEncMapInputResource");

    NV_ENC_PIC_PARAMS pic = {0};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = e->width;
    pic.inputHeight = e->height;
    pic.inputPitch = e->width * 4;
    pic.inputBuffer = map.mappedResource;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.outputBitstream = e->bitstream;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = (uint32_t)e->frame_idx;
    pic.inputTimeStamp = e->frame_idx;
    e->frame_idx++;
    if (force_idr) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    NV_TRY(e->api.nvEncEncodePicture(e->session, &pic), "nvEncEncodePicture");

    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = e->bitstream;
    NV_TRY(e->api.nvEncLockBitstream(e->session, &lock), "nvEncLockBitstream");
    locked = 1;

    size_t n = lock.bitstreamSizeInBytes;
    if (n > e->out_cap) {
        unsigned char *p = realloc(e->out, n);
        if (!p) {
            eseterr(err, errlen, "out of memory (%zu bytes)", n);
            goto fail;
        }
        e->out = p;
        e->out_cap = n;
    }
    memcpy(e->out, lock.bitstreamBufferPtr, n);
    out->data = e->out;
    out->size = n;
    out->keyframe = lock.pictureType == NV_ENC_PIC_TYPE_IDR;
    rc = GPU_OK;

fail:
    if (locked) e->api.nvEncUnlockBitstream(e->session, e->bitstream);
    if (map.mappedResource) e->api.nvEncUnmapInputResource(e->session, map.mappedResource);
    out->encode_ms = now_ms() - t0;
    cuCtxPopCurrent(NULL);
    return rc;
}

uint64_t gpu_enc_reregistrations(gpu_enc *e) { return e->reregistrations; }

void gpu_enc_close(gpu_enc *e) {
    if (!e) return;
    if (e->session) {
        cuCtxPushCurrent(e->cu);
        for (int i = 0; i < GPU_SLOTS; i++) unregister_slot(e, &e->slots[i]);
        if (e->bitstream) e->api.nvEncDestroyBitstreamBuffer(e->session, e->bitstream);
        e->api.nvEncDestroyEncoder(e->session);
        cuCtxPopCurrent(NULL);
    }
    if (e->lib) dlclose(e->lib);
    free(e->out);
    free(e);
}
