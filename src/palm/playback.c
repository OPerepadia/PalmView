/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "playback.h"

#include "decoder.h"
#include "stream_feed.h"

#define SAMPLE_CAPACITY 65536UL
/* Left in the dynamic heap for the OS and the UI. */
#define HEAP_RESERVE (256UL * 1024)
/* 144p video with three queued frames, AAC and the sound ring peak near
 * 1.55 MB. Without sound, 1.1 MB is enough. */
#define ARENA_LIMIT (1792UL * 1024)
#define ARENA_MINIMUM (1152UL * 1024)
/* Below this, 144p tops up its heap from other chunks. */
#define ARENA_WANTED (1664UL * 1024)
#define QUEUE_DEPTH 3
/* Frames bigger than 144p are large. 240p peaks near 2.07 MB with two
 * queued frames, at the lowest level, which is all a Palm TX keeps up
 * with. Large video takes the largest chunk less LARGE_RESERVE, and the
 * rest of LARGE_HEAP from up to EXTRA_BLOCKS other chunks, since the
 * heap's free space is often in pieces. */
#define LARGE_PIXELS (256UL * 144UL)
#define LARGE_HEAP (2304UL * 1024)
#define LARGE_RESERVE (64UL * 1024)
#define EXTRA_MINIMUM (64UL * 1024)
#define LARGE_QUEUE_DEPTH 2
#define SHARP_PERCENT 125

/* 0.74 s at 44.1 kHz, enough to cover a slow keyframe; half that if memory
 * is short. The callback asks for SOUND_BUFFER_FRAMES at a time; one AAC
 * packet is at most MAX_PACKET_FRAMES. */
#define SOUND_RING_FRAMES 32768UL
#define SOUND_RING_MINIMUM 16384UL
#define SOUND_BUFFER_FRAMES 2048UL
#define MAX_PACKET_FRAMES 2048UL
#define SOUND_PREFILL_FRAMES 8192UL

/* A frame shown later than LATE_MS counts as late. Frames nothing refers
 * to that would be that late are not decoded at all, and frames later
 * than SKIP_MS are not drawn, but never more than MAX_SKIPPED of the two
 * in a row. */
#define LATE_MS 50
#define SKIP_MS 120
#define MAX_SKIPPED 4
/* Without sound, the clock waits for video further behind than this. With
 * sound, video skips to the next keyframe instead. */
#define RESYNC_MS 1000
#define CATCH_UP_MS 1500
#define CATCH_UP_SAMPLES_PER_STEP 64
/* The clock follows the sound gently, and jumps when far off. */
#define CLOCK_SNAP_MS 300
/* A second is late when over a tenth of its frames, and at least
 * MIN_LATE_FRAMES, are late. Quality drops a level after a late second
 * with decoding keeping the CPU BUSY_CPU_PERCENT busy; late frames with
 * time to spare come from stalls that lower quality would not fix. Half
 * rate looks much worse than an odd late second, so dropping to it takes
 * two such seconds in a row, with late frames beyond the ones dropped
 * before decoding. Quality goes up a level after CALM_WINDOWS
 * calm seconds in a row: below CALM_CPU_PERCENT, and not late. If it drops
 * again within LEVEL_HOLD_SECONDS, twice as many are needed. */
#define MIN_LATE_FRAMES 3
#define BUSY_CPU_PERCENT 80
#define CALM_WINDOWS 3
#define MAX_CALM_WINDOWS 12
#define CALM_CPU_PERCENT 70
#define LEVEL_HOLD_SECONDS 10
/* 144p starts at level 2, where a TX usually settles. The first seconds
 * after a start are late at any level, so they keep it. */
#define START_LEVEL 2
#define START_SETTLE_WINDOWS 5
/* PlaybackStep keeps working this long unless an event is waiting: each
 * turn of the event loop costs time under PACE. */
#define STEP_SLICE_MS 50

/* Streaming. The rings share what memory is left, by bitrate, keeping
 * STREAM_RESERVE for TLS and the OS. A ring holds at least a keyframe. */
#define STREAM_BUFFER_LIMIT (512UL * 1024)
#define STREAM_RESERVE (320UL * 1024)
#define STREAM_RING_MINIMUM (48UL * 1024)
/* Playback starts with this much of both streams in. When either runs
 * dry, the clock waits until both have RESUME_BUFFER_MS, or full rings. */
#define START_BUFFER_MS 3000UL
#define RESUME_BUFFER_MS 5000UL
#define SOUND_LOW_FRAMES 8192UL
/* How often the network is served while playing, and while paused. */
#define FEED_INTERVAL_MS 20
#define PAUSED_WAIT_MS 100

/* Quality levels: no deblocking in frames nothing references, then none
 * at all, then those frames are not decoded at all (half the frame rate
 * on most YouTube videos). */
static const UInt32 kLevelFlags[PLAYBACK_LEVELS] = {
    0,
    DEC_SKIP_DEBLOCK_NONREF,
    DEC_SKIP_DEBLOCK,
    DEC_SKIP_DEBLOCK | DEC_SKIP_NONREF
};

/* Time */

static UInt32 TicksToMs(UInt32 ticks)
{
    UInt32 perSecond = SysTicksPerSecond();
    return ticks / perSecond * 1000UL + ticks % perSecond * 1000UL / perSecond;
}

static UInt32 MsToTicks(UInt32 ms)
{
    UInt32 perSecond = SysTicksPerSecond();
    return ms / 1000UL * perSecond + ms % 1000UL * perSecond / 1000UL;
}

static UInt32 ScaleToMs(UInt32 value, UInt32 scale)
{
    return value / scale * 1000UL + value % scale * 1000UL / scale;
}

static UInt32 MsToScale(UInt32 ms, UInt32 scale)
{
    return ms / 1000UL * scale + ms % 1000UL * scale / 1000UL;
}

static UInt32 FrameMs(const Playback *p, UInt32 pts)
{
    return pts > p->firstPts ? ScaleToMs(pts - p->firstPts, p->timescale) : 0;
}

static UInt32 RawClockMs(const Playback *p)
{
    return TicksToMs(TimGetTicks() - p->clockBase);
}

static UInt32 VideoMs(const Playback *p)
{
    Int32 ms;
    if (!p->playing || !p->started || p->buffering) return p->pausedMs;
    ms = (Int32)RawClockMs(p) + p->clockOffsetMs;
    return ms > 0 ? (UInt32)ms : 0;
}

static void SetClock(Playback *p, UInt32 ms)
{
    p->clockBase = TimGetTicks();
    p->clockOffsetMs = (Int32)ms;
}

/* ARM calls */

static Int32 Call(Playback *p, UInt32 command, UInt32 a0, UInt32 a1, UInt32 a2,
                  UInt32 a3)
{
    UInt32 args[4];
    args[0] = a0;
    args[1] = a1;
    args[2] = a2;
    args[3] = a3;
    return ArmModuleCall(&p->module, command, args, 4);
}

static void ReadQueue(Playback *p)
{
    p->queued = p->module.callP->out[0];
    p->frontPts = p->module.callP->out[1];
}

static void ReadSound(Playback *p)
{
    p->soundBuffered = p->module.callP->out[0];
    p->soundPlayed = p->module.callP->out[1];
    p->soundUnderruns = p->module.callP->out[2];
    p->soundLastRequest = p->module.callP->out[3];
    p->decoderRate = p->module.callP->out[4];
}

static Boolean ReadSample(Playback *p, const Mp4Sample *s)
{
    if (s->size + DEC_PADDING > SAMPLE_CAPACITY ||
        StoreMp4Read((void *)p->file, s->offset, p->sampleP, s->size) != errNone)
        return false;
    MemSet(p->sampleP + s->size, DEC_PADDING, 0);
    return true;
}

enum { sampleReady = 0, sampleWait, sampleEnd, sampleFailed };

/* The next sample of a track, in sampleP. Files skip reading it without
 * data; streams copy every sample out. */
static UInt16 NextSample(Playback *p, UInt16 track, Mp4Sample *sP, Boolean data)
{
    UInt16 result;
    if (p->feedP == 0) {
        if (!Mp4ReaderNext(p->readerP, track == STREAM_FEED_VIDEO
                ? &p->readerP->video : &p->readerP->audio, sP))
            return sampleEnd;
        return !data || ReadSample(p, sP) ? sampleReady : sampleFailed;
    }
    result = Mp4StreamNext(&p->streams[track], sP, p->sampleP,
        SAMPLE_CAPACITY - DEC_PADDING);
    if (result == mp4StreamSample) {
        MemSet(p->sampleP + sP->size, DEC_PADDING, 0);
        return sampleReady;
    }
    if (result == mp4StreamWait) return sampleWait;
    if (result == mp4StreamEnd) return sampleEnd;
    p->errorP = "The stream could not be read.";
    return sampleFailed;
}

/* Sound */

static Boolean FeedSound(Playback *p);

/* Failing here leaves the video playing without sound. */
static void OpenSound(Playback *p)
{
    Mp4ReadTrack *t = &p->readerP->audio;
    SndStreamBufferCallback callbackP;
    void *ringP;
    UInt32 channels;
    p->soundError = 0;
    if (!t->present || t->configLength == 0) {
        p->soundError = "the file has no AAC audio.";
        return;
    }
    MemMove(p->sampleP, t->config, t->configLength);
    if (Call(p, armCmdAudioOpen, (UInt32)p->sampleP, t->configLength, 0, 0) != 0) {
        p->soundError = "the audio decoder did not start.";
        return;
    }
    p->ringFrames = SOUND_RING_FRAMES;
    while (Call(p, armCmdSoundOpen, p->ringFrames, t->sampleRate, 0, 0) != 0) {
        p->ringFrames /= 2;
        if (p->ringFrames < SOUND_RING_MINIMUM) {
            p->soundError = "not enough memory.";
            return;
        }
    }
    callbackP = (SndStreamBufferCallback)p->module.callP->out[0];
    ringP = (void *)p->module.callP->out[1];
    channels = p->module.callP->out[2];
    p->sampleRate = p->module.callP->out[3];
    p->ringOpen = true;
    /* The file's rate can differ from the decoder's (HE-AAC without SBR
     * plays at half rate), so decode a packet first. */
    while (p->decoderRate == 0 && FeedSound(p)) {}
    if (p->decoderRate != 0) p->sampleRate = p->decoderRate;
    if (p->sampleRate == 0 ||
        SndStreamCreate(&p->stream, sndOutput, p->sampleRate, sndInt16Little,
            channels == 1 ? sndMono : sndStereo, callbackP, ringP,
            SOUND_BUFFER_FRAMES, true) != errNone) {
        p->soundError = "the sound output did not open.";
        p->ringOpen = false;
        return;
    }
    SndStreamSetVolume(p->stream, p->gain);
    p->soundOn = true;
}

static void CloseSound(Playback *p)
{
    p->ringOpen = false;
    if (!p->soundOn) return;
    SndStreamStop(p->stream);
    SndStreamDelete(p->stream);
    p->soundOn = false;
    p->soundStarted = false;
}

/* Decodes one AAC packet when the ring has room. Returns true if it did
 * any work. */
static Boolean FeedSound(Playback *p)
{
    UInt32 start;
    UInt16 result;
    Mp4Sample s;
    if (!p->ringOpen || p->soundInputEnded ||
        p->soundBuffered + MAX_PACKET_FRAMES > p->ringFrames)
        return false;
    start = TimGetTicks();
    result = NextSample(p, STREAM_FEED_AUDIO, &s, true);
    p->audioWaiting = result == sampleWait;
    if (result == sampleWait) return false;
    /* After a seek, sound starts where the video does. */
    if (result == sampleReady &&
        ScaleToMs(s.dts, p->readerP->audio.timescale) < p->seekMs)
        return true;
    if (result == sampleEnd) {
        p->soundInputEnded = true;
        Call(p, armCmdSoundEnd, 0, 0, 0, 0);
        return true;
    }
    if (result != sampleReady ||
        Call(p, armCmdSoundFeed, (UInt32)p->sampleP, s.size, 0, 0) < 0)
        p->audioErrors++;
    else
        ReadSound(p);
    p->windowBusy += TimGetTicks() - start;
    return true;
}

/* Moves the clock toward the sound actually played. The OS asks for the
 * next buffer as it starts playing the last one, so that one is not heard
 * yet. */
static void FollowSound(Playback *p)
{
    UInt32 played, audioMs;
    Int32 diff;
    Call(p, armCmdSoundState, 0, 0, 0, 0);
    ReadSound(p);
    if (p->soundPlayed == p->lastPlayed) return;
    p->lastPlayed = p->soundPlayed;
    if (p->soundLastRequest > p->latencyFrames) p->latencyFrames = p->soundLastRequest;
    played = p->soundPlayed > p->latencyFrames ? p->soundPlayed - p->latencyFrames : 0;
    audioMs = p->seekMs + ScaleToMs(played, p->sampleRate);
    diff = (Int32)audioMs - (Int32)VideoMs(p);
    if (diff > CLOCK_SNAP_MS || diff < -CLOCK_SNAP_MS) p->clockOffsetMs += diff;
    else p->clockOffsetMs += diff / 4;
}

/* Decoders */

/* The decoder's heap: the largest free chunk, less a reserve. large: the
 * video will need LARGE_HEAP. */
static const Char *AllocateArena(Playback *p, Boolean large)
{
    UInt32 freeBytes = 0, maxChunk = 0, arenaSize;
    UInt32 reserve = large ? LARGE_RESERVE : HEAP_RESERVE;
    UInt32 limit = large ? LARGE_HEAP : ARENA_LIMIT;
    MemHeapFreeBytes(0, &freeBytes, &maxChunk);
    p->heapFree = freeBytes;
    p->heapChunk = maxChunk;
    arenaSize = maxChunk > reserve ? maxChunk - reserve : 0;
    if (arenaSize > limit) arenaSize = limit;
    if (arenaSize < ARENA_MINIMUM)
        return "Not enough free memory. Close other apps and try again.";
    p->arenaP = (UInt8 *)ArmLargeAlloc(arenaSize);
    if (p->arenaP == 0) return "Not enough free memory.";
    p->arenaSize = arenaSize;
    if (Call(p, armCmdInit, (UInt32)p->arenaP, arenaSize,
            (UInt32)p->module.stackP, ARM_STACK_SIZE) != 0 ||
        p->module.callP->out[0] != ARM_MODULE_VERSION)
        return "The decoder did not start.";
    return 0;
}

static void FreeExtra(Playback *p)
{
    while (p->extraCount > 0) MemPtrFree(p->extraP[--p->extraCount]);
    p->extraSize = 0;
}

/* Adds blocks to the decoder's heap, each from the largest free chunk,
 * until it reaches target. */
static Boolean AddExtra(Playback *p, UInt32 target)
{
    while (p->arenaSize + p->extraSize < target && p->extraCount < EXTRA_BLOCKS) {
        UInt32 freeBytes = 0, maxChunk = 0;
        UInt32 need = target - p->arenaSize - p->extraSize;
        UInt32 size = need, minimum = need < EXTRA_MINIMUM ? need : EXTRA_MINIMUM;
        UInt8 *blockP;
        MemHeapFreeBytes(0, &freeBytes, &maxChunk);
        if (size > maxChunk) size = maxChunk;
        if (size < minimum) return false;
        /* The largest chunk may be a few bytes short of maxChunk. */
        while ((blockP = (UInt8 *)ArmLargeAlloc(size)) == 0) {
            size -= size / 16;
            if (size < minimum) return false;
        }
        p->extraP[p->extraCount++] = blockP;
        p->extraSize += size;
        Call(p, armCmdHeapAdd, (UInt32)blockP, size, 0, 0);
    }
    return p->arenaSize + p->extraSize >= target;
}

/* Brings the decoder's heap up to LARGE_HEAP. A saved file is only known
 * to be large once the arena is made: while the heap is still empty, the
 * arena is made again, larger. */
static const Char *AddLargeHeap(Playback *p)
{
    const Char *errorP;
    if (p->arenaSize + p->extraSize >= LARGE_HEAP) return 0;
    if (!AddExtra(p, LARGE_HEAP) && !p->decoderOpen && !p->ringOpen) {
        FreeExtra(p);
        MemPtrFree(p->arenaP);
        p->arenaP = 0;
        errorP = AllocateArena(p, true);
        if (errorP != 0) return errorP;
        AddExtra(p, LARGE_HEAP);
    }
    if (p->arenaSize + p->extraSize < LARGE_HEAP)
        return "Not enough free memory for this video.";
    return 0;
}

/* Streams fill in the reader's tracks themselves. */
static const Char *OpenReader(Playback *p)
{
    return Mp4ReaderOpen(p->readerP, StoreMp4Read, (void *)p->file,
        p->fileSize) == mp4MergeOk ? 0 : "This is not an MP4 file PalmView can read.";
}

static const Char *StartDecoders(Playback *p)
{
    Mp4ReadTrack *t = &p->readerP->video;
    const Char *errorP;
    if (!t->present || t->configLength == 0 || t->timescale == 0)
        return "The file has no H.264 video.";
    p->large = (UInt32)t->width * t->height > LARGE_PIXELS;
    if (p->large) {
        errorP = AddLargeHeap(p);
        if (errorP != 0) return errorP;
    }
    p->queueDepth = p->large ? LARGE_QUEUE_DEPTH : QUEUE_DEPTH;
    p->bestLevel = p->large ? PLAYBACK_LEVELS - 1 : 0;
    if (p->level < p->bestLevel) p->level = p->bestLevel;
    MemMove(p->sampleP, t->config, t->configLength);
    if (Call(p, armCmdVideoOpen, (UInt32)p->sampleP, t->configLength,
            p->queueDepth, 0) != 0)
        return "The video decoder did not start.";
    /* avcC's lengthSizeMinusOne */
    p->nalLengthSize = t->configLength >= 5 ? (t->config[4] & 3) + 1 : 0;
    p->decoderOpen = true;
    p->timescale = t->timescale;
    p->started = false;
    p->ended = false;
    p->pausedMs = p->seekMs;
    p->queued = 0;
    p->draining = false;
    p->inputEnded = false;
    p->catchingUp = false;
    p->decodeMs = 0;
    p->skippedInRow = 0;
    p->settleWindows = 0;
    p->soundInputEnded = false;
    p->soundBuffered = 0;
    p->soundPlayed = 0;
    p->lastPlayed = 0;
    p->latencyFrames = 0;
    p->decoderRate = 0;
    p->ringOpen = false;
    OpenSound(p);
    return 0;
}

/* A seek keeps the level: the video is the same. */
static void ResetLevel(Playback *p)
{
    p->level = p->bestLevel > START_LEVEL ? p->bestLevel : START_LEVEL;
    p->calmWindows = 0;
    p->calmNeeded = CALM_WINDOWS;
    p->strained = false;
    p->lastLevelDown = 0;
}

static void StopDecoders(Playback *p)
{
    /* The callback reads the ring that armCmdClose frees. */
    CloseSound(p);
    if (p->decoderOpen) Call(p, armCmdClose, 0, 0, 0, 0);
    p->decoderOpen = false;
    p->ringOpen = false;
}

/* large: the stream will need LARGE_HEAP, from the start. */
static const Char *LoadDecoder(Playback *p, Boolean large)
{
    const Char *errorP;
    p->readerP = (Mp4Reader *)MemPtrNew(sizeof(Mp4Reader));
    p->sampleP = (UInt8 *)ArmLargeAlloc(SAMPLE_CAPACITY);
    if (p->readerP == 0 || p->sampleP == 0) return "Out of memory.";
    MemSet(p->readerP, sizeof(Mp4Reader), 0);
    if (ArmModuleLoad(&p->module, ARM_DECODER_ID, ARM_STACK_SIZE) != errNone)
        return "Could not load the decoder.";
    p->moduleLoaded = true;
    errorP = AllocateArena(p, large);
    if (errorP != 0) return errorP;
    if (large) return AddLargeHeap(p);
    AddExtra(p, ARENA_WANTED);
    return 0;
}

const Char *PlaybackOpen(Playback *p, const Char *pathP)
{
    const Char *errorP;
    MemSet(p, sizeof(*p), 0);
    if (StoreOpenVolume(&p->volume) != errNone) return "No memory card found.";
    if (StoreOpenRead(p->volume, pathP, &p->file, &p->fileSize) != errNone)
        return "Could not open the file.";
    p->fileOpen = true;
    errorP = LoadDecoder(p, false);
    ResetLevel(p);
    if (errorP == 0) errorP = OpenReader(p);
    return errorP != 0 ? errorP : StartDecoders(p);
}

/* Streams */

static UInt16 FindSegment(const Playback *p, UInt32 ms);
static UInt32 SeekSegment(Playback *p, UInt16 video);

static void OpenStreams(Playback *p)
{
    UInt16 i;
    for (i = 0; i < 2; i++) {
        Mp4StreamClose(&p->streams[i]);
        if (Mp4StreamOpen(&p->streams[i], p->ringsP[i],
                p->ringSizes[i], StreamFeedLength(p->feedP, i),
                i == STREAM_FEED_VIDEO ? &p->readerP->video
                    : &p->readerP->audio) != mp4MergeOk)
            p->errorP = "Out of memory.";
    }
    p->buffering = false;
    p->videoWaiting = false;
    p->audioWaiting = false;
    p->seekMs = 0;
    p->audioFrom = 0;
    ResetLevel(p);
    StreamFeedStart(p->feedP, &p->streams[STREAM_FEED_VIDEO],
        &p->streams[STREAM_FEED_AUDIO], p->startMs != 0);
}

/* Shares the memory left between the two rings, by bitrate. */
static const Char *AllocateRings(Playback *p)
{
    UInt32 freeBytes = 0, maxChunk = 0, budget, total;
    UInt16 i;
    MemHeapFreeBytes(0, &freeBytes, &maxChunk);
    budget = freeBytes > STREAM_RESERVE ? freeBytes - STREAM_RESERVE : 0;
    if (budget > STREAM_BUFFER_LIMIT) budget = STREAM_BUFFER_LIMIT;
    total = StreamFeedRate(p->feedP, STREAM_FEED_VIDEO) +
        StreamFeedRate(p->feedP, STREAM_FEED_AUDIO) + 1;
    for (i = 0; i < 2; i++) {
        UInt32 size = budget / 1024 * StreamFeedRate(p->feedP, i) / total * 1024;
        if (size < STREAM_RING_MINIMUM) size = STREAM_RING_MINIMUM;
        while ((p->ringsP[i] = (UInt8 *)ArmLargeAlloc(size)) == 0) {
            size -= size / 4;
            if (size < STREAM_RING_MINIMUM)
                return "Not enough free memory to stream. Close other apps "
                    "and try again.";
        }
        p->ringSizes[i] = size;
    }
    return 0;
}

const Char *PlaybackOpenStream(Playback *p, struct StreamFeed *feedP,
                               Boolean large, UInt32 startMs)
{
    const Char *errorP;
    MemSet(p, sizeof(*p), 0);
    p->feedP = feedP;
    /* Live streams always start near the newest segment. */
    if (StreamFeedLive(feedP)) startMs = 0;
    p->startMs = startMs;
    p->pausedMs = startMs;
    errorP = LoadDecoder(p, large);
    if (errorP == 0) errorP = AllocateRings(p);
    if (errorP == 0) OpenStreams(p);
    return errorP != 0 ? errorP : p->errorP;
}

static void CloseStreams(Playback *p)
{
    UInt16 i;
    if (p->feedP == 0) return;
    StreamFeedStop(p->feedP);
    for (i = 0; i < 2; i++) {
        Mp4StreamClose(&p->streams[i]);
        if (p->ringsP[i] != 0) MemPtrFree(p->ringsP[i]);
    }
}

/* Sound that a seek will drop does not count. */
UInt32 PlaybackBufferedMs(const Playback *p, UInt16 track)
{
    const Mp4Stream *s = &p->streams[track];
    UInt32 perSecond, from = s->readOffset, buffered;
    if (p->feedP == 0 || Mp4StreamReceived(s)) return 0xFFFFFFFFUL;
    if (!s->ready || s->trackP->timescale == 0) return 0;
    if (track == STREAM_FEED_AUDIO && p->audioFrom > from) from = p->audioFrom;
    buffered = s->writeOffset > from ? s->writeOffset - from : 0;
    perSecond = StreamFeedRate(p->feedP, track) + 1;
    return buffered / perSecond * 1000UL + buffered % perSecond * 1000UL / perSecond;
}

/* Both streams have ms of playback in, or as much as their rings hold. A
 * ring counts as full once the feed stops asking for more: after a seek,
 * sound before the start fills it until the decoders run. */
static Boolean StreamsBuffered(const Playback *p, UInt32 ms)
{
    UInt16 i;
    for (i = 0; i < 2; i++) {
        if (!p->streams[i].ready) return false;
        if (PlaybackBufferedMs(p, i) < ms && !StreamFeedFull(p->feedP, i))
            return false;
    }
    return true;
}

void PlaybackClose(Playback *p)
{
    CloseStreams(p);
    if (p->moduleLoaded) {
        StopDecoders(p);
        ArmModuleUnload(&p->module);
    }
    if (p->arenaP != 0) MemPtrFree(p->arenaP);
    FreeExtra(p);
    if (p->fileOpen) VFSFileClose(p->file);
    if (p->readerP != 0) MemPtrFree(p->readerP);
    if (p->sampleP != 0) MemPtrFree(p->sampleP);
    MemSet(p, sizeof(*p), 0);
}

/* Screen */

/* Fits the picture into the area, keeping its shape. Streams only know
 * its size once they start. */
/* Turned, the picture's width runs down the area. A picture that fits at
 * 1:1 and would grow by less than SHARP_PERCENT stays 1:1, sharp. */
static void FitVideo(Playback *p)
{
    UInt32 areaW = p->turned ? p->areaH : p->areaW;
    UInt32 areaH = p->turned ? p->areaW : p->areaH;
    UInt32 videoW = p->readerP->video.width, videoH = p->readerP->video.height;
    UInt32 w = areaW, h = areaH, left, top;
    if (p->bitsP == 0) return;
    if (videoW != 0 && videoH != 0) {
        if (areaW * videoH <= areaH * videoW) h = areaW * videoH / videoW;
        else w = areaH * videoW / videoH;
        if (videoW <= areaW && videoH <= areaH && w * 100 < videoW * SHARP_PERCENT) {
            w = videoW;
            h = videoH;
        }
    }
    left = (areaW - w) / 2;
    top = (areaH - h) / 2;
    /* Turned, the picture's top left is at the area's top right. */
    p->screenP = p->turned
        ? p->bitsP + (p->areaY + left) * p->rowBytes + (p->areaX + p->areaW - 1 - top) * 2
        : p->bitsP + (p->areaY + top) * p->rowBytes + (p->areaX + left) * 2;
    p->width = (UInt16)w;
    p->height = (UInt16)h;
}

const Char *PlaybackAttachScreen(Playback *p, const RectangleType *boundsP,
                                 Boolean turned)
{
    BitmapType *bitmapP = WinGetBitmap(WinGetDisplayWindow());
    UInt32 depth = 0, density = kDensityLow, format = pixelFormatIndexed;
    UInt32 screenW, screenH, x, y, w, h;
    Coord bitmapW = 0, bitmapH = 0;
    UInt16 rowBytes = 0;
    UInt8 *bitsP;
    p->screenP = 0;
    p->bitsP = 0;
    if (WinScreenGetAttribute(winScreenDepth, &depth) != errNone || depth != 16)
        return "PalmView needs a 16-bit color screen.";
    WinScreenGetAttribute(winScreenDensity, &density);
    WinScreenGetAttribute(winScreenPixelFormat, &format);
    if (format != pixelFormat565 && format != pixelFormat565LE)
        return "This screen's pixel format is not supported.";
    if (bitmapP == 0 || (bitsP = (UInt8 *)BmpGetBits(bitmapP)) == 0)
        return "Cannot draw to the screen directly.";
    BmpGetDimensions(bitmapP, &bitmapW, &bitmapH, &rowBytes);
    if (density < kDensityLow) density = kDensityLow;
    /* The dimensions may be in native pixels or standard coordinates. */
    screenW = rowBytes / 2;
    screenH = (UInt32)bitmapW == screenW ? (UInt32)bitmapH
        : (UInt32)bitmapH * density / kDensityLow;
    x = (UInt32)boundsP->topLeft.x * density / kDensityLow;
    y = (UInt32)boundsP->topLeft.y * density / kDensityLow;
    w = (UInt32)boundsP->extent.x * density / kDensityLow;
    h = (UInt32)boundsP->extent.y * density / kDensityLow;
    if (w == 0 || h == 0 || x + w > screenW || y + h > screenH)
        return "The video area is off the screen.";
    p->bitsP = bitsP;
    p->rowBytes = rowBytes;
    p->areaX = x;
    p->areaY = y;
    p->areaW = w;
    p->areaH = h;
    p->rgbFlags = (format == pixelFormat565 ? DEC_RGB_BIG_ENDIAN : 0) |
        (turned ? DEC_RGB_TURN : 0);
    p->turned = turned;
    FitVideo(p);
    return 0;
}

void PlaybackDetachScreen(Playback *p)
{
    p->screenP = 0;
    p->bitsP = 0;
}

/* Video */

/* Skips samples up to the first keyframe at or after catchUpMs, a few at
 * a time. Returns true while still looking. */
static Boolean CatchUp(Playback *p, Mp4Sample *sP)
{
    UInt16 i;
    p->videoWaiting = false;
    for (i = 0; i < CATCH_UP_SAMPLES_PER_STEP; i++) {
        UInt16 result = NextSample(p, STREAM_FEED_VIDEO, sP, false);
        if (result == sampleWait) {
            p->videoWaiting = true;
            return true;
        }
        if (result != sampleReady) {
            p->catchingUp = false;
            p->draining = true;
            return true;
        }
        if (sP->sync && FrameMs(p, sP->dts + (UInt32)sP->cto) >= p->catchUpMs) {
            p->catchingUp = false;
            return false;
        }
    }
    return true;
}

/* Whether nothing refers to the picture in sampleP: it has a slice, and
 * none of its NAL units has nal_ref_idc set. Parameter sets always do, so
 * a sample that carries them is kept. */
static Boolean Disposable(const Playback *p, UInt32 size)
{
    const UInt8 *dataP = p->sampleP;
    UInt32 offset = 0, n = p->nalLengthSize;
    Boolean slice = false;
    if (n == 0) return false;
    while (offset + n < size) {
        UInt32 length = 0, i;
        for (i = 0; i < n; i++) length = length << 8 | dataP[offset + i];
        offset += n;
        if (length == 0 || length > size - offset || (dataP[offset] & 0x60) != 0)
            return false;
        if ((dataP[offset] & 0x1F) == 1) slice = true;
        offset += length;
    }
    return slice && offset == size;
}

/* A frame that would be shown late, and that nothing refers to, is not
 * decoded: its time goes to the frames after it. A level that skips all
 * such frames already does this. */
static Boolean DropLate(Playback *p, const Mp4Sample *sP)
{
    UInt32 dueMs;
    if (!p->started || p->buffering || p->skippedInRow >= MAX_SKIPPED ||
        (kLevelFlags[p->level] & DEC_SKIP_NONREF) != 0)
        return false;
    dueMs = FrameMs(p, sP->dts + (UInt32)sP->cto);
    if (VideoMs(p) + p->decodeMs <= dueMs + LATE_MS || !Disposable(p, sP->size))
        return false;
    p->dropped++;
    p->skippedInRow++;
    p->windowFrames++;
    p->windowLate++;
    p->windowDropped++;
    return true;
}

static void DecodeOne(Playback *p)
{
    UInt32 start = TimGetTicks(), elapsed, flags = kLevelFlags[p->level];
    Boolean dropped = false;
    Mp4Sample s;
    Int32 result;
    if (p->draining) {
        result = Call(p, armCmdVideoDecode, 0, 0, 0, flags);
        if (result <= 0) p->inputEnded = true;
    } else {
        UInt16 next;
        if (p->catchingUp) {
            if (CatchUp(p, &s)) return;
            /* The stream copied the keyframe out already. */
            next = p->feedP != 0 || ReadSample(p, &s) ? sampleReady : sampleFailed;
        } else {
            next = NextSample(p, STREAM_FEED_VIDEO, &s, true);
        }
        p->videoWaiting = next == sampleWait;
        if (next == sampleWait) return;
        if (next == sampleEnd) {
            p->draining = true;
            return;
        }
        if (next != sampleReady) {
            p->decodeErrors++;
            return;
        }
        /* The decoder parses the sample and skips its slices. */
        dropped = DropLate(p, &s);
        if (dropped) flags |= DEC_SKIP_NONREF;
        result = Call(p, armCmdVideoDecode, (UInt32)p->sampleP, s.size,
            s.dts + (UInt32)s.cto, flags);
        if (result < 0) p->decodeErrors++;
    }
    ReadQueue(p);
    elapsed = TimGetTicks() - start;
    p->windowBusy += elapsed;
    /* A dropped sample takes little time and would pull the average down. */
    if (!dropped) p->decodeMs = (p->decodeMs * 3 + TicksToMs(elapsed)) / 4;
}

static Boolean ManyLate(UInt16 late, UInt16 frames)
{
    return late >= MIN_LATE_FRAMES && (UInt32)late * 10UL > frames;
}

/* Once a second: statistics, and the quality level. */
static void EndWindow(Playback *p)
{
    UInt32 now = TimGetTicks(), elapsed = now - p->windowStart;
    UInt32 perSecond = SysTicksPerSecond();
    Boolean late, busy, keptBusy;
    if (elapsed < perSecond) return;
    p->fps10 = (UInt16)((UInt32)p->windowShown * 10UL * perSecond / elapsed);
    p->cpuPercent = (UInt16)(p->windowBusy >= elapsed ? 100
        : p->windowBusy * 100UL / elapsed);
    if (p->feedP != 0) {
        UInt32 received = StreamFeedReceived(p->feedP);
        p->netPercent = (UInt16)(p->windowNet >= elapsed ? 100
            : p->windowNet * 100UL / elapsed);
        p->netKBps = (UInt16)((received - p->windowReceived) / 1024UL *
            perSecond / elapsed);
        p->windowReceived = received;
    }
    p->lateTotal += p->windowLate;
    late = ManyLate(p->windowLate, p->windowFrames);
    busy = late && p->cpuPercent >= BUSY_CPU_PERCENT;
    /* Half rate drops every frame nothing refers to. While dropping only
     * the late ones keeps the others on time, it would not help. */
    keptBusy = busy && ManyLate(p->windowLate - p->windowDropped, p->windowFrames);
    if (p->settleWindows != 0) {
        p->settleWindows--;
    } else if (p->level + 2 < PLAYBACK_LEVELS ? busy
               : p->level + 1 < PLAYBACK_LEVELS && keptBusy && p->strained) {
        if (p->lastLevelDown != 0 &&
            now - p->lastLevelDown < LEVEL_HOLD_SECONDS * perSecond &&
            p->calmNeeded < MAX_CALM_WINDOWS)
            p->calmNeeded *= 2;
        p->level++;
        p->calmWindows = 0;
    } else if (!late && p->cpuPercent < CALM_CPU_PERCENT &&
               p->level > p->bestLevel) {
        if (++p->calmWindows >= p->calmNeeded) {
            p->level--;
            p->lastLevelDown = now;
            p->calmWindows = 0;
        }
    } else {
        p->calmWindows = 0;
    }
    p->strained = keptBusy;
    p->windowStart = now;
    p->windowBusy = 0;
    p->windowFrames = 0;
    p->windowShown = 0;
    p->windowLate = 0;
    p->windowDropped = 0;
    p->windowNet = 0;
}

static void ShowFront(Playback *p, UInt32 lateMs)
{
    p->windowFrames++;
    if (lateMs > SKIP_MS && p->skippedInRow < MAX_SKIPPED) {
        p->skippedInRow++;
        p->skipped++;
        p->windowLate++;
    } else {
        if (p->screenP != 0) {
            UInt32 start = TimGetTicks(), args[5];
            args[0] = (UInt32)p->screenP;
            args[1] = p->rowBytes;
            args[2] = p->width;
            args[3] = p->height;
            args[4] = p->rgbFlags;
            ArmModuleCall(&p->module, armCmdVideoRgb, args, 5);
            p->windowBusy += TimGetTicks() - start;
        }
        p->skippedInRow = 0;
        p->shown++;
        p->windowShown++;
        if (lateMs > LATE_MS) p->windowLate++;
    }
    Call(p, armCmdVideoPop, 0, 0, 0, 0);
    ReadQueue(p);
    if (p->soundStarted) {
        if (lateMs > CATCH_UP_MS && !p->catchingUp && !p->draining) {
            p->catchingUp = true;
            p->catchUpMs = VideoMs(p) + CATCH_UP_MS;
            p->catchUps++;
        }
    } else if (lateMs > RESYNC_MS) {
        p->clockOffsetMs -= (Int32)lateMs;
    }
    EndWindow(p);
}

/* Starts the clock, and the sound, once the first frame and some sound
 * are ready. */
static Boolean ReadyToStart(Playback *p)
{
    if (p->queued == 0 && !p->inputEnded) return false;
    if (p->soundOn && !p->soundInputEnded && p->soundBuffered < SOUND_PREFILL_FRAMES)
        return false;
    p->started = true;
    p->settleWindows = START_SETTLE_WINDOWS;
    /* A seek starts later in the same timeline. A stream that started
     * partway in counts back from its first frame. */
    if (!p->firstPtsKnown) {
        UInt32 back = MsToScale(p->seekMs, p->timescale);
        p->firstPts = p->frontPts > back ? p->frontPts - back : 0;
        p->firstPtsKnown = true;
    }
    p->peakNet = 0;
    SetClock(p, FrameMs(p, p->frontPts));
    p->windowStart = p->clockBase;
    if (p->soundOn && SndStreamStart(p->stream) == errNone) {
        p->soundStarted = true;
        /* What the OS took at once is its queue: not heard yet. */
        Call(p, armCmdSoundState, 0, 0, 0, 0);
        ReadSound(p);
        p->latencyFrames = p->soundPlayed;
    } else if (p->soundOn) {
        CloseSound(p);
        p->soundError = "the sound output did not start.";
    }
    return true;
}

static void ResetWindow(Playback *p)
{
    p->windowStart = TimGetTicks();
    p->windowBusy = 0;
    p->windowFrames = 0;
    p->windowShown = 0;
    p->windowLate = 0;
    p->windowDropped = 0;
    p->windowNet = 0;
    if (p->feedP != 0) p->windowReceived = StreamFeedReceived(p->feedP);
}

/* Streams starting partway in: once both indexes are in, both move to
 * the segment holding startMs. Without them, playback starts at 0. */
static void StartLater(Playback *p)
{
    Mp4Stream *videoP = &p->streams[STREAM_FEED_VIDEO];
    Mp4Stream *audioP = &p->streams[STREAM_FEED_AUDIO];
    Boolean videoIndexed = Mp4StreamIndexed(videoP);
    Boolean audioIndexed = Mp4StreamIndexed(audioP);
    if ((!videoIndexed || !audioIndexed) && !StreamFeedHeld(p->feedP)) return;
    if (videoIndexed && audioIndexed && videoP->status == mp4MergeOk &&
        audioP->status == mp4MergeOk && videoP->segmentCount != 0 &&
        audioP->segmentCount != 0)
        SeekSegment(p, FindSegment(p, p->startMs));
    else
        StreamFeedSeek(p->feedP, videoP->writeOffset, audioP->writeOffset);
    p->startMs = 0;
}

/* Streams: the decoders start once both moov boxes and the first seconds
 * are in. */
static Boolean StreamsStarted(Playback *p)
{
    const Char *errorP;
    Boolean videoReady, audioReady;
    if (p->decoderOpen) return true;
    videoReady = Mp4StreamReady(&p->streams[STREAM_FEED_VIDEO]);
    audioReady = Mp4StreamReady(&p->streams[STREAM_FEED_AUDIO]);
    if (!videoReady || !audioReady) {
        if (p->streams[STREAM_FEED_VIDEO].status != mp4MergeOk ||
            p->streams[STREAM_FEED_AUDIO].status != mp4MergeOk)
            p->errorP = "The stream could not be read.";
        return false;
    }
    if (p->startMs != 0) {
        StartLater(p);
        return false;
    }
    if (!StreamsBuffered(p, START_BUFFER_MS)) return false;
    errorP = StartDecoders(p);
    if (errorP != 0) {
        p->errorP = errorP;
        return false;
    }
    FitVideo(p);
    ResetWindow(p);
    return true;
}

static void SetSoundPaused(Playback *p, Boolean paused)
{
    if (p->soundOn) Call(p, armCmdSoundPause, paused ? 1 : 0, 0, 0, 0);
}

/* Streams: holds the clock while either stream has run dry, until both
 * have caught up. Returns true while waiting. */
static Boolean Buffering(Playback *p)
{
    if (!p->buffering) {
        if (!(p->videoWaiting && p->queued == 0) &&
            !(p->audioWaiting && p->soundStarted &&
              p->soundBuffered < SOUND_LOW_FRAMES))
            return false;
        p->pausedMs = VideoMs(p);
        p->buffering = true;
        p->bufferings++;
        SetSoundPaused(p, true);
        return true;
    }
    if (!StreamsBuffered(p, RESUME_BUFFER_MS)) return true;
    p->buffering = false;
    SetClock(p, p->pausedMs);
    SetSoundPaused(p, false);
    p->settleWindows = 1;
    ResetWindow(p);
    return false;
}

/* After work that found a stream not ready: a short wait, so the network
 * gets served instead of a busy loop. */
static Int32 WaitIf(Boolean waiting)
{
    return waiting ? (Int32)MsToTicks(FEED_INTERVAL_MS) : 0;
}

static Int32 StepOnce(Playback *p)
{
    UInt32 nowMs, dueMs, ticks;
    if (p->feedP != 0 && p->errorP == 0) p->errorP = StreamFeedError(p->feedP);
    if (p->errorP != 0 && p->playing) {
        CloseSound(p);
        if (p->feedP != 0) StreamFeedStop(p->feedP);
        p->playing = false;
        p->ended = true;
    }
    if (!p->playing)
        return p->feedP != 0 && !p->ended ? (Int32)MsToTicks(PAUSED_WAIT_MS)
            : evtWaitForever;
    if (p->feedP != 0 && !StreamsStarted(p)) return WaitIf(true);
    if (FeedSound(p)) return 0;
    if (!p->started) {
        if (!ReadyToStart(p)) {
            if (p->queued == 0 && !p->inputEnded) DecodeOne(p);
            return WaitIf(p->videoWaiting || p->audioWaiting);
        }
    }
    if (p->feedP != 0 && Buffering(p)) {
        /* Decode ahead while the clock waits. */
        if (p->queued < p->queueDepth && !p->inputEnded) {
            DecodeOne(p);
            if (!p->videoWaiting) return 0;
        }
        return WaitIf(true);
    }
    if (p->soundStarted) FollowSound(p);
    if (p->queued == 0) {
        if (!p->inputEnded) {
            DecodeOne(p);
            return WaitIf(p->videoWaiting);
        }
        /* Video is done; let the sound finish. */
        if (p->soundStarted && !(p->soundInputEnded && p->soundBuffered == 0))
            return (Int32)MsToTicks(100);
        CloseSound(p);
        p->pausedMs = PlaybackLive(p) ? VideoMs(p) : PlaybackDurationMs(p);
        p->playing = false;
        p->ended = true;
        return evtWaitForever;
    }
    nowMs = VideoMs(p);
    dueMs = FrameMs(p, p->frontPts);
    if (dueMs <= nowMs) {
        ShowFront(p, nowMs - dueMs);
        return 0;
    }
    /* Decode ahead while there is time before the next frame is due. */
    if (p->queued < p->queueDepth && !p->inputEnded && dueMs - nowMs > p->decodeMs) {
        DecodeOne(p);
        if (!p->videoWaiting) return 0;
    }
    ticks = MsToTicks(dueMs - nowMs);
    if (ticks == 0) {
        ShowFront(p, 0);
        return 0;
    }
    if (p->feedP != 0 && ticks > MsToTicks(FEED_INTERVAL_MS))
        ticks = MsToTicks(FEED_INTERVAL_MS);
    return (Int32)ticks;
}

static void ServeNetwork(Playback *p)
{
    UInt32 start = TimGetTicks();
    StreamFeedStep(p->feedP, p->playing && p->started && !p->buffering);
    p->lastFeed = TimGetTicks();
    p->windowNet += p->lastFeed - start;
    if (p->started && p->lastFeed - start > p->peakNet)
        p->peakNet = p->lastFeed - start;
}

Int32 PlaybackStep(Playback *p)
{
    UInt32 start = TimGetTicks(), slice = MsToTicks(STEP_SLICE_MS);
    UInt32 feedInterval = MsToTicks(FEED_INTERVAL_MS);
    Int32 wait;
    do {
        if (p->feedP != 0 && !p->ended && TimGetTicks() - p->lastFeed >= feedInterval)
            ServeNetwork(p);
        wait = StepOnce(p);
    } while (wait == 0 && TimGetTicks() - start < slice && !EvtEventAvail() &&
             !EvtSysEventAvail(true));
    return wait;
}

/* Streams play again by downloading again. */
void PlaybackPlay(Playback *p)
{
    if (p->playing || (!p->decoderOpen && p->feedP == 0)) return;
    if (p->ended) {
        StopDecoders(p);
        if (p->feedP != 0) {
            p->ended = false;
            p->started = false;
            p->errorP = 0;
            OpenStreams(p);
        } else {
            ResetLevel(p);
            p->seekMs = 0;
            if (OpenReader(p) != 0 || StartDecoders(p) != 0) return;
        }
    }
    if (p->started) {
        SetClock(p, p->pausedMs);
        p->settleWindows = 1;
    }
    if (!p->buffering) SetSoundPaused(p, false);
    ResetWindow(p);
    p->playing = true;
}

/* The stream keeps running on silence instead of SndStreamPause, so the
 * frames played, and the clock, carry on exactly where they stopped. */
void PlaybackPause(Playback *p)
{
    if (!p->playing) return;
    p->pausedMs = VideoMs(p);
    p->playing = false;
    SetSoundPaused(p, true);
}

Boolean PlaybackCanSeek(const Playback *p)
{
    if (p->feedP == 0) return p->decoderOpen;
    return p->firstPtsKnown &&
        p->streams[STREAM_FEED_VIDEO].segmentCount != 0 &&
        p->streams[STREAM_FEED_AUDIO].segmentCount != 0 &&
        p->streams[STREAM_FEED_VIDEO].status == mp4MergeOk &&
        p->streams[STREAM_FEED_AUDIO].status == mp4MergeOk;
}

/* Where a video segment starts, on the clock */
static UInt32 SegmentMs(const Playback *p, UInt16 segment)
{
    const Mp4Stream *s = &p->streams[STREAM_FEED_VIDEO];
    return ScaleToMs(s->segmentsP[segment].time - s->segmentsP[0].time,
        s->trackP->timescale);
}

static UInt16 FindSegment(const Playback *p, UInt32 ms)
{
    const Mp4Stream *s = &p->streams[STREAM_FEED_VIDEO];
    return Mp4StreamFindSegment(s, s->segmentsP[0].time +
        MsToScale(ms, s->trackP->timescale));
}

/* Video goes back to the start of the segment, which begins with a
 * keyframe, and sound to the segment holding that time. The decoders
 * start again from there, as they do at the start, and the sound before
 * the video's start is dropped. */
static UInt32 SeekSegment(Playback *p, UInt16 video)
{
    Mp4Stream *videoP = &p->streams[STREAM_FEED_VIDEO];
    Mp4Stream *audioP = &p->streams[STREAM_FEED_AUDIO];
    UInt32 audioScale = audioP->trackP->timescale;
    UInt32 audioFirst = audioP->segmentsP[0].time;
    UInt32 ms = SegmentMs(p, video), start, end, lead, length;
    UInt16 audio = Mp4StreamFindSegment(audioP, audioFirst + MsToScale(ms, audioScale));
    /* Where in the sound segment ms falls, guessed from its bitrate */
    start = ScaleToMs(audioP->segmentsP[audio].time - audioFirst, audioScale);
    end = audio + 1 < audioP->segmentCount
        ? ScaleToMs(audioP->segmentsP[audio + 1].time - audioFirst, audioScale)
        : ScaleToMs(audioP->trackP->duration, audioScale);
    length = (audio + 1 < audioP->segmentCount
        ? audioP->segmentsP[audio + 1].offset : audioP->totalSize) -
        audioP->segmentsP[audio].offset;
    lead = ms > start && end > ms ? ms - start : 0;
    p->audioFrom = audioP->segmentsP[audio].offset + (lead == 0 ? 0 :
        length / (end - start) * lead + length % (end - start) * lead / (end - start));
    StopDecoders(p);
    Mp4StreamSeek(videoP, video);
    Mp4StreamSeek(audioP, audio);
    StreamFeedSeek(p->feedP, videoP->writeOffset, audioP->writeOffset);
    p->seekMs = ms;
    p->pausedMs = ms;
    p->errorP = 0;
    p->started = false;
    p->ended = false;
    p->buffering = false;
    p->videoWaiting = false;
    p->audioWaiting = false;
    p->seeks++;
    return ms;
}

/* Files: video goes to a keyframe, sound to the packet at that time. */
static UInt32 SeekFile(Playback *p, UInt32 ms, UInt32 minimum)
{
    Mp4Reader *r = p->readerP;
    UInt32 dts;
    if (!Mp4ReaderSeek(r, &r->video, MsToScale(ms, r->video.timescale),
            MsToScale(minimum, r->video.timescale), &dts))
        return PlaybackPositionMs(p);
    StopDecoders(p);
    ms = ScaleToMs(dts, r->video.timescale);
    if (r->audio.present)
        Mp4ReaderSeek(r, &r->audio, MsToScale(ms, r->audio.timescale), 0, &dts);
    p->seekMs = ms;
    p->seeks++;
    p->errorP = StartDecoders(p);
    return ms;
}

UInt32 PlaybackSeek(Playback *p, UInt32 ms)
{
    if (!PlaybackCanSeek(p)) return PlaybackPositionMs(p);
    if (p->feedP == 0) return SeekFile(p, ms, 0);
    return SeekSegment(p, FindSegment(p, ms));
}

/* Forward always lands past the position, however long the segments. */
UInt32 PlaybackSkip(Playback *p, Boolean forward, UInt32 ms)
{
    UInt32 position = PlaybackPositionMs(p);
    UInt16 segment;
    if (!PlaybackCanSeek(p)) return position;
    if (p->feedP == 0)
        return forward ? SeekFile(p, position + ms, position + 1)
            : SeekFile(p, position > ms ? position - ms : 0, 0);
    segment = FindSegment(p, forward ? position + ms : position > ms ? position - ms : 0);
    if (forward && SegmentMs(p, segment) <= position) {
        if (segment + 1 >= p->streams[STREAM_FEED_VIDEO].segmentCount) return position;
        segment++;
    }
    return SeekSegment(p, segment);
}

UInt32 PlaybackPositionMs(const Playback *p)
{
    UInt32 position = VideoMs(p), duration = PlaybackDurationMs(p);
    return duration != 0 && position > duration ? duration : position;
}

UInt32 PlaybackDurationMs(const Playback *p)
{
    const Mp4ReadTrack *t = &p->readerP->video;
    if (PlaybackLive(p)) return 0;
    return t->timescale != 0 ? ScaleToMs(t->duration, t->timescale) : 0;
}

Boolean PlaybackLive(const Playback *p)
{
    return p->feedP != 0 && StreamFeedLive(p->feedP);
}

void PlaybackSetVolume(Playback *p, UInt16 gain)
{
    p->gain = gain;
    if (p->soundOn) SndStreamSetVolume(p->stream, gain);
}

const Char *PlaybackError(const Playback *p)
{
    return p->errorP;
}

void PlaybackArenaUse(Playback *p, UInt32 *usedP, UInt32 *peakP)
{
    *usedP = 0;
    *peakP = 0;
    if (!p->moduleLoaded || p->arenaP == 0) return;
    Call(p, armCmdStats, 0, 0, 0, 0);
    *usedP = p->module.callP->out[0];
    *peakP = p->module.callP->out[1];
}
