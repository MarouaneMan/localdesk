//! MPEG-TS muxer for one program: H.264 video (PID 0x100, carries the PCR) and AAC audio in
//! ADTS frames (PID 0x101). Enough for HLS: PAT/PMT at the start of every segment, one PES per
//! video access unit (PTS only: no B-frames, so DTS = PTS), audio frames grouped into PES.

/// Added to every timestamp so the stream starts at 10 s, not 0 (timestamps before the
/// pipeline's start, like AAC priming, stay positive).
pub const PTS_BASE: i64 = 10 * crate::CLOCK;
/// The PCR runs this far behind the video PTS (ffmpeg's default mux delay), so every frame
/// arrives before its decode time even when audio is written a bit late.
const PCR_LEAD: i64 = 63_000; // 0.7 s

pub const PMT_PID: u16 = 0x1000;
pub const VIDEO_PID: u16 = 0x100;
pub const AUDIO_PID: u16 = 0x101;

const PACKET: usize = 188;
/// 33-bit timestamps.
const TS_MASK: i64 = (1 << 33) - 1;

#[derive(Default)]
pub struct TsMuxer {
    /// Continuity counters: PAT, PMT, video, audio.
    cc: [u8; 4],
}

fn cc_index(pid: u16) -> usize {
    match pid {
        0 => 0,
        PMT_PID => 1,
        VIDEO_PID => 2,
        _ => 3,
    }
}

impl TsMuxer {
    pub fn new() -> Self {
        Self::default()
    }

    /// PAT and PMT, one packet each. Every segment starts with these.
    pub fn write_tables(&mut self, out: &mut Vec<u8>) {
        // PAT: program 1 -> PMT_PID.
        let mut pat = vec![0x00, 0xB0, 0, 0x00, 0x01, 0xC1, 0x00, 0x00];
        pat.extend_from_slice(&[0x00, 0x01, 0xE0 | (PMT_PID >> 8) as u8, PMT_PID as u8]);
        self.section(out, 0, pat);
        // PMT: PCR on the video PID; H.264 (0x1B) and ADTS AAC (0x0F).
        let mut pmt = vec![0x02, 0xB0, 0, 0x00, 0x01, 0xC1, 0x00, 0x00];
        pmt.extend_from_slice(&[0xE0 | (VIDEO_PID >> 8) as u8, VIDEO_PID as u8, 0xF0, 0x00]);
        for (stream_type, pid) in [(0x1B, VIDEO_PID), (0x0F, AUDIO_PID)] {
            pmt.extend_from_slice(&[stream_type, 0xE0 | (pid >> 8) as u8, pid as u8, 0xF0, 0x00]);
        }
        self.section(out, PMT_PID, pmt);
    }

    /// `section` without its length (bytes 1..3 are filled in here) and CRC.
    fn section(&mut self, out: &mut Vec<u8>, pid: u16, mut section: Vec<u8>) {
        let len = section.len() - 3 + 4; // after the length field, CRC included
        section[1] = 0xB0 | (len >> 8) as u8;
        section[2] = len as u8;
        let crc = crc32_mpeg2(&section);
        section.extend_from_slice(&crc.to_be_bytes());
        let mut payload = vec![0x00]; // pointer field
        payload.extend_from_slice(&section);
        payload.resize(PACKET - 4, 0xFF);
        self.packet(out, pid, true, false, None, &payload);
    }

    /// One H.264 access unit (Annex B), `pts` in 90 kHz ticks since the pipeline started.
    pub fn write_video(&mut self, out: &mut Vec<u8>, pts: i64, keyframe: bool, au: &[u8]) {
        let pts = pts + PTS_BASE;
        let pes = pes(0xE0, pts, au, true);
        self.write_pes(out, VIDEO_PID, &pes, keyframe, Some(pts - PCR_LEAD));
    }

    /// ADTS frames back to back; `pts` is the first one's.
    pub fn write_audio(&mut self, out: &mut Vec<u8>, pts: i64, adts: &[u8]) {
        let pes = pes(0xC0, pts + PTS_BASE, adts, false);
        self.write_pes(out, AUDIO_PID, &pes, false, None);
    }

    fn write_pes(&mut self, out: &mut Vec<u8>, pid: u16, mut pes: &[u8], rai: bool, pcr: Option<i64>) {
        let mut first = true;
        while !pes.is_empty() {
            let n = if first { self.packet(out, pid, true, rai, pcr, pes) } else { self.packet(out, pid, false, false, None, pes) };
            pes = &pes[n..];
            first = false;
        }
    }

    /// Writes one 188-byte packet with as much of `payload` as fits (stuffing the adaptation
    /// field when it's short); returns how much was used.
    fn packet(&mut self, out: &mut Vec<u8>, pid: u16, start: bool, rai: bool, pcr: Option<i64>, payload: &[u8]) -> usize {
        let mut af = Vec::new(); // adaptation field after its length byte
        if rai || pcr.is_some() {
            af.push(if rai { 0x40 } else { 0 } | if pcr.is_some() { 0x10 } else { 0 });
            if let Some(pcr) = pcr {
                let base = (pcr & TS_MASK) as u64;
                af.extend_from_slice(&[(base >> 25) as u8, (base >> 17) as u8, (base >> 9) as u8, (base >> 1) as u8]);
                af.extend_from_slice(&[((base & 1) << 7) as u8 | 0x7E, 0x00]);
            }
        }
        let has_af = !af.is_empty();
        let room = PACKET - 4 - if has_af { 1 + af.len() } else { 0 };
        let n = room.min(payload.len());
        let stuffing = room - n;
        let with_af = has_af || stuffing > 0;
        if has_af {
            af.resize(af.len() + stuffing, 0xFF);
        } else if stuffing >= 2 {
            af.push(0x00); // no flags
            af.resize(stuffing - 1, 0xFF);
        } // stuffing == 1: an adaptation field of length 0

        let cc = &mut self.cc[cc_index(pid)];
        let control = if with_af { 0x30 } else { 0x10 };
        out.extend_from_slice(&[0x47, if start { 0x40 } else { 0 } | (pid >> 8) as u8 & 0x1F, pid as u8, control | *cc]);
        *cc = (*cc + 1) & 0x0F;
        if with_af {
            out.push(af.len() as u8);
            out.extend_from_slice(&af);
        }
        out.extend_from_slice(&payload[..n]);
        debug_assert_eq!(out.len() % PACKET, 0);
        n
    }
}

/// PES packet with a PTS. Video may leave the length 0 (unbounded) when it doesn't fit.
fn pes(stream_id: u8, pts: i64, data: &[u8], video: bool) -> Vec<u8> {
    let mut p = Vec::with_capacity(data.len() + 14);
    p.extend_from_slice(&[0x00, 0x00, 0x01, stream_id]);
    let len = 3 + 5 + data.len();
    let len = if len > 0xFFFF {
        assert!(video, "audio PES too large ({len} bytes)");
        0
    } else {
        len
    };
    p.extend_from_slice(&(len as u16).to_be_bytes());
    // '10', data_alignment_indicator; PTS only; 5 header bytes.
    p.extend_from_slice(&[0x84, 0x80, 0x05]);
    let t = (pts & TS_MASK) as u64;
    p.extend_from_slice(&[
        0x21 | ((t >> 29) & 0x0E) as u8,
        (t >> 22) as u8,
        ((t >> 14) & 0xFE) as u8 | 1,
        (t >> 7) as u8,
        ((t << 1) & 0xFE) as u8 | 1,
    ]);
    p.extend_from_slice(data);
    p
}

/// CRC-32/MPEG-2 (PSI sections): poly 0x04C11DB7, init all ones, not reflected, no final xor.
fn crc32_mpeg2(data: &[u8]) -> u32 {
    let mut crc = 0xFFFF_FFFFu32;
    for &b in data {
        crc ^= (b as u32) << 24;
        for _ in 0..8 {
            crc = if crc & 0x8000_0000 != 0 { (crc << 1) ^ 0x04C1_1DB7 } else { crc << 1 };
        }
    }
    crc
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packets(out: &[u8]) -> Vec<&[u8]> {
        assert_eq!(out.len() % PACKET, 0);
        out.chunks(PACKET).collect()
    }

    fn pid(p: &[u8]) -> u16 {
        ((p[1] as u16 & 0x1F) << 8) | p[2] as u16
    }

    /// Payload bytes of a packet (after the adaptation field).
    fn payload(p: &[u8]) -> &[u8] {
        if p[3] & 0x20 != 0 { &p[5 + p[4] as usize..] } else { &p[4..] }
    }

    #[test]
    fn crc_check_value() {
        assert_eq!(crc32_mpeg2(b"123456789"), 0x0376_E6E7);
    }

    #[test]
    fn tables_have_valid_crcs() {
        let mut m = TsMuxer::new();
        let mut out = Vec::new();
        m.write_tables(&mut out);
        let ps = packets(&out);
        assert_eq!(ps.len(), 2);
        assert_eq!((pid(ps[0]), pid(ps[1])), (0, PMT_PID));
        for p in ps {
            assert_eq!(p[1] & 0x40, 0x40, "payload unit start");
            let section = &payload(p)[1..];
            let len = (((section[1] & 0x0F) as usize) << 8) | section[2] as usize;
            // The CRC over a section including its own CRC is 0.
            assert_eq!(crc32_mpeg2(&section[..3 + len]), 0);
        }
    }

    #[test]
    fn video_pes_round_trips() {
        let mut m = TsMuxer::new();
        let au: Vec<u8> = (0..1000u32).map(|i| i as u8).collect();
        let mut out = Vec::new();
        m.write_video(&mut out, 12345, true, &au);
        let ps = packets(&out);
        assert!(ps.iter().all(|p| pid(p) == VIDEO_PID && p[0] == 0x47));
        // First packet: PUSI, adaptation field with RAI + PCR.
        assert_eq!(ps[0][1] & 0x40, 0x40);
        assert_eq!(ps[0][5] & 0x50, 0x50);
        let pcr = ((ps[0][6] as i64) << 25) | ((ps[0][7] as i64) << 17) | ((ps[0][8] as i64) << 9) | ((ps[0][9] as i64) << 1) | (ps[0][10] as i64 >> 7);
        assert_eq!(pcr, 12345 + PTS_BASE - PCR_LEAD);
        // Continuity counters count up.
        for (i, p) in ps.iter().enumerate() {
            assert_eq!(p[3] & 0x0F, i as u8 & 0x0F);
        }
        let pes: Vec<u8> = ps.iter().flat_map(|p| payload(p).iter().copied()).collect();
        assert_eq!(&pes[..4], &[0, 0, 1, 0xE0]);
        let t = &pes[9..14];
        let pts = (((t[0] as i64 >> 1) & 7) << 30) | ((t[1] as i64) << 22) | ((t[2] as i64 >> 1) << 15) | ((t[3] as i64) << 7) | (t[4] as i64 >> 1);
        assert_eq!(pts, 12345 + PTS_BASE);
        assert_eq!(&pes[14..], &au[..]);
    }

    #[test]
    fn every_payload_size_packs_exactly() {
        // Sizes around the packet boundaries exercise 0, 1 and many stuffing bytes.
        for n in [1, 160, 161, 162, 169, 170, 171, 183, 184, 185, 350, 351, 352, 353, 400] {
            let mut m = TsMuxer::new();
            let data = vec![0xAB; n];
            let mut out = Vec::new();
            m.write_audio(&mut out, 0, &data);
            let pes: Vec<u8> = packets(&out).iter().flat_map(|p| payload(p).iter().copied()).collect();
            assert_eq!(pes.len(), 14 + n, "size {n}");
            assert_eq!(&pes[14..], &data[..]);
        }
    }
}
