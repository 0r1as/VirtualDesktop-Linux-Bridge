#!/usr/bin/env bash
set -euo pipefail

DATA_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/vdlinux"
STATE_DIR="${XDG_STATE_HOME:-$HOME/.local/state}/vdlinux"
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/vdlinux"
BIN_DIR="$HOME/.local/bin"
APP_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/applications"

PURGE=0
if [[ "${1:-}" == "--purge" ]]; then
    PURGE=1
fi

if command -v vdlinux >/dev/null 2>&1; then
    vdlinux stop || true
fi

for cand in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root"; do
    vrp="$cand/steamapps/common/SteamVR/bin/vrpathreg.sh"
    if [[ -x "$vrp" ]]; then
        "$vrp" removedriver "$DATA_DIR/steamvr_driver" >/dev/null 2>&1 || true
        echo "[vdlinux-uninstall] Unregistered SteamVR driver."
        break
    fi
done

rm -f "$BIN_DIR/vdlinux" "$BIN_DIR/vdlinux-uninstall" "$APP_DIR/vdlinux.desktop"
rm -rf "$DATA_DIR/bin" "$DATA_DIR/wine" "$DATA_DIR/steamvr_driver" "$STATE_DIR"

if [[ "$PURGE" -eq 1 ]]; then
    rm -rf "$DATA_DIR" "$CONFIG_DIR"
    echo "[vdlinux-uninstall] Removed all files including Wine prefix and config."
else
    echo "[vdlinux-uninstall] Removed bridge binaries, launchers, and SteamVR driver."
    echo "  Kept Wine prefix ($DATA_DIR/prefix) and config ($CONFIG_DIR)."
    echo "  Re-run with --purge to delete those too."
fi
