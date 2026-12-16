/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef PALMVIEW_STREAM_FEED_H
#define PALMVIEW_STREAM_FEED_H

#include <PalmOS.h>
#include "mp4_stream.h"
#include "net_job.h"
#include "yt_api.h"

/* Downloads a video's two DASH streams (video, audio) over HTTPS into two
 * Mp4Streams while it plays. One request at a time, for the stream with
 * the emptier ring, asks for no more than fits. Each stream keeps its own
 * connection open between requests. A connection that drops starts again
 * where it stopped. Nothing is written to storage.
 *
 * A live stream comes in numbered segments, a few seconds each. The feed
 * asks for the newest one's number first, then starts LIVE_BEHIND_SECONDS
 * back and fetches each segment whole, never one YouTube does not have
 * yet. Each stream gets its segments one after another. */

#define STREAM_FEED_VIDEO 0
#define STREAM_FEED_AUDIO 1
/* A stream asks again once this share of its ring is free, or room for the
 * rest of it. */
#define STREAM_FEED_REFILL_DIVISOR 4

typedef struct StreamFeed StreamFeed;

/* The formats must stay valid while the feed exists. Redirects rewrite
 * their URLs. seconds, the video's length, sets how fast to read; 0 if
 * unknown. Keep videoIdP and visitorP valid for live link refreshes. */
StreamFeed *StreamFeedNew(const NetJobConfig *configP, const YtClient *clientP,
                          YtFormat *videoP, YtFormat *audioP, UInt32 seconds,
                          Boolean live, const Char *videoIdP, const Char *visitorP);
void StreamFeedFree(StreamFeed *f);

/* The rest is what the player uses. */

/* MP4_STREAM_LIVE for a live stream */
UInt32 StreamFeedLength(const StreamFeed *f, UInt16 track);
Boolean StreamFeedLive(const StreamFeed *f);
/* A stream's bytes per second: its length over its time, or what a live
 * stream's segments so far averaged. YouTube's figure without either. */
UInt32 StreamFeedRate(const StreamFeed *f, UInt16 track);
/* The ring has no room for what the feed would ask for next. */
Boolean StreamFeedFull(const StreamFeed *f, UInt16 track);
/* Downloads from the start into the streams, opened with the lengths
 * above. With headersFirst, each stops after its segment index (where
 * the format says it ends) until StreamFeedSeek moves it on. */
void StreamFeedStart(StreamFeed *f, Mp4Stream *videoP, Mp4Stream *audioP,
                     Boolean headersFirst);
/* Goes on from these offsets, where the streams have been moved to. A
 * request in flight is dropped with its connection; idle ones are kept. */
void StreamFeedSeek(StreamFeed *f, UInt32 videoOffset, UInt32 audioOffset);
/* True once headersFirst has stopped both streams at their indexes. */
Boolean StreamFeedHeld(const StreamFeed *f);
/* Moves what has arrived into the rings. Call it often, saying whether
 * video is playing: reads are paced harder then. */
void StreamFeedStep(StreamFeed *f, Boolean playing);
/* Closes the connections. */
void StreamFeedStop(StreamFeed *f);
/* Drops the connections, which died with the network, and goes on where
 * each stream got to. Call it before NetLib opens again: closing their
 * sockets after could close new ones that got the same numbers. */
void StreamFeedReconnect(StreamFeed *f);
/* 0 while streaming can go on, or why it cannot. */
const Char *StreamFeedError(const StreamFeed *f);
/* Bytes received so far */
UInt32 StreamFeedReceived(const StreamFeed *f);
/* How the last failed connection ended, or 0 if none has. */
const NetJobResult *StreamFeedFailure(const StreamFeed *f);
/* The failure that began the last run of retries: what dropped the
 * stream. */
const NetJobResult *StreamFeedDrop(const StreamFeed *f);

#endif
