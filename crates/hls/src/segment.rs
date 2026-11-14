//! Cutting the muxed stream into HLS segments at keyframes, and the live playlist.

use std::collections::VecDeque;

use bytes::Bytes;

use crate::CLOCK;
use crate::ts::TsMuxer;

/// Audio is written as one PES per this many bytes at most (it also goes out before each video
/// frame, so it's normally much less).
const MAX_AUDIO_PES: usize = 16 * 1024;

pub struct Finished {
    pub data: Bytes,
    /// Seconds, from this segment's first video frame to the next segment's.
    pub duration: f64,
}

/// Muxes video and audio into segments of about `target` (given in 90 kHz ticks). A segment
/// starts with PAT/PMT and a keyframe and ends before the next keyframe at least `target / 2`
/// after its start. The caller makes keyframes on a `target` grid, so segments are `target`
/// long, except the first, which ends at the first grid point (if that's far enough).
/// Audio before the first keyframe is dropped.
pub struct Segmenter {
    mux: TsMuxer,
    target: i64,
    buf: Vec<u8>,
    start: Option<i64>,
    audio: Vec<u8>,
    audio_pts: i64,
}

impl Segmenter {
    pub fn new(target: i64) -> Self {
        Self { mux: TsMuxer::new(), target, buf: Vec::new(), start: None, audio: Vec::new(), audio_pts: 0 }
    }

    /// Adds a video frame; returns the segment it completed, if any.
    pub fn video(&mut self, pts: i64, keyframe: bool, au: &[u8]) -> Option<Finished> {
        let mut finished = None;
        match self.start {
            None if !keyframe => return None,
            None => self.begin(pts),
            Some(start) if keyframe && pts - start >= self.target / 2 => {
                self.flush_audio();
                let duration = (pts - start) as f64 / CLOCK as f64;
                finished = Some(Finished { data: Bytes::from(std::mem::take(&mut self.buf)), duration });
                self.begin(pts);
            }
            Some(_) => {}
        }
        self.flush_audio();
        self.mux.write_video(&mut self.buf, pts, keyframe, au);
        finished
    }

    /// Adds one ADTS frame.
    pub fn audio(&mut self, pts: i64, adts: &[u8]) {
        if self.start.is_none() {
            return;
        }
        if self.audio.len() + adts.len() > MAX_AUDIO_PES {
            self.flush_audio();
        }
        if self.audio.is_empty() {
            self.audio_pts = pts;
        }
        self.audio.extend_from_slice(adts);
    }

    fn begin(&mut self, pts: i64) {
        self.start = Some(pts);
        self.buf.reserve(4 << 20);
        self.mux.write_tables(&mut self.buf);
    }

    fn flush_audio(&mut self) {
        if !self.audio.is_empty() {
            self.mux.write_audio(&mut self.buf, self.audio_pts, &self.audio);
            self.audio.clear();
        }
    }
}

pub struct Segment {
    pub seq: u64,
    pub duration: f64,
    pub data: Bytes,
}

/// The last segments, and the playlist listing the newest `listed` of them. A few more than
/// that are kept so a player fetching a segment that just left the list still gets it.
pub struct Playlist {
    segments: VecDeque<Segment>,
    next_seq: u64,
    listed: usize,
    kept: usize,
    target: u64,
}

impl Playlist {
    /// `target`: the segment duration asked for, in whole seconds.
    pub fn new(listed: usize, target: u64) -> Self {
        Self { segments: VecDeque::new(), next_seq: 0, listed, kept: listed + 4, target }
    }

    pub fn push(&mut self, f: Finished) -> u64 {
        let seq = self.next_seq;
        self.next_seq += 1;
        // EXT-X-TARGETDURATION must be at least every EXTINF rounded, and must not shrink.
        self.target = self.target.max(f.duration.round() as u64);
        self.segments.push_back(Segment { seq, duration: f.duration, data: f.data });
        while self.segments.len() > self.kept {
            self.segments.pop_front();
        }
        seq
    }

    /// Forgets the segments (the pipeline stopped); numbering goes on, so names never repeat.
    pub fn clear(&mut self) {
        self.segments.clear();
    }

    pub fn len(&self) -> usize {
        self.segments.len()
    }

    pub fn is_empty(&self) -> bool {
        self.segments.is_empty()
    }

    pub fn get(&self, seq: u64) -> Option<Bytes> {
        self.segments.iter().find(|s| s.seq == seq).map(|s| s.data.clone())
    }

    /// The media playlist; segment URIs are `seg<N>.ts`, relative to the playlist.
    pub fn render(&self) -> String {
        let skip = self.segments.len().saturating_sub(self.listed);
        let first = self.segments.get(skip).map_or(self.next_seq, |s| s.seq);
        let mut m = format!(
            "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:{}\n#EXT-X-MEDIA-SEQUENCE:{first}\n",
            self.target
        );
        for s in self.segments.iter().skip(skip) {
            m.push_str(&format!("#EXTINF:{:.6},\nseg{}.ts\n", s.duration, s.seq));
        }
        m
    }
}

/// `seg<N>.ts` → N.
pub fn parse_name(name: &str) -> Option<u64> {
    name.strip_prefix("seg")?.strip_suffix(".ts")?.parse().ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    const FPS: i64 = 60;
    const FRAME: i64 = CLOCK / FPS;

    #[test]
    fn cuts_at_keyframes_on_the_grid() {
        let mut s = Segmenter::new(2 * CLOCK);
        let mut out = Vec::new();
        s.audio(0, &[0xFF; 300]); // before the first keyframe: dropped
        assert!(s.video(0, false, &[1; 50]).is_none()); // not a keyframe: dropped
        for i in 1..=(6 * FPS) {
            let key = (i - 1) % (2 * FPS) == 0;
            s.audio(i * FRAME, &[0xFF; 300]);
            if let Some(f) = s.video(i * FRAME, key, &[0; 5000]) {
                out.push(f);
            }
        }
        assert_eq!(out.len(), 2);
        for f in &out {
            assert!((f.duration - 2.0).abs() < 1e-9);
            assert_eq!(f.data.len() % 188, 0);
            assert_eq!(&f.data[..1], &[0x47]);
            assert_eq!((f.data[1] & 0x1F, f.data[2]), (0, 0), "starts with the PAT");
        }
    }

    #[test]
    fn playlist_lists_the_newest_and_keeps_a_few_more() {
        let mut p = Playlist::new(3, 2);
        assert_eq!(p.render(), "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:2\n#EXT-X-MEDIA-SEQUENCE:0\n");
        for i in 0..10 {
            let d = if i == 9 { 2.6 } else { 2.0 };
            p.push(Finished { data: Bytes::from(vec![i as u8]), duration: d });
        }
        let m = p.render();
        assert!(m.contains("#EXT-X-TARGETDURATION:3\n"), "{m}");
        assert!(m.contains("#EXT-X-MEDIA-SEQUENCE:7\n"), "{m}");
        assert!(m.ends_with("#EXTINF:2.000000,\nseg7.ts\n#EXTINF:2.000000,\nseg8.ts\n#EXTINF:2.600000,\nseg9.ts\n"), "{m}");
        assert_eq!(p.get(3).as_deref(), Some(&[3u8][..])); // left the list, still kept
        assert!(p.get(2).is_none());
        p.clear();
        assert!(p.is_empty());
        assert_eq!(p.push(Finished { data: Bytes::new(), duration: 2.0 }), 10);
    }

    #[test]
    fn names() {
        assert_eq!(parse_name("seg42.ts"), Some(42));
        assert_eq!(parse_name("seg.ts"), None);
        assert_eq!(parse_name("x42.ts"), None);
    }
}
