# Audirvana interoperability contract

Status: interoperability requirements and acceptance plan. `sutge-play renderer`
starts the web settings panel and UPnP device. SSDP discovery, SOAP control and
the renderer state machine have automated tests. Arbitrary seek and the actual
Audirvāna session on a target Raspberry Pi and DAC remain release gates.

Sources:
- https://help.audirvana.com/en/support/solutions/articles/202000059923-how-to-troubleshoot-upnp-connection-
- https://audirvana.freshdesk.com/en/support/solutions/articles/202000059411-how-can-i-connect-my-device-to-audirv%C4%81na-
- https://openconnectivity.org/developer/specifications/upnp-resources/upnp/mediaserver1-and-mediarenderer1/
- https://community.audirvana.com/t/some-reports-and-discussion-about-audirvana-errors-this-thread-is-about-upnp-errors/47386?page=5
- https://community.audirvana.com/t/upnp-session-lifecycle/47507

## Discovery and control
- MediaRenderer:1 with AVTransport:1, RenderingControl:1, ConnectionManager:1; stable UDN; SSDP alive/byebye and M-SEARCH, reachable descriptions and SCPDs.
- SOAP argument validation, InstanceID 0, correct service-specific faults; no invented successful responses.
- GENA initial event, renew/unsubscribe, sequence numbers and LastChange escaping; consistent state snapshots; network callbacks outside audio locks.
- AVTransport: SetAVTransportURI, SetNextAVTransportURI, GetMediaInfo, GetTransportInfo, GetPositionInfo, GetCurrentTransportActions, GetTransportSettings, GetDeviceCapabilities, SetPlayMode NORMAL, Play, Stop, Pause, Seek; Next/Previous only where meaningful.
- Empty next URI clears pending preload. Empty current URI cancels current and next resources and resets to NO_MEDIA_PRESENT. Stop idempotent including after EOS; stale worker callbacks cannot change newer sessions.
- RenderingControl: Get/SetVolume, Get/SetMute, GetVolumeDB, SetVolumeDB and GetVolumeDBRange only where accurate hardware support exists; fixed-volume mode must be truthful. dB units 1/256 dB, not percentages. Never digitally scale native DSD.
- ConnectionManager: GetProtocolInfo, GetCurrentConnectionIDs, GetCurrentConnectionInfo; advertise supported sink formats only.

## Audio
- Audirvana requires WAV advertisement by default; implement and validate audio/wav and audio/x-wav, RIFF chunk parsing, PCM 16/24/32 and extensible headers; reject unsupported formats rather than convert silently.
- DFF advertisement http-get:*:audio/dff:* only after parser, ALSA native packing, channel order, bit order and DAC playback tests pass. DoP independently validated. No implicit resampling or software volume.
- ALSA hw device exact format/rate negotiation, correct 24-bit packing, partial writes and xrun recovery; hardware volume optional.
- Position based on rendered frames and queued hardware delay, not downloaded bytes. Unknown live duration represented consistently.

## HTTP and lifecycle
- Separate current and next resource lifetime; bounded independent prefetch; test concurrent and sequential HTTP sessions against actual Audirvana.
- Accept valid finite and live WAV including unknown length where supported. Verify declared lengths, distinguish premature EOF, clean EOF and cancelled generation.
- Never append restarted finite file. Resume only if range response is 206, Content-Range offset matches and strong resource identity is verified; otherwise fail explicitly. Seek separate from recovery.
- Live reconnection must reset decoder on discontinuity. Audirvana upstream resource destruction cannot be repaired by renderer alone.
- Gapless same-format tracks: preserve ALSA stream, no inserted/dropped samples, update URI/metadata/position at audible boundary; clear consumed next URI. Format changes require safe reconfiguration.
- HTTP response errors, SOAP faults and Remote WebSocket errors are separate domains; do not infer common cause.

## Release gates (all pending)
1. SSDP discovery and restart on Pi Ethernet and Wi-Fi.
2. SOAP action matrix in empty, stopped, playing, paused, recovering and EOS states; malformed inputs and concurrent Stop/SetURI.
3. Event subscription, expiry, renewal, initial snapshot and ordering.
4. PCM byte/sample comparison at 44.1/48/88.2/96/176.4/192 kHz and supported higher rates; 16/24/32 bit.
5. Native DSD64 and DoP hardware tests on D10s and E30 II Lite; I2S PCM on Boss DAC; no unsupported DSD advertisement.
6. Seek near beginning/middle/end, rapid track changes, pause/resume, single-track and last-track EOS, clear next URI, gapless album sample continuity.
7. HTTP stall 5/10/30 s, disconnect, 404/401/429/503, mismatched Range, expired resource, bounded cancellation and retry.
8. Audirvana Studio real-device debug info, logs and packet capture; 72h soak, radio and local/Qobuz playback where available; record actual version and settings.
9. Record CPU, RSS, underruns, open descriptors and worker counts on Pi 5 and Zero 2 W.
10. No claim of Audirvana compatibility until real client tests pass. Remote error recovery is not guaranteed by renderer.
