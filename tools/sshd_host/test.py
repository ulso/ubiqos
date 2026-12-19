#!/usr/bin/env python3
"""sshd against this machine's own ssh, sftp and scp: test.py PATH/TO/sshd [PART ...]

Each part has a server of its own, in a directory made for it, with a password
made up here, and they run side by side. Every check is one line; the exit
status is the number that failed.
"""
import os, secrets, signal, socket, struct, subprocess, sys, tempfile, threading, time

SSHD = os.path.abspath(sys.argv[1])
PARTS = ["shell", "copies", "directories", "protocol", "several", "room", "rubbish", "small"]
if len(sys.argv) != 3:
    ps = [subprocess.Popen([sys.executable, __file__, SSHD, p], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
          for p in (sys.argv[2:] or PARTS)]
    n = 0
    for p in ps: print(p.communicate()[0], end="", flush=True); n += p.returncode
    print(f"\n{n} failed"); sys.exit(n)
PART = sys.argv[2]
W = tempfile.mkdtemp(prefix="sshd-host-")
ROOT = W + "/root"
for d in ("sd", "tmp", "var"): os.makedirs(f"{ROOT}/{d}")
open(ROOT + "/var/utc", "w").write("1797672000\n")
open(ROOT + "/var/uptime", "w").write("3600.123\n")
PASS = secrets.token_hex(12)
s = socket.socket(); s.bind(("127.0.0.1", 0)); PORT = s.getsockname()[1]; s.close()

ask = W + "/ask"
open(ask, "w").write("#!/bin/sh\necho \"$TEST_PASS\"\n"); os.chmod(ask, 0o700)
ENV = dict(os.environ, SSH_ASKPASS=ask, SSH_ASKPASS_REQUIRE="force", TEST_PASS=PASS)
OPTS = ["-F", "/dev/null", "-o", f"UserKnownHostsFile={W}/known", "-o", "StrictHostKeyChecking=accept-new",
        "-o", "NumberOfPasswordPrompts=1", "-o", "PubkeyAuthentication=no", "-o", "LogLevel=ERROR"]
H = "board@127.0.0.1"
SSH  = ["ssh", *OPTS, "-p", str(PORT), H]
SCP  = ["scp", *OPTS, "-P", str(PORT)]
SFTP = ["sftp", *OPTS, "-P", str(PORT)]

log = open(W + "/sshd.log", "wb")
def start(**extra):
    p = subprocess.Popen([SSHD, str(PORT)], stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                         env=dict(os.environ, SSHD_ROOT=ROOT, SSHD_PASS=PASS, **extra))
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", PORT), 0.2).close(); break
        except OSError: time.sleep(0.05)
    return p
server = start(**({"SSHD_POOL": "29000"} if PART == "small" else {"SSHD_SLOW": "3"} if PART in ("several", "room") else {}))

bad = 0
def check(name, ok, why=""):
    global bad
    if not ok: bad += 1
    print(("ok    " if ok else "FAIL  ") + f"{PART:12}" + name + ("" if ok else f"   {str(why)[-600:]}"), flush=True)

def run(cmd, inp=None, t=60, env=ENV):
    try: return subprocess.run(cmd, input=inp, capture_output=True, timeout=t, env=env)
    except subprocess.TimeoutExpired as e: return subprocess.CompletedProcess(cmd, 99, e.stdout or b"", b"TIMEOUT " + (e.stderr or b""))

def sftp(batch, t=60): return run([*SFTP, "-o", "BatchMode=no", "-b", "-", H], batch.encode(), t)
def blob(n): return os.urandom(n)
def put(path, data): open(path, "wb").write(data)
def get(path): return open(path, "rb").read()

# --- the shell ---
if PART == "shell":
    r = subprocess.Popen([*SSH[:-1], "-tt", H], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=ENV)
    r.stdin.write(b"echo shell-$((6*7))\n"); r.stdin.flush(); time.sleep(1.5)
    r.stdin.write(b"exit\n"); r.stdin.flush()
    try: out = r.communicate(timeout=20)[0]
    except subprocess.TimeoutExpired: r.kill(); out = b"TIMEOUT"
    check("a shell answers and ends", b"shell-42\r\n" in out and r.returncode == 0, (out, r.returncode))
    r = run([*SSH[:-1], "-o", "KexAlgorithms=curve25519-sha256", H, "-s", "nonsense"])
    check("an unknown subsystem is refused", r.returncode != 0 and b"subsystem request failed" in r.stderr, r.stderr)
    t0 = time.time(); put(ROOT + "/sd/rk", blob(900_000))
    r = run([*SCP, "-o", "RekeyLimit=200K", f"{H}:/sd/rk", W + "/rk"])
    check("new keys in mid-session are refused, not waited for", r.returncode != 0 and time.time() - t0 < 20, r.stderr)
    r = run(SSH, b"", env=dict(ENV, TEST_PASS="wrong"))
    check("a wrong password is refused", r.returncode == 255 and b"denied" in r.stderr, r.stderr)

# --- copies, of awkward lengths ---
if PART == "copies":
    put(W + "/old", b"old"); os.utime(W + "/old", (1700000000, 1700000000))
    r1 = run([*SCP, "-p", W + "/old", f"{H}:/sd/old"]); r2 = run([*SCP, "-p", f"{H}:/sd/old", W + "/back"])
    check("a date there and back with scp -p", r1.returncode == r2.returncode == 0 and os.stat(ROOT + "/sd/old").st_mtime == os.stat(W + "/back").st_mtime == 1700000000,
          (r1.stderr, r2.stderr, os.path.exists(W + "/back") and os.stat(W + "/back").st_mtime))
    r = sftp("ls -l /sd\nput " + W + "/old /sd/new\nls -ln /sd\n"); check("the date is in a listing, with its year", b"Nov 14  2023 old" in r.stdout, r.stdout + r.stderr)
    check("and without -p it is today's", time.time() - os.stat(ROOT + "/sd/new").st_mtime < 60)
    for n in (0, 1, 511, 512, 513, 4083, 4096, 32767, 32768, 32769, 100001, 3_000_000):
        d = blob(n); put(W + "/up", d)
        r = run([*SCP, W + "/up", f"{H}:/sd/f{n}"])
        ok = r.returncode == 0 and get(f"{ROOT}/sd/f{n}") == d
        r2 = run([*SCP, f"{H}:/sd/f{n}", W + "/down"])
        check(f"scp {n} bytes there and back", ok and r2.returncode == 0 and get(W + "/down") == d, (r.stderr, r2.stderr))
    d = blob(1000); put(W + "/up", d)
    run([*SCP, W + "/up", f"{H}:/sd/f100001"])
    check("a shorter file replaces a longer", get(ROOT + "/sd/f100001") == d)
    r = run([*SCP, "-p", W + "/up", f"{H}:sd/relative"])
    check("scp -p, and a path from home", r.returncode == 0 and get(ROOT + "/sd/relative") == d, r.stderr)

# --- directories ---
if PART == "directories":
    put(W + "/up", blob(1000)); put(ROOT + "/sd/relative", blob(700)); put(ROOT + "/sd/f513", blob(513))
    os.makedirs(W + "/tree/a/b")
    for i in range(60): put(f"{W}/tree/a/b/file with a long name, number {i}.txt", b"%d" % i)
    put(W + "/tree/top", b"top")
    r = run([*SCP, "-r", W + "/tree", f"{H}:/sd/"])
    r2 = run([*SCP, "-r", f"{H}:/sd/tree", W + "/back"])
    d = run(["diff", "-r", W + "/tree", W + "/back"])
    check("scp -r there and back", r.returncode == 0 and r2.returncode == 0 and d.returncode == 0, (r.stderr, r2.stderr, d.stdout))
    r = sftp("ls -la /sd/tree/a/b\n")
    check("a listing of sixty", r.stdout.count(b"number") == 60 and r.stdout.count(b" ..") == 1 and r.stdout.count(b"drwx") == 2, r.stdout)
    r = sftp("ls -l /\npwd\n")
    check("the root lists the volumes", all(x in r.stdout for x in (b" sd", b" tmp", b"Remote working directory: /")), r.stdout)
    r = sftp("mkdir /sd/new\nmkdir /sd/empty\nls -a /sd/empty\nrename /sd/relative /sd/new/moved\nrm /sd/f513\nrmdir /sd/empty\n")
    check("mkdir, rename, rm, rmdir", r.returncode == 0 and os.path.exists(ROOT + "/sd/new/moved")
          and not os.path.exists(ROOT + "/sd/f513") and not os.path.exists(ROOT + "/sd/empty"), r.stderr)
    for what, batch in (("a directory with files in it", "rmdir /sd/new\n"), ("a file that is not there", "get /sd/none\n"),
                        ("a directory that is not there", "put %s /sd/none/x\n" % (W + "/up")), ("mkdir twice", "mkdir /sd/new\n"),
                        ("a link", "ln -s /sd/a /sd/b\n"), ("writing in /var", "put %s /var/x\n" % (W + "/up"))):
        r = sftp(batch)
        check("refused: " + what, r.returncode != 0 and server.poll() is None and b"TIMEOUT" not in r.stderr, (r.stdout, r.stderr))
    put(ROOT + "/sd/wificfg.txt", b"secret")
    r = run([*SCP, f"{H}:/sd/WIFICFG.TXT", W + "/stolen"])
    check("a file with a password in it cannot be read", r.returncode != 0 and b"ermission denied" in r.stderr and not os.path.exists(W + "/stolen"), r.stderr)
    r = sftp("rename /sd/wificfg.txt /sd/readable\n")
    check("nor renamed to one that can", r.returncode != 0 and os.path.exists(ROOT + "/sd/wificfg.txt"), r.stderr)
    r = run([*SCP, f"{H}:/sd/new/../../../sd/./new//moved", W + "/down"])
    check("a path with dots in it", r.returncode == 0 and get(W + "/down") == get(ROOT + "/sd/new/moved"), r.stderr)
    r = sftp("ls /sd/" + "x" * 70 + "\nls /" + "/".join(["y" * 40] * 5) + "\n")
    check("names too long to keep are refused", r.returncode != 0 and server.poll() is None, r.stderr)

# --- what sftp itself never does: our own client, over ssh -s ---
class Raw:
    def __init__(self):
        self.p = subprocess.Popen([*SSH, "-s", "sftp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=ENV)
        self.id = 0
        self.p.stdin.write(struct.pack(">IBI", 5, 1, 3)); self.p.stdin.flush()
        t, b = self.read(); assert t == 2
        self.version = b
    def read(self):
        n = struct.unpack(">I", self.p.stdout.read(4))[0]
        b = self.p.stdout.read(n); return b[0], b[1:]
    def send(self, t, *parts):
        self.id += 1
        b = bytes([t]) + struct.pack(">I", self.id)
        for x in parts: b += struct.pack(">I", len(x)) + x if isinstance(x, bytes) else x[0]
        self.p.stdin.write(struct.pack(">I", len(b)) + b); self.p.stdin.flush()
        return self.id
    def ask(self, t, *parts):
        i = self.send(t, *parts); r, b = self.read()
        assert struct.unpack(">I", b[:4])[0] == i, "answers out of order"
        return r, b[4:]
    def code(self, t, *parts):
        r, b = self.ask(t, *parts); assert r == 101, r
        return struct.unpack(">I", b[:4])[0]
    def open(self, path, flags):
        r, b = self.ask(3, path, (struct.pack(">II", flags, 0),))
        return b[4:] if r == 102 else struct.unpack(">I", b[:4])[0]
    def data(self, h, off, n):
        r, b = self.ask(5, h, (struct.pack(">QI", off, n),))
        return b[4:] if r == 103 else struct.unpack(">I", b[:4])[0]
    def write(self, h, off, d): return self.code(6, h, (struct.pack(">Q", off),), d)
    def size(self, path):
        r, b = self.ask(17, path); return struct.unpack(">IQ", b[:12])[1] if r == 105 else None
    def close(self): self.p.stdin.close(); return self.p.wait(20)
raw_u = lambda *a: (struct.pack(*a),)
R, WR, AP, CR, TR, EX = 1, 2, 4, 8, 16, 32


if PART == "protocol":
    x = Raw()
    check("the version offers posix-rename", b"posix-rename@openssh.com" in x.version)
    a = blob(70000)
    h = x.open(b"/sd/raw", R | WR | CR | TR)
    check("a 60 kB write in one request", x.write(h, 0, a[:60000]) == 0 and x.write(h, 60000, a[60000:]) == 0 and get(ROOT + "/sd/raw") == a)
    check("a 64 kB read in one answer", x.data(h, 100, 65536) == a[100:65636])
    check("a read over the end is cut", x.data(h, 69000, 5000) == a[69000:])
    check("and one past it is the end", x.data(h, 70000, 10) == 1 and x.data(h, 1 << 33, 10) == 1)
    check("a write in the middle", x.write(h, 1000, b"middle") == 0 and get(ROOT + "/sd/raw") == a[:1000] + b"middle" + a[1006:])
    check("a gap is zeroes", x.write(h, 71000, b"end") == 0 and get(ROOT + "/sd/raw")[70000:] == bytes(1000) + b"end")
    ids = [x.send(5, h, *[(struct.pack(">QI", i * 1000, 900),)]) for i in range(64)]
    ans = [x.read() for _ in ids]; now = get(ROOT + "/sd/raw")
    check("64 reads sent at once", all(b[0] == 103 and b[1][8:] == now[i * 1000:i * 1000 + 900] for i, b in enumerate(ans)))
    for n in (500, 0, 2000):
        c = x.code(10, h, raw_u(">IQ", 1, n)); g = get(ROOT + "/sd/raw")
        check(f"truncated to {n}", c == 0 and len(g) == n and g == (now[:500] if n == 500 else bytes(n)) and x.size(b"/sd/raw") == n)
    put(ROOT + "/sd/log", b"one"); lh = x.open(b"/sd/log", R); x.data(lh, 0, 100)
    open(ROOT + "/sd/log", "ab").write(b"two")
    check("a file that grows is read on", x.data(lh, 3, 100) == b"two")
    ah = x.open(b"/sd/log", WR | AP)
    check("append goes to the end", x.write(ah, 0, b"three") == 0 and get(ROOT + "/sd/log") == b"onetwothree")
    check("exclusive create refuses what is there", x.open(b"/sd/log", WR | CR | EX) == 4)
    check("a closed handle stays closed", x.code(4, ah) == 0 and x.write(ah, 0, b"no") == 4 and get(ROOT + "/sd/log") == b"onetwothree")
    check("a read-only handle is not written", x.write(lh, 0, b"no") == 4)
    pr = lambda a, b: x.code(200, b"posix-rename@openssh.com", a, b)
    put(ROOT + "/sd/doc", b"old"); put(ROOT + "/sd/doc.new", b"newer")
    check("an editor's save replaces the file", pr(b"/sd/doc.new", b"/sd/doc") == 0 and get(ROOT + "/sd/doc") == b"newer"
          and not os.path.exists(ROOT + "/sd/doc.new") and not os.path.exists(ROOT + "/sd/doc.old"))
    check("the plain rename does not", x.code(18, b"/sd/log", b"/sd/doc") == 4 and get(ROOT + "/sd/doc") == b"newer")
    check("a change of case only", pr(b"/sd/doc", b"/sd/Doc") == 0 and "Doc" in os.listdir(ROOT + "/sd") and get(ROOT + "/sd/Doc") == b"newer")
    check("the same in /tmp", x.open(b"/tmp/a", WR | CR) != 4 and x.open(b"/tmp/b", WR | CR) != 4 and pr(b"/tmp/a", b"/tmp/b") == 0)
    check("times and modes are accepted", x.code(9, b"/sd/log", raw_u(">III", 8, 5, 5)) == 0 and x.code(9, b"/sd/log", raw_u(">II", 4, 0o600)) == 0)
    hs = []
    while isinstance(q := x.open(b"/sd/log", R), bytes): hs.append(q)
    check("running out of handles is an answer", q == 4 and 8 <= len(hs) <= 16 and x.code(4, hs[0]) == 0 and isinstance(x.open(b"/sd/log", R), bytes), len(hs))
    i = x.send(17, b"/" * 20000); t, b = x.read()
    check("a request too long to keep is refused", t == 101 and x.size(b"/sd/log") == 11)
    check("the end of input ends it", x.close() == 0)
    x = Raw(); h = x.open(b"/sd/half", WR | CR); d = blob(10000)
    x.p.stdin.write(struct.pack(">IBI", 21 + len(h) + 30000, 6, 99) + struct.pack(">I", len(h)) + h + struct.pack(">QI", 0, 30000) + d)
    try: x.p.stdin.flush(); x.p.stdin.close(); rc = x.p.wait(8)
    except subprocess.TimeoutExpired: rc = "never"; x.p.kill()
    check("so does a write whose data stops in the middle", rc == 0 and get(ROOT + "/sd/half") == d, rc)

    # --- a whole copy with the answers left unread, so that everything fills up ---
    big = blob(2_000_000); put(ROOT + "/sd/big", big)
    x = Raw(); h = x.open(b"/sd/big", R)
    ids = [x.send(5, h, (struct.pack(">QI", o, 65536),)) for o in range(0, len(big), 65536)]
    time.sleep(1)
    got = b"".join(x.read()[1][8:] for _ in ids)
    check("30 large reads, answers taken late", got == big); x.close()

# --- several at once ---
if PART == "several":
    sh = subprocess.Popen([*SSH[:-1], "-tt", H], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=ENV)
    sh.stdin.write(b"echo in\n"); sh.stdin.flush(); time.sleep(1)
    files = [blob(1_500_000) for _ in range(2)]; res = [None, None]
    def copy(i):
        put(f"{W}/c{i}", files[i])
        a = run([*SCP, f"{W}/c{i}", f"{H}:/sd/c{i}"]); b = run([*SCP, f"{H}:/sd/c{i}", f"{W}/d{i}"])
        res[i] = a.returncode == 0 and b.returncode == 0 and get(f"{W}/d{i}") == files[i]
    ts = [threading.Thread(target=copy, args=(i,)) for i in range(2)]
    [t.start() for t in ts]; time.sleep(0.7)
    os.set_blocking(sh.stdout.fileno(), False); sh.stdout.read()
    lat = []
    while any(t.is_alive() for t in ts):
        k = secrets.token_hex(3); t0 = time.time()
        sh.stdin.write(f"echo {k[:3]}''{k[3:]}\n".encode()); sh.stdin.flush(); seen = b""
        while k.encode() not in seen and time.time() - t0 < 10: seen += sh.stdout.read() or b""; time.sleep(0.002)
        lat.append(time.time() - t0); time.sleep(0.05)
    check(f"two copies and a shell at once (worst answer {max(lat)*1000:.0f} ms of {len(lat)})", all(res) and max(lat) < 2, res)

# --- no room ---
if PART == "room":
    put(ROOT + "/sd/log", b"one")
    sh = subprocess.Popen([*SSH[:-1], "-tt", H], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=ENV)
    time.sleep(1)
    more = [subprocess.Popen([*SSH[:-1], "-N", H], env=ENV, stderr=subprocess.DEVNULL) for _ in range(3)]
    time.sleep(2)
    t0 = time.time(); r = run([*SCP, f"{H}:/sd/log", W + "/down"])
    check("a fifth is told, not left hanging", r.returncode != 0 and time.time() - t0 < 12, r.stderr)
    more[0].send_signal(signal.SIGSTOP); time.sleep(0.5)
    r = run([*SCP, f"{H}:/sd/log", W + "/down"])
    check("one that stopped answering makes way", r.returncode == 0, r.stderr)
    check("and the shell was not it", sh.poll() is None and more[1].poll() is None)
    more[0].send_signal(signal.SIGCONT); [m.terminate() for m in more]; sh.stdin.write(b"exit\n"); sh.stdin.flush(); sh.wait(10)

    # one connection, several sessions after each other
    m = subprocess.Popen([*SSH[:-1], "-MN", "-S", W + "/ctl", H], env=ENV); time.sleep(1.5)
    rs = [run(["scp", "-F", "/dev/null", "-o", f"ControlPath={W}/ctl", "-P", str(PORT), f"{H}:/sd/log", W + "/down"]) for _ in range(5)]
    check("five copies over one login", all(r.returncode == 0 for r in rs), [r.stderr for r in rs])
    put(W + "/long", blob(3_000_000)); put(ROOT + "/sd/long", blob(3_000_000))
    mux = ["scp", "-F", "/dev/null", "-o", f"ControlPath={W}/ctl", "-o", "BatchMode=yes", "-P", str(PORT)]
    for what, args in (("up", [W + "/long", f"{H}:/sd/cut"]), ("down", [f"{H}:/sd/long", W + "/cut"])):
        for wait in (0.25, 0.4, 0.6):
            k = subprocess.Popen([*mux, *args], stderr=subprocess.DEVNULL, start_new_session=True); time.sleep(wait)
            early = k.poll() is None; os.killpg(k.pid, signal.SIGKILL); k.wait(); time.sleep(1.5)
            r = run([*mux, f"{H}:/sd/log", W + "/down"])
            check(f"killed {wait} s into a copy {what}, the login still works", early and r.returncode == 0, (early, r.stderr))
    m.terminate(); m.wait()

# --- rubbish ---
if PART == "rubbish":
    # A client that names everything it can do, as sshj does: 2.7 kB of it. And one
    # that wants a MAC in common, though the cipher needs none.
    k = socket.create_connection(("127.0.0.1", PORT), 2); k.settimeout(2); k.sendall(b"SSH-2.0-x\r\n"); got = b""
    whole = lambda: b"\n" in got and len(got) >= (i := got.index(b"\n") + 1) + 4 and len(got) >= i + 4 + struct.unpack(">I", got[i:i + 4])[0]
    while not whole(): got += k.recv(4096)
    at = got.index(b"\n") + 1 + 4 + 1 + 1 + 16; lists = []                     # length, padding, the message, the cookie
    for _ in range(8): n = struct.unpack(">I", got[at:at + 4])[0]; lists.append(got[at + 4:at + 4 + n]); at += 4 + n
    check("no list is empty that a client may look in", all(lists), lists)
    ours = [b",".join([x] + [b"another-%d@example.com" % i for i in range(30)]) if j < 4 else x for j, x in enumerate(lists)] + [b"", b""]
    b = b"\x14" + bytes(16) + b"".join(struct.pack(">I", len(x)) + x for x in ours) + bytes(5); pad = 16 - (len(b) + 5) % 8
    k.sendall(struct.pack(">IB", len(b) + pad + 1, pad) + b + bytes(pad)); k.settimeout(0.5)
    try: said = k.recv(100)
    except TimeoutError: said = None
    except OSError as e: said = e
    check(f"a hello of {len(b)} bytes is taken", said is None and len(b) > 2048, said); k.close()
    for n in range(40):
        try:
            k = socket.create_connection(("127.0.0.1", PORT), 2)
            k.sendall((b"SSH-2.0-x\r\n" if n % 2 else b"") + (struct.pack(">I", [0, 7, 8, 200, 0xffffffff][n % 5]) if n % 4 else b"") + blob(300)); k.close()
        except OSError: pass
    r = sftp("ls /sd\n"); check("still there after rubbish", r.returncode == 0, r.stderr)
    check("the server never fell", server.poll() is None, server.poll())

# --- a small board: room for one client and the small queue ---
if PART == "small":
    d = blob(200_000); put(W + "/up", d)
    r = run([*SCP, W + "/up", f"{H}:/sd/small"]); r2 = run([*SCP, f"{H}:/sd/small", W + "/down"])
    check("a 29 kB pool: a copy there and back", r.returncode == 0 and r2.returncode == 0 and get(W + "/down") == d, (r.stderr, r2.stderr))
    check("and it stayed up", server.poll() is None)

server.terminate(); server.wait()
log.close(); t = open(W + "/sshd.log").read()
check("no sanitizer complaint", "Sanitizer" not in t and "runtime error" not in t, t)
if bad: print(f"      log in {W}/sshd.log")
sys.exit(bad)
