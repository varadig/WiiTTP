#!/usr/bin/env python3
"""WiiTTP companion client (Python 3 standard library only).

  wiittp.py HOST ls    sd:/wbfs/
  wiittp.py HOST put   ./Game.wbfs  usb:/wbfs/Game [GAMEID]/    (folders are copied recursively)
  wiittp.py HOST get   usb:/wbfs/Game [GAMEID]/GAMEID.wbfs  [local]   (resumes partial files)
  wiittp.py HOST rm    sd:/old.dol            (rm -r deletes a folder with its contents)
  wiittp.py HOST mkdir sd:/apps/new
  wiittp.py HOST cp    sd:/apps/foo  usb:/apps/foo   (on the Wii, folders recursively)
  wiittp.py HOST mv    sd:/a.dol     sd:/apps/a.dol  (rename on one drive, else copy + delete)
  wiittp.py HOST update boot.dol     (replace WiiTTP on every drive, then restart it via HBC)

put/get/rm/mkdir use the raw TCP protocol on port 8081; ls, cp, mv and rm -r use HTTP.
"""
import argparse
import json
import os
import socket
import struct
import sys
import time
import zlib
import urllib.error
import urllib.parse
import urllib.request

RAW_PORT = 8081
CHUNK = 64 * 1024
TIMEOUT = 30
STATUS = {0: "ok", 1: "bad request", 2: "not found", 3: "I/O error on the Wii", 4: "path not allowed", 5: "network error"}


class WiiError(Exception):
    pass


def connect(host):
    s = socket.create_connection((host, RAW_PORT), timeout=TIMEOUT)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return s


def recv_exact(s, n):
    buf = bytearray()
    while len(buf) < n:
        part = s.recv(n - len(buf))
        if not part:
            raise WiiError("connection closed by the Wii")
        buf += part
    return bytes(buf)


def request(s, action, path, size):
    p = path.encode("utf-8")
    s.sendall(struct.pack(">cH", action, len(p)) + p + struct.pack(">Q", size))


def reply(s):
    status, value = struct.unpack(">BQ", recv_exact(s, 9))
    if status:
        raise WiiError(STATUS.get(status, f"status {status}"))
    return value


class Progress:
    def __init__(self, label, total):
        self.label, self.total, self.t0, self.last = label, total, time.time(), 0

    def update(self, done, final=False):
        now = time.time()
        if not final and now - self.last < 0.25:
            return
        self.last = now
        rate = done / max(now - self.t0, 1e-6) / 1048576
        pct = 100 * done / self.total if self.total else 100
        sys.stderr.write(f"\r{self.label[-40:]:40} {pct:5.1f}% {done / 1048576:9.1f} MB {rate:6.2f} MB/s")
        if final:
            sys.stderr.write("\n")
        sys.stderr.flush()


def put_file(host, local, remote):
    size = os.path.getsize(local)
    with connect(host) as s, open(local, "rb") as f:
        request(s, b"U", remote, size)
        reply(s)  # go-ahead: the Wii could open the target file
        prog, done = Progress(remote, size), 0
        while True:
            block = f.read(CHUNK)
            if not block:
                break
            s.sendall(block)
            done += len(block)
            prog.update(done)
        prog.update(done, True)
        written = reply(s)
        if written != size:
            raise WiiError(f"short write: {written} of {size} bytes")


def mkdir(host, remote):
    with connect(host) as s:
        request(s, b"M", remote, 0)
        reply(s)


def put(host, local, remote):
    if os.path.isdir(local):
        base = remote.rstrip("/") + "/"
        if not remote.endswith("/"):
            mkdir(host, remote)
        else:
            base += os.path.basename(os.path.normpath(local)) + "/"
            mkdir(host, base)
        for root, dirs, files in os.walk(local):
            rel = os.path.relpath(root, local).replace(os.sep, "/")
            rdir = base if rel == "." else base + rel + "/"
            for d in sorted(dirs):
                mkdir(host, rdir + d)
            for name in sorted(files):
                put_file(host, os.path.join(root, name), rdir + name)
    else:
        if remote.endswith("/"):
            remote += os.path.basename(local)
        put_file(host, local, remote)


def get(host, remote, local):
    if local is None:
        local = os.path.basename(remote.rstrip("/"))
    elif os.path.isdir(local):
        local = os.path.join(local, os.path.basename(remote))
    offset = os.path.getsize(local) if os.path.exists(local) else 0
    with connect(host) as s:
        request(s, b"D", remote, offset)
        try:
            left = reply(s)
        except WiiError as e:
            if offset and str(e) == STATUS[1]:
                raise WiiError("local file is larger than the remote one; delete it and retry")
            raise
        prog, done = Progress(remote, offset + left), offset
        with open(local, "ab" if offset else "wb") as f:
            while left:
                block = s.recv(min(CHUNK, left))
                if not block:
                    raise WiiError("connection closed mid-transfer; run the same command again to resume")
                f.write(block)
                left -= len(block)
                done += len(block)
                prog.update(done)
        prog.update(done, True)


def rm(host, remote):
    with connect(host) as s:
        request(s, b"R", remote, 0)
        reply(s)


def http_post(host, endpoint, **params):
    url = f"http://{host}/{endpoint}?" + urllib.parse.urlencode(params)
    req = urllib.request.Request(url, method="POST")
    try:
        return urllib.request.urlopen(req, timeout=TIMEOUT)
    except urllib.error.HTTPError as e:
        try:
            msg = json.load(e).get("error")
        except ValueError:
            msg = None
        raise WiiError(msg or f"HTTP {e.code}")


def rm_tree(host, remote):
    with http_post(host, "delete", path=remote, recursive=1) as r:
        json.load(r)


def copy(host, src, dst, move, exists):
    """The Wii streams NDJSON progress lines, then one line with "ok"."""
    with http_post(host, "move" if move else "copy", path=src, to=dst, exists=exists) as r:
        prog, last = None, None
        for line in r:
            j = json.loads(line)
            if "ok" in j:
                last = j
                break
            if prog is None:
                prog = Progress(dst, j["total"])
            prog.update(j["done"])
        if prog and last:
            prog.update(last["done"], True)
    if not last:
        raise WiiError("connection lost")
    if not last["ok"]:
        raise WiiError(last["error"])
    if last["skipped"]:
        print(f"{last['files']} file(s), {last['skipped']} skipped (already existed)")


def http_json(host, path):
    with urllib.request.urlopen(f"http://{host}{path}", timeout=TIMEOUT) as r:
        return json.load(r)


def up(host):
    try:
        http_json(host, "/info")
        return True
    except (OSError, ValueError):
        return False


def wiiload(host, data, args):
    """Sends a .dol to the Homebrew Channel (wiiload 0.5), which starts it with `args`."""
    packed = zlib.compress(data, 6)
    argv = b"".join(a.encode() + b"\0" for a in args)
    with socket.create_connection((host, 4299), timeout=10) as s:
        s.sendall(b"HAXX" + bytes([0, 5]) + struct.pack(">HLL", len(argv), len(packed), len(data)))
        s.sendall(packed)
        s.sendall(argv)


def update(host, local):
    """Uploads boot.dol to every drive's copy of WiiTTP, the running one last; the Wii then exits to
    the Homebrew Channel, which gets the new build through wiiload and starts it."""
    info = http_json(host, "/info")
    me = info.get("self") or ""
    rel = me.split(":/", 1)[1] if ":/" in me else "apps/WiiTTP/boot.dol"
    targets = []
    for d in info["drives"]:
        if not d["mounted"]:
            continue
        path = d["root"] + rel
        folder = path.rsplit("/", 1)[0] + "/"
        try:
            names = [e["name"].lower() for e in http_json(host, "/list?path=" + urllib.parse.quote(folder, safe=""))["entries"]]
        except (OSError, ValueError):
            continue
        if "boot.dol" in names and path.lower() != me.lower():
            targets.append(path)
    if me:
        targets.append(me)
    data = open(local, "rb").read()
    for t in targets:
        req = urllib.request.Request(f"http://{host}/upload?path=" + urllib.parse.quote(t, safe=""),
                                     data=data, method="PUT", headers={"Content-Type": "application/octet-stream"})
        with urllib.request.urlopen(req, timeout=120) as r:
            json.load(r)
        print(f"{t}: {len(data)} bytes")
    if not me or "restart" not in info.get("features", []):
        print("this WiiTTP build does not restart itself: start it again from the Homebrew Channel")
        return
    t0 = time.time()
    while time.time() - t0 < 15 and up(host):
        time.sleep(0.5)
    for _ in range(40):
        try:
            wiiload(host, data, [me])
            break
        except OSError:
            time.sleep(1.5)
    else:
        raise WiiError("the Homebrew Channel did not accept the new build; start WiiTTP there by hand")
    t0 = time.time()
    while time.time() - t0 < 60:
        try:
            v = http_json(host, "/info")["version"]
            print(f"WiiTTP {v} is running again")
            return
        except (OSError, ValueError):
            time.sleep(1)
    raise WiiError("the new build was sent but WiiTTP did not answer within a minute")


def ls(host, remote):
    url = f"http://{host}/list?path={urllib.parse.quote(remote, safe='')}"
    with urllib.request.urlopen(url, timeout=TIMEOUT) as r:
        j = json.load(r)
    for e in sorted(j["entries"], key=lambda e: (not e["dir"], e["name"].lower())):
        print(f"{'<DIR>':>14}  {e['name']}/" if e["dir"] else f"{e['size']:>14,}  {e['name']}")


def main():
    ap = argparse.ArgumentParser(description="WiiTTP client")
    ap.add_argument("host", help="Wii IP address")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("ls").add_argument("remote")
    p = sub.add_parser("put"); p.add_argument("local"); p.add_argument("remote")
    g = sub.add_parser("get"); g.add_argument("remote"); g.add_argument("local", nargs="?")
    r = sub.add_parser("rm"); r.add_argument("-r", action="store_true", help="delete a folder with its contents"); r.add_argument("remote")
    sub.add_parser("update").add_argument("local", help="new boot.dol")
    for name in ("cp", "mv"):
        c = sub.add_parser(name); c.add_argument("src"); c.add_argument("dst")
        c.add_argument("--exists", choices=("fail", "overwrite", "skip"), default="fail", help="when a target file exists")
    sub.add_parser("mkdir").add_argument("remote")
    a = ap.parse_args()
    try:
        if a.cmd == "ls":
            ls(a.host, a.remote)
        elif a.cmd == "put":
            put(a.host, a.local, a.remote)
        elif a.cmd == "get":
            get(a.host, a.remote, a.local)
        elif a.cmd == "rm":
            rm_tree(a.host, a.remote) if a.r else rm(a.host, a.remote)
        elif a.cmd == "update":
            update(a.host, a.local)
        elif a.cmd in ("cp", "mv"):
            copy(a.host, a.src, a.dst, a.cmd == "mv", a.exists)
        elif a.cmd == "mkdir":
            mkdir(a.host, a.remote)
    except (WiiError, OSError) as e:
        sys.stderr.write(f"\nerror: {e}\n")
        sys.exit(1)


if __name__ == "__main__":
    main()
