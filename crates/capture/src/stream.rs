//! The PipeWire stream, on its own thread. Offers DMA-BUF only (BGRx/BGRA with the modifiers
//! EGL can import), fixates the modifier when GNOME leaves the choice to us, and copies each
//! frame into a `gpu` slot (scaled to the slot size).

use std::cell::RefCell;
use std::os::fd::OwnedFd;
use std::rc::Rc;
use std::time::Instant;

use anyhow::{Result, anyhow, bail};
use gpu::{Dmabuf, Imported, Importer};
use libspa::buffer::{ChunkFlags, DataType};
use libspa::param::ParamType;
use libspa::param::video::{VideoFlags, VideoFormat, VideoInfoRaw};
use libspa::pod::Pod;
use pipewire as pw;
use tokio::sync::{oneshot, watch};
use tracing::{debug, info, warn};

use crate::params::{self, enum_format, modifier_choices, serialize};
use crate::{FrameInfo, StreamFormat};

pub struct Setup {
    pub fd: OwnedFd,
    pub node_id: u32,
    pub verbose: bool,
    pub size: crate::Size,
    pub frames: watch::Sender<Option<FrameInfo>>,
    pub format: watch::Sender<Option<StreamFormat>>,
    pub quit: pw::channel::Receiver<()>,
    pub ready: oneshot::Sender<gpu::Gpu>,
}

struct State {
    importer: Importer,
    info: VideoInfoRaw,
    streaming: bool, // a fixed DMA-BUF format was negotiated
    first_frame: bool,
    verbose: bool,
    frames: watch::Sender<Option<FrameInfo>>,
    format: watch::Sender<Option<StreamFormat>>,
    mainloop: pw::main_loop::MainLoopRc,
    error: Rc<RefCell<Option<anyhow::Error>>>,
}

impl State {
    fn fail(&mut self, e: anyhow::Error) {
        warn!("capture stopping: {e:#}");
        self.error.borrow_mut().get_or_insert(e);
        self.mainloop.quit();
    }
}

pub fn run(setup: Setup) -> Result<()> {
    // GL and CUDA contexts become current on this thread.
    let importer = Importer::open(
        setup.verbose,
        match setup.size {
            crate::Size::Native => None,
            crate::Size::Scaled(w, h) => Some((w, h)),
        },
    )?;
    let mut offers = Vec::new();
    for (fmt, drm) in [
        (VideoFormat::BGRx, gpu::DRM_FORMAT_XRGB8888),
        (VideoFormat::BGRA, gpu::DRM_FORMAT_ARGB8888),
    ] {
        let mods = importer.modifiers(drm)?;
        if setup.verbose {
            info!("EGL modifiers for {fmt:?}: {mods:x?}");
        }
        if !mods.is_empty() {
            offers.push((fmt, mods));
        }
    }
    if offers.is_empty() {
        bail!("EGL can't import any BGRx/BGRA modifier");
    }

    pw::init();
    let mainloop = pw::main_loop::MainLoopRc::new(None)?;
    let context = pw::context::ContextRc::new(&mainloop, None)?;
    let core = context.connect_fd_rc(setup.fd, None)?;
    let _quit = setup.quit.attach(mainloop.loop_(), {
        let mainloop = mainloop.clone();
        move |_| mainloop.quit()
    });

    let stream = pw::stream::StreamBox::new(
        &core,
        "screenshare-capture",
        pw::properties::properties! {
            *pw::keys::MEDIA_TYPE => "Video",
            *pw::keys::MEDIA_CATEGORY => "Capture",
            *pw::keys::MEDIA_ROLE => "Screen",
        },
    )?;

    let error = Rc::new(RefCell::new(None));
    let gpu = importer.gpu();
    let state = State {
        importer,
        info: VideoInfoRaw::default(),
        streaming: false,
        first_frame: true,
        verbose: setup.verbose,
        frames: setup.frames,
        format: setup.format,
        mainloop: mainloop.clone(),
        error: error.clone(),
    };
    let _listener = stream
        .add_local_listener_with_user_data(state)
        .state_changed(|_, st, old, new| {
            debug!("stream state {old:?} -> {new:?}");
            if let pw::stream::StreamState::Error(msg) = new {
                st.fail(anyhow!("PipeWire stream error: {msg}"));
            }
        })
        .param_changed(on_param_changed)
        .remove_buffer(|_, st, buf| {
            // fd numbers get reused by later buffers; drop our cached import.
            if let Some(fd) = unsafe { first_fd(buf) } {
                st.importer.forget(fd);
            }
        })
        .process(on_process)
        .register()?;

    let pods: Vec<Vec<u8>> = offers
        .iter()
        .map(|(fmt, mods)| serialize(&enum_format(*fmt, mods, None)))
        .collect();
    let mut params: Vec<&Pod> = pods.iter().map(|b| Pod::from_bytes(b).unwrap()).collect();
    stream.connect(
        libspa::utils::Direction::Input,
        Some(setup.node_id),
        pw::stream::StreamFlags::AUTOCONNECT,
        &mut params,
    )?;

    if setup.ready.send(gpu).is_err() {
        return Ok(()); // Capture::start was dropped
    }
    mainloop.run();
    let _ = stream.disconnect();
    match error.borrow_mut().take() {
        Some(e) => Err(e),
        None => Ok(()),
    }
}

/// fd of the first data plane of a raw pw_buffer.
unsafe fn first_fd(buf: *mut pw::sys::pw_buffer) -> Option<i32> {
    unsafe {
        let spa = buf.as_ref()?.buffer.as_ref()?;
        if spa.n_datas == 0 || spa.datas.is_null() {
            return None;
        }
        let d = &*spa.datas;
        (d.type_ == libspa::sys::SPA_DATA_DmaBuf).then_some(d.fd as i32)
    }
}

fn on_param_changed(stream: &pw::stream::Stream, st: &mut State, id: u32, param: Option<&Pod>) {
    let Some(param) = param else { return };
    if id != ParamType::Format.as_raw() {
        return;
    }
    if st.info.parse(param).is_err() {
        st.fail(anyhow!("could not parse the negotiated format"));
        return;
    }
    let info = st.info;
    if !info.flags().contains(VideoFlags::MODIFIER) {
        st.fail(anyhow!(
            "GNOME negotiated a format without DMA-BUF modifier"
        ));
        return;
    }

    if info
        .flags()
        .contains(VideoFlags::MODIFIER_FIXATION_REQUIRED)
    {
        // GNOME left the choice to us: offer only one modifier, then a new Format arrives.
        // The list keeps our (EGL's) order, so the first is EGL's first choice.
        let choices = modifier_choices(param);
        let Some(&m) = choices.first() else {
            st.fail(anyhow!(
                "modifier fixation required but no choices in the format"
            ));
            return;
        };
        if st.verbose {
            info!("fixating modifier {m:#018x} (choices {choices:x?})");
        }
        let pod = serialize(&enum_format(info.format(), &[m], Some(info.size())));
        if let Err(e) = stream.update_params(&mut [Pod::from_bytes(&pod).unwrap()]) {
            st.fail(anyhow!("update_params (modifier): {e}"));
        }
        return;
    }

    let fmt = StreamFormat {
        format: format!("{:?}", info.format()),
        width: info.size().width,
        height: info.size().height,
        modifier: info.modifier(),
        max_fps: info.max_framerate().num as f64 / info.max_framerate().denom.max(1) as f64,
    };
    info!(
        "negotiated {} {}x{} modifier {:#018x}, max {:.2} fps",
        fmt.format, fmt.width, fmt.height, fmt.modifier, fmt.max_fps
    );
    st.format.send_replace(Some(fmt));
    st.streaming = true;

    let buffers = params::dmabuf_buffers();
    let mut params = [Pod::from_bytes(&buffers).unwrap()];
    if let Err(e) = stream.update_params(&mut params) {
        st.fail(anyhow!("update_params (buffers): {e}"));
    }
}

fn on_process(stream: &pw::stream::Stream, st: &mut State) {
    // Keep only the newest buffer; older ones go straight back to GNOME.
    let mut newest = None;
    while let Some(b) = stream.dequeue_buffer() {
        newest = Some(b);
    }
    let Some(mut buffer) = newest else { return };
    if !st.streaming {
        return;
    }
    let datas = buffer.datas_mut();
    let Some(d0) = datas.first() else { return };
    if d0.type_() != DataType::DmaBuf {
        st.fail(anyhow!("got a {:?} buffer, expected DMA-BUF", d0.type_()));
        return;
    }
    if d0.chunk().flags().contains(ChunkFlags::CORRUPTED) || d0.chunk().size() == 0 {
        return;
    }

    let mut buf = Dmabuf {
        n_planes: datas.len().min(gpu::MAX_PLANES) as i32,
        width: st.info.size().width,
        height: st.info.size().height,
        fourcc: match st.info.format() {
            VideoFormat::BGRA => gpu::DRM_FORMAT_ARGB8888,
            _ => gpu::DRM_FORMAT_XRGB8888,
        },
        modifier: st.info.modifier(),
        ..Default::default()
    };
    for (i, d) in datas.iter().take(gpu::MAX_PLANES).enumerate() {
        buf.fd[i] = d.fd();
        buf.offset[i] = d.chunk().offset();
        buf.stride[i] = d.chunk().stride() as u32;
    }
    if st.first_frame && st.verbose {
        info!(
            "first buffer: {} plane(s), stride {}, offset {}",
            buf.n_planes, buf.stride[0], buf.offset[0]
        );
    }
    st.first_frame = false;

    match st.importer.import(&buf) {
        Ok(Imported::Slot {
            slot,
            seq,
            width,
            height,
        }) => {
            st.frames.send_replace(Some(FrameInfo {
                slot,
                seq,
                width,
                height,
                captured_at: Instant::now(),
            }));
        }
        Ok(Imported::Busy) => debug!("all slots held by readers, frame dropped"),
        Err(e) => st.fail(e),
    }
    // `buffer` drops here and goes back to GNOME; the GL copy has finished.
}
