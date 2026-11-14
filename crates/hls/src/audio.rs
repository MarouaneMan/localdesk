//! Puts captured audio on the pipeline's clock and encodes it to timestamped AAC frames.
//!
//! Sample `k` is taken to play at `origin + k / rate`. `origin` comes from the first chunk's
//! arrival time. After that the sample count is the clock, with two corrections against the
//! wall clock so audio stays with the video:
//! - samples arrive more than [`MAX_DRIFT`] later than the count says (a gap: the output
//!   changed, PipeWire stalled), or none arrive at all: silence fills up to now;
//! - samples arrive more than [`MAX_DRIFT`] earlier (the sound card's clock runs fast against
//!   the system clock): the excess is dropped.
//!
//! Times are `Duration`s since the pipeline started.

use std::time::Duration;

use anyhow::Result;
use bytes::Bytes;

use crate::CLOCK;
use crate::aac::{AacEncoder, FRAME};

/// How far the sample clock may run from the wall clock before it is corrected.
pub const MAX_DRIFT: Duration = Duration::from_millis(150);
/// With no audio at all for this long, silence is generated (so players that wait for both
/// tracks keep playing).
pub const SILENCE_AFTER: Duration = Duration::from_millis(250);
/// Silence is generated up to this long before now, leaving room for samples in flight.
const SILENCE_MARGIN: Duration = Duration::from_millis(50);

pub struct AudioTrack {
    enc: AacEncoder,
    rate: u32,
    /// Time of sample 0, in µs since the pipeline started; set by the first chunk.
    origin_us: Option<i64>,
    /// Samples per channel put on the timeline (encoded + pending).
    pos: u64,
    /// Interleaved samples not yet a full frame.
    pending: Vec<i16>,
    frames_out: u64,
    /// Samples per channel inserted (gaps) and dropped (drift), for the logs.
    pub inserted: u64,
    pub dropped: u64,
}

impl AudioTrack {
    pub fn new(rate: u32, bitrate: u32) -> Result<Self> {
        Ok(Self {
            enc: AacEncoder::new(rate, bitrate)?,
            rate,
            origin_us: None,
            pos: 0,
            pending: Vec::with_capacity(FRAME * 4),
            frames_out: 0,
            inserted: 0,
            dropped: 0,
        })
    }

    fn samples_to_us(&self, n: i64) -> i64 {
        n * 1_000_000 / self.rate as i64
    }

    fn us_to_samples(&self, us: i64) -> i64 {
        us * self.rate as i64 / 1_000_000
    }

    /// Where the timeline's end (after `pos` samples) is on the wall clock, in µs.
    fn end_us(&self, origin: i64) -> i64 {
        origin + self.samples_to_us(self.pos as i64)
    }

    /// Adds a chunk (interleaved L, R) that arrived at `received`; returns the AAC frames
    /// completed, as (pts in 90 kHz ticks since start, ADTS frame).
    pub fn push(&mut self, samples: &[i16], received: Duration) -> Result<Vec<(i64, Bytes)>> {
        let n = (samples.len() / 2) as i64;
        let received_us = received.as_micros() as i64;
        let origin = *self.origin_us.get_or_insert(received_us - n * 1_000_000 / self.rate as i64);
        // Positive: these samples arrive later than the timeline expects.
        let lag = received_us - (self.end_us(origin) + self.samples_to_us(n));
        let max = MAX_DRIFT.as_micros() as i64;
        let mut skip = 0usize;
        if lag > max {
            let gap = self.us_to_samples(lag);
            self.silence(gap as usize);
            self.inserted += gap as u64;
        } else if lag < -max {
            let excess = self.us_to_samples(-lag).min(n);
            skip = excess as usize * 2;
            self.dropped += excess as u64;
        }
        let kept = &samples[skip.min(samples.len())..];
        self.pending.extend_from_slice(kept);
        self.pos += (kept.len() / 2) as u64;
        self.drain()
    }

    /// Call regularly: when audio stopped arriving, fills silence up to about `now`.
    pub fn fill(&mut self, now: Duration) -> Result<Vec<(i64, Bytes)>> {
        let now_us = now.as_micros() as i64;
        let origin = match self.origin_us {
            Some(o) => o,
            // No audio yet; start the timeline at the pipeline's start once it's clearly late.
            None if now >= SILENCE_AFTER * 2 => *self.origin_us.insert(0),
            None => return Ok(Vec::new()),
        };
        let behind = now_us - self.end_us(origin);
        if behind > SILENCE_AFTER.as_micros() as i64 {
            let gap = self.us_to_samples(behind - SILENCE_MARGIN.as_micros() as i64);
            self.silence(gap as usize);
            self.inserted += gap as u64;
        }
        self.drain()
    }

    fn silence(&mut self, samples: usize) {
        self.pending.resize(self.pending.len() + samples * 2, 0);
        self.pos += samples as u64;
    }

    fn drain(&mut self) -> Result<Vec<(i64, Bytes)>> {
        let origin = self.origin_us.unwrap_or(0);
        let mut out = Vec::new();
        let mut used = 0;
        while self.pending.len() - used >= FRAME * 2 {
            let frame = &self.pending[used..used + FRAME * 2];
            used += FRAME * 2;
            // Decoded frame i is input samples i*FRAME - delay ...
            let first = self.frames_out as i64 * FRAME as i64 - self.enc.delay();
            let pts = origin * CLOCK / 1_000_000 + first * CLOCK / self.rate as i64;
            let data = Bytes::copy_from_slice(self.enc.encode(frame)?);
            self.frames_out += 1;
            out.push((pts, data));
        }
        self.pending.drain(..used);
        Ok(out)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const RATE: u32 = 48_000;

    fn ms(v: u64) -> Duration {
        Duration::from_millis(v)
    }

    /// 1024 samples per channel, arriving every 21.333 ms.
    fn chunk() -> Vec<i16> {
        vec![100; FRAME * 2]
    }

    #[test]
    fn steady_audio_is_timestamped_from_the_first_chunk() {
        let mut t = AudioTrack::new(RATE, 160_000).unwrap();
        let mut frames = Vec::new();
        for i in 0..100u64 {
            let at = Duration::from_micros(100_000 + (i + 1) * 21_333);
            frames.extend(t.push(&chunk(), at).unwrap());
        }
        assert_eq!(frames.len(), 100);
        assert_eq!((t.inserted, t.dropped), (0, 0));
        // Sample 0 at ~100 ms; frame 0 starts 2048 samples (42.67 ms) earlier.
        let (pts0, _) = frames[0];
        assert!((pts0 - (100_000 - 42_667) * 9 / 100).abs() <= 2, "{pts0}");
        // Then exactly 1920 ticks (1024 samples at 48 kHz) apart.
        for w in frames.windows(2) {
            assert_eq!(w[1].0 - w[0].0, 1920);
        }
    }

    #[test]
    fn gaps_get_silence_and_fast_clocks_lose_samples() {
        let mut t = AudioTrack::new(RATE, 160_000).unwrap();
        t.push(&chunk(), ms(21)).unwrap();
        // Nothing for a second: fill() generates silence up to ~now.
        let filled = t.fill(ms(1021)).unwrap();
        assert!(t.inserted > 45_000 && t.inserted < 48_000, "{}", t.inserted);
        assert!(!filled.is_empty());
        // A chunk arriving far too early (clock running fast) is dropped.
        let before = t.pos;
        t.push(&chunk(), ms(700)).unwrap();
        assert_eq!(t.pos, before);
        assert_eq!(t.dropped, FRAME as u64);
    }

    #[test]
    fn no_audio_at_all_still_makes_a_track() {
        let mut t = AudioTrack::new(RATE, 160_000).unwrap();
        assert!(t.fill(ms(100)).unwrap().is_empty());
        let frames = t.fill(ms(2000)).unwrap();
        assert!(frames.len() > 80, "{}", frames.len());
        assert_eq!(frames[0].0, -2048 * CLOCK / RATE as i64);
    }
}
