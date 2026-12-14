# Sutge-Render

Native C++20 audio renderer engine for Linux and Raspberry Pi. This stage builds
`sutge-play`, the command-line entry point for exercising the complete HTTP-to-ALSA
audio path, with a web panel for audio settings and ALSA mixer control.
The UPnP device and Audirvāna integration are the next stage.
See [the interoperability contract](docs/audirvana-compatibility.md).

## Build on Raspberry Pi OS or DietPi

```bash
sudo apt install build-essential cmake pkg-config libcurl4-openssl-dev libasound2-dev libavformat-dev libavcodec-dev libavutil-dev libmicrohttpd-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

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

## Web panel

```bash
./build/sutge-play web
```

Open `http://127.0.0.1:8080` on the same host. To use it from another device
on the local network, start the panel with `web --bind 0.0.0.0` and open
`http://<Pi-IP>:8080`. Use the `sutge` username and the password shown
in the terminal. The optional `SUTGE_WEB_PASSWORD` environment variable sets
the password for that listener. LAN access uses HTTP and is intended for a
trusted local network. The default local bind works over SSH port forwarding.

The panel saves the direct ALSA device, DSD mode, requested ALSA buffer and
period, HTTP stall timeout and retry count. It also lets you choose the ALSA
mixer control and apply hardware volume or mute immediately where supported.
Playback settings apply at the next launch using the saved configuration:

```bash
./build/sutge-play "$FIRST_URL" "$SECOND_URL"
./build/sutge-play mixer get
```

The default settings file is `$XDG_CONFIG_HOME/sutge-render/settings.conf`
or `~/.config/sutge-render/settings.conf`. Pass `--config FILE` before
`web`, `mixer` or the playback arguments to use a different file.

## Audio path

- A bounded libcurl buffer feeds FFmpeg through a cancellable custom I/O
  context. Continuation after an interrupted finite response requires an exact
  range and a stable strong ETag. If the origin replaces a resource, ignores
  the range or offers no validator, playback reports an error instead of
  replaying or splicing unverified data.
- Decode workers normalize integer PCM without changing sample values and pass
  interleaved DSDIFF bytes through without decoding to PCM. ALSA chooses an
  exact rate, channel count and compatible integer representation on a
  `hw:` device.
- A single ALSA writer plays the current track. A separate bounded decode
  queue can preload the next one. When the format matches and the next
  track is ready, the writer keeps the same device stream. Position derives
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

The diagnostic plays finite resources sequentially. Pause, arbitrary seek,
live-radio decoder reconnection and UPnP RenderingControl are outside this
revision's interface.
