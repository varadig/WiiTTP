# WiiTTP

A single-connection HTTP/1.1 + raw TCP file server for the Nintendo Wii. A two-panel, keyboard-driven
file manager in the browser lets you browse, upload, download, copy, move, rename and delete files on
`sd:/` and `usb:/`; `tools/wiittp.py` handles large transfers.

## PC app (this computer's drives next to the Wii's)

A browser page served by the Wii cannot see the PC's disks, so `WiiTTP-PC` shows the same file manager
in its own window (WebView2 on Windows; `--browser` uses the default browser instead) and adds this
computer's drives (local, removable, mapped network drives;
type a UNC path such as `//server/share/` in the path bar). F5/F6 between a PC panel and a Wii panel
copy or move directly; Enter opens a PC file with its default program.

- Start `WiiTTP-PC-windows-x64.exe` (the page served by the Wii has a download button for it).
  Closing the window quits the app; it serves the UI on `http://127.0.0.1:8095`, and without
  WebView2 it opens that address in the browser and shows a `Quit PC app` button.
- It finds the Wii by itself (see *Discovery* below) and remembers it in
  `%APPDATA%\WiiTTP\pc.json`; `Wii address` in the toolbar sets it by hand.
- The page comes from the Wii when the Wii runs the same or a newer version, otherwise the copy
  built into the app is used, so a `boot.dol` update also updates the PC app's UI.
- `Check for updates` (toolbar) asks GitHub for the latest release of `varadig/WiiTTP`; when it is
  newer the button reads `Update to vX`, and one click downloads the new binary, replaces the running
  file and restarts it.
- When the connection to the Wii drops, transfers wait for it (searching the network again if its
  address changed) and continue where they stopped: downloads with `Range`, uploads with `offset=`.
- Logs: `%APPDATA%\WiiTTP\logs\wiittp-pc.log` (rotated, 5 × 1 MB; `--debug` logs every request).
  Errors in the page are logged there too. `Report a problem` saves a report with user name,
  computer name, home folder and IP addresses masked, and opens a prefilled GitHub issue to attach
  it to.
- It listens only on 127.0.0.1, rejects other `Host` headers, and changes files only for requests that
  carry `X-WiiTTP: 1` (which other web sites cannot send without a CORS preflight it never grants).
- Build: `pip install pyinstaller pywebview && python pc/build.py` (version from the Makefile) →
  `dist/WiiTTP-PC-windows-x64.exe`. Run from source: `python pc/wiittp_pc.py [--wii IP]`.
  CI builds it on every push and attaches it to `v*` releases; macOS and Linux go in the job's matrix.

## Web UI keys

| Key | Action | Key | Action |
|---|---|---|---|
| Tab | switch panel | Enter / double-click | open folder, download file |
| Insert / Space | select and move down | Backspace | parent folder |
| `+` / `-` | select / unselect by wildcard (`*.wbfs;*.dol`) | `*` | invert selection |
| Ctrl+A | select all / none | Ctrl+R | refresh both panels |
| F2 / Shift+F6 | rename | F3 | view (text, hex or image; first 64 KB) |
| F5 / F6 | copy / move to the other panel | F7 | new folder |
| F8 / Delete | delete (folders recursively) | F9 / F10 | upload / download |
| Alt+F1 / Alt+F2 | drive of left / right panel | Ctrl+L | edit path |

Operations act on the selection, or on the item under the cursor. Ctrl+click toggles selection,
Shift+click selects a range, and clicking the icon toggles selection (for touch screens). Drop files
or folders on a panel to upload them there. The page sends one request at a time.

## Layout

```
Makefile                    devkitPPC build: make | make NTFS=1 | make dist | make run
source/
  main.c                    startup, accept loop (one client at a time), clean exit
  net.c/.h                  non-blocking sockets, deadline-based recv/send, DHCP
  http.c/.h                 request parser, routes, streaming multipart parser
  fsops.c/.h                rename, recursive copy/move/delete (shares the 64 KB transfer buffer)
  rawtcp.c/.h               raw TCP protocol (port 8081)
  xfer.c/.h                 the single 64 KB transfer buffer, socket<->file streaming
  storage.c/.h              SD/USB mount (FAT, optional NTFS), path checks, free space
  ui.c/.h                   console, Wii Remote / GC pad / Reset / Power handling, progress line
data/index.html             web UI (linked into the .dol with bin2o)
apps/WiiTTP/meta.xml        HBC / OSC metadata (version + date are stamped by `make dist`)
apps/WiiTTP/icon.png        128x48 icon (regenerate: python tools/make_icon.py)
tools/wiittp.py             PC client (stdlib only)
pc/wiittp_pc.py             PC app: local + network drives in the UI, self-update (stdlib only)
pc/build.py                 PyInstaller build of the PC app
.github/workflows/build.yml CI: builds boot.dol and the release zip; a v* tag publishes a release
```

## Build

With devkitPro installed (`dkp-pacman -S wii-dev`):

```sh
make                  # boot.dol
make dist             # dist/WiiTTP-1.0.0.zip -> apps/WiiTTP/{boot.dol,meta.xml,icon.png}
make VERSION=1.1.0 dist
make NTFS=1           # needs libntfs installed in portlibs; NTFS USB is mounted as usb:/
```

Without a local toolchain, build with Docker:

```sh
docker run --rm -v "$PWD:/src" -w /src devkitpro/devkitppc make
```

## HTTP API (port 80)

| Method | Endpoint | Notes |
|---|---|---|
| GET | `/` | web UI |
| GET | `/info[?refresh=1]` | drives and free/total space. Free space is measured at start and then adjusted by each write and delete; `refresh=1` measures again (slow on big FAT32 disks) and remounts a drive that dropped off |
| GET | `/list?path=sd:/dir/` | `{"ok":true,"path":..,"entries":[{"name","dir","size","mtime"}]}` |
| GET | `/download?path=..` | streamed; supports `Range: bytes=N-` for resume |
| POST/PUT | `/upload?path=sd:/dir/file.bin[&offset=N]` | raw body (`Content-Length` required) **or** `multipart/form-data`; if the path ends in `/`, the name comes from `name=` or the multipart filename. `offset=N` resumes: the body is appended to `file.bin.part`, which must be exactly N bytes (409 with `"part":<size>` otherwise) |
| DELETE/POST | `/delete?path=..[&recursive=1]` | file or empty directory; `recursive=1` deletes a folder with its contents |
| POST | `/mkdir?path=..` | |
| POST | `/rename?path=..&to=..[&overwrite=1]` | same drive only; 409 if `to` exists |
| POST | `/copy?path=..&to=..[&exists=fail\|overwrite\|skip]` | file or folder (recursive), also sd ↔ usb |
| POST | `/move?path=..&to=..[&exists=..]` | `rename()` on one drive, else copy and delete |

`/copy` and `/move` answer `application/x-ndjson`: progress lines
`{"file","files","skipped","done","total"}` about four times a second, then one line with `"ok"`
(and `"error"` when it is false). Closing the connection or pressing HOME cancels; the file being
copied is written to `<file>.part` and removed. `exists=fail` (default) refuses up front with 409 if
the top-level target exists. Copying a file of 4 GB or more to a FAT drive is refused (413).

```sh
curl -T game.wbfs "http://WII_IP/upload?path=usb:/wbfs/game.wbfs"
curl -F "f=@boot.dol" "http://WII_IP/upload?path=sd:/apps/foo/"
curl -C - -o game.wbfs "http://WII_IP/download?path=usb:/wbfs/game.wbfs"
```

Uploads are written to `<file>.part` and renamed only when complete, so a dropped connection never
leaves a truncated file under the real name. When the connection drops during a raw-body upload the
`.part` is kept, and the upload can continue with `offset=<size of the .part>` (the web UI and the PC
app do this by themselves; `/info` lists `"resume"` in `features`). If the Wii's network stops
working, WiiTTP restarts it and keeps serving.

## Raw TCP (port 8081)

All integers are big-endian. One request per connection.

```
request : [ACTION u8][PATH_LEN u16][PATH][FILE_SIZE u64][RAW_BYTES...]
reply   : [STATUS u8][VALUE u64]
U  upload    server replies once (go-ahead) BEFORE the data, then again with bytes written
D  download  FILE_SIZE = resume offset; reply VALUE = bytes that follow, then the data
R  remove    M  mkdir
STATUS 0 ok, 1 bad request, 2 not found, 3 I/O, 4 path not allowed, 5 network
```

The go-ahead reply lets the client stop before it sends gigabytes to a path that cannot be opened.

```sh
python tools/wiittp.py 192.168.1.50 put "./wbfs/Game [RSBE01]" usb:/wbfs/
python tools/wiittp.py 192.168.1.50 get "usb:/wbfs/Game [RSBE01]/RSBE01.wbfs"   # re-run to resume
python tools/wiittp.py 192.168.1.50 cp sd:/apps/foo usb:/apps/foo --exists skip      # on the Wii
python tools/wiittp.py 192.168.1.50 mv sd:/old.dol sd:/apps/foo/boot.dol
python tools/wiittp.py 192.168.1.50 rm -r usb:/wbfs/Old\ Game\ [RABC01]
```

## Updating WiiTTP on the Wii

WiiTTP remembers the path it was started from (`argv[0]`, shown as `self` in `/info`). When an
upload replaces that file, it finishes the request and exits to the Homebrew Channel. Whoever
uploaded it then sends the new build back through HBC's wiiload service (TCP 4299), and HBC starts
it: the PC app does this by itself, and so does

```sh
python tools/wiittp.py 192.168.1.50 update boot.dol   # every drive's copy, the running one last
```

Without either, the Wii waits in the Homebrew Channel; start WiiTTP there. The check is a path
comparison after each completed upload, so it costs nothing while serving.

## Discovery (UDP port 8082)

The Wii answers a datagram that starts with `WIITTP?` with `WIITTP/<version> http=80 raw=8081`, sent
back to the asker. The PC app broadcasts the question (to `255.255.255.255` and each local `/24`
broadcast address) up to three times, 1.2 s apart, since a Wii busy with a transfer answers only
between requests. The responder is one non-blocking socket polled in the idle loop that reads at most
four datagrams per pass. Wii builds without it are still found through the ARP cache.

## Why it does not drop connections

- **One socket at a time.** The main loop accepts a client, serves it from start to finish, and
  closes it. Other clients wait in a backlog of 3. IOS never holds more than one active TCP stream,
  and that is where most Wii FTP servers break down (a control channel plus a data channel, or
  parallel browser requests).
- **Bounded I/O.** No `net_send`/`net_recv` call is larger than 8 KB, so IOS's small socket
  buffers never have to absorb a burst. Disk writes are batched to 64 KB, because FAT32 on SD is
  slow with small writes. The same static 64 KB buffer serves every transfer: RAM use does not
  depend on file size, and no transfer calls `malloc`.
- **Our own timeouts.** IOS does not reliably honour `SO_RCVTIMEO`/`SO_SNDTIMEO`, and a blocking
  `net_recv` cannot be interrupted. All sockets are non-blocking (`net_fcntl`). On `-EAGAIN` the
  server sleeps 1 ms and checks the controller every 100 ms. A transfer is cancelled after
  20 seconds with no progress. HOME still works in the middle of a transfer.
- **Sends are blocking, receives are not.** On a non-blocking socket IOS can transmit part of a
  buffer and still return `-EAGAIN`, so a retry duplicates data. `sock_send_all` therefore switches
  the socket to blocking mode for the duration of the send. The server never reads further ahead
  from disk than one buffer.
- **No close-delimited bodies.** IOS often resets connections on close, and Windows then discards
  unread data. Every response has a `Content-Length` or uses chunked encoding, and the server sends
  FIN (`net_shutdown`) and waits for the client before it closes the socket.
- **Idle browser connections are parked.** Browsers open speculative connections that never carry
  a request. Accepted sockets wait in a small pool, and the first one that sends data is served.
- **Idle loop.** `VIDEO_WaitVSync()` plus pad polling, about 60 checks per second.

## Limits / notes

- There is no authentication. Use it only on a trusted LAN.
- FAT32 limits files to 4 GB - 1 byte. Use split WBFS files, or NTFS with `NTFS=1`.
- Resuming from an offset above 2 GB needs a 64-bit `off_t`. On toolchains with a 32-bit
  `off_t`, such resumes are refused cleanly (HTTP 416 / status 1) instead of corrupting data.
- `Transfer-Encoding: chunked` uploads are rejected with 411. Browsers and curl send a
  `Content-Length`.

## Open Shop Channel

1. Tag a release: `git tag v1.0.0 && git push --tags`. CI attaches `WiiTTP-1.0.0.zip`, which has
   the exact `apps/WiiTTP/` layout HBC and OSC expect.
2. Submit the app through the Open Shop Channel's current submission process (see their website),
   pointing at that release zip. TinyWiiBackupManager's store reads from OSC, so the app shows up
   there once it is accepted.
