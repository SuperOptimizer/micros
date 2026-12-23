"""screens.py BUILD_DIR: the terminals on the screen. tests/glibc/screen.c draws on them, a USB keyboard is typed on, and what is to be seen is read from pictures of the
screen (screen.py)."""
import os, sys, time

sys.argv[1:] or sys.exit(__doc__)
here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
import keyboard  # noqa: E402
import screen  # noqa: E402


def look(m):
    path = os.path.join(m.dir, "shot.ppm")
    if os.path.exists(path): os.unlink(path)
    m.tell("screendump " + path)
    for _ in range(200):
        time.sleep(0.05)
        try: return screen.read(path)
        except (OSError, ValueError): pass
    raise Exception("no picture of the screen")


def shows(m, want):  # {line, from 1: what is on it}; it may take a moment
    for left in range(20, -1, -1):
        lines, colours, under = look(m)
        wrong = {n: lines[n - 1] for n in want if lines[n - 1] != want[n]}
        if not wrong: return lines, colours, under
        time.sleep(0.2)
    raise Exception("on the screen: %r, and not %r" % (wrong, {n: want[n] for n in wrong}))


def play(m):
    m.wait(rb"usb0: 5: keyboard ")
    m.at = 0  # (either may come first)
    m.wait(rb"screen: drawn on 160x100\n")
    _, colours, under = shows(m, {1: "", 2: "  second line", 3: "third", 4: "", 5: "125678", 6: "12  345678", 7: "12  5678", 8: "aaaaaa", 9: "in12345678", 10: "10", 11: "", 12: "11", 13: "12", 14: "13", 15: "17", 16: "18", 17: "",
                                  20: "red green inv blue ninergb line", 21: 'Aen "q" v ? ? | ?| \ufffd\ufffd\ufffd lqk', 22: "last_"})  # (that is the cursor)
    text = colours[19]
    red, green, blue, grey, black = b"\xc0\x30\x30", b"\x60\xff\x60", b"\x40\x60\xd8", b"\xd8\xd8\xd8", b"\0\0\0"
    for at, want in (0, (red, black)), (4, (green, black)), (10, (black, grey)), (14, (grey, blue)), (19, (b"\xff\x60\x60", black)), (23, (b"\x80\xa0\xff", black)):
        if text[at] != want: raise Exception("column %d has the colours %r, not %r" % (at, text[at], want))
    if [u for u in under if u[0] == 19] != [(19, c) for c in range(27, 31)]: raise Exception("lines are under %r" % under)
    m.tell("sendkey k 20")
    m.wait(rb"screen: an arrow\n")
    m.tell("sendkey up 20")
    m.wait(rb"screen: turn\n")
    m.tell("sendkey alt-f2 20")
    m.wait(rb"screen: a line\n")
    for k in "o", "x", "backspace", "k", "ret": m.tell("sendkey %s 20" % k), time.sleep(0.1)
    m.wait(rb"screen: seen\n")
    m.wait(rb"screen: ok\n")
    if b"panic" in m.log: raise Exception("the log has complaints")


keyboard.one("screen", None, "qemu-xhci", play, "init=screen exit")
print("FAIL (the log: %s/keyboard-screen.log)" % sys.argv[1] if keyboard.bad else "PASS")
sys.exit(bool(keyboard.bad))
