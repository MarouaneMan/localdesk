//! Offline check of the HLS path without the screen: muxes an Annex B H.264 file (AUD per
//! frame) and a generated 440 Hz tone through `AudioTrack` → `Segmenter` → `Playlist`, the
//! same calls the server makes, as if they arrived in real time, and writes the playlist and
//! segments to a directory.
//!
//! cargo run -p hls --example mux -- test-data/test.h264 /tmp/out [fps] [seconds]
//! ffprobe /tmp/out/stream.m3u8

use std::time::Duration;

use hls::CLOCK;
use hls::audio::AudioTrack;
use hls::segment::{Playlist, Segmenter};

fn main() -> anyhow::Result<()> {
    let args: Vec<String> = std::env::args().collect();
    let input = args.get(1).map_or("test-data/test.h264", |s| s);
    let out = std::path::PathBuf::from(args.get(2).map_or("/tmp/hls-out", |s| s));
    let fps: u64 = args.get(3).map_or(Ok(60), |s| s.parse())?;
    let seconds: u64 = args.get(4).map_or(Ok(20), |s| s.parse())?;
    std::fs::create_dir_all(&out)?;

    let frames = h264::split_frames(&std::fs::read(input)?);
    anyhow::ensure!(!frames.is_empty(), "no frames (needs AUDs)");
    let rate = 48_000u64;
    let mut track = AudioTrack::new(rate as u32, 160_000)?;
    let mut seg = Segmenter::new(2 * CLOCK);
    let mut list = Playlist::new(1000, 2); // list everything, for checking
    let mut audio_sent = 0u64; // samples per channel
    let mut phase = 0f64;
    for idx in 0..fps * seconds {
        let now = Duration::from_nanos(idx * 1_000_000_000 / fps);
        // Audio chunks that "arrived" by now, 1024 samples each.
        while (audio_sent + 1024) * 1_000_000_000 / rate <= now.as_nanos() as u64 {
            let mut chunk = Vec::with_capacity(2048);
            for _ in 0..1024 {
                let v = (phase.sin() * 8000.0) as i16;
                phase += 2.0 * std::f64::consts::PI * 440.0 / rate as f64;
                chunk.extend([v, v]);
            }
            audio_sent += 1024;
            let received = Duration::from_nanos(audio_sent * 1_000_000_000 / rate);
            for (pts, f) in track.push(&chunk, received)? {
                seg.audio(pts, &f);
            }
        }
        let f = &frames[idx as usize % frames.len()];
        if let Some(done) = seg.video((idx * CLOCK as u64 / fps) as i64, f.key, &f.data) {
            let seq = list.push(done);
            std::fs::write(out.join(format!("seg{seq}.ts")), list.get(seq).unwrap())?;
        }
    }
    let mut m = list.render();
    m.push_str("#EXT-X-ENDLIST\n");
    std::fs::write(out.join("stream.m3u8"), m)?;
    println!("{} segments in {}", list.len(), out.display());
    Ok(())
}
