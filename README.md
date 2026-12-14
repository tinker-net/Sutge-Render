# Sutge-Render

Experimental Linux UPnP AV renderer for high-fidelity audio, targeting Raspberry Pi and Audirvāna interoperability.

## Design goals (not yet implemented)
- C++20, libupnp, libcurl, FFmpeg and direct ALSA.
- No implicit resampling or software volume.
- Native DSD and DoP only after hardware validation.
- Bounded buffering, cancellable I/O and explicit transport state.
- Retry transient HTTP failures; resume finite resources only after validating range and resource identity. Live streams reconnect without pretending continuity.
- Gapless transitions for compatible formats.
- Fault injection, reproducible tests and systemd integration.

## Status
Initial development. Not yet a functional UPnP renderer.
