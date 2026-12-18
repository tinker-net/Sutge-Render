# Sutge-Render

[Sutge-Render 0.2.2](https://github.com/tinker-net/Sutge-Render/releases/tag/v0.2.2) is the current release.

Sutge-Render is a native C++20 UPnP AV renderer for Linux and Raspberry Pi.
`sutge-play renderer` runs the renderer and its configuration panel in one
process. `sutge-play URL` plays an HTTP(S) source directly through ALSA.
See the [Audirvāna interoperability audit](docs/audirvana-compatibility.md).

## Build on Raspberry Pi OS or DietPi

```bash
sudo apt install build-essential cmake pkg-config libcurl4-openssl-dev libasound2-dev libavformat-dev libavcodec-dev libavutil-dev libmicrohttpd-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
sudo cmake --install build
```

CMake downloads the pinned pupnp source archive on first configuration and
verifies its checksum. Sutge-Render links it privately into the executable.

For the E30II on the target Raspberry Pi, list the devices with `aplay -l`.
Use the E30II's ALSA card ID (the name after `card N:`) and playback device
number in the `hw:` argument. Pass one or two HTTP(S) audio URLs.

```bash
aplay -l
./build/sutge-play "hw:CARD=$ALSA_CARD_ID,DEV=$ALSA_DEVICE_NUMBER" "$FIRST_URL" "$SECOND_URL"
```

DSDIFF output is opt-in. Use `--dsd native` or `--dsd dop` before the ALSA
device for a DAC that supports the selected mode. DSD is passed through as
packed data. The engine applies neither resampling nor digital volume.

## Start the renderer

Open `http://<Pi-IP>` from your local network. Renderer mode serves the HTTP
panel on port 80 without a sign-in. Anyone who can reach the panel can change
its settings. Use `--bind 127.0.0.1` for local access or SSH forwarding.

For an existing `sutge-render.service`, install the systemd drop-in from the
repository to let the service bind port 80 with its existing user:

```bash
sudo install -Dm644 packaging/systemd/http-port.conf /etc/systemd/system/sutge-render.service.d/http-port.conf
sudo systemctl daemon-reload
sudo systemctl restart sutge-render.service
```

If the service starts with an explicit `--port 8080`, remove that argument
from its `ExecStart` to use the new default. For a manual run on a high port,
use `./build/sutge-play renderer --port 8080` and open `http://<Pi-IP>:8080`.
To run manually on port 80, grant the built executable
`sudo setcap cap_net_bind_service=+ep ./build/sutge-play` before starting it
with `./build/sutge-play renderer`. Grant the capability again after replacing
the executable.

UPnP selects a network interface automatically. Use `--interface eth0` or
`--interface wlan0` to choose one on a multi-interface host.

Choose the ALSA device in the panel, save, and select Sutge-Render in your
UPnP controller. The panel saves the renderer name, ALSA device, DSD mode,
requested buffer and period, HTTP stall timeout and retry count. During
playback it displays the format, rate, actual negotiated ALSA buffer and
period, and underruns. Hardware volume and mute apply immediately where
supported. Output and HTTP changes apply after Stop and the next Play.
Restart the service after renaming it.

The local settings panel remains available at `http://127.0.0.1:8080` with
`sutge-play web`, and the saved
configuration can also be used from the terminal:

```bash
./build/sutge-play "$FIRST_URL" "$SECOND_URL"
./build/sutge-play mixer get
```

The default settings file is `$XDG_CONFIG_HOME/sutge-render/settings.conf`
or `~/.config/sutge-render/settings.conf`. Pass `--config FILE` before
`web`, `mixer` or the playback arguments to use a different file.

## Install as a service

After building, install the binary, a dedicated `sutge-render` account and
the systemd unit. Settings live in `/var/lib/sutge-render/settings.conf`;
existing settings are kept. The script does not start or stop anything.

```bash
sh packaging/install-service.sh "hw:CARD=$ALSA_CARD_ID,DEV=0" native "MIXER CONTROL"
sudo systemctl enable --now sutge-render
```

The DSD mode is `off`, `native` or `dop`; the mixer control name comes from
`./build/sutge-play mixer "$DAC" list` and may be omitted. Stop any other
renderer that uses the same DAC first.

`tools/audirvana_sim.py` replays Audirvāna's observed behaviour against the
running service with digital silence (one stream at a time, real-time
delivery, PCM 352.8 kHz and DSD64/DSD512 sequences) and checks the native
ALSA format, underruns and the final STOPPED state.

## Audio path

- A 4 MiB HTTP buffer per source feeds FFmpeg for PCM containers and the
  streaming DSDIFF reader for DFF. Playback can begin as soon as the first
  frames are ready. The current and prefetched sources have separate buffers. The capacity uses the
  [MPD default for its internal audio buffer](https://mpd.readthedocs.io/en/stable/user.html#buffer-settings)
  as a reference for memory sizing. Continuation after an interrupted finite
  response requires an exact range and a stable strong ETag. If the origin replaces a resource, ignores
  the range or offers no validator, playback reports an error instead of
  replaying or splicing unverified data.
- Decode workers normalize integer PCM without changing sample values and pass
  interleaved DSDIFF bytes through without decoding to PCM. ALSA chooses an
  exact rate, channel count and compatible integer representation on a
  `hw:` device.
- A single ALSA writer plays the current track. The next finite track can
  open once the current decoder has closed its HTTP stream, because
  Audirvāna serves one stream at a time. About 2 s of decoded audio, sized
  by time rather than block count, plus the ALSA buffer cover that opening. Live streams and repeated URIs are opened
  in sequence. When the format matches and the next track is ready, the writer keeps
  the same device stream. Position derives
  from frames submitted minus ALSA's queued hardware delay.
- Native tests exercise interrupted HTTP transfers, PCM sample equality,
  DSDIFF and DoP packing, and byte continuity through ALSA's file sink.
  Playback timing, hardware DSD and multi-hour stability still require
  measurement on the target Raspberry Pi and DAC.

## Optional ALSA hardware mixer

Use the same `hw:` selector as playback. Sutge-Render looks for controls on
that ALSA card. Querying the mixer and starting playback leave its settings
alone.

```bash
DAC="hw:CARD=$ALSA_CARD_ID,DEV=$ALSA_DEVICE_NUMBER"
./build/sutge-play mixer "$DAC" list
./build/sutge-play mixer "$DAC" get
```

With one playback volume control, `get`, `set PERCENT`, `mute` and `unmute`
select it automatically. If there are several, put `--control "NAME" INDEX`
before the action and use the exact name and index displayed by `list`. Preserve
any trailing spaces in the name. Percentages map linearly to the card's volume
steps. A hardware dB scale or mute switch is reported only when ALSA exposes
it. A card with no adjustable playback volume can still play audio.

The renderer supports Play, Stop, Next, Previous, pause on ALSA devices that
support it, and absolute and relative time seek on finite resources. WAV seeks
use a verified byte range when available and fall back to a sample-accurate
sequential read. Explicit UPnP audio broadcasts reconnect with a fresh demuxer.
See the [Audirvāna audit](docs/audirvana-compatibility.md) for the network,
audio and hardware validation boundaries.
