// PipeWire format/buffer params (SPA pods), in C: SPA's builder macros are C.
//
// For a DMA-BUF video stream: the EnumFormat offer with a modifier list, the modifier fixation
// step, the Buffers param. For audio: S16LE 48 kHz stereo.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct spa_pod;
struct spa_pod_builder;

// SPA video formats used here (spa_video_format values).
uint32_t ld_video_format_bgrx(void);
uint32_t ld_video_format_bgra(void);
// "BGRx", "BGRA" or "unknown", for log lines.
const char *ld_video_format_name(uint32_t format);

// An EnumFormat: for DMA-BUF, `mods` as a MANDATORY choice (DONT_FIXATE while there is more
// than one); n_mods = 0 for buffers in memory (no modifier). Size fixed when width is
// non-zero. Built into `buf`; NULL if it doesn't fit.
const struct spa_pod *ld_enum_format(uint8_t *buf, size_t len, uint32_t format, const uint64_t *mods, size_t n_mods,
                                     uint32_t width, uint32_t height);

// The modifier choices left in a Format param. Returns how many were written to `out`.
size_t ld_modifier_choices(const struct spa_pod *param, uint64_t *out, size_t max);

// Buffers param: DMA-BUF only.
const struct spa_pod *ld_dmabuf_buffers(uint8_t *buf, size_t len);
// Buffers param: memory (MemPtr or MemFd, mapped by PipeWire).
const struct spa_pod *ld_shm_buffers(uint8_t *buf, size_t len);

struct ld_video_info {
    uint32_t format;
    int has_modifier;
    int fixation_required;
    uint64_t modifier;
    uint32_t width, height;
    uint32_t max_fps_num, max_fps_denom;
};
// Parses a negotiated Format param. 0 on success.
int ld_parse_video(const struct spa_pod *param, struct ld_video_info *out);

// EnumFormat for audio capture: S16LE, `rate` Hz, stereo (FL, FR).
const struct spa_pod *ld_audio_format(uint8_t *buf, size_t len, uint32_t rate);

struct ld_audio_info {
    int s16le;
    uint32_t rate, channels;
    const char *format_name;
};
int ld_parse_audio(const struct spa_pod *param, struct ld_audio_info *out);

#ifdef __cplusplus
}
#endif
