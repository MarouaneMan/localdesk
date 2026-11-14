//! What the PC plays: a PipeWire capture stream on the monitor of the default output (sink),
//! as 48 kHz stereo S16, on its own thread. PipeWire resamples and follows the default output
//! when it changes. This uses the user's PipeWire session directly, no portal.

use std::sync::mpsc;
use std::thread::JoinHandle;
use std::time::Instant;

use anyhow::{Result, anyhow};
use libspa::param::ParamType;
use libspa::param::audio::{AudioFormat, AudioInfoRaw};
use libspa::pod::serialize::PodSerializer;
use libspa::pod::{Object, Pod, Value};
use libspa::utils::SpaTypes;
use pipewire as pw;
use tracing::{debug, info, warn};

pub const SAMPLE_RATE: u32 = 48_000;
pub const CHANNELS: usize = 2;

/// Samples as PipeWire delivered them.
pub struct AudioChunk {
    /// Interleaved L, R.
    pub samples: Vec<i16>,
    /// When the process callback got them (the end of the chunk, give or take PipeWire's
    /// quantum).
    pub received: Instant,
}

pub struct AudioCapture {
    quit: pw::channel::Sender<()>,
    thread: Option<JoinHandle<()>>,
}

impl AudioCapture {
    /// Starts capturing; chunks go to `tx` until [`AudioCapture::stop`], drop, or `tx`'s
    /// receiver going away.
    pub fn start(tx: mpsc::Sender<AudioChunk>) -> Result<Self> {
        let (quit, quit_rx) = pw::channel::channel();
        let (ready_tx, ready_rx) = mpsc::channel();
        let thread = std::thread::Builder::new().name("audio".into()).spawn(move || {
            let result = run(tx, quit_rx, &ready_tx);
            if let Err(e) = &result {
                warn!("audio capture: {e:#}");
            }
            let _ = ready_tx.send(result.map(|_| ()));
        })?;
        match ready_rx.recv() {
            Ok(Ok(())) => Ok(Self { quit, thread: Some(thread) }),
            Ok(Err(e)) => {
                let _ = thread.join();
                Err(e)
            }
            Err(_) => {
                let _ = thread.join();
                Err(anyhow!("audio thread exited during setup"))
            }
        }
    }

    pub fn stop(mut self) {
        self.shutdown();
    }

    fn shutdown(&mut self) {
        let _ = self.quit.send(());
        if let Some(t) = self.thread.take() {
            let _ = t.join();
        }
    }
}

impl Drop for AudioCapture {
    fn drop(&mut self) {
        self.shutdown();
    }
}

struct State {
    tx: mpsc::Sender<AudioChunk>,
    mainloop: pw::main_loop::MainLoopRc,
    format: AudioInfoRaw,
    logged: bool,
}

/// Sends `Ok(())` on `ready` once the stream is connected (an error is returned instead), then
/// runs until told to quit.
fn run(
    tx: mpsc::Sender<AudioChunk>,
    quit: pw::channel::Receiver<()>,
    ready: &mpsc::Sender<Result<()>>,
) -> Result<()> {
    pw::init();
    let mainloop = pw::main_loop::MainLoopRc::new(None)?;
    let context = pw::context::ContextRc::new(&mainloop, None)?;
    let core = context.connect_rc(None).map_err(|e| anyhow!("connecting to PipeWire: {e}"))?;
    let _quit = quit.attach(mainloop.loop_(), {
        let mainloop = mainloop.clone();
        move |_| mainloop.quit()
    });

    let stream = pw::stream::StreamBox::new(
        &core,
        "localdesk-audio",
        pw::properties::properties! {
            *pw::keys::MEDIA_TYPE => "Audio",
            *pw::keys::MEDIA_CATEGORY => "Capture",
            *pw::keys::MEDIA_ROLE => "Music",
            // The default sink's monitor instead of the default source (microphone).
            *pw::keys::STREAM_CAPTURE_SINK => "true",
            *pw::keys::NODE_NAME => "localdesk-audio",
            *pw::keys::APP_NAME => "LocalDesk",
        },
    )?;

    let state = State { tx, mainloop: mainloop.clone(), format: AudioInfoRaw::default(), logged: false };
    let _listener = stream
        .add_local_listener_with_user_data(state)
        .state_changed(|_, _, old, new| debug!("audio stream state {old:?} -> {new:?}"))
        .param_changed(|_, st, id, param| {
            let Some(param) = param else { return };
            if id != ParamType::Format.as_raw() {
                return;
            }
            if st.format.parse(param).is_ok() {
                info!("audio: {:?} {} Hz, {} channels", st.format.format(), st.format.rate(), st.format.channels());
            }
        })
        .process(|stream, st| {
            let Some(mut buffer) = stream.dequeue_buffer() else { return };
            let datas = buffer.datas_mut();
            let Some(d) = datas.first_mut() else { return };
            let offset = d.chunk().offset() as usize;
            let size = d.chunk().size() as usize;
            let Some(bytes) = d.data() else { return };
            let Some(bytes) = bytes.get(offset..offset + size) else { return };
            if st.format.format() != AudioFormat::S16LE || st.format.channels() as usize != CHANNELS {
                if !st.logged {
                    warn!("audio: unexpected format {:?} x{}, dropping", st.format.format(), st.format.channels());
                    st.logged = true;
                }
                return;
            }
            let samples: Vec<i16> = bytes.as_chunks::<2>().0.iter().map(|&b| i16::from_le_bytes(b)).collect();
            if st.tx.send(AudioChunk { samples, received: Instant::now() }).is_err() {
                st.mainloop.quit(); // nobody listens any more
            }
        })
        .register()?;

    let mut info = AudioInfoRaw::new();
    info.set_format(AudioFormat::S16LE);
    info.set_rate(SAMPLE_RATE);
    info.set_channels(CHANNELS as u32);
    let mut position = [0; libspa::param::audio::MAX_CHANNELS];
    position[0] = libspa::sys::SPA_AUDIO_CHANNEL_FL;
    position[1] = libspa::sys::SPA_AUDIO_CHANNEL_FR;
    info.set_position(position);
    let pod = PodSerializer::serialize(
        std::io::Cursor::new(Vec::new()),
        &Value::Object(Object {
            type_: SpaTypes::ObjectParamFormat.as_raw(),
            id: ParamType::EnumFormat.as_raw(),
            properties: info.into(),
        }),
    )
    .map_err(|e| anyhow!("serializing the audio format: {e:?}"))?
    .0
    .into_inner();
    let mut params = [Pod::from_bytes(&pod).unwrap()];
    stream.connect(
        libspa::utils::Direction::Input,
        None,
        pw::stream::StreamFlags::AUTOCONNECT | pw::stream::StreamFlags::MAP_BUFFERS,
        &mut params,
    )?;

    let _ = ready.send(Ok(()));
    mainloop.run();
    let _ = stream.disconnect();
    Ok(())
}
