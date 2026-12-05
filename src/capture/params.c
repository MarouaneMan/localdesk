#include "params.h"

#include <spa/param/audio/format-utils.h>
#include <spa/buffer/buffer.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>

uint32_t ld_video_format_bgrx(void) { return SPA_VIDEO_FORMAT_BGRx; }
uint32_t ld_video_format_bgra(void) { return SPA_VIDEO_FORMAT_BGRA; }

const char *ld_video_format_name(uint32_t format) {
    switch (format) {
        case SPA_VIDEO_FORMAT_BGRx: return "BGRx";
        case SPA_VIDEO_FORMAT_BGRA: return "BGRA";
        default: return "unknown";
    }
}

const struct spa_pod *ld_enum_format(uint8_t *buf, size_t len, uint32_t format, const uint64_t *mods, size_t n_mods,
                                     uint32_t width, uint32_t height) {
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, len);
    struct spa_pod_frame f[2];
    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
                        SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(format), 0);
    if (n_mods == 0) {
        // No modifier: buffers in memory (the FFmpeg path).
    } else if (n_mods == 1) {
        spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(&b, (int64_t)mods[0]);
    } else {
        spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(&b, &f[1], SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(&b, (int64_t)mods[0]);  // the default, then the alternatives
        for (size_t i = 0; i < n_mods; i++) spa_pod_builder_long(&b, (int64_t)mods[i]);
        spa_pod_builder_pop(&b, &f[1]);
    }
    if (width) {
        spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&SPA_RECTANGLE(width, height)), 0);
    } else {
        spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_size,
                            SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(2560, 1440), &SPA_RECTANGLE(1, 1),
                                                           &SPA_RECTANGLE(8192, 8192)),
                            0);
    }
    spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_framerate,
                        SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(60, 1), &SPA_FRACTION(0, 1), &SPA_FRACTION(1000, 1)), 0);
    return (const struct spa_pod *)spa_pod_builder_pop(&b, &f[0]);
}

size_t ld_modifier_choices(const struct spa_pod *param, uint64_t *out, size_t max) {
    const struct spa_pod_prop *prop = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier);
    if (!prop) return 0;
    uint32_t n_vals = 0, choice = 0;
    const struct spa_pod *vals = spa_pod_get_values(&prop->value, &n_vals, &choice);
    if (!vals || vals->type != SPA_TYPE_Long || n_vals == 0) return 0;
    const int64_t *v = (const int64_t *)SPA_POD_BODY_CONST(vals);
    size_t first = 0;
    if (choice == SPA_CHOICE_Enum) first = 1;  // skip the default: the alternatives follow
    else n_vals = 1;
    size_t n = 0;
    for (size_t i = first; i < n_vals && n < max; i++) out[n++] = (uint64_t)v[i];
    return n;
}

const struct spa_pod *ld_dmabuf_buffers(uint8_t *buf, size_t len) {
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, len);
    return (const struct spa_pod *)spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(8, 2, 16),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(1 << SPA_DATA_DmaBuf));
}

const struct spa_pod *ld_shm_buffers(uint8_t *buf, size_t len) {
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, len);
    return (const struct spa_pod *)spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(8, 2, 16),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd)));
}

int ld_parse_video(const struct spa_pod *param, struct ld_video_info *out) {
    struct spa_video_info_raw info = {0};
    if (spa_format_video_raw_parse(param, &info) < 0) return -1;
    out->format = info.format;
    out->has_modifier = (info.flags & SPA_VIDEO_FLAG_MODIFIER) != 0;
    out->fixation_required = (info.flags & SPA_VIDEO_FLAG_MODIFIER_FIXATION_REQUIRED) != 0;
    out->modifier = info.modifier;
    out->width = info.size.width;
    out->height = info.size.height;
    out->max_fps_num = info.max_framerate.num;
    out->max_fps_denom = info.max_framerate.denom;
    return 0;
}

const struct spa_pod *ld_audio_format(uint8_t *buf, size_t len, uint32_t rate) {
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, len);
    struct spa_audio_info_raw info = {0};
    info.format = SPA_AUDIO_FORMAT_S16_LE;
    info.rate = rate;
    info.channels = 2;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    return spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
}

int ld_parse_audio(const struct spa_pod *param, struct ld_audio_info *out) {
    struct spa_audio_info_raw info = {0};
    if (spa_format_audio_raw_parse(param, &info) < 0) return -1;
    out->s16le = info.format == SPA_AUDIO_FORMAT_S16_LE;
    out->rate = info.rate;
    out->channels = info.channels;
    out->format_name = info.format == SPA_AUDIO_FORMAT_S16_LE ? "AudioFormat::S16LE" : "AudioFormat::Other";
    return 0;
}
