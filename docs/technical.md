# PalmView technical notes

- [Source layout](#source-layout)
- [Playback](#playback)
  - [Player](#player)
  - [Streaming](#streaming)
  - [Live streams](#live-streams)
  - [240p](#240p)
  - [Full screen](#full-screen)
- [Native code](#native-code)
  - [ARM modules](#arm-modules)
  - [68K code](#68k-code)
- [Development](#development)
  - [Build](#build)
  - [Host tool](#host-tool)
  - [Tests](#tests)
  - [PalmView Bench](#palmview-bench)
  - [Network log](#network-log)
- [YouTube](#youtube)
  - [API and downloads](#api-and-downloads)
  - [When YouTube changes](#when-youtube-changes)

## Source layout

- `src/core/`: portable C for the Palm and the host. JSON scanning,
  YouTube requests and replies, MP4 merging and streaming, text encodings,
  thumbnails, bookmark records.
- `src/palm/`: the app. `main.c` has the event loop, and each screen has its
  own file (`results.c` for search, bookmarks and channels, `detail.c`,
  `player.c`, `saved.c`), plus `bookmarks.c` (the bookmarks database),
  `net_job.c` (HTTPS), `stream_feed.c` (streaming), `playback.c` (the
  player) and `download.c`.
- `src/arm/`: the native ARM modules. `decoder.c` wraps FFmpeg, `rgb.c`
  converts frames, `sound.c` holds the PCM ring and callback.
- `src/bench/`: PalmView Bench.
- `host/`: the `pview` tool, a Palm OS shim and tests.
- `certs/`: the issuers the app trusts. `google.pem` has Google Trust
  Services' for YouTube, `github.pem` has Sectigo's for the update check on
  api.github.com. Refresh both with `tools/update-certs.sh`.

## Playback

### Player

- A native ARM module (`src/arm/`) runs FFmpeg's H.264 and fixed-point AAC
  decoders. `src/palm/playback.c` drives it.
- The sound played sets the clock, and pictures follow it. The Palm OS
  sound stream calls a native ARM callback on its own thread, with its own
  `r9`. `SoundCallbackEntry` in `src/arm/entry.S` loads the module's GOT
  first.
- Frames are converted to RGB565 straight into the screen's framebuffer.
  144p is scaled up by area, so every video pixel gets the same width.
- A frame that nothing refers to (`nal_ref_idc` 0, most B-frames) is not
  decoded when it would be shown over 50 ms late. That saves a whole
  decode, so the next frames come on time.
- When decoding falls behind with the CPU busy, quality drops a level, and
  it comes back when there is time to spare. Half rate waits until frames
  that are kept come late too. The levels and rules are in `playback.c`.
- The status line shows the frame rate, CPU use, skipped frames (dropped
  before decoding or not drawn), quality, sound gaps, and while streaming
  the download speed.

On a TX, a 25 fps 144p frame takes about 25 ms to decode at full quality
and 19 ms without deblocking.

### Streaming

`src/palm/stream_feed.c` downloads both streams into RAM rings while they
play. Its design comes from how the TX's network behaves:

- **One request at a time.** On the TX, data left unread on one connection
  starves the other: neither its data nor a new handshake gets through. So
  only one request is in flight, and it never asks for more than its ring
  can take.
- **Kept-open connections.** Each new TLS handshake blocks the player: up
  to 0.84 s with PalmTLS 0.1.12, long enough to empty the 0.74 s sound ring,
  and about 0.13 s with 0.1.17. Each stream keeps its connection open
  between requests.
- **Paced reads.** TLS decrypts each 16 KB record in one go. Reading at the
  full 200 KB/s makes too many frames late, so a response is read a little
  faster than the video plays.
- **ChaCha20-Poly1305.** With PalmTLS 0.1.2's AES-GCM, each 16 KB record
  takes about 100 ms to decrypt, and video drops to half rate. The native
  ChaCha20-Poly1305 in PalmTLS 0.1.3 brings the network down to about 3% of
  each second at 144p. PalmTLS lists it first, and YouTube's servers choose it.
- **Never waiting.** Sockets stay non-blocking, and a socket is only read
  when it has data.
- **Long redirects.** YouTube sometimes moves a stream to another server
  with a 302, and its Location is as long as the stream URL. PalmTLS's HTTP
  parser fails a redirect it cannot hold, so the Makefile raises its limits
  (`HTTP_FLAGS`). The parser holds one header line at a time, so
  `net_job.c` picks `X-Head-Seqnum` out of the header bytes itself.

Seeking uses each file's segment index (`sidx`). Video goes back to the
start of the segment, which begins with a keyframe. Sound segments are
10 s long, so the sound before that point is downloaded and dropped.
Switching quality fetches the new video's index first, then seeks the
same way.

A downloaded video has no segment index. Seeking goes back to the last
keyframe before the time asked for, found by reading the sample tables
from the start (`Mp4ReaderSeek`).

### Live streams

YouTube offers live streams in the same formats (itags 160, 133 and 140),
with direct URLs. Instead of a length, each format has `targetDurationSec`:
5 s segments, or 2 s or 1 s for low latency. Segments are numbered.
`&sq=N` fetches one. Each response's `X-Head-Seqnum` header gives the
newest number.

- **Self-contained segments.** Each segment is `ftyp`, `moov`, `emsg`,
  `moof`, `mdat`, and video starts with a keyframe. The feed writes a
  stream's segments one after another into its ring. `Mp4Stream` reads
  only the first `moov` and skips the rest.
- **64-bit times.** `tfdt` counts from the stream's start, at 90 kHz for
  video. That passes 32 bits after 13 hours. Each stream counts from its
  first fragment instead. Both start at the same segment, so the two
  first times are a few ms apart.
- **Starting.** A one-byte request (`range=0-0`, no `sq`) gives the newest
  number. Playback starts 15 s before it.
- **HTTP 403.** PalmView asks for fresh audio and video links and keeps
  the buffered samples. If YouTube refuses the same segment again,
  playback stops. The log shows `live links refreshed` on success.
- **Never ask early.** A request for a segment that is not out yet is held
  for up to 7.5 s, then answered with 204. That would hold up the other
  stream, so the feed asks for the next segment only a segment's time
  after the newest number last changed.
- **Whole segments.** A range past a segment's end never completes: the
  server states a longer length than it sends. So a segment is fetched
  whole, once its ring has room for 1.25 times the largest so far. After
  a dropped connection, the rest up to the stated `Content-Length` is
  fetched in ranges that fit.
- **Waiting for room.** A segment can still be larger than the room left.
  Its response then waits for the player. If the other stream runs low
  meanwhile, the player could stop taking from both. So the response is
  cut, to be finished later with ranges.
- **Full rings.** The player starts with 3 s buffered, or with full rings.
  Only the feed knows when a ring has no room for its next request, so the
  player asks it (`StreamFeedFull`). With a rule of its own, the player
  could wait forever for data the feed will not ask for.
- **The end.** With no new segment for 60 s, the stream ends after its
  last whole segment.

Live streams have no duration and do not seek. `maxDvrDurationSec` says
the last 12 hours stay available, so seeking back could be added. The
URLs expire after about 6 hours (`expiresInSeconds`). After that the
player stops with a message.

### 240p

240p has 2.8 times the pixels of 144p. It always plays at the lowest
quality level: no deblocking and no frames that nothing refers to. That is
12 fps for a 25 fps video.

Measured on a TX with PalmView Bench (240p, first 20 s, every frame with deblocking)
and while streaming:

| CPU | Bus | Cache miss | Bench | Streaming at the lowest level |
| --- | --- | --- | --- | --- |
| 312 MHz | 208 MHz | 460 ns | 16.5 fps | about 7.5 fps, choppy in busy scenes |
| 520 MHz | 208 MHz | 450 ns | 19.5 fps | about 11 fps |
| 520 MHz | 260 MHz | 360 ns | 23.3 fps | 11.9 fps, CPU 40-70% |

The last row is warpSpeed at BUS 20 and CPU:BUS 4. Above BUS 20, the TX
tested reset or froze at random. A 67% faster CPU decodes only 18% faster,
while a 25% faster bus cuts every cache miss by a fifth. Prefetching with
`PLD` did not help.

The decoder needs about 2.3 MB for 240p, more than the largest free block
of a TX's heap. It takes the rest from smaller blocks. Without enough
memory, PalmView streams 144p instead.

The player shrinks 240p to 319x180 by averaging. Taking the nearest pixel
drops every fourth row and column, so edges come out jagged and flicker.

### Full screen

Full screen draws the picture turned a quarter clockwise into the portrait
screen. The TX's own landscape mode cannot be used: in it, the display
bitmap moves to a separate 480x320 copy, which the OS puts on the screen
only when it draws there itself. Bench's Screen test shows this.

Writing a turned row pixel by pixel down a screen column is slow: 144p fell
to half rate. The converter takes 16 rows at a time through a buffer in
the cache, then writes them along the screen rows.

## Native code

### ARM modules

- Code is position-independent: every global and every call to another
  file goes through the GOT (`-fPIC -msingle-pic-base -mlong-calls`).
- `tools/armlink.py` splits the code into resources under 64 KB. They run
  in place and are never modified, and the build fails if any code would
  need patching. `src/palm/arm_module.c` copies the GOT and data into one
  heap block and applies the fixups.
- The decoder module starts at resource 1000, the thumbnail module at
  1100.
- Code targets ARMv5T without `ldrd`/`strd`. Those need 8-byte alignment,
  and Palm OS only guarantees 4 bytes for resources.
- `tools/patch-ffmpeg.py` limits FFmpeg to 8-bit H.264. That halves the
  code to 1.2 MB and cuts BSS from 1.9 MB to 178 KB.

### 68K code

68K code runs PC-relative with a 32 KB reach, and the app is larger than
that. `tools/m68k-veneers.py` gives each object an absolute-jump veneer
for every function it calls in another file. So only a single file must
stay under 32 KB. The link fails if any function starts at an odd address,
since the 68000 cannot run code there.

Each code resource must stay under 65,000 bytes, so the code is split in
two. `src/palm/linker.lkr` lists the files for code 2. At launch, the
startup code fixes up the absolute addresses in both, using the `Rloc`
table from `tools/m68k-relocs.py`. Globals are not available: keep state
on the heap.

## Development

### Build

Besides the tools in the README, the host tool needs OpenSSL headers.

The ARM modules need `arm-none-eabi-gcc` with newlib (Arch:
`arm-none-eabi-gcc arm-none-eabi-newlib`; Debian/Ubuntu:
`gcc-arm-none-eabi libnewlib-arm-none-eabi`).

`fetch-toolchain.sh` needs Docker. If your user is not in the `docker`
group, run it from a `newgrp docker` shell. You can also build
[palm-toolchain](https://github.com/palmsnipe/palm-toolchain) from source
and set `PALM_TOOLCHAIN_ROOT`.

`fetch-toolchain.sh` pulls a fixed image by its digest. To update it, set
`PALM_TOOLCHAIN_IMAGE` to the new image, run both fetch scripts again, then
put the new digest into the script.

`make` builds a debug PRC in `build/debug/`, and `make dist` puts the
release PRCs in `dist/`.

### Host tool

`make host` builds `build/host/pview`. It uses the same request and
parsing code as the Palm app, with OpenSSL instead of PalmTLS:

```sh
build/host/pview search "palm tx"
build/host/pview info jNQXAC9IVRw
build/host/pview get jNQXAC9IVRw testdata/media
host/tests/compare-merge.sh build/host/pview testdata/media jNQXAC9IVRw
build/host/pview live LIVE_ID testdata/live 10
```

`pview live` saves the last segments of a live stream. Each stream goes
in one file, its segments in a row, for the live tests.

`compare-merge.sh` checks every packet and the decoded output of the merge
against ffmpeg's.

### Tests

```sh
make test             # JSON, MP4 streams, the stream feed, RGB565
make test-arm         # ARM modules in an emulator, against the host build
make test-playback    # player timing against a simulated clock and network
```

`make test-arm` runs the packaged modules in a PXA270 emulator (Unicorn),
loaded at deliberately awkward addresses. It also calls the sound callback
the way Palm OS does: on another stack, with a foreign `r9`.

To see where ARM time goes, profile by function:

```sh
deps/venv/bin/python host/tests/arm_emulate.py build/arm/res VIDEO.mp4 \
    --seconds 5 --profile build/arm/pass2.map
```

`build/host/playback_sim` tries other decode speeds, network speeds and
outages:

```sh
build/host/playback_sim FILE [LOAD] [--seek AT TO]...
build/host/playback_sim --stream testdata/media/ID.video.mp4 \
    testdata/media/ID.audio.mp4 30 [OUTAGE_AT SECONDS] [--seek AT TO]...
build/host/playback_sim --live testdata/live/ID.live.video.mp4 \
    testdata/live/ID.live.audio.mp4 30
```

`build/host/feed_test --live` runs the feed against a fake live server.
It puts out a segment every few seconds, holds early requests, drops
connections and goes quiet for a while, then ends the stream. The fake
player follows the player's buffering rule (`StreamsBuffered`, copied from
`playback.c`), so a feed that leaves it waiting forever fails.

### PalmView Bench

`dist/PalmViewBench.prc` measures the decoder on files PalmView saved:

- **Info** shows the CPU and heap, and times arithmetic and memory access.
  Run it at two clock speeds to see what waits for memory.
- **Run** decodes the first 20 seconds of the chosen file and shows decode
  speed, memory and checksums. The checksums must match
  `build/host/bench FILE 20 MODE` on the PC (MODE 0 = full,
  1 = no deblocking, 2 = skip B-frames).
- **Screen test** draws straight into the display bitmap in landscape and
  lists its size and address in each orientation.

### Network log

PalmView can send a log of network and playback events over UDP to a
computer on the same network. Add a line to `client.txt` on the card:

```
log=192.168.2.10:5140
```

Then listen on that computer, for example with `nc -klu 5140`:

```
41.230 v get 1048576-5242879 of 2600000
41.410 v dns 20 ms
41.520 v connect 110 ms
42.880 v tls 1360 ms
45.100 play at 30120 ms, buffer 17800 + 18000 ms
```

Without a `log=` line nothing is sent.

## YouTube

### API and downloads

- Search, video info and channel videos use YouTube's own API
  (`/youtubei/v1/search`, `/player` and `/browse`).
- PalmView uses `IOS_PRODUCER` for recorded videos because some
  [visionOS streams return HTTP 403](https://github.com/TeamNewPipe/NewPipe/issues/13824)
  past the first MiB. Playback and downloads use the same user agent as
  the player request.
- Browsing and known live streams use `VISIONOS`. If `IOS_PRODUCER` returns
  no playable formats, PalmView asks `VISIONOS` once. This also handles
  live streams opened from bookmarks.
- A channel's screen shows 15 videos per page, so it never uses more memory
  than search results. Replies list about 30 videos, so each makes two pages.
- Channel tokens reach about 4.2 KB. The buffers for that large a request are
  allocated only while a page loads, when no thumbnails are in memory. The
  saved tokens stop at 12 replies, about 350 videos.
- Videos are itag 160 (256x144 H.264) or itag 133 (426x240), with itag
  140 (AAC-LC) for sound. Downloads fetch them in 4 MB ranges.
- YouTube serves the two streams as separate fragmented MP4 files.
  `src/core/mp4_merge.c` rebuilds them into one regular MP4, with the moov
  box first. Its packets match `ffmpeg -c copy` output exactly.

### Bookmarks

- Bookmarks live in a database in handheld memory, `PalmView Bookmarks`,
  one record per video, newest first. HotSync backs it up, and deleting the
  app deletes it too.
- A record keeps the video's ID, title, channel, channel ID and length as
  UTF-8 (`src/core/bookmark.c`), then the thumbnail's JPEG. Titles still
  read right after CJKOS is turned on or off.
- The thumbnail is saved with the bookmark if it was loaded, or later when
  the list downloads it. It is written once and never replaced.
- The bookmarks show 20 to a page, like search results. Their screen is
  read without the network. Stored thumbnails are decoded one per pass of
  the event loop, so the list stays responsive.
- Missing thumbnails download only while PalmView has the network open,
  after a search or a video's details. Bookmarks never connect on their
  own, so no connection dialog shows.
- A channel opened from a bookmarked video keeps the bookmarks in memory
  under it, as the search results are kept under both.

### When YouTube changes

YouTube changes its API from time to time, and videos may stop working.
To change either client, edit `/PalmView/client.txt` on the card and restart
PalmView. Unspecified fields keep their defaults. Lines starting with `#`
and unknown keys are ignored.

These settings control browsing, live streams and the fallback for videos.

```
name=VISIONOS
version=1.02
nameId=101
userAgent=Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15
deviceMake=Apple
deviceModel=RealityDevice17,1
osName=visionOS
osVersion=26.5.23O471
```

The `player.` settings control playback and downloads of recorded videos.

```
player.name=IOS_PRODUCER
player.version=0.147.945
player.nameId=92
player.userAgent=com.google.ios.youtubeproducer/0.147.945 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)
player.deviceMake=Apple
player.deviceModel=iPhone16,2
player.osName=iPhone
player.osVersion=18.3.2.22D82
```

Good values come from yt-dlp's `INNERTUBE_CLIENTS` in
`yt_dlp/extractor/youtube/_base.py`. Pick a client with
`'REQUIRE_JS_PLAYER': False` and no required GVS PO token. `nameId` is its
`INNERTUBE_CONTEXT_CLIENT_NAME`.

If YouTube says "Sign in to confirm you're not a bot", try again, or use
**Options > Reset YouTube ID**.
