# YMPSP

Русская версия: [README_RU.md](README_RU.md)

An unofficial Yandex Music client for PlayStation Portable.

YMPSP is not affiliated with or endorsed by Yandex LLC.

> Special thanks to the **Restart** channel for mentioning the project! (Спасибо каналу **Restart** за упоминание!)

## Features

- **Direct connection from PSP** without any proxy or companion server: TLS 1.2 via `mbedTLS`, PSP KIRK PRNG entropy source, and NTP time synchronization.
- **Audio & Codecs:**
  - Hardware-accelerated **MP3** (`sceMp3`) and **AAC** (`sceAudiocodec`) decoding, plus working **FLAC (lossless, including 48 kHz / 24-bit)** playback via `dr_flac` with an XMB-style `FLAC` format badge.
  - Configurable codec (`MP3` / `AAC` / `FLAC`) and download quality (`LQ` / `NQ` / `HQ`).
  - **7-band equalizer** (`60 / 150 / 400 / 1000 / 2400 / 6000 / 15000 Hz`, `-12` to `+12 dB`) with 8 presets (`Off`, `Rock`, `Pop`, `Jazz`, `Classical`, `Bass`, `Treble`, `Vocal`) plus a custom user profile; quick preset cycling with the Note button (`♪`).
  - Local track and cover caching, dedicated **Downloads (Offline)** screen for playing cached tracks without Wi-Fi, option to keep and reuse downloaded tracks, and autoplay on startup.
- **LYUDSKOE Anti-Censorship & Synchronized Karaoke Lyrics:**
  - **Synchronized uncensored karaoke lyrics**: pixel-accurate left-to-right active line fill, progress indicator, 3-dot vocal countdown, translucent dark scrim, and local lyrics cache (`data/cache/lyrics/`). Supports `gzip` HTTP responses for fast LRCLIB fetches, reads original `TITLE`/`ARTIST` tags from FLAC/MP3, detects censored lyrics (`***`), and falls back to the Yandex Music API. Configurable modes: `Off`, `On (X)`, `Always`.
  - **LYUDSKOE anti-censorship**: dedicated **LYUDSKOE (Uncensored)** menu section with paged track list (`L`/`R`) and random mix (`□`), bundled and background-synced uncensored catalog (`assets/uncensored_db.tsv`), optional `lyudskoe-api` integration, toggle in *Settings → Playback*, gold `★` badge and `[E]` explicit badges across all screens.
- **Music & Library:**
  - **Waves** (Rotor): `Waves`, `Genres`, and `Favorites` tabs (pin favorite waves with `△`), wave carousel, quick "Track waves" shortcut via `L` in Now Playing, automatic batch loading, and queue restoration.
  - **Discover**: `For you`, `Chart`, `New`, and `Mixes` tabs.
  - Playlists ("Liked tracks", "You collected" and "You liked" tabs), background loading for large playlists.
  - Liked albums with artwork and artist pages (albums, collaborations, top tracks playback).
  - Catalog search using the PSP system on-screen keyboard (OSK).
  - Likes, queue shuffle, hold-to-seek (`←` / `→`), format/stream indicator, and buffering progress.
- **Themes, Visualizers & Display:**
  - **4 UI themes** with custom CBMF fonts and color palettes: `Default`, `Nixie (GRI)`, `Plasma (PDP)`, and `Cover colors`.
  - **8 background & visualizer styles:** `Web` (GPU port of the Yandex web vibe), `Classic`, `Threads`, `Winamp: Spectrum`, `Winamp: Scope`, `Winamp: Radial`, `Server accent color`, and `Off`, with an adaptive text scrim.
  - **Player idle mode** (`Dim`, `Hide`, `Fullscreen cover`) with configurable delay (`5–120 s`).
  - Screen-off timer (`30 s`, `1 / 3 / 5 min`, or `Never`) and an option to control screen-off behavior on external power.
- **Login, Networking, Settings & Diagnostics:**
  - Sign in via **QR code** (Yandex ID), **device code** (`ya.ru/device`), or manually via `config/token.txt`; automatic redirect to Login when no token is configured or on `401/403`, account screen with logout and cache cleanup.
  - Automatic DNS fallback (`77.88.8.8` / `8.8.8.8`), `gzip` HTTP decoding, extended redirect limit (`2048` bytes) with mirror retry, clear splash-screen error messages with offline entry, and lighter cover thumbnails in list views.
  - Categorized settings (**Playback**, **Display**, **Diagnostics**), selectable CPU clock (`111 / 222 / 333 MHz`), quick settings toggle via `SELECT`, and an **Authors** screen.
  - Wi-Fi network info, built-in speed test, memory monitor, log toggle, Help screen, and English / Russian localization.

## What's New (Changelog)

- **v0.5:**
  - **Synchronized uncensored karaoke lyrics**: toggle with `✕` in Now Playing (`Lyrics` setting: `Off` / `On (X)` / `Always`), smooth left-to-right karaoke fill, vocal countdown dots, original `TITLE`/`ARTIST` tag reading from FLAC/MP3, censorship filter (`***`), Yandex Music API fallback, local `data/cache/lyrics/` cache, and `gzip` HTTP support in `net_http` for fast LRCLIB loading.
  - **LYUDSKOE anti-censorship**: dedicated **LYUDSKOE (Uncensored)** menu section with paged list (`L`/`R`) and random mix (`□`), bundled `assets/uncensored_db.tsv` with background catalog sync, `lyudskoe-api` support, *Settings → Playback* toggle, gold `★` and `[E]` badges across all screens, increased redirect URL limit (`2048` bytes), and automatic mirror retry.
  - **Working FLAC lossless playback** (including `48 kHz / 24-bit`) and a new XMB-style `FLAC` format icon.
  - **New menu sections**:
    - **Discover** (`For you`, `Chart`, `New`, `Mixes`).
    - **Waves** (`Waves`, `Genres`, `Favorites` pinned via `△`, plus quick track waves via `L` in Now Playing).
    - **Downloads (Offline)**: play (`✕`), shuffle (`□`), and delete (`△`) cached tracks offline.
    - **Authors** screen in Settings.
  - **Networking, login & performance**: automatic DNS fallback (`77.88.8.8` / `8.8.8.8`), informative splash errors with offline entry, automatic redirect to Login on missing token or `401/403`, and lighter cover thumbnails in list screens.
- **v0.4 / v0.4a:**
  - Selectable `MP3` / `AAC` / `FLAC` codec and download quality (`LQ` / `NQ` / `HQ`), hardware `sceAudiocodec` AAC decoding, and reuse of cached/downloaded tracks.
  - Shuffle playback, large playlist handling, My Wave queue restoration, and automatic creation of the music cache directory before download.
  - Categorized settings (**Playback**, **Display**, **Diagnostics**), CPU clock selector (`111 / 222 / 333 MHz`), screen-off timer, and external-power display option.
  - Server accent color background, updated text scrim, format badges, and heart icon.
- **v0.3 (FLAC & UI):**
  - **FLAC lossless** (`dr_flac`) and **AAC** playback, plus built-in network speed test.
  - **QR code** sign-in via Yandex ID (with toggle to device-code login).
  - Background & visualizer styles (`Web`, `Classic`, `Threads`, `Winamp: Spectrum / Scope / Radial`), 4 UI themes with CBMF fonts (`Default`, `Nixie`, `Plasma`, `Cover colors`), and player idle mode.
  - Quick `SELECT` shortcut for Settings, log toggle, and fix for XMB launch error `800200D9` (heap size adjustment).
- **v0.2:**
  - Device-code login (`ya.ru/device`), account logout, and guest menu when no token is configured.
  - 7-band equalizer with presets and custom profile.
  - My Wave (Rotor), track likes, albums and artist pages, OSK search, hold-to-seek, Help screen, and automatic cache cleanup.

## Controls

| Button | Action |
| :--- | :--- |
| `✕` | Select / open / play / toggle lyrics (Now Playing) |
| `○` | Back |
| `START` | Play / pause |
| `□` | Shuffle (Now Playing & Downloads) / random mix (LYUDSKOE) / play top tracks (Artist) / logout (Account) |
| `△` | Like (Now Playing) / favorite wave (Waves) / delete cached track (Downloads) / switch between QR and device-code login |
| `←` / `→` | Previous / next track; hold to seek |
| `L` / `R` | Switch tabs in list views / pages in LYUDSKOE; `L` in Now Playing opens track waves |
| `♪` (Note) | Next equalizer preset |
| `SELECT` | Quick open / close Settings |
| `START + SELECT` | Exit application |

## Screenshots

![Main menu](screenshots/menu.jpg)

![Playlists](screenshots/playlists.jpg)

![Now playing](screenshots/player.jpg)

## First Launch

There are three ways to sign in:

**Using a QR code or device code.** Open **Settings → Account** (or press `✕` on the empty account screen), then scan the displayed QR code with your phone or press `△` to switch to device-code login at `ya.ru/device`. Once confirmed, the token is saved automatically to `config/token.txt`.

**Manually (recommended).** Open the empty `config/token.txt` file in the built or extracted application directory and enter your token between the quotes:

```text
YANDEX_TOKEN = "..."
```

Then:

1. Copy the application directory to `PSP/GAME/YMPSP/` on the Memory Stick.
2. Make sure `assets` and `fonts` are located next to `EBOOT.PBP`. Runtime directories inside `data` are created automatically.
3. Enable WLAN and configure a working Wi-Fi connection in the PSP system menu.

A populated `config/token.txt` containing a real token must not be committed to Git or included in public archives. The empty template `YANDEX_TOKEN = ""` created by the build does not contain any secret data.

## Current Status

The application targets PSP systems running ARK-4 or ARK-5 and is under active development.

## Building

YMPSP is built using PSPSDK.

From the project root:

On Linux / macOS:

```bash
make
```

In PowerShell:

```powershell
wsl --shell-type login make
```

The result is created at `release/EBOOT.PBP`.

The `make` command also copies tracked resources from `fonts/` and `assets/` into the corresponding directories under `release/` and, if missing, creates an empty `release/config/token.txt` containing:

```text
YANDEX_TOKEN = ""
```

You can populate the token file manually before launching the application or sign in using the QR / device-code flow directly on the PSP. Subsequent builds do not overwrite an already populated token file.

## Acknowledgments

Special thanks to the **Restart** channel for mentioning YMPSP and bringing attention to the project!

## License

The source code is distributed under the MIT License — see [LICENSE](LICENSE).

Yandex names and trademarks belong to their respective owners and are not covered by the MIT License. Album artwork shown in the screenshots also belongs to the respective copyright holders.
