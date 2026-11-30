#!/usr/bin/env python3
"""The plugin's ARM program (build/lyrion) under qemu-arm user mode against a stand-in broker on a socketpair: what
the PC test cannot show, the 32-bit layouts (recvmsg's msghdr and the descriptor in SCM_RIGHTS, poll, send's flags), a
static musl program for ARMv7 starting, its threads.  Not the sandbox: qemu takes no guest filter (hassmic's
docs/plugins.md 5.8); plugcheck.py elf has looked at the file, and the run on an Echo is the proof.

    tools/armsmoke.py <qemu-arm> <program> <name for the output>

The broker's side, written from sdk/PROTOCOL.md: HELLO -> WELCOME (node "echo-arm"), CONFIG (a server entered) ->
READY; a PING answered; the CONNECT its tick makes (net.server, entry 0, port 3483) answered with a TCP socket to a
stand-in Lyrion here: HELO from it (device 12, Squeezelite's capabilities), its name asked (setd 0: STORE_GET "name"
answered NOT_FOUND, so the Echo's: SETD "Echo"), strm t answered with STMt and the stamp; then STOP, and it ends."""
import array, json, os, select, socket, struct, subprocess, sys

qemu, program, pid = sys.argv[1], sys.argv[2], sys.argv[3]
HELLO, WELCOME, CONFIG, READY, PING, PONG, STOP, OK, ERR = 1, 2, 4, 5, 6, 7, 8, 10, 11
STORE_GET, STORE_VALUE, CONNECT = 40, 41, 60
ERR_NOT_FOUND = 6
REQUIRES = list(json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "manifest.json")))["requires"].items())


def s(t): b = t if isinstance(t, bytes) else t.encode(); return struct.pack("<H", len(b)) + b
def msg(kind, mid, body=b""): return struct.pack("<HHI", kind, 0, mid) + body
def rs(b, at): n, = struct.unpack_from("<H", b, at); return b[at + 2:at + 2 + n], at + 2 + n


def hello_scopes(b):
    if len(b) < 6: return None
    n, = struct.unpack_from("<H", b, 4); at, out = 6, {}
    for _ in range(n):
        if at + 2 > len(b): return None
        k, = struct.unpack_from("<H", b, at)
        if at + 2 + k + 2 > len(b): return None
        out[b[at + 2:at + 2 + k].decode()] = struct.unpack_from("<H", b, at + 2 + k)[0]; at += 2 + k + 2
    return out if at == len(b) else None


def main():
    ok = True
    def say(good, what):
        nonlocal ok
        print(("ok   " if good else "FAIL ") + f"{pid}: {what}"); ok = ok and bool(good)

    lms = socket.socket(); lms.bind(("127.0.0.1", 0)); lms.listen(1); lms.settimeout(10)
    broker, plugin = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    fd = plugin.fileno()
    proc = subprocess.Popen(["sh", "-c", f'exec "$0" "$1" 3<&{fd} {fd}<&-', qemu, program], pass_fds=(fd,),
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    plugin.close()
    broker.settimeout(10)

    def get():
        d = broker.recv(32768)
        if not d: raise EOFError("the plugin closed its control socket")
        k, _, mid = struct.unpack_from("<HHI", d)
        return k, mid, d[8:]

    def answer(k, mid, b):
        if k == STORE_GET:
            broker.send(msg(ERR, mid, struct.pack("<H", ERR_NOT_FOUND))); return 1
        return 0

    def slim_read(c, op):
        """the next message OP from the player (opcode, length, body), others skipped"""
        while True:
            h = b""
            while len(h) < 8:
                d = c.recv(8 - len(h))
                if not d: raise EOFError("the player closed the link")
                h += d
            n, = struct.unpack(">I", h[4:]); body = b""
            while len(body) < n: body += c.recv(n - len(body))
            if h[:4] == op: return body

    try:
        k, mid, b = get()
        offered = hello_scopes(b) if k == HELLO else None
        say(offered is not None and all(offered.get(n, 0) >= v for n, v in REQUIRES), f"HELLO first, offering every scope the manifest requires")
        broker.send(msg(WELCOME, mid, struct.pack("<I", 1) + s("Echo Dot 2") + s("echo-arm") + s("Echo") + s("")
                        + struct.pack("<H", len(REQUIRES)) + b"".join(s(n) + struct.pack("<H", v) for n, v in REQUIRES)))
        cfg = [("server", "lms"), ("web_port", ""), ("trace", "0")]
        broker.send(msg(CONFIG, 0, struct.pack("<H", len(cfg)) + b"".join(s(a) + s(v) for a, v in cfg)))
        while True:
            k, mid, b = get()
            if not answer(k, mid, b): break
        say(k == READY, f"READY after the first CONFIG (type {k})")
        broker.send(msg(PING, 77))
        seen = set(); c = None
        while len(seen) < 2:
            k, mid, b = get()
            if k == PONG: say(mid == 77, "PONG with the PING's id"); seen.add("pong")
            elif k == CONNECT:
                port, = struct.unpack_from("<H", b, len(b) - 2)
                say(b[0] == 5 and b[1] == 0 and port == 3483, f"CONNECT from its tick: net.server, entry 0, port 3483: {b.hex()}")
                u = socket.create_connection(lms.getsockname())
                broker.sendmsg([msg(OK, mid)], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [u.fileno()]))]); u.close()
                c, _ = lms.accept(); c.settimeout(10)
                seen.add("connect")
            elif not answer(k, mid, b): say(False, f"an unexpected message, type {k}"); break
        h = slim_read(c, b"HELO"); caps = h[36:].decode(errors="replace")
        say(h[0] == 12 and h[2] == 0x02 and "Model=squeezelite" in caps and "flc,pcm,mp3" in caps, f"HELO: device 12, its id, {caps}")
        def slim(op, body): m = op + body; c.sendall(struct.pack(">H", len(m)) + m)
        slim(b"setd", b"\0")
        while not select.select([c], [], [], 0.05)[0]:              # (its STORE_GET "name" goes through the broker)
            if select.select([broker], [], [], 0)[0]: k, mid, b = get(); answer(k, mid, b)
        say(slim_read(c, b"SETD") == b"\0Echo\0", "setd 0: the Echo's name, nothing stored")
        slim(b"strm", b"t" + b"0" * 13 + struct.pack(">I", 0x12345678) + b"\0" * 6)
        st = slim_read(c, b"STAT")
        say(st[:4] == b"STMt" and st[47:51] == struct.pack(">I", 0x12345678), "strm t: STMt with the stamp")
        broker.send(msg(STOP, 0))
        while select.select([broker], [], [], 3)[0]:
            try: k, mid, b = get()
            except (EOFError, OSError): break
            answer(k, mid, b)
        say(proc.wait(5) == 0, "ends at STOP")
    except Exception as e:
        say(False, f"{type(e).__name__}: {e}")
    finally:
        if proc.poll() is None: proc.kill()
        err = proc.stderr.read().decode(errors="replace")
        if not ok: print("---- its stderr\n" + err)
    print(f"{pid} on ARM: " + ("all passed" if ok else "FAILED"))
    sys.exit(0 if ok else 1)


main()
