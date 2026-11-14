//! Screen frames on the GPU: DMA-BUF → EGLImage → GL texture → one GL blit (bilinear scale)
//! into a slot texture that CUDA reads as a `CUarray` → NVENC H.264. The C side is
//! `csrc/gpu.c` and `csrc/enc.c`.
//!
//! - [`Importer`] lives on the capture thread (it holds the GL context) and scales each
//!   DMA-BUF into a free slot.
//! - [`Gpu`] is a cloneable handle for readers: [`Gpu::lock_latest`] holds the newest frame's
//!   slot until the returned [`Frame`] is dropped.
//! - [`Encoder`] encodes locked frames to H.264 (Annex B), from any thread.

use std::ffi::{c_char, c_int, c_void};
use std::marker::PhantomData;
use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::{Result, bail};
use bytes::Bytes;

pub const MAX_PLANES: usize = 4;
pub const SLOTS: usize = 3;
pub const DRM_FORMAT_MOD_INVALID: u64 = 0x00ff_ffff_ffff_ffff;

const fn fourcc(a: u8, b: u8, c: u8, d: u8) -> u32 {
    a as u32 | (b as u32) << 8 | (c as u32) << 16 | (d as u32) << 24
}
/// PipeWire BGRx = DRM XRGB8888.
pub const DRM_FORMAT_XRGB8888: u32 = fourcc(b'X', b'R', b'2', b'4');
/// PipeWire BGRA = DRM ARGB8888.
pub const DRM_FORMAT_ARGB8888: u32 = fourcc(b'A', b'R', b'2', b'4');

/// One DMA-BUF as PipeWire describes it.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Dmabuf {
    pub fd: [c_int; MAX_PLANES],
    pub offset: [u32; MAX_PLANES],
    pub stride: [u32; MAX_PLANES],
    pub n_planes: c_int,
    pub width: u32,
    pub height: u32,
    pub fourcc: u32,
    pub modifier: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
struct RawFrame {
    slot: c_int,
    array: *mut c_void,
    width: u32,
    height: u32,
    seq: u64,
}

impl Default for RawFrame {
    fn default() -> Self {
        Self {
            slot: -1,
            array: std::ptr::null_mut(),
            width: 0,
            height: 0,
            seq: 0,
        }
    }
}

#[repr(C)]
struct Ctx {
    _private: [u8; 0],
}

const GPU_OK: c_int = 0;
const GPU_BUSY: c_int = -2;

unsafe extern "C" {
    fn gpu_open(verbose: c_int, width: u32, height: u32, err: *mut c_char, errlen: usize)
    -> *mut Ctx;
    fn gpu_size(g: *mut Ctx, width: *mut u32, height: *mut u32);
    fn gpu_modifiers(g: *mut Ctx, fourcc: u32, out: *mut u64, max: c_int) -> c_int;
    fn gpu_import(
        g: *mut Ctx,
        input: *const Dmabuf,
        out: *mut RawFrame,
        err: *mut c_char,
        errlen: usize,
    ) -> c_int;
    fn gpu_forget(g: *mut Ctx, fd: c_int);
    fn gpu_lock_latest(g: *mut Ctx, out: *mut RawFrame) -> c_int;
    fn gpu_unlock(g: *mut Ctx, slot: c_int);
    fn gpu_download(
        g: *mut Ctx,
        slot: c_int,
        dst: *mut c_void,
        pitch: usize,
        err: *mut c_char,
        errlen: usize,
    ) -> c_int;
    fn gpu_release_thread(g: *mut Ctx);
    fn gpu_close(g: *mut Ctx);

    fn gpu_enc_open(
        g: *mut Ctx,
        width: u32,
        height: u32,
        params: *const EncParams,
        err: *mut c_char,
        errlen: usize,
    ) -> *mut EncCtx;
    fn gpu_enc_frame(
        e: *mut EncCtx,
        slot: c_int,
        force_idr: c_int,
        out: *mut RawPacket,
        err: *mut c_char,
        errlen: usize,
    ) -> c_int;
    fn gpu_enc_reregistrations(e: *mut EncCtx) -> u64;
    fn gpu_enc_close(e: *mut EncCtx);
}

#[repr(C)]
struct EncCtx {
    _private: [u8; 0],
}

#[repr(C)]
struct EncParams {
    bitrate: u32,
    max_bitrate: u32,
    cq: u32,
    fps: u32,
}

#[repr(C)]
struct RawPacket {
    data: *const c_void,
    size: usize,
    keyframe: c_int,
    encode_ms: f64,
}

struct ErrBuf([c_char; 256]);

impl ErrBuf {
    fn new() -> Self {
        Self([0; 256])
    }
    fn ptr(&mut self) -> *mut c_char {
        self.0.as_mut_ptr()
    }
    fn message(&self) -> String {
        let bytes: Vec<u8> = self
            .0
            .iter()
            .take_while(|&&c| c != 0)
            .map(|&c| c as u8)
            .collect();
        String::from_utf8_lossy(&bytes).into_owned()
    }
}

struct Inner(*mut Ctx);

// The C side guards the slot state with a mutex; lock/unlock/download/close are thread-safe.
// GL calls happen only through Importer, which stays on one thread.
unsafe impl Send for Inner {}
unsafe impl Sync for Inner {}

impl Drop for Inner {
    fn drop(&mut self) {
        unsafe { gpu_close(self.0) }
    }
}

/// Capture-thread side. Not `Send`: the GL context is current on the thread that opened it.
pub struct Importer {
    inner: Arc<Inner>,
    _not_send: PhantomData<*const ()>,
}

/// What [`Importer::import`] did with a frame.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Imported {
    /// Scaled into `slot` (now `width`×`height`) and published as the latest frame.
    Slot {
        slot: usize,
        seq: u64,
        width: u32,
        height: u32,
    },
    /// Every slot was held by a reader; the frame was dropped.
    Busy,
}

impl Importer {
    /// Opens the EGL device display, GL context and CUDA context on the calling thread.
    /// Every frame is scaled to `size`; `None` keeps the screen's size (no scaling).
    pub fn open(verbose: bool, size: Option<(u32, u32)>) -> Result<Self> {
        let mut err = ErrBuf::new();
        let (width, height) = size.unwrap_or((0, 0));
        let ctx = unsafe { gpu_open(verbose as c_int, width, height, err.ptr(), 256) };
        if ctx.is_null() {
            bail!("gpu_open: {}", err.message());
        }
        Ok(Self {
            inner: Arc::new(Inner(ctx)),
            _not_send: PhantomData,
        })
    }

    /// A reader handle for other threads.
    pub fn gpu(&self) -> Gpu {
        Gpu {
            inner: self.inner.clone(),
        }
    }

    /// DRM modifiers EGL can import for `fourcc` as a 2D texture.
    pub fn modifiers(&self, fourcc: u32) -> Result<Vec<u64>> {
        let mut out = [0u64; 64];
        let n =
            unsafe { gpu_modifiers(self.inner.0, fourcc, out.as_mut_ptr(), out.len() as c_int) };
        if n < 0 {
            bail!("eglQueryDmaBufModifiersEXT failed");
        }
        Ok(out[..n as usize].to_vec())
    }

    /// Scales the DMA-BUF into a free slot. When this returns, the DMA-BUF is no longer read.
    pub fn import(&mut self, buf: &Dmabuf) -> Result<Imported> {
        let mut raw = RawFrame::default();
        let mut err = ErrBuf::new();
        match unsafe { gpu_import(self.inner.0, buf, &mut raw, err.ptr(), 256) } {
            GPU_OK => Ok(Imported::Slot {
                slot: raw.slot as usize,
                seq: raw.seq,
                width: raw.width,
                height: raw.height,
            }),
            GPU_BUSY => Ok(Imported::Busy),
            _ => bail!("gpu_import: {}", err.message()),
        }
    }

    /// Forgets the cached import of a DMA-BUF fd that PipeWire is removing.
    pub fn forget(&mut self, fd: c_int) {
        unsafe { gpu_forget(self.inner.0, fd) }
    }
}

impl Drop for Importer {
    fn drop(&mut self) {
        // Let gpu_close make the GL context current on whichever thread drops the last handle.
        unsafe { gpu_release_thread(self.inner.0) }
    }
}

/// Reader handle, cheap to clone and usable from any thread.
#[derive(Clone)]
pub struct Gpu {
    inner: Arc<Inner>,
}

impl Gpu {
    /// Current slot size: every frame is scaled to it. (0, 0) before the first frame when
    /// opened without scaling.
    pub fn size(&self) -> (u32, u32) {
        let (mut w, mut h) = (0, 0);
        unsafe { gpu_size(self.inner.0, &mut w, &mut h) };
        (w, h)
    }

    /// Locks the newest frame. `None` until the first frame arrives.
    pub fn lock_latest(&self) -> Option<Frame> {
        let mut raw = RawFrame::default();
        (unsafe { gpu_lock_latest(self.inner.0, &mut raw) } == GPU_OK).then(|| Frame {
            inner: self.inner.clone(),
            raw,
        })
    }
}

/// A locked slot. The capture thread won't write into it until this is dropped, so any CUDA
/// work reading [`Frame::cuda_array`] must finish before the drop.
pub struct Frame {
    inner: Arc<Inner>,
    raw: RawFrame,
}

impl Frame {
    pub fn slot(&self) -> usize {
        self.raw.slot as usize
    }
    pub fn seq(&self) -> u64 {
        self.raw.seq
    }
    pub fn width(&self) -> u32 {
        self.raw.width
    }
    pub fn height(&self) -> u32 {
        self.raw.height
    }
    /// The slot as a `CUarray` (RGBA8 texels: R, G, B, x bytes).
    pub fn cuda_array(&self) -> *mut c_void {
        self.raw.array
    }

    /// Debug only: copies the frame to host memory, R, G, B, x bytes per pixel, tightly packed.
    pub fn download(&self) -> Result<Vec<u8>> {
        let pitch = self.raw.width as usize * 4;
        let mut out = vec![0u8; pitch * self.raw.height as usize];
        let mut err = ErrBuf::new();
        let rc = unsafe {
            gpu_download(
                self.inner.0,
                self.raw.slot,
                out.as_mut_ptr().cast(),
                pitch,
                err.ptr(),
                256,
            )
        };
        if rc != GPU_OK {
            bail!("gpu_download: {}", err.message());
        }
        Ok(out)
    }
}

impl Drop for Frame {
    fn drop(&mut self) {
        unsafe { gpu_unlock(self.inner.0, self.raw.slot) }
    }
}

/// One encoded frame.
#[derive(Debug, Clone)]
pub struct Packet {
    /// Annex B access unit (AUD first; SPS/PPS before the IDR of a keyframe).
    pub data: Bytes,
    pub keyframe: bool,
    /// Map + encode + bitstream read, in ms.
    pub encode_ms: f64,
}

/// How an [`Encoder`] spends bits.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EncoderConfig {
    /// Interactive streaming: P4 + ultra-low-latency tuning, CBR at `bitrate` bit/s with a
    /// one-frame VBV at a nominal 60 fps.
    LowLatency { bitrate: u32 },
    /// Watching (HLS): P5 + high-quality tuning, VBR aiming at constant quality `cq` (1..=51,
    /// lower is better), never above `max_bitrate` bit/s, rate control planned for `fps`.
    Quality { cq: u32, max_bitrate: u32, fps: u32 },
}

impl EncoderConfig {
    fn params(self) -> EncParams {
        match self {
            EncoderConfig::LowLatency { bitrate } => EncParams { bitrate, max_bitrate: 0, cq: 0, fps: 60 },
            EncoderConfig::Quality { cq, max_bitrate, fps } => EncParams { bitrate: 0, max_bitrate, cq, fps },
        }
    }
}

/// H.264 encoder (NVENC) for the frames of a [`Gpu`]: High profile, no B-frames, IDR on
/// request and every `idr_interval`; rate control from [`EncoderConfig`]. Opened on the first
/// frame, at its size, and opened again if the frame size changes. Use it from one thread at a
/// time.
pub struct Encoder {
    gpu: Gpu,
    enc: *mut EncCtx, // null until the first frame
    size: (u32, u32),
    config: EncoderConfig,
    idr_interval: Duration,
    last_idr: Option<Instant>,
    reregistrations: u64,
}

// The C encoder pushes the CUDA context on every call, so any thread may use it (one at a time).
unsafe impl Send for Encoder {}

impl Encoder {
    /// NVENC is opened by the first [`Encoder::encode`]; [`Encoder::check`] opens a test
    /// session right away to catch a missing driver or library early.
    pub fn new(gpu: &Gpu, config: EncoderConfig, idr_interval: Duration) -> Self {
        Self {
            gpu: gpu.clone(),
            enc: std::ptr::null_mut(),
            size: (0, 0),
            config,
            idr_interval,
            last_idr: None,
            reregistrations: 0,
        }
    }

    /// Opens and closes a small NVENC session with these settings.
    pub fn check(gpu: &Gpu, config: EncoderConfig) -> Result<()> {
        let mut e = Self::new(gpu, config, Duration::MAX);
        e.reopen((256, 256))
    }

    fn reopen(&mut self, size: (u32, u32)) -> Result<()> {
        self.close();
        let mut err = ErrBuf::new();
        let params = self.config.params();
        let enc = unsafe { gpu_enc_open(self.gpu.inner.0, size.0, size.1, &params, err.ptr(), 256) };
        if enc.is_null() {
            bail!("gpu_enc_open: {}", err.message());
        }
        self.enc = enc;
        self.size = size;
        Ok(())
    }

    fn close(&mut self) {
        if !self.enc.is_null() {
            self.reregistrations += unsafe { gpu_enc_reregistrations(self.enc) };
            unsafe { gpu_enc_close(self.enc) };
            self.enc = std::ptr::null_mut();
        }
    }

    /// Encodes a locked frame. The first frame, `force_idr` and the IDR interval give an IDR.
    pub fn encode(&mut self, frame: &Frame, force_idr: bool) -> Result<Packet> {
        if !Arc::ptr_eq(&frame.inner, &self.gpu.inner) {
            bail!("frame from another Gpu");
        }
        let size = (frame.width(), frame.height());
        let mut idr = force_idr || self.last_idr.is_none_or(|t| t.elapsed() >= self.idr_interval);
        if self.enc.is_null() || size != self.size {
            self.reopen(size)?;
            idr = true;
        }
        let mut raw = RawPacket {
            data: std::ptr::null(),
            size: 0,
            keyframe: 0,
            encode_ms: 0.0,
        };
        let mut err = ErrBuf::new();
        let rc = unsafe {
            gpu_enc_frame(self.enc, frame.raw.slot, idr as c_int, &mut raw, err.ptr(), 256)
        };
        if rc != GPU_OK {
            bail!("gpu_enc_frame: {}", err.message());
        }
        // Compressed bytes only (a few KB to ~100 KB), not a frame copy.
        let data = Bytes::copy_from_slice(unsafe {
            std::slice::from_raw_parts(raw.data.cast::<u8>(), raw.size)
        });
        let keyframe = raw.keyframe != 0;
        if keyframe {
            self.last_idr = Some(Instant::now());
        }
        Ok(Packet {
            data,
            keyframe,
            encode_ms: raw.encode_ms,
        })
    }

    /// Times a slot's CUarray changed handle and was registered with NVENC again.
    pub fn reregistrations(&self) -> u64 {
        let current = if self.enc.is_null() {
            0
        } else {
            unsafe { gpu_enc_reregistrations(self.enc) }
        };
        self.reregistrations + current
    }
}

impl Drop for Encoder {
    fn drop(&mut self) {
        self.close();
    }
}
