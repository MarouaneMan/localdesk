//! AAC-LC, stereo, ADTS framing (what MPEG-TS carries), via the bundled Fraunhofer FDK.

use anyhow::{Result, anyhow};
use fdk_aac::enc::{AudioObjectType, BitRate, ChannelMode, Encoder, EncoderParams, Transport};

/// Samples per channel in one AAC frame.
pub const FRAME: usize = 1024;

pub struct AacEncoder {
    enc: Encoder,
    out: Vec<u8>,
    delay: i64,
}

impl AacEncoder {
    pub fn new(sample_rate: u32, bitrate: u32) -> Result<Self> {
        let enc = Encoder::new(EncoderParams {
            bit_rate: BitRate::Cbr(bitrate),
            sample_rate,
            transport: Transport::Adts,
            channels: ChannelMode::Stereo,
            audio_object_type: AudioObjectType::Mpeg4LowComplexity,
        })
        .map_err(|e| anyhow!("opening the AAC encoder: {e}"))?;
        let info = enc.info().map_err(|e| anyhow!("AAC encoder info: {e}"))?;
        if info.frameLength as usize != FRAME {
            anyhow::bail!("AAC frame length {} (expected {FRAME})", info.frameLength);
        }
        Ok(Self { enc, out: vec![0; 8192], delay: info.nDelay as i64 })
    }

    /// Samples per channel the decoder's output lags the input by (priming): decoded sample
    /// `j` is input sample `j - delay`.
    pub fn delay(&self) -> i64 {
        self.delay
    }

    /// Encodes one frame (`FRAME` samples per channel, interleaved L, R) into one ADTS frame.
    /// FDK emits a frame for every input frame, from the first one on.
    pub fn encode(&mut self, input: &[i16]) -> Result<&[u8]> {
        debug_assert_eq!(input.len(), FRAME * 2);
        let r = self.enc.encode(input, &mut self.out).map_err(|e| anyhow!("AAC encode: {e}"))?;
        if r.input_consumed != input.len() {
            anyhow::bail!("AAC encoder took {} of {} samples", r.input_consumed, input.len());
        }
        Ok(&self.out[..r.output_size])
    }
}
