//! Fake video frames, not decodable; useful to test the transport alone.
//! Sizes roughly mimic H.264 at 60fps: 20–80 KB per frame and a ~300 KB
//! keyframe every 60 frames. Byte `i` of frame `n` is `(n + i) as u8`.

use bytes::Bytes;

use crate::source::{Pacer, Source};

const KEYFRAME_INTERVAL: u32 = 60;
const KEYFRAME_SIZE: usize = 300_000;
const MIN_SIZE: usize = 20_000;
const MAX_SIZE: usize = 80_000;

pub struct FakeSource {
    n: u32,
    /// Frames since the last keyframe.
    since_key: u32,
    force_key: bool,
    pacer: Pacer,
}

impl FakeSource {
    pub fn new(fps: u32) -> Self {
        FakeSource { n: 0, since_key: 0, force_key: false, pacer: Pacer::new(fps) }
    }
}

impl Source for FakeSource {
    async fn next_frame(&mut self) -> anyhow::Result<(bool, Bytes)> {
        self.pacer.wait().await;
        let key = self.force_key || self.since_key.is_multiple_of(KEYFRAME_INTERVAL);
        if key {
            self.since_key = 0;
        }
        self.force_key = false;
        self.since_key += 1;
        let payload = make_payload(self.n, key);
        self.n = self.n.wrapping_add(1);
        Ok((key, payload))
    }

    fn request_keyframe(&mut self) {
        self.force_key = true;
    }
}

fn make_payload(n: u32, key: bool) -> Bytes {
    let len = if key { KEYFRAME_SIZE } else { MIN_SIZE + (hash(n) as usize % (MAX_SIZE - MIN_SIZE)) };
    (0..len).map(|i| n.wrapping_add(i as u32) as u8).collect::<Vec<u8>>().into()
}

/// Small deterministic hash so frame sizes vary without a `rand` dependency.
fn hash(mut x: u32) -> u32 {
    x ^= x >> 16;
    x = x.wrapping_mul(0x7feb_352d);
    x ^= x >> 15;
    x = x.wrapping_mul(0x846c_a68b);
    x ^ (x >> 16)
}
