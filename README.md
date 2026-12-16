# PalmView

PalmView is a YouTube client for Palm OS 5, developed and tested on the Palm TX.

The app runs entirely on the handheld, no helper server or proxy required. It fetches H.264 and AAC streams directly from YouTube over HTTPS, with TLS provided by [PalmTLS](https://github.com/palmsnipe/palm-tls). It decodes the streams in native ARM code, fast enough to play videos at 144p on a stock Palm TX. It may also work on other Palm OS 5 devices with enough memory.

> [!NOTE]
> This project is a proof of concept. It was built to see if a handheld from 2005 could still play modern YouTube. It mostly works, but it is far from a polished app.
> The code was developed with AI assistance. Use it at your own risk.

## Features

- Search YouTube and play videos at 144p or 240p
- Watch live streams
- Download videos to an SD card to watch offline
- Bookmark videos
- Browse a channel's videos
- Full-screen playback

## Screenshots

| Search | Playback | On a Palm TX |
| :---: | :---: | :---: |
| <img src="media/search.png" alt="Search results" width="256"> | <img src="media/player.png" alt="Playing a video" width="256"> | <img src="media/palm-tx.jpg" alt="PalmView on a Palm TX" width="256"> |

## Requirements

- A device running Palm OS 5 with an ARM processor and a 16-bit color screen.
- Network access through Net.lib, such as built-in Wi-Fi. Bluetooth works too, but videos may load slower.
- Enough dynamic heap. A Palm TX has about 3 MB free before playback. That's plenty for 144p. 240p also plays, but with little buffering, so it needs a steady connection.
- SD card for storing downloads. Not required for streaming.
- Optional: Install CJKOS and set it to Shift-JIS to display Japanese in titles and search results.

## Installation

Download both files from the [latest release](https://github.com/OPerepadia/PalmView/releases/latest) and install them into handheld memory:

- `PalmTLSArm.prc`: the TLS library for HTTPS.
- `PalmView.prc`: the app itself.

## Usage

1. Type a search query and tap **Search**.
2. Select a video from the list by tapping it or pressing the 5-way centre button.
    - For more results, tap the arrows at the bottom right, or press 5-way left and right while a video is highlighted.
3. The **Video Details** screen opens. Select a quality at the top right, then choose:
    - **Play**: streams the video in a built-in player
    - **Download**: saves it to the SD card
4. To browse the channel, tap its name on the **Video Details** screen.
5. To bookmark a video, tap the star in the corner of its thumbnail. Tap it again to remove the bookmark.

Downloaded videos are stored in `/PalmView` on the card. Open **Downloads** from the menu at the top right to play saved videos.

Open **Bookmarks** from the same menu to see bookmarked videos, newest first.

Live streams play the same way, with **Play** only. The player shows how long you have watched instead of a seek bar.

### Playback controls

- **Play/Pause**: 5-way centre or the **Pause** button
- **Volume**: 5-way up and down
- **Seek**: Tap or drag the bar under the video; or use 5-way left and right to seek 10 s
- **Full screen**: Tap the picture to enter full screen; tap again for normal view
- **Video quality**: The 144p/240p toggle at the top right

## Limitations

- Only 144p and 240p are supported. 144p plays fine at the stock clock. 240p plays at half the frame rate (~12 fps), and needs an overclock to keep up even with that. Overclocking is at your own risk.
  - On a TX, warpSpeed settings of BUS 20 and CPU:BUS 4 (260 MHz bus, 520 MHz CPU) work well. Raising the bus further may reset or freeze the device.
  - Set the overclock for PalmView only, not as the System Default for all apps.
  - See [240p](docs/technical.md#240p) for measurements.
- Only H.264 and AAC codecs are supported. YouTube still serves its low-resolution streams in these codecs.
- Age-restricted and members-only videos are not supported.
- Live streams play about 15 s behind live. They cannot be seeked or downloaded.

## Troubleshooting

- **`TLS failed 7/-150 (TLS)`**: the device's date is wrong. Set the current date and time in **Prefs**.

## How it works

- **API.** PalmView identifies itself as the YouTube app for visionOS, and as the iOS YouTube Studio app when it asks for a video's streams. YouTube gives these clients direct stream URLs, so no JavaScript has to run on the Palm.
- **HTTPS.** YouTube requires modern TLS, which Palm OS lacks. [PalmTLS](https://github.com/palmsnipe/palm-tls) brings it to Palm OS (many thanks to its author). Use the PalmTLS attached to the release (0.1.17). Versions from 0.1.3 work, but older ones take up to a second to open each connection, which can interrupt the sound. Its native ARM ChaCha20-Poly1305 decrypts fast enough for video.
- **Streaming.** YouTube serves video and audio as separate streams. Both are buffered in RAM and played as they arrive. Nothing is written to the SD card while streaming.
- **Decoding.** Palm OS 5 runs regular apps in a 68K emulator, which is far too slow for video. H.264 and AAC are decoded in native ARM code with FFmpeg's decoders.
  Frames go straight to screen memory, timed to the sound.
- **Quality adjustment.** When decoding falls behind, the app lowers decoding quality in steps, and raises it again when the CPU has time to spare.
- **Downloads.** Video and audio are downloaded separately, then merged into a standard MP4 file. It plays in the app or in other players, such as CorePlayer.
- **Thumbnails.** Decoded in native ARM code with [TJpgDec](https://elm-chan.org/fsw/tjpgd/) by ChaN.

## Building from source

You need Linux or macOS, with Docker, Node.js, ImageMagick, Clang, autotools, `arm-none-eabi-gcc` with newlib, and Python 3.

```sh
tools/fetch-toolchain.sh
tools/fetch-deps.sh
tools/build-arm-deps.sh
make dist
```

The PRCs are written to `dist/`.

See [docs/technical.md](docs/technical.md) for more details on how PalmView works,
the tests, debugging tools, etc.

## Credits

- [PalmTLS](https://github.com/palmsnipe/palm-tls) brings modern TLS to Palm OS.
- [FFmpeg](https://ffmpeg.org/) decodes H.264 video and AAC audio.
- [TJpgDec](https://elm-chan.org/fsw/tjpgd/) decodes thumbnails.

## License

Copyright (C) 2026 Oleksandr Perepadia

PalmView is licensed under GPL-3.0-or-later. PalmTLS and its HTTP component are GPLv3.
The ARM thumbnail module contains TJpgDec by ChaN (its own permissive
license). The ARM decoder module also contains FFmpeg (LGPL-2.1-or-later, built without GPL
parts), musl's libm (MIT) and parts of newlib.

Downloading from YouTube may break its terms of service.
