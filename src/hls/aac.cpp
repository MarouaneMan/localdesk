#include <fdk-aac/aacenc_lib.h>

#include <format>

#include "hls/hls.h"

namespace ld::hls {

AacEncoder::AacEncoder(uint32_t sample_rate, uint32_t bitrate) : out_(8192) {
    if (aacEncOpen(&enc_, 0, 2) != AACENC_OK) fail("opening the AAC encoder");
    auto set = [&](AACENC_PARAM p, UINT v, const char* what) {
        if (aacEncoder_SetParam(enc_, p, v) != AACENC_OK) fail(std::format("opening the AAC encoder: setting {}", what));
    };
    set(AACENC_AOT, AOT_AAC_LC, "the object type");
    set(AACENC_SAMPLERATE, sample_rate, "the sample rate");
    set(AACENC_BITRATE, bitrate, "the bitrate");
    set(AACENC_BITRATEMODE, 0, "CBR");
    set(AACENC_TRANSMUX, TT_MP4_ADTS, "ADTS");
    // SBR is off for AAC-LC anyway; the patent-free libfdk-aac builds (Debian's) don't even
    // take the setting.
    (void)aacEncoder_SetParam(enc_, AACENC_SBR_MODE, 0);
    set(AACENC_CHANNELMODE, MODE_2, "stereo");
    if (aacEncEncode(enc_, nullptr, nullptr, nullptr, nullptr) != AACENC_OK) fail("opening the AAC encoder: init");
    AACENC_InfoStruct info{};
    if (aacEncInfo(enc_, &info) != AACENC_OK) fail("AAC encoder info");
    if (info.frameLength != AAC_FRAME) fail(std::format("AAC frame length {} (expected {})", info.frameLength, AAC_FRAME));
    delay_ = info.nDelay;
}

AacEncoder::~AacEncoder() {
    if (enc_) aacEncClose(&enc_);
}

std::span<const uint8_t> AacEncoder::encode(std::span<const int16_t> input) {
    void* in_ptr = const_cast<int16_t*>(input.data());
    INT in_id = IN_AUDIO_DATA, in_size = INT(input.size_bytes()), in_el = sizeof(int16_t);
    AACENC_BufDesc in_buf{1, &in_ptr, &in_id, &in_size, &in_el};
    void* out_ptr = out_.data();
    INT out_id = OUT_BITSTREAM_DATA, out_size = INT(out_.size()), out_el = 1;
    AACENC_BufDesc out_buf{1, &out_ptr, &out_id, &out_size, &out_el};
    AACENC_InArgs in_args{INT(input.size()), 0};
    AACENC_OutArgs out_args{};
    if (auto e = aacEncEncode(enc_, &in_buf, &out_buf, &in_args, &out_args); e != AACENC_OK) {
        fail(std::format("AAC encode: error 0x{:x}", int(e)));
    }
    if (size_t(out_args.numInSamples) != input.size()) {
        fail(std::format("AAC encoder took {} of {} samples", out_args.numInSamples, input.size()));
    }
    return {out_.data(), size_t(out_args.numOutBytes)};
}

}  // namespace ld::hls
