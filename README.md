# CloudFetch

A PS5 payload (ps5-payload-sdk ELF) that downloads your own game backups from cloud storage to the console.
It extracts archives, installs packages, and tells ShadowMountPlus to look for new games. You control it from
any browser on your network, or from the PS5's own browser.

It was written for firmware 9.00 with kstuff and ShadowMountPlus. It should also work on other firmwares that
elfldr supports.

> **Read-only towards other payloads.** CloudFetch never changes the state of kstuff, ShadowMountPlus or
> ps5upload. It only reads from them:
> - kstuff is detected by probing it, never toggled.
> - ShadowMountPlus is reached only through its documented HTTP API. Its config.ini is read, never written.
> - ps5upload is not contacted at all. Its ports are kept free.

---

## Features

**Download queue**
- Paste links, or load a list of links from a URL (plain text or JSON, see below).
- Choose a destination per download.
- Resumes with HTTP Range after a drop, a pause or a restart of the payload. If a server ignores Range, the
  download starts over cleanly instead of corrupting the file.
- Retries with backoff (count is configurable). The download link is resolved again on each retry, because
  Google Drive and MEGA links expire.
- Pause, resume, retry, cancel and remove. Shows progress, speed and time left.
- Parallel pieces: a large file (32 MB and up) on a server that supports ranges is downloaded over several
  connections at once (4 by default, 1 to 8 in Settings). Each piece resumes on its own after a pause or a
  restart. A connection that finishes early takes over half of the biggest piece left.
- Downloads keep running if the browser closes. The queue is saved to `/data/cloudfetch/queue.json` and picks
  up again when the payload restarts.
- Before starting, checks free space for the archive plus its extracted contents. For a single remote zip it
  reads the exact uncompressed size from the central directory. Otherwise it estimates (archive size × 110%,
  configurable).

**Link types**

| Type | Notes |
|---|---|
| Direct HTTP/HTTPS | Any server. Content-Disposition names are used. |
| Google Drive | `/file/d/ID`, `open?id=`, `uc?id=`. Handles the "can't scan for viruses" confirm page. Reports quota exceeded and private files clearly. **Folders are not supported.** |
| Dropbox | `dl=0` is rewritten to `dl=1`. Shared folder links download as a zip. |
| OneDrive / SharePoint | `1drv.ms` and `onedrive.live.com` through the shares API. SharePoint uses `download=1`. Personal links are best-effort, because Microsoft changes them often. |
| WebDAV / Nextcloud / ownCloud | `https://user:pass@host/remote.php/dav/...`. Folders are walked with PROPFIND and downloaded as a game folder. Public shares `/s/TOKEN` become `/s/TOKEN/download`. |
| S3 presigned | Detected by `X-Amz-Signature`. HEAD is never sent, because it would break the signature. |
| MEGA (experimental) | `mega.nz/file/H#K` and the legacy `#!H!K`. Decrypted on the fly (AES-128-CTR). Resume works. **Folders are not supported.** |

**Extraction** (libarchive 3.8, streamed to disk block by block, no 7zDec)
- zip (including zip64, ZipCrypto and WinZip AES), 7z (including large solid archives), rar and rar5, and tar.gz/xz/zst.
- Split sets, which are grouped automatically when you paste all parts:
  - `.zip.001` (raw split)
  - `.z01` + `.zip` (spanned)
  - `.7z.001`
  - `.part1.rar`
  - `.rar` + `.r00`
- Passwords per download.
- If the archive holds a single top folder, it is placed directly in the destination. If it holds loose files,
  they go into a folder named after the archive.
- Optionally deletes the archive afterwards.
- After extracting, the files are scanned up to six folders deep:
  - Game folders (with `sce_sys/param.json`) wrapped in extra folders are moved up into the destination
    folder, because ShadowMountPlus only looks one level below a scan folder by default.
  - Disk images are moved up the same way.
  - `.pkg` files are installed (base game first, then updates), when install is on.
  - An archive inside the archive is extracted too (one level).
  - Folders left empty are removed. Readme and nfo files stay where they were.

**Install**
- `.pkg`: installed with `sceAppInstUtilInstallByPackage`.
  - Fake packages need kstuff, so CloudFetch checks it first. If kstuff is not active, the job is marked
    failed with **"Not installed: …"** and the reason. The .pkg stays on disk. It is never reported as a success.
  - ShadowMountPlus pauses kstuff while a game runs. In that case the message tells you to close the game.
  - Optional "install from URL": the PS5 installer streams from a local loopback proxy, so the file is never
    saved first.
- `.ffpkg`, `.exfat`, `.ffpfs` images and game folders: placed in a ShadowMountPlus scan folder, then a rescan
  is requested.
  - Images default to an external drive.
  - An image saved to internal storage shows a warning.
- `.elf` / `.bin` payloads: saved to `/data/OnionHEN/payloads`, sent to elfldr on 127.0.0.1:9021, or kept where
  they were downloaded.

**After download**
- Game folders are checked for `sce_sys/param.json`.
- `chmod 777` is applied on internal storage (exFAT USB drives have no permissions).
- ShadowMountPlus `POST /api/v1/scan` is called, but only if `/api/v1/version` lists the `rescan` capability.
- A PS5 notification is sent when a download finishes or fails.

**App**
- One ELF that serves the web UI on port **9595** (configurable).
- The UI is ES5 and XHR only, with no CDN. It works in the PS5 browser and has large, controller-friendly
  buttons.
- Single instance: loading it again replaces the running copy, and the queue carries over. The process is named
  `cloudfetch.elf`.
- **Shut down** button in the UI, which stops cleanly and saves the queue.
- HTTPS uses curl with statically linked mbedTLS and a built-in Mozilla CA bundle.
- Optional PIN for the web UI.

---

## File layout

```
cloudfetch/
├── Makefile               PS5 build (ps5-payload-sdk) → cloudfetch.elf
├── Makefile.posix         Linux build + tests → cloudfetch-posix
├── VERSION
├── README.md, CHECKLIST.md
├── certs/cacert.pem       built-in CA bundle (scripts/update-certs.sh refreshes it)
├── scripts/
│   ├── build-deps-ps5.sh  builds zlib, xz, zstd, mbedTLS, curl, libarchive into deps/ps5
│   └── update-certs.sh
├── tools/bin2c.py         embeds web/ and the CA bundle in the ELF
├── third_party/cjson/     cJSON 1.7.18 (MIT)
├── web/                   index.html, app.js, style.css (ES5)
├── app/                   home-screen app: src/main.cpp, sce_sys/ (param.json, icon0.png), build-app.sh
├── src/
│   ├── main.c             startup, single instance, signals, notifications
│   ├── httpd.c            small threaded HTTP/1.1 server
│   ├── api.c              JSON API, PIN sessions, link and list import
│   ├── queue.c            jobs, workers, queue.json persistence
│   ├── pipeline.c         resolve → space check → download → extract → install → rescan
│   ├── download.c         curl transfers: .part files, Range resume, progress
│   ├── resolve.c          Google Drive, Dropbox, OneDrive, WebDAV, S3, generic links
│   ├── mega.c             MEGA API + AES
│   ├── extract.c          libarchive streaming, split sets, zip64 sizing
│   ├── smp.c              ShadowMountPlus API client (read + rescan only)
│   ├── storage.c          destinations, connected drives, internal or external
│   ├── serve.c            loopback file server and proxy for install-from-URL
│   ├── config.c           settings, reserved-port table
│   ├── platform_ps5.c     notifications, kstuff probe, pkg install, browser, process tools
│   ├── platform_posix.c   Linux stand-ins (used by tests)
│   └── log.c, util.c
└── tests/
    ├── mock_server.py     mock cloud services + ShadowMountPlus API
    └── run_tests.py       end-to-end tests against cloudfetch-posix
```

---

## Building

### PS5 payload

You need a current [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) release and its LLVM toolchain.

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make deps        # once: downloads and builds the static libraries into ./deps/ps5 (about 5 minutes)
make             # → cloudfetch.elf
```

`make deps` needs `curl`, `cmake`, `make` and `autoconf`. It fetches zlib 1.3.1, xz 5.6.4, zstd 1.5.6,
mbedTLS 3.6.4, curl 8.11.1 and libarchive 3.8.1.

### Linux build (for development and tests)

```sh
sudo apt install libcurl4-openssl-dev libarchive-dev libmbedtls-dev zip p7zip-full python3
make -f Makefile.posix
make -f Makefile.posix test          # 51 end-to-end tests with mocked cloud services
./cloudfetch-posix -p 9595 -d ./data # then open http://localhost:9595
```

Test-only variables:
- `CF_ROOT_PREFIX=/tmp/fake` fakes `/data` and `/mnt`.
- `CF_FAKE_KSTUFF=active|inactive` and `CF_FAKE_INSTALL=ok` fake kstuff and the installer.

---

## Sending it to the PS5

Start your exploit chain as usual. With OnionHEN, kstuff and ShadowMountPlus that means loading kstuff first,
because current OnionHEN does not bundle it. Then send the ELF to elfldr on port 9021.

```sh
make send PS5_HOST=192.168.1.50                    # uses the SDK's deploy tool
# or plain netcat:
nc -q 1 192.168.1.50 9021 < cloudfetch.elf         # GNU / Debian netcat
nc -N 192.168.1.50 9021 < cloudfetch.elf           # OpenBSD netcat (macOS: nc 192.168.1.50 9021 < cloudfetch.elf)
```

Payload Manager, ps5upload's payload sender and etaHEN's payload menu also work.

You get a PS5 notification: **"CloudFetch 0.6.0 / Open http://192.168.1.50:9595"**.
- If *Open browser on start* is on, the PS5 browser opens at that page. It is off by default.
- From a phone or PC, open the address shown.

### Home-screen app (CloudFetch tile)

`PPSA99595.zip` holds a title folder that ShadowMountPlus puts on the home screen. It carries its own copy of
`cloudfetch.elf`.

1. Unzip it and copy the `PPSA99595` folder to `/data/homebrew/` over FTP, so that
   `/data/homebrew/PPSA99595/eboot.bin` exists.
2. Wait about 15 seconds. A **CloudFetch** tile appears on the home screen.
3. Open it after your exploit chain has run. The app:
   - asks CloudFetch on 127.0.0.1:9595 whether it is running,
   - if not, sends its copy of the payload to elfldr on port 9021,
   - then asks CloudFetch to open its page in the PS5 web browser.

The app shows the address to use from a phone or PC, and any error. Downloads run in the payload, so they keep
going after you close the app. If you changed CloudFetch's port from 9595, the app cannot find it; open the page
in the browser yourself.

To rebuild the app, build `cloudfetch.elf` first, then:

```sh
git clone https://github.com/MiladRTX/ps5-homebrew-starter   # its kit/ folder is ps5-native-app-boilerplate
app/build-app.sh ps5-homebrew-starter/kit                     # → app/build/PPSA99595 and PPSA99595.zip
```

The kit needs clang-18, lld-18, ninja, python3, wget and unzip. It downloads its own pinned payload SDK and
zlib. If zlib.net is unreachable, put zlib-1.3.2.tar.gz from the GitHub release in
`<kit>/.deps/native/zlib/`. The hash is the same. The app source is GPL-3.0, because it builds on the kit's
GPL-3.0 renderer.

### Sending links from your phone

Open `http://<ps5-ip>:9595/send` on your phone. It's a small page with a link box and a **Send to PS5** button,
and the download starts on the console right away. Add it to your home screen for one-tap access. The full UI
(`/`) also works on a phone.

**"Send to PS5" in the Android share menu**, using the free app *HTTP Shortcuts* (Play Store):

1. Create a new shortcut and choose **Regular shortcut**.
2. Set the method to **POST** and the URL to `http://<ps5-ip>:9595/api/jobs`.
3. Under *Request body*, choose **Custom text** with content type `application/json`, and enter
   `{"text": "{{share text}}"}`. Insert `{{share text}}` with the variable button: create a *Text* variable,
   and tick "Allow receiving value from share dialog".
4. If you set a PIN, add the header `X-PIN` with your PIN.
5. Under *Trigger & execution*, turn on showing it in the share menu.

Now, in any app or browser, **Share → Send to PS5** sends the link. Any link inside the shared text is picked
out, and a PS5 notification confirms it arrived.

On **iPhone**, make a Shortcut that accepts URLs from the Share Sheet. Use *Get Contents of URL* with method
POST to the same address, a JSON body with a `text` field set to the Shortcut Input, and the `X-PIN` header if
you set a PIN.

### Updates

CloudFetch updates itself from the releases of
[github.com/gtm99/cloudfetch-ps5](https://github.com/gtm99/cloudfetch-ps5):

- **Automatic:** it checks 90 seconds after starting, then every 6 hours (10 minutes after a failed check). When nothing is downloading, it updates.
- **Manual:** use *Settings → Updates → Check for updates*, then **Update now**.
- **What an update does:**
  1. Downloads the new `cloudfetch.elf` and checks its SHA-256 against the release.
  2. Refreshes the home-screen app in `/data/homebrew/PPSA99595`, if it's installed.
  3. Replaces `/data/OnionHEN/payloads/cloudfetch.elf`, if you auto-start it from there.
  4. Keeps a copy in `/data/cloudfetch/cloudfetch.elf`.
  5. Sends the new ELF to elfldr. It replaces the running copy, and the queue carries on.
- **Turning it off:** clear *Update CloudFetch automatically* in Settings.

To publish a release: build `cloudfetch.elf` and `app/build/PPSA99595.zip`, then create a GitHub release tagged
`vX.Y.Z` with both files attached. The repository must be public, because the console reads releases without
signing in.

### Auto-start with OnionHEN

1. Copy `cloudfetch.elf` to `/data/OnionHEN/payloads/`.
2. Create an empty marker file next to it: `/data/OnionHEN/payloads/cloudfetch.elf.auto_start`.

Both steps can be done over FTP. OnionHEN then loads CloudFetch after its own startup, so kstuff and
ShadowMountPlus are already running.

### Stopping it

Use the **Shut down** button in the UI. Running downloads are paused and resume on the next start. Loading
the ELF again also replaces the running copy.

---

## Using it

**Add**
- Paste one link per line.
- Choose a destination:
  - **Auto** sends images to the image default (`/mnt/usb0/homebrew`, or the first connected USB or extended
    drive if that one is missing), and everything else to `/data/homebrew`.
  - A ShadowMountPlus scan folder.
  - A custom path.
- Set the options: extract, delete archive, install, install from URL, rescan, password, and what to do with `.elf` files.
- All parts of a split archive pasted together become one job.
- `# comments` and blank lines are ignored.

**Load list**: give the URL of a text file (one link per line) or a JSON file:

```json
{
  "items": [
    "https://example.com/Game1.zip",
    { "url": "https://drive.google.com/file/d/XXXX/view", "name": "Game 2", "dest": "/mnt/usb0/homebrew",
      "password": "secret", "delete_archive": true },
    { "parts": ["https://host/Game3.7z.001", "https://host/Game3.7z.002"], "dest": "/data/homebrew" },
    { "folder": "PPSA12345", "dest": "/mnt/usb0/etaHEN/games",
      "files": [ { "url": "https://host/eboot.bin", "path": "eboot.bin" },
                 { "url": "https://host/param.json", "path": "sce_sys/param.json" } ] },
    { "url": "https://host/update.pkg", "install": true, "stream_install": true },
    { "url": "https://host/tool.elf", "elf_action": "payloads" }
  ]
}
```

A bare JSON array works too. Per-item keys:
- `url`, `name`, `dest`, `password`, `auth` (a full Authorization header value)
- `extract`, `delete_archive`, `install`, `stream_install`, `smp_rescan`, `as_one_archive`
- `elf_action`: `keep`, `payloads` or `send`
- `parts` or `folder` + `files`

**Destinations**: only connected drives are listed (`/mnt/usb0–7`, `/mnt/ext0–1`, plus their `homebrew/` and
`etaHEN/games/` folders), along with `/data/homebrew` and `/data/etaHEN/games`. Custom ShadowMountPlus scan
paths from its settings are added. Any absolute path can be typed as *Custom*.

**Settings**: port, PIN, parallel downloads (1–4), retries, speed limit, notifications, chmod, rescan, open
browser, extract-size estimate, default destinations, user agent. The port must not be one of the reserved
ports below. A new port takes effect after a restart.

**Files** in `/data/cloudfetch/`: `config.json`, `queue.json`, `cloudfetch.log` and `downloads/`, the default
folder for plain files.

**HTTP API** (the same one the UI uses). All calls take and return JSON. Add `X-PIN: ...` if a PIN is set.

```
GET  /api/status                       version, kstuff, ShadowMountPlus, free space
GET  /api/jobs                         queue
POST /api/jobs        {"links":"...", "dest":"auto", ...}
POST /api/list        {"url":"https://.../list.json", "dest":"auto"}
POST /api/jobs/<id>/{pause|resume|retry|cancel|remove}
POST /api/jobs/clear                   remove finished jobs
GET  /api/destinations
GET/POST /api/settings
GET  /api/log
POST /api/smp/rescan
POST /api/shutdown
```

---

## Ports

CloudFetch uses **9595** by default. The ports below, found in each project's sources, are refused in
Settings and on the command line:

| Port | Used by |
|---|---|
| 9020 | OnionHEN private loader / exploit elfldr |
| 9021 | elfldr |
| 9048, 9088 | OnionHEN control, logger |
| 1337 | OnionHEN FTP plugin, etaHEN FTP |
| 12800 | DPI v2 web UI (OnionHEN toolbox) |
| 9028, 9081, 9090, 8000 | etaHEN command, klog, Direct PKG Installer, Discord RPC |
| 9115, 9120, 9180, 9181, 8084 | ps5upload installer, helper, Minion; Payload Manager |
| 10101 | ShadowMountPlus API |
| 21, 2121, 2159, 2323, 3232, 8080 | FTP, ftpsrv, gdbsrv, shsrv, klogsrv, websrv |
| 9295–9304 | Remote Play |

The ShadowMountPlus port is read from `/data/shadowmount/config.ini` (`[api] port=`). If it is not set there,
CloudFetch uses its own setting, which defaults to 10101.

---

## Notes for firmware 9.00, and what changed from the original request

- **kstuff is not part of current OnionHEN.** Load kstuff (or kstuff-lite) yourself before CloudFetch if you
  want to install fake packages. Both kstuff and ShadowMountPlus support 9.00.
- **"kstuff paused" and "kstuff not loaded" cannot be told apart** by reading alone. CloudFetch probes kstuff
  the same way ShadowMountPlus does (and reads the kstuff-toggle flag on 9.xx).
  - If kstuff is not answering and ShadowMountPlus reports `game_active`, the message says to close the game.
  - Otherwise it says to load kstuff.
  - Either way the package is left on disk.
- **Install from URL** sets the process authid to the SYSTEM value that ps5upload uses for HTTP installs. That
  change applies only to CloudFetch's own process.
- **Not possible with libarchive**, so you get a clear error instead:
  - 7z with AES encryption (`-p`). Zip AES and ZipCrypto work.
  - Encrypted RAR.

  Re-pack those as password-protected zip, or unencrypted 7z.
- **Not supported**: Google Drive folders and MEGA folders. Share the files one by one, or zip the folder.
  Dropbox and WebDAV folders do work.
- **bzip2** archives (`.tar.bz2`, bzip2-compressed zip entries) are not supported in the PS5 build. Its source
  host was unreachable from the build machine. Add it to `scripts/build-deps-ps5.sh` if you need it.
- **Spanned zips** (`.z01` + `.zip`) are read in streaming mode. That works for normal archives but cannot
  show the exact uncompressed size in advance, so the space check uses the estimate.

---

## Limitations and untested parts

The Linux build passes all 51 end-to-end tests. They cover the download engine, resume, each cloud handler
(mocked), all archive formats, lists, the kstuff and install paths (faked), the proxy, the PIN, ports, single
instance and shutdown. The PS5 build compiles and links with the SDK.

These have **not been run on a console yet**. Check them with CHECKLIST.md:
- Notifications and the browser launch.
- The kstuff probe on 9.00.
- `sceAppInstUtilInstallByPackage` from a local file and from the loopback URL.
- elfldr sending.
- Real TLS to Google, Dropbox, Microsoft and MEGA.

If something on the console does not match, the log in the UI's **Log** tab and `/data/cloudfetch/cloudfetch.log`
show what happened.

---

## Licence

CloudFetch is MIT-licensed. It bundles or statically links:
- cJSON (MIT)
- curl (curl licence)
- mbedTLS (Apache-2.0)
- libarchive (BSD-2)
- xz/liblzma (0BSD)
- zstd (BSD)
- zlib (zlib)

The CA bundle is Mozilla's (MPL-2.0), taken from certifi.
