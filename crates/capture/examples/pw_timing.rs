//! Bare PipeWire timing: when do GNOME's frames land? No EGL, no CUDA, no copy. Each buffer
//! is handed back as soon as it arrives.
//!
//! cargo run --release -p capture --example pw_timing -- [--seconds 10] [--modifier 0x...] [--format bgrx|bgra]
//!
//! Same portal session and DMA-BUF offer as `grab`, but with the modifiers hard-coded (the
//! ones EGL reports on the RTX 3070), so nothing GPU-side is opened.

use std::cell::RefCell;
use std::rc::Rc;
use std::time::{Duration, Instant};

use anyhow::Result;
use capture::params;
use capture::portal::Portal;
use clap::Parser;
use libspa::param::ParamType;
use libspa::param::video::{VideoFlags, VideoFormat, VideoInfoRaw};
use libspa::pod::Pod;
use pipewire as pw;

#[derive(Parser)]
struct Args {
    #[arg(long, default_value_t = 10)]
    seconds: u64,
    /// Offer only this modifier (hex, e.g. 0x0300000000e08014) instead of the full list.
    #[arg(long, value_parser = parse_hex)]
    modifier: Option<u64>,
    /// Offer only this format: bgrx or bgra (default: both, BGRx first).
    #[arg(long)]
    format: Option<String>,
}

fn parse_hex(s: &str) -> Result<u64, std::num::ParseIntError> {
    u64::from_str_radix(s.trim_start_matches("0x"), 16)
}

const NVIDIA_MODIFIERS: [u64; 12] = [
    0x0300000000606010,
    0x0300000000606011,
    0x0300000000606012,
    0x0300000000606013,
    0x0300000000606014,
    0x0300000000606015,
    0x0300000000e08010,
    0x0300000000e08011,
    0x0300000000e08012,
    0x0300000000e08013,
    0x0300000000e08014,
    0x0300000000e08015,
];

/// Interval buckets in ms, relative to a 59.95 Hz refresh (16.7 ms).
const BUCKETS: [(f64, &str); 5] = [
    (12.0, "<12"),
    (21.0, "12-21"),
    (29.0, "21-29"),
    (38.0, "29-38"),
    (f64::INFINITY, ">38"),
];

#[derive(Default)]
struct Stats {
    frames: u32,
    callbacks: u32,
    max_per_callback: u32,
    interval_sum: f64,
    interval_max: f64,
    buckets: [u32; 5],
}

impl Stats {
    fn add(&mut self, interval_ms: Option<f64>, buffers: u32) {
        self.callbacks += 1;
        self.frames += buffers;
        self.max_per_callback = self.max_per_callback.max(buffers);
        if let Some(i) = interval_ms {
            self.interval_sum += i;
            self.interval_max = self.interval_max.max(i);
            let b = BUCKETS.iter().position(|(limit, _)| i < *limit).unwrap();
            self.buckets[b] += 1;
        }
    }

    fn print(&self, label: &str, secs: f64) {
        let buckets: Vec<String> = BUCKETS
            .iter()
            .zip(self.buckets)
            .map(|((_, name), n)| format!("{name}:{n}"))
            .collect();
        println!(
            "{label}: {:5.1} fps | interval {:5.1} avg / {:5.1} max ms | ms buckets {} | max {} buffer(s) per callback",
            self.frames as f64 / secs,
            self.interval_sum / self.callbacks.saturating_sub(1).max(1) as f64,
            self.interval_max,
            buckets.join(" "),
            self.max_per_callback,
        );
    }
}

struct State {
    info: VideoInfoRaw,
    streaming: bool,
    last: Option<Instant>,
    window: Stats,
    window_start: Instant,
    total: Rc<RefCell<Stats>>,
}

#[tokio::main]
async fn main() -> Result<()> {
    let args = Args::parse();
    let portal = Portal::open(false).await?;
    let fd = portal.pipewire_fd().await?;
    let node_id = portal.node_id;
    let seconds = args.seconds;
    let mods: Vec<u64> = match args.modifier {
        Some(m) => vec![m],
        None => NVIDIA_MODIFIERS.to_vec(),
    };
    let formats = match args.format.as_deref() {
        Some("bgrx") => vec![VideoFormat::BGRx],
        Some("bgra") => vec![VideoFormat::BGRA],
        Some(other) => anyhow::bail!("unknown format {other}"),
        None => vec![VideoFormat::BGRx, VideoFormat::BGRA],
    };

    let result = tokio::task::spawn_blocking(move || -> Result<()> {
        pw::init();
        let mainloop = pw::main_loop::MainLoopRc::new(None)?;
        let context = pw::context::ContextRc::new(&mainloop, None)?;
        let core = context.connect_fd_rc(fd, None)?;
        let stream = pw::stream::StreamBox::new(
            &core,
            "screenshare-pw-timing",
            pw::properties::properties! {
                *pw::keys::MEDIA_TYPE => "Video",
                *pw::keys::MEDIA_CATEGORY => "Capture",
                *pw::keys::MEDIA_ROLE => "Screen",
            },
        )?;

        let total = Rc::new(RefCell::new(Stats::default()));
        let state = State {
            info: VideoInfoRaw::default(),
            streaming: false,
            last: None,
            window: Stats::default(),
            window_start: Instant::now(),
            total: total.clone(),
        };
        let _listener = stream
            .add_local_listener_with_user_data(state)
            .param_changed(|stream, st, id, param| {
                let Some(param) = param else { return };
                if id != ParamType::Format.as_raw() || st.info.parse(param).is_err() {
                    return;
                }
                let info = st.info;
                if info
                    .flags()
                    .contains(VideoFlags::MODIFIER_FIXATION_REQUIRED)
                {
                    let m = params::modifier_choices(param)[0];
                    let pod = params::serialize(&params::enum_format(
                        info.format(),
                        &[m],
                        Some(info.size()),
                    ));
                    stream
                        .update_params(&mut [Pod::from_bytes(&pod).unwrap()])
                        .unwrap();
                    return;
                }
                println!(
                    "format: {:?} {}x{} modifier {:#018x}, GNOME max {}/{} fps",
                    info.format(),
                    info.size().width,
                    info.size().height,
                    info.modifier(),
                    info.max_framerate().num,
                    info.max_framerate().denom,
                );
                st.streaming = true;
                let buffers = params::dmabuf_buffers();
                stream
                    .update_params(&mut [Pod::from_bytes(&buffers).unwrap()])
                    .unwrap();
            })
            .process(|stream, st| {
                let now = Instant::now();
                let mut n = 0;
                while let Some(_buffer) = stream.dequeue_buffer() {
                    n += 1; // dropped right away: back to GNOME
                }
                if n == 0 || !st.streaming {
                    return;
                }
                let interval = st.last.map(|t| (now - t).as_secs_f64() * 1e3);
                st.last = Some(now);
                st.window.add(interval, n);
                st.total.borrow_mut().add(interval, n);
                let secs = st.window_start.elapsed().as_secs_f64();
                if secs >= 1.0 {
                    st.window.print("1s", secs);
                    st.window = Stats::default();
                    st.window_start = now;
                }
            })
            .register()?;

        let offers: Vec<(VideoFormat, Vec<u64>)> =
            formats.into_iter().map(|f| (f, mods.clone())).collect();
        let pods = params::offers(&offers);
        let mut pod_refs: Vec<&Pod> = pods.iter().map(|b| Pod::from_bytes(b).unwrap()).collect();
        stream.connect(
            libspa::utils::Direction::Input,
            Some(node_id),
            pw::stream::StreamFlags::AUTOCONNECT,
            &mut pod_refs,
        )?;

        let timer = mainloop.loop_().add_timer({
            let mainloop = mainloop.clone();
            move |_| mainloop.quit()
        });
        timer
            .update_timer(Some(Duration::from_secs(seconds)), None)
            .into_result()?;
        let start = Instant::now();
        mainloop.run();
        total.borrow().print("total", start.elapsed().as_secs_f64());
        Ok(())
    })
    .await?;
    portal.close().await;
    result
}
