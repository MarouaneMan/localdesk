//! Prints the frames and keyframes found in an Annex B H.264 file.
//! Usage: cargo run -p h264 --bin split [path]   (default: test-data/test.h264)

fn main() -> anyhow::Result<()> {
    let path = std::env::args().nth(1).unwrap_or("test-data/test.h264".into());
    let bytes = std::fs::read(&path)?;
    let frames = h264::split_frames(&bytes);
    let total: usize = frames.iter().map(|f| f.data.len()).sum();
    println!("{} frames, {} bytes (file {})", frames.len(), total, bytes.len());
    for (i, f) in frames.iter().enumerate().filter(|(_, f)| f.key) {
        println!("keyframe at {i}: {} bytes", f.data.len());
    }
    Ok(())
}
