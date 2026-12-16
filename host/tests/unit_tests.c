/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <PalmOS.h>
#include <glob.h>
#include <stdlib.h>
#include "bookmark.h"
#include "text.h"
#include "thumb.h"
#include "yt_api.h"

static int gFailures;
static const TextCodec kWestern = { textWestern, 0, 0 };

static void ExpectText(const char *nameP, const char *actualP,
                       const char *expectedP)
{
    if (strcmp(actualP, expectedP) == 0) return;
    printf("FAIL %s:\n  got      [%s]\n  expected [%s]\n", nameP, actualP,
        expectedP);
    gFailures++;
}

static void Expect(const char *nameP, int condition)
{
    if (condition) return;
    printf("FAIL %s\n", nameP);
    gFailures++;
}

static void TestUtf8ToPalm(void)
{
    Char out[64];
    const char *srcP = "Caf\xC3\xA9 \xE2\x80\x9Cquoted\xE2\x80\x9D \xE2\x82\xAC" "5";
    TextUtf8ToPalm(srcP, (UInt16)strlen(srcP), out, sizeof(out), 0);
    ExpectText("latin and cp1252 punctuation", out,
        "Caf\xE9 \x93quoted\x94 \x80" "5");

    srcP = "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD1\x96\xD1\x82 "
        "\xD0\xA9\xD0\xB5 \xD0\x87\xD0\xB6\xD0\xB0";
    TextUtf8ToPalm(srcP, (UInt16)strlen(srcP), out, sizeof(out), 0);
    ExpectText("cyrillic transliteration", out, "Pryvit Shche Yizha");

    srcP = "Hi \xF0\x9F\x98\x80\xEF\xB8\x8F there \xE4\xB8\xAD\xE6\x96\x87!";
    TextUtf8ToPalm(srcP, (UInt16)strlen(srcP), out, sizeof(out), 0);
    ExpectText("emoji dropped, unknown collapsed", out, "Hi  there ?!");

    srcP = "\xFF\xC3";
    TextUtf8ToPalm(srcP, (UInt16)strlen(srcP), out, sizeof(out), 0);
    ExpectText("invalid UTF-8", out, "?");

    TextUtf8ToPalm("abcdefgh", 8, out, 5, 0);
    ExpectText("truncation", out, "abcd");
}

static void TestJsonEscape(void)
{
    Char out[64];
    UInt16 length = 0;
    out[0] = '\0';
    Expect("json escape fits",
        TextAppendJson(out, sizeof(out), &length, "a\"b\\c\n\xE9\x80", &kWestern));
    ExpectText("json escape", out, "a\\\"b\\\\c\\u000a\xC3\xA9\xE2\x82\xAC");
    length = 0;
    out[0] = '\0';
    Expect("json escape overflow",
        !TextAppendJson(out, 4, &length, "abcdef", 0));
}

/* Japanese with CJKOS, using the table in build/host/jis.bin */
static void TestJapanese(void)
{
    static UInt8 table[48 * 1024];
    TextCodec sjis;
    Char out[64], json[64];
    UInt16 length;
    UInt32 i, mismatches = 0;
    FILE *fileP = fopen("build/host/jis.bin", "rb");
    size_t size;
    if (fileP == 0) {
        Expect("jis.bin missing", 0);
        return;
    }
    size = fread(table, 1, sizeof(table), fileP);
    fclose(fileP);
    sjis.encoding = textShiftJis;
    sjis.jisP = table;
    sjis.jisCount = (UInt16)(size / 4);

    TextUtf8ToPalm("Everybody\xE2\x80\x99s caf\xC3\xA9", 19, out, sizeof(out),
        &sjis);
    ExpectText("japanese punctuation and accents", out, "Everybody's cafe");
    TextUtf8ToPalm("\xE9\xAC\xBC\xE9\xA6\x96 \xEF\xBD\xB1", 10, out, sizeof(out),
        &sjis);
    ExpectText("shift-jis", out, "\x8B\x53\x8E\xF1 \xB1");
    TextUtf8ToPalm("\xD0\x9F\xD1\x80 \xEA\xB0\x80", 8, out, sizeof(out),
        &sjis);
    ExpectText("japanese keeps transliteration", out, "Pr ?");
    TextUtf8ToPalm("ab\xE9\xAC\xBC", 5, out, 4, &sjis);
    ExpectText("no half character at the end", out, "ab");

    length = 0;
    json[0] = '\0';
    TextAppendJson(json, sizeof(json), &length, "\x95\x5C\\", &sjis);
    ExpectText("shift-jis trail byte is not a backslash", json,
        "\xE8\xA1\xA8\\\\");
    TextFileName("\x8B\x53" "Song", "id", ".mp4", out, sizeof(out), &sjis);
    ExpectText("japanese file name", out, "Song.mp4");
    Expect("char start", TextCharStart(&sjis, "a\x95\x5C" "b", 2) == 1 &&
        TextCharStart(&sjis, "a\x95\x5C" "b", 3) == 3 &&
        TextCharStart(0, "a\x95\x5C" "b", 2) == 2);

    /* Every code survives the trip back to UTF-8, as searches take it. A
     * few characters share a code, so the character itself may change. */
    for (i = 0; i < sjis.jisCount; i++) {
        UInt16 cp = (UInt16)((table[i * 4] << 8) | table[i * 4 + 1]);
        Char utf8[8];
        utf8[0] = (Char)(cp < 0x800 ? 0xC0 | (cp >> 6) : 0xE0 | (cp >> 12));
        utf8[1] = (Char)(cp < 0x800 ? 0x80 | (cp & 0x3F)
            : 0x80 | ((cp >> 6) & 0x3F));
        utf8[2] = (Char)(cp < 0x800 ? '\0' : 0x80 | (cp & 0x3F));
        utf8[3] = '\0';
        TextUtf8ToPalm(utf8, cp < 0x800 ? 2 : 3, out, sizeof(out), &sjis);
        if (out[0] == '?' || (UInt8)out[0] < 0x80) continue;
        length = 0;
        json[0] = '\0';
        TextAppendJson(json, sizeof(json), &length, out, &sjis);
        TextUtf8ToPalm(json, length, utf8, sizeof(utf8), &sjis);
        /* Unless it is punctuation that deliberately becomes ASCII */
        if (strcmp(utf8, out) != 0 && (UInt8)utf8[0] >= 0x80) mismatches++;
    }
    Expect("shift-jis round trip", mismatches == 0);
}

static void TestFileName(void)
{
    Char out[40];
    TextFileName("Rick Astley - Never Gonna Give You Up (Official Video)",
        "dQw4w9WgXcQ", ".mp4", out, sizeof(out), 0);
    ExpectText("file name truncated to capacity", out,
        "Rick Astley - Never Gonna Give You.mp4");
    TextFileName("a/b:c*?\"<>|  d.", "id", ".mp4", out, sizeof(out), 0);
    ExpectText("file name sanitized", out, "a_b_c_d.mp4");
    TextFileName("???", "VIDEOID", ".mp4", out, sizeof(out), 0);
    ExpectText("file name fallback", out, "VIDEOID.mp4");
}

static void TestShorten(void)
{
    static const char *const kCases[][2] = {
        { "1.8B views", "1.8B" },
        { "1 view", "1" },
        { "No views", "No views" },
        { "1.2K watching", "1.2K watching" },
        { "10 years ago", "10y ago" },
        { "1 year ago", "1y ago" },
        { "2 months ago", "2mo ago" },
        { "3 weeks ago", "3w ago" },
        { "1 day ago", "1d ago" },
        { "4 hours ago", "4h ago" },
        { "30 minutes ago", "30min ago" },
        { "5 seconds ago", "5s ago" },
        { "Streamed 2 years ago", "2y ago" },
        { "Premiered 1 day ago", "Premiered 1 day ago" },
        { "2 decades ago", "2 decades ago" },
        { "10 yearsago", "10 yearsago" },
        { "", "" }
    };
    Char out[20];
    UInt16 i;
    for (i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
        TextShorten(kCases[i][0], out, sizeof(out));
        ExpectText(kCases[i][0], out, kCases[i][1]);
    }
    TextShorten("10 years ago", out, 4);
    ExpectText("shorten truncated", out, "10y");
}

static void TestVersions(void)
{
    Expect("same version", TextCompareVersions("0.1.0", "0.1.0") == 0);
    Expect("newer minor", TextCompareVersions("0.2.0", "0.1.9") > 0);
    Expect("older patch", TextCompareVersions("0.1.0", "0.1.1") < 0);
    Expect("numbers, not text", TextCompareVersions("0.10.0", "0.9.0") > 0);
    Expect("missing part is 0", TextCompareVersions("1.0", "1.0.0") == 0);
    Expect("extra part", TextCompareVersions("1.0.1", "1.0") > 0);
    Expect("suffix ignored", TextCompareVersions("1.2-beta", "1.2") == 0);
}

static void TestClientParse(void)
{
    YtClient client;
    YtClient playerClient;
    const char *textP = "# comment\r\nname = TVHTML5\nversion=7.1\n"
        "nameId=7\nunknown=1\nuserAgent=Test Agent/1.0  \n"
        "player.name=ANDROID_VR\nplayer.=x\nplayer.osName = Android\n"
        "log=192.0.2.1\n";
    YtClientDefaults(&client);
    ExpectText("live client default", client.name, "VISIONOS");
    YtClientParse(&client, "", textP, (UInt16)strlen(textP));
    ExpectText("client name", client.name, "TVHTML5");
    ExpectText("client version", client.version, "7.1");
    ExpectText("client name id", client.nameId, "7");
    ExpectText("client user agent", client.userAgent, "Test Agent/1.0");
    ExpectText("client device kept", client.deviceMake, "Apple");
    ExpectText("client skips player keys", client.osName, "visionOS");
    YtPlayerClientDefaults(&playerClient);
    ExpectText("player client default", playerClient.name, "IOS_PRODUCER");
    YtClientParse(&playerClient, YT_PLAYER_PREFIX, textP, (UInt16)strlen(textP));
    ExpectText("player client name", playerClient.name, "ANDROID_VR");
    ExpectText("player client os", playerClient.osName, "Android");
    ExpectText("player client skips plain keys", playerClient.version,
        "0.147.945");
}

static void TestVideoClient(void)
{
    YtClient video;
    Char body[YT_BODY_CAPACITY], request[YT_REQUEST_CAPACITY];
    Char visitor[YT_VISITOR_CAPACITY];
    YtPlayerClientDefaults(&video);
    memset(visitor, 'V', sizeof(visitor) - 1);
    visitor[sizeof(visitor) - 1] = '\0';
    Expect("video player request fits", YtBuildPlayerRequest(&video, visitor,
        "dQw4w9WgXcQ", body, request, sizeof(request)) != 0);
    Expect("video client headers and body agree",
        strstr(request, "X-YouTube-Client-Name: 92\r\n") != 0 &&
        strstr(request, "X-YouTube-Client-Version: 0.147.945\r\n") != 0 &&
        strstr(body, "\"clientName\":\"IOS_PRODUCER\"") != 0 &&
        strstr(body, video.userAgent) != 0);
    Expect("audio seek uses video client", YtBuildMediaRequest(&video,
        "https://a.example/v?id=1", 940383, 1071454, true, request,
        sizeof(request)) != 0 && strstr(request, "&range=940383-1071454 ") != 0 &&
        strstr(request, "User-Agent: com.google.ios.youtubeproducer/") != 0);
}

static int StartsWith(const char *textP, const char *prefixP)
{
    return strncmp(textP, prefixP, strlen(prefixP)) == 0;
}

static void TestUrls(void)
{
    YtClient client;
    Char host[64], request[YT_REQUEST_CAPACITY];
    const Char *pathP;
    UInt16 length;
    Expect("split url",
        YtSplitUrl("https://rr1---sn-abc.googlevideo.com/videoplayback?a=1",
            host, sizeof(host), &pathP) &&
        strcmp(host, "rr1---sn-abc.googlevideo.com") == 0 &&
        strcmp(pathP, "/videoplayback?a=1") == 0);
    Expect("reject http", !YtSplitUrl("http://example.com/", host,
        sizeof(host), &pathP));
    Expect("reject port", !YtSplitUrl("https://example.com:8443/", host,
        sizeof(host), &pathP));
    YtClientDefaults(&client);
    length = YtBuildMediaRequest(&client,
        "https://rr1---sn-abc.googlevideo.com/videoplayback?a=1", 100, 4194403,
        false, request, sizeof(request));
    Expect("media request built", length != 0 &&
        strncmp(request, "GET /videoplayback?a=1&range=100-4194403 HTTP/1.1\r\n"
            "Host: rr1---sn-abc.googlevideo.com\r\n", 85) == 0 &&
        strstr(request, "Connection: close\r\n\r\n") ==
            request + length - strlen("Connection: close\r\n\r\n"));
    length = YtBuildMediaRequest(&client,
        "https://rr1---sn-abc.googlevideo.com/videoplayback?a=1", 0, 99,
        true, request, sizeof(request));
    Expect("keep-alive request built", length != 0 &&
        strstr(request, "Connection: keep-alive\r\n\r\n") ==
            request + length - strlen("Connection: keep-alive\r\n\r\n"));
    length = YtBuildSegmentRequest(&client, "https://a.example/videoplayback?a=1",
        1528197, 0, YT_WHOLE_SEGMENT, true, request, sizeof(request));
    Expect("segment request", length != 0 &&
        StartsWith(request, "GET /videoplayback?a=1&sq=1528197 HTTP/1.1\r\n"));
    length = YtBuildSegmentRequest(&client, "https://a.example/videoplayback?a=1",
        12, 300, 999, true, request, sizeof(request));
    Expect("rest of a segment", length != 0 &&
        StartsWith(request, "GET /videoplayback?a=1&sq=12&range=300-999 HTTP"));
    length = YtBuildSegmentRequest(&client, "https://a.example/videoplayback",
        YT_NEWEST_SEGMENT, 0, 0, true, request, sizeof(request));
    Expect("newest segment number", length != 0 &&
        StartsWith(request, "GET /videoplayback?range=0-0 HTTP"));
}

static void TestRedirects(void)
{
    Char url[96];
    strcpy(url, "https://old.example/x?a=1");
    Expect("redirect applied", YtApplyRedirect(url, sizeof(url),
        "https://rr3---sn-x.googlevideo.com/videoplayback?expire=1&range=0-4194303&id=ab"));
    ExpectText("redirect drops range", url,
        "https://rr3---sn-x.googlevideo.com/videoplayback?expire=1&id=ab");
    YtApplyRedirect(url, sizeof(url), "https://a.example/v?range=5-9&b=2");
    ExpectText("redirect drops leading range", url, "https://a.example/v?b=2");
    YtApplyRedirect(url, sizeof(url), "https://a.example/v?b=2&range=5-9");
    ExpectText("redirect drops trailing range", url, "https://a.example/v?b=2");
    YtApplyRedirect(url, sizeof(url), "https://a.example/v?range=5-9");
    ExpectText("redirect without parameters", url, "https://a.example/v");
    YtApplyRedirect(url, sizeof(url), "https://a.example/v?sq=7&b=2&range=5-9");
    ExpectText("redirect drops the segment", url, "https://a.example/v?b=2");
    YtApplyRedirect(url, sizeof(url), "https://a.example/v?arange=1&rangex=2");
    ExpectText("redirect keeps similar names", url,
        "https://a.example/v?arange=1&rangex=2");
    Expect("redirect to http refused", !YtApplyRedirect(url, sizeof(url),
        "http://a.example/v"));
    Expect("redirect too long refused", !YtApplyRedirect(url, 16,
        "https://a.example/v"));
    ExpectText("refused redirect leaves the url", url,
        "https://a.example/v?arange=1&rangex=2");
}

static void TestApiRequests(void)
{
    YtClient client;
    static Char body[YT_PAGE_BODY_CAPACITY], request[YT_PAGE_REQUEST_CAPACITY];
    static Char token[YT_CONTINUATION_CAPACITY];
    Char visitor[YT_VISITOR_CAPACITY];
    const char *bodyP;
    UInt16 length;
    YtClientDefaults(&client);
    length = YtBuildSearchRequest(&client, "", "caf\xE9 \"x\"", &kWestern, body, request,
        sizeof(request));
    bodyP = strstr(request, "\r\n\r\n");
    Expect("search request built", length != 0 && bodyP != 0);
    if (bodyP != 0) {
        char expectedLength[48];
        snprintf(expectedLength, sizeof(expectedLength), "Content-Length: %zu",
            strlen(bodyP + 4));
        Expect("search content length", strstr(request, expectedLength) != 0);
        Expect("search query escaped",
            strstr(bodyP, "\"query\":\"caf\xC3\xA9 \\\"x\\\"\"}") != 0);
        Expect("no visitor header", strstr(request, "X-Goog-Visitor-Id") == 0);
    }
    memset(visitor, 'V', 450);
    visitor[450] = '\0';
    length = YtBuildPlayerRequest(&client, visitor, "dQw4w9WgXcQ", body,
        request, sizeof(request));
    Expect("player request with long visitor fits", length != 0 &&
        strstr(request, "X-Goog-Visitor-Id: VVVV") != 0 &&
        strstr(request, "\"videoId\":\"dQw4w9WgXcQ\"") != 0);
    length = YtBuildContinuationRequest(&client, "", "EtsDEg%3D%3D", body,
        request, sizeof(request));
    Expect("continuation request", length != 0 &&
        strncmp(request, "POST /youtubei/v1/search?", 25) == 0 &&
        strstr(request, ",\"continuation\":\"EtsDEg%3D%3D\"}") != 0);
    length = YtBuildChannelRequest(&client, visitor, "UC012345678901234567890a",
        body, request, sizeof(request));
    Expect("channel request", length != 0 &&
        strncmp(request, "POST /youtubei/v1/browse?", 25) == 0 &&
        strstr(request, "\"browseId\":\"UC012345678901234567890a\",\"params\":\"") != 0);
    memset(token, 'T', sizeof(token) - 1);
    Expect("longest search token fits", YtBuildContinuationRequest(&client,
        visitor, token, body, request, sizeof(request)) != 0);
    Expect("player request too small buffer", YtBuildPlayerRequest(&client,
        visitor, "dQw4w9WgXcQ", body, request, 600) == 0);
    length = YtBuildThumbRequest(&client, "dQw4w9WgXcQ", true, request,
        sizeof(request));
    Expect("thumbnail request", length != 0 && strncmp(request,
        "GET /vi/dQw4w9WgXcQ/default.jpg HTTP/1.1\r\nHost: i.ytimg.com\r\n",
        58) == 0 && strstr(request, "Connection: keep-alive\r\n\r\n") != 0);
}

static long ReadSample(const char *pathP, UInt8 *dataP, long capacity)
{
    FILE *fileP = fopen(pathP, "rb");
    long length;
    if (fileP == 0) return -1;
    length = (long)fread(dataP, 1, (size_t)capacity, fileP);
    fclose(fileP);
    return length;
}

/* Each quality's itag gets its own slot, with where its index ends. */
static void TestPlayerFormats(void)
{
    static const UInt16 kVideo[] = { 160, 133, 0 }, kAudio[] = { 140, 139, 0 };
    static YtPlayer player;
    static Char value[YT_JSON_VALUE_CAPACITY];
    JsonScanner scanner;
    long length, done;
    UInt8 *dataP = (UInt8 *)malloc(1 << 20);
    length = dataP != 0 ? ReadSample("testdata/player-visionos.json", dataP, 1 << 20) : -1;
    Expect("player reply readable", length > 0);
    if (length <= 0) {
        free(dataP);
        return;
    }
    YtPlayerInit(&player, kVideo, kAudio, &kWestern);
    JsonScanInit(&scanner, value, sizeof(value), YtPlayerValue, YtPlayerEnd, &player);
    for (done = 0; done < length; done += 4096)
        JsonScanFeed(&scanner, dataP + done,
            (UInt16)(length - done < 4096 ? length - done : 4096));
    free(dataP);
    Expect("player reply parsed", JsonScanFinish(&scanner) == jsonOk);
    Expect("144p found", player.video[0].found && player.video[0].itag == 160 &&
        player.video[0].contentLength == 2058142UL && player.video[0].indexEnd == 1227);
    Expect("240p found", player.video[1].found && player.video[1].itag == 133 &&
        player.video[1].contentLength == 4310122UL && player.video[1].indexEnd == 1228);
    Expect("preferred audio", player.audio.found && player.audio.itag == 140 &&
        player.audio.indexEnd == 1019);
    Expect("choice offered", YtPlayerVideo(&player, 1) == &player.video[1]);
    player.video[1].found = false;
    Expect("missing choice falls back", YtPlayerVideo(&player, 1) == &player.video[0]);
}

static void ParsePlayer(YtPlayer *playerP, const char *jsonP)
{
    static const UInt16 kVideo[] = { 160, 133, 0 }, kAudio[] = { 140, 139, 0 };
    static Char value[YT_JSON_VALUE_CAPACITY];
    JsonScanner scanner;
    YtPlayerInit(playerP, kVideo, kAudio, &kWestern);
    JsonScanInit(&scanner, value, sizeof(value), YtPlayerValue, YtPlayerEnd, playerP);
    JsonScanFeed(&scanner, (const UInt8 *)jsonP, (UInt16)strlen(jsonP));
    Expect("audio tracks parsed", JsonScanFinish(&scanner) == jsonOk);
}

/* Live formats have no length but segments; isLive comes after them. */
static void TestLiveFormats(void)
{
    static YtPlayer player;
    ParsePlayer(&player, "{\"playabilityStatus\":{\"status\":\"OK\"},"
        "\"streamingData\":{\"adaptiveFormats\":["
        "{\"itag\":160,\"url\":\"https://a.example/v\",\"bitrate\":192223,"
        "\"targetDurationSec\":5,\"maxDvrDurationSec\":43200},"
        "{\"itag\":140,\"url\":\"https://a.example/a\",\"bitrate\":144000,"
        "\"targetDurationSec\":5}]},"
        "\"videoDetails\":{\"isLive\":true,\"lengthSeconds\":\"0\"}}");
    Expect("live video found", player.video[0].found &&
        player.video[0].segmentSeconds == 5 && player.video[0].bitrate == 192223 &&
        player.video[0].contentLength == 0);
    Expect("live audio found", player.audio.found && player.audio.segmentSeconds == 5);
    Expect("live plays", player.live && YtPlayerPlayable(&player));
    Expect("live does not download", !YtPlayerDownloadable(&player));
    ParsePlayer(&player, "{\"playabilityStatus\":{\"status\":\"OK\"},"
        "\"streamingData\":{\"adaptiveFormats\":["
        "{\"itag\":160,\"url\":\"https://a.example/v\",\"targetDurationSec\":5},"
        "{\"itag\":140,\"url\":\"https://a.example/a\",\"contentLength\":\"9\"}]},"
        "\"videoDetails\":{\"isLive\":false}}");
    Expect("segments without live refused", !YtPlayerPlayable(&player));
}

/* The default track of a dubbed video wins, wherever it is listed. */
static void TestAudioTracks(void)
{
    static YtPlayer player;
    ParsePlayer(&player, "{\"streamingData\":{\"adaptiveFormats\":["
        "{\"itag\":140,\"url\":\"https://a/de\",\"contentLength\":\"10\","
        "\"audioTrack\":{\"id\":\"de-DE.10\",\"audioIsDefault\":false}},"
        "{\"itag\":139,\"url\":\"https://a/en139\",\"contentLength\":\"11\","
        "\"audioTrack\":{\"id\":\"en-US.4\",\"audioIsDefault\":true}},"
        "{\"itag\":140,\"url\":\"https://a/en\",\"contentLength\":\"12\","
        "\"audioTrack\":{\"id\":\"en-US.4\",\"audioIsDefault\":true}},"
        "{\"itag\":140,\"url\":\"https://a/fr\",\"contentLength\":\"13\","
        "\"audioTrack\":{\"id\":\"fr-FR.10\",\"audioIsDefault\":false}}]}}");
    ExpectText("default track, preferred itag", player.audio.url, "https://a/en");
    ParsePlayer(&player, "{\"streamingData\":{\"adaptiveFormats\":["
        "{\"itag\":140,\"url\":\"https://a/de\",\"contentLength\":\"10\","
        "\"audioTrack\":{\"id\":\"de-DE.10\",\"audioIsDefault\":false}},"
        "{\"itag\":139,\"url\":\"https://a/en139\",\"contentLength\":\"11\","
        "\"audioTrack\":{\"id\":\"en-US.4\",\"audioIsDefault\":true}}]}}");
    ExpectText("default track over a better itag", player.audio.url, "https://a/en139");
    ParsePlayer(&player, "{\"streamingData\":{\"adaptiveFormats\":["
        "{\"itag\":139,\"url\":\"https://a/139\",\"contentLength\":\"10\"},"
        "{\"itag\":140,\"url\":\"https://a/140\",\"contentLength\":\"11\"},"
        "{\"itag\":140,\"url\":\"https://a/140b\",\"contentLength\":\"12\"}]}}");
    ExpectText("one language: first preferred itag", player.audio.url, "https://a/140");
}

static void ScanSearch(YtSearch *searchP, const char *jsonP)
{
    static Char value[YT_CHANNEL_TOKEN_CAPACITY];
    JsonScanner scanner;
    JsonScanInit(&scanner, value, sizeof(value), YtSearchValue, YtSearchEnd, searchP);
    JsonScanFeed(&scanner, (const UInt8 *)jsonP, (UInt16)strlen(jsonP));
    Expect("search page parsed", JsonScanFinish(&scanner) == jsonOk);
}

static void ParseSearch(YtSearch *searchP, const char *jsonP)
{
    YtSearchInit(searchP, &kWestern);
    ScanSearch(searchP, jsonP);
}

/* A reply of count videos, with a next token of tokenLength bytes */
static void MakeChannelReply(char *jsonP, size_t capacity, int count, int tokenLength)
{
    size_t used = (size_t)snprintf(jsonP, capacity,
        "{\"continuationContents\":{\"itemSectionContinuation\":{\"contents\":[");
    int i;
    for (i = 0; i < count; i++)
        used += (size_t)snprintf(jsonP + used, capacity - used,
            "%s{\"compactVideoRenderer\":{\"videoId\":\"v%02d\","
            "\"lengthText\":{\"simpleText\":\"1:00\"}}}", i != 0 ? "," : "", i);
    used += (size_t)snprintf(jsonP + used, capacity - used,
        "],\"continuations\":[{\"nextContinuationData\":{\"continuation\":\"");
    memset(jsonP + used, 'T', (size_t)tokenLength);
    used += (size_t)tokenLength;
    snprintf(jsonP + used, capacity - used, "\"}}]}}}");
}

/* A reply splits over two pages, whatever its length. */
static void TestChannelPages(void)
{
    static YtSearch search;
    static char json[32768];
    static Char next[YT_CHANNEL_TOKEN_CAPACITY], body[YT_PAGE_BODY_CAPACITY];
    static Char request[YT_PAGE_REQUEST_CAPACITY];
    Char visitor[YT_VISITOR_CAPACITY];
    YtClient client;
    UInt16 length;
    MakeChannelReply(json, sizeof(json), 30, 4216);
    YtChannelPageInit(&search, &kWestern, false, next, sizeof(next));
    ScanSearch(&search, json);
    Expect("first half", search.count == 15 && search.more &&
        strcmp(search.items[14].videoId, "v14") == 0);
    Expect("long token kept", strlen(next) == 4216);
    YtChannelPageInit(&search, &kWestern, true, next, sizeof(next));
    ScanSearch(&search, json);
    Expect("second half", search.count == 15 && !search.more &&
        strcmp(search.items[0].videoId, "v15") == 0 &&
        strcmp(search.items[14].videoId, "v29") == 0);
    MakeChannelReply(json, sizeof(json), 20, 8);
    YtChannelPageInit(&search, &kWestern, true, next, sizeof(next));
    ScanSearch(&search, json);
    Expect("short second half", search.count == 5 && !search.more);
    MakeChannelReply(json, sizeof(json), 12, 8);
    YtChannelPageInit(&search, &kWestern, false, next, sizeof(next));
    ScanSearch(&search, json);
    Expect("short first half", search.count == 12 && !search.more);
    MakeChannelReply(json, sizeof(json), 1, 4700);
    YtChannelPageInit(&search, &kWestern, false, next, sizeof(next));
    ScanSearch(&search, json);
    ExpectText("token too long", next, "");
    /* The largest token and visitor must fit the request. */
    YtClientDefaults(&client);
    memset(visitor, 'V', 450);
    visitor[450] = '\0';
    memset(next, 'T', YT_CHANNEL_TOKEN_CAPACITY - 1);
    next[YT_CHANNEL_TOKEN_CAPACITY - 1] = '\0';
    length = YtBuildChannelNextRequest(&client, visitor, next, body, request,
        sizeof(request));
    Expect("largest channel request fits", length != 0 &&
        strncmp(request, "POST /youtubei/v1/browse?", 25) == 0);
}

/* The first page and the ones after it keep the next page's token in
 * different places. */
static void TestSearchPages(void)
{
    static YtSearch search;
    ParseSearch(&search, "{\"contents\":{\"sectionListRenderer\":{"
        "\"contents\":[{\"itemSectionRenderer\":{\"contents\":["
        "{\"compactVideoRenderer\":{\"videoId\":\"aaaaaaaaaaa\","
        "\"lengthText\":{\"simpleText\":\"1:00\"}}}],"
        "\"continuations\":[{\"nextContinuationData\":{\"continuation\":\"T2\"}}]}}],"
        "\"continuations\":[{\"reloadContinuationData\":{\"continuation\":\"R\"}}]}}}");
    Expect("first page", search.count == 1);
    ExpectText("no byline, no channel", search.items[0].channelId, "");
    ExpectText("first page's next token", search.next, "T2");
    ParseSearch(&search, "{\"continuationContents\":{\"itemSectionContinuation\":{"
        "\"contents\":[{\"compactVideoRenderer\":{\"videoId\":\"bbbbbbbbbbb\","
        "\"lengthText\":{\"simpleText\":\"2:00\"}}}],"
        "\"continuations\":[{\"nextContinuationData\":{\"continuation\":\"T3\"}}]}}}");
    Expect("later page", search.count == 1 &&
        strcmp(search.items[0].videoId, "bbbbbbbbbbb") == 0);
    ExpectText("later page's next token", search.next, "T3");
    ParseSearch(&search, "{\"continuationContents\":{\"itemSectionContinuation\":{"
        "\"contents\":[]}}}");
    ExpectText("last page", search.next, "");
    ParseSearch(&search, "{\"contents\":[{\"compactVideoRenderer\":{"
        "\"videoId\":\"ccccccccccc\",\"longBylineText\":{\"runs\":[{\"text\":\"Abc\","
        "\"navigationEndpoint\":{\"browseEndpoint\":{\"browseId\":\"UCabc\"}}},"
        "{\"text\":\"Def\",\"navigationEndpoint\":{\"browseEndpoint\":"
        "{\"browseId\":\"UCdef\"}}}]},\"lengthText\":{\"simpleText\":\"3:00\"}}}]}");
    ExpectText("byline's first channel", search.items[0].channelId, "UCabc");
    TestChannelPages();
}

/* Sum of channel differences between RGB565 pixels and 8-bit RGB */
static long Difference(const UInt16 *pixelsP, const UInt8 *rgbP, long count)
{
    long error = 0, j;
    for (j = 0; j < count; j++) {
        UInt16 p = pixelsP[j];
        error += labs((long)((p >> 8) & 0xF8) - (rgbP[3 * j] & 0xF8));
        error += labs((long)((p >> 3) & 0xFC) - (rgbP[3 * j + 1] & 0xFC));
        error += labs((long)((p << 3) & 0xF8) - (rgbP[3 * j + 2] & 0xF8));
    }
    return error;
}

/* Thumbnails in testdata/thumbs/, each with Pillow's pixels for the same
 * rows in a .rgb file next to it. The decoders round and upsample color
 * differently, so only the average difference is checked: about 5 for
 * saturated pictures, 25 or more if rows are off by one. */
static void TestThumbnails(void)
{
    static UInt8 jpeg[THUMB_JPEG_CAPACITY];
    static UInt8 reference[THUMB_WIDTH * THUMB_HEIGHT * 3];
    static UInt8 list[THUMB_LIST_WIDTH * THUMB_LIST_HEIGHT * 3];
    static UInt16 pixels[THUMB_WIDTH * THUMB_HEIGHT];
    static UInt8 work[THUMB_WORK_SIZE];
    const long fullCount = THUMB_WIDTH * THUMB_HEIGHT;
    const long listCount = THUMB_LIST_WIDTH * THUMB_LIST_HEIGHT;
    glob_t found;
    size_t i;
    memset(jpeg, 0x5A, sizeof(jpeg));
    Expect("not a JPEG", !ThumbDecode(jpeg, sizeof(jpeg), pixels, work, false));
    if (glob("testdata/thumbs/*.jpg", 0, 0, &found) != 0) return;
    for (i = 0; i < found.gl_pathc; i++) {
        const char *pathP = found.gl_pathv[i];
        char referencePath[256];
        long length = ReadSample(pathP, jpeg, sizeof(jpeg));
        int x, y, c;
        snprintf(referencePath, sizeof(referencePath), "%.*s.rgb",
            (int)(strlen(pathP) - 4), pathP);
        if (length <= 0 || ReadSample(referencePath, reference,
                sizeof(reference)) != (long)sizeof(reference)) {
            Expect(pathP, 0);
            continue;
        }
        Expect("thumbnail truncated", !ThumbDecode(jpeg, (UInt16)(length / 2),
            pixels, work, false));
        Expect(pathP, ThumbDecode(jpeg, (UInt16)length, pixels, work, false) &&
            Difference(pixels, reference, fullCount) <= 8 * fullCount * 3);
        /* The list size is the middle of the full one. */
        for (y = 0; y < THUMB_LIST_HEIGHT; y++)
            for (x = 0; x < THUMB_LIST_WIDTH; x++)
                for (c = 0; c < 3; c++)
                    list[(y * THUMB_LIST_WIDTH + x) * 3 + c] = reference[
                        ((y + (THUMB_HEIGHT - THUMB_LIST_HEIGHT) / 2) *
                        THUMB_WIDTH + x + (THUMB_WIDTH - THUMB_LIST_WIDTH) / 2) * 3 + c];
        Expect("list thumbnail", ThumbDecode(jpeg, (UInt16)length, pixels,
            work, true) && Difference(pixels, list, listCount) <= 8 * listCount * 3);
    }
    globfree(&found);
}

static void TestThumbBadge(void)
{
    static UInt16 plain[THUMB_LIST_WIDTH * THUMB_LIST_HEIGHT];
    static UInt16 badge[THUMB_LIST_WIDTH * THUMB_LIST_HEIGHT];
    int x, y, changed = 0, white = 0;
    for (y = 0; y < THUMB_LIST_HEIGHT; y++)
        for (x = 0; x < THUMB_LIST_WIDTH; x++)
            plain[y * THUMB_LIST_WIDTH + x] = 0x4A69;
    memcpy(badge, plain, sizeof(plain));
    ThumbBadge(badge, THUMB_LIST_WIDTH, THUMB_LIST_HEIGHT, "");
    ThumbBadge(badge, THUMB_LIST_WIDTH, THUMB_LIST_HEIGHT, "live");
    Expect("empty duration", memcmp(plain, badge, sizeof(plain)) == 0);
    ThumbBadge(badge, THUMB_LIST_WIDTH, THUMB_LIST_HEIGHT, "1:02:03");
    for (y = 0; y < THUMB_LIST_HEIGHT; y++)
        for (x = 0; x < THUMB_LIST_WIDTH; x++) {
            UInt16 p = badge[y * THUMB_LIST_WIDTH + x];
            if (p == plain[y * THUMB_LIST_WIDTH + x]) continue;
            changed++;
            white += p == 0xFFFF;
            Expect("badge outside its corner", x >= THUMB_LIST_WIDTH / 3 &&
                y >= THUMB_LIST_HEIGHT - 20);
        }
    Expect("badge box", changed > 40 * 10);
    Expect("badge text", white > 20);
    ThumbPlaceholder(plain, THUMB_LIST_WIDTH, THUMB_LIST_HEIGHT, "12:34");
    Expect("placeholder gray", plain[0] == 0xE71C &&
        plain[THUMB_LIST_WIDTH * THUMB_LIST_HEIGHT / 2] == 0xE71C);
    Expect("placeholder badge", plain[(THUMB_LIST_HEIGHT - 6) * THUMB_LIST_WIDTH +
        THUMB_LIST_WIDTH - 5] != 0xE71C);
}

/* On the larger thumbnail the badge keeps its size, in that corner. */
static void TestDetailBadge(void)
{
    static UInt16 list[THUMB_LIST_WIDTH * THUMB_LIST_HEIGHT];
    static UInt16 full[THUMB_WIDTH * THUMB_HEIGHT];
    int x, y, listChanged = 0, fullChanged = 0;
    ThumbPlaceholder(list, THUMB_LIST_WIDTH, THUMB_LIST_HEIGHT, "3:33");
    ThumbPlaceholder(full, THUMB_WIDTH, THUMB_HEIGHT, "3:33");
    for (y = 0; y < THUMB_LIST_HEIGHT; y++)
        for (x = 0; x < THUMB_LIST_WIDTH; x++)
            listChanged += list[y * THUMB_LIST_WIDTH + x] != 0xE71C;
    for (y = 0; y < THUMB_HEIGHT; y++)
        for (x = 0; x < THUMB_WIDTH; x++) {
            UInt16 p = full[y * THUMB_WIDTH + x];
            if (p == 0xE71C) continue;
            fullChanged++;
            if (x < THUMB_WIDTH - (THUMB_LIST_WIDTH - THUMB_LIST_WIDTH / 3) ||
                    y < THUMB_HEIGHT - 20) {
                Expect("detail badge outside its corner", 0);
                continue;
            }
            Expect("detail badge matches the list's", p == list[
                (y - (THUMB_HEIGHT - THUMB_LIST_HEIGHT)) * THUMB_LIST_WIDTH +
                x - (THUMB_WIDTH - THUMB_LIST_WIDTH)]);
        }
    Expect("detail badge drawn", fullChanged > 0 && fullChanged == listChanged);
}

static void TestBookmarks(void)
{
    YtSearchItem item, back;
    Char record[BOOKMARK_CAPACITY];
    UInt16 length, i;
    MemSet(&item, sizeof(item), 0);
    StrCopy(item.videoId, "dQw4w9WgXcQ");
    StrCopy(item.title, "Caf\xE9 \x93quoted\x94");
    StrCopy(item.channel, "Channel");
    StrCopy(item.channelId, "UCuAXFkgsw1L7xaCfnd5JJOw");
    StrCopy(item.length, "3:33");
    StrCopy(item.views, "1.8B views");
    item.live = true;
    length = BookmarkPack(&item, &kWestern, record, sizeof(record));
    Expect("bookmark packs", length != 0);
    Expect("bookmark is utf-8", memcmp(record + 13, "Caf\xC3\xA9 \xE2\x80\x9C",
        9) == 0);
    ExpectText("bookmark video id", BookmarkVideoId(record, length),
        "dQw4w9WgXcQ");
    Expect("bookmark unpacks",
        BookmarkUnpack(record, length, &kWestern, &back));
    ExpectText("bookmark title", back.title, item.title);
    ExpectText("bookmark channel", back.channel, item.channel);
    ExpectText("bookmark channel id", back.channelId, item.channelId);
    ExpectText("bookmark length", back.length, item.length);
    Expect("bookmark drops the rest", back.views[0] == '\0' && !back.live);
    {
        UInt16 thumbLength = 1;
        Expect("bookmark without thumbnail",
            BookmarkThumb(record, length, &thumbLength) == 0 &&
            thumbLength == 0);
        /* A JPEG after the text, which may hold NULs */
        memcpy(record + length, "\xFF\xD8\0\xFF\xD9", 5);
        Expect("bookmark thumbnail",
            BookmarkThumb(record, length + 5, &thumbLength) ==
            (const UInt8 *)record + length && thumbLength == 5);
        Expect("bookmark with thumbnail unpacks",
            BookmarkUnpack(record, length + 5, &kWestern, &back) &&
            strcmp(back.title, item.title) == 0);
    }

    /* Every cut short of the whole record is refused. */
    for (i = 0; i < length; i++)
        Expect("bookmark cut", !BookmarkUnpack(record, i, &kWestern, &back) &&
            BookmarkVideoId(record, i) == 0);
    record[0] = BOOKMARK_VERSION + 1;
    Expect("bookmark version", !BookmarkUnpack(record, length, &kWestern,
        &back));
    Expect("bookmark too small", BookmarkPack(&item, &kWestern, record, 30) == 0);
    item.videoId[0] = '\0';
    length = BookmarkPack(&item, &kWestern, record, sizeof(record));
    Expect("bookmark needs a video id", length != 0 &&
        !BookmarkUnpack(record, length, &kWestern, &back));

    /* The longest titles and channels still fit, three bytes a character. */
    MemSet(item.title, sizeof(item.title) - 1, 0x80);
    MemSet(item.channel, sizeof(item.channel) - 1, 0x80);
    StrCopy(item.videoId, "dQw4w9WgXcQ");
    Expect("bookmark capacity",
        BookmarkPack(&item, &kWestern, record, sizeof(record)) != 0);
}

int main(void)
{
    TestUtf8ToPalm();
    TestJsonEscape();
    TestFileName();
    TestJapanese();
    TestShorten();
    TestVersions();
    TestClientParse();
    TestVideoClient();
    TestUrls();
    TestRedirects();
    TestApiRequests();
    TestPlayerFormats();
    TestAudioTracks();
    TestLiveFormats();
    TestSearchPages();
    TestThumbnails();
    TestThumbBadge();
    TestDetailBadge();
    TestBookmarks();
    if (gFailures != 0) {
        printf("%d unit test(s) failed\n", gFailures);
        return 1;
    }
    printf("unit tests ok\n");
    return 0;
}
