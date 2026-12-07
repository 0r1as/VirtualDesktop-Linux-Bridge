# Virtual Desktop Streamer Linux Bridge (`vdlinux`)

> **Disclaimer:** This is an **unofficial, independent, open-source community compatibility bridge** and is not affiliated with, endorsed by, or supported by Virtual Desktop, Inc. No proprietary Virtual Desktop files or binaries are included or redistributed — users must supply their own official, unmodified `VirtualDesktop.Streamer.Setup.exe` from [vrdesktop.net](https://www.vrdesktop.net/) and a legitimately purchased headset client app.

An open-source Linux compatibility bridge that runs the **official, unmodified** Windows **Virtual Desktop Streamer** on Linux (Wine + DXVK) with native Linux Wayland desktop capture, PipeWire audio, `/dev/uinput` input, VA-API hardware video encoding, and a native Linux SteamVR DirectMode driver.

---

## Current Environment Support

| Subsystem | Current Requirement | Notes |
| --- | --- | --- |
| **Display server** | **KDE Plasma 6 (Wayland)** | Screen capture uses standard `xdg-desktop-portal` ScreenCast + PipeWire (works on any portal-capable Wayland desktop), while multi-monitor layout discovery currently parses `kscreen-doctor -o` (KDE-specific). |
| **Audio** | **PipeWire** | Creates a `vdlinux_audio` null sink and automatically switches/restores the default sink when a headset connects/disconnects. |
| **Input** | **Linux `/dev/uinput`** | Compositor-agnostic virtual pointer + keyboard (multi-monitor laser pointer, mouse, scroll, VR keyboard). |
| **GPU Video Encode** | **AMD GPU (AMF shim + VA-API)** | Uses a Wine `libVirtualDesktopAMF` shim feeding FFmpeg `h264_vaapi` / `hevc_vaapi` / `av1_vaapi` via `/dev/dri/renderD*` (tested on AMD Radeon RX 7900 XTX / RADV, Wine 11.23 + DXVK). NVIDIA NVENC is not yet supported. |
| **VR Runtime** | **Native Linux SteamVR** | `driver_vdlinux.so` integrates directly with Linux SteamVR (native Vulkan, OpenGL, and Proton/DXVK games). |
| **Headsets** | Quest 1 / 2 / Pro / 3 / 3S, Pico 4 / 4 Ultra | Controller models and device names are selected dynamically from Virtual Desktop's reported `HmdModel`. |

---

## Architecture

1. **`VdLinux.WineBridge.exe` + `VdLinuxSteamOpen.exe`** ([bridge/VdLinux.WineBridge/](bridge/VdLinux.WineBridge/)): Runs inside the Wine prefix and implements Virtual Desktop's WCF named pipes (`IServiceManager`, `IVirtualMonitor`, `IAudioService`, `IInputInjection`, `IMonitorDuplication`), `VirtualDesktop.Oculus.DriverData` VR IPC, and Steam/SteamVR launch hooks.
2. **`libVirtualDesktopAMF` shim** ([bridge/libVirtualDesktopAMF/](bridge/libVirtualDesktopAMF/)): Wine PE DLL (`libvirtualdesktopamf.dll`) + Wine unixlib (`libvirtualdesktopamf.so`) that forwards AMF encoder calls across the Wine -> Linux boundary.
3. **`vdlinux-encoder` daemon** ([bridge/libVirtualDesktopAMF/](bridge/libVirtualDesktopAMF/)): Native Linux daemon owning `xdg-desktop-portal` + PipeWire capture, PipeWire audio routing, `/dev/uinput` input, VA-API encoding, and SteamVR game launching.
4. **`driver_vdlinux.so`** ([bridge/steamvr_driver/](bridge/steamvr_driver/)): Native Linux SteamVR DirectMode HMD + Touch controller driver exchanging Vulkan shared eye textures, 90 Hz poses, Guardian floor height, and haptics with Virtual Desktop Streamer over `/dev/shm/vdlinux-vr.shm`.

---

## Prerequisites

Works on any Linux distro running **KDE Plasma (Wayland) + PipeWire (`pipewire-pulse` / `pactl`) + an AMD GPU + native Linux Steam/SteamVR** *(Flatpak Steam is not supported out of the box)*.

### Arch Linux (tested)

```bash
sudo pacman -S --needed \
  wine winetricks mingw-w64-gcc base-devel pkgconf \
  ffmpeg libva pipewire pipewire-pulse systemd-libs \
  vulkan-icd-loader vulkan-headers openvr
```

### Fedora (KDE Spin)

*(Requires [RPM Fusion](https://rpmfusion.org/) for H.264/HEVC VA-API support via `ffmpeg-devel` and `mesa-va-drivers-freeworld`.)*

```bash
sudo dnf install \
  wine wine-devel winetricks mingw64-gcc gcc gcc-c++ make pkgconf-pkg-config \
  ffmpeg-devel libva-devel mesa-va-drivers-freeworld \
  pipewire-devel pipewire-pulseaudio systemd-devel \
  vulkan-loader vulkan-headers openvr-devel
```

### Debian / Ubuntu (KDE)

*(Requires Wine 9+ and `winegcc`/`winebuild` from `wine-devel` or WineHQ.)*

```bash
sudo apt install \
  wine winetricks gcc-mingw-w64-x86-64 build-essential pkg-config \
  libavcodec-dev libswscale-dev libavutil-dev libva-dev \
  libpipewire-0.3-dev pulseaudio-utils libsystemd-dev \
  libvulkan-dev libopenvr-dev
```

*(If using WineHQ packages installed under `/opt/wine-staging`, add `/opt/wine-staging/bin` to your `PATH` before running `setup.sh`.)*

### `/dev/uinput` Permissions (all distros)

Make sure your user can write to `/dev/uinput` (required for VR pointer/keyboard control):

```bash
sudo usermod -aG input "$USER"
echo 'KERNEL=="uinput", GROUP="input", MODE="0660", OPTIONS+="static_node=uinput"' \
  | sudo tee /etc/udev/rules.d/99-vdlinux-uinput.rules
sudo udevadm control --reload-rules && sudo udevadm trigger /dev/uinput
```
*(Log out and back in if you were newly added to the `input` group.)*

---

## Installation

1. Download the official **Virtual Desktop Streamer** installer (`VirtualDesktop.Streamer.Setup.exe`) from [vrdesktop.net](https://www.vrdesktop.net/).
2. Run the setup script:

```bash
./bridge/setup.sh /path/to/VirtualDesktop.Streamer.Setup.exe
```

This builds the native components, sets up an isolated Wine prefix at `~/.local/share/vdlinux/prefix` (with `.NET 4.8`, DXVK, and the official Streamer), registers `driver_vdlinux.so` with Linux SteamVR, and installs:
- `~/.local/bin/vdlinux` — start/stop/status/logs CLI launcher
- `~/.local/bin/vdlinux-uninstall` — clean uninstaller
- `~/.local/share/applications/vdlinux.desktop` — application menu launcher

To rebuild and update the bridge later without reinstalling Virtual Desktop Streamer:

```bash
./bridge/setup.sh --upgrade
```

---

## Usage

```bash
vdlinux          # Start Virtual Desktop Streamer + Linux bridge (Ctrl+C to stop)
vdlinux status   # Check running components
vdlinux logs     # Tail ~/.local/state/vdlinux/*.log
vdlinux stop     # Cleanly stop any running session
```

On first launch, KDE's ScreenCast portal will prompt you once to approve your monitor(s); the restore token is saved to `~/.config/vdlinux/screencast_multi_token` so subsequent launches connect automatically.

---

## Uninstalling

```bash
vdlinux-uninstall          # Removes binaries, launchers, and unregisters SteamVR driver (keeps Wine prefix/settings)
vdlinux-uninstall --purge  # Also deletes ~/.local/share/vdlinux and ~/.config/vdlinux
```
