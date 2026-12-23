"""keyboard.py BUILD_DIR: a keyboard is typed on, and tests/glibc/keys.c on the machine says what came. The keyboard hangs on the controller itself or
behind hubs, is pulled out and put back in, and there are three controllers: one with MSI-X, one with MSI only, and one without interrupts."""
import os, re, socket, subprocess, sys, tempfile, threading, time

here = os.path.dirname(os.path.abspath(__file__))
build = sys.argv[1]
tools = os.path.join(here, "..", "tools")
LIMIT = float(os.environ.get("TEST_TIMEOUT", "120"))


class Machine:
    def __init__(self, name, devices, words="init=keys exit"):
        self.name, self.dir, self.log = name, tempfile.mkdtemp(prefix="keyboard."), b""
        vol, mon = os.path.join(self.dir, "vol.img"), os.path.join(self.dir, "monitor")
        subprocess.run([sys.executable, os.path.join(tools, "mfs.py"), "image", vol, "64"], check=True, stdout=subprocess.DEVNULL)
        args = ["sh", os.path.join(tools, "qemu.sh"), os.path.join(build, "esp"), self.dir, vol, "-fw_cfg", "name=opt/micros/cmdline,string=" + words,
                "-monitor", "unix:%s,server,nowait" % mon]
        for d in devices: args += ["-device", d]
        self.end = time.time() + LIMIT
        self.qemu = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.at = 0  # what of the log has been looked at
        self.more = threading.Condition()
        threading.Thread(target=self.reads, daemon=True).start()
        while not os.path.exists(mon):
            if self.qemu.poll() is not None: raise Exception("QEMU did not start: " + self.log.decode(errors="replace"))
            time.sleep(0.05)
        self.mon = socket.socket(socket.AF_UNIX)
        self.mon.connect(mon)
        threading.Thread(target=self.drain, daemon=True).start()

    def reads(self):
        while True:
            b = os.read(self.qemu.stdout.fileno(), 65536)
            with self.more:
                self.log += re.sub(rb"\r", b"", b)
                self.ended = not b
                self.more.notify()
            if not b: return

    def drain(self):
        self.said = b""
        try:
            while b := self.mon.recv(65536): self.said += b
        except OSError: pass  # QEMU has ended

    def tell(self, *words):
        for w in words: self.mon.sendall(w.encode() + b"\n")

    def wait(self, what):
        """until the log says so, behind what was found before; what of it matched"""
        with self.more:
            while True:
                m = re.search(what, self.log[self.at:])
                if m:
                    self.at += m.end()
                    return m
                if self.ended_now() or time.time() > self.end: raise Exception("no %r after:\n%s" % (what, self.log[max(0, self.at - 300):].decode(errors="replace")))
                self.more.wait(1)

    ended = False
    def ended_now(self): return self.ended

    def keys(self, *pairs):
        """each key, and what must come of it"""
        for key, want in pairs:
            self.tell("sendkey %s 20" % key)
            got = b""
            while len(got) < len(want): got += bytes([int(self.wait(rb"keys: (..)\n")[1], 16)])
            if got != want: raise Exception("%s: %r came, not %r" % (key, got, want))
            time.sleep(0.03)  # it is up again


ALL = [("a", b"a"), ("z", b"z"), ("shift-a", b"A"), ("ctrl-a", b"\1"), ("ctrl-c", b"\3"), ("alt-a", b"\33a"), ("1", b"1"), ("0", b"0"), ("shift-2", b"@"), ("shift-0", b")"),
       ("ret", b"\r"), ("esc", b"\33"), ("backspace", b"\x7f"), ("tab", b"\t"), ("spc", b" "), ("ctrl-spc", b"\0"), ("minus", b"-"), ("shift-minus", b"_"), ("equal", b"="),
       ("bracket_left", b"["), ("ctrl-bracket_right", b"\35"), ("backslash", b"\\"), ("shift-backslash", b"|"), ("semicolon", b";"), ("apostrophe", b"'"), ("shift-apostrophe", b'"'),
       ("grave_accent", b"`"), ("comma", b","), ("dot", b"."), ("slash", b"/"), ("shift-slash", b"?"), ("less", b"\\"), ("up", b"\33[A"), ("down", b"\33[B"), ("right", b"\33[C"), ("left", b"\33[D"),
       ("home", b"\33[1~"), ("end", b"\33[4~"), ("pgup", b"\33[5~"), ("pgdn", b"\33[6~"), ("insert", b"\33[2~"), ("delete", b"\33[3~"), ("f1", b"\33[[A"), ("f12", b"\33[24~"),
       ("kp_7", b"7"), ("kp_0", b"0"), ("kp_enter", b"\r"), ("kp_add", b"+"), ("kp_decimal", b"."), ("num_lock", b""), ("kp_7", b"\33[1~"), ("kp_8", b"\33[A"), ("num_lock", b""), ("kp_8", b"8"),
       ("caps_lock", b""), ("a", b"A"), ("shift-a", b"a"), ("1", b"1"), ("caps_lock", b""), ("a", b"a")]
SOME = [("b", b"b"), ("shift-c", b"C"), ("up", b"\33[A")]


def play(m):  # (QEMU's port 1 for USB 2 is the controller's fifth)
    m.wait(rb"usb0: xHCI [0-9.]+, \d+ ports, %s\n" % m.kind)
    m.wait(rb"usb0: 5: keyboard ")
    m.wait(rb"") if b"keys: ready" in m.log else m.wait(rb"keys: ready\n")
    m.keys(*ALL)
    # a key that stays down comes again and again, and no more once it is up; another that joins it takes over
    m.tell("sendkey x 1000")
    time.sleep(1.5)
    m.keys(("y", b"x"))
    n = len(re.findall(rb"keys: 78\n", m.log))
    if not 5 <= n <= 25: raise Exception("a key held for a second came %d times" % n)
    m.wait(rb"keys: 79\n")
    # out, and in again behind two hubs; then the inner hub goes with it, and comes back at another port
    m.tell("device_del k")
    m.wait(rb"usb0: 5: gone\n")
    m.tell("device_add usb-hub,bus=x.0,port=2,id=h", "device_add usb-hub,bus=x.0,port=2.3,id=i", "device_add usb-kbd,bus=x.0,port=2.3.8,id=k")
    m.wait(rb"usb0: 6: hub "), m.wait(rb"usb0: 6\.3: hub "), m.wait(rb"usb0: 6\.3\.8: keyboard ")
    m.keys(*SOME)
    m.tell("device_del k")
    m.wait(rb"usb0: 6\.3\.8: gone\n")
    m.tell("device_add usb-kbd,bus=x.0,port=2.3.1,id=k")
    m.wait(rb"usb0: 6\.3\.1: keyboard ")
    m.keys(*SOME)
    m.tell("device_del i")
    m.wait(rb"usb0: 6\.3\.1: gone\n"), m.wait(rb"usb0: 6\.3: gone\n")
    # devices that are nothing to us, more than the controller has numbers for: they must give them back
    for i in range(12):
        m.tell("device_add usb-tablet,bus=x.0,port=2.4,id=t%d" % i)
        time.sleep(0.3)
        m.tell("device_del t%d" % i)
        time.sleep(0.1)
    m.tell("device_del k", "device_add usb-kbd,bus=x.0,port=2.4,id=l,usb_version=1")
    m.wait(rb"usb0: 6\.4: keyboard ")
    m.keys(*SOME)
    m.tell("device_add usb-kbd,bus=x.0,port=3,id=n,usb_version=1")  # two at a time; QEMU types on the last
    m.wait(rb"usb0: 7: keyboard ")
    m.keys(*SOME, ("q", b"q"))
    # the terminal's own work, and the end
    m.wait(rb"keys: a line\n")
    for k in "o", "h", "x", "backspace", "ret": m.tell("sendkey %s 20" % k), time.sleep(0.1)
    m.wait(rb"keys: line oh\.\n")
    time.sleep(0.2)
    if m.shot:
        m.tell("screendump %s" % m.shot)
        time.sleep(1)
    m.tell("sendkey ctrl-c 20")
    m.wait(rb"keys: signal\n")
    if m.qemu.wait(30) != 1: raise Exception("QEMU ended with %d" % m.qemu.returncode)
    if b"panic" in m.log or b"does not answer" in m.log: raise Exception("the log has complaints")


machines = [("msix", b"MSI-X", "qemu-xhci"), ("msi", b"MSI", "nec-usb-xhci,slots=8,msix=off"), ("polled", b"polled", "nec-usb-xhci,slots=8,msi=off,msix=off")]
bad = []


def one(name, kind, controller, play=play, words="init=keys exit"):
    m = None
    try:
        m = Machine(name, [controller + ",id=x", "usb-kbd,bus=x.0,port=1,id=k"], words)
        m.kind, m.shot = kind, os.environ.get("SHOT") and os.path.join(os.environ["SHOT"], name + ".ppm")
        play(m)
        print("keyboard: %s: ok" % name)
    except Exception as e:
        bad.append(name)
        print("keyboard: %s: %s" % (name, e))
    if m:
        if m.qemu.poll() is None: m.qemu.kill()
        m.qemu.wait()
        with open(os.path.join(build, "keyboard-%s.log" % name), "wb") as f: f.write(m.log)
        for f in os.listdir(m.dir): os.unlink(os.path.join(m.dir, f))
        os.rmdir(m.dir)


if __name__ == "__main__":
    todo = [threading.Thread(target=one, args=a) for a in machines]
    for t in todo: t.start()
    for t in todo: t.join()
    print("FAIL (the logs: %s/keyboard-*.log)" % build if bad else "PASS")
    sys.exit(bool(bad))
