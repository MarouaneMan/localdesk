//! Fake video frames, until real capture + encoding exists.
//! Sizes roughly mimic H.264 at 60fps: 20–80 KB per frame and a ~300 KB
//! keyframe every 60 frames. Byte `i` of frame `seq` is `(seq + i) as u8`,
//! so the client can check that payloads arrive intact.

use std::time::Duration;

use bytes::Bytes;
use proto::FrameHeader;
use tokio::time::MissedTickBehavior;
use tracing::info;
use transport::Session;

use crate::clock;

const KEYFRAME_INTERVAL: u32 = 60;
const KEYFRAME_SIZE: usize = 300_000;
const MIN_SIZE: usize = 20_000;
const MAX_SIZE: usize = 80_000;

/// Sends frames to `session` at `fps` until the connection fails.
pub async fn stream(session: &Session, fps: u32) -> anyhow::Result<()> {
    let mut tick = tokio::time::interval(Duration::from_secs(1) / fps);
    // If we fall behind, skip ticks instead of sending a burst to catch up.
    tick.set_missed_tick_behavior(MissedTickBehavior::Skip);

    for seq in 0u32.. {
        tick.tick().await;
        let payload = make_payload(seq);
        let header = FrameHeader {
            keyframe: seq.is_multiple_of(KEYFRAME_INTERVAL),
            seq,
            timestamp_us: clock::now_us(),
            payload_len: payload.len() as u32,
        };
        session.send_frame(header, payload).await?;
        let sent = seq + 1;
        if sent.is_multiple_of(fps * 5) {
            info!(remote = %session.remote(), "sent {sent} frames");
        }
    }
    Ok(())
}

fn make_payload(seq: u32) -> Bytes {
    let len = if seq.is_multiple_of(KEYFRAME_INTERVAL) {
        KEYFRAME_SIZE
    } else {
        MIN_SIZE + (hash(seq) as usize % (MAX_SIZE - MIN_SIZE))
    };
    (0..len).map(|i| seq.wrapping_add(i as u32) as u8).collect::<Vec<u8>>().into()
}

/// Small deterministic hash so frame sizes vary without a `rand` dependency.
fn hash(mut x: u32) -> u32 {
    x ^= x >> 16;
    x = x.wrapping_mul(0x7feb_352d);
    x ^= x >> 15;
    x = x.wrapping_mul(0x846c_a68b);
    x ^ (x >> 16)
}
