#include "gpu/gpu.hpp"

namespace ld::gpu {
namespace {

struct ErrBuf {
    char buf[256] = {};
    char* ptr() { return buf; }
    std::string message() const { return buf; }
};

}  // namespace

std::vector<uint8_t> Frame::download() const {
    size_t pitch = size_t(raw_.width) * 4;
    std::vector<uint8_t> out(pitch * raw_.height);
    ErrBuf err;
    if (gpu_download(inner_->ctx, raw_.slot, out.data(), pitch, err.ptr(), sizeof err.buf) != GPU_OK) {
        fail("gpu_download: " + err.message());
    }
    return out;
}

std::pair<uint32_t, uint32_t> Gpu::size() const {
    uint32_t w = 0, h = 0;
    gpu_size(inner_->ctx, &w, &h);
    return {w, h};
}

std::unique_ptr<Frame> Gpu::lock_latest() const {
    gpu_frame raw{-1, nullptr, 0, 0, 0};
    if (gpu_lock_latest(inner_->ctx, &raw) != GPU_OK) return nullptr;
    return std::make_unique<Frame>(inner_, raw);
}

Importer::Importer(bool verbose, std::optional<std::pair<uint32_t, uint32_t>> size) {
    ErrBuf err;
    auto [w, h] = size.value_or(std::pair<uint32_t, uint32_t>{0, 0});
    gpu_ctx* ctx = gpu_open(verbose, w, h, err.ptr(), sizeof err.buf);
    if (!ctx) fail("gpu_open: " + err.message());
    inner_ = std::make_shared<Inner>(ctx);
}

Importer::~Importer() {
    // Let gpu_close make the GL context current on whichever thread drops the last handle.
    gpu_release_thread(inner_->ctx);
}

std::vector<uint64_t> Importer::modifiers(uint32_t fourcc) const {
    uint64_t out[64];
    int n = gpu_modifiers(inner_->ctx, fourcc, out, 64);
    if (n < 0) fail("eglQueryDmaBufModifiersEXT failed");
    return {out, out + n};
}

Importer::Imported Importer::import(const Dmabuf& buf) {
    gpu_frame raw{-1, nullptr, 0, 0, 0};
    ErrBuf err;
    switch (gpu_import(inner_->ctx, &buf, &raw, err.ptr(), sizeof err.buf)) {
        case GPU_OK: return {false, raw.slot, raw.seq, raw.width, raw.height};
        case GPU_BUSY: return {.busy = true};
        default: fail("gpu_import: " + err.message());
    }
}

void Importer::forget(int fd) { gpu_forget(inner_->ctx, fd); }

Encoder::Encoder(const Gpu& gpu, EncoderConfig config, std::chrono::nanoseconds idr_interval)
    : gpu_(gpu), config_(config), idr_interval_(idr_interval) {}

Encoder::~Encoder() { close(); }

void Encoder::check(const Gpu& gpu, EncoderConfig config) {
    Encoder e(gpu, config, std::chrono::nanoseconds::max());
    e.reopen(256, 256);
}

void Encoder::reopen(uint32_t w, uint32_t h) {
    close();
    ErrBuf err;
    gpu_enc_params p{config_.bitrate, config_.max_bitrate, config_.cq, config_.fps};
    enc_ = gpu_enc_open(gpu_.inner_->ctx, w, h, &p, err.ptr(), sizeof err.buf);
    if (!enc_) fail("gpu_enc_open: " + err.message());
    w_ = w;
    h_ = h;
}

void Encoder::close() {
    if (enc_) {
        reregistrations_ += gpu_enc_reregistrations(enc_);
        gpu_enc_close(enc_);
        enc_ = nullptr;
    }
}

Packet Encoder::encode(const Frame& frame, bool force_idr) {
    if (frame.inner_ != gpu_.inner_) fail("frame from another Gpu");
    auto now = std::chrono::steady_clock::now();
    bool idr = force_idr || !last_idr_ || now - *last_idr_ >= idr_interval_;
    if (!enc_ || frame.width() != w_ || frame.height() != h_) {
        reopen(frame.width(), frame.height());
        idr = true;
    }
    gpu_packet raw{nullptr, 0, 0, 0.0};
    ErrBuf err;
    if (gpu_enc_frame(enc_, frame.slot(), idr, &raw, err.ptr(), sizeof err.buf) != GPU_OK) {
        fail("gpu_enc_frame: " + err.message());
    }
    // Compressed bytes only (a few KB to ~100 KB), not a frame copy.
    auto* p = static_cast<const uint8_t*>(raw.data);
    Packet packet{make_bytes({p, p + raw.size}), raw.keyframe != 0, raw.encode_ms};
    if (packet.keyframe) last_idr_ = std::chrono::steady_clock::now();
    return packet;
}

uint64_t Encoder::reregistrations() const { return reregistrations_ + (enc_ ? gpu_enc_reregistrations(enc_) : 0); }

}  // namespace ld::gpu
