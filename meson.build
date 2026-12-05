project(
  'localdesk',
  ['c', 'cpp'],
  version: '0.2.0',
  license: 'MIT',
  meson_version: '>= 1.3.0',
  default_options: [
    'cpp_std=c++23',
    'c_std=gnu11',
    'warning_level=2',
    'buildtype=release',
    'b_ndebug=if-release',
  ],
)

cc = meson.get_compiler('c')
cxx = meson.get_compiler('cpp')
add_project_arguments('-Wno-missing-field-initializers', language: ['c', 'cpp'])

threads = dependency('threads')
openssl = dependency('openssl', version: '>= 3.5')
ngtcp2 = dependency('libngtcp2', version: '>= 1.12')
ngtcp2_crypto = dependency('libngtcp2_crypto_ossl')
nghttp3 = dependency('libnghttp3')
fdk_aac = dependency('fdk-aac')
json = dependency('nlohmann_json')
cli11 = dependency('CLI11')
gio = dependency('gio-2.0')
gio_unix = dependency('gio-unix-2.0')
pipewire = dependency('libpipewire-0.3')
egl = dependency('egl')
gtk = dependency('gtk4')
pixbuf = dependency('gdk-pixbuf-2.0')
wayland_client = dependency('wayland-client')
wayland_scanner = find_program('wayland-scanner')

# CUDA headers (toolkit). nvEncodeAPI.h comes from libffmpeg-nvenc-dev (/usr/include/ffnvcodec).
# The driver's libcuda.so.1 and libnvidia-encode.so.1 are opened at runtime with dlopen, so the
# binary also starts on PCs without NVIDIA.
cuda_toolkit = get_option('cuda-toolkit')
cuda_inc = include_directories(cuda_toolkit / 'include')
libdl = cc.find_library('dl')
# FFmpeg's headers only (libavcodec-dev, libavutil-dev, libswscale-dev): the libraries are
# opened at runtime, by the sonames of these headers' major versions.
ffmpeg_headers = [
  dependency('libavcodec', version: '>= 62').partial_dependency(compile_args: true, includes: true),
  dependency('libavutil').partial_dependency(compile_args: true, includes: true),
  dependency('libswscale').partial_dependency(compile_args: true, includes: true),
]

inc = include_directories('src')

# ---- libraries ----

common = static_library(
  'common',
  'src/common/fd.cpp',
  'src/common/log.cpp',
  'src/common/util.cpp',
  'src/proto/proto.cpp',
  'src/proto/status.cpp',
  'src/h264/h264.cpp',
  include_directories: inc,
  dependencies: [json, threads],
)
common_dep = declare_dependency(link_with: common, include_directories: inc, dependencies: [json, threads])

hls = static_library(
  'hls',
  'src/hls/aac.cpp',
  'src/hls/audio.cpp',
  'src/hls/ts.cpp',
  'src/hls/segment.cpp',
  dependencies: [common_dep, fdk_aac],
)
hls_dep = declare_dependency(link_with: hls, dependencies: [common_dep, fdk_aac])

transport = static_library(
  'transport',
  'src/transport/http.cpp',
  'src/transport/tls.cpp',
  'src/transport/ws.cpp',
  'src/transport/wt.cpp',
  'src/transport/transport.cpp',
  dependencies: [common_dep, openssl, ngtcp2, ngtcp2_crypto, nghttp3],
)
transport_dep = declare_dependency(link_with: transport, dependencies: [common_dep, openssl, ngtcp2, ngtcp2_crypto, nghttp3])

# The C side of the GPU path is compiled strictly.
gpu_c = static_library(
  'gpu_c',
  'src/gpu/gpu.c',
  'src/gpu/enc.c',
  'src/gpu/cuda_dl.c',
  include_directories: cuda_inc,
  c_args: ['-Werror', '-Wno-unused-parameter'],
  dependencies: [egl],
)
gpu = static_library(
  'gpu',
  'src/gpu/gpu.cpp',
  include_directories: [inc, cuda_inc],
  link_with: gpu_c,
  dependencies: [common_dep, egl, libdl],
)
gpu_dep = declare_dependency(link_with: gpu, include_directories: cuda_inc, dependencies: [common_dep, egl, libdl])

# Frame slots in memory and the FFmpeg encoders (VAAPI, x264), plus the choice of encoder.
video = static_library(
  'video',
  'src/ffmpeg/lib.cpp',
  'src/ffmpeg/slots.cpp',
  'src/ffmpeg/encoder.cpp',
  'src/video/video.cpp',
  dependencies: [gpu_dep, ffmpeg_headers],
)
video_dep = declare_dependency(link_with: video, dependencies: [gpu_dep, ffmpeg_headers])

capture = static_library(
  'capture',
  'src/capture/capture.cpp',
  'src/capture/portal.cpp',
  'src/capture/stream.cpp',
  'src/capture/params.c',
  'src/capture/audio.cpp',
  include_directories: inc,
  # spa's inline helpers trip these in C++.
  cpp_args: ['-Wno-missing-field-initializers', '-Wno-pedantic'],
  c_args: ['-Wno-missing-field-initializers'],
  dependencies: [video_dep, gio, gio_unix, pipewire, openssl],
)
capture_dep = declare_dependency(link_with: capture, dependencies: [video_dep, gio, gio_unix, pipewire, openssl])

# ---- the web client, built and embedded ----

web_assets = custom_target(
  'web_assets',
  output: ['web_assets.cpp', 'web_assets.S'],
  command: [find_program('python3'), files('scripts/embed_web.py'), meson.project_source_root() / 'web', '@OUTDIR@', '@OUTPUT0@', '@OUTPUT1@'],
  build_always_stale: true,
  console: true,
)

# ---- binaries ----

executable(
  'localdesk',
  'src/server/main.cpp',
  'src/server/source.cpp',
  'src/server/web.cpp',
  'src/server/status.cpp',
  'src/server/hls_server.cpp',
  'src/server/power.cpp',
  web_assets,
  dependencies: [transport_dep, hls_dep, capture_dep, cli11, gio],
  install: true,
)

gtk_shell = custom_target(
  'gtk-shell-client',
  input: 'src/tray/protocols/gtk-shell.xml',
  output: ['gtk-shell-client-protocol.h', 'gtk-shell-protocol.c'],
  command: [
    find_program('sh'), '-c',
    '"$1" client-header "$2" "$3" && "$1" private-code "$2" "$4"', 'sh',
    wayland_scanner, '@INPUT@', '@OUTPUT0@', '@OUTPUT1@',
  ],
)

tray_lib = static_library(
  'tray',
  'src/tray/hub.cpp',
  'src/tray/icon.cpp',
  'src/tray/supervisor.cpp',
  dependencies: [common_dep, gio, gio_unix],
)
tray_dep = declare_dependency(link_with: tray_lib, dependencies: [common_dep, gio, gio_unix])

executable(
  'localdesk-tray',
  'src/tray/main.cpp',
  'src/tray/sni.cpp',
  'src/tray/window.cpp',
  'src/tray/desktop.cpp',
  'src/tray/startup.cpp',
  'src/tray/demo.cpp',
  gtk_shell,
  dependencies: [tray_dep, gtk, wayland_client],
  install: true,
)

# ---- tools (development) ----

executable('h264-split', 'tools/split.cpp', dependencies: common_dep)
executable('hls-mux', 'tools/mux.cpp', dependencies: hls_dep)
executable('grab', 'tools/grab.cpp', dependencies: [capture_dep, cli11, pixbuf])
executable('encode', 'tools/encode.cpp', dependencies: [capture_dep, cli11, pixbuf])
executable('audio', 'tools/audio.cpp', dependencies: [capture_dep, cli11])

# ---- tests ----

test_exe = executable(
  'tests',
  'tests/main.cpp',
  'tests/test_proto.cpp',
  'tests/test_hls.cpp',
  'tests/test_http.cpp',
  'tests/test_status.cpp',
  'tests/test_sync.cpp',
  'tests/test_tray.cpp',
  'src/server/status.cpp',
  'src/server/web.cpp',
  web_assets,
  dependencies: [hls_dep, tray_dep, transport_dep],
)
test('unit', test_exe, timeout: 120)
