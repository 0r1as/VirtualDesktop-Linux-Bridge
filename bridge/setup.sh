#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DATA_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/vdlinux"
BIN_DIR="$HOME/.local/bin"
APP_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
PREFIX="$DATA_DIR/prefix"

INSTALLER=""
MIGRATE_PREFIX=""
SKIP_BUILD=0

usage() {
    cat <<EOF
Virtual Desktop Linux Bridge Installer

Usage:
  ./setup.sh [VirtualDesktop.Streamer.Setup.exe]
  ./setup.sh --migrate-prefix /path/to/existing/wine-prefix
  ./setup.sh --upgrade

Options:
  <path/to/Setup.exe>      Official unmodified Virtual Desktop Streamer installer
                           (download from https://www.vrdesktop.net/)
  --migrate-prefix <dir>   Copy an existing working Wine prefix into $PREFIX
  --upgrade                Rebuild and update bridge binaries + SteamVR driver
                           without reinstalling Virtual Desktop Streamer
  --skip-build             Skip compiling C/C++ components (use prebuilt artifacts)
  -h, --help               Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --migrate-prefix)
            MIGRATE_PREFIX="${2:?Missing prefix path}"
            shift 2
            ;;
        --upgrade)
            shift
            ;;
        --skip-build)
            SKIP_BUILD=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            INSTALLER="$1"
            shift
            ;;
    esac
done

need_cmd() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "[setup] Missing required tool: $1" >&2
        exit 1
    fi
}

echo "[setup] Checking dependencies..."
need_cmd wine
need_cmd make
need_cmd gcc
need_cmd g++
need_cmd winegcc
need_cmd winebuild
need_cmd pkg-config

# Check Steam installation path (native Linux Steam)
STEAM_DIR=""
for cand in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root"; do
    if [[ -d "$cand/steamapps" ]]; then
        STEAM_DIR="$cand"
        break
    fi
done

if [[ "$SKIP_BUILD" -eq 0 ]]; then
    echo "[setup] Building native VA-API / PipeWire / uinput encoder & Wine AMF shim..."
    make -C "$SCRIPT_DIR/libVirtualDesktopAMF"
    echo "[setup] Building native Linux SteamVR driver (driver_vdlinux.so)..."
    make -C "$SCRIPT_DIR/steamvr_driver"
fi

echo "[setup] Installing native binaries and SteamVR driver into $DATA_DIR..."
mkdir -p "$DATA_DIR/bin" \
         "$DATA_DIR/wine/x86_64-windows" \
         "$DATA_DIR/wine/x86_64-unix" \
         "$DATA_DIR/steamvr_driver/bin/linux64" \
         "$DATA_DIR/steamvr_driver/resources/settings" \
         "$BIN_DIR" \
         "$APP_DIR"

install -m 0755 "$SCRIPT_DIR/libVirtualDesktopAMF/build/vdlinux-encoder" \
                "$DATA_DIR/bin/vdlinux-encoder"
install -m 0755 "$SCRIPT_DIR/libVirtualDesktopAMF/build/x86_64-windows/libvirtualdesktopamf.dll" \
                "$DATA_DIR/wine/x86_64-windows/libvirtualdesktopamf.dll"
install -m 0755 "$SCRIPT_DIR/libVirtualDesktopAMF/build/x86_64-unix/libvirtualdesktopamf.so" \
                "$DATA_DIR/wine/x86_64-unix/libvirtualdesktopamf.so"

install -m 0644 "$SCRIPT_DIR/steamvr_driver/driver.vrdrivermanifest" \
                "$DATA_DIR/steamvr_driver/driver.vrdrivermanifest"
install -m 0644 "$SCRIPT_DIR/steamvr_driver/resources/settings/default.vrsettings" \
                "$DATA_DIR/steamvr_driver/resources/settings/default.vrsettings"
install -m 0755 "$SCRIPT_DIR/steamvr_driver/bin/linux64/driver_vdlinux.so" \
                "$DATA_DIR/steamvr_driver/bin/linux64/driver_vdlinux.so"

# Prefix migration or creation
if [[ -n "$MIGRATE_PREFIX" ]]; then
    if [[ ! -d "$MIGRATE_PREFIX/drive_c" ]]; then
        echo "[setup] Invalid Wine prefix: $MIGRATE_PREFIX" >&2
        exit 1
    fi
    if [[ "$(realpath "$MIGRATE_PREFIX")" != "$(realpath -m "$PREFIX")" ]]; then
        echo "[setup] Migrating Wine prefix $MIGRATE_PREFIX -> $PREFIX..."
        rm -rf "$PREFIX"
        cp -a "$MIGRATE_PREFIX" "$PREFIX"
    fi
fi

VD_DIR="$PREFIX/drive_c/Program Files/Virtual Desktop Streamer"

if [[ ! -f "$VD_DIR/VirtualDesktop.Streamer.exe" ]]; then
    if [[ -z "$INSTALLER" ]]; then
        echo "[setup] VirtualDesktop.Streamer.exe is not installed in $PREFIX." >&2
        echo "[setup] Download VirtualDesktop.Streamer.Setup.exe from https://www.vrdesktop.net/ and run:" >&2
        echo "        $0 /path/to/VirtualDesktop.Streamer.Setup.exe" >&2
        exit 1
    fi
    if [[ ! -f "$INSTALLER" ]]; then
        echo "[setup] Installer not found: $INSTALLER" >&2
        exit 1
    fi

    need_cmd winetricks
    echo "[setup] Initializing 64-bit Wine prefix at $PREFIX..."
    mkdir -p "$PREFIX"
    WINEARCH=win64 WINEPREFIX="$PREFIX" wineboot --init
    WINEPREFIX="$PREFIX" wineserver -w || true

    echo "[setup] Installing .NET Framework 4.8 and DXVK (this may take a few minutes)..."
    WINEPREFIX="$PREFIX" winetricks -q dotnet48 dxvk
    WINEPREFIX="$PREFIX" wineserver -w || true

    echo "[setup] Installing Virtual Desktop Streamer from $(basename "$INSTALLER")..."
    echo "        (If the installer reports an error starting the Windows service at the end, that is expected.)"
    if [[ "${INSTALLER,,}" == *.msi ]]; then
        WINEPREFIX="$PREFIX" wine msiexec /i "$(winepath -w "$INSTALLER")" /qn || true
    else
        # Try running the official installer (user can click Install, or extract payload if silent fails)
        WINEPREFIX="$PREFIX" wine "$INSTALLER" || true
    fi
    WINEPREFIX="$PREFIX" wineserver -w || true

    if [[ ! -f "$VD_DIR/VirtualDesktop.Streamer.exe" ]]; then
        echo "[setup] Installer did not populate $VD_DIR/VirtualDesktop.Streamer.exe." >&2
        echo "[setup] Re-run setup or extract VirtualDesktop.Streamer.Setup.msi into:" >&2
        echo "        $VD_DIR" >&2
        exit 1
    fi
fi

# Remove any leftover dev test binary from migrated prefix
rm -f "$VD_DIR/TestCscore.exe"

CSC_EXE='C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe'
echo "[setup] Compiling VdLinux.WineBridge.exe and VdLinuxSteamOpen.exe into prefix..."
WINEPREFIX="$PREFIX" wine "$CSC_EXE" \
    /nologo /unsafe /optimize+ /platform:x64 \
    /r:System.ServiceModel.dll /r:System.Runtime.Serialization.dll \
    /out:'C:\Program Files\Virtual Desktop Streamer\VdLinux.WineBridge.exe' \
    "$(WINEPREFIX="$PREFIX" winepath -w "$SCRIPT_DIR/VdLinux.WineBridge/VdLinuxBridge.cs")"

WINEPREFIX="$PREFIX" wine "$CSC_EXE" \
    /nologo /optimize+ /platform:x64 \
    /out:'C:\Program Files\Virtual Desktop Streamer\VdLinuxSteamOpen.exe' \
    "$(WINEPREFIX="$PREFIX" winepath -w "$SCRIPT_DIR/VdLinux.WineBridge/VdLinuxSteamOpen.cs")"

mkdir -p "$VD_DIR/SteamVRShim/bin/win64"
cp -f "$VD_DIR/VdLinuxSteamOpen.exe" "$VD_DIR/SteamVRShim/bin/win64/vrstartup.exe"
cp -f "$VD_DIR/VdLinuxSteamOpen.exe" "$VD_DIR/SteamVRShim/bin/win64/vrserver.exe"

echo "[setup] Configuring Wine registry for SteamVR & Steam Games tab integration..."
WINEPREFIX="$PREFIX" wine reg add 'HKCR\steam\shell\open\command' /ve /t REG_SZ \
    /d '"C:\Program Files\Virtual Desktop Streamer\VdLinuxSteamOpen.exe" "%1"' /f >/dev/null
WINEPREFIX="$PREFIX" wine reg add 'HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Steam App 250820' \
    /v InstallLocation /t REG_SZ \
    /d 'C:\Program Files\Virtual Desktop Streamer\SteamVRShim' /f >/dev/null

if [[ -n "$STEAM_DIR" ]]; then
    STEAM_WIN_PATH="Z:${STEAM_DIR//\//\\}"
    WINEPREFIX="$PREFIX" wine reg add 'HKLM\SOFTWARE\WOW6432Node\Valve\Steam' \
        /v InstallPath /t REG_SZ /d "$STEAM_WIN_PATH" /f >/dev/null
    echo "[setup] Linked Linux Steam library ($STEAM_DIR -> $STEAM_WIN_PATH)."
else
    echo "[setup] Warning: Linux Steam directory not found; Steam Games tab will be empty until linked." >&2
fi
WINEPREFIX="$PREFIX" wineserver -w || true

# Register SteamVR driver
if [[ -n "$STEAM_DIR" && -x "$STEAM_DIR/steamapps/common/SteamVR/bin/vrpathreg.sh" ]]; then
    VRPATHREG="$STEAM_DIR/steamapps/common/SteamVR/bin/vrpathreg.sh"
    echo "[setup] Registering SteamVR driver at $DATA_DIR/steamvr_driver..."
    # Remove old repo-local registration if present so SteamVR uses the installed path
    if [[ "$SCRIPT_DIR/steamvr_driver" != "$DATA_DIR/steamvr_driver" ]]; then
        "$VRPATHREG" removedriver "$SCRIPT_DIR/steamvr_driver" >/dev/null 2>&1 || true
    fi
    "$VRPATHREG" adddriver "$DATA_DIR/steamvr_driver" >/dev/null
    echo "[setup] SteamVR driver registered."
else
    echo "[setup] Warning: SteamVR vrpathreg.sh not found. After installing SteamVR, run:" >&2
    echo "        ~/.local/share/Steam/steamapps/common/SteamVR/bin/vrpathreg.sh adddriver \"$DATA_DIR/steamvr_driver\"" >&2
fi

# Install CLI launchers and desktop entry
install -m 0755 "$SCRIPT_DIR/run.sh"       "$BIN_DIR/vdlinux"
install -m 0755 "$SCRIPT_DIR/uninstall.sh" "$BIN_DIR/vdlinux-uninstall"

cat > "$APP_DIR/vdlinux.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Virtual Desktop Streamer (Linux Bridge)
Comment=Stream desktop, audio, and SteamVR to VR headsets via Virtual Desktop
Exec=$BIN_DIR/vdlinux
Icon=video-display
Terminal=false
Categories=Game;Utility;Network;
Actions=Stop;

[Desktop Action Stop]
Name=Stop Virtual Desktop Streamer
Exec=$BIN_DIR/vdlinux stop
EOF

echo ""
echo "[setup] Installation complete!"
echo "  Run from terminal:    vdlinux"
echo "  Stop cleanly:         vdlinux stop"
echo "  Check status:         vdlinux status"
echo "  App menu entry:       Virtual Desktop Streamer (Linux Bridge)"
echo "  Uninstall:            vdlinux-uninstall"

if [[ ! -w /dev/uinput ]]; then
    echo ""
    echo "[setup] Note: /dev/uinput is not currently writable by user '$USER'."
    echo "        VR mouse/keyboard input requires /dev/uinput write access:"
    echo "          sudo usermod -aG input $USER"
    echo "          echo 'KERNEL==\"uinput\", GROUP=\"input\", MODE=\"0660\", OPTIONS+=\"static_node=uinput\"' | sudo tee /etc/udev/rules.d/99-vdlinux-uinput.rules"
    echo "          sudo udevadm control --reload-rules && sudo udevadm trigger /dev/uinput"
    echo "        (Then log out and back in.)"
fi
