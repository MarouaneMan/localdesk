# LocalDesk

Use your Linux PC from your phone, and watch it on your TV, over your home Wi-Fi.

![Status and logs window](docs/tray-window.png)

![Tray icon states: stopped, starting, running, 1 phone, 2 TVs, 10+ viewers, failed](docs/tray-icons.png)

- **On your phone:** open a web page and you see your desktop live. Your phone works like a
  laptop trackpad: move the pointer, tap to click, pinch to zoom. No app to install.
- **On your TV:** the same screen **with sound**, in any TV or IPTV app that plays a link.
- **In the top bar:** an icon to start and stop it, and to see who's watching.

Everything stays on your network: no account, no cloud, nothing sent outside your home.

## What you need

- A Linux PC with **GNOME** (Ubuntu's default desktop). With an **NVIDIA graphics card**
  (and its proprietary driver) the video is encoded on the card and costs almost no CPU.
  Without one, LocalDesk encodes on the processor with FFmpeg's x264 (installed with the
  package): about one core at 1080p; `--size 1280x720` halves that. Intel/AMD hardware
  encoding (VAAPI) can be picked in the tray menu.
- **Ubuntu 26.04** or newer for the ready-made package.
- A phone with a recent browser. Tested on iPhone; Android with Chrome should work but is
  untested.
- The phone, the TV and the PC on the same home network.

## Install

1. Download `localdesk_<version>_amd64.deb` from the
   [releases](https://github.com/MarouaneMan/localdesk/releases) and install it:

   ```sh
   sudo apt install ./localdesk_*_amd64.deb
   ```

2. Create the security certificate (once):

   ```sh
   /usr/share/localdesk/make-cert.sh
   ```

3. **Let your phone trust it (once per phone).** Browsers only allow a live video page over a
   secure connection, so the phone needs to trust your PC. Send
   `~/.config/localdesk/ca.crt` to the phone (AirDrop, email, …) and open it. On iPhone, then:
   - Settings → General → VPN & Device Management → install the profile.
   - Settings → General → About → Certificate Trust Settings → turn it on.

## Getting started

1. Open **LocalDesk** from Activities (the app grid). An icon appears in the top bar.
2. Click it, then **Start**. The first time, GNOME asks which screen to share and whether to
   allow remote control. It remembers your answer.
3. On your phone, open `https://<your-pc-name>.local:8443`. The tray's **Open the page** shows
   the exact address.

### Using it from the phone

| Gesture | What it does |
|---|---|
| Slide one finger | Moves the pointer |
| Tap | Left click |
| Long press (half a second) | Right click |
| Pinch | Zooms in and out; the view follows the pointer |
| Two fingers | Moves around while zoomed in |

The **stats** button shows frame rate and delay. The **suspend** button puts the PC to sleep
(it asks first). The phone's screen stays on while the page is open, and the page reconnects
by itself if LocalDesk restarts.

### Watching on the TV

In an IPTV app on the TV (or any player that takes a link), add:

```
http://<your-pc-ip>:8080/tv.m3u
```

- Use the PC's **IP address** (like `192.168.1.20`): most TVs can't find `.local` names. A
  fixed address for the PC in your router keeps it working.
- The picture runs ~4–6 seconds behind the PC, like any live TV stream. Fine for videos and
  sports, not for using the PC.
- The stream only runs while someone watches.
- The tray's **Copy the TV link** copies the address.

### The top bar icon

| Color | Meaning |
|---|---|
| Grey | Stopped |
| Yellow | Starting or stopping |
| Green | Running, nobody connected |
| Blue | A phone is connected |
| Orange | A TV is watching |
| Red | Something went wrong (see **Status and logs…**) |

A number on the icon counts viewers. The menu can also start LocalDesk when you log in.

The menu and the window's **Settings** also set what the tray starts LocalDesk with; a change
restarts it (phones reconnect by themselves, and GNOME doesn't ask again):

- **Encoder:** Automatic (the NVIDIA card if there is one, else the processor), Hardware
  NVENC (NVIDIA), Hardware VAAPI (Intel/AMD) or Software x264. The ones that don't
  work on this PC are greyed out (the window's tooltip and the log say why).
- **Phone bitrate:** 8 Mbit/s (weak Wi-Fi), 16 or 25 Mbit/s.

They're kept in `~/.config/localdesk/tray.conf`. LocalDesk started from a terminal uses its
own options instead.
**Status and logs…** (or a double click) opens the window above.

## Options

Most people never need these. Run `localdesk` from a terminal with:

```sh
localdesk --view-only            # the phone can watch but not control the PC
localdesk --hls-fps 50           # TV stream at 50 fps (better for European football)
localdesk --hls-port 0           # no TV stream
localdesk --bitrate 8000000      # less bandwidth for the phone (default 16 Mbit/s)
localdesk --size 1280x720        # smaller picture: less CPU without NVIDIA
localdesk --encoder x264         # nvenc, vaapi or x264 (default auto: nvenc if it works, else x264)
localdesk --help                 # everything else
```

## Problems?

- **The phone shows a security warning, or the page never loads:** the phone doesn't trust
  the certificate yet. Repeat step 3 of Install.
- **The TV can't find the PC:** use the PC's IP address, not `<name>.local`.
- **GNOME asks to share the screen every time, or you want to share another screen:** delete
  `~/.local/state/localdesk/restore_token_remote` and start again.
- **The phone picture lags or stutters on Wi-Fi:** Ubuntu turns on Wi-Fi power saving, which
  adds delay. Turning it off helps a lot:

  ```sh
  printf '[connection]\nwifi.powersave = 2\n' | sudo tee /etc/NetworkManager/conf.d/wifi-powersave-off.conf
  sudo systemctl restart NetworkManager
  ```

- **"no H.264 encoder works on this PC":** the message lists why each one failed. Without an
  NVIDIA card, install FFmpeg's libraries: `sudo apt install libavcodec62 libswscale9`. For
  Intel/AMD hardware encoding also install `va-driver-all`.
- **Laptop with Intel/AMD graphics and an NVIDIA card: no picture, or an error once you
  accept the screen sharing:** the screen may live on the Intel/AMD graphics, where the NVIDIA
  encoder can't always read it. Pick **Software x264** in the tray's Encoder menu (or run
  `localdesk --encoder x264`).
- **Anything else:** the log is in **Status and logs…**, and in
  `~/.local/state/localdesk/localdesk.log`.

## For developers

How it works, building from source and the code layout: [docs/TECHNICAL.md](docs/TECHNICAL.md).

## License

MIT, see [LICENSE](LICENSE).
