//! Screen frames on the GPU: DMA-BUF → EGLImage → GL texture → one GL copy into a slot
//! texture that CUDA reads as a `CUarray`. The C side is `csrc/gpu.c`.
//!
//! - [`Importer`] lives on the capture thread (it holds the GL context) and copies each
//!   DMA-BUF into a free slot.
//! - [`Gpu`] is a cloneable handle for readers: [`Gpu::lock_latest`] holds the newest frame's
//!   slot until the returned [`Frame`] is dropped.

use std::ffi::{c_char, c_int, c_void};
use std::marker::PhantomData;
use std::sync::Arc;

use anyhow::{Result, bail};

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
    fn gpu_open(verbose: c_int, err: *mut c_char, errlen: usize) -> *mut Ctx;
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
    /// Copied into `slot` and published as the latest frame.
    Slot { slot: usize, seq: u64 },
    /// Every slot was held by a reader; the frame was dropped.
    Busy,
}

impl Importer {
    /// Opens the EGL device display, GL context and CUDA context on the calling thread.
    pub fn open(verbose: bool) -> Result<Self> {
        let mut err = ErrBuf::new();
        let ctx = unsafe { gpu_open(verbose as c_int, err.ptr(), 256) };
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

    /// Copies the DMA-BUF into a free slot. When this returns, the DMA-BUF is no longer read.
    pub fn import(&mut self, buf: &Dmabuf) -> Result<Imported> {
        let mut raw = RawFrame::default();
        let mut err = ErrBuf::new();
        match unsafe { gpu_import(self.inner.0, buf, &mut raw, err.ptr(), 256) } {
            GPU_OK => Ok(Imported::Slot {
                slot: raw.slot as usize,
                seq: raw.seq,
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
    /// The slot as a `CUarray` (RGBA8 texels holding the screen's 4 bytes per pixel).
    pub fn cuda_array(&self) -> *mut c_void {
        self.raw.array
    }

    /// Debug only: copies the frame to host memory, 4 bytes per pixel, tightly packed.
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
