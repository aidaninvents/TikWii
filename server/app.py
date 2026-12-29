#!/usr/bin/env python3
"""
TikWii (Beta) - Online TikTok Search Engine & yt-dlp Download/Stream Server
---------------------------------------------------------------------------
Endpoints:
  GET  /api/health          -> server status (yt-dlp & ffmpeg check)
  GET  /api/search?q=...    -> searches TikTok via yt-dlp (tiktoksearch10:)
  GET  /api/feed            -> returns current search/feed list
  POST /api/add             -> adds a direct TikTok URL via yt-dlp
  GET  /api/stream/<id>     -> downloads video via yt-dlp (if not cached) and
                               streams looping 240x426 MJPEG to the Wii
  DELETE /api/remove?id=... -> removes clip from feed & cache
"""
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

PORT = int(os.environ.get("PORT", "8096"))
BASE_DIR = Path(__file__).parent.resolve()
CACHE_DIR = BASE_DIR / "cache"
PUBLIC_DIR = BASE_DIR / "public"
FEED_FILE = CACHE_DIR / "feed.json"
CACHE_DIR.mkdir(parents=True, exist_ok=True)

LOCK = threading.Lock()
FEED = []


def load_feed():
    global FEED
    if FEED_FILE.exists():
        try:
            FEED = json.loads(FEED_FILE.read_text(encoding="utf-8"))
        except Exception:
            FEED = []


def save_feed():
    FEED_FILE.write_text(json.dumps(FEED, indent=2), encoding="utf-8")


def clean_ascii(s, limit=68):
    return re.sub(r"[^\x20-\x7E]", "", str(s or "")).strip()[:limit]


def get_clip(clip_id: str):
    with LOCK:
        for it in FEED:
            if it["id"] == clip_id:
                return it
    return None


def ytdlp_cmd():
    exe = shutil.which("yt-dlp")
    if exe:
        return [exe]
    try:
        import yt_dlp  # noqa: F401
        return [sys.executable, "-m", "yt_dlp"]
    except Exception:
        return None


def ffmpeg_bin():
    exe = shutil.which("ffmpeg")
    if exe:
        return exe
    try:
        import imageio_ffmpeg
        return imageio_ffmpeg.get_ffmpeg_exe()
    except Exception:
        return None


def search_tiktok(query: str):
    ytc = ytdlp_cmd()
    if not ytc:
        return [], "yt-dlp not installed"

    # Try native TikTok search first, fallback to Shorts/TikTok via ytsearch
    results = []
    for target in (f"tiktoksearch10:{query}", f"ytsearch10:{query} tiktok"):
        proc = subprocess.run(
            [*ytc, "--dump-json", "--flat-playlist", "--no-warnings", target],
            capture_output=True, text=True, timeout=45
        )
        if proc.returncode == 0 and proc.stdout.strip():
            for line in proc.stdout.splitlines():
                try:
                    info = json.loads(line)
                except Exception:
                    continue
                url = info.get("webpage_url") or info.get("url") or ""
                if not url:
                    continue
                if url and not url.startswith("http"):
                    url = f"https://www.youtube.com/watch?v={url}"
                cid = re.sub(r"[^a-zA-Z0-9]", "", str(info.get("id") or uuid.uuid4().hex))[:16]
                title = clean_ascii(info.get("title") or "TikTok Video", 68)
                uploader = clean_ascii(info.get("uploader") or info.get("channel") or "tiktok", 28)
                if not uploader.startswith("@"):
                    uploader = "@" + uploader
                results.append({
                    "id": cid,
                    "title": title,
                    "author": uploader,
                    "likes": int(info.get("like_count") or 0),
                    "duration": int(info.get("duration") or 15),
                    "sourceUrl": url,
                    "file": "",
                    "addedAt": int(time.time()),
                })
            if results:
                break

    if not results:
        return [], "No results found"

    with LOCK:
        global FEED
        FEED = results
        save_feed()
    return results, None


def ensure_downloaded(clip: dict):
    if clip.get("file"):
        fp = CACHE_DIR / clip["file"]
        if fp.exists():
            return fp, None

    ytc = ytdlp_cmd()
    if not ytc:
        return None, "yt-dlp not installed"

    out_tmpl = str(CACHE_DIR / f"{clip['id']}.%(ext)s")
    proc = subprocess.run(
        [
            *ytc, "--no-playlist",
            "-f", "bv*[height<=720][ext=mp4]+ba/b[height<=720]/b",
            "--merge-output-format", "mp4",
            "-o", out_tmpl,
            clip["sourceUrl"],
        ],
        capture_output=True, text=True, timeout=120
    )
    if proc.returncode != 0:
        return None, (proc.stderr or "yt-dlp download failed").strip().splitlines()[-1]

    matches = list(CACHE_DIR.glob(f"{clip['id']}.*"))
    if not matches:
        return None, "Download file missing"

    with LOCK:
        clip["file"] = matches[0].name
        save_feed()
    return matches[0], None


def add_url(url: str):
    ytc = ytdlp_cmd()
    if not ytc:
        return None, "yt-dlp not installed"
    proc = subprocess.run(
        [*ytc, "--no-playlist", "--dump-json", "--skip-download", url],
        capture_output=True, text=True, timeout=45
    )
    if proc.returncode != 0:
        return None, (proc.stderr or "yt-dlp error").strip().splitlines()[-1]
    info = json.loads(proc.stdout.splitlines()[0])
    cid = uuid.uuid4().hex[:10]
    uploader = clean_ascii(info.get("uploader") or "tiktok", 28)
    if not uploader.startswith("@"):
        uploader = "@" + uploader
    clip = {
        "id": cid,
        "title": clean_ascii(info.get("title") or info.get("description") or "TikTok Video", 68),
        "author": uploader,
        "likes": int(info.get("like_count") or 0),
        "duration": int(info.get("duration") or 15),
        "sourceUrl": url,
        "file": "",
        "addedAt": int(time.time()),
    }
    _, err = ensure_downloaded(clip)
    if err:
        return None, err
    with LOCK:
        FEED.insert(0, clip)
        save_feed()
    return clip, None


class TikWiiHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        print(f"[TikWii] {self.address_string()} - {fmt % args}")

    def send_json(self, code, obj):
        body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET,POST,DELETE,OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()

    def do_GET(self):
        parsed = urlparse(self.path)
        path = parsed.path
        qs = parse_qs(parsed.query)

        if path == "/api/health":
            return self.send_json(200, {
                "ok": True,
                "name": "TikWii Beta",
                "ytDlp": bool(ytdlp_cmd()),
                "ffmpeg": bool(ffmpeg_bin()),
                "clips": len(FEED),
            })

        if path == "/api/feed":
            with LOCK:
                items = [
                    {k: x[k] for k in ("id", "title", "author", "likes", "duration")}
                    for x in FEED
                ]
            return self.send_json(200, {"ok": True, "items": items})

        if path == "/api/search":
            q = (qs.get("q") or [""])[0].strip()
            if not q:
                return self.send_json(400, {"ok": False, "error": "Missing query ?q="})
            items, err = search_tiktok(q)
            if err:
                return self.send_json(500, {"ok": False, "error": err, "items": []})
            return self.send_json(200, {
                "ok": True,
                "query": q,
                "items": [
                    {k: x[k] for k in ("id", "title", "author", "likes", "duration")}
                    for x in items
                ],
            })

        if path.startswith("/api/stream/"):
            cid = path[len("/api/stream/"):].strip("/")
            clip = get_clip(cid)
            if not clip:
                return self.send_json(404, {"ok": False, "error": "Clip not found"})
            fpath, err = ensure_downloaded(clip)
            if err or not fpath:
                return self.send_json(500, {"ok": False, "error": err or "Download failed"})
            ff = ffmpeg_bin()
            if not ff:
                return self.send_json(500, {"ok": False, "error": "ffmpeg not installed"})

            self.send_response(200)
            self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()

            cmd = [
                ff, "-loglevel", "error",
                "-stream_loop", "-1",
                "-re", "-i", str(fpath),
                "-vf", "scale=240:426:force_original_aspect_ratio=increase,crop=240:426,fps=12",
                "-q:v", "9",
                "-f", "mjpeg", "pipe:1",
            ]
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, bufsize=0)
            buf = bytearray()
            try:
                while True:
                    chunk = proc.stdout.read(8192)
                    if not chunk:
                        break
                    buf.extend(chunk)
                    while True:
                        soi = buf.find(b"\xff\xd8")
                        if soi < 0:
                            break
                        eoi = buf.find(b"\xff\xd9", soi + 2)
                        if eoi < 0:
                            break
                        frame = bytes(buf[soi:eoi + 2])
                        del buf[:eoi + 2]
                        header = (
                            b"--frame\r\n"
                            b"Content-Type: image/jpeg\r\n"
                            + f"Content-Length: {len(frame)}\r\n\r\n".encode("ascii")
                        )
                        self.wfile.write(header + frame + b"\r\n")
                        self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=2)
                except Exception:
                    proc.kill()
            return

        target = PUBLIC_DIR / ("index.html" if path == "/" else path.lstrip("/"))
        if not str(target.resolve()).startswith(str(PUBLIC_DIR.resolve())) or not target.exists():
            self.send_response(404)
            self.end_headers()
            self.wfile.write(b"Not Found")
            return
        ext = target.suffix.lower()
        mime = (
            "text/html; charset=utf-8" if ext == ".html" else
            "image/svg+xml" if ext == ".svg" else
            "image/png" if ext == ".png" else
            "application/octet-stream"
        )
        data = target.read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        parsed = urlparse(self.path)
        if parsed.path != "/api/add":
            return self.send_json(404, {"ok": False, "error": "Not found"})
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length > 0 else b"{}"
        try:
            body = json.loads(raw.decode("utf-8"))
        except Exception:
            return self.send_json(400, {"ok": False, "error": "Invalid JSON"})
        url = (body.get("url") or "").strip()
        if not url.startswith("http"):
            return self.send_json(400, {"ok": False, "error": "Invalid URL"})
        item, err = add_url(url)
        if err:
            return self.send_json(500, {"ok": False, "error": err})
        return self.send_json(200, {"ok": True, "item": item})

    def do_DELETE(self):
        parsed = urlparse(self.path)
        if parsed.path != "/api/remove":
            return self.send_json(404, {"ok": False, "error": "Not found"})
        clip_id = (parse_qs(parsed.query).get("id") or [""])[0]
        with LOCK:
            for i, it in enumerate(FEED):
                if it["id"] == clip_id:
                    if it.get("file"):
                        (CACHE_DIR / it["file"]).unlink(missing_ok=True)
                    FEED.pop(i)
                    save_feed()
                    return self.send_json(200, {"ok": True})
        return self.send_json(404, {"ok": False, "error": "Not found"})


if __name__ == "__main__":
    load_feed()
    server = ThreadingHTTPServer(("0.0.0.0", PORT), TikWiiHandler)
    print(f"TikWii Beta yt-dlp server listening on http://0.0.0.0:{PORT}")
    server.serve_forever()
