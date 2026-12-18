#!/bin/sh
# Install a built Sutge-Render as the sutge-render systemd service.
# Usage: sh packaging/install-service.sh [hw:CARD=X,DEV=0] [off|native|dop] ["mixer control"]
# Run from the repository after `cmake --build build`. Existing settings in
# /var/lib/sutge-render are kept. The service is installed but not started.
set -eu
if [ "$(id -u)" -eq 0 ]; then
  sudo() { "$@"; }
fi
device=${1:-}
dsd=${2:-off}
mixer=${3:-}
cd "$(dirname "$0")/.."
test -x build/sutge-play || { echo "Build first: cmake --build build" >&2; exit 1; }
case "$dsd" in off|native|dop) ;; *) echo "DSD mode: off, native or dop" >&2; exit 1;; esac
case "$device" in ''|hw:*) ;; *) echo "Select a direct hw: ALSA device" >&2; exit 1;; esac

sudo cmake --install build --prefix /usr/local
if ! id sutge-render >/dev/null 2>&1; then
  sudo useradd --system --no-create-home --home-dir /nonexistent \
    --shell /usr/sbin/nologin --gid audio sutge-render
fi
sudo install -Dm644 packaging/systemd/sutge-render.service /etc/systemd/system/sutge-render.service
# The unit grants the port-80 capability itself; drop the older drop-in.
sudo rm -f /etc/systemd/system/sutge-render.service.d/http-port.conf
sudo rmdir /etc/systemd/system/sutge-render.service.d 2>/dev/null || true
sudo install -d -o sutge-render -g audio -m 750 /var/lib/sutge-render
settings=/var/lib/sutge-render/settings.conf
if ! sudo test -e "$settings" && [ -n "$device" ]; then
  {
    printf 'name=Sutge-Render\ndevice=%s\ndsd=%s\nbuffer_ms=220\nperiod_ms=20\n' "$device" "$dsd"
    printf 'http_stall_seconds=10\nhttp_retries=5\n'
    if [ -n "$mixer" ]; then printf 'mixer_name=%s\nmixer_index=0\n' "$mixer"; fi
  } | sudo tee "$settings" >/dev/null
  sudo chown sutge-render:audio "$settings"
  sudo chmod 640 "$settings"
elif sudo test -e "$settings"; then
  echo "Existing $settings retained."
fi
sudo systemctl daemon-reload
echo "Installed. Only one renderer may use the DAC at a time."
echo "Start:  sudo systemctl enable --now sutge-render"
echo "Logs:   sudo journalctl -u sutge-render -f"
