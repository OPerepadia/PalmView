/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Host test client. It sends the same request bytes as the Palm app and
 * parses the replies with the same code; only the TLS transport differs.
 *
 *   pview search QUERY [PAGES]       PAGES pages of results, default 1
 *   pview channel CHANNEL_ID [PAGES] its newest videos, default 1 page
 *   pview info VIDEO_ID
 *   pview get VIDEO_ID OUT_DIR       download video and audio, then merge
 *   pview merge VIDEO AUDIO OUT      merge two downloaded streams
 *
 * The visitor ID YouTube hands out is kept in $PVIEW_VISITOR
 * (default testdata/visitor.txt). */

#include <PalmOS.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "http.h"
#include "json_scan.h"
#include "mp4_merge.h"
#include "text.h"
#include "yt_api.h"

#define CHUNK_BYTES (4UL * 1024UL * 1024UL)

static const UInt16 kVideoItags[] = { 160, 0 };
static const UInt16 kAudioItags[] = { 140, 139, 0 };

static YtClient gClient;
static YtClient gPlayerClient;
static const YtClient *gStreamClientP;
static Char gVisitor[YT_VISITOR_CAPACITY];

static const char *VisitorPath(void)
{
    const char *pathP = getenv("PVIEW_VISITOR");
    return pathP != 0 ? pathP : "testdata/visitor.txt";
}

static void LoadVisitor(void)
{
    FILE *fileP = fopen(VisitorPath(), "r");
    if (fileP == 0) return;
    if (fgets(gVisitor, sizeof(gVisitor), fileP) != 0)
        gVisitor[strcspn(gVisitor, "\r\n")] = '\0';
    fclose(fileP);
}

static void SaveVisitor(const Char *visitorP)
{
    FILE *fileP;
    if (visitorP[0] == '\0' || strcmp(visitorP, gVisitor) == 0) return;
    StrCopy(gVisitor, visitorP);
    if ((fileP = fopen(VisitorPath(), "w")) == 0) return;
    fprintf(fileP, "%s\n", gVisitor);
    fclose(fileP);
}

typedef struct Exchange {
    HttpParser parser;
    UInt16 status;
} Exchange;

/* X-Head-Seqnum of the last reply, the newest segment of a live stream */
static UInt32 gNewestSegment;
static Boolean gHasNewest;

/* The parser holds one header line at a time, so header bytes are also
 * gathered here, a line at a time, as they are fed to it. */
static void WatchNewest(char *lineP, size_t *lengthP, size_t capacity, UInt8 c)
{
    if (c != '\n') {
        if (*lengthP < capacity - 1) lineP[(*lengthP)++] = (char)c;
        return;
    }
    lineP[*lengthP] = '\0';
    *lengthP = 0;
    if (strncmp(lineP, "X-Head-Seqnum:", 14) != 0) return;
    gHasNewest = true;
    gNewestSegment = (UInt32)strtoul(lineP + 14, 0, 10);
}

/* Sends a request over TLS and feeds the reply to the HTTP parser, which
 * passes the body to bodyProcP. Returns the HTTP status or 0 on failure. */
static UInt16 HttpsExchange(const char *hostP, const Char *requestP,
                            UInt16 length, HttpBodyProc bodyProcP,
                            void *contextP)
{
    static SSL_CTX *ctxP;
    struct addrinfo hints, *addressP = 0;
    Exchange exchange;
    SSL *sslP = 0;
    int fd = -1;
    UInt8 buffer[2048];
    char line[64];
    size_t lineLength = 0;
    UInt16 status = 0;

    gHasNewest = false;
    if (ctxP == 0) {
        ctxP = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_default_verify_paths(ctxP);
        SSL_CTX_set_verify(ctxP, SSL_VERIFY_PEER, 0);
    }
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(hostP, "443", &hints, &addressP) != 0) {
        fprintf(stderr, "cannot resolve %s\n", hostP);
        return 0;
    }
    fd = socket(addressP->ai_family, addressP->ai_socktype, 0);
    if (fd < 0 || connect(fd, addressP->ai_addr, addressP->ai_addrlen) != 0) {
        fprintf(stderr, "cannot connect to %s\n", hostP);
        goto done;
    }
    sslP = SSL_new(ctxP);
    SSL_set_fd(sslP, fd);
    SSL_set_tlsext_host_name(sslP, hostP);
    X509_VERIFY_PARAM_set1_host(SSL_get0_param(sslP), hostP, 0);
    if (SSL_connect(sslP) != 1 || SSL_write(sslP, requestP, length) != length) {
        ERR_print_errors_fp(stderr);
        goto done;
    }
    HttpParserInit(&exchange.parser, 0, bodyProcP, contextP);
    while (!exchange.parser.connectionComplete) {
        int received = SSL_read(sslP, buffer, sizeof(buffer));
        int offset = 0;
        if (received <= 0) {
            if (HttpParserFinish(&exchange.parser) != httpOk) goto done;
            break;
        }
        /* Like the Palm client: headers byte by byte, then the body. */
        while (offset < received && !exchange.parser.headersComplete) {
            WatchNewest(line, &lineLength, sizeof(line), buffer[offset]);
            if (HttpParserFeed(&exchange.parser, buffer + offset++, 1) != httpOk)
                goto done;
        }
        if (offset < received &&
            HttpParserFeed(&exchange.parser, buffer + offset,
                (UInt16)(received - offset)) != httpOk) {
            fprintf(stderr, "HTTP parse status %u\n",
                exchange.parser.parseStatus);
            goto done;
        }
    }
    status = exchange.parser.statusCode;
done:
    if (sslP != 0) SSL_free(sslP);
    if (fd >= 0) close(fd);
    freeaddrinfo(addressP);
    return status;
}

/* Larger only for channels: stream URLs must stay truncated to fit. */
static UInt16 gValueCapacity = YT_JSON_VALUE_CAPACITY;

typedef struct JsonSink {
    JsonScanner scanner;
    Char value[YT_CHANNEL_TOKEN_CAPACITY];
    UInt32 bytes;
} JsonSink;

static Int16 FeedJson(void *contextP, const UInt8 *dataP, UInt16 length)
{
    JsonSink *sinkP = (JsonSink *)contextP;
    sinkP->bytes += length;
    return JsonScanFeed(&sinkP->scanner, dataP, length) == jsonOk ? 0 : 1;
}

static Boolean ApiCall(const Char *requestP, UInt16 length,
                       JsonValueProc valueProcP, JsonEndProc endProcP,
                       void *contextP)
{
    static JsonSink sink;
    UInt16 status;
    if (length == 0) {
        fprintf(stderr, "request does not fit\n");
        return false;
    }
    JsonScanInit(&sink.scanner, sink.value, gValueCapacity, valueProcP,
        endProcP, contextP);
    sink.bytes = 0;
    status = HttpsExchange(YT_API_HOST, requestP, length, FeedJson, &sink);
    if (status != 200 || JsonScanFinish(&sink.scanner) != jsonOk) {
        fprintf(stderr, "API call failed: HTTP %u, JSON status %u\n", status,
            sink.scanner.status);
        return false;
    }
    fprintf(stderr, "[%u bytes of JSON]\n", sink.bytes);
    return true;
}

static void PrintResults(const YtSearch *searchP)
{
    UInt16 i;
    for (i = 0; i < searchP->count; i++) {
        const YtSearchItem *itemP = &searchP->items[i];
        printf("%s  %-8s %s\n             %s %s | %s | %s%s\n", itemP->videoId,
            itemP->length, itemP->title, itemP->channel, itemP->channelId,
            itemP->published, itemP->views, itemP->live ? " | LIVE" : "");
    }
}

static int Search(const char *queryP, int pages)
{
    static Char request[YT_PAGE_REQUEST_CAPACITY], body[YT_PAGE_BODY_CAPACITY];
    static Char token[YT_CONTINUATION_CAPACITY];
    static YtSearch search;
    UInt16 length;
    int page;
    for (page = 1; page <= pages; page++) {
        YtSearchInit(&search, 0);
        length = page == 1
            ? YtBuildSearchRequest(&gClient, gVisitor, queryP, 0, body,
                request, sizeof(request))
            : YtBuildContinuationRequest(&gClient, gVisitor, token, body,
                request, sizeof(request));
        if (!ApiCall(request, length, YtSearchValue, YtSearchEnd, &search))
            return 1;
        SaveVisitor(search.visitor);
        if (pages > 1) printf("-- page %d\n", page);
        PrintResults(&search);
        if (search.next[0] == '\0') break;
        StrCopy(token, search.next);
    }
    return 0;
}

static int Channel(const char *channelIdP, int pages)
{
    static Char request[YT_PAGE_REQUEST_CAPACITY];
    static Char body[YT_PAGE_BODY_CAPACITY];
    static Char next[YT_CHANNEL_TOKEN_CAPACITY], token[YT_CHANNEL_TOKEN_CAPACITY];
    static YtSearch search;
    int page;
    gValueCapacity = YT_CHANNEL_TOKEN_CAPACITY;
    for (page = 0; page < pages; page++) {
        UInt16 length;
        if (page != 0 && page % 2 == 0) {
            if (next[0] == '\0') break;
            StrCopy(token, next);
        }
        length = page < 2
            ? YtBuildChannelRequest(&gClient, gVisitor, channelIdP, body,
                request, sizeof(request))
            : YtBuildChannelNextRequest(&gClient, gVisitor, token, body,
                request, sizeof(request));
        YtChannelPageInit(&search, 0, page % 2 != 0, next, sizeof(next));
        if (pages > 1)
            printf("-- page %d, request %u bytes\n", page + 1, length);
        if (!ApiCall(request, length, YtSearchValue, YtSearchEnd, &search))
            return 1;
        SaveVisitor(search.visitor);
        PrintResults(&search);
    }
    return 0;
}

static Boolean LoadPlayer(const char *videoIdP, YtPlayer *playerP, Boolean live)
{
    static Char request[YT_REQUEST_CAPACITY], body[YT_BODY_CAPACITY];
    gStreamClientP = live ? &gClient : &gPlayerClient;
    for (;;) {
        YtPlayerInit(playerP, kVideoItags, kAudioItags, 0);
        if (!ApiCall(request, YtBuildPlayerRequest(gStreamClientP, gVisitor,
                videoIdP, body, request, sizeof(request)), YtPlayerValue,
                YtPlayerEnd, playerP)) return false;
        SaveVisitor(playerP->visitor);
        if (gStreamClientP == &gClient || YtPlayerPlayable(playerP)) break;
        fprintf(stderr, "Nothing playable as %s, trying %s\n", gPlayerClient.name,
            gClient.name);
        gStreamClientP = &gClient;
    }
    printf("status: %s %s\ntitle: %s\nauthor: %s\nlength: %lu s%s\n",
        playerP->status, playerP->reason, playerP->title, playerP->author,
        (unsigned long)playerP->lengthSeconds, playerP->live ? " (live)" : "");
    if (playerP->video[0].found)
        printf("video: itag %u, %lu bytes, %lu b/s, segments %u s\n",
            playerP->video[0].itag, (unsigned long)playerP->video[0].contentLength,
            (unsigned long)playerP->video[0].bitrate, playerP->video[0].segmentSeconds);
    if (playerP->audio.found)
        printf("audio: itag %u, %lu bytes, %lu b/s, segments %u s\n",
            playerP->audio.itag, (unsigned long)playerP->audio.contentLength,
            (unsigned long)playerP->audio.bitrate, playerP->audio.segmentSeconds);
    return true;
}

static int Info(const char *videoIdP)
{
    static YtPlayer player;
    if (!LoadPlayer(videoIdP, &player, false)) return 1;
    return YtPlayerPlayable(&player) ? 0 : 3;
}

static Int16 WriteFile(void *contextP, const UInt8 *dataP, UInt16 length)
{
    return fwrite(dataP, 1, length, (FILE *)contextP) == length ? 0 : 1;
}

/* Passes one media reply to bodyProcP. */
static Boolean Fetch(const YtFormat *formatP, UInt32 sequence, UInt32 start,
                     UInt32 end, HttpBodyProc bodyProcP, FILE *fileP)
{
    static Char request[YT_REQUEST_CAPACITY];
    Char host[128];
    const Char *pathP;
    UInt16 length, status;
    if (!YtSplitUrl(formatP->url, host, sizeof(host), &pathP)) return false;
    length = YtBuildSegmentRequest(gStreamClientP, formatP->url, sequence, start,
        end, false, request, sizeof(request));
    status = HttpsExchange(host, request, length, bodyProcP, fileP);
    if (status == 200 || status == 206) return true;
    fprintf(stderr, "download failed: HTTP %u\n", status);
    return false;
}

static Boolean Download(const YtFormat *formatP, const char *pathP)
{
    FILE *fileP = fopen(pathP, "wb");
    UInt32 offset = 0;
    if (fileP == 0) return false;
    while (offset < formatP->contentLength) {
        UInt32 end = offset + CHUNK_BYTES - 1;
        if (end >= formatP->contentLength) end = formatP->contentLength - 1;
        if (!Fetch(formatP, YT_NEWEST_SEGMENT, offset, end, WriteFile, fileP))
            break;
        offset = (UInt32)ftell(fileP);
        fprintf(stderr, "\r%s: %lu / %lu", pathP, (unsigned long)offset,
            (unsigned long)formatP->contentLength);
    }
    fprintf(stderr, "\n");
    fclose(fileP);
    return offset == formatP->contentLength;
}

static Int16 Discard(void *contextP, const UInt8 *dataP, UInt16 length)
{
    (void)contextP; (void)dataP; (void)length;
    return 0;
}

/* Saves live segments from first on, whole, in a row. */
static Boolean DownloadSegments(const YtFormat *formatP, UInt32 first,
                                UInt32 count, const char *pathP)
{
    FILE *fileP = fopen(pathP, "wb");
    UInt32 i;
    if (fileP == 0) return false;
    for (i = 0; i < count; i++) {
        if (!Fetch(formatP, first + i, 0, YT_WHOLE_SEGMENT, WriteFile, fileP))
            break;
        fprintf(stderr, "\r%s: segment %lu, %ld bytes", pathP,
            (unsigned long)(first + i), ftell(fileP));
    }
    fprintf(stderr, "\n");
    fclose(fileP);
    return i == count;
}

/* Saves the last count segments of a live stream's video and sound, each
 * stream as one file of its segments in a row. */
static int Live(const char *videoIdP, const char *dirP, UInt32 count)
{
    static YtPlayer player;
    char videoPath[512], audioPath[512];
    UInt32 first;
    if (!LoadPlayer(videoIdP, &player, true)) return 1;
    if (!player.live || !YtPlayerPlayable(&player)) {
        fprintf(stderr, "not a playable live stream\n");
        return 3;
    }
    if (!Fetch(&player.audio, YT_NEWEST_SEGMENT, 0, 0, Discard, 0) || !gHasNewest) {
        fprintf(stderr, "no newest segment\n");
        return 1;
    }
    first = gNewestSegment > count ? gNewestSegment - count : 0;
    printf("newest segment %lu, saving %lu from %lu\n",
        (unsigned long)gNewestSegment, (unsigned long)count, (unsigned long)first);
    snprintf(videoPath, sizeof(videoPath), "%s/%s.live.video.mp4", dirP, videoIdP);
    snprintf(audioPath, sizeof(audioPath), "%s/%s.live.audio.mp4", dirP, videoIdP);
    return DownloadSegments(YtPlayerVideo(&player, 0), first, count, videoPath) &&
        DownloadSegments(&player.audio, first, count, audioPath) ? 0 : 1;
}

/* Host implementation of the merge I/O interface. */
static Err HostRead(void *fileP, UInt32 offset, void *bufferP, UInt32 length)
{
    if (fseek((FILE *)fileP, (long)offset, SEEK_SET) != 0) return 1;
    return fread(bufferP, 1, length, (FILE *)fileP) == length ? errNone : 1;
}

static Err HostWrite(void *fileP, const void *bufferP, UInt32 length)
{
    return fwrite(bufferP, 1, length, (FILE *)fileP) == length ? errNone : 1;
}

static Boolean HostProgress(void *contextP, UInt32 done, UInt32 total)
{
    (void)contextP;
    fprintf(stderr, "\rmerging %lu / %lu", (unsigned long)done,
        (unsigned long)total);
    return true;
}

static int Merge(const char *videoPathP, const char *audioPathP,
                 const char *outPathP)
{
    FILE *videoP = fopen(videoPathP, "rb");
    FILE *audioP = fopen(audioPathP, "rb");
    FILE *outP = fopen(outPathP, "wb");
    Mp4Io io;
    Mp4MergeResult result;
    if (videoP == 0 || audioP == 0 || outP == 0) {
        fprintf(stderr, "cannot open files\n");
        return 1;
    }
    fseek(videoP, 0, SEEK_END);
    fseek(audioP, 0, SEEK_END);
    io.readProcP = HostRead;
    io.writeProcP = HostWrite;
    io.progressProcP = HostProgress;
    io.contextP = 0;
    io.videoP = videoP;
    io.audioP = audioP;
    io.outP = outP;
    io.videoSize = (UInt32)ftell(videoP);
    io.audioSize = (UInt32)ftell(audioP);
    Mp4Merge(&io, &result);
    fprintf(stderr, "\n");
    fclose(videoP);
    fclose(audioP);
    fclose(outP);
    if (result.status != mp4MergeOk) {
        fprintf(stderr, "merge failed: status %u, detail %lu\n", result.status,
            (unsigned long)result.detail);
        return 1;
    }
    printf("merged: %lu video + %lu audio samples, %lu bytes\n",
        (unsigned long)result.videoSamples, (unsigned long)result.audioSamples,
        (unsigned long)result.outputSize);
    return 0;
}

static int Get(const char *videoIdP, const char *dirP)
{
    static YtPlayer player;
    char videoPath[512], audioPath[512], outPath[640];
    Char name[80];
    if (!LoadPlayer(videoIdP, &player, false)) return 1;
    if (!YtPlayerDownloadable(&player)) {
        fprintf(stderr, player.live ? "a live stream\n" : "not playable\n");
        return 3;
    }
    snprintf(videoPath, sizeof(videoPath), "%s/%s.video.mp4", dirP, videoIdP);
    snprintf(audioPath, sizeof(audioPath), "%s/%s.audio.mp4", dirP, videoIdP);
    TextFileName(player.title, videoIdP, ".mp4", name, sizeof(name), 0);
    snprintf(outPath, sizeof(outPath), "%s/%s", dirP, name);
    if (!Download(&player.video[0], videoPath) ||
        !Download(&player.audio, audioPath)) return 1;
    printf("output: %s\n", outPath);
    return Merge(videoPath, audioPath, outPath);
}

int main(int argc, char **argv)
{
    YtClientDefaults(&gClient);
    YtPlayerClientDefaults(&gPlayerClient);
    LoadVisitor();
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "search") == 0)
        return Search(argv[2], argc == 4 ? atoi(argv[3]) : 1);
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "channel") == 0)
        return Channel(argv[2], argc == 4 ? atoi(argv[3]) : 1);
    if (argc == 3 && strcmp(argv[1], "info") == 0) return Info(argv[2]);
    if (argc == 4 && strcmp(argv[1], "get") == 0) return Get(argv[2], argv[3]);
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "live") == 0)
        return Live(argv[2], argv[3], argc == 5 ? (UInt32)atoi(argv[4]) : 6);
    if (argc == 5 && strcmp(argv[1], "merge") == 0)
        return Merge(argv[2], argv[3], argv[4]);
    fprintf(stderr, "usage: pview search QUERY [PAGES] | channel ID [PAGES] | info ID | get ID DIR | "
        "live ID DIR [SEGMENTS] | merge VIDEO AUDIO OUT\n");
    return 2;
}
