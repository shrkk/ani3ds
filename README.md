# ani3ds

Stream anime with subtitles directly on any **Nintendo 3DS or 2DS** — no PC or transcoding server required.

## Screenshots

Captured from `ani3ds.3dsx` running in Old 3DS mode (`Azahar`):

| Home & Spotlight | Episode List & Overview |
| :---: | :---: |
| ![Home and Spotlight UI](docs/screen-home.png) | ![Anime detail and episode selector](docs/screen-anime.png) |

| Live Playback with Subtitles | Settings & Quality Presets |
| :---: | :---: |
| ![Live HLS playback with subtitles on Old 3DS](docs/screen-playback.png) | ![Settings screen with Old 3DS quality options](docs/screen-settings.png) |

## Supported Consoles

| Model | Video Decoder | Quality Options | Wide 800px Mode |
| --- | --- | --- | --- |
| **New 3DS / New 3DS XL** | Hardware (`mvd:STD`) | 360p / **480p** / 720p | Yes |
| **New 2DS XL** | Hardware (`mvd:STD`) | 360p / **480p** / 720p | No (400px LCD) |
| **Old 3DS / Old 3DS XL** | Software (FFmpeg + `y2r:u`) | 240p / **360p** / 480p | Yes (400px default) |
| **Old 2DS** | Software (FFmpeg + `y2r:u`) | 240p / **360p** / 480p | No (400px LCD) |

> **Tip for Old 3DS / 2DS:** Leave max quality on **360p** (default) or **240p** for the smoothest playback. If a server only has 480p, `ani3ds` automatically falls back to it.

## Install

1. Download the latest `ani3ds-<sha>` artifact from **Actions → Ani3DS build and tests** (contains `ani3ds.cia`).
2. Copy `ani3ds.cia` to your SD card and install it with **FBI** (recommended; hardware MVD on New 3DS requires a CIA).
   - You can also run `ani3ds.3dsx` via Homebrew Launcher (uses software decoding on all models).

## Features

- **Browse & Search:** Home sections (Continue watching, Spotlight, New episodes, Airing, Upcoming), cover/backdrop previews, and AniList-keyed watch history with resume timestamps.
- **Subtitles:** Soft (VTT/SRT/ASS) and hard subs with adjustable size and language selection.
- **Resilient Streaming:** HLS playback with automatic server fallback, Wi-Fi drop recovery, and lid-close pause/resume.
- **Two Interfaces:** Cover-based GUI (default) and lightweight Classic Text UI (toggle anytime with `SELECT`).

## Controls

| Context | Controls |
| --- | --- |
| **Menus** | `D-Pad / Circle Pad` Navigate · `A` Open · `B` Back · `L/R` Switch tabs · `X` Search · `Y` Refresh/Remove · `SELECT` Classic UI · `Touch` Supported everywhere |
| **Anime Page** | `A` Play · `Y` Toggle overview/episode info · `X` Scan subtitle availability · `L/R` Jump episode pages |
| **Playback** | `A` Pause · `B` Stop · `Left/Right` ±10s · `L/R` ±1m (stacks) · `START` Jump to minute · `X` Next episode · `Y` Subtitles on/off · `Up/Down` Sub size · `ZL/ZR` Volume · `SELECT` Bottom screen off/on |

## Tests & Build Verification

Cross-compiled with `devkitARM` + `FFmpeg 5.1` and packaged with `makerom` in GitHub Actions, alongside host unit tests and Address/UndefinedBehaviorSanitizer checks:

### GitHub Actions CI (`host-tests`, `build-3ds`, `package-cia`)
![GitHub Actions CI passing build and tests](docs/test-ci.png)

### Host Unit & Sanitizer Suite (`make linux-test` + ASan/UBSan)
![Host unit tests and ASan/UBSan suite passing](docs/test-host.png)

## Building from Source

Requires `devkitARM`, `libctru`, `citro2d`, `citro3d`, 3DS portlibs (`curl`, `mbedtls`, `zlib`, `libjpeg-turbo`, `libpng`), `makerom`, `bannertool`, and FFmpeg 5.1 built with `deps/build-ffmpeg.sh`:

```sh
make            # build/ani3ds.3dsx and build/ani3ds.cia
make linux-test # build and run host test suite
```

## SD Card Data (`sdmc:/3ds/ani3ds/`)

- `config.txt`, `history.txt`, `covers.txt`, `positions.txt` — app settings and watch progress
- `log.txt` — written only when **Settings → Debug logging** is turned on
- `nol2` — create an empty file to disable the New 3DS L2 cache

## Credits & License

- Built on [affemitwaffe091/ani3ds](https://github.com/affemitwaffe091/ani3ds), [ani-cli](https://github.com/pystardust/ani-cli), [FourthTube](https://github.com/erievs/FourthTube), and [Video player for 3DS](https://github.com/Core-2-Extreme/Video_player_for_3DS).
- Licensed under **GPL-3.0** (see [LICENSE](LICENSE) and [disclaimer.md](disclaimer.md)).
