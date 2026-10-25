//! Screen capture into CUDA: GNOME ScreenCast portal → PipeWire DMA-BUFs → `gpu` slots.
//!
//! [`Capture::start`] asks the portal for the monitor (a dialog the first time, then a saved
//! restore token), runs the PipeWire stream on its own thread and publishes the newest frame
//! on a `watch` channel. A slow consumer just skips frames. GNOME sends frames only when the
//! screen changes (cursor motion counts), so an idle screen gives ~0 fps.

pub mod params;
pub mod portal;
mod stream;

use std::thread::JoinHandle;
use std::time::Instant;

use anyhow::{Result, anyhow};
use tokio::sync::{oneshot, watch};

pub use gpu::{Frame, Gpu};

/// The newest captured frame. Lock its slot with [`Gpu::lock_latest`]; a newer frame may
/// already have replaced it by then, which is fine.
#[derive(Debug, Clone, Copy)]
pub struct FrameInfo {
    pub slot: usize,
    pub seq: u64,
    pub width: u32,
    pub height: u32,
    /// When the frame was in its slot.
    pub captured_at: Instant,
}

/// What PipeWire negotiated.
#[derive(Debug, Clone)]
pub struct StreamFormat {
    pub format: String,
    pub width: u32,
    pub height: u32,
    pub modifier: u64,
    /// GNOME's maximum frame rate.
    pub max_fps: f64,
}

#[derive(Debug, Clone, Default)]
pub struct Options {
    /// Print EGL/CUDA details and the negotiation steps.
    pub verbose: bool,
}

pub struct Capture {
    gpu: Gpu,
    frames: watch::Receiver<Option<FrameInfo>>,
    format: watch::Receiver<Option<StreamFormat>>,
    quit: pipewire::channel::Sender<()>,
    thread: Option<JoinHandle<Result<()>>>,
    portal: portal::Portal,
}

impl Capture {
    pub async fn start(opts: Options) -> Result<Self> {
        let portal = portal::Portal::open().await?;
        let fd = portal.pipewire_fd().await?;
        let node_id = portal.node_id;

        let (frames_tx, frames) = watch::channel(None);
        let (format_tx, format) = watch::channel(None);
        let (quit, quit_rx) = pipewire::channel::channel();
        let (ready_tx, ready_rx) = oneshot::channel();
        let thread = std::thread::Builder::new()
            .name("capture".into())
            .spawn(move || {
                stream::run(stream::Setup {
                    fd,
                    node_id,
                    verbose: opts.verbose,
                    frames: frames_tx,
                    format: format_tx,
                    quit: quit_rx,
                    ready: ready_tx,
                })
            })?;

        let gpu = match ready_rx.await {
            Ok(gpu) => gpu,
            Err(_) => {
                // The thread exited before it was ready; its result says why.
                let err = match thread.join() {
                    Ok(Err(e)) => e,
                    _ => anyhow!("capture thread exited during setup"),
                };
                portal.close().await;
                return Err(err);
            }
        };
        Ok(Self {
            gpu,
            frames,
            format,
            quit,
            thread: Some(thread),
            portal,
        })
    }

    /// Reader handle for the frame slots.
    pub fn gpu(&self) -> &Gpu {
        &self.gpu
    }

    /// The newest frame. `changed()` fails once the capture thread has stopped.
    pub fn frames(&self) -> watch::Receiver<Option<FrameInfo>> {
        self.frames.clone()
    }

    pub fn format(&self) -> watch::Receiver<Option<StreamFormat>> {
        self.format.clone()
    }

    /// Stops the stream, waits for the thread and closes the portal session.
    pub async fn stop(mut self) -> Result<()> {
        let result = self.join().await;
        self.portal.close().await;
        result
    }

    async fn join(&mut self) -> Result<()> {
        let _ = self.quit.send(());
        let Some(thread) = self.thread.take() else {
            return Ok(());
        };
        tokio::task::spawn_blocking(move || thread.join())
            .await?
            .map_err(|_| anyhow!("capture thread panicked"))?
    }
}

impl Drop for Capture {
    fn drop(&mut self) {
        // Without stop(): at least end the PipeWire thread. The portal session closes when
        // its D-Bus connection goes away.
        let _ = self.quit.send(());
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}
