//! Wire format shared by the server and the web client (`web/src/protocol.ts`).
//!
//! Each frame travels on its own unidirectional WebTransport stream:
//! a fixed 20-byte header, then `payload_len` bytes of payload.
//!
//! ```text
//! offset size field
//!      0    1 version      (= VERSION)
//!      1    1 flags        (bit 0 = keyframe)
//!      2    2 reserved     (0)
//!      4    4 seq          frame counter, +1 per frame
//!      8    8 timestamp_us when the frame was produced, server monotonic clock
//!     16    4 payload_len
//! ```
//! All integers are big-endian. Only differences between timestamps are
//! meaningful; the client never needs the server's absolute time.
//!
//! The client also opens one bidirectional stream for control messages
//! ([`ControlMsg`]). Each message starts with a type byte; `RequestKeyframe`
//! is that byte alone.

pub mod status;

use std::fmt;

pub const VERSION: u8 = 1;
pub const HEADER_LEN: usize = 20;

const FLAG_KEYFRAME: u8 = 1 << 0;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FrameHeader {
    pub keyframe: bool,
    pub seq: u32,
    pub timestamp_us: u64,
    pub payload_len: u32,
}

#[derive(Debug, PartialEq, Eq)]
pub enum DecodeError {
    TooShort(usize),
    BadVersion(u8),
}

impl fmt::Display for DecodeError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            DecodeError::TooShort(n) => write!(f, "header too short: {n} < {HEADER_LEN} bytes"),
            DecodeError::BadVersion(v) => write!(f, "unsupported version {v}, expected {VERSION}"),
        }
    }
}

impl std::error::Error for DecodeError {}

impl FrameHeader {
    pub fn encode(&self) -> [u8; HEADER_LEN] {
        let mut b = [0u8; HEADER_LEN];
        b[0] = VERSION;
        b[1] = if self.keyframe { FLAG_KEYFRAME } else { 0 };
        b[4..8].copy_from_slice(&self.seq.to_be_bytes());
        b[8..16].copy_from_slice(&self.timestamp_us.to_be_bytes());
        b[16..20].copy_from_slice(&self.payload_len.to_be_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Result<Self, DecodeError> {
        if b.len() < HEADER_LEN {
            return Err(DecodeError::TooShort(b.len()));
        }
        if b[0] != VERSION {
            return Err(DecodeError::BadVersion(b[0]));
        }
        Ok(FrameHeader {
            keyframe: b[1] & FLAG_KEYFRAME != 0,
            seq: u32::from_be_bytes(b[4..8].try_into().unwrap()),
            timestamp_us: u64::from_be_bytes(b[8..16].try_into().unwrap()),
            payload_len: u32::from_be_bytes(b[16..20].try_into().unwrap()),
        })
    }
}

/// Client → server messages on the control stream.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ControlMsg {
    /// The client can't decode until it gets a keyframe.
    RequestKeyframe,
    /// A click at a point of the picture: `x`, `y` from 0 (left/top) to 65535 (right/bottom).
    Click { button: Button, x: u16, y: u16 },
    /// Move the pointer to a point of the picture (same scale as `Click`).
    Move { x: u16, y: u16 },
    /// Suspend the PC (the client asked the user to confirm).
    Suspend,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Button {
    Left,
    Right,
}

const CONTROL_REQUEST_KEYFRAME: u8 = 0x01;
/// type, button (0 left, 1 right), x u16, y u16 (big-endian)
const CONTROL_CLICK: u8 = 0x02;
const CLICK_LEN: usize = 6;
/// type, x u16, y u16 (big-endian)
const CONTROL_MOVE: u8 = 0x03;
const MOVE_LEN: usize = 5;
const CONTROL_SUSPEND: u8 = 0x04;

#[derive(Debug, PartialEq, Eq)]
pub struct UnknownControlMsg(pub u8);

impl fmt::Display for UnknownControlMsg {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "unknown control message type 0x{:02x}", self.0)
    }
}

impl std::error::Error for UnknownControlMsg {}

impl ControlMsg {
    pub fn encode(&self) -> Vec<u8> {
        match self {
            ControlMsg::RequestKeyframe => vec![CONTROL_REQUEST_KEYFRAME],
            ControlMsg::Click { button, x, y } => {
                let [x0, x1] = x.to_be_bytes();
                let [y0, y1] = y.to_be_bytes();
                let b = match button {
                    Button::Left => 0,
                    Button::Right => 1,
                };
                vec![CONTROL_CLICK, b, x0, x1, y0, y1]
            }
            ControlMsg::Move { x, y } => {
                let [x0, x1] = x.to_be_bytes();
                let [y0, y1] = y.to_be_bytes();
                vec![CONTROL_MOVE, x0, x1, y0, y1]
            }
            ControlMsg::Suspend => vec![CONTROL_SUSPEND],
        }
    }

    /// Reads one message from the start of `b`. Returns the message and how many
    /// bytes it used, or `Ok(None)` if `b` doesn't hold a whole message yet.
    pub fn decode(b: &[u8]) -> Result<Option<(Self, usize)>, UnknownControlMsg> {
        match b.first() {
            None => Ok(None),
            Some(&CONTROL_REQUEST_KEYFRAME) => Ok(Some((ControlMsg::RequestKeyframe, 1))),
            Some(&CONTROL_CLICK) if b.len() < CLICK_LEN => Ok(None),
            Some(&CONTROL_CLICK) => {
                let button = match b[1] {
                    0 => Button::Left,
                    1 => Button::Right,
                    t => return Err(UnknownControlMsg(t)),
                };
                let x = u16::from_be_bytes([b[2], b[3]]);
                let y = u16::from_be_bytes([b[4], b[5]]);
                Ok(Some((ControlMsg::Click { button, x, y }, CLICK_LEN)))
            }
            Some(&CONTROL_MOVE) if b.len() < MOVE_LEN => Ok(None),
            Some(&CONTROL_MOVE) => {
                let x = u16::from_be_bytes([b[1], b[2]]);
                let y = u16::from_be_bytes([b[3], b[4]]);
                Ok(Some((ControlMsg::Move { x, y }, MOVE_LEN)))
            }
            Some(&CONTROL_SUSPEND) => Ok(Some((ControlMsg::Suspend, 1))),
            Some(&t) => Err(UnknownControlMsg(t)),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn control_round_trip() {
        let b = ControlMsg::RequestKeyframe.encode();
        assert_eq!(b, [0x01]);
        assert_eq!(ControlMsg::decode(&b), Ok(Some((ControlMsg::RequestKeyframe, 1))));
        // Two messages back to back: decode reads only the first.
        assert_eq!(ControlMsg::decode(&[0x01, 0x01]), Ok(Some((ControlMsg::RequestKeyframe, 1))));
        assert_eq!(ControlMsg::decode(&[]), Ok(None));
        assert_eq!(ControlMsg::decode(&[0x7f]), Err(UnknownControlMsg(0x7f)));
    }

    #[test]
    fn click_round_trip() {
        let m = ControlMsg::Click { button: Button::Right, x: 0x1234, y: 65535 };
        let b = m.encode();
        assert_eq!(b, [0x02, 1, 0x12, 0x34, 0xff, 0xff]);
        assert_eq!(ControlMsg::decode(&b), Ok(Some((m, 6))));
        assert_eq!(ControlMsg::decode(&b[..4]), Ok(None)); // incomplete
        assert_eq!(ControlMsg::decode(&[0x02, 7, 0, 0, 0, 0]), Err(UnknownControlMsg(7)));
    }

    #[test]
    fn move_round_trip() {
        let m = ControlMsg::Move { x: 1, y: 0xabcd };
        let b = m.encode();
        assert_eq!(b, [0x03, 0, 1, 0xab, 0xcd]);
        assert_eq!(ControlMsg::decode(&b), Ok(Some((m, 5))));
        assert_eq!(ControlMsg::decode(&b[..3]), Ok(None));
        assert_eq!(ControlMsg::decode(&[0x04]), Ok(Some((ControlMsg::Suspend, 1))));
    }

    #[test]
    fn round_trip() {
        let h = FrameHeader { keyframe: true, seq: 0xDEAD_BEEF, timestamp_us: u64::MAX - 7, payload_len: 300_000 };
        assert_eq!(FrameHeader::decode(&h.encode()), Ok(h));
        let h = FrameHeader { keyframe: false, seq: 0, timestamp_us: 0, payload_len: 0 };
        assert_eq!(FrameHeader::decode(&h.encode()), Ok(h));
    }

    #[test]
    fn layout_is_big_endian() {
        let h = FrameHeader { keyframe: true, seq: 1, timestamp_us: 2, payload_len: 3 };
        let b = h.encode();
        assert_eq!(&b[..4], &[VERSION, 1, 0, 0]);
        assert_eq!(&b[4..8], &[0, 0, 0, 1]);
        assert_eq!(b[15], 2);
        assert_eq!(b[19], 3);
    }

    #[test]
    fn rejects_bad_input() {
        assert_eq!(FrameHeader::decode(&[VERSION; 5]), Err(DecodeError::TooShort(5)));
        let mut b = FrameHeader { keyframe: false, seq: 0, timestamp_us: 0, payload_len: 0 }.encode();
        b[0] = 9;
        assert_eq!(FrameHeader::decode(&b), Err(DecodeError::BadVersion(9)));
    }
}
