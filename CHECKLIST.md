# CloudFetch console checklist

Work through one stage at a time on the PS5 (9.00). Each stage builds on the ones before it.

Before each stage:
1. Rebuild with `make` and send the ELF: `nc -q 1 <ps5-ip> 9021 < cloudfetch.elf`.
2. Keep the **Log** tab open, or keep a copy of `/data/cloudfetch/cloudfetch.log` over FTP.

If a check fails, note the log lines around it.

Setup: load your exploit, then kstuff, then ShadowMountPlus as usual.

---

## Stage a: web server, UI, plain HTTP

- [ ] A notification appears: "CloudFetch 0.8.0 / Open http://<ip>:9595".
- [ ] `http://<ip>:9595` opens from a phone or PC, and the Queue, Settings and Log tabs work.
- [ ] The PS5 browser opens the UI.
  - Set *Open browser on start* in Settings, then send the ELF again.
  - Buttons can be reached and pressed with the controller.
- [ ] A plain `http://` file from a PC on the LAN downloads to `/data/cloudfetch/downloads`. Progress, speed
      and time left update.
- [ ] A "done" notification arrives when it finishes.
- [ ] Sending the ELF again replaces the running copy. Only one `cloudfetch.elf` process exists, which you can
      see in a process list from Payload Manager or klog.
- [ ] Choosing a reserved port, such as 9090, in Settings is refused with the owner's name. A free port, such as
      9596, works after a restart.
- [ ] Set a PIN: the UI asks for it, and `curl http://<ip>:9595/api/jobs` returns 401. Clear the PIN.
- [ ] **Shut down** stops the payload, and port 9595 is closed afterwards.

## Stage b: resume, queue, saved state

- [ ] Start a large download (over 1 GB), then **Pause**, then **Resume**. It continues from the same
      percentage and does not start again from 0.
- [ ] Pull the network cable or turn off Wi-Fi mid-download. It retries, then continues when the network is
      back.
- [ ] Close the browser tab and wait. The download keeps going, and reopening the page shows it further along.
- [ ] **Shut down** mid-download and send the ELF again. The job resumes by itself, and the `.part` file is
      kept.
- [ ] Hard restart: send a different payload that kills it, or reboot the console. The queue reloads, and the
      job continues from roughly where it was. Up to 3 seconds of progress may be repeated.
- [ ] **Cancel** removes the `.part` file. **Remove** takes the job off the list.
- [ ] Queue a file bigger than the free space on the chosen drive. It is refused before downloading, with both
      sizes shown.
- [ ] Set parallel downloads to 2 and queue 3 jobs. Two run and one waits.

## Stage c: HTTPS and cloud handlers

- [ ] A direct `https://` link works (for example a GitHub release asset), with no certificate error.
- [ ] Google Drive, small file (under 100 MB, no confirm page).
- [ ] Google Drive, large file (over 100 MB). The "can't scan for viruses" page is handled automatically.
- [ ] Google Drive, private file. You get a clear "not shared publicly" error.
- [ ] Dropbox `?dl=0` link.
- [ ] OneDrive `1drv.ms` link. This is best-effort; if it fails, note the error text.
- [ ] Nextcloud or WebDAV: a public share `/s/TOKEN`, and a folder with `user:pass@` that contains a game
      folder.
- [ ] S3 or R2 presigned URL.
- [ ] MEGA `mega.nz/file/...#key` link: the name is decrypted, the file is byte-identical to the original
      (compare a checksum), and pause and resume work.
- [ ] **Load list** with a JSON file hosted on a LAN web server or a gist, using several items with
      different destinations.

## Stage d: extraction

- [ ] Normal zip containing `PPSAxxxxx/`. It ends up as `/data/homebrew/PPSAxxxxx/` (not nested), with
      `sce_sys/param.json` found.
- [ ] Zip over 4 GB (zip64). The space check shows the real uncompressed size.
- [ ] Large solid 7z (several GB). Memory stays stable, which you can watch in the log or via klog, and the
      game boots afterwards.
- [ ] Split sets pasted together:
  - `.7z.001`, `.002`, … shows as **one** job.
  - `.zip.001`, `.002`, …
  - `.z01` + `.zip`
  - `.part1.rar`
- [ ] Zip with a password: the wrong password gives a clear error, and the right one works.
- [ ] *Delete archive after extracting* removes all the parts.
- [ ] A 7z or zip whose game sits inside extra folders (for example `Game Name/PPSAxxxxx/`), extracted to
      `/data/homebrew`: the note says "Moved game folder … up", and the game appears on the home screen.
- [ ] An archive that contains a `.pkg` in a subfolder: the note says "Installing … from the extracted files".
- [ ] Internal storage: extracted files are mode 777. Check with FTP.
- [ ] An encrypted 7z gives the "re-pack as zip" message.

## Stage e: pkg install and ShadowMountPlus

- [ ] The status chips show "ShadowMount+: <version>" and "kstuff: active".
- [ ] A game folder extracted to `/data/homebrew` makes ShadowMountPlus pick it up right away. The job note says
      "ShadowMountPlus rescan queued", and the game appears on the home screen.
- [ ] `.ffpkg` or `.exfat` image with destination **Auto** goes to a USB `homebrew/` folder and mounts. The same
      image to `/data/homebrew` shows the internal-storage warning.
- [ ] Official `.pkg` (for example a homebrew app) installs, and the "install started" / "done" notification arrives.
- [ ] Fake `.pkg` with kstuff active installs.
- [ ] Fake `.pkg` while a game is running, which makes ShadowMountPlus pause kstuff. The job fails with
      **"Not installed: kstuff is paused because a game is running"**. It is **not** reported as installed, and the
      `.pkg` stays on disk. Close the game and press **Retry**: it installs.
- [ ] Fake `.pkg` without kstuff loaded gives the "load kstuff" message.
- [ ] *Install from URL* with a `.pkg` link. The installer shows progress, and nothing is saved in
      `/data/cloudfetch/downloads`.
- [ ] `.elf` with "save to payloads" lands in `/data/OnionHEN/payloads/`.
- [ ] `.elf` with "send to elfldr" runs (try a harmless payload that shows a notification).
- [ ] Afterwards, kstuff, ShadowMountPlus and ps5upload behave exactly as before CloudFetch ran. CloudFetch
      never toggles kstuff or writes their config files.

## Auto-start

- [ ] Copy `cloudfetch.elf` and an empty `cloudfetch.elf.auto_start` to `/data/OnionHEN/payloads/` and reboot.
      CloudFetch starts after OnionHEN, and any unfinished queue resumes.

## Home-screen app

- [ ] Copy `PPSA99595` to `/data/homebrew/`. The CloudFetch tile appears on the home screen within about 15 seconds.
- [ ] With CloudFetch **not** running, open the tile. It says "Starting CloudFetch...", then opens the browser on
      the CloudFetch page.
- [ ] With CloudFetch already running, open the tile. It does not restart the payload, so running downloads
      keep their progress, and it opens the browser.
- [ ] Close the app. Downloads keep going.
- [ ] Before running the exploit chain, open the tile. It says "No ELF loader on port 9021".

## Parallel downloads, phone, updates

- [ ] A large file (over 1 GB) from a direct link downloads faster with *Connections per download* set to 4
      than set to 1. Compare the speeds shown.
- [ ] Pause a 4-connection download and resume it. It continues from the same percentage.
- [ ] Open `http://<ps5-ip>:9595/send` on your phone and send a link. It appears in the queue, and the PS5
      shows "1 download added from your phone or PC".
- [ ] Android: set up the HTTP Shortcuts share entry (see README). **Share → Send to PS5** from Chrome adds the link.
- [ ] Settings → Updates shows "This is CloudFetch 0.8.0", and **Check for updates** reports up to date.
- [ ] When a newer release exists: **Update now**. The page reconnects to the new version, the queue is still
      there, and the home-screen app has the new ELF.
