/* SPDX-License-Identifier: GPL-3.0-or-later */

/* The state PalmView's screens share, and the helpers in main.c they use. */

#ifndef PALMVIEW_APP_H
#define PALMVIEW_APP_H

#include <PalmOS.h>

#include "json_scan.h"
#include "net_job.h"
#include "playback.h"
#include "store.h"
#include "stream_feed.h"
#include "text.h"
#include "udp_log.h"
#include "yt_api.h"

/* Recent searches kept, newest first; the search field holds 63 chars. */
#define HISTORY_MAX 8
#define HISTORY_CAPACITY 64
/* palmOne's 5-way reports its buttons this way too (PalmChars.h). */
#define vchrNavChange 0x0503
#define navBitUp 0x0001
#define navBitDown 0x0002
#define navBitLeft 0x0004
#define navBitRight 0x0008
#define navBitSelect 0x0010
#define navChangeUp 0x0100
#define navChangeDown 0x0200
#define navChangeLeft 0x0400
#define navChangeRight 0x0800
#define navChangeSelect 0x1000
/* Level 0 is silent. */
#define VOLUME_LEVELS 14
#define VOLUME_DEFAULT 6
#define NO_RESULT 0xFFFF
/* The icon's red */
#define ACCENT_COLOR { 0, 0xC4, 0x30, 0x2B }

/* The screens in the title bar's dropdown, in its order */
enum { screenHome = 0, screenBookmarks, screenDownloads };

/* Video qualities, in the order of their itags */
enum { quality144 = 0, quality240 };
static const Char kQualityNames[YT_VIDEO_CHOICES][5] = { "144p", "240p" };
static const UInt16 kVideoItags[] = { 160, 133, 0 };
static const UInt16 kAudioItags[] = { 140, 139, 0 };

typedef enum Task {
    taskIdle = 0,
    taskSearch,
    taskPlayer,
    taskDownload,
    taskUpdate,
    taskThumbs          /* in the background: anything else stops it */
} Task;

/* A search result's thumbnail */
typedef struct Thumb {
    UInt8 *jpegP;               /* once downloaded */
    UInt16 length;
    UInt8 state;
    BitmapType *bitsP;          /* the list's pixels */
    BitmapType *bitmapP;        /* the same, drawn at double density */
} Thumb;

/* thumbStored: in the bookmark's record, not read yet */
enum { thumbMissing = 0, thumbLoaded, thumbFailed, thumbStored };

/* A Downloads row, read when it comes into view */
typedef struct SavedEntry {
    Boolean read;
    UInt8 thumbState;           /* thumbMissing until tried */
    UInt16 quality;
    UInt32 size;
    UInt32 ms;                  /* 0 when unknown */
    BitmapType *bitsP;
    BitmapType *bitmapP;
} SavedEntry;

/* For requests that carry a token and a channel's replies, only while a
 * page loads and every thumbnail is freed */
typedef struct PageBuffers {
    Char value[YT_CHANNEL_TOKEN_CAPACITY];
    Char body[YT_PAGE_BODY_CAPACITY];
    Char request[YT_PAGE_REQUEST_CAPACITY];
} PageBuffers;

/* A list put aside while another covers it, without thumbnails: the search
 * results under the bookmarks or a channel, and the bookmarks under a
 * channel */
#define LIST_DEPTH 2
typedef struct ListState {
    YtSearch *searchP;
    MemHandle tokensH;
    UInt16 page;
    UInt16 top;
    UInt16 focus;
    Boolean paged;
    Boolean bookmarks;
    Boolean loaded;
    Char status[80];
} ListState;

typedef struct AppPrefs {
    Char visitor[YT_VISITOR_CAPACITY];
    UInt16 volume;              /* level, below VOLUME_LEVELS */
    Char history[HISTORY_MAX][HISTORY_CAPACITY];    /* "" when unused */
    UInt16 quality;             /* the one last chosen in the player */
} AppPrefs;

typedef struct AppState {
    UInt16 tlsRefNum;
    Boolean tlsLoaded;
    Boolean tlsOpen;
    UInt32 tlsCapabilities;
    UInt16 netRefNum;
    Boolean netOpen;
    MemHandle trustH;
    MemHandle updateTrustH;     /* github.com's issuers */
    const UInt8 *updateTrustP;
    TextCodec codec;            /* how the Palm shows text */
    MemHandle jisH;             /* its Japanese table, with CJKOS */
    NetJobConfig netConfig;

    YtClient client;
    YtClient playerClient;
    const YtClient *streamClientP;  /* issued the current stream URLs */
    AppPrefs prefs;
    YtSearch *searchP;
    Char query[HISTORY_CAPACITY];   /* the search the pages are of */
    Char channelId[YT_CHANNEL_ID_CAPACITY]; /* while its screen is up, or "" */
    Char channelName[32];
    Char channelTitle[44];      /* the name, cut to fit, and " - Videos" */
    Char *channelNextP;         /* the next reply's token, on its screen */
    PageBuffers *pageBuffersP;
    ListState lists[LIST_DEPTH];
    UInt16 listDepth;
    Boolean bookmarks;          /* the list is the bookmarks */
    UInt16 bookmarkCount;       /* while it is */
    Boolean bookmarksChanged;   /* since the bookmarks list was read */
    UInt16 page;                /* of results shown, 0 for the first */
    Boolean listLoaded;         /* the page shown arrived, so empty means none */
    /* Search: tokens of pages 1 to page. Channel: of replies 1 onward. */
    MemHandle tokensH;
    Boolean paged;              /* the list has other pages */
    Boolean pagerHidden;        /* for a status message that needs the room */
    Boolean screenLocked;       /* until a channel's screen is drawn */
    YtPlayer *playerP;
    UInt16 selected;
    UInt16 resultTop;           /* result in the first row */
    UInt16 resultRows;          /* rows on screen */
    Coord resultRowHeight;
    UInt16 resultFocus;         /* highlighted result, or NO_RESULT */

    JsonScanner scanner;
    Char jsonValue[YT_JSON_VALUE_CAPACITY];
    Char host[64];
    Char request[YT_REQUEST_CAPACITY];
    Char body[YT_BODY_CAPACITY];
    NetJob *jobP;
    NetJobResult jobResult;
    UInt16 task;
    UInt32 taskStartTicks;
    Thumb thumbs[YT_SEARCH_MAX];
    UInt8 *thumbBufferP;        /* while thumbnails download */
    UInt16 thumbLength;
    UInt16 thumbItem;           /* the one downloading, or NO_RESULT */
    Boolean storedThumbs;       /* a bookmark's thumbnail is still to load */
    BitmapType *detailBitsP;    /* the selected video's, full size */
    BitmapType *detailThumbP;
    ArmModule thumbModule;      /* decodes the thumbnails */
    Boolean thumbModuleLoaded;
    UInt32 oldDepth;            /* restored when the app stops, if not 0 */

    UInt16 volume;
    UInt16 stream;
    FileRef file;
    Boolean fileOpen;
    UInt32 offset;
    UInt32 sessionBytes;
    UInt32 sessionStartTicks;
    UInt32 lastProgressTicks;
    UInt16 redirects;
    Char location[YT_URL_CAPACITY];     /* where a redirect points */
    Char videoPath[STORE_PATH_CAPACITY];
    Char audioPath[STORE_PATH_CAPACITY];
    Char outPath[STORE_PATH_CAPACITY];

    MemHandle searchTextH;
    Char status[80];
    Char head[144];             /* title and channel, beside the thumbnail */
    Char channelLabel[YT_AUTHOR_CAPACITY + 3];  /* on ChannelTrigger */
    Char info[384];
    Char progress[192];
    UInt16 percent;
    UInt16 quality;             /* chosen for the selected video */
    Boolean playerFailed;       /* the stream info did not arrive */
    Boolean saved;              /* the selected video is on the card */
    Boolean bookmarked;
    UInt16 savedQuality;
    UInt32 savedSize;

    Char *savedNamesP;          /* MAX_SAVED names, while SavedForm is up */
    SavedEntry *savedEntriesP;  /* one per name */
    UInt16 savedCount;
    UInt16 savedTop;            /* video in the first row */
    UInt16 savedRows;
    Coord savedRowHeight;
    UInt16 savedFocus;          /* selected video, or NO_RESULT */

    Playback *playbackP;        /* while PlayForm is up */
    StreamFeed *feedP;          /* while streaming */
    Int32 playWait;             /* ticks until playback needs to run */
    UInt32 playStatusTicks;
    Boolean resumeOnEnter;
    Boolean prefsChanged;       /* saved when the app stops */
    UInt32 lastCentre;          /* ticks of the last 5-way centre press */
    UInt32 lastSkip;            /* and of the last left or right one */
    UInt32 titleTicks;          /* of the last move to or from the title picker */
    UInt32 lastInputTicks;      /* of the last pen, key or scroll event */
    Boolean seekDragging;       /* the pen is on the seek bar */
    Boolean volumeDragging;     /* or on the volume bars */
    Boolean skipPending;        /* 5-way presses not applied yet */
    UInt32 seekTargetMs;        /* where either points */
    Char *historyItems[HISTORY_MAX];    /* the history list's choices */
    Char logDest[24];           /* "a.b.c.d:port" from client.txt, or "" */
    UdpLog *logP;               /* 0 without a log= line */
    Char playPath[STORE_PATH_CAPACITY];     /* empty to stream */
    UInt16 playChoice;          /* the quality streaming */
    Boolean fullScreen;         /* FullForm is up, the picture turned */
    UInt16 inputArea;           /* its state before full screen */
    Char playTitle[64];
    Char playStatus[128];
} AppState;

void *GetObject(UInt16 id);
Boolean OnForm(UInt16 formId);
Boolean OnListForm(void);
void Append(Char *dstP, UInt16 capacity, const Char *textP);
void FitText(const TextCodec *codecP, Char *dstP, const Char *srcP, Coord width);
void AppendNumber(Char *dstP, UInt16 capacity, UInt32 value);
void AppendHex(Char *dstP, UInt16 capacity, UInt16 value);
void AppendSize(Char *dstP, UInt16 capacity, UInt32 bytes);
void AppendSeconds(Char *dstP, UInt16 capacity, UInt32 ticks);
void AppendClock(Char *dstP, UInt16 capacity, UInt32 ms);
void AppendDetail(Char *lineP, UInt16 capacity, const Char *textP);
void SetFieldText(UInt16 fieldId, Char *textP);
void SetProgressText(AppState *s, const Char *textP);
void ShowObject(UInt16 id, Boolean visible);
void DrawProgressBar(const AppState *s);
Boolean NetworkOpen(AppState *s);
Err EnsureNetwork(AppState *s);
void SaveVisitor(AppState *s, const Char *visitorP);
void DescribeResult(const NetJobResult *r, Boolean toCard, Char *dstP,
                    UInt16 capacity);
void DescribeFailure(const AppState *s, Char *dstP, UInt16 capacity);
Boolean StartApiJob(AppState *s, UInt16 task, UInt16 requestLength);
Boolean StartApiRequest(AppState *s, UInt16 task, const Char *requestP,
                        UInt16 requestLength);
Boolean HasInputArea(void);
void SetObjectY(FormType *formP, UInt16 index, Coord y, Coord height);
Boolean NavPressed(const EventType *eventP, UInt16 bit, UInt16 change);
Boolean FocusTitlePicker(AppState *s, UInt16 triggerId);
void ReleaseTitlePicker(AppState *s);

#endif
