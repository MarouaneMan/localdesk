#!/bin/sh
# Builds dist/localdesk_<version>_amd64.deb: both binaries (release), the Activities entry,
# make-cert.sh and the license. Version from meson.build.
#
#   scripts/make-deb.sh
#   sudo apt install ./dist/localdesk_<version>_amd64.deb
#
# Needs the build dependencies from docs/TECHNICAL.md, plus dpkg-deb. The NVIDIA driver
# (libcuda, libnvidia-encode) can't be a dependency: it comes with the driver, not a fixed
# package. FFmpeg (the encoder without NVIDIA) is opened at runtime: a Recommends, so a plain
# install gets it while NVIDIA users can leave it out.
set -e
cd "$(dirname "$0")/.."
VERSION=$(sed -n "s/^  version: '\(.*\)',/\1/p" meson.build | head -n 1)
ARCH=$(dpkg --print-architecture)
MAINTAINER=$(git log -1 --format='%an <%ae>')
OUT=dist/localdesk_${VERSION}_${ARCH}.deb
BUILD=build-deb
ROOT=$BUILD/deb/localdesk

[ -d "$BUILD" ] || meson setup "$BUILD" --buildtype=release
meson compile -C "$BUILD" localdesk localdesk-tray

rm -rf "$ROOT"
install -Dm755 "$BUILD/localdesk" "$ROOT/usr/bin/localdesk"
install -Dm755 "$BUILD/localdesk-tray" "$ROOT/usr/bin/localdesk-tray"
strip --strip-unneeded "$ROOT/usr/bin/localdesk" "$ROOT/usr/bin/localdesk-tray"
install -Dm755 scripts/make-cert.sh "$ROOT/usr/share/localdesk/make-cert.sh"
install -Dm644 LICENSE "$ROOT/usr/share/doc/localdesk/copyright"
install -Dm644 README.md "$ROOT/usr/share/doc/localdesk/README.md"
# Debian wants a changelog; the real history is the git log.
printf 'localdesk (%s) unstable; urgency=medium\n\n  * Release %s, see https://github.com/MarouaneMan/localdesk/releases\n\n -- %s  %s\n' \
  "$VERSION" "$VERSION" "$MAINTAINER" "$(git log -1 --format=%aD)" | gzip -9n > "$ROOT/usr/share/doc/localdesk/changelog.gz"
chmod 644 "$ROOT/usr/share/doc/localdesk/changelog.gz"
install -d "$ROOT/usr/share/applications"
cat > "$ROOT/usr/share/applications/dev.localdesk.Tray.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=LocalDesk
Comment=Stream this screen to the phone and the TV
Exec=localdesk-tray
Icon=video-display
Terminal=false
Categories=Network;RemoteAccess;
StartupNotify=false
DESKTOP
chmod 644 "$ROOT/usr/share/applications/dev.localdesk.Tray.desktop"

install -d "$ROOT/DEBIAN"
umask 022
cat > "$ROOT/DEBIAN/control" <<CONTROL
Package: localdesk
Version: $VERSION
Architecture: $ARCH
Maintainer: $MAINTAINER
Installed-Size: $(du -sk "$ROOT/usr" | cut -f1)
Depends: libc6 (>= 2.39), libgcc-s1, libstdc++6 (>= 15), libegl1, libpipewire-0.3-0t64 (>= 0.3.75), libglib2.0-0t64, libgtk-4-1 (>= 4.14), libwayland-client0, libssl3t64 (>= 3.5), libngtcp2-16, libngtcp2-crypto-ossl0, libnghttp3-9, libfdk-aac2, openssl
Recommends: avahi-daemon, wl-clipboard, xdg-utils, libavcodec62, libswscale9
Suggests: va-driver-all
Section: net
Priority: optional
Homepage: https://github.com/MarouaneMan/localdesk
Description: stream the GNOME desktop to a phone browser and to the TV
 LocalDesk streams the screen of a GNOME (Wayland) desktop: to a phone's
 browser over WebSocket/WebTransport with touch control, and to TVs as HLS
 with sound. localdesk-tray starts and stops it from the top bar.
 .
 Encodes on NVIDIA GPUs with the proprietary driver (NVENC); otherwise with
 FFmpeg (libavcodec62): x264 on the CPU, or VAAPI on Intel/AMD. Run
 /usr/share/localdesk/make-cert.sh once, then trust ~/.config/localdesk/ca.crt
 on each phone.
CONTROL

mkdir -p dist
dpkg-deb --build --root-owner-group "$ROOT" "$OUT"
echo "$OUT"
