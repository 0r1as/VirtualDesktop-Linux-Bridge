#!/usr/bin/env bash
set -euo pipefail

DATA_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/vdlinux"
STATE_DIR="${XDG_STATE_HOME:-$HOME/.local/state}/vdlinux"
RUN_DIR="${XDG_RUNTIME_DIR:-/tmp}/vdlinux"

PREFIX="${VDLINUX_PREFIX:-$DATA_DIR/prefix}"
ENCODER_BIN="${VDLINUX_ENCODER:-$DATA_DIR/bin/vdlinux-encoder}"
WINEDLL_DIR="${VDLINUX_WINEDLLPATH:-$DATA_DIR/wine}"

SOCK_PATH="$RUN_DIR/enc.sock"
MONITORS_FILE="$RUN_DIR/monitors.txt"
PID_FILE="$RUN_DIR/vdlinux.pid"

usage() {
    cat <<EOF
Usage: vdlinux [command]

Commands:
  start (default)   Start Virtual Desktop Linux Bridge + Streamer (foreground)
  stop              Stop any running Virtual Desktop Linux Bridge session
  status            Show status of running bridge components
  logs              Tail recent log files from $STATE_DIR
  help              Show this help message
EOF
}

stop_all() {
    local stopped=0
    if [[ -f "$PID_FILE" ]]; then
        local main_pid
        main_pid="$(cat "$PID_FILE" 2>/dev/null || true)"
        if [[ -n "$main_pid" ]] && kill -0 "$main_pid" 2>/dev/null; then
            kill -TERM "$main_pid" 2>/dev/null || true
            stopped=1
            for _ in $(seq 1 20); do
                kill -0 "$main_pid" 2>/dev/null || break
                sleep 0.2
            done
        fi
        rm -f "$PID_FILE"
    fi

    # Clean up any remaining child processes scoped to this install
    pkill -TERM -f "$ENCODER_BIN" 2>/dev/null && stopped=1 || true
    pkill -TERM -f "VdLinux\.WineBridge\.exe" 2>/dev/null && stopped=1 || true
    pkill -TERM -f "VirtualDesktop\.Streamer\.exe" 2>/dev/null && stopped=1 || true

    for _ in $(seq 1 20); do
        pgrep -f "$ENCODER_BIN" >/dev/null 2>&1 || break
        sleep 0.1
    done
    pkill -KILL -f "$ENCODER_BIN" 2>/dev/null || true

    if [[ -d "$PREFIX" ]]; then
        WINEPREFIX="$PREFIX" wineserver -k 2>/dev/null || true
    fi
    rm -f "$SOCK_PATH"

    if [[ "$stopped" -eq 1 ]]; then
        echo "[vdlinux] Stopped."
    else
        echo "[vdlinux] Not running."
    fi
}

show_status() {
    local any=0
    for pat in "vdlinux-encoder" "VdLinux\.WineBridge\.exe" "VirtualDesktop\.Streamer\.exe"; do
        local pids
        pids="$(pgrep -f "$pat" 2>/dev/null | tr '\n' ' ' || true)"
        if [[ -n "$pids" ]]; then
            printf "  %-30s RUNNING (pid: %s)\n" "${pat//\\/}" "$pids"
            any=1
        else
            printf "  %-30s stopped\n" "${pat//\\/}"
        fi
    done
    [[ "$any" -eq 1 ]]
}

show_logs() {
    if [[ ! -d "$STATE_DIR" ]]; then
        echo "[vdlinux] No logs found in $STATE_DIR"
        exit 1
    fi
    tail -n 50 -f "$STATE_DIR"/*.log
}

cmd="${1:-start}"
case "$cmd" in
    stop)
        stop_all
        exit 0
        ;;
    status)
        show_status
        exit $?
        ;;
    logs)
        show_logs
        exit 0
        ;;
    -h|--help|help)
        usage
        exit 0
        ;;
    start)
        ;;
    *)
        echo "[vdlinux] Unknown command: $cmd" >&2
        usage >&2
        exit 1
        ;;
esac

if [[ ! -x "$ENCODER_BIN" ]]; then
    echo "[vdlinux] Missing $ENCODER_BIN — run bridge/setup.sh first." >&2
    exit 1
fi

STREAMER_EXE="$PREFIX/drive_c/Program Files/Virtual Desktop Streamer/VirtualDesktop.Streamer.exe"
BRIDGE_EXE="$PREFIX/drive_c/Program Files/Virtual Desktop Streamer/VdLinux.WineBridge.exe"

if [[ ! -f "$STREAMER_EXE" ]]; then
    echo "[vdlinux] VirtualDesktop.Streamer.exe not found in $PREFIX" >&2
    echo "[vdlinux] Run: ./bridge/setup.sh /path/to/VirtualDesktop.Streamer.Setup.exe" >&2
    exit 1
fi
if [[ ! -f "$BRIDGE_EXE" ]]; then
    echo "[vdlinux] VdLinux.WineBridge.exe not found in $PREFIX — re-run bridge/setup.sh." >&2
    exit 1
fi

if [[ -f "$PID_FILE" ]]; then
    existing_pid="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [[ -n "$existing_pid" ]] && kill -0 "$existing_pid" 2>/dev/null; then
        echo "[vdlinux] Already running (pid $existing_pid). Use 'vdlinux stop' first." >&2
        exit 1
    fi
fi

mkdir -p "$RUN_DIR" "$STATE_DIR"
rm -f "$SOCK_PATH"
echo $$ > "$PID_FILE"

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=$XDG_RUNTIME_DIR/bus}"
if [[ -z "${WAYLAND_DISPLAY:-}" ]]; then
    for sock in "$XDG_RUNTIME_DIR"/wayland-*; do
        if [[ -S "$sock" ]]; then
            export WAYLAND_DISPLAY="$(basename "$sock")"
            break
        fi
    done
fi
if [[ -z "${DISPLAY:-}" ]]; then
    for xsock in /tmp/.X11-unix/X*; do
        if [[ -S "$xsock" ]]; then
            export DISPLAY=":${xsock##*X}"
            break
        fi
    done
fi

ENC_PID=""
BRIDGE_PID=""
STREAMER_PID=""

cleanup() {
    trap - INT TERM EXIT
    echo ""
    echo "[vdlinux] Shutting down..."
    [[ -n "$STREAMER_PID" ]] && kill -TERM "$STREAMER_PID" 2>/dev/null || true
    [[ -n "$BRIDGE_PID" ]]   && kill -TERM "$BRIDGE_PID"   2>/dev/null || true
    [[ -n "$ENC_PID" ]]      && kill -TERM "$ENC_PID"      2>/dev/null || true
    if [[ -n "$ENC_PID" ]]; then
        for _ in $(seq 1 25); do
            kill -0 "$ENC_PID" 2>/dev/null || break
            sleep 0.1
        done
        kill -KILL "$ENC_PID" 2>/dev/null || true
    fi
    WINEPREFIX="$PREFIX" wineserver -k 2>/dev/null || true
    rm -f "$SOCK_PATH" "$PID_FILE"
    echo "[vdlinux] Cleanly exited."
}
trap cleanup INT TERM EXIT

echo "[vdlinux] Logs: $STATE_DIR/{encoder,winebridge,streamer}.log"
echo "[vdlinux] Starting native Linux encoder/capture/input daemon..."
VDLINUX_ENC_SOCK="$SOCK_PATH" \
VDLINUX_MONITORS_FILE="$MONITORS_FILE" \
    "$ENCODER_BIN" >"$STATE_DIR/encoder.log" 2>&1 &
ENC_PID=$!

for _ in $(seq 1 50); do
    [[ -S "$SOCK_PATH" ]] && break
    if ! kill -0 "$ENC_PID" 2>/dev/null; then
        echo "[vdlinux] vdlinux-encoder failed to start. See $STATE_DIR/encoder.log:" >&2
        tail -n 30 "$STATE_DIR/encoder.log" >&2
        exit 1
    fi
    sleep 0.1
done

echo "[vdlinux] Starting Wine bridge host (VdLinux.WineBridge.exe)..."
WINEPREFIX="$PREFIX" \
WINEDLLOVERRIDES="winedbg.exe=d;d3d11,dxgi=n" \
VDLINUX_MONITORS_FILE="$MONITORS_FILE" \
    wine "C:\\Program Files\\Virtual Desktop Streamer\\VdLinux.WineBridge.exe" 1920 1080 \
    >"$STATE_DIR/winebridge.log" 2>&1 &
BRIDGE_PID=$!

for _ in $(seq 1 80); do
    if grep -q "All 5 WCF endpoints listening" "$STATE_DIR/winebridge.log" 2>/dev/null; then
        break
    fi
    if ! kill -0 "$BRIDGE_PID" 2>/dev/null; then
        echo "[vdlinux] VdLinux.WineBridge.exe exited unexpectedly. See $STATE_DIR/winebridge.log:" >&2
        tail -n 30 "$STATE_DIR/winebridge.log" >&2
        exit 1
    fi
    sleep 0.25
done

echo "[vdlinux] Starting VirtualDesktop.Streamer.exe..."
WINEPREFIX="$PREFIX" \
WINEDLLPATH="$WINEDLL_DIR" \
WINEDLLOVERRIDES="winedbg.exe=d;d3d11,dxgi=n;libvirtualdesktopamf=b" \
VDLINUX_ENC_SOCK="$SOCK_PATH" \
VDLINUX_LINUX_CAPTURE=1 \
    wine "C:\\Program Files\\Virtual Desktop Streamer\\VirtualDesktop.Streamer.exe" \
    >"$STATE_DIR/streamer.log" 2>&1 &
STREAMER_PID=$!

echo "[vdlinux] Running! Connect from your VR headset (Press Ctrl+C or run 'vdlinux stop' to quit)."

# Wait until either the streamer or encoder exits
while kill -0 "$STREAMER_PID" 2>/dev/null && kill -0 "$ENC_PID" 2>/dev/null; do
    sleep 1
done
