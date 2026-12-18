#!/usr/bin/env python3
"""Hardware acceptance test: replay Audirvana's observed UPnP behaviour against a renderer, using
digital silence: one HTTP stream at a time (a new request aborts the
previous one), delivery paced to real time with a short lead, an L16
'audioTest.pcm' parked between tracks, PCM 352.8k/32 and DSD64/DSD512 DFF.

Usage (renderer running, DAC idle; the audio is digital silence):
  python3 -I tools/audirvana_sim.py http://PI:49152 THIS_HOST_IP [SECONDS]
Run it on the Pi itself: it reads /proc/asound and the service journal (sudo).
Set SIM_VERBOSE=1 for a timeline, SIM_ONLY=1 for the PCM sequence only.
Each sequence must play every track in order with the device's native
format, without underruns or abandoned streams, and end in STOPPED."""
import subprocess
import os, re, socket, struct, sys, threading, time, urllib.request, xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

RENDERER = sys.argv[1]          # e.g. http://192.168.0.186:49152
HOST_IP = sys.argv[2]           # address the renderer can reach us on
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 12
LEAD = 1.0

def wav(rate, bits, seconds):
    data = rate * 2 * bits // 8 * int(seconds)
    fmt = struct.pack("<HHIIHH", 1, 2, rate, rate * 2 * bits // 8, 2 * bits // 8, bits)
    head = b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 8 + data) + b"WAVE"
    head += b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", data)
    return head, data, b"\0", rate * 2 * bits // 8

def dff(fs, seconds):
    def chunk(tag, payload): return tag + struct.pack(">Q", len(payload)) + payload
    data = fs // 8 * 2 * int(seconds)
    prop = b"SND " + chunk(b"FS  ", struct.pack(">I", fs))
    prop += chunk(b"CHNL", struct.pack(">H", 2) + b"SLFTSRGT") + chunk(b"CMPR", b"DSD \x03DSD")
    body = b"DSD " + chunk(b"FVER", b"\x01\x05\x00\x00") + chunk(b"PROP", prop) + b"DSD " + struct.pack(">Q", data)
    return b"FRM8" + struct.pack(">Q", len(body) + data) + body, data, b"\x69", fs // 8 * 2

TRACKS = {
    "/audioTest.pcm": None,
    "/pcm_a.wav": wav(352800, 32, SECONDS), "/pcm_b.wav": wav(352800, 32, SECONDS),
    "/dsd64.dff": dff(2822400, SECONDS),
    "/dsd512_a.dff": dff(22579200, SECONDS), "/dsd512_b.dff": dff(22579200, SECONDS),
}
lock = threading.Lock()
T0 = time.monotonic()
VERBOSE = os.environ.get("SIM_VERBOSE")
def log(*a):
    if VERBOSE: print(f"{time.monotonic()-T0:7.2f}", *a, flush=True)
active = {"id": 0}
aborted, completed = [], []

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def do_HEAD(self): self.respond(False)
    def do_GET(self): self.respond(True)
    def respond(self, body):
        track = TRACKS.get(self.path)
        if self.path not in TRACKS:
            self.send_error(404); return
        if track is None:   # L16 test tone, parked but never played
            payload = b"\0" * 176400
            self.send_response(200); self.send_header("Content-Type", "audio/L16;rate=44100;channels=2")
            self.send_header("Content-Length", str(len(payload))); self.end_headers()
            if body: self.wfile.write(payload)
            return
        head, size, fill, rate = track
        self.send_response(200)
        self.send_header("Content-Type", "audio/wav" if self.path.endswith(".wav") else "audio/dff")
        self.send_header("Content-Length", str(len(head) + size)); self.end_headers()
        if not body: return
        with lock:
            active["id"] += 1; me = active["id"]
        log("GET start", self.path, self.headers.get("Range"))
        start = time.monotonic(); sent = 0
        self.wfile.write(head)
        block = fill * 65536
        while sent < size:
            with lock:
                if active["id"] != me:       # single media reader: abandon
                    aborted.append((self.path, sent, size)); log("GET aborted", self.path, sent); return
            n = min(len(block), size - sent)
            try: self.wfile.write(block[:n])
            except OSError: aborted.append((self.path + " (client closed)", sent, size)); return
            sent += n
            ahead = sent / rate - (time.monotonic() - start) - LEAD
            if ahead > 0: time.sleep(ahead)
        completed.append(self.path); log("GET done", self.path)

class Server(ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        # A renderer that drops a connection (seek, stop) is normal, not a failure.
        if not isinstance(sys.exc_info()[1], ConnectionError): super().handle_error(request, client_address)

server = Server(("0.0.0.0", 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
BASE = f"http://{HOST_IP}:{server.server_address[1]}"

def soap(service, action, **args):
    ns = f"urn:schemas-upnp-org:service:{service}:1"
    url = {"AVTransport": "AVTransport", "RenderingControl": "RenderingControl", "ConnectionManager": "ConnectionManager"}
    body = "".join(f"<{k}>{v}</{k}>" for k, v in args.items())
    env = (f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
           f's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
           f'<u:{action} xmlns:u="{ns}">{body}</u:{action}></s:Body></s:Envelope>')
    req = urllib.request.Request(CONTROL[service], env.encode(), {
        "Content-Type": 'text/xml; charset="utf-8"', "SOAPACTION": f'"{ns}#{action}"'})
    with urllib.request.urlopen(req, timeout=10) as r:
        root = ET.fromstring(r.read())
    out = root.find(f".//{{{ns}}}{action}Response")
    return {c.tag.split("}")[-1]: (c.text or "") for c in out}

def discover_controls():
    # Find the description by probing common paths (no SSDP needed).
    for path in ("/description.xml", "/desc.xml", "/upnp/desc.xml", "/device.xml", "/rootDesc.xml"):
        try:
            data = urllib.request.urlopen(RENDERER + path, timeout=3).read(); break
        except Exception: data = None
    if data is None: raise SystemExit("description not found")
    root = ET.fromstring(data); ns = {"d": "urn:schemas-upnp-org:device-1-0"}
    controls = {}
    for s in root.iter("{urn:schemas-upnp-org:device-1-0}service"):
        st = s.find("d:serviceType", ns).text; cu = s.find("d:controlURL", ns).text
        name = st.split(":")[-2]
        controls[name] = cu if cu.startswith("http") else RENDERER + ("" if cu.startswith("/") else "/") + cu
    return controls

def didl(path, mime, rate, bits):
    item = (f'<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" xmlns:dc="http://purl.org/dc/elements/1.1/" '
            f'xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/"><item id="t" parentID="0" restricted="1">'
            f'<dc:title>{path}</dc:title><upnp:class>object.item.audioItem.musicTrack</upnp:class>'
            f'<res protocolInfo="http-get:*:{mime}:*" sampleFrequency="{rate}" bitsPerSample="{bits}" '
            f'nrAudioChannels="2">{BASE}{path}</res></item></DIDL-Lite>')
    return item.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

def underruns(since):
    """Underruns the service logged since `since` (epoch seconds), via journalctl."""
    try:
        out = subprocess.run(["sudo", "-n", "journalctl", "-u", "sutge-render", "-o", "cat",
                              "--since", f"@{int(since)}"], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return out.stdout.count("ALSA underrun") if out.returncode == 0 else None

def hw_params():
    try: return open("/proc/asound/Lite/pcm0p/sub0/hw_params").read().replace("\n", " ")
    except OSError: return "?"

def park():
    soap("AVTransport", "SetAVTransportURI", InstanceID=0, CurrentURI=BASE + "/audioTest.pcm",
         CurrentURIMetaData=didl("/audioTest.pcm", "audio/L16;rate=44100;channels=2", 44100, 16))

def meta(path):
    if path.endswith(".wav"): return ("audio/wav", 352800, 32)
    return ("audio/dff", 22579200 if "512" in path else 2822400, 1)

def play_sequence(label, tracks, *_):
    aborted.clear(); completed.clear()
    park()
    soap("AVTransport", "Stop", InstanceID=0)
    soap("AVTransport", "SetAVTransportURI", InstanceID=0, CurrentURI=BASE + tracks[0],
         CurrentURIMetaData=didl(tracks[0], *meta(tracks[0])))
    soap("AVTransport", "Play", InstanceID=0, Speed=1)
    if len(tracks) > 1:
        time.sleep(1.5)
        soap("AVTransport", "SetNextAVTransportURI", InstanceID=0, NextURI=BASE + tracks[1],
             NextURIMetaData=didl(tracks[1], *meta(tracks[1])))
    seen, params, deadline = [], set(), time.monotonic() + SECONDS * len(tracks) + 20
    worst = 0
    stopped_at = None
    started = time.monotonic()
    since = time.time() - 1
    while time.monotonic() < deadline:
        info = soap("AVTransport", "GetPositionInfo", InstanceID=0)
        state = soap("AVTransport", "GetTransportInfo", InstanceID=0)
        uri = info["TrackURI"].replace(BASE, "")
        if uri and (not seen or seen[-1] != uri): seen.append(uri)
        hp = hw_params()
        m = re.search(r"format: (\S+).*rate: (\d+)", hp)
        if m: params.add(f"{m.group(1)}@{m.group(2)}")
        u = underruns(since)
        log("poll", state["CurrentTransportState"], uri, info["RelTime"], "xruns", u, re.sub(r".*state: (\S+).*", r"\1", open("/proc/asound/Lite/pcm0p/sub0/status").read().replace("\n"," ")) if os.path.exists("/proc/asound/Lite/pcm0p/sub0/status") else "?")
        if u is not None: worst = max(worst, u)
        if state["CurrentTransportState"] == "STOPPED" and seen:
            stopped_at = time.monotonic(); break
        time.sleep(0.5)
    status = soap("AVTransport", "GetTransportInfo", InstanceID=0)["CurrentTransportStatus"]
    ended = f"{stopped_at - started:.1f}s" if stopped_at else "never (stuck)"
    park()
    print(f"{label}: tracks={seen} alsa={sorted(params)} status={status} "
          f"completed={completed} aborted={aborted} underruns={worst} stopped={ended}")
    return not aborted and status == "OK" and seen == tracks and worst == 0 and stopped_at is not None

def alsa_state():
    try: return re.search(r"state: (\S+)", open("/proc/asound/Lite/pcm0p/sub0/status").read()).group(1)
    except (OSError, AttributeError): return "closed"

def controls_sequence():
    """Pause, resume and seek during playback, then end in STOPPED."""
    aborted.clear(); completed.clear()
    park(); soap("AVTransport", "Stop", InstanceID=0)
    soap("AVTransport", "SetAVTransportURI", InstanceID=0, CurrentURI=BASE + "/pcm_a.wav",
         CurrentURIMetaData=didl("/pcm_a.wav", *meta("/pcm_a.wav")))
    soap("AVTransport", "Play", InstanceID=0, Speed=1)
    time.sleep(4)
    soap("AVTransport", "Pause", InstanceID=0); time.sleep(1.5)
    paused = soap("AVTransport", "GetTransportInfo", InstanceID=0)["CurrentTransportState"]
    dac_paused = alsa_state()
    held = soap("AVTransport", "GetPositionInfo", InstanceID=0)["RelTime"]; time.sleep(2)
    still = soap("AVTransport", "GetPositionInfo", InstanceID=0)["RelTime"]
    soap("AVTransport", "Play", InstanceID=0, Speed=1); time.sleep(1.5)
    resumed = soap("AVTransport", "GetTransportInfo", InstanceID=0)["CurrentTransportState"]
    target = max(int(SECONDS) - 6, 5)
    soap("AVTransport", "Seek", InstanceID=0, Unit="REL_TIME", Target=f"0:00:{target:02d}"); time.sleep(2)
    after = soap("AVTransport", "GetPositionInfo", InstanceID=0)["RelTime"]
    seconds = lambda t: sum(float(x) * m for x, m in zip(t.split(":"), (3600, 60, 1)))
    deadline, state = time.monotonic() + SECONDS + 15, ""
    while time.monotonic() < deadline:
        state = soap("AVTransport", "GetTransportInfo", InstanceID=0)["CurrentTransportState"]
        if state == "STOPPED": break
        time.sleep(0.5)
    park()
    ok = (paused == "PAUSED_PLAYBACK" and held == still and resumed == "PLAYING"
          and seconds(after) >= target and state == "STOPPED")
    print(f"Controls: paused={paused} dac={dac_paused} held={held}->{still} resumed={resumed} "
          f"seek {target}s -> {after} final={state}")
    return ok

CONTROL = discover_controls()
print("controls:", CONTROL)
print("protocol:", soap("ConnectionManager", "GetProtocolInfo")["Sink"])
print("volume:", soap("RenderingControl", "GetVolume", InstanceID=0, Channel="Master"))
park()
print("park audioTest.pcm (L16): OK")
ONLY = os.environ.get("SIM_ONLY")
results = [
    play_sequence("PCM 352.8k/32 gapless", ["/pcm_a.wav", "/pcm_b.wav"], "audio/wav", 352800, 32),
    ONLY or play_sequence("DSD64", ["/dsd64.dff"], "audio/dff", 2822400, 1),
    ONLY or play_sequence("PCM -> DSD64 (format change)", ["/pcm_b.wav", "/dsd64.dff"]),
    ONLY or controls_sequence(),
    ONLY or play_sequence("DSD512 gapless", ["/dsd512_a.dff", "/dsd512_b.dff"], "audio/dff", 22579200, 1),
]
print("RESULT:", "PASS" if all(results) else "FAIL")
