#!/usr/bin/env python3
"""The Lyrion player on the PC, in hassmic's own PC build: the plugin built for the PC as for an Echo (static: make
host), packed as a sideload and installed with the action button into hassmic's build/hassmic-host under its
build/plugrun-host.  This script is the settings page, and a stand-in Lyrion Music Server: its discovery (UDP 3483), the
control link (TCP 3483), its web port (HTTP 9000: the streams it writes requests for, and JSON-RPC), and a radio
station on the internet that Lyrion has the player fetch directly.  The messages and their order are what a real
Lyrion 9.2.0 sent to this player's code (hassmic's lyrion.c, 2026-11-17).

The hosts are hassmic's tests/peerhost.py, behind a veth pair in a network namespace of their own (tests/run.py
netns(peer=True)): Lyrion at 10.250.0.2, the station at 198.51.100.7.  Run alone, the script starts itself in such a
namespace (unshare -rn).

What it checks: the install's lines and the button; no server entered: the search finds Lyrion and proposes it, the
owner's click takes it and the plugin starts again; HELO (device 12, the capabilities, a MAC of the Echo's node); the
name, and a rename kept; the link's first volume answered with the Echo's, Lyrion's next one the Echo's once it stays,
a fade that leaves the Echo's volume alone; PCM, then FLAC behind it with no gap (STMc, RESP, STMs, STMd, DSCO, STMt,
STMu); FLAC from the middle of a file; a 48 kHz WAV by its header (a new stream at that rate); a station fetched
directly (autostart 3, cont, ICY metadata to META, the title on the card); a group's start at a time (STMl, strm u);
pause, the action button through JSON-RPC both ways; stop; strm t; switched off, the link goes.

Needs a hassmic tree (HASSMIC, default ../echo-dot-assist) with `make host` done and its .venv: make test."""
import re
import asyncio, json, os, re, shutil, signal, struct, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.environ.get("HASSMIC") or os.path.join(HERE, "..", "echo-dot-assist"))
for f in ("hassmic-host", "plugrun-host"):
    if not os.path.exists(os.path.join(ROOT, "build", f)):
        sys.exit(f"no hassmic PC build in {ROOT} (build/{f}): set HASSMIC to a hassmic tree and run `make host` there")
sys.path.insert(0, os.path.join(HERE, "sdk"))
import plugcheck
sys.path.insert(0, os.path.join(ROOT, "tests"))
from webclient import wait_port, Browser
import fake_plugins as fp
import run
import numpy as np
from aiohttp import web

check = fp.check
ID = json.load(open(os.path.join(HERE, "manifest.json")))["id"]
LAN, OUT = "10.250.0.2", "198.51.100.7"
RATE = 44100


def reachable():
    return bool(os.environ.get("HASSMIC_PEER_SOCK")) and os.path.exists(os.environ["HASSMIC_PEER_SOCK"])


# ---------------------------------------------------------------- audio to stream

def tone(freq, secs, rate=RATE, amp=8000):
    k = np.arange(int(secs * rate))
    return np.repeat((amp * np.sin(2 * np.pi * freq * k / rate)).astype("<i2"), 2).reshape(-1, 2)

def crc8(b):
    c = 0
    for x in b:
        c ^= x
        for _ in range(8): c = ((c << 1) ^ 0x07) & 0xff if c & 0x80 else (c << 1) & 0xff
    return c

def crc16(b):
    c = 0
    for x in b:
        c ^= x << 8
        for _ in range(8): c = ((c << 1) ^ 0x8005) & 0xffff if c & 0x8000 else (c << 1) & 0xffff
    return c

def utf8_num(n):
    if n < 0x80: return bytes([n])
    if n < 0x800: return bytes([0xc0 | n >> 6, 0x80 | n & 0x3f])
    return bytes([0xe0 | n >> 12, 0x80 | (n >> 6) & 0x3f, 0x80 | n & 0x3f])

def flac(pcm, block=4096, rate=RATE):
    """FLAC of VERBATIM subframes: its header, and its frames apart (a seek starts at one)"""
    n = len(pcm)
    si = struct.pack(">HH", block, block) + b"\0" * 6 + struct.pack(">Q", rate << 44 | 1 << 41 | 15 << 36 | n) + b"\0" * 16
    frames = []
    for i, at in enumerate(range(0, n, block)):
        blk = pcm[at:at + block]
        h = bytes([0xff, 0xf8, 0x79, 0x18]) + utf8_num(i) + struct.pack(">H", len(blk) - 1)
        h += bytes([crc8(h)])
        f = h + b"".join(b"\x02" + blk[:, c].astype(">i2").tobytes() for c in range(2))
        frames.append(f + struct.pack(">H", crc16(f)))
    return b"fLaC" + bytes([0x80, 0, 0, 34]) + si, frames

def wav(pcm, rate):
    d = pcm.astype("<i2").tobytes()
    return b"RIFF" + struct.pack("<I", 36 + len(d)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 2, rate, rate * 4, 4, 16) + b"data" + struct.pack("<I", len(d)) + d

def icy(pcm_bytes, metaint, title):
    """a station's body: every METAINT bytes of audio, a length byte and the metadata"""
    meta = f"StreamTitle='{title}';".encode(); meta += b"\0" * (-len(meta) % 16)
    out = b""
    for at in range(0, len(pcm_bytes), metaint):
        out += pcm_bytes[at:at + metaint]
        if at + metaint <= len(pcm_bytes): out += (bytes([len(meta) // 16]) + meta) if at == 0 else b"\0"
    return out

# Lyrion's sums (Slim::Player::SqueezePlay, Squeezebox2): what audg carries for a volume
VOLUME_MAP = [0, 1, 1, 1, 2, 2, 2, 3, 3, 4, 5, 5, 6, 6, 7, 8, 9, 9, 10, 11, 12, 13, 14, 15, 16, 16, 17, 18, 19, 20, 22, 23, 24,
              25, 26, 27, 28, 29, 30, 32, 33, 34, 35, 37, 38, 39, 40, 42, 43, 44, 46, 47, 48, 50, 51, 53, 54, 56, 57, 59, 60, 61,
              63, 65, 66, 68, 69, 71, 72, 74, 75, 77, 79, 80, 82, 84, 85, 87, 89, 90, 92, 94, 96, 97, 99, 101, 103, 104, 106,
              108, 110, 112, 113, 115, 117, 119, 121, 123, 125, 127, 128]
def gain16(v):
    if v <= 0: return 0
    db = (v - 100) * 37 / 75 if v > 25 else v * 37 / 25 - 74
    m = 10 ** (db / 20)
    return int(m * 256 + 0.5) * 256 if -30 <= db <= 0 else int(m * 65536 + 0.5)


# ---------------------------------------------------------------- the stand-in Lyrion, on a thread of its own

class Lyrion:
    def __init__(self):
        self.lk = threading.Lock(); self.events = []; self.rpcs = []; self.names = []; self.resp = []; self.meta = []
        self.helo = None; self.w = None; self.links = 0; self.closed = 0; self.streams = {}; self.asked = 0
        self.loop = asyncio.new_event_loop()
        threading.Thread(target=self.loop.run_forever, daemon=True).start()
        asyncio.run_coroutine_threadsafe(self.setup(), self.loop).result(10)

    async def setup(self):
        loop = asyncio.get_running_loop()
        lyrion = self
        class Disc(asyncio.DatagramProtocol):
            def connection_made(self, t): self.t = t
            def datagram_received(self, d, addr):
                if not d.startswith(b"e"): return
                lyrion.asked += 1
                tlv = lambda t, v: t + bytes([len(v)]) + v
                self.t.sendto(b"E" + tlv(b"NAME", b"fake-lms") + tlv(b"IPAD", LAN.encode()) + tlv(b"JSON", b"9000") + tlv(b"VERS", b"9.2.0"), addr)
        await loop.create_datagram_endpoint(Disc, sock=run.other_socket("udp", "0.0.0.0", 3483))
        await asyncio.start_server(self.client, sock=run.other_socket("tcp", LAN, 3483, 4))
        for host, port in ((LAN, 9000), (OUT, 8000)):
            app = web.Application(); app.router.add_get("/stream", self.http_stream); app.router.add_post("/jsonrpc.js", self.http_rpc)
            r = web.AppRunner(app); await r.setup(); await web.SockSite(r, run.other_socket("tcp", host, port, 8)).start()

    async def client(self, r, w):
        with self.lk: self.w = w; self.links += 1
        try:
            while True:
                h = await r.readexactly(8)
                op, n = h[:4].decode(), struct.unpack(">I", h[4:])[0]
                d = await r.readexactly(n)
                with self.lk:
                    if op == "HELO": self.helo = d
                    elif op == "STAT": self.events.append((d[:4].decode(), d, time.monotonic()))
                    elif op == "SETD": self.names.append(d[1:].rstrip(b"\0").decode())
                    elif op == "RESP": self.resp.append(d.decode(errors="replace"))
                    elif op == "META": self.meta.append(d.decode(errors="replace"))
                    elif op == "DSCO": self.events.append(("DSCO", d, time.monotonic()))
        except (asyncio.IncompleteReadError, ConnectionError): pass
        with self.lk: self.closed += 1

    async def http_stream(self, req):
        body, headers = self.streams[req.query["t"]]
        resp = web.StreamResponse(headers=headers); await resp.prepare(req)
        for at in range(0, len(body), 65536): await resp.write(body[at:at + 65536])
        return resp

    async def http_rpc(self, req):
        with self.lk: self.rpcs.append(json.loads(await req.text())["params"])
        return web.json_response({"result": {}})

    def send(self, op, payload=b""):
        m = op.encode() + payload
        self.loop.call_soon_threadsafe(self.w.write, struct.pack(">H", len(m)) + m)

    def strm(self, cmd, autostart=b"1", fmt=b"p", size=b"1", rate=b"3", ch=b"2", endian=b"1", arg=0, path=b"", host=None, port=9000, out_threshold=1):
        req = b"GET " + path + b" HTTP/1.0\r\n\r\n" if path else b""
        ip = bytes(map(int, host.split("."))) if host else b"\0\0\0\0"
        self.send("strm", cmd + autostart + fmt + size + rate + ch + endian + bytes([1, 0, 0, 0, 0, out_threshold, 0])
                  + struct.pack(">IH", arg, port if path else 0) + ip + req)

    def audg(self, v):
        g = gain16(v)
        self.send("audg", struct.pack(">IIBBII", VOLUME_MAP[v], VOLUME_MAP[v], 1, 255, g, g))

    def wait(self, name, after=0, secs=6.0):
        t0 = time.monotonic()
        while True:
            with self.lk:
                for i in range(after, len(self.events)):
                    if self.events[i][0] == name: return i
            if time.monotonic() - t0 > secs: return None
            time.sleep(0.03)

    def n(self):
        with self.lk: return len(self.events)


def stat_fields(d):
    return struct.unpack(">I", d[25:29])[0], struct.unpack(">I", d[43:47])[0]

def played(path):
    pcm = np.frombuffer(open(path, "rb").read(), dtype="<i2") if os.path.exists(path) else np.zeros(0, "<i2")
    return pcm[: len(pcm) // 2 * 2].reshape(-1, 2)[:, 0].astype(float)

def freq_at(x, at, rate=RATE):
    seg = x[at:at + rate // 4]
    return int(np.argmax(np.abs(np.fft.rfft(seg * np.hanning(len(seg))))) * rate / len(seg)) if len(seg) == rate // 4 else 0

def music_span(x, level=100):
    nz = np.flatnonzero(np.abs(x) > level)
    return x[nz[0]:nz[-1] + 1] if len(nz) else x[:0]


def scenario(lms):
    top = tempfile.mkdtemp(); state = os.path.join(top, "state"); os.mkdir(state); log = os.path.join(top, "log")
    for k in ("author", "index"): plugcheck.otatool.keygen(os.path.join(top, k + ".key"), os.path.join(top, k + ".pub"))
    pkg = os.path.join(top, "pkg.hmp"); music = os.path.join(state, "plug.raw")
    plugcheck.pack(f"{HERE}/manifest.json", f"{HERE}/build/{ID}-host", os.path.join(top, "author.key"), pkg, license_=f"{HERE}/LICENSE", arch="x86_64")
    open(os.path.join(state, "config"), "w").write("plugins=on\nplugins_community=on\n")
    own = f"plugin {ID}: "
    plog = lambda: [l.split(own, 1)[1] for l in open(log, errors="replace").read().splitlines() if own in l]
    def says(text, n0=0, secs=15): return fp.until(lambda: any(text in l for l in plog()[n0:]), secs)
    proc = fp.start(state, log, env={"HASSMIC_PLUG_MUSIC": music})
    try:
        wait_port(fp.PORT, fp.WEB)
        b = Browser(fp.WEB)
        check(b.login_with_button(proc), "logged in with the button")
        st, r = fp.upload(b, open(pkg, "rb").read())
        lines = [c["line"] for c in r.get("caps", [])]
        check(st == 200 and r.get("button") is True, f"the package checks and waits for the button: {st} {r.get('error')}")
        print("     the install's lines:\n       " + "\n       ".join(lines))
        check(any("speaker" in l for l in lines) and any("volume" in l.lower() for l in lines) and any("internet" in l for l in lines)
              and any("3483" in l for l in lines), "  one line per capability: the speaker, the volume, the internet, the server's ports")
        fp.post(b, "/api/plugins/install"); proc.send_signal(signal.SIGUSR2)
        ok = fp.until(lambda: (fp.plug(b, ID) or {}).get("state") == "running", 20)
        check(ok, "installed with the button, it runs")
        if not ok: return

        # ---- no server: the search finds Lyrion, proposes it; the owner's click takes it
        check(says("looking for one on the network") and fp.until(lambda: lms.asked > 0, 10), "no server entered: it searches (UDP 3483)")
        check(says(f'found Lyrion "fake-lms" 9.2.0 at {LAN}: proposed'), f"Lyrion answered: proposed: {plog()[-2:]}")
        p = fp.plug(b, ID) or {}
        check([x.get("value") for x in p.get("proposals", [])] == [LAN], f"  on its card: {p.get('proposals')}")
        st, r = fp.post(b, f"/api/plugins/{ID}/propose", f"take server {LAN}")
        ok = st == 200 and fp.until(lambda: lms.helo is not None, 20)
        check(ok, f"the owner takes it: the plugin starts again, links, HELO ({st} {r})")
        if not ok: return

        h = lms.helo or bytes(64); caps = h[36:].decode(errors="replace")
        mac = ":".join(f"{x:02x}" for x in h[2:8])
        check(h[0] == 12 and h[2] == 0x02, f"HELO: device 12, a locally administered id {mac}")
        for c in ("Model=squeezelite", "AccuratePlayPoints=1", "MaxSampleRate=48000", ",flc", ",pcm", ",mp3"):
            check(c in caps, f"  capabilities have {c}")
        m = re.search(r"ModelName=([^,]*)", caps)
        check(m and m.group(1).endswith(" (hassmic)") and "=" not in m.group(1),
              f"  capabilities have ModelName=<the Echo's model> (hassmic), with no comma or '=' in it ({caps!r})")

        lms.send("setd", b"\0")
        check(fp.until(lambda: lms.names[-1:] == ["Echo Plug"]), f"setd 0 asked: the Echo's name ({lms.names})")
        lms.send("setd", b"\0Kitchen\0")
        check(fp.until(lambda: lms.names[-1:] == ["Kitchen"]) and says('named "Kitchen" in Lyrion'), "renamed in Lyrion: kept, and said back")

        # ---- volume
        echo_vol = b.state()["volume"]
        lms.audg(77)
        check(fp.until(lambda: [mac, ["mixer", "volume", str(echo_vol)]] in lms.rpcs), f"the link's first volume: the Echo's {echo_vol} to Lyrion ({lms.rpcs})")
        lms.audg(47)
        check(fp.until(lambda: (b.state() or {}).get("volume") == 47, 5), "Lyrion's volume 47 is the Echo's once it stays")
        n_rpc = len(lms.rpcs)
        for v in (40, 33, 25, 18, 10, 4): lms.audg(v); time.sleep(0.05)
        lms.send("audg", struct.pack(">IIBBII", 0, 0, 1, 255, 0, 0)); time.sleep(0.05)
        lms.audg(47); time.sleep(1.5)
        check(b.state()["volume"] == 47 and len(lms.rpcs) == n_rpc, "a fade leaves the Echo's volume alone, nothing back to Lyrion")

        # ---- PCM, then FLAC behind it: gapless
        a = tone(440, 2.0); hd, fr = flac(tone(660, 2.0))
        lms.streams["1"] = (a.tobytes(), {"Content-Type": "audio/L16"})
        lms.streams["2"] = (hd + b"".join(fr), {"Content-Type": "audio/flac"})
        lms.streams["3"] = (b"".join(fr[10:]), {"Content-Type": "audio/flac"})
        ev0 = lms.n()
        lms.strm(b"s", path=b"/stream?t=1")
        for e in ("STMc", "STMs", "STMd", "DSCO"):
            check(lms.wait(e, ev0) is not None, f"track 1 (PCM): {e}")
        check(any(re.match(r"HTTP/1\.[01] 200 ", x) for x in lms.resp), "  RESP: the stream's header")
        lms.strm(b"s", fmt=b"f", size=b"?", rate=b"?", ch=b"?", endian=b"?", path=b"/stream?t=2")
        i1 = lms.wait("STMs", ev0); i2 = lms.wait("STMs", (i1 or 0) + 1, 8)
        check(i2 is not None, "track 2 (FLAC): STMs as its first frames reach the speaker")
        time.sleep(1.2)
        with lms.lk: ts = [stat_fields(e[1]) for e in lms.events[i2 or 0:] if e[0] == "STMt"]
        els = [e for _, e in ts]
        check(len(els) >= 1 and els == sorted(els) and 300 < els[-1] <= 2100, f"STMt: track 2's elapsed time, growing: {els}")
        check(lms.wait("STMu", ev0, 8) is not None, "both played out: STMu")
        x = music_span(played(music))
        check(abs(len(x) / RATE - 4.0) < 0.03, f"4 s of music (2 s PCM + 2 s FLAC): {len(x) / RATE:.3f} s")
        check(freq_at(x, RATE // 2) == 440 and freq_at(x, int(RATE * 2.5)) == 660, "  440 Hz, then 660 Hz")
        quiet = np.abs(x) < 50
        runs = np.diff(np.flatnonzero(np.diff(np.concatenate([[0], quiet.astype(int), [0]]))))[::2] if quiet.any() else np.zeros(1)
        check(runs.max() <= 3, f"  no gap at the join (longest quiet run {int(runs.max())} samples)")

        # ---- FLAC from the middle; a 48 kHz WAV
        ev0 = lms.n(); n0 = len(plog())
        lms.strm(b"s", fmt=b"f", size=b"?", rate=b"?", ch=b"?", endian=b"?", path=b"/stream?t=3")
        u = lms.wait("STMu", ev0, 8)
        check(u is not None and says("from the middle", n0), f"FLAC from the middle of a file: played ({u}, {[e[0] for e in lms.events[ev0:]]})")
        lms.streams["4"] = (wav(tone(880, 1.0, 48000), 48000), {"Content-Type": "audio/wav"})
        ev0 = lms.n(); l0 = len(open(log).read())
        lms.strm(b"s", fmt=b"p", size=b"?", rate=b"?", ch=b"?", endian=b"?", path=b"/stream?t=4")
        check(lms.wait("STMu", ev0, 8) is not None and fp.logged(log, "plugin stream 48000 Hz", l0), "a WAV by its header: a stream at 48 kHz, played")

        # ---- a station fetched directly: autostart 3, cont with the metadata interval, ICY titles to META
        body = icy(tone(550, 3.0).tobytes(), 8192, "Radio Test - Song")
        lms.streams["5"] = (body, {"Content-Type": "audio/L16", "icy-metaint": "8192"})
        ev0 = lms.n()
        lms.strm(b"s", autostart=b"3", fmt=b"p", path=b"/stream?t=5", host=OUT, port=8000)
        check(fp.until(lambda: any("icy-metaint" in x for x in lms.resp), 8), "a station on the internet: its header to Lyrion (RESP)")
        lms.send("cont", struct.pack(">IB", 8192, 0))
        check(fp.until(lambda: any("Radio Test - Song" in m for m in lms.meta), 8), f"  cont: it plays, the title to Lyrion (META): {lms.meta[-1:]}")
        check(fp.until(lambda: "Radio Test" in json.dumps(fp.plug(b, ID) or {}), 5), "  and on the plugin's card")
        check(lms.wait("STMu", ev0, 10) is not None, "  played out")

        # ---- a group's start: STMl, then strm u at a time in the player's jiffies
        lms.streams["6"] = (tone(440, 3.0).tobytes(), {"Content-Type": "audio/L16"})
        ev0 = lms.n()
        lms.strm(b"s", autostart=b"0", path=b"/stream?t=6")
        il = lms.wait("STMl", ev0)
        check(il is not None, "autostart 0: STMl once buffered")
        time.sleep(0.3)
        check(lms.wait("STMs", ev0, 0.1) is None, "  and nothing plays before strm u")
        jif = stat_fields(lms.events[il][1])[0] if il is not None else 0
        t_u = time.monotonic()
        lms.strm(b"u", arg=(jif + 1000) & 0xffffffff)
        check(lms.wait("STMr", ev0) is not None, "  strm u: STMr")
        i_s = lms.wait("STMs", ev0, 3)
        took = lms.events[i_s][2] - t_u if i_s is not None else -1
        check(0.3 < took < 1.2, f"  it starts at the time it was given: {took:.2f} s after strm u")

        # ---- pause, and the action button through JSON-RPC
        time.sleep(0.3)
        n_rpc = len(lms.rpcs); proc.send_signal(signal.SIGUSR2)
        check(fp.until(lambda: [mac, ["pause", "1"]] in lms.rpcs[n_rpc:]), "the action button while it plays: Lyrion asked to pause")
        ev0 = lms.n(); lms.strm(b"p", arg=0)
        check(lms.wait("STMp", ev0) is not None and fp.until(lambda: (fp.plug(b, ID) or {}).get("music") == "paused"), "strm p: STMp, its card says paused")
        n_rpc = len(lms.rpcs); proc.send_signal(signal.SIGUSR2)
        check(fp.until(lambda: [mac, ["pause", "0"]] in lms.rpcs[n_rpc:]), "pressed again: Lyrion asked to play")
        lms.strm(b"u", arg=0)
        check(lms.wait("STMr", ev0) is not None and fp.until(lambda: (fp.plug(b, ID) or {}).get("music") == "playing"), "strm u: STMr, playing")
        ev0 = lms.n(); l0 = len(open(log).read()); lms.strm(b"q")
        check(lms.wait("STMf", ev0) is not None and fp.logged(log, "audio: plugin stream closed", l0), "strm q: STMf, its stream closed")
        lms.strm(b"t", arg=0x12345678)
        it = lms.wait("STMt", ev0)
        check(it is not None and lms.events[it][1][47:51] == struct.pack(">I", 0x12345678), "strm t: STMt with the server's stamp")

        # ---- off: the link goes
        c0 = lms.closed
        fp.post(b, f"/api/plugins/{ID}/enable", "off")
        check(fp.until(lambda: lms.closed > c0, 8), "switched off: the link closed")
    finally:
        proc.terminate()
        try: proc.wait(5)
        except subprocess.TimeoutExpired: proc.kill()
        mark = f"HASSMIC_STATE={state}".encode()
        for p in os.listdir("/proc"):
            if not p.isdigit() or int(p) == os.getpid(): continue
            try:
                if mark in open(f"/proc/{p}/environ", "rb").read().split(b"\0"): os.kill(int(p), signal.SIGKILL)
            except OSError: pass
    if check.failed:
        print("---- log"); print(open(log, errors="replace").read()[-8000:])
    shutil.rmtree(top)


def main():
    check.failed = False
    scenario(Lyrion())
    print(f"{ID}: " + ("FAILED" if check.failed else "all passed"))
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    if not reachable():
        if os.environ.get("HASSMIC_NETNS_DONE"): sys.exit("test.py: no other host in this namespace (hassmic's tests/run.py netns(peer=True))")
        os.environ["HASSMIC_NETNS_DONE"] = "1"
        os.execvp("unshare", run.netns([sys.executable, os.path.abspath(__file__)] + sys.argv[1:], peer=True))
    try: main()
    finally:
        d = os.path.dirname(os.environ.get("HASSMIC_PEER_SOCK", "")) if reachable() else ""
        if d and os.path.basename(d).startswith("hassmic-peer."):
            for f in os.listdir(d): os.unlink(os.path.join(d, f))
            os.rmdir(d)
