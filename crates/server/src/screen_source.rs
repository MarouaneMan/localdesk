//! The live screen: one capture for the server (`capture::Capture`), one NVENC encoder per
//! session. A frame is encoded when GNOME delivers one, so the rate follows the screen.

use std::time::Duration;

use anyhow::anyhow;
use bytes::Bytes;
use capture::{FrameInfo, Gpu};
use gpu::{Encoder, EncoderConfig};
use tokio::sync::watch;

use crate::source::Source;

/// An IDR this often even without requests.
const IDR_INTERVAL: Duration = Duration::from_secs(10);

pub struct ScreenSource {
    gpu: Gpu,
    frames: watch::Receiver<Option<FrameInfo>>,
    encoder: Encoder,
    /// Encode the newest frame as an IDR now, without waiting for a new one (a new client, or a
    /// keyframe request on an idle screen).
    idr_now: bool,
}

impl ScreenSource {
    pub fn new(gpu: Gpu, frames: watch::Receiver<Option<FrameInfo>>, bitrate: u32) -> Self {
        let encoder = Encoder::new(&gpu, EncoderConfig::LowLatency { bitrate }, IDR_INTERVAL);
        ScreenSource { gpu, frames, encoder, idr_now: true }
    }
}

impl Source for ScreenSource {
    async fn next_frame(&mut self) -> anyhow::Result<(bool, Bytes)> {
        let mut wait = !(self.idr_now && self.frames.borrow().is_some());
        loop {
            if wait {
                // Cancel-safe: nothing is consumed until changed() returns.
                self.frames.changed().await.map_err(|_| anyhow!("screen capture stopped"))?;
            }
            self.frames.borrow_and_update();
            // The newest slot, which may be newer than the notification; that's fine.
            let Some(frame) = self.gpu.lock_latest() else {
                wait = true;
                continue;
            };
            // Synchronous NVENC call (a few ms); the slot is unlocked when `frame` drops.
            let packet = self.encoder.encode(&frame, self.idr_now)?;
            self.idr_now = false;
            return Ok((packet.keyframe, packet.data));
        }
    }

    fn request_keyframe(&mut self) {
        self.idr_now = true;
    }
}
