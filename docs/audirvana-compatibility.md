# Audirvāna interoperability audit

The audit compares the renderer against [Audirvāna's device guidance][audirvana],
the [UPnP AV architecture][architecture], [AVTransport][avt] and
[RenderingControl][rc], and the two public reports of [transport resets][reset]
and [controller errors][errors]. The public reports describe observed behavior.
They do not define additional requirements for all Audirvāna versions.

| Area | Sutge-Render behavior | Remaining validation |
| --- | --- | --- |
| Discovery | IPv4 SSDP through libupnp, device description, three service descriptions, stable UDN and GENA initial/change events. | SSDP on the target Pi's network, including Wi-Fi, restart and discovery after a network interruption. |
| PCM | Advertises WAV. The engine reads integer WAV and passes exact PCM samples to ALSA. It does not advertise headerless RAW PCM. | Playback of Audirvāna's WAV output across the E30 II rates used in practice. |
| DSD | Advertises DFF when native DSD or DoP is explicitly selected. The streaming DSDIFF reader packs interleaved DSD directly for ALSA. The selected mode must negotiate with the DAC. | Record the DAC's active formats and level behavior for DSD native and DoP, including transitions. |
| Transport | Normal play mode, current/next URI, position, Play, idempotent Stop, hardware Pause, Next/Previous when a corresponding URI is known, and time seek for finite resources. Empty URIs clear their respective resources. | Pause/resume, seek, track replacement and the final track with Audirvāna as the real control point. |
| Time seek | PCM WAV seeks use an exact HTTP range with a strong ETag and matching effective URL when available. Sequential fallback discards complete source frames from the beginning with bounded memory. DSD seeks align to a complete output word. | Startup latency for seeks on Audirvāna resources without a validator. |
| Gapless and EOS | One ALSA stream across ready tracks with the same format. Finite, distinct resources may prefetch once the current track is ready. Live streams and reused URIs open in sequence. | Sample continuity and clock stability with an actual gapless album and the E30 II. |
| HTTP recovery | Bounded buffer, cancellable transfers and bounded backoff. The stall deadline measures consecutive time without received data and excludes queue backpressure. Interrupted finite responses continue only on an exact Range response for the same strong ETag and effective URL. Invalidated or unverified resources fail visibly. | Real Audirvāna resource headers and behavior after a server stall, expired URI or premature stream closure. |
| Radio | Reconnects explicit UPnP `audioBroadcast` items without appending a new header to the old decoder. PCM in a reconnected segment is opened afresh. | Whether the Audirvāna radio URI and metadata always identify a broadcast. Unknown-length resources without that classification are played as one transfer. |
| Mixer | Exact ALSA playback control. Volume, mute and dB use hardware capabilities. A missing hardware scale generates an explicit UPnP error. The mixer stays associated with the playing DAC until the output changes. | Hardware dB range, mute and Audirvāna volume UI on the E30 II. |
| Resource use | Bounded current and next HTTP/decode queues, no software resampling or gain, and throttled ALSA position reads. | CPU, RSS, underruns, open descriptors and worker counts on a Pi 5 and Zero 2 W during a multi-hour soak. |

An empty URI and a clean final-track EOS are normal transitions. A decoder
error, an HTTP source error and an Audirvāna Remote WebSocket failure are
separate events. A renderer cannot restore an origin's expired resource or
repair the Remote control channel.

The repository tests exercise SSDP discovery, SOAP and GENA on the wire,
including starting PCM over UPnP and comparing the capture written by ALSA
byte for byte. They also cover DFF advertisement by output mode, native DSD
and DoP packing, verified HTTP ranges, time seek, broadcast discontinuities,
the web panel and a virtual ALSA mixer. The 0.2.0 release runs these checks
on Linux x86-64 and ARM64. The user reported that the preview appeared to
work in their installation. A full compatibility and long-run test with
Audirvāna and a physical DAC remains open.

[audirvana]: https://help.audirvana.com/en/support/solutions/articles/202000059923-how-to-troubleshoot-upnp-connection-
[architecture]: https://openconnectivity.org/wp-content/uploads/2015/11/UPnP-av-AVArchitecture-v1-20020622.pdf
[avt]: https://openconnectivity.org/wp-content/uploads/2015/11/UPnP-av-AVTransport-Service.pdf
[rc]: https://upnp.org/specs/av/UPnP-av-RenderingControl-v3-Service.pdf
[reset]: https://community.audirvana.com/t/upnp-session-lifecycle/47507
[errors]: https://community.audirvana.com/t/some-reports-and-discussion-about-audirvana-errors/47386
