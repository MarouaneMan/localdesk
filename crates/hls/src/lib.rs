//! HLS pieces that don't touch the GPU or PipeWire: AAC encoding with timestamps
//! ([`audio::AudioTrack`]), an MPEG-TS muxer ([`ts::TsMuxer`]), and cutting the muxed stream
//! into segments with a live playlist ([`segment::Segmenter`], [`segment::Playlist`]).
//!
//! Timestamps are 90 kHz ticks (MPEG-TS's clock) counted from when the pipeline started; the
//! muxer adds [`ts::PTS_BASE`] so they never go negative.

pub mod aac;
pub mod audio;
pub mod segment;
pub mod ts;

/// 90 kHz ticks per second.
pub const CLOCK: i64 = 90_000;
