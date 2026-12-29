# TikWii (Beta)

**Online-only TikTok search engine & vertical video client for Nintendo Wii, powered by `yt-dlp`.**

## Features
- **Online-Only Client:** Connects directly to your `TikWii` `yt-dlp` backend (`sd:/tikwii/server.cfg` or `usb:/tikwii/server.cfg`).
- **Built-in TikTok Search Engine:** Press **`1`** (or **`-`**) on the Wii Remote to open the on-screen keyboard, type keywords, and hit **`+`** to search via `yt-dlp`.
- **Automatic `yt-dlp` Download & Streaming:** Videos are downloaded on demand by `yt-dlp` and streamed to the Wii as looping `240×426` (9:16) MJPEG frames via `ffmpeg` (decoded in pure C using `stb_image.h`).
- **Smooth Fonts & Logo:** Anti-aliased **Segoe UI** font, cyan/pink musical-note emblem, `BETA` badge, and `128×48` HBC `icon.png`.

## Wii Remote Controls
- **`1` / `-`** — Open on-screen TikTok Search keyboard
- **`D-Pad Up / Down`** — Scroll videos (or move keyboard cursor when searching)
- **`A`** — Like video (or type selected key)
- **`B`** — Pause / Resume (or backspace)
- **`+`** — Refresh feed / Retry connection (or submit search)
- **`2`** — Close search keyboard
- **`HOME`** — Exit to Homebrew Channel

## Running the `yt-dlp` Backend
```bash
pip install yt-dlp
# Also ensure ffmpeg is installed and on PATH
cd server
python3 app.py
```
Then put `<your-pc-ip>:8096` inside `sd:/tikwii/server.cfg` (or `usb:/tikwii/server.cfg`).
