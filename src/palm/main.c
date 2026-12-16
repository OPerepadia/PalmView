/* SPDX-License-Identifier: GPL-3.0-or-later */

/* PalmView: search YouTube, download a video's 144p H.264 and AAC streams
 * over PalmTLS, merge them into one MP4 on the memory card, and play it. */

#include <PalmOS.h>
#include <PenInputMgr.h>

#include "app.h"
#include "bookmarks.h"
#include "detail.h"
#include "download.h"
#include "palm_tls.h"
#include "player.h"
#include "resource.h"
#include "results.h"
#include "saved.h"
#include "thumbs.h"

#define ARM_TIMEOUT_SECONDS 30
#define M68K_TIMEOUT_SECONDS 600
#define STEP_SLICE_TICKS 10
#define CLIENT_FILE STORE_DIR "/client.txt"
#define CLIENT_FILE_CAPACITY 2048
#define PREFS_ID 0
#define PREFS_VERSION 4



/* Small helpers */

void *GetObject(UInt16 id)
{
    FormType *formP = FrmGetActiveForm();
    return FrmGetObjectPtr(formP, FrmGetObjectIndex(formP, id));
}

Boolean OnForm(UInt16 formId)
{
    return FrmGetActiveFormID() == formId;
}

Boolean OnListForm(void)
{
    return OnForm(MainForm) || OnForm(ChannelForm) || OnForm(BookmarksForm);
}

/* Copies srcP as it fits width in the current font, cut with "..." */
void FitText(const TextCodec *codecP, Char *dstP, const Char *srcP, Coord width)
{
    const Char *ellipsisP = TextEllipsis(codecP);
    UInt16 length = StrLen(srcP), ellipsis = StrLen(ellipsisP);
    if (FntCharsWidth(srcP, (Int16)length) <= width) {
        StrCopy(dstP, srcP);
        return;
    }
    while (length > 0 && FntCharsWidth(srcP, (Int16)length) +
            FntCharsWidth(ellipsisP, (Int16)ellipsis) > width)
        length = TextCharStart(codecP, srcP, (UInt16)(length - 1));
    MemMove(dstP, srcP, length);
    StrCopy(dstP + length, ellipsisP);
}

void Append(Char *dstP, UInt16 capacity, const Char *textP)
{
    UInt16 length = StrLen(dstP);
    TextAppend(dstP, capacity, &length, textP);
}

void AppendNumber(Char *dstP, UInt16 capacity, UInt32 value)
{
    UInt16 length = StrLen(dstP);
    TextAppendUInt32(dstP, capacity, &length, value);
}

void AppendHex(Char *dstP, UInt16 capacity, UInt16 value)
{
    static const Char kDigits[] = "0123456789ABCDEF";
    Char text[7];
    UInt16 i;
    text[0] = '0';
    text[1] = 'x';
    for (i = 0; i < 4; i++)
        text[2 + i] = kDigits[(value >> (12 - 4 * i)) & 0x0F];
    text[6] = '\0';
    Append(dstP, capacity, text);
}

/* "1.4 MB" */
void AppendSize(Char *dstP, UInt16 capacity, UInt32 bytes)
{
    AppendNumber(dstP, capacity, bytes / 1048576UL);
    Append(dstP, capacity, ".");
    AppendNumber(dstP, capacity, (bytes % 1048576UL) * 10UL / 1048576UL);
    Append(dstP, capacity, " MB");
}

/* "2.3 s" */
void AppendSeconds(Char *dstP, UInt16 capacity, UInt32 ticks)
{
    UInt32 perSecond = SysTicksPerSecond();
    UInt32 tenths = ticks * 10UL / perSecond;
    AppendNumber(dstP, capacity, tenths / 10UL);
    Append(dstP, capacity, ".");
    AppendNumber(dstP, capacity, tenths % 10UL);
    Append(dstP, capacity, " s");
}

/* "1:05" or "1:02:05" */
void AppendClock(Char *dstP, UInt16 capacity, UInt32 ms)
{
    UInt32 seconds = ms / 1000UL;
    if (seconds >= 3600UL) {
        AppendNumber(dstP, capacity, seconds / 3600UL);
        Append(dstP, capacity, seconds % 3600UL < 600UL ? ":0" : ":");
        seconds %= 3600UL;
    }
    AppendNumber(dstP, capacity, seconds / 60UL);
    Append(dstP, capacity, seconds % 60UL < 10UL ? ":0" : ":");
    AppendNumber(dstP, capacity, seconds % 60UL);
}

void SetFieldText(UInt16 fieldId, Char *textP)
{
    FieldType *fieldP = (FieldType *)GetObject(fieldId);
    FldSetTextPtr(fieldP, textP);
    FldRecalculateField(fieldP, true);
    FldDrawField(fieldP);
}

void SetProgressText(AppState *s, const Char *textP)
{
    StrNCopy(s->progress, textP, sizeof(s->progress) - 1);
    s->progress[sizeof(s->progress) - 1] = '\0';
    if (OnForm(DetailForm)) SetFieldText(ProgressField, s->progress);
}

void ShowObject(UInt16 id, Boolean visible)
{
    FormType *formP = FrmGetActiveForm();
    UInt16 index = FrmGetObjectIndex(formP, id);
    if (visible) FrmShowObject(formP, index);
    else FrmHideObject(formP, index);
}

void DrawProgressBar(const AppState *s)
{
    FormType *formP;
    RectangleType bounds, fill, frame;
    if (!OnForm(DetailForm)) return;
    formP = FrmGetActiveForm();
    FrmGetObjectBounds(formP, FrmGetObjectIndex(formP, ProgressGadget),
        &bounds);
    /* The frame is drawn just outside the bounds. */
    frame = bounds;
    frame.topLeft.x--;
    frame.topLeft.y--;
    frame.extent.x += 2;
    frame.extent.y += 2;
    WinEraseRectangle(&frame, 0);
    if (s->percent == 0 && s->task != taskDownload) return;
    WinDrawRectangleFrame(rectangleFrame, &bounds);
    WinPushDrawState();
    WinSetForeColor(UIColorGetTableEntryIndex(UIFormFrame));
    fill = bounds;
    fill.extent.x = (Coord)((UInt32)bounds.extent.x * s->percent / 100UL);
    WinDrawRectangle(&fill, 0);
    WinPopDrawState();
}

/* Libraries */

static Err OpenTlsLibrary(AppState *s)
{
    Err error = SysLibFind(PALM_TLS_LIB_NAME, &s->tlsRefNum);
    if (error != errNone) {
        error = SysLibLoad(sysFileTLibrary, PALM_TLS_LIB_CREATOR,
            &s->tlsRefNum);
        if (error != errNone) return error;
        s->tlsLoaded = true;
    }
    error = PalmTlsLibOpen(s->tlsRefNum);
    if (error != errNone) return error;
    s->tlsOpen = true;
    error = PalmTlsLibGetCapabilities(s->tlsRefNum, &s->tlsCapabilities);
    if (error != errNone) return error;
    if ((s->tlsCapabilities & (PALM_TLS_CAP_TLS_1_2 | PALM_TLS_CAP_TLS_1_3)) == 0 ||
        (s->tlsCapabilities & (PALM_TLS_CAP_SESSIONS | PALM_TLS_CAP_CA_STORE |
            PALM_TLS_CAP_COOPERATIVE_IO)) != (PALM_TLS_CAP_SESSIONS |
            PALM_TLS_CAP_CA_STORE | PALM_TLS_CAP_COOPERATIVE_IO))
        return sysErrParamErr;
    return errNone;
}

static void CloseTlsLibrary(AppState *s)
{
    if (s->tlsOpen) PalmTlsLibClose(s->tlsRefNum);
    if (s->tlsLoaded) SysLibRemove(s->tlsRefNum);
}

static Err ConfigureNetwork(AppState *s)
{
    Boolean native = (s->tlsCapabilities & PALM_TLS_CAP_NATIVE_ARM) != 0;
    const UInt8 *trustP;
    s->trustH = DmGetResource('cert', TrustCertificates);
    if (s->trustH == 0) return dmErrResourceNotFound;
    trustP = (const UInt8 *)MemHandleLock(s->trustH);
    MemSet(&s->netConfig, sizeof(s->netConfig), 0);
    s->netConfig.tlsRefNum = s->tlsRefNum;
    s->netConfig.tlsProtocol = (s->tlsCapabilities & PALM_TLS_CAP_TLS_1_3)
        ? palmTlsProtocolTls13 : palmTlsProtocolTls12;
    s->netConfig.trustP = trustP;
    s->netConfig.trustLength = MemHandleSize(s->trustH);
    s->updateTrustH = DmGetResource('cert', UpdateCertificates);
    if (s->updateTrustH == 0) return dmErrResourceNotFound;
    s->updateTrustP = (const UInt8 *)MemHandleLock(s->updateTrustH);
    s->netConfig.stepTimeoutTicks = (Int32)SysTicksPerSecond() / 2;
    if (s->netConfig.stepTimeoutTicks < 1) s->netConfig.stepTimeoutTicks = 1;
    s->netConfig.operationTimeoutTicks = (Int32)SysTicksPerSecond() *
        (native ? ARM_TIMEOUT_SECONDS : M68K_TIMEOUT_SECONDS);
    return errNone;
}

/* Brings up Wi-Fi on first use; the OS shows its own connection dialog. */
/* Turning the screen off turns Wi-Fi off and can close Net.lib without
 * telling the app. */
Boolean NetworkOpen(AppState *s)
{
    UInt16 count = 0;
    if (!s->netOpen) return false;
    if (NetLibOpenCount(s->netRefNum, &count) == errNone && count != 0)
        return true;
    s->netOpen = false;
    return false;
}

Err EnsureNetwork(AppState *s)
{
    UInt16 interfaceErrors = 0;
    Err error;
    if (NetworkOpen(s)) return errNone;
    error = SysLibFind("Net.lib", &s->netRefNum);
    if (error != errNone) return error;
    error = NetLibOpen(s->netRefNum, &interfaceErrors);
    if (error == netErrAlreadyOpen) error = errNone;
    if (error == errNone && interfaceErrors != 0) {
        NetLibClose(s->netRefNum, true);
        return interfaceErrors;
    }
    if (error != errNone) return error;
    s->netOpen = true;
    s->netConfig.netRefNum = s->netRefNum;
    /* Jobs keep the log pointer, so it stays the same log. */
    if (s->logP != 0)
        UdpLogReconnect(s->logP);
    else if (s->logDest[0] != '\0')
        s->logP = s->netConfig.logP = UdpLogOpen(s->netRefNum, s->logDest);
    return errNone;
}

/* The "log=" line of client.txt, which YtClientParse skips. */
static void ReadLogDest(AppState *s, const Char *textP, UInt16 length)
{
    UInt16 i = 0, n = 0;
    while (i + 4 < length) {
        if (StrNCompare(textP + i, "log=", 4) == 0) {
            for (i += 4; i < length && n < sizeof(s->logDest) - 1 &&
                 textP[i] != '\r' && textP[i] != '\n'; i++)
                s->logDest[n++] = textP[i];
            s->logDest[n] = '\0';
            return;
        }
        while (i < length && textP[i] != '\n') i++;
        i++;
    }
}

static void LoadSettings(AppState *s)
{
    UInt16 size = sizeof(s->prefs), i;
    Char *textP;
    UInt16 length = 0;
    MemSet(&s->prefs, sizeof(s->prefs), 0);
    /* Version 3 had everything before quality. */
    if (PrefGetAppPreferences(APP_CREATOR, PREFS_ID, &s->prefs, &size, true) ==
            noPreferenceFound || (size != sizeof(s->prefs) &&
            size != OffsetOf(AppPrefs, quality))) {
        MemSet(&s->prefs, sizeof(s->prefs), 0);
        s->prefs.volume = VOLUME_DEFAULT;
    }
    s->prefs.visitor[sizeof(s->prefs.visitor) - 1] = '\0';
    for (i = 0; i < HISTORY_MAX; i++)
        s->prefs.history[i][HISTORY_CAPACITY - 1] = '\0';
    if (s->prefs.volume >= VOLUME_LEVELS) s->prefs.volume = VOLUME_DEFAULT;
    if (s->prefs.quality >= YT_VIDEO_CHOICES) s->prefs.quality = quality144;
    YtClientDefaults(&s->client);
    YtPlayerClientDefaults(&s->playerClient);
    /* A client.txt on the card overrides the clients when YouTube changes
     * what it accepts; see docs/technical.md. */
    if (StoreOpenVolume(&s->volume) != errNone) return;
    textP = (Char *)MemPtrNew(CLIENT_FILE_CAPACITY);
    if (textP == 0) return;
    if (StoreReadText(s->volume, CLIENT_FILE, textP, CLIENT_FILE_CAPACITY,
            &length) == errNone) {
        YtClientParse(&s->client, "", textP, length);
        YtClientParse(&s->playerClient, YT_PLAYER_PREFIX, textP, length);
        ReadLogDest(s, textP, length);
    }
    MemPtrFree(textP);
}

/* CJKOS draws Japanese in place of Western text, as Shift-JIS: the
 * encoding Palm's Japanese devices use. */
static void SetupText(AppState *s)
{
    s->codec.encoding = textWestern;
    /* Only with CJKOS on do these bytes start two-byte characters. */
    if ((TxtByteAttr(0x82) & byteAttrFirst) == 0) return;
    if (s->jisH == 0) {
        s->jisH = DmGetResource('Tjis', JisTable);
        if (s->jisH == 0) {
            s->codec.encoding = textAscii;
            return;
        }
        s->codec.jisP = (const UInt8 *)MemHandleLock(s->jisH);
        s->codec.jisCount = (UInt16)(MemHandleSize(s->jisH) / 4);
    }
    s->codec.encoding = textShiftJis;
}

void SaveVisitor(AppState *s, const Char *visitorP)
{
    if (visitorP[0] == '\0' || StrCompare(visitorP, s->prefs.visitor) == 0)
        return;
    StrCopy(s->prefs.visitor, visitorP);
    PrefSetAppPreferences(APP_CREATOR, PREFS_ID, PREFS_VERSION, &s->prefs,
        sizeof(s->prefs), true);
}

/* Error text for a finished network job */

void DescribeResult(const NetJobResult *r, Boolean toCard, Char *dstP,
                    UInt16 capacity)
{
    static const Char kPhases[5][8] = {
        "DNS", "Connect", "TLS", "Send", "Receive"
    };
    switch (r->status) {
        case netJobCancelled:
            Append(dstP, capacity, "Cancelled.");
            return;
        case netJobHttpError:
            if (r->httpStatus != 0) {
                Append(dstP, capacity, "Server answered HTTP ");
                AppendNumber(dstP, capacity, r->httpStatus);
            } else {
                Append(dstP, capacity, "Bad HTTP response ");
                AppendNumber(dstP, capacity, r->platformError);
            }
            return;
        case netJobSinkError:
            Append(dstP, capacity, toCard
                ? "Could not write to the card." : "Unexpected reply format.");
            return;
        case netJobTlsError:
            /* PalmTLS status / wolfSSL error, and NetLib's if any */
            Append(dstP, capacity, "TLS failed ");
            AppendNumber(dstP, capacity, r->tlsStatus);
            Append(dstP, capacity, r->tlsError < 0 ? "/-" : "/");
            AppendNumber(dstP, capacity, (UInt32)(r->tlsError < 0
                ? -(Int32)r->tlsError : r->tlsError));
            if (r->netError != 0) {
                Append(dstP, capacity, ", net ");
                AppendHex(dstP, capacity, r->netError);
            }
            break;
        default:
            Append(dstP, capacity, "Network error ");
            AppendHex(dstP, capacity, r->netError);
            break;
    }
    if (r->phase < 5) {
        Append(dstP, capacity, " (");
        Append(dstP, capacity, kPhases[r->phase]);
        Append(dstP, capacity, ")");
    }
}

void DescribeFailure(const AppState *s, Char *dstP, UInt16 capacity)
{
    dstP[0] = '\0';
    DescribeResult(&s->jobResult, s->task == taskDownload, dstP, capacity);
}

/* JSON responses */

static Int16 FeedJson(void *contextP, const UInt8 *dataP, UInt16 length)
{
    AppState *s = (AppState *)contextP;
    return JsonScanFeed(&s->scanner, dataP, length) == jsonOk ? 0 : 1;
}

/* Starts an InnerTube API request. Failures are reported in the status
 * line for searches and in the progress text otherwise. */
Boolean StartApiRequest(AppState *s, UInt16 task, const Char *requestP,
                        UInt16 requestLength)
{
    Char message[48];
    Err error;
    message[0] = '\0';
    if (requestLength == 0) {
        Append(message, sizeof(message), "The request is too long.");
    } else if ((error = EnsureNetwork(s)) != errNone) {
        Append(message, sizeof(message), "Wi-Fi unavailable, error ");
        AppendHex(message, sizeof(message), (UInt16)error);
    } else {
        StrCopy(s->host, YT_API_HOST);
        if (NetJobStart(&s->jobP, &s->netConfig, s->host, requestP,
                requestLength, FeedJson, s, &s->jobResult)) {
            s->task = task;
            s->taskStartTicks = TimGetTicks();
            return true;
        }
        Append(message, sizeof(message), "Out of memory.");
    }
    if (task == taskSearch) SetStatus(s, message);
    else StrCopy(s->progress, message);
    return false;
}

Boolean StartApiJob(AppState *s, UInt16 task, UInt16 requestLength)
{
    return StartApiRequest(s, task, s->request, requestLength);
}

/* Joins details with " · " */
void AppendDetail(Char *lineP, UInt16 capacity, const Char *textP)
{
    if (textP[0] == '\0') return;
    if (lineP[0] != '\0') Append(lineP, capacity, " \xB7 ");
    Append(lineP, capacity, textP);
}

Boolean HasInputArea(void)
{
    UInt32 version;
    return FtrGet(pinCreator, pinFtrAPIVersion, &version) == errNone;
}

/* The form resizes with the input area, in LayoutMainForm and
 * LayoutDetailForm. */
static void UseWholeScreen(FormType *formP)
{
    if (!HasInputArea()) return;
    FrmSetDIAPolicyAttr(formP, frmDIAPolicyCustom);
    WinSetConstraintsSize(FrmGetWindowHandle(formP), 160, 240, 240, 160, 160, 160);
}

/* The user decides whether the input area is open, once for every screen
 * that resizes. The system remembers the choice, but forms that do not
 * resize, like the player's, open the area meanwhile; each form puts the
 * user's choice back when it comes up. */
static void EnterInputArea(void)
{
    if (!HasInputArea()) return;
    PINSetInputTriggerState(pinInputTriggerEnabled);
    PINSetInputAreaState(pinInputAreaUser);
}

/* The forms that follow the input area */
static Boolean IsWholeScreenForm(UInt16 formId)
{
    return formId == MainForm || formId == ChannelForm ||
        formId == BookmarksForm || formId == DetailForm ||
        formId == SavedForm || formId == PlayForm;
}

void SetObjectY(FormType *formP, UInt16 index, Coord y, Coord height)
{
    RectangleType bounds;
    FrmGetObjectBounds(formP, index, &bounds);
    bounds.topLeft.y = y;
    if (height != 0) bounds.extent.y = height;
    FrmSetObjectBounds(formP, index, &bounds);
}

/* Update check: GitHub's API names the latest release. The API, not the
 * releases page, because the page's headers do not fit the HTTP parser. */

#define UPDATE_HOST "api.github.com"
#define RELEASES_URL "github.com/OPerepadia/PalmView/releases"

static Boolean UpdateValue(void *contextP, const JsonScanner *scannerP,
                           UInt16 type, const Char *textP, UInt16 length)
{
    AppState *s = (AppState *)contextP;
    if (type == jsonTypeString && JsonPathIs(scannerP, "tag_name"))
        StrNCopy(s->location, textP, sizeof(s->location) - 1);
    return true;
}

static void GetAppVersion(Char *dstP, UInt16 capacity)
{
    MemHandle versionH = DmGetResource('tver', AppVersionString);
    dstP[0] = '\0';
    if (versionH == 0) return;
    Append(dstP, capacity, (const Char *)MemHandleLock(versionH));
    MemHandleUnlock(versionH);
    DmReleaseResource(versionH);
}

static void StartUpdateCheck(AppState *s)
{
    NetJobConfig config;
    Char version[16], message[48];
    UInt16 length = 0;
    Err error;
    StopThumbs(s);
    if (s->task != taskIdle) return;
    if ((error = EnsureNetwork(s)) != errNone) {
        message[0] = '\0';
        Append(message, sizeof(message), "Wi-Fi unavailable, error ");
        AppendHex(message, sizeof(message), (UInt16)error);
        SetStatus(s, message);
        return;
    }
    GetAppVersion(version, sizeof(version));
    TextAppend(s->request, sizeof(s->request), &length,
        "GET /repos/OPerepadia/PalmView/releases/latest HTTP/1.1\r\nHost: "
        UPDATE_HOST "\r\nUser-Agent: PalmView/");
    TextAppend(s->request, sizeof(s->request), &length, version);
    TextAppend(s->request, sizeof(s->request), &length,
        "\r\nAccept: application/vnd.github+json\r\n"
        "Accept-Encoding: identity\r\nConnection: close\r\n\r\n");
    config = s->netConfig;
    config.trustP = s->updateTrustP;
    config.trustLength = MemHandleSize(s->updateTrustH);
    MemSet(s->location, sizeof(s->location), 0);
    JsonScanInit(&s->scanner, s->jsonValue, sizeof(s->jsonValue),
        UpdateValue, 0, s);
    StrCopy(s->host, UPDATE_HOST);
    if (!NetJobStart(&s->jobP, &config, s->host, s->request, length,
            FeedJson, s, &s->jobResult)) {
        SetStatus(s, "Out of memory.");
        return;
    }
    s->task = taskUpdate;
    SetStatus(s, "Checking for updates...");
}

static void FinishUpdateCheck(AppState *s)
{
    Char version[16], message[128];
    const Char *tagP = s->location[0] == 'v' ? s->location + 1 : s->location;
    message[0] = '\0';
    GetAppVersion(version, sizeof(version));
    if (s->jobResult.status == netJobOk &&
            JsonScanFinish(&s->scanner) == jsonOk && tagP[0] != '\0') {
        Append(message, sizeof(message), "PalmView ");
        if (TextCompareVersions(tagP, version) > 0) {
            Append(message, sizeof(message), tagP);
            Append(message, sizeof(message), " is available. Get it at "
                RELEASES_URL ".");
        } else {
            Append(message, sizeof(message), version);
            Append(message, sizeof(message), " is the latest version.");
        }
    } else {
        Append(message, sizeof(message), "Could not check for updates: ");
        if (s->jobResult.status == netJobOk)
            Append(message, sizeof(message), "unexpected reply");
        else
            DescribeResult(&s->jobResult, false, message, sizeof(message));
        Append(message, sizeof(message), ". See " RELEASES_URL ".");
    }
    SetStatus(s, "");
    FrmCustomAlert(UpdateAlert, message, "", "");
}

/* Event loop glue */

static void FinishJob(AppState *s)
{
    UInt16 task = s->task;
    if (task == taskSearch) {
        s->task = taskIdle;
        FinishSearch(s);
        FreePageBuffers(s);
    } else if (task == taskPlayer) {
        s->task = taskIdle;
        FinishPlayer(s);
        RefreshDetail(s);
        StartThumbs(s);
    } else if (task == taskDownload) {
        FinishChunk(s);
        RefreshDetail(s);
    } else if (task == taskUpdate) {
        s->task = taskIdle;
        FinishUpdateCheck(s);
        StartThumbs(s);
    } else if (task == taskThumbs) {
        ThumbsEnded(s);
    }
}

/* Runs job steps for a short slice so transfers are not limited to one
 * step per event. */
static void AdvanceJob(AppState *s)
{
    UInt32 start = TimGetTicks();
    /* Thumbnails wait while the list is in use: a decode or a handshake
     * step cannot be interrupted. */
    if (s->task == taskThumbs &&
            start - s->lastInputTicks < SysTicksPerSecond() / 2)
        return;
    while (s->jobP != 0) {
        UInt16 progress = NetJobStep(&s->jobP);
        if (progress == netJobFinished) {
            FinishJob(s);
            return;
        }
        /* Only thumbnail downloads keep connections open. */
        if (progress == netJobIdle) ThumbArrived(s);
        if (TimGetTicks() - start >= STEP_SLICE_TICKS || EvtSysEventAvail(true))
            return;
    }
}

static void CancelJob(AppState *s)
{
    if (s->jobP != 0) NetJobCancel(s->jobP);
}

/* A 5-way button pressed just now, as palmOne reports it */
Boolean NavPressed(const EventType *eventP, UInt16 bit, UInt16 change)
{
    return eventP->data.keyDown.chr == vchrNavChange &&
        (eventP->data.keyDown.keyCode & (bit | change)) == (bit | change);
}

/* 5-way focus on the title bar's picker. The forms stay in application
 * focus mode, where the 5-way is plain keys. Up past the first row puts the
 * form in object focus mode with the ring on the picker; down puts it back. */

static Boolean HasFiveWayNav(void)
{
    UInt32 version;
    return FtrGet(sysFtrCreator, sysFtrNumFiveWayNavVersion, &version) == errNone;
}

static Boolean TitlePickerFocused(void)
{
    FrmNavStateFlagsType flags;
    return HasFiveWayNav() &&
        FrmGetNavState(FrmGetActiveForm(), &flags) == errNone &&
        (flags & kFrmNavStateFlagsObjectFocusMode) != 0;
}

static void UseApplicationFocus(void)
{
    if (HasFiveWayNav()) FrmSetNavState(FrmGetActiveForm(), 0);
}

Boolean FocusTitlePicker(AppState *s, UInt16 triggerId)
{
    FormType *formP = FrmGetActiveForm();
    if (!HasFiveWayNav() ||
            FrmSetNavState(formP, kFrmNavStateFlagsObjectFocusMode) != errNone)
        return false;
    FrmNavObjectTakeFocus(formP, triggerId);
    s->titleTicks = TimGetTicks();
    return true;
}

void ReleaseTitlePicker(AppState *s)
{
    FormType *formP = FrmGetActiveForm();
    if (!TitlePickerFocused()) return;
    FrmNavRemoveFocusRing(formP);
    FrmSetNavState(formP, 0);
    if (OnForm(MainForm))
        FrmSetFocus(formP, FrmGetObjectIndex(formP, SearchField));
    s->titleTicks = TimGetTicks();
}

static Boolean IsTitleForm(void)
{
    return OnForm(MainForm) || OnForm(BookmarksForm) || OnForm(SavedForm) ||
        OnForm(DetailForm);
}

/* A 5-way direction, as a character or as a nav change */
static Boolean IsDirectionKey(const EventType *eventP)
{
    WChar c = eventP->data.keyDown.chr;
    return c == vchrPageUp || c == vchrRockerUp || c == vchrPageDown ||
        c == vchrRockerDown || c == vchrRockerLeft || c == vchrRockerRight ||
        (c == vchrNavChange && (eventP->data.keyDown.keyCode &
            (navBitUp | navBitDown | navBitLeft | navBitRight |
             navChangeUp | navChangeDown | navChangeLeft | navChangeRight)) != 0);
}

/* While the picker has the ring: down goes back to the list, the other
 * directions are ignored, and centre is left to the system, which opens the
 * picker. Returns false for that. */
static Boolean HandleTitleKey(AppState *s, const EventType *eventP)
{
    WChar c = eventP->data.keyDown.chr;
    if (c == vchrPageDown || c == vchrRockerDown ||
            NavPressed(eventP, navBitDown, navChangeDown)) {
        ReleaseTitlePicker(s);
        if (OnListForm()) MoveResultFocus(s, 1);
        else if (OnForm(SavedForm)) FocusSavedList(s);
        return true;
    }
    return IsDirectionKey(eventP);
}

/* A screen hidden while the one that covers it opens is shown then. */
static void UnlockScreen(AppState *s)
{
    if (s->screenLocked) WinScreenUnlock();
    s->screenLocked = false;
}

/* The title bar's dropdown. Home lies under the other screens, so going
 * from one to the other passes it, out of sight. */
static void SwitchScreen(AppState *s, UInt16 screen)
{
    UInt16 from = OnForm(BookmarksForm) ? screenBookmarks
        : OnForm(SavedForm) ? screenDownloads : screenHome;
    if (screen == from) return;
    if (screen != screenHome && from != screenHome)
        s->screenLocked = WinScreenLock(winLockCopy) != 0;
    if (from == screenBookmarks) CloseBookmarks(s);
    else if (from == screenDownloads) ReturnFromSaved(s);
    if (screen == screenBookmarks) {
        if (!OpenBookmarks(s)) UnlockScreen(s);
    } else if (screen == screenDownloads) {
        StopThumbs(s);
        if (s->task == taskIdle) FrmPopupForm(SavedForm);
        else UnlockScreen(s);
    }
}

static Boolean HandleEvent(EventType *eventP, AppState *s)
{
    FormType *formP;
    /* Not one of eventsEnum's values, so not a case below. */
    if (eventP->eType == winDisplayChangedEvent) {
        if (OnForm(FullForm)) {
            FillFullScreen(s);
        } else if (OnForm(MainForm)) {
            LayoutMainForm(s);
            FrmDrawForm(FrmGetActiveForm());
        } else if (OnForm(ChannelForm)) {
            LayoutChannelForm(s);
            FrmDrawForm(FrmGetActiveForm());
        } else if (OnForm(BookmarksForm)) {
            LayoutBookmarksForm(s);
            FrmDrawForm(FrmGetActiveForm());
        } else if (OnForm(DetailForm)) {
            LayoutDetailForm();
            FrmDrawForm(FrmGetActiveForm());
            RefreshDetail(s);
        } else if (OnForm(SavedForm)) {
            LayoutSavedForm(s);
            FrmDrawForm(FrmGetActiveForm());
        } else if (OnForm(PlayForm)) {
            LayoutPlayForm();
            FrmDrawForm(FrmGetActiveForm());
            ClearVideoArea();
            DrawSeekBar(s);
            DrawVolume(s);
            if (s->playbackP != 0) {
                AttachPlayScreen(s);
                s->playWait = 0;
            }
        }
        return false;
    }
    switch (eventP->eType) {
        case nilEvent:
            AdvanceJob(s);
            LoadStoredThumb(s);
            return false;
        case frmLoadEvent:
            formP = FrmInitForm(eventP->data.frmLoad.formID);
            /* Before the form is active: the system opens the input area for
             * a form that has not said it handles it. */
            if (IsWholeScreenForm(eventP->data.frmLoad.formID))
                UseWholeScreen(formP);
            FrmSetActiveForm(formP);
            return true;
        case frmOpenEvent:
            if (OnForm(MainForm)) {
                InitMainForm(s);
                UseApplicationFocus();
                EnterInputArea();
                LayoutMainForm(s);
                FrmDrawForm(FrmGetActiveForm());
            } else if (OnForm(ChannelForm)) {
                InitChannelForm(s);
                UseApplicationFocus();
                EnterInputArea();
                LayoutChannelForm(s);
                FrmDrawForm(FrmGetActiveForm());
                UnlockScreen(s);
                LoadPage(s, 0);
            } else if (OnForm(BookmarksForm)) {
                InitBookmarksForm(s);
                UseApplicationFocus();
                EnterInputArea();
                LayoutBookmarksForm(s);
                FrmDrawForm(FrmGetActiveForm());
                UnlockScreen(s);
                LoadPage(s, 0);
            } else if (OnForm(SavedForm)) {
                UseApplicationFocus();
                EnterInputArea();
                OpenSavedForm(s);
                LayoutSavedForm(s);
                FrmDrawForm(FrmGetActiveForm());
                UnlockScreen(s);
            } else if (OnForm(PlayForm)) {
                EnterInputArea();
                LayoutPlayForm();
                OpenPlayForm(s);
            } else if (OnForm(FullForm)) {
                OpenFullForm(s);
            } else if (OnForm(DetailForm)) {
                UseApplicationFocus();
                EnterInputArea();
                LayoutDetailForm();
                FrmSetFocus(FrmGetActiveForm(), noFocus);
                ShowObject(DownloadButton, false);
                ShowObject(PlayButton, false);
                StartPlayer(s);
                InitBookmarkStar(s);
                FldSetTextPtr((FieldType *)GetObject(HeadField), s->head);
                FldSetTextPtr((FieldType *)GetObject(InfoField), s->info);
                FldSetTextPtr((FieldType *)GetObject(ProgressField),
                    s->progress);
                FrmDrawForm(FrmGetActiveForm());
                ShowChannelTrigger(s);
                RefreshDetail(s);
            }
            return true;
        case frmUpdateEvent:
            FrmDrawForm(FrmGetActiveForm());
            if (OnForm(DetailForm)) RefreshDetail(s);
            if (OnForm(PlayForm)) {
                ClearVideoArea();
                DrawSeekBar(s);
                DrawVolume(s);
            }
            if (OnForm(FullForm)) FillFullScreen(s);
            return true;
        case ctlSelectEvent:
            switch (eventP->data.ctlSelect.controlID) {
                case SearchButton: StartSearch(s); return true;
                case PagePrevButton: PreviousPage(s); return true;
                case PageNextButton: NextPage(s); return true;
                case DownloadButton: StartDownload(s); return true;
                case CancelButton: CancelJob(s); return true;
                case RetryButton: RetryDetail(s); return true;
                case BackButton: ReturnToList(s); return true;
                case ChannelBackButton: CloseChannel(s); return true;
                case ChannelTrigger: OpenChannel(s); return true;
                case BookmarksBackButton: CloseBookmarks(s); return true;
                case SavedBackButton: ReturnFromSaved(s); return true;
                case SavedPlayButton: PlaySaved(s); return true;
                case SavedDeleteButton: DeleteSaved(s); return true;
                /* With no history, nothing pops up. */
                case HistoryTrigger: return ShowHistory(s) == 0;
                case PlayButton: PlayDetail(s); return true;
                case PlayPauseButton: TogglePause(s); return true;
                case PlayBackButton: ReturnFromPlay(s); return true;
                default: break;
            }
            break;
        case popSelectEvent:
            if (eventP->data.popSelect.controlID == DetailQualityTrigger) {
                Int16 selection = eventP->data.popSelect.selection;
                if (selection >= 0 && selection < YT_VIDEO_CHOICES)
                    SwitchDetailQuality(s, (UInt16)selection);
                return true;
            }
            if (eventP->data.popSelect.controlID == PlayQualityTrigger) {
                Int16 selection = eventP->data.popSelect.selection;
                if (selection >= 0 && selection < YT_VIDEO_CHOICES)
                    SwitchPlayQuality(s, (UInt16)selection);
                return true;
            }
            /* Handled here so the trigger keeps the screen's name. */
            if (eventP->data.popSelect.controlID == MainScreenTrigger ||
                    eventP->data.popSelect.controlID == BookmarksScreenTrigger ||
                    eventP->data.popSelect.controlID == SavedScreenTrigger) {
                UInt16 listId = eventP->data.popSelect.listID;
                Int16 selection = eventP->data.popSelect.selection;
                Int16 prior = eventP->data.popSelect.priorSelection;
                /* The list is gone once its screen has closed. */
                LstSetSelection((ListType *)GetObject(listId), prior);
                if (selection >= screenHome && selection <= screenDownloads)
                    SwitchScreen(s, (UInt16)selection);
                return true;
            }
            /* Handled here so the trigger keeps its empty label. */
            if (eventP->data.popSelect.controlID == HistoryTrigger) {
                Int16 selection = eventP->data.popSelect.selection;
                FieldType *fieldP = (FieldType *)GetObject(SearchField);
                if (selection >= 0 && selection < HISTORY_MAX) {
                    const Char *queryP = s->prefs.history[selection];
                    FldSetSelection(fieldP, 0, FldGetTextLength(fieldP));
                    FldInsert(fieldP, queryP, StrLen(queryP));
                    StartSearch(s);
                }
                return true;
            }
            break;
        case penMoveEvent:
        case penUpEvent:
            if (OnForm(PlayForm) && s->playbackP != 0 &&
                    (TrackSeekBar(s, eventP) || TrackVolume(s, eventP)))
                return true;
            break;
        case penDownEvent:
            if (OnListForm() && s->pagerHidden) {
                s->pagerHidden = false;
                ShowPager(s);
            }
            if (IsTitleForm()) ReleaseTitlePicker(s);
            if (OnForm(PlayForm) && s->playbackP != 0) {
                RectangleType bounds;
                if (TrackSeekBar(s, eventP) || TrackVolume(s, eventP))
                    return true;
                GetVideoBounds(&bounds);
                if (RctPtInRectangle(eventP->screenX, eventP->screenY, &bounds)) {
                    EnterFullScreen(s);
                    return true;
                }
            }
            if (OnForm(FullForm)) {
                ExitFullScreen(s);
                return true;
            }
            break;
        case winExitEvent:
            /* Something is about to cover the video: pause under it. */
            if (s->playbackP != 0 && s->playbackP->playing &&
                IsPlayWindow(s, eventP->data.winExit.exitWindow)) {
                PlaybackPause(s->playbackP);
                s->resumeOnEnter = true;
            }
            break;
        case winEnterEvent:
            /* Also when a dialog or pop-up closes: there is no frmOpenEvent. */
            if (IsWholeScreenForm(FrmGetActiveFormID()) &&
                    eventP->data.winEnter.enterWindow ==
                    FrmGetWindowHandle(FrmGetActiveForm()))
                EnterInputArea();
            if (s->playbackP != 0 && s->resumeOnEnter &&
                IsPlayWindow(s, eventP->data.winEnter.enterWindow)) {
                s->resumeOnEnter = false;
                PlaybackPlay(s->playbackP);
                s->playWait = 0;
            }
            break;
        case keyDownEvent:
            if (OnListForm() && s->pagerHidden) {
                s->pagerHidden = false;
                ShowPager(s);
            }
            if (IsTitleForm()) {
                if (TitlePickerFocused()) return HandleTitleKey(s, eventP);
                /* The second half of the press that just left the picker */
                if (IsDirectionKey(eventP) &&
                        TimGetTicks() - s->titleTicks < SysTicksPerSecond() / 10)
                    return true;
            }
            if (OnForm(MainForm) && (eventP->data.keyDown.chr == chrLineFeed ||
                    eventP->data.keyDown.chr == chrCarriageReturn)) {
                StartSearch(s);
                return true;
            }
            if (OnListForm()) {
                WChar c = eventP->data.keyDown.chr;
                if (c == vchrPageUp || c == vchrRockerUp ||
                        c == vchrPageDown || c == vchrRockerDown) {
                    Boolean up = c == vchrPageUp || c == vchrRockerUp;
                    if (up && !OnForm(ChannelForm) &&
                            (s->resultFocus == NO_RESULT || s->resultFocus == 0) &&
                            FocusTitlePicker(s, OnForm(MainForm)
                                ? MainScreenTrigger : BookmarksScreenTrigger)) {
                        FocusResult(s, NO_RESULT);
                        return true;
                    }
                    MoveResultFocus(s, up ? -1 : 1);
                    return true;
                }
                /* One press may arrive as both of these. */
                if (c == vchrRockerCenter ||
                        NavPressed(eventP, navBitSelect, navChangeSelect)) {
                    UInt32 now = TimGetTicks();
                    if (now - s->lastCentre >= SysTicksPerSecond() / 4 &&
                            s->resultFocus != NO_RESULT)
                        OpenResult(s, s->resultFocus);
                    s->lastCentre = now;
                    return true;
                }
                if (s->resultFocus != NO_RESULT && (c == vchrRockerLeft ||
                        c == vchrRockerRight ||
                        NavPressed(eventP, navBitLeft, navChangeLeft) ||
                        NavPressed(eventP, navBitRight, navChangeRight))) {
                    UInt32 now = TimGetTicks();
                    if (now - s->lastSkip >= SysTicksPerSecond() / 4) {
                        if (c == vchrRockerLeft ||
                                NavPressed(eventP, navBitLeft, navChangeLeft))
                            PreviousPage(s);
                        else
                            NextPage(s);
                    }
                    s->lastSkip = now;
                    return true;
                }
            }
            if (OnForm(SavedForm) && HandleSavedKey(s, eventP)) return true;
            if ((OnForm(PlayForm) || OnForm(FullForm)) && HandlePlayKey(s, eventP))
                return true;
            if (OnForm(DetailForm) && eventP->data.keyDown.chr == vchrPageUp &&
                    HasDetailPicker(s) && InfoAtTop() &&
                    FocusTitlePicker(s, DetailQualityTrigger))
                return true;
            if (OnForm(DetailForm) && (eventP->data.keyDown.chr == vchrPageUp ||
                    eventP->data.keyDown.chr == vchrPageDown)) {
                ScrollInfo(eventP->data.keyDown.chr == vchrPageUp ? -5 : 5);
                return true;
            }
            /* One press may arrive as both of these. */
            if (OnForm(DetailForm) && (eventP->data.keyDown.chr == vchrRockerCenter ||
                    NavPressed(eventP, navBitSelect, navChangeSelect))) {
                UInt32 now = TimGetTicks();
                if (now - s->lastCentre >= SysTicksPerSecond() / 4) {
                    if (CanPlayDetail(s)) PlayDetail(s);
                    else RetryDetail(s);
                }
                s->lastCentre = now;
                return true;
            }
            break;
        case sclRepeatEvent:
        case sclExitEvent:
            if (OnListForm()) {
                Int16 to = eventP->eType == sclRepeatEvent
                    ? eventP->data.sclRepeat.newValue
                    : eventP->data.sclExit.newValue;
                ScrollResults(s, to - (Int16)s->resultTop);
                /* Returning false keeps a held arrow repeating. */
                return eventP->eType == sclExitEvent;
            }
            if (OnForm(SavedForm)) {
                Int16 to = eventP->eType == sclRepeatEvent
                    ? eventP->data.sclRepeat.newValue
                    : eventP->data.sclExit.newValue;
                ScrollSaved(s, to - (Int16)s->savedTop);
                return eventP->eType == sclExitEvent;
            }
            if (OnForm(DetailForm)) {
                Int16 from = eventP->eType == sclRepeatEvent
                    ? eventP->data.sclRepeat.value : eventP->data.sclExit.value;
                Int16 to = eventP->eType == sclRepeatEvent
                    ? eventP->data.sclRepeat.newValue
                    : eventP->data.sclExit.newValue;
                ScrollInfo(to - from);
                return true;
            }
            break;
        case menuEvent:
            if (eventP->data.menu.itemID == MenuAbout) {
                FormType *aboutP = FrmInitForm(AboutForm);
                FrmDoDialog(aboutP);
                FrmDeleteForm(aboutP);
                return true;
            }
            if (eventP->data.menu.itemID == MenuCheckUpdates) {
                StartUpdateCheck(s);
                return true;
            }
            if (eventP->data.menu.itemID == MenuClearHistory) {
                MemSet(s->prefs.history, sizeof(s->prefs.history), 0);
                s->prefsChanged = true;
                SetStatus(s, "Search history cleared.");
                return true;
            }
            if (eventP->data.menu.itemID == MenuResetVisitor) {
                s->prefs.visitor[0] = '\0';
                PrefSetAppPreferences(APP_CREATOR, PREFS_ID, PREFS_VERSION,
                    &s->prefs, sizeof(s->prefs), true);
                SetStatus(s, "YouTube visitor ID cleared.");
                return true;
            }
            break;
        default:
            break;
    }
    return false;
}

/* Returns the depth to restore, or 0 if it did not change. */
static UInt32 SetColorDepth16(void)
{
    UInt32 oldDepth = 0, depth = 16, depths = 0;
    if (WinScreenMode(winScreenModeGet, 0, 0, &oldDepth, 0) != errNone ||
            oldDepth == 16)
        return 0;
    if (WinScreenMode(winScreenModeGetSupportedDepths, 0, 0, &depths, 0) != errNone ||
            (depths & (1UL << (16 - 1))) == 0)
        return 0;
    return WinScreenMode(winScreenModeSet, 0, 0, &depth, 0) == errNone ? oldDepth : 0;
}

static Err StartApplication(AppState *s)
{
    Char errorText[12];
    Err error;
    s->oldDepth = SetColorDepth16();
    s->searchP = (YtSearch *)MemPtrNew(sizeof(YtSearch));
    s->playerP = (YtPlayer *)MemPtrNew(sizeof(YtPlayer));
    s->searchTextH = MemHandleNew(64);
    if (s->searchP == 0 || s->playerP == 0 || s->searchTextH == 0)
        return memErrNotEnoughSpace;
    YtSearchInit(s->searchP, &s->codec);
    s->thumbModuleLoaded = ArmModuleLoad(&s->thumbModule, ARM_THUMB_ID,
        ARM_THUMB_STACK_SIZE) == errNone;
    s->resultFocus = NO_RESULT;
    s->resultRows = RESULT_ROWS_MIN;
    s->resultRowHeight = RESULT_ROW_HEIGHT_MIN;
    s->thumbItem = NO_RESULT;
    YtPlayerInit(s->playerP, kVideoItags, kAudioItags, &s->codec);
    *(Char *)MemHandleLock(s->searchTextH) = '\0';
    MemHandleUnlock(s->searchTextH);
    StrCopy(s->status, "Type a search and tap Search.");
    error = OpenTlsLibrary(s);
    if (error == errNone) error = ConfigureNetwork(s);
    if (error != errNone) {
        errorText[0] = '\0';
        AppendNumber(errorText, sizeof(errorText), (UInt16)error);
        FrmCustomAlert(LibraryMissingAlert, errorText, "", "");
        return error;
    }
    LoadSettings(s);
    SetupText(s);
    return errNone;
}

static void StopApplication(AppState *s)
{
    if (s->fullScreen) ShowSystemBars(s);
    ClosePlayback(s);
    if (s->prefsChanged)
        PrefSetAppPreferences(APP_CREATOR, PREFS_ID, PREFS_VERSION, &s->prefs,
            sizeof(s->prefs), true);
    if (s->jobP != 0) {
        NetJobCancel(s->jobP);
        while (s->jobP != 0) NetJobStep(&s->jobP);
    }
    CloseFile(s);
    FreeThumbs(s);
    if (s->thumbModuleLoaded) ArmModuleUnload(&s->thumbModule);
    {
        /* The search text handle belongs to the app; detach it so closing
         * the form does not free it. */
        FormType *mainP = FrmGetFormPtr(MainForm);
        if (mainP != 0)
            FldSetTextHandle((FieldType *)FrmGetObjectPtr(mainP,
                FrmGetObjectIndex(mainP, SearchField)), 0);
    }
    FrmCloseAllForms();
    FreeSaved(s);
    if (s->jisH != 0) {
        MemHandleUnlock(s->jisH);
        DmReleaseResource(s->jisH);
    }
    if (s->trustH != 0) {
        MemHandleUnlock(s->trustH);
        DmReleaseResource(s->trustH);
    }
    if (s->updateTrustH != 0) {
        MemHandleUnlock(s->updateTrustH);
        DmReleaseResource(s->updateTrustH);
    }
    UdpLogClose(s->logP);
    if (s->netOpen) NetLibClose(s->netRefNum, false);
    CloseTlsLibrary(s);
    if (s->searchTextH != 0) MemHandleFree(s->searchTextH);
    if (s->searchP != 0) MemPtrFree(s->searchP);
    FreeResults(s);
    if (s->playerP != 0) MemPtrFree(s->playerP);
    if (s->oldDepth != 0)
        WinScreenMode(winScreenModeSet, 0, 0, &s->oldDepth, 0);
}

UInt32 PilotMain(UInt16 cmd, void *cmdPBP, UInt16 launchFlags)
{
    AppState *s;
    EventType event;
    UInt32 romVersion = 0;
    Err error;
    (void)cmdPBP;
    (void)launchFlags;
    if (cmd != sysAppLaunchCmdNormalLaunch) return errNone;
    FtrGet(sysFtrCreator, sysFtrNumROMVersion, &romVersion);
    if (romVersion < sysMakeROMVersion(5, 0, 0, sysROMStageRelease, 0)) {
        FrmAlert(RomIncompatibleAlert);
        return sysErrRomIncompatible;
    }
    s = (AppState *)MemPtrNew(sizeof(AppState));
    if (s == 0) return memErrNotEnoughSpace;
    MemSet(s, sizeof(*s), 0);
    error = StartApplication(s);
    if (error == errNone) {
        FrmGotoForm(MainForm);
        s->playWait = evtWaitForever;
        do {
            Int32 timeout = s->jobP != 0 || HasStoredThumbs(s)
                ? 1 : evtWaitForever;
            if (s->playbackP != 0 && s->playWait != evtWaitForever &&
                    (timeout == evtWaitForever || s->playWait < timeout))
                timeout = s->playWait;
            EvtGetEvent(&event, timeout);
            if (event.eType == penDownEvent || event.eType == penMoveEvent ||
                    event.eType == keyDownEvent || event.eType == sclRepeatEvent)
                s->lastInputTicks = TimGetTicks();
            if (!SysHandleEvent(&event) && !MenuHandleEvent(0, &event, &error) &&
                !HandleEvent(&event, s))
                FrmDispatchEvent(&event);
            if (event.eType != appStopEvent) StepPlayback(s);
            UdpLogFlush(s->logP);
        } while (event.eType != appStopEvent);
    }
    StopApplication(s);
    MemPtrFree(s);
    return errNone;
}
