#[path = "../h264.rs"]
mod h264;

fn main() -> anyhow::Result<()> {
    let bytes = std::fs::read("test.h264")?;
    let frames = h264::split_frames(&bytes);
    let total: usize = frames.iter().map(|f| f.data.len()).sum();
    println!("{} frames, {} bytes (file {})", frames.len(), total, bytes.len());
    for (i, f) in frames.iter().enumerate().filter(|(_, f)| f.key) {
        println!("keyframe at {i}: {} bytes", f.data.len());
    }
    Ok(())
}
