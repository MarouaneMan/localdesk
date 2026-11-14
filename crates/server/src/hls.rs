//! The TV stream: HLS (MPEG-TS segments + a live playlist) over plain HTTP, with the PC's
//! audio. Everything lives in memory.
//!
//! - `GET /stream.m3u8`: the live playlist (the last 3 segments of 2 s).
//! - `GET /seg<N>.ts`: one segment.
//! - `GET /tv.m3u`: an IPTV channel list with one entry pointing at the playlist, for TV apps.
//!
//! On demand: the first playlist or segment request starts the pipeline (its own NVENC session
//! on the shared capture, at a steady frame rate, plus audio capture), and it stops after
//! [`IDLE_STOP`] without such requests. The first playlist request waits until
//! [`START_SEGMENTS`] segments exist (~4 s).
//!
//! The video encoder runs in quality mode (VBR at a constant-quality target, capped), with an
//! IDR every segment. Frames are encoded on a fixed clock (`--hls-fps`), repeating the last
//! captured frame when GNOME sends nothing, so segments keep coming on an idle screen.

use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use anyhow::Context;
use bytes::Bytes;
use capture::Gpu;
use capture::audio::{AudioCapture, SAMPLE_RATE};
use gpu::{Encoder, EncoderConfig};
use hls::CLOCK;
use hls::audio::AudioTrack;
use hls::segment::{Playlist, Segmenter};
use tokio::io::BufReader;
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::watch;
use tracing::{debug, error, info, warn};

use crate::status::Status;
use crate::web;

/// Segment length, in seconds; the encoder makes an IDR this often.
const SEGMENT_SECS: u64 = 2;
/// Segments in the playlist.
const LISTED: usize = 3;
/// The pipeline stops after this long without playlist or segment requests.
const IDLE_STOP: Duration = Duration::from_secs(30);
/// A playlist request on a cold start waits for this many segments...
const START_SEGMENTS: usize = 2;
/// ...for at most this long.
const START_TIMEOUT: Duration = Duration::from_secs(15);
/// After a pipeline failed, don't start another one for this long.
const RESTART_GAP: Duration = Duration::from_secs(5);
const IDLE_TIMEOUT: Duration = Duration::from_secs(30);
const LOG_EVERY: Duration = Duration::from_secs(10);

#[derive(Debug, Clone, Copy)]
pub struct Config {
    pub port: u16,
    pub fps: u32,
    /// NVENC constant-quality target (lower is better).
    pub cq: u32,
    pub max_bitrate: u32,
    pub audio_bitrate: u32,
}

#[derive(Clone)]
pub struct Hls {
    inner: Arc<Inner>,
}

struct Inner {
    gpu: Gpu,
    cfg: Config,
    status: Status,
    state: Mutex<State>,
    /// Bumped for every new segment.
    segments: watch::Sender<u64>,
}

struct State {
    playlist: Playlist,
    last_request: Instant,
    pipeline: Option<Pipeline>,
    last_start: Option<Instant>,
}

struct Pipeline {
    stop: Arc<AtomicBool>,
    thread: JoinHandle<()>,
}

impl Hls {
    pub fn new(gpu: Gpu, status: Status, cfg: Config) -> Self {
        let inner = Inner {
            gpu,
            cfg,
            status,
            state: Mutex::new(State {
                playlist: Playlist::new(LISTED, SEGMENT_SECS),
                last_request: Instant::now(),
                pipeline: None,
                last_start: None,
            }),
            segments: watch::Sender::new(0),
        };
        Self { inner: Arc::new(inner) }
    }

    /// Binds the HTTP port, then serves (and stops idle pipelines) forever.
    pub async fn bind(self) -> anyhow::Result<impl std::future::Future<Output = ()>> {
        let port = self.inner.cfg.port;
        let tcp = TcpListener::bind(("::", port)).await.with_context(|| format!("binding tcp/{port} for the TV stream"))?;
        Ok(async move {
            tokio::spawn(self.clone().stop_when_idle());
            loop {
                match tcp.accept().await {
                    Ok((sock, addr)) => {
                        let hls = self.clone();
                        tokio::spawn(async move {
                            if let Err(e) = hls.connection(sock, addr).await {
                                debug!(remote = %addr, "tv: {e:#}");
                            }
                        });
                    }
                    Err(e) => warn!("tv: tcp accept: {e}"),
                }
            }
        })
    }

    /// The URL for TV apps.
    pub fn url(&self) -> String {
        format!("http://{}:{}/tv.m3u", web::local_name(), self.inner.cfg.port)
    }

    /// Stops the pipeline (server shutdown).
    pub async fn shutdown(&self) {
        let pipeline = self.inner.state.lock().unwrap().pipeline.take();
        if let Some(p) = pipeline {
            stop_pipeline(p).await;
        }
    }

    async fn connection(&self, sock: TcpStream, addr: SocketAddr) -> anyhow::Result<()> {
        let _ = sock.set_nodelay(true);
        let (r, mut w) = sock.into_split();
        let mut r = BufReader::new(r);
        loop {
            let req = match tokio::time::timeout(IDLE_TIMEOUT, web::read_request(&mut r)).await {
                Err(_) => return Ok(()),
                Ok(req) => req?,
            };
            let Some(req) = req else { return Ok(()) };
            debug!(remote = %addr, method = req.method, path = req.path, "tv request");
            self.respond(&mut w, &req, addr).await?;
        }
    }

    async fn respond(&self, w: &mut tokio::net::tcp::OwnedWriteHalf, req: &web::Request, addr: SocketAddr) -> anyhow::Result<()> {
        if req.method != "GET" && req.method != "HEAD" {
            return web::simple(w, "405 Method Not Allowed", "Allow: GET, HEAD\r\n").await;
        }
        // Web players on other origins may fetch these too.
        const CORS: &str = "Access-Control-Allow-Origin: *\r\n";
        let file = req.file().trim_start_matches('/');
        if file == "stream.m3u8" || file.ends_with(".ts") {
            self.inner.status.tv_request(addr.ip());
        }
        match file {
            "stream.m3u8" => match self.playlist().await {
                Some(m) => web::send(w, req, "application/vnd.apple.mpegurl", "no-cache", CORS, m.as_bytes()).await,
                None => web::simple(w, "503 Service Unavailable", "Retry-After: 2\r\n").await,
            },
            "tv.m3u" => {
                // The name the TV reached us by (TVs often can't resolve .local, so it may be
                // an IP or a router DNS name like nox.home); ours if it sent none.
                let host = req.host.as_deref().filter(|h| valid_host(h)).map_or_else(
                    || format!("{}:{}", web::local_name(), self.inner.cfg.port),
                    str::to_owned,
                );
                let list = format!("#EXTM3U\n#EXTINF:-1,My PC\nhttp://{host}/stream.m3u8\n");
                web::send(w, req, "audio/x-mpegurl", "no-cache", CORS, list.as_bytes()).await
            }
            _ => match hls::segment::parse_name(file).and_then(|seq| self.segment(seq)) {
                Some(data) => web::send(w, req, "video/mp2t", "public, max-age=60", CORS, &data).await,
                None => web::simple(w, "404 Not Found", "").await,
            },
        }
    }

    /// The playlist, starting the pipeline (and waiting for its first segments) if needed.
    async fn playlist(&self) -> Option<String> {
        let mut segments = self.inner.segments.subscribe();
        self.watching();
        let ready = |hls: &Hls| {
            let st = hls.inner.state.lock().unwrap();
            (st.playlist.len() >= START_SEGMENTS).then(|| st.playlist.render())
        };
        let deadline = tokio::time::Instant::now() + START_TIMEOUT;
        loop {
            if let Some(m) = ready(self) {
                return Some(m);
            }
            match tokio::time::timeout_at(deadline, segments.changed()).await {
                Ok(Ok(())) => {}
                _ => {
                    // Serve what there is rather than nothing, if anything.
                    let st = self.inner.state.lock().unwrap();
                    return (!st.playlist.is_empty()).then(|| st.playlist.render());
                }
            }
        }
    }

    fn segment(&self, seq: u64) -> Option<Bytes> {
        self.watching();
        self.inner.state.lock().unwrap().playlist.get(seq)
    }

    /// Someone is watching: note the time and make sure the pipeline runs.
    fn watching(&self) {
        let mut st = self.inner.state.lock().unwrap();
        st.last_request = Instant::now();
        if st.pipeline.as_ref().is_some_and(|p| !p.thread.is_finished()) {
            return;
        }
        if st.last_start.is_some_and(|t| t.elapsed() < RESTART_GAP) {
            return; // the last one just failed; don't spin
        }
        if let Some(old) = st.pipeline.take() {
            let _ = old.thread.join(); // already finished
        }
        st.playlist.clear();
        st.last_start = Some(Instant::now());
        let stop = Arc::new(AtomicBool::new(false));
        let inner = self.inner.clone();
        let flag = stop.clone();
        let thread = std::thread::Builder::new().name("hls".into()).spawn(move || {
            info!("tv: stream starting");
            inner.status.set_tv_running(true);
            match run(&inner, &flag) {
                Ok(()) => info!("tv: stream stopped"),
                Err(e) => error!("tv: stream failed: {e:#}"),
            }
            inner.status.set_tv_running(false);
        });
        match thread {
            Ok(thread) => st.pipeline = Some(Pipeline { stop, thread }),
            Err(e) => error!("tv: spawning the stream thread: {e}"),
        }
    }

    async fn stop_when_idle(self) {
        let mut tick = tokio::time::interval(Duration::from_secs(5));
        loop {
            tick.tick().await;
            self.inner.status.tv_prune(IDLE_STOP);
            let pipeline = {
                let mut st = self.inner.state.lock().unwrap();
                if st.pipeline.is_none() || st.last_request.elapsed() < IDLE_STOP {
                    continue;
                }
                info!("tv: nobody watching for {} s", IDLE_STOP.as_secs());
                st.playlist.clear();
                st.pipeline.take()
            };
            if let Some(p) = pipeline {
                stop_pipeline(p).await;
            }
        }
    }
}

/// A Host header we can put back into a URL: a name or IP (v6 in brackets) and maybe a port.
fn valid_host(h: &str) -> bool {
    !h.is_empty() && h.len() <= 255 && h.bytes().all(|b| b.is_ascii_alphanumeric() || b".-:[]".contains(&b))
}

async fn stop_pipeline(p: Pipeline) {
    p.stop.store(true, Ordering::Relaxed);
    let _ = tokio::task::spawn_blocking(move || p.thread.join()).await;
}

/// The pipeline thread: a frame every 1/fps (the newest captured one), audio drained between
/// frames, segments published as they complete. Returns when `stop` is set.
fn run(inner: &Inner, stop: &AtomicBool) -> anyhow::Result<()> {
    let cfg = inner.cfg;
    let fps = cfg.fps as u64;
    let start = Instant::now();
    let (tx, rx) = mpsc::channel();
    // Without audio the stream still works (the track carries silence).
    let audio = AudioCapture::start(tx).map_err(|e| warn!("tv: no audio: {e:#}")).ok();
    let mut track = AudioTrack::new(SAMPLE_RATE, cfg.audio_bitrate)?;
    let mut encoder = Encoder::new(
        &inner.gpu,
        EncoderConfig::Quality { cq: cfg.cq, max_bitrate: cfg.max_bitrate, fps: cfg.fps },
        Duration::MAX, // IDRs come from the segment grid below
    );
    let mut segmenter = Segmenter::new(SEGMENT_SECS as i64 * CLOCK);
    let gop = fps * SEGMENT_SECS;

    let mut next = 0u64; // frame index on the fps grid
    let mut stats = Stats::new();
    while !stop.load(Ordering::Relaxed) {
        let due = start + Duration::from_nanos(next * 1_000_000_000 / fps);
        if let Some(wait) = due.checked_duration_since(Instant::now()) {
            std::thread::sleep(wait);
        }
        let now = start.elapsed();
        // Late (a slow encode): skip to the current slot rather than bursting to catch up.
        let idx = next.max((now.as_nanos() * fps as u128 / 1_000_000_000) as u64);
        next = idx + 1;

        while let Ok(chunk) = rx.try_recv() {
            let at = chunk.received.saturating_duration_since(start);
            for (pts, frame) in track.push(&chunk.samples, at)? {
                segmenter.audio(pts, &frame);
            }
        }
        for (pts, frame) in track.fill(now)? {
            segmenter.audio(pts, &frame);
        }

        let Some(frame) = inner.gpu.lock_latest() else { continue }; // nothing captured yet
        // An IDR in the first frame of each segment-long window of the grid (also when that
        // exact slot was skipped).
        let key = stats.frames == 0 || idx / gop != stats.last_idx / gop;
        let packet = encoder.encode(&frame, key)?;
        drop(frame);
        stats.frame(idx, packet.data.len(), packet.encode_ms);
        let pts = (idx * CLOCK as u64 / fps) as i64;
        if let Some(seg) = segmenter.video(pts, packet.keyframe, &packet.data) {
            let mut st = inner.state.lock().unwrap();
            let seq = st.playlist.push(seg);
            drop(st);
            inner.segments.send_modify(|n| *n += 1);
            debug!("tv: segment {seq}");
        }
        if stats.since.elapsed() >= LOG_EVERY {
            stats.log(&track);
        }
    }
    if let Some(a) = audio {
        a.stop();
    }
    Ok(())
}

struct Stats {
    frames: u64,
    last_idx: u64,
    since: Instant,
    window_frames: u64,
    bytes: u64,
    encode_ms: f64,
    skipped: u64,
}

impl Stats {
    fn new() -> Self {
        Self { frames: 0, last_idx: 0, since: Instant::now(), window_frames: 0, bytes: 0, encode_ms: 0.0, skipped: 0 }
    }

    fn frame(&mut self, idx: u64, bytes: usize, encode_ms: f64) {
        if self.frames > 0 {
            self.skipped += idx - self.last_idx - 1;
        }
        self.frames += 1;
        self.last_idx = idx;
        self.window_frames += 1;
        self.bytes += bytes as u64;
        self.encode_ms += encode_ms;
    }

    fn log(&mut self, track: &AudioTrack) {
        let secs = self.since.elapsed().as_secs_f64();
        info!(
            "tv: {:.1} fps, {:.2} Mbit/s, encode {:.1} ms avg, {} frame slots skipped, audio: {} samples of silence added, {} dropped",
            self.window_frames as f64 / secs,
            self.bytes as f64 * 8.0 / secs / 1e6,
            self.encode_ms / self.window_frames.max(1) as f64,
            self.skipped,
            track.inserted,
            track.dropped,
        );
        self.since = Instant::now();
        self.window_frames = 0;
        self.bytes = 0;
        self.encode_ms = 0.0;
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn host_header_check() {
        for ok in ["nox.home:8080", "192.168.1.11:8080", "[fe80::1]:8080", "nox"] {
            assert!(super::valid_host(ok), "{ok}");
        }
        for bad in ["", "a/b", "a b", "x\r\nEvil: 1", "évil"] {
            assert!(!super::valid_host(bad), "{bad:?}");
        }
    }
}
