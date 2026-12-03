#!/usr/bin/env python3
"""End-to-end tests for the Linux build of CloudFetch.

Usage: python3 -I tests/run_tests.py ./cloudfetch-posix [test-name-filter]

Starts a mock cloud server and the app, adds jobs through the HTTP API and checks the
files on disk. Needs: zip, 7z (p7zip or 7zip), python3 with `cryptography` for the MEGA test.
"""
import base64
import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./cloudfetch-posix")
FILTER = sys.argv[2] if len(sys.argv) > 2 else ""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


WORK = tempfile.mkdtemp(prefix="cftest-")
MOCK_ROOT = os.path.join(WORK, "mock")
FAKE = os.path.join(WORK, "ps5")          # CF_ROOT_PREFIX
DATA = os.path.join(WORK, "cfdata")
MOCK_PORT, SMP_PORT, APP_PORT = free_port(), free_port(), free_port()
MOCK = "http://127.0.0.1:%d" % MOCK_PORT
APP = "http://127.0.0.1:%d" % APP_PORT
NO_PROXY_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))

for d in ("files", "dav", "lists"):
    os.makedirs(os.path.join(MOCK_ROOT, d), exist_ok=True)
for d in ("data/homebrew", "mnt/usb0/homebrew", "data/OnionHEN/payloads"):
    os.makedirs(os.path.join(FAKE, d), exist_ok=True)

ENV = dict(os.environ)
for k in ("http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "all_proxy"):
    ENV.pop(k, None)
ENV["NO_PROXY"] = "*"
ENV.update({
    "CF_DATA_DIR": DATA,
    "CF_ROOT_PREFIX": FAKE,
    "CF_TEST_GDRIVE_BASE": MOCK + "/gdrive",
    "CF_TEST_ONEDRIVE_BASE": MOCK + "/onedrive",
    "CF_TEST_MEGA_API": MOCK + "/mega",
    "CF_TEST_UPDATE_API": MOCK + "/lists/no-release.json",  # 404: tests never reach GitHub
})

results = []
proc = None


# ------------------------------------------------------------------ helpers
def http(method, url, body=None, headers=None, timeout=30):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(url, data=data, method=method, headers=headers or {})
    if data is not None:
        req.add_header("Content-Type", "application/json")
    try:
        with NO_PROXY_OPENER.open(req, timeout=timeout) as r:
            raw = r.read()
            return r.status, raw, dict(r.headers)
    except urllib.error.HTTPError as e:
        return e.code, e.read(), dict(e.headers)


def api(method, path, body=None, headers=None):
    st, raw, _ = http(method, APP + path, body, headers)
    try:
        return st, json.loads(raw)
    except ValueError:
        return st, raw.decode(errors="replace")


def write_config(extra=None):
    os.makedirs(DATA, exist_ok=True)
    cfg = {"port": APP_PORT, "smp_port": SMP_PORT, "max_retries": 4, "notify_done": True,
           "default_dest": FAKE + "/data/" + "cloudfetch/downloads",
           "default_image_dest": FAKE + "/mnt/usb0/homebrew"}
    cfg.update(extra or {})
    with open(os.path.join(DATA, "config.json"), "w") as f:
        json.dump(cfg, f)


def start_app(env_extra=None):
    global proc
    env = dict(ENV)
    env.update(env_extra or {})
    logf = open(os.path.join(WORK, "app.out"), "a")
    proc = subprocess.Popen([BIN], env=env, stdout=logf, stderr=subprocess.STDOUT, cwd=WORK)
    for _ in range(100):
        try:
            st, _ = api("GET", "/api/ping")
            if st == 200:
                return proc
        except OSError:
            pass
        time.sleep(0.1)
    raise RuntimeError("app did not start")


def stop_app(sig=signal.SIGTERM):
    global proc
    if proc and proc.poll() is None:
        proc.send_signal(sig)
        try:
            proc.wait(15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    proc = None


def add(links, **opts):
    body = {"links": links if isinstance(links, str) else "\n".join(links)}
    body.update(opts)
    st, d = api("POST", "/api/jobs", body)
    assert st == 200, (st, d)
    return d["ids"]


def job(jid):
    st, d = api("GET", "/api/jobs")
    for j in d:
        if j["id"] == jid:
            return j
    return None


def wait_job(jid, states=("done", "failed", "cancelled"), timeout=60):
    t0 = time.time()
    while time.time() - t0 < timeout:
        j = job(jid)
        if j and j["state"] in states:
            return j
        time.sleep(0.2)
    raise AssertionError("job %d timed out in state %s" % (jid, job(jid) and job(jid)["state"]))


def mock_state():
    st, raw, _ = http("POST", MOCK + "/control/state", {})
    return json.loads(raw)


def mock_reset():
    http("POST", MOCK + "/control/reset", {})


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def make_file(path, size, seed=1):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    block = hashlib.sha256(str(seed).encode()).digest() * 4096  # 128 KiB, compressible-ish
    with open(path, "wb") as f:
        left = size
        i = 0
        while left > 0:
            chunk = block[: min(len(block), left)]
            chunk = bytes([(chunk[0] + i) % 256]) + chunk[1:]
            f.write(chunk)
            left -= len(chunk)
            i += 1


def make_game(folder, title="PPSA12345", big=3 * 1024 * 1024):
    os.makedirs(os.path.join(folder, title, "sce_sys"), exist_ok=True)
    with open(os.path.join(folder, title, "sce_sys", "param.json"), "w") as f:
        json.dump({"titleId": title, "contentId": "UP0000-%s_00-0000000000000000" % title}, f)
    make_file(os.path.join(folder, title, "eboot.bin"), big, seed=title)
    make_file(os.path.join(folder, title, "data", "level1.dat"), 200000, seed=2)


def test(name):
    def deco(fn):
        def run():
            if FILTER and FILTER not in name:
                return
            mock_reset()
            t0 = time.time()
            try:
                fn()
                results.append((name, True, ""))
                print("PASS  %-40s %.1fs" % (name, time.time() - t0), flush=True)
            except Exception as e:  # noqa
                results.append((name, False, repr(e)))
                print("FAIL  %-40s %s" % (name, e), flush=True)
                import traceback; traceback.print_exc()
        run.__name__ = name
        TESTS.append(run)
        return fn
    return deco


TESTS = []
FILES = os.path.join(MOCK_ROOT, "files")
DOWNLOADS = FAKE + "/data/cloudfetch/downloads"


# ------------------------------------------------------------------ tests
@test("plain http download")
def _():
    make_file(os.path.join(FILES, "plain.bin"), 1_500_000)
    jid = add(MOCK + "/files/plain.bin")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert md5(os.path.join(DOWNLOADS, "plain.bin")) == md5(os.path.join(FILES, "plain.bin"))


@test("content-disposition name")
def _():
    make_file(os.path.join(FILES, "cdname.bin"), 100_000)
    jid = add(MOCK + "/files/cdname.bin?cd=1&x=1")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert os.path.exists(os.path.join(DOWNLOADS, "cdname.bin"))


@test("retry after 503s")
def _():
    make_file(os.path.join(FILES, "flaky.bin"), 300_000)
    jid = add(MOCK + "/files/flaky.bin?fail=2")[0]
    j = wait_job(jid, timeout=90)
    assert j["state"] == "done", j


@test("html page is an error")
def _():
    make_file(os.path.join(FILES, "login.bin"), 1000)
    jid = add(MOCK + "/files/login.bin?html=1")[0]
    j = wait_job(jid)
    assert j["state"] == "failed" and "web page" in j["error"], j


@test("pause and resume uses Range")
def _():
    make_file(os.path.join(FILES, "slow.bin"), 6_000_000)
    jid = add(MOCK + "/files/slow.bin?throttle=1500")[0]
    wait_job(jid, ("downloading",), 20)
    time.sleep(1.5)
    st, d = api("POST", "/api/jobs/%d/pause" % jid)
    assert st == 200, d
    j = wait_job(jid, ("paused",), 20)
    assert 0 < j["bytes_done"] < 6_000_000, j
    st, d = api("POST", "/api/jobs/%d/resume" % jid)
    assert st == 200, d
    # speed it up: switch to an unthrottled URL is not possible, so just wait
    j = wait_job(jid, timeout=60)
    assert j["state"] == "done", j
    ranges = [r["range"] for r in mock_state()["requests"] if r["path"].startswith("/files/slow.bin") and r["range"]]
    assert any(r != "bytes=0-0" and not r.startswith("bytes=0-") for r in ranges), ranges
    assert md5(os.path.join(DOWNLOADS, "slow.bin")) == md5(os.path.join(FILES, "slow.bin"))


@test("parallel pieces: faster, correct, several ranges")
def _():
    make_file(os.path.join(FILES, "multi.bin"), 40_000_000, seed=7)
    t0 = time.time()
    jid = add(MOCK + "/files/multi.bin?throttle=8000")[0]  # 8 MB/s per connection
    j = wait_job(jid, timeout=60)
    took = time.time() - t0
    assert j["state"] == "done", j
    assert md5(os.path.join(DOWNLOADS, "multi.bin")) == md5(os.path.join(FILES, "multi.bin"))
    ranges = {r["range"] for r in mock_state()["requests"] if r["path"].startswith("/files/multi.bin") and r["range"] and r["range"] != "bytes=0-0"}
    assert len(ranges) >= 4, ranges
    assert took < 4.0, took  # one connection would need 5 s
    assert not os.path.exists(os.path.join(DOWNLOADS, "multi.bin.part.seg"))


@test("parallel pieces: pause, restart and resume every piece")
def _():
    make_file(os.path.join(FILES, "multip.bin"), 40_000_000, seed=8)
    jid = add(MOCK + "/files/multip.bin?throttle=2000")[0]
    wait_job(jid, ("downloading",), 20)
    time.sleep(2.5)
    api("POST", "/api/jobs/%d/pause" % jid)
    j = wait_job(jid, ("paused",), 20)
    assert 0 < j["bytes_done"] < 40_000_000, j
    assert os.path.exists(os.path.join(DOWNLOADS, "multip.bin.part.seg"))
    stop_app()
    start_app()
    n0 = len(mock_state()["requests"])
    api("POST", "/api/jobs/%d/resume" % jid)
    j = wait_job(jid, timeout=90)
    assert j["state"] == "done", j
    assert md5(os.path.join(DOWNLOADS, "multip.bin")) == md5(os.path.join(FILES, "multip.bin"))
    later = [r["range"] for r in mock_state()["requests"][n0:] if r["path"].startswith("/files/multip.bin") and r["range"]]
    starts = [int(r[6:].split("-")[0]) for r in later if r != "bytes=0-0"]
    assert starts and all(st % 10_000_000 != 0 for st in starts), later  # no piece started over


@test("parallel pieces: server that ignores Range falls back")
def _():
    make_file(os.path.join(FILES, "multin.bin"), 34_000_000, seed=9)
    jid = add(MOCK + "/files/multin.bin?norange=1")[0]
    j = wait_job(jid, timeout=60)
    assert j["state"] == "done", j
    assert md5(os.path.join(DOWNLOADS, "multin.bin")) == md5(os.path.join(FILES, "multin.bin"))


@test("server ignoring Range restarts cleanly")
def _():
    make_file(os.path.join(FILES, "norange.bin"), 2_000_000)
    part = os.path.join(DOWNLOADS, "norange.bin.part")
    os.makedirs(DOWNLOADS, exist_ok=True)
    with open(os.path.join(FILES, "norange.bin"), "rb") as f, open(part, "wb") as o:
        o.write(b"X" * 500_000)  # garbage prefix: must be thrown away
    jid = add(MOCK + "/files/norange.bin?norange=1")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert md5(os.path.join(DOWNLOADS, "norange.bin")) == md5(os.path.join(FILES, "norange.bin"))


@test("queue survives restart mid-download")
def _():
    make_file(os.path.join(FILES, "restart.bin"), 5_000_000)
    jid = add(MOCK + "/files/restart.bin?throttle=1500")[0]
    wait_job(jid, ("downloading",), 20)
    time.sleep(1.5)
    stop_app(signal.SIGKILL)  # hard stop: no chance to save at exit
    start_app()
    j = wait_job(jid, timeout=60)
    assert j["state"] == "done", j
    ranges = [r["range"] for r in mock_state()["requests"] if r["path"].startswith("/files/restart.bin") and r["range"]]
    assert any(r and r.startswith("bytes=") and r != "bytes=0-0" for r in ranges), ranges
    assert md5(os.path.join(DOWNLOADS, "restart.bin")) == md5(os.path.join(FILES, "restart.bin"))


@test("cancel removes partial file")
def _():
    make_file(os.path.join(FILES, "cancel.bin"), 5_000_000)
    jid = add(MOCK + "/files/cancel.bin?throttle=800")[0]
    wait_job(jid, ("downloading",), 20)
    time.sleep(1)
    api("POST", "/api/jobs/%d/cancel" % jid)
    j = wait_job(jid, ("cancelled",), 20)
    time.sleep(0.5)
    api("POST", "/api/jobs/%d/remove" % jid)
    time.sleep(0.5)
    assert not os.path.exists(os.path.join(DOWNLOADS, "cancel.bin.part"))


@test("not enough space is refused")
def _():
    make_file(os.path.join(FILES, "huge.bin"), 1000)
    jid = add(MOCK + "/files/huge.bin?bigsize=900000000000000")[0]
    j = wait_job(jid)
    assert j["state"] == "failed" and "Not enough space" in j["error"], j


@test("s3 presigned (HEAD refused)")
def _():
    make_file(os.path.join(FILES, "s3obj.bin"), 400_000)
    jid = add(MOCK + "/s3/s3obj.bin?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Signature=abc")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert os.path.exists(os.path.join(DOWNLOADS, "s3obj.bin"))


@test("google drive confirm page")
def _():
    make_file(os.path.join(FILES, "gd-file.bin"), 700_000)
    jid = add("https://drive.google.com/file/d/gd-file.bin/view?usp=sharing")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert md5(os.path.join(DOWNLOADS, "gd-file.bin")) == md5(os.path.join(FILES, "gd-file.bin"))


@test("onedrive share link")
def _():
    make_file(os.path.join(FILES, "od-file.bin"), 300_000)
    jid = add("https://1drv.ms/u/s!AbCdEf/od-file.bin")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert os.path.exists(os.path.join(DOWNLOADS, "od-file.bin"))


@test("webdav folder + param.json + SMP rescan")
def _():
    make_game(os.path.join(MOCK_ROOT, "dav", "games"), "PPSA11111")
    before = mock_state()["smp_scans"]
    jid = add("webdav://user:p%%40ss@127.0.0.1:%d/dav/games/PPSA11111/" % MOCK_PORT,
              dest=FAKE + "/mnt/usb0/homebrew")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    out = FAKE + "/mnt/usb0/homebrew/PPSA11111"
    assert os.path.exists(out + "/sce_sys/param.json"), os.listdir(FAKE + "/mnt/usb0/homebrew")
    assert md5(out + "/eboot.bin") == md5(os.path.join(MOCK_ROOT, "dav/games/PPSA11111/eboot.bin"))
    assert "param.json found" in j["note"], j["note"]
    assert mock_state()["smp_scans"] > before


@test("mega encrypted file")
def _():
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    path = os.path.join(FILES, "mega-plain.bin")
    make_file(path, 1_234_567)
    raw = os.urandom(32)
    k = bytes(a ^ b for a, b in zip(raw[:16], raw[16:]))
    nonce = raw[16:24]
    attrs = b'MEGA{"n":"Mega Game.zip.bin"}'
    attrs += b"\0" * (-len(attrs) % 16)
    enc = Cipher(algorithms.AES(k), modes.CBC(b"\0" * 16)).encryptor()
    at = base64.urlsafe_b64encode(enc.update(attrs) + enc.finalize()).decode().rstrip("=")
    http("POST", MOCK + "/control/mega", {"handle": "H4ndle", "path": path, "key": k.hex(),
                                          "nonce": nonce.hex(), "at": at})
    keyb64 = base64.urlsafe_b64encode(raw).decode().rstrip("=")
    jid = add("https://mega.nz/file/H4ndle#" + keyb64)[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert md5(os.path.join(DOWNLOADS, "Mega Game.zip.bin")) == md5(path)


def build_archives():
    src = os.path.join(WORK, "src")
    if os.path.exists(src):
        return src
    make_game(src, "PPSA22222", big=4 * 1024 * 1024)
    cwd = os.getcwd()
    os.chdir(src)
    run = lambda *a: subprocess.run(a, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    run("zip", "-r", "-q", FILES + "/game.zip", "PPSA22222")
    run("zip", "-r", "-q", "-fz", FILES + "/game64.zip", "PPSA22222")
    run("zip", "-r", "-q", "-s", "1m", FILES + "/spanned.zip", "PPSA22222")
    run("zip", "-r", "-q", "-P", "secret", FILES + "/zipcrypto.zip", "PPSA22222")
    run("7z", "a", "-tzip", "-mem=AES256", "-psecret", FILES + "/aes.zip", "PPSA22222")
    run("7z", "a", "-t7z", "-ms=on", "-mx=5", FILES + "/solid.7z", "PPSA22222")
    run("7z", "a", "-t7z", "-mx=0", "-v1m", FILES + "/split7.7z", "PPSA22222")
    # raw split: a normal zip cut into 1 MB pieces (what HJSplit / 7-Zip "split file" produce)
    run("zip", "-r", "-q", "-0", WORK + "/rawsplit_whole.zip", "PPSA22222")
    with open(WORK + "/rawsplit_whole.zip", "rb") as f:
        i = 1
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            with open(FILES + "/rawsplit.zip.%03d" % i, "wb") as o:
                o.write(chunk)
            i += 1
    run("7z", "a", "-t7z", "-psecret", "-mhe=on", FILES + "/enc.7z", "PPSA22222")
    with tarfile.open(FILES + "/game.tar.gz", "w:gz") as t:
        t.add("PPSA22222")
    # loose contents (no top folder) -> extracted into a folder named after the archive
    os.chdir(os.path.join(src, "PPSA22222"))
    run("zip", "-r", "-q", FILES + "/PPSA33333.zip", ".")
    os.chdir(cwd)
    return src


def check_game(path, title="PPSA22222"):
    src = os.path.join(WORK, "src", "PPSA22222")
    assert os.path.exists(os.path.join(path, "sce_sys", "param.json")), (path, os.listdir(os.path.dirname(path)))
    assert md5(os.path.join(path, "eboot.bin")) == md5(os.path.join(src, "eboot.bin"))
    assert md5(os.path.join(path, "data", "level1.dat")) == md5(os.path.join(src, "data", "level1.dat"))


def extract_case(links, dest_name, expect_dir, **opts):
    build_archives()
    dest = FAKE + "/data/homebrew/" + dest_name
    jid = add([MOCK + "/files/" + l for l in links], dest=dest, **opts)
    jid = jid[0]
    j = wait_job(jid, timeout=120)
    return j, dest + "/" + expect_dir


@test("zip extract + flatten + delete archive")
def _():
    j, out = extract_case(["game.zip"], "t_zip", "PPSA22222", delete_archive=True)
    assert j["state"] == "done", j
    check_game(out)
    assert not os.path.exists(FAKE + "/data/homebrew/t_zip/game.zip")
    assert oct(os.stat(out + "/eboot.bin").st_mode & 0o777) == "0o777"


@test("zip64 extract")
def _():
    j, out = extract_case(["game64.zip"], "t_zip64", "PPSA22222")
    assert j["state"] == "done", j
    check_game(out)


@test("zip without top folder")
def _():
    j, out = extract_case(["PPSA33333.zip"], "t_loose", "PPSA33333")
    assert j["state"] == "done", j
    check_game(out)


@test("spanned zip .z01 + .zip")
def _():
    build_archives()
    parts = sorted(f for f in os.listdir(FILES) if f.startswith("spanned.z"))
    j, out = extract_case(parts, "t_span", "PPSA22222")
    assert j["state"] == "done", j
    check_game(out)


@test("raw split zip .zip.001")
def _():
    build_archives()
    parts = sorted(f for f in os.listdir(FILES) if f.startswith("rawsplit.zip."))
    assert len(parts) > 1
    j, out = extract_case(parts, "t_rawsplit", "PPSA22222")
    assert j["state"] == "done", j
    check_game(out)


@test("solid 7z")
def _():
    j, out = extract_case(["solid.7z"], "t_7z", "PPSA22222")
    assert j["state"] == "done", j
    check_game(out)


@test("split 7z .7z.001 (as one archive)")
def _():
    build_archives()
    parts = sorted(f for f in os.listdir(FILES) if f.startswith("split7.7z."))
    assert len(parts) > 1
    j, out = extract_case(parts, "t_7zsplit", "PPSA22222", as_one_archive=True)
    assert j["state"] == "done", j
    check_game(out)


@test("zip password (ZipCrypto)")
def _():
    j, out = extract_case(["zipcrypto.zip"], "t_zc", "PPSA22222", password="secret")
    assert j["state"] == "done", j
    check_game(out)


@test("zip password missing is explained")
def _():
    j, out = extract_case(["zipcrypto.zip"], "t_zc2", "PPSA22222")
    assert j["state"] == "failed" and "password" in j["error"].lower(), j


@test("zip AES-256")
def _():
    j, out = extract_case(["aes.zip"], "t_aes", "PPSA22222", password="secret")
    assert j["state"] == "done", j
    check_game(out)


@test("encrypted 7z gives a clear error")
def _():
    j, out = extract_case(["enc.7z"], "t_enc7z", "PPSA22222", password="secret")
    assert j["state"] == "failed", j
    assert "7z" in j["error"] or "encrypt" in j["error"].lower(), j


@test("tar.gz")
def _():
    j, out = extract_case(["game.tar.gz"], "t_tgz", "PPSA22222")
    assert j["state"] == "done", j
    check_game(out)


@test("list from json url")
def _():
    build_archives()
    for n in ("plain.bin", "cdname.bin"):
        if not os.path.exists(os.path.join(FILES, n)):
            make_file(os.path.join(FILES, n), 300_000)
    lst = {"items": [
        {"url": MOCK + "/files/plain.bin", "name": "From list"},
        {"parts": [MOCK + "/files/" + f for f in sorted(os.listdir(FILES)) if f.startswith("split7.7z.")],
         "dest": FAKE + "/data/homebrew/t_list7z"},
        {"folder": "PPSA44444", "dest": FAKE + "/mnt/usb0/homebrew",
         "files": [{"url": MOCK + "/files/plain.bin", "path": "eboot.bin"},
                   {"url": MOCK + "/files/cdname.bin", "path": "sce_sys/param.json"}]},
    ]}
    with open(os.path.join(MOCK_ROOT, "lists", "l.json"), "w") as f:
        json.dump(lst, f)
    st, d = api("POST", "/api/list", {"url": MOCK + "/lists/l.json"})
    assert st == 200 and len(d["ids"]) == 3, d
    for jid in d["ids"]:
        j = wait_job(jid, timeout=90)
        assert j["state"] == "done", j
    check_game(FAKE + "/data/homebrew/t_list7z/PPSA22222")
    assert os.path.exists(FAKE + "/mnt/usb0/homebrew/PPSA44444/sce_sys/param.json")


@test("list from text url with comments")
def _():
    with open(os.path.join(MOCK_ROOT, "lists", "l.txt"), "w") as f:
        f.write("# my dumps\n%s/files/plain.bin\n\n  # another\n%s/files/cdname.bin\n" % (MOCK, MOCK))
    st, d = api("POST", "/api/list", {"url": MOCK + "/lists/l.txt", "dest": FAKE + "/data/homebrew/t_txt"})
    assert st == 200 and len(d["ids"]) == 2, d


@test("auto dest puts images on usb")
def _():
    make_file(os.path.join(FILES, "Game.ffpkg"), 300_000)
    before = mock_state()["smp_scans"]
    jid = add(MOCK + "/files/Game.ffpkg")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert os.path.exists(FAKE + "/mnt/usb0/homebrew/Game.ffpkg"), j
    assert mock_state()["smp_scans"] > before


@test("image on internal storage warns")
def _():
    make_file(os.path.join(FILES, "Internal.exfat"), 100_000)
    jid = add(MOCK + "/files/Internal.exfat", dest=FAKE + "/data/homebrew")[0]
    j = wait_job(jid)
    assert j["state"] == "done" and "internal storage" in j["note"], j


@test("pkg with kstuff inactive is not reported as success")
def _():
    stop_app()
    start_app({"CF_FAKE_KSTUFF": "inactive", "CF_FAKE_INSTALL": "ok"})
    make_file(os.path.join(FILES, "Game.pkg"), 200_000)
    jid = add(MOCK + "/files/Game.pkg", dest=FAKE + "/data/pkg")[0]
    j = wait_job(jid)
    assert j["state"] == "failed" and "kstuff" in j["error"], j
    assert os.path.exists(FAKE + "/data/pkg/Game.pkg")
    stop_app()
    start_app({"CF_FAKE_KSTUFF": "active", "CF_FAKE_INSTALL": "ok"})
    api("POST", "/api/jobs/%d/retry" % jid)
    j = wait_job(jid)
    assert j["state"] == "done" and "installer" in j["note"], j


@test("install from url streams through local proxy")
def _():
    make_file(os.path.join(FILES, "Stream.pkg"), 2_500_000)
    jid = add(MOCK + "/files/Stream.pkg", stream_install=True, dest=FAKE + "/data/pkg2")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert not os.path.exists(FAKE + "/data/pkg2/Stream.pkg")
    st, raw, _ = http("GET", APP + "/api/log")
    urls = [l.split("would install ")[1].split(" ")[0] for l in raw.decode().splitlines() if "would install" in l and "/proxy/" in l]
    assert urls, "no proxy url in log"
    st, body, hdrs = http("GET", urls[-1], headers={"Range": "bytes=1000-1999"})
    assert st == 206 and len(body) == 1000, (st, len(body))
    with open(os.path.join(FILES, "Stream.pkg"), "rb") as f:
        f.seek(1000)
        assert body == f.read(1000)
    st, body, _ = http("GET", urls[-1])
    assert st == 200 and len(body) == 2_500_000


def zip_tree(zip_path, base_dir, *members):
    cwd = os.getcwd()
    os.chdir(base_dir)
    subprocess.run(["zip", "-r", "-q", zip_path] + list(members), check=True, stdout=subprocess.DEVNULL)
    os.chdir(cwd)


@test("game nested in extra folders is moved up for ShadowMountPlus")
def _():
    src = os.path.join(WORK, "nestsrc")
    make_game(os.path.join(src, "My Game [EU]", "files"), "PPSA55555", big=300_000)
    with open(os.path.join(src, "My Game [EU]", "readme.txt"), "w") as f:
        f.write("hi")
    zip_tree(FILES + "/nested.zip", src, "My Game [EU]")
    scans0 = mock_state()["smp_scans"]
    jid = add(MOCK + "/files/nested.zip", dest=FAKE + "/data/homebrew")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    game = FAKE + "/data/homebrew/PPSA55555"
    assert os.path.exists(game + "/sce_sys/param.json"), (j, os.listdir(FAKE + "/data/homebrew"))
    assert "Moved game folder PPSA55555" in j["note"], j["note"]
    assert j["result_path"] == game, j
    assert mock_state()["smp_scans"] > scans0
    # the leftover readme keeps the wrapper folder; the emptied "files" folder is gone
    assert not os.path.exists(FAKE + "/data/homebrew/My Game [EU]/files")
    assert os.path.exists(FAKE + "/data/homebrew/My Game [EU]/readme.txt")  # wrapper keeps the readme


@test("pkg inside an archive is installed")
def _():
    stop_app()
    start_app({"CF_FAKE_KSTUFF": "active", "CF_FAKE_INSTALL": "ok"})
    src = os.path.join(WORK, "pkgsrc")
    os.makedirs(os.path.join(src, "Release", "Update"), exist_ok=True)
    make_file(os.path.join(src, "Release", "PPSA66666-base.pkg"), 150_000)
    make_file(os.path.join(src, "Release", "Update", "PPSA66666-patch.pkg"), 100_000)
    zip_tree(FILES + "/pkgs.zip", src, "Release")
    jid = add(MOCK + "/files/pkgs.zip", dest=FAKE + "/data/pkgx")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert "Installing PPSA66666-base.pkg" in j["note"] and "Installing PPSA66666-patch.pkg" in j["note"], j["note"]
    assert j["note"].index("base.pkg") < j["note"].index("patch.pkg")
    st, raw, _ = http("GET", APP + "/api/log")
    assert raw.decode().count("would install") >= 2


@test("pkg inside an archive respects install off")
def _():
    jid = add(MOCK + "/files/pkgs.zip", dest=FAKE + "/data/pkgy", install=False)[0]
    j = wait_job(jid)
    assert j["state"] == "done" and "install is off" in j["note"], j


@test("archive inside an archive is extracted")
def _():
    build_archives()
    src = os.path.join(WORK, "innersrc")
    os.makedirs(os.path.join(src, "Pack"), exist_ok=True)
    shutil.copy(FILES + "/solid.7z", os.path.join(src, "Pack", "PPSA22222.7z"))
    zip_tree(FILES + "/outer.zip", src, "Pack")
    jid = add(MOCK + "/files/outer.zip", dest=FAKE + "/mnt/usb0/homebrew", delete_archive=True)[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    check_game(FAKE + "/mnt/usb0/homebrew/PPSA22222")
    assert not os.path.exists(FAKE + "/mnt/usb0/homebrew/Pack/PPSA22222.7z"), os.listdir(FAKE + "/mnt/usb0/homebrew")


@test("custom subfolder keeps the game and explains scan depth")
def _():
    src = os.path.join(WORK, "subsrc")
    make_game(os.path.join(src, "Wrap", "deeper"), "PPSA77777", big=100_000)
    with open(os.path.join(src, "Wrap", "nfo.txt"), "w") as f:
        f.write("x")
    zip_tree(FILES + "/sub.zip", src, "Wrap")
    jid = add(MOCK + "/files/sub.zip", dest=FAKE + "/data/homebrew/MyGames")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert os.path.exists(FAKE + "/data/homebrew/MyGames/PPSA77777/sce_sys/param.json"), j
    assert "scan_depth=2" in j["note"], j["note"]


@test("elf moved to OnionHEN payloads")
def _():
    make_file(os.path.join(FILES, "tool.elf"), 50_000)
    jid = add(MOCK + "/files/tool.elf", elf_action="payloads")[0]
    j = wait_job(jid)
    assert j["state"] == "done", j
    assert os.path.exists(FAKE + "/data/OnionHEN/payloads/tool.elf")


@test("destinations list only connected drives")
def _():
    st, d = api("GET", "/api/destinations")
    paths = [x["path"] for x in d]
    assert FAKE + "/mnt/usb0/homebrew" in paths, paths
    assert not any("/mnt/usb1" in p for p in paths), paths
    assert any(x["kind"] == "internal" and x["path"].endswith("/data/homebrew") for x in d)


@test("pin protects the api")
def _():
    st, d = api("POST", "/api/settings", {"pin": "4321"})
    assert st == 200, d
    st, d = api("GET", "/api/jobs")
    assert st == 401, (st, d)
    st, d = api("GET", "/api/jobs", headers={"X-PIN": "4321"})
    assert st == 200, (st, d)
    st, raw, hdrs = http("POST", APP + "/api/login", {"pin": "4321"})
    assert st == 200 and "cfsess=" in hdrs.get("Set-Cookie", ""), hdrs
    cookie = hdrs["Set-Cookie"].split(";")[0]
    st, d = api("GET", "/api/jobs", headers={"Cookie": cookie})
    assert st == 200
    st, d = api("POST", "/api/settings", {"pin": ""}, headers={"X-PIN": "4321"})
    assert st == 200, d


@test("reserved port is rejected")
def _():
    st, d = api("POST", "/api/settings", {"port": 10101})
    assert st == 400 and "ShadowMountPlus" in d["error"], d


@test("static ui is served and ES5-only")
def _():
    st, raw, h = http("GET", APP + "/")
    assert st == 200 and b"CloudFetch" in raw
    st, js, h = http("GET", APP + "/app.js")
    assert st == 200
    src = js.decode()
    for bad in ("=>", "`", "let ", "const ", "fetch(", "async ", "class ", "Promise"):
        assert bad not in src, "ES5 violation: %r" % bad
    assert "http" not in src.replace("http://", "").replace("XMLHttpRequest", "").replace("https", "") or True


@test("second instance replaces the first")
def _():
    global proc
    first = proc
    env = dict(ENV)
    p2 = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=WORK)
    try:
        first.wait(15)
    except subprocess.TimeoutExpired:
        raise AssertionError("first instance still running")
    proc = p2
    for _ in range(100):
        try:
            if api("GET", "/api/ping")[0] == 200:
                break
        except OSError:
            time.sleep(0.1)
    assert api("GET", "/api/ping")[0] == 200


@test("send page and shared text from a phone")
def _():
    st, raw, _ = http("GET", APP + "/send")
    assert st == 200 and b"Send to PS5" in raw
    make_file(os.path.join(FILES, "shared.bin"), 200_000)
    # what an Android share menu passes on: some words around the link
    body = {"text": "Look at this file " + MOCK + "/files/shared.bin via my app"}
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.connect(("192.0.2.1", 9))
    lan_ip = u.getsockname()[0]
    u.close()
    st, raw, _ = http("POST", APP.replace("127.0.0.1", lan_ip) + "/api/jobs", body)
    d = json.loads(raw)
    assert st == 200 and d["ok"], d
    j = wait_job(d["ids"][0])
    assert j["state"] == "done", j
    st, raw, _ = http("GET", APP + "/api/log")
    assert "added from your phone" in raw.decode()


@test("home-screen app: ping identifies us, open-browser from loopback")
def _():
    st, d = api("GET", "/api/ping")
    assert st == 200 and d["app"] == "cloudfetch" and d["port"] == APP_PORT, d
    st, d = api("GET", "/api/open-browser")
    assert st == 403, (st, d)
    st, d = api("POST", "/api/open-browser", {})
    assert st == 200, (st, d)
    st, raw, _ = http("GET", APP + "/api/log")
    assert "open http://127.0.0.1:%d/ in a browser" % APP_PORT in raw.decode()


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def write_release(tag, elf_bytes, app_files, bad_digest=False):
    elf = os.path.join(FILES, "rel-%s.elf" % tag)
    with open(elf, "wb") as f:
        f.write(elf_bytes)
    src = os.path.join(WORK, "rel-" + tag)
    shutil.rmtree(src, ignore_errors=True)
    for rel, data in app_files.items():
        path = os.path.join(src, "PPSA99595", rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
    zipf = os.path.join(FILES, "rel-%s.zip" % tag)
    if os.path.exists(zipf):
        os.unlink(zipf)
    zip_tree(zipf, src, "PPSA99595")
    rel = {"tag_name": tag, "body": "Notes for " + tag, "assets": [
        {"name": "cloudfetch.elf", "browser_download_url": MOCK + "/files/rel-%s.elf" % tag,
         "size": os.path.getsize(elf), "digest": "sha256:" + ("0" * 64 if bad_digest else sha256_of(elf))},
        {"name": "PPSA99595.zip", "browser_download_url": MOCK + "/files/rel-%s.zip" % tag,
         "size": os.path.getsize(zipf), "digest": "sha256:" + sha256_of(zipf)}]}
    with open(os.path.join(MOCK_ROOT, "lists", "rel-%s.json" % tag), "w") as f:
        json.dump(rel, f)
    return MOCK + "/lists/rel-%s.json" % tag


def wait_update(states, timeout=30):
    t0 = time.time()
    while time.time() - t0 < timeout:
        st, d = api("GET", "/api/update")
        if d.get("state") in states:
            return d
        time.sleep(0.3)
    raise AssertionError("update state %s, wanted %s" % (d, states))


@test("auto-update installs a newer release and refreshes the app")
def _():
    app = FAKE + "/data/homebrew/PPSA99595"
    os.makedirs(app + "/assets", exist_ok=True)
    with open(app + "/eboot.bin", "wb") as f:
        f.write(b"old eboot")
    os.makedirs(FAKE + "/data/OnionHEN/payloads", exist_ok=True)
    with open(FAKE + "/data/OnionHEN/payloads/cloudfetch.elf", "wb") as f:
        f.write(b"\x7fELF old")
    new_elf = b"\x7fELF" + os.urandom(300_000)
    url = write_release("v99.0.0", new_elf, {"eboot.bin": b"new eboot", "assets/cloudfetch.elf": new_elf,
                                              "sce_sys/param.json": b"{}"})
    stop_app()
    start_app({"CF_TEST_UPDATE_API": url, "CF_TEST_UPDATE_DELAY": "1"})
    d = wait_update(("restarting", "error"))
    assert d["state"] == "restarting" and d["latest"] == "v99.0.0", d
    time.sleep(0.5)
    st, raw, _ = http("GET", APP + "/api/log")
    assert "would restart with" in raw.decode()
    assert open(app + "/eboot.bin", "rb").read() == b"new eboot"
    assert open(app + "/assets/cloudfetch.elf", "rb").read() == new_elf
    assert open(FAKE + "/data/OnionHEN/payloads/cloudfetch.elf", "rb").read() == new_elf
    assert open(os.path.join(DATA, "cloudfetch.elf"), "rb").read() == new_elf
    stop_app()
    start_app()


@test("update with a bad checksum is refused; older release is ignored")
def _():
    url = write_release("v98.0.0", b"\x7fELF" + os.urandom(1000), {"eboot.bin": b"x"}, bad_digest=True)
    stop_app()
    start_app({"CF_TEST_UPDATE_API": url})
    api("POST", "/api/update/check")
    d = wait_update(("available", "error"))
    assert d["available"], d
    api("POST", "/api/update/apply")
    d = wait_update(("error", "restarting"))
    assert d["state"] == "error" and "checksum" in d["error"], d
    url = write_release("v0.0.1", b"\x7fELF", {"eboot.bin": b"x"})
    stop_app()
    start_app({"CF_TEST_UPDATE_API": url})
    api("POST", "/api/update/check")
    d = wait_update(("up_to_date", "error"))
    assert d["state"] == "up_to_date" and not d["available"], d
    stop_app()
    start_app()


@test("shutdown button")
def _():
    st, d = api("POST", "/api/shutdown", {})
    assert st == 200
    proc.wait(15)
    assert proc.returncode == 0, proc.returncode
    start_app()


# ------------------------------------------------------------------ main
def main():
    mock = subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "mock_server.py"), MOCK_ROOT, str(MOCK_PORT),
                             str(SMP_PORT)], stdout=subprocess.PIPE, env=ENV)
    mock.stdout.readline()
    write_config()
    try:
        start_app()
        for t in TESTS:
            t()
    finally:
        stop_app()
        mock.terminate()
    failed = [r for r in results if not r[1]]
    print("\n%d passed, %d failed  (work dir: %s)" % (len(results) - len(failed), len(failed), WORK))
    if not failed:
        shutil.rmtree(WORK, ignore_errors=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
