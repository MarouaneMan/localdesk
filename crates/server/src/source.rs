//! Frame sources and the per-client send loop that drives them.

use std::future::Future;
use std::time::{Duration, Instant};

use bytes::Bytes;
use proto::{ControlMsg, FrameHeader};
use tokio::time::{Interval, MissedTickBehavior};
use tracing::{debug, info};
use transport::Session;

use crate::clock;

/// Produces encoded frames. The source sets the pace: `next_frame` resolves when the next
/// frame is ready (a fixed rate for the file and fake sources, the screen's rate for the
/// screen). It must be cancel-safe: the session drops it when a control message comes first.
pub trait Source: Send {
    /// The next frame: (is it a keyframe, payload). An error ends the session.
    fn next_frame(&mut self) -> impl Future<Output = anyhow::Result<(bool, Bytes)>> + Send;
    /// Make the next frame a keyframe (the client lost its reference frames).
    fn request_keyframe(&mut self);
}

/// Fixed frame rate for sources that have no clock of their own. Missed ticks are skipped,
/// so a slow session doesn't get a burst to catch up.
pub struct Pacer(Interval);

impl Pacer {
    pub fn new(fps: u32) -> Self {
        let mut tick = tokio::time::interval(Duration::from_secs(1) / fps);
        tick.set_missed_tick_behavior(MissedTickBehavior::Skip);
        Self(tick)
    }

    /// Cancel-safe.
    pub async fn wait(&mut self) {
        self.0.tick().await;
    }
}

/// A requested keyframe is sent at most this often; extra requests in
/// between are merged into one.
const MIN_KEYFRAME_GAP: Duration = Duration::from_millis(200);

const LOG_EVERY: Duration = Duration::from_secs(5);

pub struct Options {
    /// Where clicks from the client go (`--source screen` without `--view-only`).
    pub input: Option<capture::Input>,
    /// Every `chaos_every`th frame is written `chaos_delay` late (0 = off).
    pub chaos_every: u32,
    pub chaos_delay: Duration,
}

/// Queued for the input worker (a few D-Bus calls), so frames keep flowing.
fn click(input: &Option<capture::Input>, button: proto::Button, x: u16, y: u16) {
    let Some(input) = input else {
        return debug!("click ignored: no input (view only, or not the screen source)");
    };
    let button = match button {
        proto::Button::Left => capture::Button::Left,
        proto::Button::Right => capture::Button::Right,
    };
    input.click(button, unit(x), unit(y));
}

/// 0..=65535 → 0.0..=1.0
fn unit(v: u16) -> f64 {
    v as f64 / 65535.0
}

/// Sends frames from `source` to `session` as the source produces them, until the connection
/// fails or the source fails, and forces a keyframe when the client asks for one.
pub async fn stream_session(session: &Session, mut source: impl Source, opts: &Options) -> anyhow::Result<()> {
    let remote = session.remote();
    let mut control = session.accept_control();
    let mut control_open = true;

    let mut keyframe_wanted = false;
    let mut last_forced: Option<Instant> = None;
    let mut seq = 0u32;
    let mut last_log = Instant::now();
    loop {
        // Pass a request on now, or when the gap since the last forced keyframe is over.
        let gap_end = last_forced.map(|t| t + MIN_KEYFRAME_GAP);
        if keyframe_wanted && gap_end.is_none_or(|t| t <= Instant::now()) {
            source.request_keyframe();
            keyframe_wanted = false;
            last_forced = Some(Instant::now());
        }
        let gap_end = gap_end.unwrap_or_else(Instant::now);
        tokio::select! {
            msg = control.recv(), if control_open => match msg {
                Some(ControlMsg::RequestKeyframe) => {
                    info!(%remote, seq, "client requested a keyframe");
                    keyframe_wanted = true;
                }
                Some(ControlMsg::Click { button, x, y }) => click(&opts.input, button, x, y),
                Some(ControlMsg::Move { x, y }) => {
                    if let Some(input) = &opts.input {
                        input.move_to(unit(x), unit(y));
                    }
                }
                Some(ControlMsg::Suspend) => {
                    if opts.input.is_some() {
                        info!(%remote, "client asked to suspend the PC");
                        tokio::spawn(crate::power::suspend());
                    } else {
                        info!(%remote, "suspend ignored: no control (view only, or not the screen source)");
                    }
                }
                None => control_open = false,
            },
            _ = tokio::time::sleep_until(gap_end.into()), if keyframe_wanted => {}
            frame = source.next_frame() => {
                let (keyframe, payload) = frame?;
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
                if last_log.elapsed() >= LOG_EVERY {
                    info!(%remote, "sent {seq} frames");
                    last_log = Instant::now();
                }
            }
        }
    }
}
