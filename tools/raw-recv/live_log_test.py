#!/usr/bin/env python3
"""The console's log, live: a fake console waits for "SFTV" and sends two
pieces of log (audio + 512, rate 0); raw-view must write them to the file
while it is still running. With --console-log, and with Debug mode on in
viewer.ini (console.log beside viewer.log, the run before kept); with Debug
mode off it must neither ask nor write.

    python3 tools/raw-recv/live_log_test.py      # needs a built raw-view
"""
import os, socket, struct, subprocess, sys, tempfile, time

HOST = "127.0.0.2"   # not 127.0.0.1: the app mode skips this PC's own address
HERE = os.path.dirname(os.path.abspath(__file__))
PIECES = [b"[ 1.000] first line\n", b"[ 2.000] second line\n"]


def packet(flags, body=b""):
    return struct.pack("<IHHIIIIII", 0x52544653, 2, flags, 0, 0, 0, len(body), 0, 0) + body


def read(path):
    if not os.path.exists(path):
        return None
    with open(path, "rb") as f:
        return f.read()


def run(name, args, ini=None, asks=True):
    with tempfile.TemporaryDirectory(prefix="sft-livelog-") as tmp, socket.socket() as ls:
        state = os.path.join(tmp, "switch-frame-tap")
        path = os.path.join(state, "console.log")
        os.makedirs(os.path.join(state, "viewer"))
        with open(path, "wb") as f:
            f.write(b"the run before\n")
        if ini is not None:
            with open(os.path.join(state, "viewer", "viewer.ini"), "w") as f:
                f.write("update_check=0\nconnection=network\nlast_ip=127.0.0.2\n" + ini)
        ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        ls.bind((HOST, 9950))
        ls.listen(1)
        ls.settimeout(10)
        env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software", SDL_AUDIODRIVER="dummy",
                   XDG_DATA_HOME=tmp, XDG_CONFIG_HOME=tmp, XDG_STATE_HOME=tmp)
        viewer = subprocess.Popen([os.path.join(HERE, "raw-view"), "--net", HOST, "--software", "--seconds", "20"]
                                  + [a.replace("LOG", path) for a in args],
                                  env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            c, _ = ls.accept()
            c.settimeout(0.2)
            got, end = b"", time.time() + (5 if asks else 2)
            while b"SFTV" not in got and time.time() < end:
                try:
                    d = c.recv(4096)
                except socket.timeout:
                    continue
                if not d:
                    sys.exit(name + ": the viewer closed the connection")
                got += d
            if not got:
                sys.exit(name + ": the viewer sent nothing at all")
            if (b"SFTV" in got) != asks:
                sys.exit("%s: asked for the live log: %s" % (name, not asks))
            for p in PIECES:
                c.sendall(packet(0) + packet(8 | 512, p))
            want = b"".join(PIECES) if asks else b"the run before\n"
            have, end = None, time.time() + (5 if asks else 1)
            while time.time() < end and not (asks and have == want):
                time.sleep(0.05)
                have = read(path)
            if have != want or viewer.poll() is not None:
                sys.exit("%s: console.log holds %r (viewer running: %s)" % (name, have, viewer.poll() is None))
            if ini is not None and asks and read(os.path.join(state, "console.prev.log")) != b"the run before\n":
                sys.exit(name + ": the log of the run before is gone")
            c.close()
        finally:
            viewer.kill()
            viewer.wait()


run("--console-log", ["--console-log", "LOG"])
run("Debug mode on", ["--app"], "debug_mode=1\n")
run("Debug mode off", ["--app"], "debug_mode=0\n", asks=False)
print("OK")
