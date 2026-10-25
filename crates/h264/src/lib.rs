//! Splits an Annex B H.264 byte stream into frames (access units).

pub struct Frame {
    pub data: Vec<u8>,
    pub key: bool,
}

// Finds every NAL unit: (start of its start code, first byte after the start code).
fn nal_starts(b: &[u8]) -> Vec<(usize, usize)> {
    let mut v = Vec::new();
    let mut i = 0;
    while i + 3 < b.len() {
        if b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1 {
            // Include the 4th zero of a 00 00 00 01 start code.
            let sc = if i > 0 && b[i - 1] == 0 { i - 1 } else { i };
            v.push((sc, i + 3));
            i += 3;
        } else {
            i += 1;
        }
    }
    v
}

// Splits an Annex B stream into frames. Each frame starts at an AUD (NAL type 9).
pub fn split_frames(b: &[u8]) -> Vec<Frame> {
    let mut frames = Vec::new();
    let mut cur: Option<usize> = None;
    let mut key = false;
    for (sc, p) in nal_starts(b) {
        let nal_type = b[p] & 0x1F;
        if nal_type == 9 {
            if let Some(s) = cur {
                frames.push(Frame { data: b[s..sc].to_vec(), key });
            }
            cur = Some(sc);
            key = false;
        }
        if nal_type == 5 {
            key = true; // IDR slice = keyframe
        }
    }
    if let Some(s) = cur {
        frames.push(Frame { data: b[s..].to_vec(), key });
    }
    frames
}
