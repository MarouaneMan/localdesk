//! Plays an Annex B H.264 file in a loop, standing in for the encoder.
//! A keyframe request jumps ahead to the file's next keyframe, like an
//! encoder sending an IDR on demand.

use std::{path::Path, sync::Arc};

use anyhow::{Context, bail};
use bytes::Bytes;
use tracing::info;

use crate::source::{Pacer, Source};

/// The file's frames, loaded once and shared by all sessions.
pub struct Clip {
    frames: Vec<(bool, Bytes)>,
}

impl Clip {
    pub fn load(path: &Path) -> anyhow::Result<Arc<Self>> {
        let bytes = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
        let frames: Vec<_> = h264::split_frames(&bytes).into_iter().map(|f| (f.key, Bytes::from(f.data))).collect();
        let keyframes = frames.iter().filter(|(k, _)| *k).count();
        if keyframes == 0 {
            bail!("{}: no keyframes found (expected Annex B with AUDs)", path.display());
        }
        info!("loaded {}: {} frames, {keyframes} keyframes", path.display(), frames.len());
        Ok(Arc::new(Clip { frames }))
    }
}

pub struct FileSource {
    clip: Arc<Clip>,
    /// Index of the next frame to send.
    pos: usize,
    pacer: Pacer,
}

impl FileSource {
    pub fn new(clip: Arc<Clip>, fps: u32) -> Self {
        // Start on a keyframe so the client can decode from the first frame.
        let pos = clip.frames.iter().position(|(k, _)| *k).unwrap();
        FileSource { clip, pos, pacer: Pacer::new(fps) }
    }
}

impl Source for FileSource {
    async fn next_frame(&mut self) -> anyhow::Result<(bool, Bytes)> {
        self.pacer.wait().await;
        let frame = self.clip.frames[self.pos].clone();
        self.pos = (self.pos + 1) % self.clip.frames.len();
        Ok(frame)
    }

    fn request_keyframe(&mut self) {
        let n = self.clip.frames.len();
        let from = self.pos;
        // Every IDR in the file carries its SPS/PPS, so any keyframe is a safe restart point.
        let next = (0..n).map(|i| (from + i) % n).find(|&i| self.clip.frames[i].0).unwrap();
        info!("keyframe request: jumped from frame {from} to keyframe {next}");
        self.pos = next;
    }
}
