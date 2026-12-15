#!/usr/bin/env python3
"""WiiTTP PC: the WiiTTP file manager on http://127.0.0.1:8095, with this computer's drives
(local, removable and mapped network drives, UNC paths) next to the Wii's SD and USB.

It opens in its own window (pywebview: WebView2 on Windows, WebKit on macOS, GTK/Qt on Linux).
Without pywebview, or without a usable web engine, it falls back to the default browser.
Everything else is the Python 3 standard library.

  WiiTTP-PC.exe [--wii HOST] [--port 8095] [--browser | --no-window]
"""
import argparse
import ctypes
import encodings.idna  # noqa: F401 - socket name lookups need it; PyInstaller misses it otherwise
import getpass
import http.client
import json
import logging
import logging.handlers
import os
import platform
import re
import shutil
import socket
import socketserver
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
import webbrowser
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

try:
    from _version import VERSION
except ImportError:
    VERSION = "dev"

REPO = "varadig/WiiTTP"
ASSETS = {"win32": "WiiTTP-PC-windows-x64.exe"}
PORT = 8095
DISCOVERY_PORT = 8082
WIILOAD_PORT = 4299
CHUNK = 64 * 1024
WII_TIMEOUT = 30
FAT_MAX = 0xFFFFFFFF
ISSUES = f"https://github.com/{REPO}/issues/new"
LOG = logging.getLogger("wiittp")
WIN = os.name == "nt"
NO_WINDOW = 0x08000000 if WIN else 0


class OpError(Exception):
    def __init__(self, code, msg):
        super().__init__(msg)
        self.code, self.msg = code, msg


class Cancelled(Exception):
    pass


def vtuple(v):
    return tuple(int(x) for x in re.findall(r"\d+", v)[:3]) or (0,)


def config_path():
    base = os.environ.get("APPDATA") if WIN else os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base or os.path.expanduser("~"), "WiiTTP", "pc.json")


def load_config():
    try:
        with open(config_path(), encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def save_config(cfg):
    p = config_path()
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w", encoding="utf-8") as f:
        json.dump(cfg, f, indent=1)


def bundled_ui():
    here = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
    for p in (os.path.join(here, "index.html"), os.path.join(here, "..", "data", "index.html")):
        if os.path.exists(p):
            with open(p, "rb") as f:
                return f.read()
    return b"<!doctype html><p>index.html is missing from this build."


# ------------------------------------------------------------------- the Wii

class Wii:
    """The Wii serves one connection at a time, so every request holds `lock`."""

    def __init__(self, host=None):
        self.host, self.info, self.error = host, None, None
        self.lock = threading.RLock()

    def conn(self, timeout=WII_TIMEOUT):
        if not self.host:
            raise OpError(502, "Wii not found: set its address")
        return http.client.HTTPConnection(self.host, 80, timeout=timeout) if ":" not in self.host \
            else http.client.HTTPConnection(self.host, timeout=timeout)

    def json(self, method, url, timeout=WII_TIMEOUT):
        with self.lock:
            c = self.conn(timeout)
            try:
                c.request(method, url, headers={"Content-Length": "0"} if method != "GET" else {})
                r = c.getresponse()
                data = r.read()
            except OSError as e:
                # /info failures are reported once by refresh(); polling must not flood the log
                LOG.log(logging.DEBUG if url.startswith("/info") else logging.WARNING,
                        "Wii %s %s failed: %r", method, url, e)
                raise OpError(502, f"Wii not reachable ({e})")
            finally:
                c.close()
        try:
            j = json.loads(data or b"{}")
        except ValueError:
            j = {}
        if r.status >= 300 or j.get("ok") is False:
            raise OpError(r.status, j.get("error") or f"Wii answered HTTP {r.status}")
        return j

    def refresh(self, rescan=False):
        try:
            self.info = self.json("GET", "/info" + ("?refresh=1" if rescan else ""), timeout=4 if not rescan else 120)
            self.error = None
        except OpError as e:
            if self.error != e.msg:
                LOG.warning("Wii %s unreachable: %s", self.host, e.msg)
            self.info, self.error = None, e.msg
        return self.info

    def wait_back(self, on_wait=None, limit=300):
        """Waits until the Wii answers again, looking for it on the network in case its address
        changed. on_wait(attempt) may raise Cancelled. False after `limit` seconds."""
        t0, last_search, n = time.time(), 0.0, 0
        while time.time() - t0 < limit:
            if self.host and probe(self.host, 2):
                self.refresh()
                if self.info:
                    LOG.info("Wii %s is back after %.0f s", self.host, time.time() - t0)
                    return True
            n += 1
            if on_wait:
                on_wait(n)
            if time.time() - last_search > 20:
                last_search = time.time()
                for ip in udp_discover(rounds=1):
                    if ip != self.host and probe(ip, 2):
                        LOG.info("Wii moved from %s to %s", self.host, ip)
                        self.host = ip
                        cfg = load_config()
                        cfg["wii"] = ip
                        save_config(cfg)
                        break
            time.sleep(2)
        LOG.warning("Wii did not come back within %d s", limit)
        return False

    def resumable(self):
        return "resume" in (self.info or {}).get("features", [])

    def roots(self):
        if self.info:
            return [d["root"] for d in self.info["drives"]]
        return ["sd:/", "usb:/"]

    def fs_of(self, path):
        for d in (self.info or {}).get("drives", []):
            if path.startswith(d["root"]):
                return d.get("fs", "FAT")
        return "FAT"


def probe(host, timeout=1.5):
    try:
        c = http.client.HTTPConnection(host, 80, timeout=timeout) if ":" not in host \
            else http.client.HTTPConnection(host, timeout=timeout)
        c.request("GET", "/info")
        r = c.getresponse()
        ok = (r.getheader("Server") or "").startswith("WiiTTP/")
        r.read()
        c.close()
        return ok
    except (OSError, http.client.HTTPException):
        return False


def local_ipv4():
    ips = set()
    try:
        ips.update(i[4][0] for i in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET))
    except OSError:
        pass
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("10.255.255.255", 1))
        ips.add(s.getsockname()[0])
        s.close()
    except OSError:
        pass
    return [ip for ip in ips if not ip.startswith(("127.", "169.254."))]


def udp_discover(timeout=1.2, rounds=3):
    """Broadcasts "WIITTP?"; every WiiTTP on the LAN answers "WIITTP/<version> http=.. raw=..".
    A Wii in the middle of a transfer answers late, hence the retries."""
    targets = {"255.255.255.255"} | {ip.rsplit(".", 1)[0] + ".255" for ip in local_ipv4()}
    found = {}
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        s.bind(("", 0))
        s.settimeout(0.2)
    except OSError:
        return found
    with s:
        for _ in range(rounds):
            for t in targets:
                try:
                    s.sendto(b"WIITTP?", (t, DISCOVERY_PORT))
                except OSError:
                    pass
            end = time.time() + timeout
            while time.time() < end:
                try:
                    data, (ip, _) = s.recvfrom(256)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if data.startswith(b"WIITTP/"):
                    found[ip] = data.decode("ascii", "replace")
            if found:
                break
    return found


def discover():
    """The Wii's UDP discovery first; older builds without it are found through the ARP cache."""
    found = udp_discover()
    LOG.info("UDP discovery answers: %s", found or "none")
    for ip in found:
        if probe(ip, 3):
            return ip
    ip = arp_discover()
    LOG.info("ARP discovery: %s", ip or "nothing found")
    return ip


def arp_discover():
    """Tries the hosts in the ARP cache; the Wii answers /info with a WiiTTP Server header."""
    try:
        out = subprocess.run(["arp", "-a"], capture_output=True, text=True, timeout=5,
                             creationflags=NO_WINDOW).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    ips = []
    for ip in re.findall(r"\b(\d{1,3}(?:\.\d{1,3}){3})\b", out):
        parts = [int(x) for x in ip.split(".")]
        if parts[3] in (0, 255) or 224 <= parts[0] <= 239 or parts[0] == 255 or ip in ips:
            continue
        ips.append(ip)
    found = []

    def test(ip):
        if probe(ip):
            found.append(ip)

    ts = [threading.Thread(target=test, args=(ip,), daemon=True) for ip in ips]
    for t in ts:
        t.start()
    for t in ts:
        t.join(3)
    return found[0] if found else None


# ------------------------------------------------------------- local drives

_usage = {}


def disk_usage(root):
    """Network drives can block for a long time; never wait more than a second for one."""
    now = time.time()
    hit = _usage.get(root)
    if hit and (now - hit[0] < 15 or hit[2].is_alive()):
        return hit[1]
    box = [None]

    def run():
        try:
            box[0] = shutil.disk_usage(root)
        except OSError:
            box[0] = False

    t = threading.Thread(target=run, daemon=True)
    t.start()
    t.join(1.0)
    res = box[0] if box[0] is not None else (hit[1] if hit else None)
    _usage[root] = (now, res, t)
    return res


def local_drives():
    drives = []
    if WIN:
        k32 = ctypes.windll.kernel32
        mask = k32.GetLogicalDrives()
        kinds = {2: "Removable", 3: "Local", 4: "Network", 5: "CD", 6: "RAM"}
        for i in range(26):
            if not mask >> i & 1:
                continue
            root = chr(65 + i) + ":/"
            kind = kinds.get(k32.GetDriveTypeW(root))
            if not kind:
                continue
            u = disk_usage(root)
            if u is False and kind in ("CD", "Removable"):
                continue
            drives.append({"name": root[:2], "root": root, "fs": kind, "mounted": True, "local": True,
                           "total": u.total if u else 0, "free": u.free if u else 0})
    else:
        u = disk_usage("/")
        drives.append({"name": "/", "root": "/", "fs": "Local", "mounted": True, "local": True,
                       "total": u.total if u else 0, "free": u.free if u else 0})
    return drives


def is_local(p):
    if WIN:
        return bool(re.match(r"^([A-Za-z]:/|//[^/]+/[^/]+)", p))
    return p.startswith("/")


def local_mtime(t):
    # The UI shows times as stored (FAT keeps local time), so shift real UTC to local wall time.
    return int(t + time.localtime(t).tm_gmtoff)


def errno_of(e):
    if isinstance(e, FileNotFoundError):
        return OpError(404, "not found")
    if isinstance(e, PermissionError):
        return OpError(403, "access denied")
    if isinstance(e, FileExistsError):
        return OpError(409, "already exists")
    if isinstance(e, IsADirectoryError):
        return OpError(409, "target is a directory")
    if getattr(e, "errno", 0) in (39, 41, 66, 145):
        return OpError(409, "directory not empty")
    if getattr(e, "errno", 0) == 28:
        return OpError(507, "disk full")
    return OpError(500, e.strerror or str(e))


# ------------------------------------------------------------- self update

def wiiload(host, data, args):
    """Sends a .dol to the Homebrew Channel (wiiload protocol 0.5), which starts it with `args`."""
    packed = zlib.compress(data, 6)
    argv = b"".join(a.encode("utf-8") + b"\0" for a in args)
    with socket.create_connection((host.split(":")[0], WIILOAD_PORT), timeout=10) as s:
        s.sendall(b"HAXX" + bytes([0, 5]) + struct.pack(">HLL", len(argv), len(packed), len(data)))
        for i in range(0, len(packed), CHUNK):
            s.sendall(packed[i:i + CHUNK])
        s.sendall(argv)


def is_self(wii, path):
    me = (wii.info or {}).get("self") or ""
    return bool(me) and path.replace("\\", "/").lower() == me.lower()


def restart_wii(wii, data, self_path):
    """The Wii app exits to the Homebrew Channel once its own boot.dol was replaced; send the new
    build back to HBC so it starts again without anyone touching the Wii."""
    def run():
        host = wii.host
        LOG.info("%s was replaced; restarting it through the Homebrew Channel", self_path)
        t0 = time.time()
        while time.time() - t0 < 15 and probe(host, 1):
            time.sleep(0.5)
        for _ in range(40):
            try:
                wiiload(host, data, [self_path])
                LOG.info("new boot.dol sent to the Homebrew Channel (%d bytes)", len(data))
                return
            except OSError:
                time.sleep(1.5)
        LOG.warning("the Homebrew Channel did not accept the new build; start WiiTTP there by hand")

    threading.Thread(target=run, daemon=True, name="wii-restart").start()


# ------------------------------------------------------------------- update

class Updater:
    def __init__(self):
        self.latest, self.error = None, None
        self.asset = ASSETS.get(sys.platform)

    def check(self):
        self.error = None
        if not self.asset:
            self.error = "no build for this system"
            return
        try:
            req = urllib.request.Request(f"https://api.github.com/repos/{REPO}/releases/latest",
                                         headers={"User-Agent": "WiiTTP-PC", "Accept": "application/vnd.github+json"})
            with urllib.request.urlopen(req, timeout=10) as r:
                j = json.load(r)
        except (OSError, ValueError) as e:
            LOG.info("update check failed: %r", e)
            self.error = str(e)
            return
        tag = j.get("tag_name", "").lstrip("v")
        url = next((a["browser_download_url"] for a in j.get("assets", []) if a.get("name") == self.asset), None)
        newer = url and (VERSION == "dev" or vtuple(tag) > vtuple(VERSION))
        self.latest = {"version": tag, "url": url} if newer else None
        LOG.info("update check: current %s, latest release %s", VERSION, tag or "?")

    def apply(self):
        """A running .exe cannot be overwritten on Windows, but it can be renamed."""
        if not getattr(sys, "frozen", False):
            raise OpError(400, "updates apply only to the packaged app")
        if not self.latest:
            raise OpError(400, "no update available")
        exe = sys.executable
        new, old = exe + ".new", exe + ".old"
        LOG.info("updating %s -> %s from %s", VERSION, self.latest["version"], self.latest["url"])
        req = urllib.request.Request(self.latest["url"], headers={"User-Agent": "WiiTTP-PC"})
        with urllib.request.urlopen(req, timeout=60) as r, open(new, "wb") as f:
            shutil.copyfileobj(r, f, CHUNK)
        if os.path.exists(old):
            os.remove(old)
        os.replace(exe, old)
        os.replace(new, exe)
        subprocess.Popen([exe, "--wait-port", "--port", str(STATE["port"])], env=clean_env(), close_fds=True)


def clean_env():
    """Environment for starting another copy of the packaged app. Inherited PyInstaller variables
    would make it run from this copy's unpacked files, which are deleted when this one exits."""
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("_PYI", "_MEIPASS")) and k != "WIITTP_RESPAWNED"}
    env["PYINSTALLER_RESET_ENVIRONMENT"] = "1"
    return env


def respawn_if_stale_bundle():
    """Versions up to 1.3.2 start the updated app with their own PyInstaller variables, so it runs
    from the old copy's unpacked files (missing modules, and deleted when the old copy exits).
    The build stamps its version into the bundle; a different stamp means: start again cleanly."""
    if not getattr(sys, "frozen", False) or os.environ.get("WIITTP_RESPAWNED"):
        return
    try:
        with open(os.path.join(sys._MEIPASS, "wiittp-version.txt"), encoding="utf-8") as f:
            stamp = f.read().strip()
    except (AttributeError, OSError):
        stamp = ""
    if stamp == VERSION:
        return
    LOG.warning("running from another copy's files (stamp %r, this is %s); starting again", stamp, VERSION)
    env = clean_env()
    env["WIITTP_RESPAWNED"] = "1"
    subprocess.Popen([sys.executable] + sys.argv[1:], env=env, close_fds=True)
    logging.shutdown()
    os._exit(0)


def cleanup_old_binary():
    if getattr(sys, "frozen", False):
        for _ in range(20):
            try:
                if os.path.exists(sys.executable + ".old"):
                    os.remove(sys.executable + ".old")
                return
            except OSError:
                time.sleep(0.5)


# ------------------------------------------------------------- copy engine

class Side:
    """File access on one side (the Wii or this PC) for the copy/move engine."""

    def __init__(self, wii):
        self.wii = wii

    @staticmethod
    def of(wii, path):
        return WiiSide(wii) if any(path.startswith(r) for r in wii.roots()) else LocalSide(wii)


class LocalSide(Side):
    wii_side = False

    def stat(self, p):
        try:
            st = os.stat(p)
        except OSError:
            return None
        return (os.path.isdir(p), 0 if os.path.isdir(p) else st.st_size)

    def listdir(self, p):
        out = []
        with os.scandir(p) as it:
            for e in it:
                try:
                    d = e.is_dir()
                    out.append((e.name, d, 0 if d else e.stat().st_size))
                except OSError:
                    continue
        return out

    def names(self, p):
        try:
            return {n.lower() for n in os.listdir(p)}
        except OSError:
            return set()

    def mkdir(self, p):
        os.makedirs(p, exist_ok=True)

    def part_size(self, p):
        try:
            return os.path.getsize(p + ".part")
        except OSError:
            return 0

    def read(self, p, size, offset=0):
        with open(p, "rb") as f:
            f.seek(offset)
            while True:
                b = f.read(CHUNK)
                if not b:
                    return
                yield b

    def write(self, p, size, chunks, offset=0):
        tmp = p + ".part"
        try:
            with open(tmp, "ab" if offset else "wb") as f:
                if offset and f.tell() != offset:
                    raise OpError(409, "offset mismatch")
                for b in chunks:
                    f.write(b)
            os.replace(tmp, p)
        except OpError as e:
            # A lost connection keeps the .part for the retry to append to.
            if e.code != 502:
                self.drop_part(p)
            raise
        except BaseException:
            self.drop_part(p)
            raise

    def drop_part(self, p):
        try:
            os.remove(p + ".part")
        except OSError:
            pass

    def remove(self, p):
        os.remove(p)

    def rmdir(self, p):
        try:
            os.rmdir(p)
        except OSError:
            pass


class WiiSide(Side):
    wii_side = True

    def stat(self, p):
        if "/" not in p.rstrip("/"):
            return (True, 0)
        parent, name = p.rstrip("/").rsplit("/", 1)
        try:
            j = self.wii.json("GET", "/list?path=" + urllib.parse.quote(parent + "/", safe=""))
        except OpError:
            return None
        for e in j["entries"]:
            if e["name"].lower() == name.lower():
                return (e["dir"], e["size"])
        return None

    def listdir(self, p):
        j = self.wii.json("GET", "/list?path=" + urllib.parse.quote(p.rstrip("/") + "/", safe=""))
        return [(e["name"], e["dir"], e["size"]) for e in j["entries"]]

    def names(self, p):
        try:
            return {n.lower() for n, _, _ in self.listdir(p)}
        except OpError as e:
            if e.code == 502:
                raise
            return set()

    def mkdir(self, p):
        self.wii.json("POST", "/mkdir?path=" + urllib.parse.quote(p, safe=""))

    def part_size(self, p):
        parent, name = p.rsplit("/", 1)
        try:
            for n, d, sz in self.listdir(parent + "/" if parent.endswith(":") else parent):
                if not d and n.lower() == (name + ".part").lower():
                    return sz
        except OpError:
            pass
        return 0

    def read(self, p, size, offset=0):
        with self.wii.lock:
            c = self.wii.conn()
            try:
                c.request("GET", "/download?path=" + urllib.parse.quote(p, safe=""),
                          headers={"Range": f"bytes={offset}-"} if offset else {})
                r = c.getresponse()
                if r.status != (206 if offset else 200):
                    raise OpError(r.status if r.status >= 400 else 502, "Wii: cannot read " + p)
                left = size - offset
                while left > 0:
                    b = r.read(min(CHUNK, left))
                    if not b:
                        raise OpError(502, "connection to the Wii lost")
                    left -= len(b)
                    yield b
            except (OSError, http.client.HTTPException) as e:
                raise OpError(502, f"connection to the Wii lost ({e})")
            finally:
                c.close()

    def write(self, p, size, chunks, offset=0):
        if size > FAT_MAX and self.wii.fs_of(p) == "FAT":
            raise OpError(413, "file too large for FAT32 (4 GB limit)")
        with self.wii.lock:
            c = self.wii.conn()
            try:
                c.putrequest("POST", "/upload?path=" + urllib.parse.quote(p, safe="") +
                             (f"&offset={offset}" if offset else ""))
                c.putheader("Content-Type", "application/octet-stream")
                c.putheader("Content-Length", str(size - offset))
                c.endheaders()
                for b in chunks:
                    c.send(b)
                r = c.getresponse()
                j = json.loads(r.read() or b"{}")
                if r.status >= 300:
                    raise OpError(r.status, j.get("error") or f"Wii answered HTTP {r.status}")
            except (OSError, ValueError, http.client.HTTPException) as e:
                raise OpError(502, f"connection to the Wii lost ({e})")
            finally:
                c.close()

    def remove(self, p):
        self.wii.json("POST", "/delete?path=" + urllib.parse.quote(p, safe=""))

    def rmdir(self, p):
        try:
            self.remove(p)
        except OpError:
            pass


class CopyJob:
    def __init__(self, h, src, dst, move, exists):
        self.h, self.move, self.exists = h, move, exists
        self.src, self.dst = src.rstrip("/"), dst.rstrip("/")
        self.a, self.b = Side.of(h.wii, self.src), Side.of(h.wii, self.dst)
        self.st = {"files": 0, "skipped": 0, "done": 0, "total": 0}
        self.cur, self.last = self.src, 0.0
        self.wii = h.wii
        self.reconnects = 0

    def emit(self, force=False):
        t = time.time()
        if not force and t - self.last < 0.25:
            return
        self.last = t
        try:
            self.h.chunk({"file": self.cur, **self.st})
        except OSError:
            raise Cancelled()

    def wait_for_wii(self, err):
        """Called when the connection to the Wii broke: waits for it, keeping the page informed."""
        self.reconnects += 1
        if self.reconnects > 20:
            raise err
        LOG.warning("connection to the Wii lost during %s (%s); waiting for it", self.cur, err.msg)

        def tick(n):
            try:
                self.h.chunk({"file": self.cur, "state": "reconnecting", "attempt": n, **self.st})
            except OSError:
                raise Cancelled()

        if not self.wii.wait_back(tick):
            raise OpError(502, "the Wii did not come back; the copy can be started again to continue")

    def retry(self, fn, *args):
        while True:
            try:
                return fn(*args)
            except OpError as e:
                if e.code != 502:
                    raise
                self.wait_for_wii(e)

    def transfer(self, s, t, size):
        """Copies one file; after a dropped connection it continues where the target's .part ends."""
        base, offset = self.st["done"], 0
        while True:
            try:
                self.b.write(t, size, self.progress(self.a.read(s, size, offset)), offset)
                return
            except OpError as e:
                if e.code != 502:
                    raise
                self.wait_for_wii(e)
                resumable = not self.b.wii_side or self.wii.resumable()
                offset = self.retry(self.b.part_size, t) if resumable else 0
                if offset > size:
                    offset = 0
                LOG.info("resuming %s at %d of %d bytes", t, offset, size)
                self.st["done"] = base + offset

    def plan(self, path, rel, out, depth=0):
        if depth > 32:
            raise OpError(400, "folders nested too deep")
        for name, d, size in sorted(self.a.listdir(path)):
            r = rel + "/" + name if rel else name
            out.append((r, d, size))
            if d:
                self.plan(path + "/" + name, r, out, depth + 1)
            else:
                self.st["total"] += size

    def run(self):
        top = self.a.stat(self.src)
        if top is None:
            raise OpError(404, "not found")
        if (self.dst.lower() + "/").startswith(self.src.lower() + "/"):
            raise OpError(400, "cannot copy or move a folder into itself")
        if not self.a.wii_side and not self.b.wii_side and self.move and not os.path.exists(self.dst):
            try:
                os.rename(self.src, self.dst)
                return
            except OSError:
                pass
        items = [("", top[0], top[1])]
        if top[0]:
            self.plan(self.src, "", items)
        else:
            self.st["total"] = top[1]
        if self.b.wii_side:
            big = next((r for r, d, s in items if not d and s > FAT_MAX), None)
            if big is not None and self.b.wii.fs_of(self.dst) == "FAT":
                raise OpError(413, "file too large for FAT32 (4 GB limit): " + (big or self.src))
        self.emit(True)
        seen = {}
        for rel, d, size in items:
            s = self.src + ("/" + rel if rel else "")
            t = self.dst + ("/" + rel if rel else "")
            self.cur = s
            if d:
                self.retry(self.b.mkdir, t)
                continue
            parent = t.rsplit("/", 1)[0]
            if parent not in seen:
                seen[parent] = self.retry(self.b.names, parent + "/" if parent.endswith(":") else parent)
            if t.rsplit("/", 1)[1].lower() in seen[parent]:
                if self.exists == "skip":
                    self.st["skipped"] += 1
                    self.st["done"] += size
                    self.emit()
                    continue
                if self.exists != "overwrite":
                    raise OpError(409, "already exists: " + t)
            self.transfer(s, t, size)
            if self.b.wii_side and not self.a.wii_side and is_self(self.wii, t) and size < 32 << 20:
                with open(s, "rb") as f:
                    restart_wii(self.wii, f.read(), t)
            self.st["files"] += 1
            if self.move:
                self.retry(self.a.remove, s)
        if self.move and top[0]:
            for rel, d, _ in reversed(items):
                if d:
                    self.a.rmdir(self.src + ("/" + rel if rel else ""))

    def discard_partial(self):
        """A cancelled copy leaves no .part behind on either side."""
        cur = self.cur
        if cur == self.src:
            t = self.dst
        elif cur.startswith(self.src + "/"):
            t = self.dst + cur[len(self.src):]
        else:
            return
        try:
            if self.b.wii_side:
                self.wii.json("POST", "/delete?path=" + urllib.parse.quote(t + ".part", safe=""))
            else:
                self.b.drop_part(t)
        except (OpError, OSError):
            pass

    def progress(self, chunks):
        for b in chunks:
            self.st["done"] += len(b)
            self.emit()
            yield b


# ------------------------------------------------------------------ server

STATE = {"port": PORT, "window": False}


class Server(ThreadingHTTPServer):
    """Windows lets a second socket bind a port with SO_REUSEADDR, so two app instances would
    share 8095 and split requests between them; an exclusive bind makes the second one fail."""
    allow_reuse_address = not WIN
    daemon_threads = True

    def server_bind(self):
        if WIN:
            self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        # HTTPServer.server_bind would also resolve the machine's name (getfqdn), which is slow
        # and failed in the packaged app; the name is never used.
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = "127.0.0.1", self.server_address[1]


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "WiiTTP-PC/" + VERSION

    def log_message(self, fmt, *args):
        LOG.debug("http: " + fmt, *args)

    def log_request(self, code="-", size="-"):
        level = logging.WARNING if isinstance(code, int) and code >= 400 else logging.DEBUG
        LOG.log(level, "%s %s -> %s", self.command, self.path, code)

    @property
    def wii(self):
        return self.server.wii

    # -- responses
    def send_json(self, code, obj):
        b = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(b)

    def send_err(self, code, msg):
        self.send_json(code, {"ok": False, "error": msg})

    def start_chunked(self, ctype, code=200, extra=()):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Cache-Control", "no-store")
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()

    def raw_chunk(self, b):
        if b:
            self.wfile.write(b"%x\r\n" % len(b) + b + b"\r\n")
            self.wfile.flush()

    def chunk(self, obj):
        self.raw_chunk((json.dumps(obj) + "\n").encode())

    def end_chunked(self):
        self.wfile.write(b"0\r\n\r\n")

    # -- dispatch
    def handle_any(self):
        self.close_connection = True
        host = (self.headers.get("Host") or "").lower()
        if host not in (f"127.0.0.1:{STATE['port']}", f"localhost:{STATE['port']}"):
            return self.send_err(403, "forbidden host")
        if self.command != "GET" and self.headers.get("X-WiiTTP") != "1":
            return self.send_err(403, "missing X-WiiTTP header")
        u = urllib.parse.urlsplit(self.path)
        self.q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query, keep_blank_values=True).items()}
        route = u.path
        try:
            fn = getattr(self, ("r_" + route.strip("/").replace("/", "_")) if route != "/" else "r_index", None)
            if not fn:
                return self.send_err(404, "no such endpoint")
            fn()
        except OpError as e:
            LOG.warning("%s %s: %s %s", self.command, self.path, e.code, e.msg)
            self.send_err(e.code, e.msg)
        except (ConnectionError, BrokenPipeError, Cancelled):
            LOG.info("%s %s: client went away", self.command, self.path)
        except OSError as e:
            e2 = errno_of(e)
            LOG.warning("%s %s: %r", self.command, self.path, e)
            self.send_err(e2.code, e2.msg)
        except Exception:  # noqa: BLE001 - a bug must reach the log, not kill the thread silently
            LOG.exception("%s %s crashed", self.command, self.path)
            try:
                self.send_err(500, "internal error (details are in the log)")
            except OSError:
                pass

    do_GET = do_POST = do_PUT = do_DELETE = handle_any

    def path_arg(self, key="path"):
        p = (self.q.get(key) or "").replace("\\", "/")
        if not p:
            raise OpError(400, "path missing")
        return p

    def side(self, p):
        if any(p.startswith(r) for r in self.wii.roots()):
            return "wii"
        if is_local(p):
            return "local"
        raise OpError(403, "path not allowed")

    # -- proxy to the Wii
    def proxy(self, body_len=None):
        with self.wii.lock:
            c = self.wii.conn()
            try:
                hdrs = {}
                if self.headers.get("Range"):
                    hdrs["Range"] = self.headers["Range"]
                if body_len is not None:
                    target = self.q.get("path", "")
                    keep = [] if is_self(self.wii, target) and body_len < 32 << 20 and "offset" not in self.q else None
                    c.putrequest(self.command, self.path)
                    c.putheader("Content-Type", "application/octet-stream")
                    c.putheader("Content-Length", str(body_len))
                    c.endheaders()
                    left = body_len
                    while left > 0:
                        b = self.rfile.read(min(CHUNK, left))
                        if not b:
                            raise Cancelled()
                        c.send(b)
                        if keep is not None:
                            keep.append(b)
                        left -= len(b)
                else:
                    if self.command != "GET":
                        hdrs["Content-Length"] = "0"
                    c.request(self.command, self.path, headers=hdrs)
                r = c.getresponse()
                if body_len is not None and keep is not None and r.status < 300:
                    restart_wii(self.wii, b"".join(keep), target)
            except OSError as e:
                c.close()
                raise OpError(502, f"Wii not reachable ({e})")
            try:
                self.send_response(r.status)
                for k in ("Content-Type", "Content-Range", "Content-Disposition", "Accept-Ranges"):
                    if r.getheader(k):
                        self.send_header(k, r.getheader(k))
                self.send_header("Cache-Control", "no-store")
                ln = r.getheader("Content-Length")
                if ln is not None:
                    self.send_header("Content-Length", ln)
                    self.end_headers()
                    while True:
                        b = r.read(CHUNK)
                        if not b:
                            break
                        self.wfile.write(b)
                else:
                    self.send_header("Transfer-Encoding", "chunked")
                    self.end_headers()
                    while True:
                        b = r.read1(CHUNK)
                        if not b:
                            break
                        self.raw_chunk(b)
                    self.end_chunked()
            finally:
                c.close()

    # -- routes
    def r_index(self):
        ui = bundled_ui()
        info = self.wii.info
        if info and VERSION != "dev" and vtuple(info.get("version", "0")) >= vtuple(VERSION):
            try:
                with self.wii.lock:
                    c = self.wii.conn(5)
                    c.request("GET", "/")
                    r = c.getresponse()
                    if r.status == 200:
                        ui = r.read()
                    c.close()
            except OSError:
                pass
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(ui)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(ui)

    def r_info(self):
        info = self.wii.refresh(self.q.get("refresh") == "1")
        drives = (info or {}).get("drives", []) + local_drives()
        up = self.server.updater.latest
        self.send_json(200, {"ok": True, "version": (info or {}).get("version", ""), "drives": drives,
                             "features": (info or {}).get("features", []),
                             "agent": {"version": VERSION, "update": up["version"] if up else None,
                                       "wii": self.wii.host, "wii_error": self.wii.error,
                                       "window": STATE["window"]}})

    def r_list(self):
        p = self.path_arg()
        if self.side(p) == "wii":
            return self.proxy()
        d = p if p.endswith("/") else p + "/"
        es = []
        with os.scandir(d) as it:
            for e in it:
                try:
                    isdir = e.is_dir()
                    st = e.stat()
                except OSError:
                    continue
                es.append({"name": e.name, "dir": isdir, "size": 0 if isdir else st.st_size,
                           "mtime": local_mtime(st.st_mtime)})
        self.send_json(200, {"ok": True, "path": d, "entries": es})

    def r_download(self):
        p = self.path_arg()
        if self.side(p) == "wii":
            return self.proxy()
        size = os.path.getsize(p)
        start, code = 0, 200
        m = re.match(r"bytes=(\d+)-", self.headers.get("Range") or "")
        if m and int(m.group(1)) < size:
            start, code = int(m.group(1)), 206
        name = os.path.basename(p).replace('"', "_")
        with open(p, "rb") as f:
            f.seek(start)
            self.send_response(code)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(size - start))
            self.send_header("Content-Disposition", f'attachment; filename="{name}"')
            if code == 206:
                self.send_header("Content-Range", f"bytes {start}-{size - 1}/{size}")
            self.end_headers()
            shutil.copyfileobj(f, self.wfile, CHUNK)

    def r_upload(self):
        p = self.path_arg()
        n = int(self.headers.get("Content-Length") or -1)
        if n < 0:
            raise OpError(411, "Content-Length required")
        if self.side(p) == "wii":
            return self.proxy(n)
        if p.endswith("/"):
            name = self.q.get("name", "")
            if not name or re.search(r"[/\\:]", name):
                raise OpError(403, "invalid target path")
            p += name
        left = n

        def body():
            nonlocal left
            while left > 0:
                b = self.rfile.read(min(CHUNK, left))
                if not b:
                    raise Cancelled()
                left -= len(b)
                yield b

        LocalSide(self.wii).write(p, n, body())
        self.send_json(201, {"ok": True, "size": n})

    def r_delete(self):
        p = self.path_arg()
        if self.side(p) == "wii":
            return self.proxy()
        if os.path.isdir(p):
            shutil.rmtree(p) if self.q.get("recursive") == "1" else os.rmdir(p)
        else:
            os.remove(p)
        self.send_json(200, {"ok": True})

    def r_mkdir(self):
        p = self.path_arg()
        if self.side(p) == "wii":
            return self.proxy()
        os.makedirs(p, exist_ok=True)
        self.send_json(201, {"ok": True})

    def r_rename(self):
        p, t = self.path_arg(), self.path_arg("to")
        if self.side(p) != self.side(t):
            raise OpError(400, "rename works within one side; use move")
        if self.side(p) == "wii":
            return self.proxy()
        if os.path.exists(t) and p.lower() != t.lower():
            if self.q.get("overwrite") != "1" or os.path.isdir(t):
                raise OpError(409, "already exists")
        os.replace(p, t)
        self.send_json(200, {"ok": True})

    def r_copy(self, move=False):
        p, t = self.path_arg(), self.path_arg("to")
        exists = self.q.get("exists") or ("overwrite" if self.q.get("overwrite") == "1" else "fail")
        if self.side(p) == "wii" and self.side(t) == "wii":
            return self.proxy()
        job = CopyJob(self, p, t, move, exists)
        if exists == "fail" and job.b.stat(job.dst) is not None:
            raise OpError(409, "already exists")
        self.start_chunked("application/x-ndjson")
        try:
            job.run()
            self.chunk({"ok": True, **job.st})
        except Cancelled:
            LOG.info("%s %s -> %s cancelled by the client after %s", "move" if move else "copy", p, t, job.st)
            job.discard_partial()
            return
        except OpError as e:
            LOG.warning("%s %s -> %s failed at %s: %s (%s)", "move" if move else "copy", p, t, job.cur, e.msg, job.st)
            self.chunk({"ok": False, "error": e.msg, **job.st})
        except OSError as e:
            LOG.warning("%s %s -> %s failed at %s: %r (%s)", "move" if move else "copy", p, t, job.cur, e, job.st)
            self.chunk({"ok": False, "error": errno_of(e).msg, **job.st})
        except Exception:  # noqa: BLE001
            LOG.exception("%s %s -> %s crashed at %s", "move" if move else "copy", p, t, job.cur)
            self.chunk({"ok": False, "error": "internal error (details are in the log)", **job.st})
        else:
            LOG.info("%s %s -> %s done: %s", "move" if move else "copy", p, t, job.st)
        self.end_chunked()

    def r_move(self):
        self.r_copy(True)

    def r_agent_open(self):
        p = self.path_arg()
        if self.side(p) != "local":
            raise OpError(400, "only files on this PC can be opened")
        if WIN:
            os.startfile(p)
        else:
            subprocess.Popen(["open" if sys.platform == "darwin" else "xdg-open", p])
        self.send_json(200, {"ok": True})

    def r_agent_wii(self):
        host = (self.q.get("host") or "").strip() or discover()
        if not host or not probe(host, 3):
            raise OpError(404, "no WiiTTP answered" + (" at " + host if host else " on this network"))
        self.wii.host = host
        self.wii.refresh()
        cfg = load_config()
        cfg["wii"] = host
        save_config(cfg)
        self.send_json(200, {"ok": True, "host": host})

    def body_json(self, limit=16384):
        n = int(self.headers.get("Content-Length") or 0)
        if n > limit:
            raise OpError(413, "too large")
        try:
            return json.loads(self.rfile.read(n) or b"{}")
        except ValueError:
            raise OpError(400, "bad JSON")

    def r_agent_log(self):
        """Errors the page shows or hits (JS exceptions) go into the same log."""
        j = self.body_json()
        LOG.log(logging.ERROR if j.get("level") == "error" else logging.WARNING, "ui: %s",
                str(j.get("msg", ""))[:4000])
        self.send_json(200, {"ok": True})

    def r_agent_report(self):
        self.send_json(200, {"ok": True, "text": build_report(self.wii), "logs": log_dir()})

    def r_agent_report_save(self):
        """Saves the report, opens its folder, and opens a prefilled GitHub issue."""
        j = self.body_json(64 * 1024)
        text = build_report(self.wii, j.get("note", ""))
        path = save_report(text)
        LOG.info("report saved to %s", path)
        reveal(path)
        if j.get("issue"):
            webbrowser.open(issue_url(self.wii, j.get("note", ""), os.path.basename(path)))
        self.send_json(200, {"ok": True, "path": path})

    def r_agent_logs(self):
        reveal(log_dir())
        self.send_json(200, {"ok": True})

    def r_agent_show(self):
        """A second start of the app brings this window forward instead of opening another one."""
        win = STATE.get("win") if STATE["window"] else None
        if win is not None:
            try:
                win.restore()
                win.show()
                win.on_top = True
                win.on_top = False
            except Exception:  # noqa: BLE001
                LOG.warning("cannot bring the window forward", exc_info=True)
        else:
            webbrowser.open(f"http://127.0.0.1:{STATE['port']}/")
        self.send_json(200, {"ok": True})

    def r_agent_quit(self):
        self.send_json(200, {"ok": True})
        LOG.info("quit requested from the page")
        threading.Thread(target=lambda: (time.sleep(0.3), os._exit(0)), daemon=True).start()

    def r_agent_update_check(self):
        up = self.server.updater
        up.check()
        self.send_json(200, {"ok": True, "current": VERSION, "latest": up.latest["version"] if up.latest else None,
                             "packaged": bool(getattr(sys, "frozen", False)), "error": up.error})

    def r_agent_update(self):
        self.server.updater.apply()
        self.send_json(200, {"ok": True})
        threading.Thread(target=lambda: (time.sleep(0.5), os._exit(0)), daemon=True).start()


def log_dir():
    return os.path.join(os.path.dirname(config_path()), "logs")


class _StreamToLog:
    """Windowed builds have no console; stray prints and library output still end up in the log."""

    def __init__(self, level):
        self.level, self.buf = level, ""

    def write(self, t):
        self.buf += t
        while "\n" in self.buf:
            line, self.buf = self.buf.split("\n", 1)
            if line.strip():
                LOG.log(self.level, "%s", line.rstrip())
        return len(t)

    def flush(self):
        pass

    def isatty(self):
        return False


def setup_logging(debug=False):
    os.makedirs(log_dir(), exist_ok=True)
    fh = logging.handlers.RotatingFileHandler(os.path.join(log_dir(), "wiittp-pc.log"),
                                              maxBytes=1_000_000, backupCount=4, encoding="utf-8")
    fh.setFormatter(logging.Formatter("%(asctime)s %(levelname)-7s [%(threadName)s] %(message)s"))
    LOG.addHandler(fh)
    LOG.setLevel(logging.DEBUG if debug else logging.INFO)
    if sys.stderr is not None:
        sh = logging.StreamHandler(sys.stderr)
        sh.setFormatter(logging.Formatter("%(asctime)s %(levelname)s %(message)s", "%H:%M:%S"))
        LOG.addHandler(sh)
    else:
        sys.stderr = _StreamToLog(logging.WARNING)
    if sys.stdout is None:
        sys.stdout = _StreamToLog(logging.INFO)

    sys.excepthook = lambda t, v, tb: LOG.critical("unhandled exception", exc_info=(t, v, tb))
    threading.excepthook = lambda a: LOG.critical("unhandled exception in thread %s", a.thread and a.thread.name,
                                                  exc_info=(a.exc_type, a.exc_value, a.exc_traceback))
    LOG.info("WiiTTP PC %s starting; %s; Python %s; %s", VERSION, platform.platform(), platform.python_version(),
             "packaged" if getattr(sys, "frozen", False) else "from source")


_IP = re.compile(r"\b(?!127\.0\.0\.1\b)\d{1,3}(?:\.\d{1,3}){3}\b")


def redact(text):
    """The report goes to a public issue tracker: mask what identifies the user or the network."""
    home = os.path.expanduser("~")
    for h in {home, home.replace("\\", "/")}:
        if len(h) > 3:
            text = re.sub(re.escape(h), "~", text, flags=re.I)
    for word, mask in ((getpass.getuser(), "<user>"), (socket.gethostname(), "<computer>")):
        if word and len(word) > 2:
            text = re.sub(r"(?i)\b" + re.escape(word) + r"\b", mask, text)
    return _IP.sub("<ip>", text)


def log_tail(lines=400):
    out = []
    for name in ("wiittp-pc.log.1", "wiittp-pc.log"):
        try:
            with open(os.path.join(log_dir(), name), encoding="utf-8", errors="replace") as f:
                out.extend(f.readlines())
        except OSError:
            pass
    return "".join(out[-lines:])


def environment(wii):
    info = wii.info or {}
    drives = ", ".join(f"{d['root']} {d.get('fs')}{'' if d.get('mounted') else ' (not mounted)'}"
                       for d in info.get("drives", []))
    return (f"WiiTTP PC: {VERSION} ({'packaged' if getattr(sys, 'frozen', False) else 'from source'})\n"
            f"OS: {platform.platform()}\n"
            f"Python: {platform.python_version()}\n"
            f"Window: {'native' if STATE['window'] else 'browser'}\n"
            f"Wii: {'WiiTTP ' + info['version'] if info else 'not reachable (' + str(wii.error) + ')'}\n"
            f"Wii drives: {drives or '-'}\n")


def build_report(wii, note=""):
    text = ("WiiTTP PC problem report\n"
            f"Created: {time.strftime('%Y-%m-%d %H:%M:%S %z')}\n\n"
            + (f"What happened:\n{note.strip()}\n\n" if note.strip() else "")
            + environment(wii) + "\n--- log (newest last) ---\n" + log_tail())
    return redact(text)


def save_report(text):
    d = os.path.join(os.path.expanduser("~"), "Downloads")
    if not os.path.isdir(d):
        d = log_dir()
    path = os.path.join(d, time.strftime("wiittp-report-%Y%m%d-%H%M%S.txt"))
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    return path


def issue_url(wii, note, filename):
    errors = [l.rstrip() for l in log_tail(2000).splitlines() if re.search(r"\b(WARNING|ERROR|CRITICAL)\b", l)][-15:]
    body = redact(
        "**What happened**\n\n" + (note.strip() or "<describe what you did and what went wrong>") + "\n\n"
        "**Environment**\n\n```\n" + environment(wii) + "```\n\n"
        "**Recent warnings and errors**\n\n```\n" + ("\n".join(errors) or "(none)") + "\n```\n\n"
        f"Full report: please attach `{filename}` (saved in your Downloads folder; drag it into this box).\n")
    title = "PC app: " + (note.strip().splitlines()[0][:80] if note.strip() else "problem report")
    url = ISSUES + "?" + urllib.parse.urlencode({"title": redact(title), "body": body, "labels": "bug"})
    while len(url) > 7500 and errors:
        errors.pop(0)
        body = body.split("**Recent warnings and errors**")[0] + "**Recent warnings and errors**\n\n```\n" + \
            "\n".join(errors) + "\n```\n\n" + f"Full report: please attach `{filename}`.\n"
        url = ISSUES + "?" + urllib.parse.urlencode({"title": redact(title), "body": redact(body), "labels": "bug"})
    return url


def reveal(path):
    try:
        if WIN:
            if os.path.isfile(path):
                subprocess.Popen(["explorer", "/select,", os.path.normpath(path)])
            else:
                os.startfile(path)
        else:
            subprocess.Popen(["open" if sys.platform == "darwin" else "xdg-open",
                              path if os.path.isdir(path) else os.path.dirname(path)])
    except OSError as e:
        LOG.warning("cannot open %s: %r", path, e)


def open_window(url):
    """Shows the UI in a native window and returns when it is closed; False if that is not possible."""
    try:
        import webview
    except ImportError:
        return False
    try:
        webview.settings["ALLOW_DOWNLOADS"] = True
    except (AttributeError, TypeError):
        pass
    try:
        STATE["win"] = webview.create_window("WiiTTP", url, width=1280, height=800, min_size=(640, 420),
                                             background_color="#11151a")
        STATE["window"] = True
        # Force WebView2 on Windows: the old MSHTML engine cannot run the page.
        webview.start(gui="edgechromium" if WIN else None, private_mode=False,
                      storage_path=os.path.join(os.path.dirname(config_path()), "webview"))
        return True
    except Exception:  # noqa: BLE001 - any engine failure means: use the browser instead
        LOG.warning("native window unavailable; using the browser", exc_info=True)
        STATE["window"], STATE["win"] = False, None
        return False


def selftest():
    """Run by CI on the packaged binary: fails when a module the window needs was not bundled."""
    try:
        import webview  # noqa: F401
        if WIN:
            import clr  # noqa: F401  (pythonnet, used by pywebview's WinForms/WebView2 backend)
            import webview.platforms.winforms  # noqa: F401
        "wii.local".encode("idna")
    except Exception:  # noqa: BLE001
        LOG.exception("selftest failed")
        return 1
    LOG.info("selftest passed")
    return 0


def running_version(port):
    try:
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
        c.request("GET", "/info")
        j = json.loads(c.getresponse().read() or b"{}")
        c.close()
        return (j.get("agent") or {}).get("version")
    except (OSError, ValueError, http.client.HTTPException):
        return None


def take_over(port):
    """Another version holds the port (an old copy, or one stuck after a broken update): ask it to
    quit so this one can start. True once the port is free."""
    try:
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        c.request("POST", "/agent/quit", headers={"X-WiiTTP": "1", "Content-Length": "0"})
        c.getresponse().read()
        c.close()
    except (OSError, http.client.HTTPException):
        return False
    for _ in range(20):
        time.sleep(0.5)
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.5).close()
        except OSError:
            return True
    return False


def focus_running(port):
    """One app instance owns the server and the window; a second start only asks it to show itself."""
    try:
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        c.request("POST", "/agent/show", headers={"X-WiiTTP": "1", "Content-Length": "0"})
        ok = c.getresponse().status == 200
        c.close()
        return ok
    except (OSError, http.client.HTTPException):
        return False


def show(url, browser):
    if browser or not open_window(url):
        webbrowser.open(url)
        return False
    return True


def main():
    ap = argparse.ArgumentParser(description="WiiTTP PC file manager")
    ap.add_argument("--wii", help="Wii address (default: last used, else found on the network)")
    ap.add_argument("--port", type=int, default=PORT)
    ap.add_argument("--browser", action="store_true", help="use the default browser, not a window")
    ap.add_argument("--no-window", "--no-browser", action="store_true", help="only run the server")
    ap.add_argument("--wait-port", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument("--debug", action="store_true", help="log every request")
    ap.add_argument("--selftest", action="store_true", help=argparse.SUPPRESS)
    a = ap.parse_args()
    setup_logging(a.debug)
    respawn_if_stale_bundle()
    if a.selftest:
        logging.shutdown()
        os._exit(selftest())
    STATE["port"] = a.port
    url = f"http://127.0.0.1:{a.port}/"
    cleanup_old_binary()

    srv = None
    for attempt in range(30):
        try:
            srv = Server(("127.0.0.1", a.port), Handler)
            break
        except OSError:
            if not (a.wait_port or a.no_window):
                other = running_version(a.port)
                if other and other != VERSION and attempt == 0:
                    LOG.info("WiiTTP PC %s is running on %s; replacing it with %s", other, url, VERSION)
                    if take_over(a.port):
                        continue
                LOG.info("already running on %s; bringing it forward", url)
                if not focus_running(a.port):
                    webbrowser.open(url)
                return
            time.sleep(0.5)
    if srv is None:
        sys.exit(f"port {a.port} is busy")
    srv.daemon_threads = True

    cfg = load_config()
    srv.wii = Wii(a.wii or cfg.get("wii"))
    srv.updater = Updater()

    def background():
        if not a.wii and not (srv.wii.host and probe(srv.wii.host, 3)):
            LOG.info("looking for the Wii on the network (saved: %s)", srv.wii.host)
            host = discover()
            if host:
                srv.wii.host = host
                cfg["wii"] = host
                save_config(cfg)
        srv.wii.refresh()
        LOG.info("Wii: %s, %s", srv.wii.host or "not found",
                 "WiiTTP " + srv.wii.info["version"] if srv.wii.info else srv.wii.error)
        srv.updater.check()
        if srv.updater.latest:
            LOG.info("update available: %s", srv.updater.latest["version"])

    def watch():
        """Keeps looking for the Wii while it is unreachable, so the page recovers by itself."""
        while True:
            time.sleep(10)
            if srv.wii.info is None:
                srv.wii.wait_back(limit=8)

    threading.Thread(target=background, daemon=True).start()
    threading.Thread(target=watch, daemon=True, name="wii-watch").start()
    LOG.info("serving on %s", url)
    if a.no_window:
        try:
            srv.serve_forever()
        except KeyboardInterrupt:
            pass
        return
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    if show(url, a.browser):
        LOG.info("window closed; exiting")
        logging.shutdown()
        os._exit(0)
    # Browser mode: keep serving until the page's Quit button or Ctrl+C.
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
