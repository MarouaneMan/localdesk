//! Frame sources and the per-client send loop that drives them.

use std::time::{Duration, Instant};

use bytes::Bytes;
use proto::{ControlMsg, FrameHeader};
use tokio::time::MissedTickBehavior;
use tracing::info;
use transport::Session;

use crate::clock;

/// Produces encoded frames, one per call. Later an encoder implements this too.
pub trait Source: Send {
    /// The next frame: (is it a keyframe, payload).
    fn next_frame(&mut self) -> (bool, Bytes);
    /// Make the next frame a keyframe (the client lost its reference frames).
    fn request_keyframe(&mut self);
}

/// A requested keyframe is sent at most this often; extra requests in
/// between are merged into one.
const MIN_KEYFRAME_GAP: Duration = Duration::from_millis(200);

pub struct Options {
    pub fps: u32,
    /// Every `chaos_every`th frame is written `chaos_delay` late (0 = off).
    pub chaos_every: u32,
    pub chaos_delay: Duration,
}

/// Sends frames from `source` to `session` at `opts.fps` until the connection fails,
/// and forces a keyframe when the client asks for one.
pub async fn stream_session(session: &Session, mut source: Box<dyn Source>, opts: &Options) -> anyhow::Result<()> {
    let remote = session.remote();
    let mut control = session.accept_control();
    let mut control_open = true;
    let mut tick = tokio::time::interval(Duration::from_secs(1) / opts.fps);
    // If we fall behind, skip ticks instead of sending a burst to catch up.
    tick.set_missed_tick_behavior(MissedTickBehavior::Skip);

    let mut keyframe_wanted = false;
    let mut last_forced: Option<Instant> = None;
    let mut seq = 0u32;
    loop {
        tokio::select! {
            msg = control.recv(), if control_open => match msg {
                Some(ControlMsg::RequestKeyframe) => {
                    info!(%remote, seq, "client requested a keyframe");
                    keyframe_wanted = true;
                }
                None => control_open = false,
            },
            _ = tick.tick() => {
                if keyframe_wanted && last_forced.is_none_or(|t| t.elapsed() >= MIN_KEYFRAME_GAP) {
                    source.request_keyframe();
                    keyframe_wanted = false;
                    last_forced = Some(Instant::now());
                }
                let (keyframe, payload) = source.next_frame();
                let header = FrameHeader {
                    keyframe,
                    seq,
                    timestamp_us: clock::now_us(),
                    payload_len: payload.len() as u32,
                };
                let chaos = opts.chaos_every > 0 && seq % opts.chaos_every == opts.chaos_every - 1;
                let hold = if chaos { opts.chaos_delay } else { Duration::ZERO };
                session.send_frame(header, payload, hold).await?;
                seq += 1;
                if seq.is_multiple_of(opts.fps * 5) {
                    info!(%remote, "sent {seq} frames");
                }
            }
        }
    }
}
