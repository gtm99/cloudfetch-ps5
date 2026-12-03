#!/usr/bin/env python3
"""Mock cloud services for CloudFetch's Linux tests.

Routes (all served from one port):
  /files/<name>[?throttle=KBps&norange=1&fail=N&cd=1&bigsize=N&html=1]  plain files with Range
  /s3/<name>?X-Amz-Signature=...      like an S3 presigned URL: HEAD is refused
  /gdrive/download?id=..              Google Drive: HTML confirm page first, file once uuid is present
  /onedrive/v1.0/shares/u!<b64>/root/content   redirects to /files/<name from the share link>
  /dav/...                            WebDAV (PROPFIND Depth 1 + GET), basic auth user:pass
  /mega/cs  and /megafile/<handle>    MEGA API + AES-128-CTR encrypted file
  /lists/<name>                       list files written by the tests
A second port serves a ShadowMountPlus API mock (/api/v1/version, /settings, /scan).
"""
import base64
import json
import os
import socketserver
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs, unquote, quote

ROOT = os.path.abspath(sys.argv[1])
PORT = int(sys.argv[2])
SMP_PORT = int(sys.argv[3])
STATE = {"requests": [], "fail": {}, "smp_scans": 0, "mega": {}}
LOCK = threading.Lock()


def log_req(entry):
    with LOCK:
        STATE["requests"].append(entry)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def send_bytes(self, code, body, ctype="application/octet-stream", extra=None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)
        self.close_connection = True

    def serve_file(self, path, qs, name=None, transform=None):
        if not os.path.isfile(path):
            return self.send_bytes(404, b"missing", "text/plain")
        size = os.path.getsize(path)
        if "bigsize" in qs:
            size_hdr = int(qs["bigsize"][0])
        else:
            size_hdr = size
        rng = self.headers.get("Range")
        log_req({"path": self.path, "range": rng, "method": self.command})
        key = self.path.split("?")[0]
        if "fail" in qs:
            with LOCK:
                n = STATE["fail"].get(key, 0)
                STATE["fail"][key] = n + 1
            if n < int(qs["fail"][0]):
                return self.send_bytes(503, b"try later", "text/plain")
        if "html" in qs:
            return self.send_bytes(200, b"<html><body>Sign in to continue</body></html>", "text/html")
        start, end = 0, size - 1
        code = 200
        if rng and "norange" not in qs and rng.startswith("bytes="):
            a, b = rng[6:].split("-")
            start = int(a) if a else 0
            end = int(b) if b else size - 1
            end = min(end, size - 1)
            if start >= size:
                self.send_response(416)
                self.send_header("Content-Range", "bytes */%d" % size)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            code = 206
        length = end - start + 1
        self.send_response(code)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(length if (code == 206 or "bigsize" not in qs) else size_hdr))
        if code == 206:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, size_hdr))
        if "cd" in qs or name:
            self.send_header("Content-Disposition", "attachment; filename=\"%s\"" % (name or os.path.basename(path)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True
        if self.command == "HEAD":
            return
        throttle = int(qs.get("throttle", ["0"])[0]) * 1024
        with open(path, "rb") as f:
            f.seek(start)
            left = length
            pos = start
            while left > 0:
                chunk = f.read(min(65536, left))
                if not chunk:
                    break
                if transform:
                    chunk = transform(pos, chunk)
                try:
                    self.wfile.write(chunk)
                except (BrokenPipeError, ConnectionResetError):
                    return
                pos += len(chunk)
                left -= len(chunk)
                if throttle:
                    time.sleep(len(chunk) / throttle)

    # ------------------------------------------------------------ GET/HEAD
    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        u = urlparse(self.path)
        qs = parse_qs(u.query)
        p = unquote(u.path)
        if p.startswith("/files/"):
            return self.serve_file(os.path.join(ROOT, "files", p[7:]), qs)
        if p.startswith("/lists/"):
            return self.serve_file(os.path.join(ROOT, "lists", p[7:]), qs)
        if p.startswith("/s3/"):
            if self.command == "HEAD":
                return self.send_bytes(403, b"SignatureDoesNotMatch", "application/xml")
            if "X-Amz-Signature" not in qs:
                return self.send_bytes(403, b"denied", "application/xml")
            return self.serve_file(os.path.join(ROOT, "files", p[4:]), qs)
        if p == "/gdrive/download":
            fid = qs.get("id", [""])[0]
            path = os.path.join(ROOT, "files", fid)
            if "uuid" not in qs:
                html = ("<html><body>Google Drive can't scan this file for viruses."
                        "<form id=\"download-form\" action=\"http://127.0.0.1:%d/gdrive/download\" method=\"get\">"
                        "<input type=\"submit\" value=\"Download anyway\"/>"
                        "<input type=\"hidden\" name=\"id\" value=\"%s\">"
                        "<input type=\"hidden\" name=\"export\" value=\"download\">"
                        "<input type=\"hidden\" name=\"confirm\" value=\"t\">"
                        "<input type=\"hidden\" name=\"uuid\" value=\"abc-123\"></form></body></html>") % (PORT, fid)
                return self.send_bytes(200, html.encode(), "text/html; charset=utf-8")
            return self.serve_file(path, qs, name="Game Backup (Drive).zip" if fid.endswith(".zip") else fid)
        if p.startswith("/onedrive/v1.0/shares/"):
            enc = p.split("/shares/")[1].split("/")[0][2:]
            link = base64.urlsafe_b64decode(enc + "=" * (-len(enc) % 4)).decode()
            name = link.rstrip("/").split("/")[-1]
            self.send_response(302)
            self.send_header("Location", "http://127.0.0.1:%d/files/%s?cd=1" % (PORT, name))
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return
        if p.startswith("/dav/"):
            if not self.dav_auth():
                return
            return self.serve_file(os.path.join(ROOT, "dav", p[5:]), qs)
        if p.startswith("/megafile/"):
            h = p[10:]
            info = STATE["mega"].get(h)
            if not info:
                return self.send_bytes(404, b"", "text/plain")
            from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

            def enc(pos, chunk):
                ctr = info["nonce"] + (pos // 16).to_bytes(8, "big")
                c = Cipher(algorithms.AES(info["key"]), modes.CTR(ctr)).encryptor()
                pad = pos % 16
                out = c.update(b"\0" * pad + chunk)
                return out[pad:]
            return self.serve_file(info["path"], qs, transform=enc)
        return self.send_bytes(404, b"not found", "text/plain")

    def dav_auth(self):
        a = self.headers.get("Authorization", "")
        if a != "Basic " + base64.b64encode(b"user:p@ss").decode():
            self.send_response(401)
            self.send_header("WWW-Authenticate", "Basic realm=dav")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return False
        return True

    def do_PROPFIND(self):
        n = int(self.headers.get("Content-Length", "0"))
        if n:
            self.rfile.read(n)
        if not self.dav_auth():
            return
        u = urlparse(self.path)
        p = unquote(u.path)
        local = os.path.join(ROOT, "dav", p[5:])
        if not os.path.isdir(local):
            return self.send_bytes(404, b"", "text/plain")
        items = [(p if p.endswith("/") else p + "/", True, 0)]
        for name in sorted(os.listdir(local)):
            full = os.path.join(local, name)
            href = (p if p.endswith("/") else p + "/") + name
            if os.path.isdir(full):
                items.append((href + "/", True, 0))
            else:
                items.append((href, False, os.path.getsize(full)))
        parts = ['<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">']
        for href, coll, size in items:
            parts.append("<d:response><d:href>%s</d:href><d:propstat><d:prop>" % quote(href))
            if coll:
                parts.append("<d:resourcetype><d:collection/></d:resourcetype>")
            else:
                parts.append("<d:resourcetype/><d:getcontentlength>%d</d:getcontentlength>" % size)
            parts.append("</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>")
        parts.append("</d:multistatus>")
        self.send_bytes(207, "".join(parts).encode(), "application/xml; charset=utf-8")

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(n) if n else b""
        u = urlparse(self.path)
        if u.path == "/mega/cs":
            req = json.loads(body)
            h = req[0]["p"]
            info = STATE["mega"].get(h)
            if not info:
                return self.send_bytes(200, b"[-9]", "application/json")
            resp = [{"s": os.path.getsize(info["path"]), "at": info["at"],
                     "g": "http://127.0.0.1:%d/megafile/%s" % (PORT, h)}]
            return self.send_bytes(200, json.dumps(resp).encode(), "application/json")
        if u.path == "/control/mega":
            info = json.loads(body)
            STATE["mega"][info["handle"]] = {"path": info["path"], "key": bytes.fromhex(info["key"]),
                                             "nonce": bytes.fromhex(info["nonce"]), "at": info["at"]}
            return self.send_bytes(200, b"{}", "application/json")
        if u.path == "/control/state":
            with LOCK:
                out = json.dumps({"requests": STATE["requests"], "smp_scans": STATE["smp_scans"]})
            return self.send_bytes(200, out.encode(), "application/json")
        if u.path == "/control/reset":
            with LOCK:
                STATE["requests"] = []
                STATE["fail"] = {}
            return self.send_bytes(200, b"{}", "application/json")
        return self.send_bytes(404, b"", "text/plain")


class SmpHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        if n:
            self.rfile.read(n)
        if self.path == "/api/v1/version":
            out = {"status": 0, "api_version": 1, "shadowmount_version": "1.7-mock",
                   "capabilities": ["web_ui", "list_games", "rescan"]}
        elif self.path == "/api/v1/settings":
            out = {"status": 0, "api_enabled": True, "scan_path_count": 0, "scan_paths": [],
                   "fakelib_default_mode": "full"}
        elif self.path == "/api/v1/scan":
            with LOCK:
                STATE["smp_scans"] += 1
            out = {"status": 0, "queued": True, "reset_attempts": False, "scan_queued": True,
                   "scan_deferred": False, "scan_deferred_reason": ""}
        else:
            out = {"status": 2, "error": "unknown route"}
        b = json.dumps(out).encode()
        self.send_response(200 if out["status"] == 0 else 404)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(b)


def main():
    ThreadingHTTPServer.daemon_threads = True
    s1 = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    s2 = ThreadingHTTPServer(("127.0.0.1", SMP_PORT), SmpHandler)
    threading.Thread(target=s2.serve_forever, daemon=True).start()
    print("ready", flush=True)
    s1.serve_forever()


if __name__ == "__main__":
    main()
