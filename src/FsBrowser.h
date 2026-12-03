#pragma once

// =============================================================================
// FsBrowser — minimal web filesystem browser for LionWifi (SPIFFS / LittleFS /
// optional SD). Registers routes on the consumer's web server (ESP8266WebServer,
// or ESP32 WebServer / ESPAsyncWebServer): directory listing with upload, file
// tail/download/rename/delete, log views and a format route. HTTP Basic auth
// optional.
//
// Select a filesystem with -D USE_SPIFFS or -D LFS; enable SD with -D USE_SD_CARD
// (and -D SDFAT for SdFat). Uses the global `Logger` (LionLogger) for the FS
// semaphore and diagnostics. Header-only except for a few symbols in
// FsBrowser.cpp (the comparator, the shared PROGMEM MIME strings).
// =============================================================================

// Keeps the long loops below (directory scans, the chunked listing) watchdog-safe.
//
// The watchdog that can actually bite here is the TASK one, and vTaskDelay(1) is the only
// thing that satisfies it: it watches whether the idle task gets to run, so poking a
// counter would not help. Needed on every ESP32 target — do not assume our code sits on
// the core whose idle is unwatched: CORE_WIFI is a build flag, and a consumer can put this
// very task on core 0, where a long scan would starve the watched idle task into a panic
// (5 s, CONFIG_ESP_TASK_WDT_PANIC=y). One tick is 1 ms at the Arduino default of 1000 Hz,
// paid per directory entry / per chunk. ESP8266 never called this and still does not: its
// loops are pumped differently.
//
// Up to 1.10.0 this macro also called rtc_wdt_feed() on the original ESP32, inherited from
// the pre-library code. That was medicine for a disease that is not there: the RTC watchdog
// is armed by the bootloader to catch a hang during boot, and ESP-IDF startup disables it
// again "immediately before the user's main function" unless
// CONFIG_BOOTLOADER_WDT_DISABLE_IN_USER_CODE is set. It is not set in any Arduino core
// (checked in the prebuilt sdkconfig of both 2.0.17 and 3.3.12), and a consumer cannot set
// it either, because Arduino ships that sdkconfig prebuilt — there is no menuconfig. So the
// call ticked a stopped timer. Dropping it also removes a chip-specific include that broke
// the build on Arduino 3.x: there the header is a flat "rtc_wdt.h", not "soc/rtc_wdt.h",
// and it exists for ESP32/S2 only (the API is declared under CONFIG_IDF_TARGET_ESP32 ||
// CONFIG_IDF_TARGET_ESP32S2). Enable that option and feeding the RTC watchdog is yours.
#ifdef ESP32
#define LIONWIFI_WDT_FEED() vTaskDelay(1)
#else
#define LIONWIFI_WDT_FEED() ((void)0)
#endif

#ifdef ESP32
#ifdef NO_ASYNC_WEB_SERVER
#include <WebServer.h>
#else
#include <ESPAsyncWebServer.h>
#endif
#else // ESP8266
#include <ESP8266HTTPClient.h>
#include <ESP8266WebServer.h>
#endif

// ---- Filesystem selection: define EXACTLY ONE of USE_SPIFFS / LFS -----------
// LIONWIFI_FS is the chosen FS object; use it everywhere instead of branching on
// LFS/USE_SPIFFS. LIONWIFI_FS_NAME is its short label for logs.
#if defined(USE_SPIFFS) && defined(LFS)
#error "LionWifi: define only ONE filesystem — USE_SPIFFS or LFS, not both."
#endif
#if !defined(USE_SPIFFS) && !defined(LFS)
#error "LionWifi: no filesystem selected — define -D USE_SPIFFS or -D LFS (LittleFS)."
#endif

#ifdef LFS
#include <LittleFS.h>
#define LIONWIFI_FS LittleFS
#define LIONWIFI_FS_NAME "LFS"
#else // USE_SPIFFS
#ifdef ESP32
#include <SPIFFS.h>
#else
#include <FS.h>
#endif
#define LIONWIFI_FS SPIFFS
#define LIONWIFI_FS_NAME "SPIFFS"
#endif

#ifdef USE_SD_CARD
#ifdef SDFAT
// SdFat streaming on the web uses the async server's chunked response (FsFile is
// not an fs::FS). The sync WebServer / ESP8266 paths use the core `File` type and
// can't hold an FsFile — so SDFAT is only supported on the ESP32 async server.
#if !defined(ESP32) || defined(NO_ASYNC_WEB_SERVER)
#error "LionWifi: SDFAT is supported only on the ESP32 async web server (the default). For ESP8266 or -D NO_ASYNC_WEB_SERVER, use the Arduino SD library (USE_SD_CARD without SDFAT)."
#endif
#include <SdFat.h>
extern SdFat SD;
#define SD_FILE_READ O_RDONLY
#define SD_FILE_WRITE (O_RDWR | O_CREAT | O_AT_END)
// FsFile is the default SdFat (SdFs) file type — handles FAT16/FAT32 AND exFAT.
// It's a concrete class (unlike the `File` alias), so it never clashes with the
// core's fs::File. Build SdFat in its default mode (SDFAT_FILE_TYPE=3).
#define MySdFile FsFile
#else
#include <SPI.h>
#include <SD.h>
#define SD_FILE_READ "r"
#define SD_FILE_WRITE "w"
#define MySdFile File
#endif
#endif

#include <Array.h>
#include <Logger.h>
#include <StringStream.h>
#if !defined(ESP32) || defined(NO_ASYNC_WEB_SERVER)
#include <ServerStream.h> // sync-server chunked streaming (not available for async)
#endif
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
#include <memory> // shared_ptr keeps an open file alive across async sends (tail, SdFat)
#endif

#include "DirEntry.h"

extern const char __text_plain__P[];
#define __text_plain__F FPSTR(__text_plain__P)
extern const char __text_html__P[];
#define __text_html__F FPSTR(__text_html__P)
extern const char __slash_favicon_ico__P[];
#define __slash_favicon_ico__F FPSTR(__slash_favicon_ico__P)

// Buffer size for streaming files out (tail/download) and for file copy (override with -D).
// The buffer lives on the STACK of the web handler and the ESP8266 cont stack is only 4 KB:
// 512 bytes noticeably ate the margin (free stack dropped from ~1120 to ~620 bytes while
// serving a log tail). 128 bytes is plenty — the cost is more read/sendContent calls, not
// memory. ESP32 tasks get a large stack, so it keeps the previous 512.
// A static buffer is deliberately not used: it would waste that RAM permanently.
#ifndef LIONWIFI_FS_CHUNK
#if defined(ESP8266)
#define LIONWIFI_FS_CHUNK 128
#else
#define LIONWIFI_FS_CHUNK 512
#endif
#endif

// Tail window: /tail/<f> and /sd/tail/<f> take ?bytes=N (the last N bytes) and ?from=X
// (from byte X to the end; with bytes= as well, N bytes from X). No parameters = the last
// 8 KB, as before. The window is byte-exact, not line-aligned: the first line of a tail is
// usually partial, a from= taken from the previous X-File-Size starts on a line. The answer
// carries X-File-Size (the whole file) and X-Tail-From (where this body starts), so a client
// polls for new data with ?from=<previous X-File-Size>; from past the end = 200, empty body.
// LIONWIFI_TAIL_MAX caps one answer: a tail keeps its end (X-Tail-From moves up), a from=
// keeps its start (ask again from X-Tail-From + Content-Length). Both servers stream the
// window in chunks, so the cap is about how long one request may hold the server — the sync
// one serves nobody else meanwhile — not about memory. Measured on an ESP8266 from SD:
// ~134 KB/s, so 1 MB held the loop 7.5 s; 512 KB is ~4 s and still a month of a 5-minute log.
#ifndef LIONWIFI_TAIL_MAX
#if defined(ESP8266)
#define LIONWIFI_TAIL_MAX (512UL * 1024UL)
#else
#define LIONWIFI_TAIL_MAX (1024UL * 1024UL)
#endif
#endif

// Diagnostics threshold (LIONWIFI_WEB_TRACE): only calls and chunks at least this slow are
// printed to Serial. handleClient() runs every loop iteration, so tracing unconditionally
// floods the port.
#ifndef LIONWIFI_WEB_TRACE_MS
#define LIONWIFI_WEB_TRACE_MS 200
#endif

// ---- File-listing look & feel ----------------------------------------------
// The directory page (/spiffs/ls, /sd/ls) ships a small built-in stylesheet
// (light + dark theme). It costs ~2.0 KB of flash (the CSS string is ~2012 B).
// It is fully configurable WITHOUT editing this library — pick the level of
// control you need:
//
//  1. TWEAK the palette / add rules while KEEPING the built-in sheet. The default
//     is exposed as the macro DEFAULT_FS_BROWSER_CSS, so prepend your overrides
//     and append it back (adjacent string literals concatenate):
//         #define FS_BROWSER_CSS ":root{--fs-accent:#0aa}" DEFAULT_FS_BROWSER_CSS
//     Every color is a :root custom property, so a one-line var override re-themes
//     everything. Vars: --fs-bg --fs-fg --fs-card --fs-line --fs-muted
//           --fs-accent --fs-danger   (each has a dark-theme value in @media).
//
//  2. REPLACE the whole stylesheet:  -D FS_BROWSER_CSS='"...your css..."'
//     (a string literal). Easiest from a force-included config header:
//         #define FS_BROWSER_CSS ".fs-table{font-size:16px;width:100%}"
//     Flash cost then = the length of YOUR string instead of ~2 KB. Keep the
//     class names below so the markup still targets your rules.
//
//  3. TURN IT OFF:  -D NO_FS_BROWSER_CSS
//     Emits no <style> at all — the page falls back to the browser's default
//     table (plain, but fully functional). Saves the full ~2.0 KB of flash.
//     Combine with option 2 in your own page wrapper if you serve CSS elsewhere.
//
// Stable class names the markup uses (target these from options 1/2):
//   .fs-wrap      page container (centered, max-width)
//   .fs-upload    the upload <form> row
//   .fs-btn       the Upload submit button
//   .fs-table     the listing <table>            (thead / tbody / tfoot)
//   th/td.name    filename column   (td.name holds .fs-link for files)
//   th/td.size    size column       (shows "DIR" for folders)
//   th/td.time    created/modified columns       (only with USE_FILE_TIME)
//   th/td.actions action column
//   tr.dir        a folder row
//   .fs-link      the filename link (download)
//   .act          an action link (Tail / Download)
//   .act-del      the Delete action link (danger color)
//   .fs-summary   the Total/Free footer rows
//   .fs-home      the "Home" link under the table
// ---- One shared stylesheet served from the filesystem ----------------------
//      -D LIONWIFI_COMMON_CSS
//
// With this flag the library prints no stylesheet into its pages at all: they
// carry a <link> to a file on the filesystem, and the route serving that file is
// registered for you. The built-in sheets (this one and the /aps one) are then
// not compiled — that is the point. The app partition is mirrored for OTA, so a
// kilobyte in PROGMEM costs two kilobytes of flash, while a kilobyte on the
// filesystem costs one. With the flag OFF nothing changes, byte for byte.
//
// The file is not part of the firmware image, and flashing firmware does not
// touch the filesystem, so it is uploaded once per node — e.g. through the
// browser's own upload form:
//     curl -u <user>:<pass> -F "name=@common-styles.css" http://<ip>/spiffs/ls
// A ready sheet covering every class this library emits ships in extras/, with
// the details in extras/readme.md.
//
// A MISSING FILE IS NOT SILENT, and needs no boot-time check: the route answers
// with LIONWIFI_COMMON_CSS_FALLBACK — a few hundred bytes that keep the page
// plain but readable — and logs one warning per boot. Being asked for the
// fallback IS the signal that the file is absent.
//
// Knobs: LIONWIFI_COMMON_CSS_PATH   (default /common-styles.css)
//        LIONWIFI_COMMON_CSS_MAXAGE (seconds, default 1209600 = two weeks; the
//          price of a fixed file name is that a replaced sheet lives on in an
//          already-open browser until this expires, Ctrl+F5 cures it)
//        LIONWIFI_COMMON_CSS_FALLBACK (the emergency minimum itself)
#ifdef LIONWIFI_COMMON_CSS
#ifndef LIONWIFI_COMMON_CSS_PATH
#define LIONWIFI_COMMON_CSS_PATH "/common-styles.css"
#endif
#ifndef LIONWIFI_COMMON_CSS_MAXAGE
#define LIONWIFI_COMMON_CSS_MAXAGE "1209600"
#endif
#define LIONWIFI_COMMON_CSS_LINK "<link rel=\"stylesheet\" href=\"" LIONWIFI_COMMON_CSS_PATH "\">"
#ifndef LIONWIFI_COMMON_CSS_FALLBACK
// Deliberately tiny and opinion-free: readable text and a table with lines,
// nothing else. It exists so that a node whose sheet was never uploaded is still
// usable, not so that it looks right.
#define LIONWIFI_COMMON_CSS_FALLBACK                                                               \
    "body{margin:0;padding:12px;font-family:system-ui,sans-serif;font-size:14px;line-height:1.4}"  \
    "table{border-collapse:collapse}"                                                              \
    "th,td{padding:4px 8px;border-bottom:1px solid #ccc;text-align:left}"                          \
    "th{font-size:12px}"
#endif
#endif

#if !defined(NO_FS_BROWSER_CSS) && !defined(LIONWIFI_COMMON_CSS)
// The built-in sheet is exposed as DEFAULT_FS_BROWSER_CSS so you can KEEP it and
// just prepend overrides:  -D FS_BROWSER_CSS='":root{--fs-accent:#0aa}" DEFAULT_FS_BROWSER_CSS'
#define DEFAULT_FS_BROWSER_CSS \
":root{--fs-bg:#f3f4f6;--fs-fg:#1f2937;--fs-card:#fff;--fs-line:#e5e7eb;--fs-muted:#6b7280;--fs-accent:#6366f1;--fs-danger:#dc2626;}" \
"*{box-sizing:border-box;}" \
"body{margin:0;padding:24px;font-family:system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;background:var(--fs-bg);color:var(--fs-fg);font-size:14px;line-height:1.45;}" \
".fs-wrap{max-width:900px;margin:0 auto;}" \
".fs-upload{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin:0 0 16px;}" \
".fs-btn{background:var(--fs-accent);color:#fff;border:0;border-radius:8px;padding:8px 16px;font:inherit;cursor:pointer;}" \
".fs-btn:hover{filter:brightness(1.08);}" \
".fs-table{width:100%;border-collapse:collapse;background:var(--fs-card);border:1px solid var(--fs-line);border-radius:12px;overflow:hidden;}" \
".fs-table th,.fs-table td{padding:8px 12px;text-align:left;border-bottom:1px solid var(--fs-line);}" \
".fs-table th{font-size:12px;text-transform:uppercase;letter-spacing:.04em;color:var(--fs-muted);background:rgba(0,0,0,.02);}" \
".fs-table tbody tr:hover{background:rgba(99,102,241,.06);}" \
".fs-table .size{white-space:nowrap;color:var(--fs-muted);}" \
".fs-table .time{white-space:nowrap;color:var(--fs-muted);font-size:12px;}" \
".fs-table .actions{white-space:nowrap;}" \
".fs-link{color:var(--fs-fg);text-decoration:none;font-weight:500;}" \
".fs-link:hover{color:var(--fs-accent);text-decoration:underline;}" \
"tr.dir .name{color:var(--fs-muted);font-weight:600;}" \
".act{color:var(--fs-accent);text-decoration:none;margin-right:10px;font-size:13px;}" \
".act:hover{text-decoration:underline;}" \
".act-del{color:var(--fs-danger);}" \
".fs-summary td{color:var(--fs-muted);font-weight:600;border-bottom:0;}" \
".fs-home{display:inline-block;margin-top:16px;color:var(--fs-accent);text-decoration:none;}" \
".fs-home:hover{text-decoration:underline;}" \
"@media(prefers-color-scheme:dark){" \
":root{--fs-bg:#0f172a;--fs-fg:#e5e7eb;--fs-card:#1e293b;--fs-line:#334155;--fs-muted:#94a3b8;--fs-accent:#a78bfa;--fs-danger:#f87171;}" \
".fs-table th{background:rgba(255,255,255,.03);}" \
".fs-table tbody tr:hover{background:rgba(167,139,250,.10);}}"
#ifndef FS_BROWSER_CSS
#define FS_BROWSER_CSS DEFAULT_FS_BROWSER_CSS
#endif
#endif

struct FileSystemStats
{
    uint64_t totalSize, freeSize;
};

int DirEntrySort(const void *cmp1, const void *cmp2);

class FsBrowser
{
    const uint32_t TailSize = 8192; // default tail, without ?bytes=

    // ?from= / ?bytes= of a tail request (see LIONWIFI_TAIL_MAX above)
    struct TailArgs
    {
        bool hasFrom = false, hasBytes = false;
        uint32_t from = 0, bytes = 0;
    };

    // Digits only: a typo must not silently become 0 (from=0 is the whole file)
    static bool ParseTailNumber(const String &s, uint32_t &out)
    {
        const char *c = s.c_str();
        if (*c < '0' || *c > '9')
            return false;
        char *end;
        unsigned long v = strtoul(c, &end, 10);
        if (*end)
            return false;
        out = (uint32_t)v;
        return true;
    }

    void TailWindow(uint32_t fsize, const TailArgs &a, uint32_t &pos, uint32_t &len) const
    {
        if (a.hasFrom)
        {
            pos = a.from < fsize ? a.from : fsize;
            len = fsize - pos;
            if (a.hasBytes && a.bytes < len)
                len = a.bytes;
            if (len > LIONWIFI_TAIL_MAX) // keep the start: the client continues from pos + len
                len = LIONWIFI_TAIL_MAX;
        }
        else
        {
            uint32_t want = a.hasBytes ? a.bytes : TailSize;
            if (want > LIONWIFI_TAIL_MAX) // keep the end: X-Tail-From shows where it starts
                want = LIONWIFI_TAIL_MAX;
            pos = fsize > want ? fsize - want : 0;
            len = fsize - pos;
        }
    }

private:
#ifdef ESP32
#ifdef NO_ASYNC_WEB_SERVER
    WebServer &_server;
#else
    AsyncWebServer &_server;
#endif
#else
    ESP8266WebServer &_server;
#endif
    bool _doAuth = false;
    const char *_username = nullptr, *_password = nullptr;
#if defined(USE_SD_CARD) && defined(SDFAT)
    FsFile _fsSdUploadFile;
#endif
    File _fsUploadFile;
    // An upload callback may NOT send the HTTP response — neither on the async server nor
    // on the sync one. It runs while the request body is still being parsed, so answering
    // there (a redirect, a 500, or the 401 of an auth check) leaves the connection out of
    // step: the remaining body is then read as the next request line. So the callback only
    // records the outcome here, and the route's onRequest handler — which runs after the
    // whole body has been consumed — turns it into a redirect/500.
    bool _uploadOk = false;
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    // The async server runs uploads IN PARALLEL, while the file handle and _uploadOk above
    // exist once: the chunks of a second upload used to land in the first one's file, and
    // both answered OK. So one upload at a time: the request that owns the slot is the only
    // one written, the others are refused with a 409. The pointer is only ever COMPARED,
    // never dereferenced — after a takeover it may be stale, and that is harmless.
    // The slot is freed by the owner's response, by its disconnect, or — as a backstop for
    // a release that never came — taken over after UPLOAD_STALE_MS without a chunk.
    AsyncWebServerRequest *_uploadOwner = nullptr;
    uint32_t _uploadLastMs = 0;
    static constexpr uint32_t UPLOAD_STALE_MS = 30000;
#endif

public:
    // `server` is the consumer's web server (type varies by platform/build).
    // Diagnostics and the FS semaphore go through the global LionLogger `Logger`.
    // Pass username/password for HTTP Basic auth, or NULL/NULL to disable it.
#ifdef ESP32
#ifdef NO_ASYNC_WEB_SERVER
    FsBrowser(WebServer &server, const char *username, const char *password) : _server(server)
#else
    FsBrowser(AsyncWebServer &server, const char *username, const char *password) : _server(server)
#endif
#else // ESP8266
    FsBrowser(ESP8266WebServer &server, const char *username, const char *password) : _server(server)
#endif
    {
        if (username && password)
        {
            _username = username;
            _password = password;
            _doAuth = true;
        }
    }

    // Holds a server reference, an open upload File and registered routes —
    // single-instance, non-copyable (a copy would alias all of that).
    FsBrowser(const FsBrowser &) = delete;
    FsBrowser &operator=(const FsBrowser &) = delete;

    // Returns a flash-resident MIME type for the file extension (no String built
    // here; the caller materializes one only if its API needs it).
    static const __FlashStringHelper *GetContentType(const String &filename)
    {
        if (filename.endsWith(".html") || filename.endsWith(".htm"))
            return __text_html__F;
        else if (filename.endsWith(".css"))
            return F("text/css");
        else if (filename.endsWith(".js"))
            return F("application/javascript");
        else if (filename.endsWith(".ico"))
            return F("image/x-icon");
        else if (filename.endsWith(".png"))
            return F("image/png");
        else if (filename.endsWith(".jpg"))
            return F("image/jpeg");
        else if (filename.endsWith(".gz"))
            return F("application/x-gzip");
        return __text_plain__F;
    }

    // Percent-encode a filename for use inside an href, so spaces / UTF-8 bytes /
    // reserved chars ('#', '?', '&', …) yield a valid URL. '/' and unreserved
    // chars pass through. (The cores expose urlDecode() but no urlEncode().)
    // Decoding back to the real name happens server-side: the sync WebServer
    // leaves uri() percent-encoded so we urlDecode() it in onNotFound; the async
    // server already decodes request->url().
    static String UrlEncode(const char *s)
    {
        static const char hex[] = "0123456789ABCDEF";
        String out;
        for (; *s; s++)
        {
            unsigned char c = (unsigned char)*s;
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                c == '-' || c == '_' || c == '.' || c == '~' || c == '/')
                out += (char)c;
            else
            {
                out += '%';
                out += hex[c >> 4];
                out += hex[c & 0x0F];
            }
        }
        return out;
    }

    static String FileSize(uint64_t size)
    {
        if (size < 100000)
            return String((uint32_t)size);
        if (size < 100 * 1024 * 1024l)
            return String((uint32_t)(size / 1024l)) + F("k");
        return String((uint32_t)(size / 1024l / 1024l)) + F("m");
    }

    static void FileSize(uint64_t size, Stream &out)
    {
        if (size < 100000)
            out.print((uint32_t)size);
        else if (size < 100 * 1024 * 1024l)
            out.printf_P(PSTR("%ldk"), (uint32_t)(size / 1024l));
        else
            out.printf_P(PSTR("%ldm"), (uint32_t)(size / 1024l / 1024l));
    }

    static String FileTime(time_t unix)
    {
#ifdef USE_FILE_TIME
        static char buffer[64];
        buffer[63] = 0;
        struct tm *timeinfo = localtime(&unix);
        if (!timeinfo)
            return String(F("Unknown"));
        snprintf_P(buffer, 63, PSTR("%02d/%02d/%04d<br>%02d:%02d:%02d"), timeinfo->tm_mon + 1, timeinfo->tm_mday, timeinfo->tm_year + 1900, timeinfo->tm_hour, timeinfo->tm_min, timeinfo->tm_sec);
        return String(buffer);
#else
        return String(F("Unknown"));
#endif
    }

#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    bool DoAuth(AsyncWebServerRequest *request)
    {
#ifdef NO_AUTH
        return true; // Authentication disabled at build time — plain access.
#endif
        if (_doAuth && !request->authenticate(_username, _password))
        {
            request->requestAuthentication();
            // Logged like on the sync path: without this line a 401 was invisible,
            // and the overwritten-challenge bug above read as "the file is gone".
            Logger.Log_P(ILogger::LvlWarning, PSTR("Need auth for %s: %s"),
                         request->client()->remoteIP().toString().c_str(), request->url().c_str());
            return false;
        }
        return true;
    }
#else
    // Check the credentials WITHOUT answering. Needed wherever a response must not be sent
    // yet — above all in an upload callback: any response while the body is still being
    // received desynchronises the connection, and the rest of the body is then parsed as
    // the next request line ("Invalid request: GIF89a" and friends).
    bool IsAuthenticated()
    {
#ifdef NO_AUTH
        return true;
#endif
        return !_doAuth || _server.authenticate(_username, _password);
    }

    bool DoAuth()
    {
#ifdef NO_AUTH
        return true; // Authentication disabled at build time — plain access.
#endif
        if (_doAuth && !_server.authenticate(_username, _password))
        {
            _server.requestAuthentication();
            Logger.Log_P(ILogger::LvlWarning, PSTR("Need auth for %d.%d.%d.%d: %s"), _server.client().remoteIP()[0], _server.client().remoteIP()[1], _server.client().remoteIP()[2], _server.client().remoteIP()[3], _server.uri().c_str());
            return false;
        }
        return true;
    }
#endif

#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    static bool GetTailArgs(AsyncWebServerRequest *request, TailArgs &a)
    {
        auto p = request->getParam("from");
        if (p && !(a.hasFrom = ParseTailNumber(p->value(), a.from)))
            return false;
        p = request->getParam("bytes");
        if (p && !(a.hasBytes = ParseTailNumber(p->value(), a.bytes)))
            return false;
        return true;
    }

    // f is open; seeks it to the window and queues the response. Works for fs::File and
    // SdFat's FsFile alike — they share size/seek/read.
    template <typename F>
    void SendTailAsync(AsyncWebServerRequest *request, std::shared_ptr<F> f, const char *name, bool sd, const TailArgs &a)
    {
        uint32_t fsize = f->size(), pos, len;
        TailWindow(fsize, a, pos, len);
        if (pos)
            f->seek(pos);
        AsyncWebServerResponse *response;
        if (len)
            response = request->beginResponse(String(GetContentType(name)), len,
                [f, len](uint8_t *buffer, size_t maxLen, size_t index) -> size_t
                {
                    // A from=&bytes= window ends mid-file: never read past it
                    if (index >= len)
                        return 0;
                    if (maxLen > len - index)
                        maxLen = len - index;
                    int n = f->read(buffer, maxLen);
                    return n > 0 ? (size_t)n : 0;
                });
        else // nothing new past from= — a callback response of length 0 is not worth the risk
            response = request->beginResponse(200, String(GetContentType(name)), "");
        response->addHeader(F("X-File-Size"), String(fsize));
        response->addHeader(F("X-Tail-From"), String(pos));
        request->send(response);
        // No log line here: a tail is POLLED, and every poll used to append a line to the
        // very log being read — a page left open fed the log (and the FS lock) by itself.
    }

    // Always true = "a response is queued", errors included. The result travels up through
    // HandleFileRead() to onNotFound(), which answers false with its own 404 — on top of
    // ours: a 429 "Server Busy" or a 400 on a bad tail window reached the client as a bare
    // 404 (the same trap DoAuth fell into before 1.3.4).
    bool SendFileResponse(const char *name, AsyncWebServerRequest *request, bool sd, bool tail, bool forceDownload = false)
    {
        bool exists = false;
        if (!Logger.TryLockFsSemaphore())
        {
            request->send(429, __text_plain__F, F("Server Busy"));
            return true;
        }
#ifdef USE_SD_CARD
        if (sd) {
            String sdPath = name;
            if (sdPath.length() > 0 && sdPath[0] != '/') {
                sdPath = "/" + sdPath;
            }
            exists = SD.exists(sdPath.c_str());
        }
#endif
        if (!sd)
            exists = LIONWIFI_FS.exists(name);
        if (!exists)
        {
            Logger.UnlockFsSemaphore();
            Logger.Log_P(ILogger::LvlWarning, PSTR("sendFileResponse: %s file %s not found"), (sd ? F("SD") : F("SP")), name);
            request->send(404, __text_plain__F, String(F("Can't find ")) + (sd ? F("SD") : F("SP")) + F(" file ") + name);
            return true;
        }
        if (tail) // Stream the window under a correct Content-Length — no buffer of its size
        {
            TailArgs a;
            if (!GetTailArgs(request, a))
            {
                Logger.UnlockFsSemaphore();
                request->send(400, __text_plain__F, F("400: from/bytes must be a number"));
                return true;
            }
            // Like a full download below: the open file lives in the response (shared_ptr
            // in the filler) and the FS semaphore is NOT held for the whole transfer.
#ifdef USE_SD_CARD
            if (sd)
            {
                String sdPath = name;
                if (sdPath.length() > 0 && sdPath[0] != '/')
                    sdPath = "/" + sdPath;
#ifdef SDFAT
                auto f = std::make_shared<FsFile>();
                bool opened = f->open(sdPath.c_str(), O_RDONLY);
#else
                auto f = std::make_shared<File>(SD.open(sdPath.c_str(), SD_FILE_READ));
                bool opened = (bool)*f;
#endif
                if (opened)
                    SendTailAsync(request, f, name, sd, a);
                Logger.UnlockFsSemaphore();
                if (!opened)
                    request->send(500, __text_plain__F, F("500: SD open failed"));
                return true;
            }
#endif
            auto f = std::make_shared<File>(LIONWIFI_FS.open(name, "r"));
            bool opened = (bool)*f;
            if (opened)
                SendTailAsync(request, f, name, sd, a);
            Logger.UnlockFsSemaphore();
            if (!opened)
                request->send(500, __text_plain__F, F("500: open failed"));
            return true;
        }

#ifdef USE_SD_CARD
        if (sd)
        {
            String sdPath = name;
            if (sdPath.length() > 0 && sdPath[0] != '/')
                sdPath = "/" + sdPath;
#ifdef SDFAT
            // SdFat's FsFile is not an fs::FS, so beginResponse(FS,...) can't serve
            // it. Stream via a chunked response; the file lives in a shared_ptr
            // captured by the filler, so it is closed when the stream finishes OR
            // the client aborts (the response and its captured copy are destroyed).
            auto f = std::make_shared<FsFile>();
            if (!f->open(sdPath.c_str(), O_RDONLY))
            {
                Logger.UnlockFsSemaphore();
                request->send(500, __text_plain__F, F("500: SD open failed"));
                return true;
            }
            AsyncWebServerResponse *response = request->beginChunkedResponse(GetContentType(name),
                [f](uint8_t *buffer, size_t maxLen, size_t index) -> size_t
                {
                    (void)index;
                    int n = f->read(buffer, maxLen);
                    return n > 0 ? (size_t)n : 0;
                });
            if (forceDownload)
                response->addHeader(F("Content-Disposition"), String(F("attachment; filename=")) + (name[0] == '/' ? name + 1 : name));
            request->send(response);
#else
            AsyncWebServerResponse *response = request->beginResponse(SD, sdPath.c_str(), GetContentType(name), forceDownload);
            request->send(response);
#endif
        }
        else
        {
#endif
            AsyncWebServerResponse *response = request->beginResponse(LIONWIFI_FS, name, GetContentType(name), forceDownload);
            request->send(response);
#ifdef USE_SD_CARD
        }
#endif
        Logger.UnlockFsSemaphore();

        Logger.Log_P(ILogger::LvlDebug, PSTR("sendFileResponse: %s(%s)"), name, sd ? "Sd" : "SP");
        return true;
    }
#else // sync web server (ESP8266, or ESP32 + NO_ASYNC_WEB_SERVER)
    bool SendFileResponse(const char *name, bool sd, bool tail, bool forceDownload = false)
    {
        if (!Logger.TryLockFsSemaphore()) // no-op (true) on ESP8266; real lock on ESP32+WebServer
        {
            _server.send(429, __text_plain__F, F("Server Busy"));
            return false;
        }
        File dataFile;

#ifdef USE_SD_CARD
        if (sd)
        {
            // Normalize a leading '/' — the SD VFS needs it, and /sd/tail strips
            // the slash (substring(9)) while /sd/download keeps it.
            String sdPath = (name[0] == '/') ? String(name) : (String('/') + name);
            dataFile = SD.open(sdPath.c_str(), SD_FILE_READ);
        }
        else
#endif
            dataFile = LIONWIFI_FS.open(name, "r");

        if (!dataFile)
        {
            Logger.UnlockFsSemaphore();
            Logger.Log_P(ILogger::LvlWarning, PSTR("sendFileResponse: %s file %s not found"), (sd ? F("SD") : F("SP")), name);
            _server.send(404, __text_plain__F, String(F("Can't find ")) + (sd ? F("SD") : F("SP")) + F(" file ") + name);
            return false;
        }
        if (forceDownload)
        {
            _server.sendHeader(F("Content-Disposition"), String(F("attachment; filename=")) + (name[0] == '/'?name+1:name));
            _server.sendHeader(F("Content-Transfer-Encoding"), F("binary"));
            _server.sendHeader(F("Expires"), F("0"));
            _server.sendHeader(F("Cache-Control"), F("must-revalidate, post-check=0, pre-check=0"));
            _server.sendHeader(F("Pragma"), F("public"));
        }
        if (tail) // Send only the window (see LIONWIFI_TAIL_MAX) with a CORRECT Content-Length.
        {         // streamFile() advertises the full file size while sending only
                  // the tail → body/length mismatch and a hung client on big logs.
            TailArgs a;
            if ((_server.hasArg(F("from")) && !(a.hasFrom = ParseTailNumber(_server.arg(F("from")), a.from)))
                || (_server.hasArg(F("bytes")) && !(a.hasBytes = ParseTailNumber(_server.arg(F("bytes")), a.bytes))))
            {
                dataFile.close();
                Logger.UnlockFsSemaphore();
                _server.send(400, __text_plain__F, F("400: from/bytes must be a number"));
                return false;
            }
            uint32_t fsize = dataFile.size(), pos, tailWindow;
            TailWindow(fsize, a, pos, tailWindow);
            if (pos)
                dataFile.seek(pos);
            _server.sendHeader(F("X-File-Size"), String(fsize));
            _server.sendHeader(F("X-Tail-From"), String(pos));
            // Stream the tail in small chunks under a CORRECT Content-Length, with no big
            // buffer anywhere. It used to read the whole tail (up to 8 KB) into a char[]
            // and hand it to send(200, type, buf), which copied it into a String on top of
            // that: on a fragmented ESP8266 heap the allocation failed and the body came
            // out EMPTY (Content-Length 0) while the log cheerfully reported
            // read=TailSize. (streamFile() is no use either — it declares the whole file
            // length, and we are sending only the end of it.)
            size_t tailLen = tailWindow;
            _server.setContentLength(tailLen);
            _server.send(200, GetContentType(name), emptyString);
            uint8_t chunk[LIONWIFI_FS_CHUNK];
            size_t sent = 0;
#ifdef LIONWIFI_WEB_TRACE
            const uint32_t tailStart = millis();
            unsigned tailChunks = 0;
#endif
            while (sent < tailLen)
            {
                size_t want = tailLen - sent;
                if (want > sizeof(chunk))
                    want = sizeof(chunk);
                int n = dataFile.read(chunk, want);
                if (n <= 0)
                    break;
#ifdef LIONWIFI_WEB_TRACE
                // Every chunk is one socket write, and on ESP32 a write to a client
                // that stopped reading burns 10 s (WIFI_CLIENT_MAX_WRITE_RETRY x 1 s
                // of select) without sending a byte. An 8 KB tail is 16 chunks, so a
                // silent client costs 160 s here -- print the slow ones by name.
                const uint32_t chunkStart = millis();
#endif
                _server.sendContent((const char *)chunk, (size_t)n);
                sent += n;
                // A month of data is thousands of chunks; a write that fits the socket
                // buffer does not yield, so give the system its turn here
                yield();
#ifdef LIONWIFI_WEB_TRACE
                const uint32_t chunkMs = millis() - chunkStart;
                tailChunks++;
                if (chunkMs >= LIONWIFI_WEB_TRACE_MS)
                    Serial.printf_P(PSTR("  tail chunk %u (%d B): %lu ms\n"), tailChunks, n,
                                    (unsigned long)chunkMs);
#endif
            }
            dataFile.close();
            Logger.UnlockFsSemaphore();
#ifdef LIONWIFI_WEB_TRACE // only when tracing: a polled tail must not feed its own log
            Logger.Log_P(ILogger::LvlDebug, PSTR("Sent tail %s(%s), %u bytes from %lu in %lu ms (%u chunks)"),
                         name, sd ? "Sd" : "SP", (unsigned)sent, (unsigned long)pos,
                         (unsigned long)(millis() - tailStart), tailChunks);
#endif
            return true;
        }
#ifdef LIONWIFI_WEB_TRACE
        const uint32_t fileStart = millis();
#endif
        size_t sent = _server.streamFile(dataFile, GetContentType(name));
        dataFile.close();
        Logger.UnlockFsSemaphore();
#ifdef LIONWIFI_WEB_TRACE
        // streamFile() writes in HTTP_DOWNLOAD_UNIT_SIZE pieces internally, so the
        // same per-write stall applies; we can only time the whole transfer here.
        const uint32_t fileMs = millis() - fileStart;
        if (fileMs >= LIONWIFI_WEB_TRACE_MS)
            Serial.printf_P(PSTR("WEB file %s: %u B in %lu ms\n"), name, (unsigned)sent,
                            (unsigned long)fileMs);
#endif
#ifndef LOG_FAVICON
        if (strcasecmp_P(name, __slash_favicon_ico__P) != 0)
#endif
            Logger.Log_P(ILogger::LvlDebug, PSTR("Sent %s(%s), %u bytes"), name, sd ? "Sd" : "SP", (unsigned)sent);
        return true;
    }
#endif

    // Rename a file (used by /ren/<name>?to=<newname> and /sd/ren/...). The
    // target gets a leading '/' if missing; an existing target is NOT
    // overwritten (rename refused). Internal FS access goes under the Logger's
    // FS semaphore, same as delete.
    // Returns nullptr on success, or a short flash-string reason for the
    // refusal — the route handler turns it into a 409 body.
    const __FlashStringHelper *RenameFile(const String &from, String to, bool sd)
    {
        if (!to.length())
            return F("missing ?to=<new name>");
        if (to[0] != '/')
            to = "/" + to;
        const __FlashStringHelper *err = nullptr;
        if (!sd)
        {
            if (!Logger.TryLockFsSemaphore())
                return F("filesystem busy, try again");
            if (!LIONWIFI_FS.exists(from))
                err = F("source file not found");
            else if (LIONWIFI_FS.exists(to))
                err = F("target name already exists");
            else if (!LIONWIFI_FS.rename(from, to))
                err = F("rename failed");
            Logger.UnlockFsSemaphore();
        }
#ifdef USE_SD_CARD
        else
        {
            String f = (from.length() && from[0] == '/') ? from : String('/') + from;
            if (!SD.exists(f.c_str()))
                err = F("source file not found");
            else if (SD.exists(to.c_str()))
                err = F("target name already exists");
            else if (!SD.rename(f.c_str(), to.c_str()))
                err = F("rename failed");
        }
#endif
        if (err) // the detailed reason goes into the HTTP response
            Logger.Log_P(ILogger::LvlWarning, PSTR("Rename %s -> %s (%s) refused"),
                         from.c_str(), to.c_str(), sd ? "SD" : LIONWIFI_FS_NAME);
        else
            Logger.Log_P(ILogger::LvlInfo, PSTR("Rename %s -> %s (%s) OK"),
                         from.c_str(), to.c_str(), sd ? "SD" : LIONWIFI_FS_NAME);
        return err;
    }

    // Copy a file (used by /cp/<name>?to=<newname> and /sd/cp/...). Same contract
    // as RenameFile: leading '/' added to the target, an existing target is NOT
    // overwritten, internal FS access goes under the Logger's FS semaphore.
    // Copies in LIONWIFI_FS_CHUNK-byte chunks; on a failed/short write the partial
    // target is removed. Returns nullptr on success or a flash-string refusal reason (409).
    // The copy is SYNCHRONOUS in the web handler, so big files are refused
    // (LIONWIFI_FS_COPY_MAX, override with -D): a multi-second flash write would
    // stall the web task past its watchdog. The loop still yields every 16 chunks
    // as a safety net.
#ifndef LIONWIFI_FS_COPY_MAX
#define LIONWIFI_FS_COPY_MAX (64UL * 1024)
#endif
    const __FlashStringHelper *CopyFile(const String &from, String to, bool sd)
    {
        if (!to.length())
            return F("missing ?to=<new name>");
        if (to[0] != '/')
            to = "/" + to;
        const __FlashStringHelper *err = nullptr;
        if (!sd)
        {
            if (!Logger.TryLockFsSemaphore())
                return F("filesystem busy, try again");
            if (!LIONWIFI_FS.exists(from))
                err = F("source file not found");
            else if (LIONWIFI_FS.exists(to))
                err = F("target name already exists");
            else
            {
                File src = LIONWIFI_FS.open(from, "r");
                File dst = LIONWIFI_FS.open(to, "w");
                if (!src || !dst)
                    err = F("open failed");
                else if (src.size() > LIONWIFI_FS_COPY_MAX)
                    err = F("file too big to copy");
                else
                {
                    uint8_t buf[LIONWIFI_FS_CHUNK];
                    uint16_t chunks = 0;
                    while (!err)
                    {
                        size_t got = src.read(buf, sizeof(buf));
                        if (!got)
                            break;
                        if (dst.write(buf, got) != got)
                            err = F("write failed (FS full?)");
                        else if ((++chunks & 0x0F) == 0)
                            delay(1); // feed the watchdog / let other tasks in
                    }
                }
                if (src)
                    src.close();
                if (dst)
                    dst.close();
                if (err)
                    LIONWIFI_FS.remove(to); // do not leave a half-written stub behind
            }
            Logger.UnlockFsSemaphore();
        }
#ifdef USE_SD_CARD
        else
        {
            String f = (from.length() && from[0] == '/') ? from : String('/') + from;
            if (!SD.exists(f.c_str()))
                err = F("source file not found");
            else if (SD.exists(to.c_str()))
                err = F("target name already exists");
            else
            {
                MySdFile src = SD.open(f.c_str(), SD_FILE_READ);
                MySdFile dst = SD.open(to.c_str(), SD_FILE_WRITE);
                if (!src || !dst)
                    err = F("open failed");
                else if (src.size() > LIONWIFI_FS_COPY_MAX)
                    err = F("file too big to copy");
                else
                {
                    uint8_t buf[LIONWIFI_FS_CHUNK];
                    uint16_t chunks = 0;
                    while (!err)
                    {
                        size_t got = src.read(buf, sizeof(buf));
                        if (!got)
                            break;
                        if (dst.write(buf, got) != got)
                            err = F("write failed (card full?)");
                        else if ((++chunks & 0x0F) == 0)
                            delay(1); // feed the watchdog / let other tasks in
                    }
                }
                if (src)
                    src.close();
                if (dst)
                    dst.close();
                if (err)
                    SD.remove(to.c_str());
            }
        }
#endif
        if (err)
            Logger.Log_P(ILogger::LvlWarning, PSTR("Copy %s -> %s (%s) refused"),
                         from.c_str(), to.c_str(), sd ? "SD" : LIONWIFI_FS_NAME);
        else
            Logger.Log_P(ILogger::LvlInfo, PSTR("Copy %s -> %s (%s) OK"),
                         from.c_str(), to.c_str(), sd ? "SD" : LIONWIFI_FS_NAME);
        return err;
    }

#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    bool HandleFileRead(String path, AsyncWebServerRequest *request, bool auth = true) // send the right file to the client (if it exists)
    {
        // Return TRUE on a failed auth: DoAuth() has already queued the 401
        // challenge, and the only caller that looks at the result is onNotFound(),
        // which answers `false` with its own 404 — that overwrote the challenge, so
        // the browser got a bare "404: Not Found" instead of a password prompt on
        // every FsBrowser path without its own route (/tail, /download, /spiffs/...).
        // "Response already sent" is exactly what true means here.
        if (auth && !DoAuth(request))
            return true;
#else // sync web server (ESP8266, or ESP32 + NO_ASYNC_WEB_SERVER)
    bool HandleFileRead(const String &path, bool auth = true) // send the right file to the client (if it exists)
    {
        if (auth && !DoAuth())
            return false;
#endif

        if (path.startsWith("/del"))
        {
            String name = path.substring(4);
            Logger.Log_P(ILogger::LvlDebug, PSTR("about to delete %s"), name.c_str());

            bool del = false;
            if (Logger.TryLockFsSemaphore())
            {
                if (LIONWIFI_FS.exists(name))
                {
                    LIONWIFI_FS.remove(name);
                    del = true;
                }
                Logger.UnlockFsSemaphore();
            }
            else // busy is not "no such file": answer like cp/ren do, not with onNotFound's 404
            {
                Logger.Log_P(ILogger::LvlWarning, PSTR("Delete %s refused: filesystem busy"), name.c_str());
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
                request->send(409, __text_plain__F, F("Delete failed: filesystem busy, try again"));
#else
                _server.send(409, __text_plain__F, F("Delete failed: filesystem busy, try again"));
#endif
                return true;
            }
            if (!del)
                return false;
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
            request->redirect(F("/spiffs/ls"));
#else
            _server.sendHeader(F("Location"), F("/spiffs/ls")); // Redirect the client to the success page
            _server.send(303);
#endif
            return true;
        }

        if (path.startsWith("/ren"))
        {
            String name = path.substring(4); // "/ren/foo" -> "/foo"
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
            String to = request->hasParam("to") ? request->getParam("to")->value() : emptyString;
            const __FlashStringHelper *err = RenameFile(name, to, false);
            if (err)
                request->send(409, __text_plain__F, String(F("Rename failed: ")) + err);
            else
                request->redirect(F("/spiffs/ls"));
#else
            const __FlashStringHelper *err = RenameFile(name, _server.arg(F("to")), false);
            if (err)
                _server.send(409, __text_plain__F, String(F("Rename failed: ")) + err);
            else
            {
                _server.sendHeader(F("Location"), F("/spiffs/ls"));
                _server.send(303);
            }
#endif
            return true;
        }

        if (path.startsWith("/cp/"))
        {
            String name = path.substring(3); // "/cp/foo" -> "/foo"
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
            String to = request->hasParam("to") ? request->getParam("to")->value() : emptyString;
            const __FlashStringHelper *err = CopyFile(name, to, false);
            if (err)
                request->send(409, __text_plain__F, String(F("Copy failed: ")) + err);
            else
                request->redirect(F("/spiffs/ls"));
#else
            const __FlashStringHelper *err = CopyFile(name, _server.arg(F("to")), false);
            if (err)
                _server.send(409, __text_plain__F, String(F("Copy failed: ")) + err);
            else
            {
                _server.sendHeader(F("Location"), F("/spiffs/ls"));
                _server.send(303);
            }
#endif
            return true;
        }

#ifdef USE_SD_CARD
        if (path.startsWith("/sd/cp/"))
        {
            String name = path.substring(6); // "/sd/cp/foo" -> "/foo"
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
            String to = request->hasParam("to") ? request->getParam("to")->value() : emptyString;
            const __FlashStringHelper *err = CopyFile(name, to, true);
            if (err)
                request->send(409, __text_plain__F, String(F("Copy failed: ")) + err);
            else
                request->redirect(F("/sd/ls"));
#else
            const __FlashStringHelper *err = CopyFile(name, _server.arg(F("to")), true);
            if (err)
                _server.send(409, __text_plain__F, String(F("Copy failed: ")) + err);
            else
            {
                _server.sendHeader(F("Location"), F("/sd/ls"));
                _server.send(303);
            }
#endif
            return true;
        }

        if (path.startsWith("/sd/ren/"))
        {
            String name = path.substring(7); // "/sd/ren/foo" -> "/foo"
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
            String to = request->hasParam("to") ? request->getParam("to")->value() : emptyString;
            const __FlashStringHelper *err = RenameFile(name, to, true);
            if (err)
                request->send(409, __text_plain__F, String(F("Rename failed: ")) + err);
            else
                request->redirect(F("/sd/ls"));
#else
            const __FlashStringHelper *err = RenameFile(name, _server.arg(F("to")), true);
            if (err)
                _server.send(409, __text_plain__F, String(F("Rename failed: ")) + err);
            else
            {
                _server.sendHeader(F("Location"), F("/sd/ls"));
                _server.send(303);
            }
#endif
            return true;
        }

        if (path.startsWith("/sd/del/"))
        {
            String name = path.substring(8);
            String sdPath = name;
            if (sdPath.length() > 0 && sdPath[0] != '/') {
                sdPath = "/" + sdPath;
            }
            if (SD.exists(sdPath.c_str()))
                SD.remove(sdPath.c_str());
            else
                return false;
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER) // async: `request` exists
            request->redirect(F("/sd/ls"));
#else // sync (ESP8266 or ESP32 + NO_ASYNC_WEB_SERVER): no `request`
            _server.sendHeader(F("Location"), F("/sd/ls")); // Redirect the client to the success page
            _server.send(303);
#endif
            return true;
        }
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
        if (path.startsWith("/sd/tail"))
            return SendFileResponse(path.substring(9).c_str(), request, true, true);
        if (path.startsWith("/sd/download"))
            return SendFileResponse(path.substring(12).c_str(), request, true, false, true); // full file, as attachment
        if (path.startsWith("/sd"))
            return SendFileResponse(path.substring(3).c_str(), request, true, false);
#else
        if (path.startsWith("/sd/tail"))
            return SendFileResponse(path.substring(9).c_str(), true, true);
        if (path.startsWith("/sd/download"))
            return SendFileResponse(path.substring(12).c_str(), true, false, true); // full file, as attachment
        if (path.startsWith("/sd"))
            return SendFileResponse(path.substring(3).c_str(), true, false);
#endif
#endif

#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
        if (path.startsWith("/spiffs"))
            return SendFileResponse(path.substring(7).c_str(), request, false, false);
        if (path.startsWith("/tail"))
            return SendFileResponse(path.substring(5).c_str(), request, false, true);
        if (path.startsWith("/download"))
            return SendFileResponse(path.substring(9).c_str(), request, false, false, true);
        if (path.endsWith("/"))
            path += "index.html"; // If a folder is requested, send the index file
        return SendFileResponse(path.c_str(), request, false, false);
#else
        if (path.startsWith("/spiffs"))
            return SendFileResponse(path.substring(7).c_str(), false, false);
        if (path.startsWith("/tail"))
            return SendFileResponse(path.substring(5).c_str(), false, true);
        if (path.startsWith("/download"))
            return SendFileResponse(path.substring(9).c_str(), false, false, true);
        if (path.endsWith("/"))
        {
            SendFileResponse((path + F("index.html")).c_str(), false, false);// If a folder is requested, send the index file
            return true;
        }
        return SendFileResponse(path.c_str(), false, false);
#endif
        return true;
    }

    void ListSpiffsFiles(Array<DirEntry> &files)
    {
        if (!Logger.TryLockFsSemaphore())
            return;

#ifdef LIONWIFI_LS_EXACT_ALLOC
        // Count first, then allocate exactly once. Array grows by DOUBLING, and during a
        // growth both buffers are alive (new[] → memcpy → delete[]) — so the last step
        // from 32 to 64 entries peaks at 96 entries' worth, not 64. On an ESP8266 with
        // ~10 KB free that peak is what makes a listing flaky, not the final array.
        //
        // Clear(n) on an empty array allocates exactly n and leaves the length at 0, which
        // is precisely a capacity reservation (Reserve() would also set the LENGTH to n,
        // and the append below would then start after the reserved slots).
        //
        // Opt-in because it walks the directory twice: cheap, but not free, and only worth
        // it where heap is tight. A page opened by hand can afford the second pass.
        {
            int count = 0;
#ifdef ESP32
            File cdir = LIONWIFI_FS.open("/");
            File cf;
            while ((cf = cdir.openNextFile())) // double parens: assignment on purpose
            {
                LIONWIFI_WDT_FEED();
                count++;
            }
#else
            Dir cdir = LIONWIFI_FS.openDir("/");
            while (cdir.next())
                count++;
#endif
            if (count > 0)
                files.Clear(count);
        }
#endif

#ifdef ESP32
        File dir = LIONWIFI_FS.open("/");
        File file;
        while ((file = dir.openNextFile())) // double parens: assignment on purpose
#else // ESP8266 uses the Dir iterator API
        Dir dir = LIONWIFI_FS.openDir("/");
        while (dir.next())
#endif
        {
#ifdef ESP32
            LIONWIFI_WDT_FEED();
            DirEntry entry(file.name());
            entry.size = file.size();
#ifdef USE_FILE_TIME
            entry.creationTime = entry.writeTime = file.getLastWrite();
#endif
#else
            DirEntry entry(dir.fileName().c_str());
            entry.size = dir.fileSize();
#ifdef USE_FILE_TIME
            entry.creationTime = dir.fileCreationTime();
            entry.writeTime = dir.fileTime();
#endif
#endif
            files += entry;
        }
        Logger.Log_P(ILogger::LvlDebug, PSTR("Listed %d files from %s"), files.Length(), LIONWIFI_FS_NAME);
        Logger.UnlockFsSemaphore();
    }

    void ListSdFiles(Array<DirEntry> &files)
    {
#ifdef USE_SD_CARD
#ifdef SDFAT
        Logger.Log_P(ILogger::LvlDebug, PSTR("Using SDFAT"));
        FsFile dir, file;
        if (dir.open("/"))
        {
            while (file.openNext(&dir, O_RDONLY))
            {
                char tmp[64];
                tmp[63] = 0;
                file.getName(tmp, 63);
                DirEntry entry(tmp);
                entry.size = file.fileSize();
                entry.isFolder = file.isDir();
#ifdef USE_FILE_TIME
                //entry.creationTime = file.getCreateDateTime();
                //entry.writeTime = file.getModifyDateTime();
#endif
                files += entry;
                file.close();
            }
            dir.close();
        }
#else
        File root = SD.open("/");
        File file;
        while ((file = root.openNextFile())) // double parens: assignment on purpose
        {
#ifdef ESP32
            LIONWIFI_WDT_FEED();
            DirEntry entry(file.name());
            entry.size = file.size();
#ifdef USE_FILE_TIME
            entry.creationTime = entry.writeTime = file.getLastWrite();
#endif
                files += entry;
#else
            // Cap the SD listing at ~120 entries (memory/watchdog guard): once
            // reached, append a final sentinel row and stop enumerating below.
            if (files.Length() >= 120)
            {
                DirEntry entry("zzz.zzz");
                entry.size = 0;
                files += entry;
            }
            else
            {
                DirEntry entry(file.fullName());
                entry.size = file.size();
#ifdef USE_FILE_TIME
                // ESP8266 fs::File has no getCreationTime(); use last-write for both.
                entry.creationTime = entry.writeTime = file.getLastWrite();
#endif
                files += entry;
            }
#endif
            file.close();
            if (files.Length() >= 121)
                break;
        }
        root.close();
#endif
#endif
        Logger.Log_P(ILogger::LvlDebug, PSTR("Listed %d files from SD"), files.Length());
    }

    FileSystemStats GetFsStats(bool sd)
    {
        FileSystemStats stats;
        if (sd)
        {
#ifdef USE_SD_CARD
#ifdef ESP32
#ifdef SDFAT
            stats.totalSize = SD.clusterCount() * (uint64_t)SD.bytesPerCluster();
            stats.freeSize = SD.freeClusterCount() * (uint64_t)SD.bytesPerCluster();
#else
            stats.freeSize = SD.totalBytes() - SD.usedBytes();
            stats.totalSize = SD.totalBytes();
#endif
#else
            // Seems it crashes on ESP8266
#ifdef AVR
            FSInfo64 info;
            SDFS.info64(info);
            stats.totalSize = info.totalBytes;
            stats.freeSize = info.totalBytes - info.usedBytes;
#else
            stats.totalSize = stats.freeSize = 0;
#endif            
#endif
#endif
        }
        else
        {
#ifdef ESP32
            if (Logger.TryLockFsSemaphore())
            {
                stats.freeSize = LIONWIFI_FS.totalBytes() - LIONWIFI_FS.usedBytes();
                stats.totalSize = LIONWIFI_FS.totalBytes();
                Logger.UnlockFsSemaphore();
            }
#else // ESP8266
            FSInfo fs_info;
            LIONWIFI_FS.info(fs_info);
            stats.freeSize = fs_info.totalBytes - fs_info.usedBytes;
            stats.totalSize = fs_info.totalBytes;
#endif
        }
        return stats;
    }

    // ---- /spiffs/ls rendering, shared by the sync ServerStream path and the async
    //      chunked generator. Row printf keeps the format string in flash on ESP8266
    //      (printf_P); on ESP32 PROGMEM is flat and Print has no printf_P. ---------
#ifdef ESP32
#define LS_ROW_PRINTF(o, fmt, ...) (o).printf(fmt, ##__VA_ARGS__)
#else
#define LS_ROW_PRINTF(o, fmt, ...) (o).printf_P(PSTR(fmt), ##__VA_ARGS__)
#endif

    void renderLsHead(Print &out)
    {
        out.print(F("<!doctype html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>Files</title>"));
#ifdef LIONWIFI_COMMON_CSS
        out.print(F(LIONWIFI_COMMON_CSS_LINK));
#elif !defined(NO_FS_BROWSER_CSS)
        out.print(F("<style>" FS_BROWSER_CSS "</style>"));
#endif
        out.print(F("</head><body><div class=\"fs-wrap\">"
                    "<form class=\"fs-upload\" method=\"post\" enctype=\"multipart/form-data\"><input type=\"file\" name=\"name\"><input class=\"fs-btn\" type=\"submit\" value=\"Upload\"></form>"
                    "<table class=\"fs-table\"><thead><tr><th class=\"name\">Name</th><th class=\"size\">Size</th>"));
#ifdef USE_FILE_TIME
        out.print(F("<th class=\"time\">Created</th><th class=\"time\">Modified</th>"));
#endif
        out.print(F("<th class=\"actions\">Action</th></tr></thead><tbody>\n"));
    }

    void renderLsRow(Print &out, DirEntry &entry, bool sd)
    {
        // href targets are percent-encoded; visible text / confirm() prompt stay raw.
        String enc = UrlEncode(entry.fullName);
        if (entry.isFolder) // subfolders listed but not navigable (flat listing)
            LS_ROW_PRINTF(out, "<tr class=\"dir\"><td class=\"name\">%s</td><td class=\"size\">DIR</td>", entry.fullName);
        else
            LS_ROW_PRINTF(out, "<tr><td class=\"name\"><a class=\"fs-link\" href=\"%s\">%s</a></td><td class=\"size\">%s</td>",
                          enc.c_str(), entry.fullName, FileSize(entry.size).c_str());
#ifdef USE_FILE_TIME
        LS_ROW_PRINTF(out, "<td class=\"time\">%s</td><td class=\"time\">%s</td>",
                      FileTime(entry.creationTime).c_str(), FileTime(entry.writeTime).c_str());
#endif
        if (entry.isFolder)
            out.print(F("<td class=\"actions\"></td></tr>\n"));
        else
        {
            if (sd)
                LS_ROW_PRINTF(out, "<td class=\"actions\"><a class=\"act\" href=\"/sd/tail/%s\">Tail</a><a class=\"act\" href=\"/sd/download/%s\">Download</a>"
                                   "<a class=\"act\" href=\"#\" onclick=\"var n=prompt('Rename %s to:','%s');if(n)location='/sd/ren/%s?to='+encodeURIComponent(n);return false\">Ren</a>"
                                   "<a class=\"act\" href=\"#\" onclick=\"var n=prompt('Copy %s to:','%s');if(n)location='/sd/cp/%s?to='+encodeURIComponent(n);return false\">Cp</a>"
                                   "<a class=\"act act-del\" href=\"/sd/del/%s\"",
                              enc.c_str(), enc.c_str(), entry.fullName, entry.fullName, enc.c_str(), entry.fullName, entry.fullName, enc.c_str(), enc.c_str());
            else
                LS_ROW_PRINTF(out, "<td class=\"actions\"><a class=\"act\" href=\"/tail/%s\">Tail</a><a class=\"act\" href=\"/download/%s\">Download</a>"
                                   "<a class=\"act\" href=\"#\" onclick=\"var n=prompt('Rename %s to:','%s');if(n)location='/ren/%s?to='+encodeURIComponent(n);return false\">Ren</a>"
                                   "<a class=\"act\" href=\"#\" onclick=\"var n=prompt('Copy %s to:','%s');if(n)location='/cp/%s?to='+encodeURIComponent(n);return false\">Cp</a>"
                                   "<a class=\"act act-del\" href=\"/del/%s\"",
                              enc.c_str(), enc.c_str(), entry.fullName, entry.fullName, enc.c_str(), entry.fullName, entry.fullName, enc.c_str(), enc.c_str());
            LS_ROW_PRINTF(out, " onclick=\"return confirm('Are you sure to delete %s?')\">Delete</a></td></tr>\n", entry.fullName);
        }
    }

    void renderLsFoot(Print &out, const FileSystemStats &stats)
    {
        out.print(F("</tbody><tfoot>"));
#ifdef USE_FILE_TIME
        LS_ROW_PRINTF(out, "<tr class=\"fs-summary\"><td class=\"name\">Total</td><td class=\"size\">%s</td><td colspan=\"3\"></td></tr>"
                      "<tr class=\"fs-summary\"><td class=\"name\">Free</td><td class=\"size\">%s</td><td colspan=\"3\"></td></tr>",
                      FileSize(stats.totalSize).c_str(), FileSize(stats.freeSize).c_str());
#else
        LS_ROW_PRINTF(out, "<tr class=\"fs-summary\"><td class=\"name\">Total</td><td class=\"size\">%s</td><td></td></tr>"
                      "<tr class=\"fs-summary\"><td class=\"name\">Free</td><td class=\"size\">%s</td><td></td></tr>",
                      FileSize(stats.totalSize).c_str(), FileSize(stats.freeSize).c_str());
#endif
        out.print(F("</tfoot></table><a class=\"fs-home\" href=\"/\">Home</a></div></body></html>"));
    }

#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    // Streaming state for the async chunked LS response — lives in a shared_ptr
    // captured by the filler; freed when the stream completes OR the client aborts.
    struct LsState
    {
        Array<DirEntry> files;
        FileSystemStats stats;
        bool sd = false;
        int phase = 0; // 0 head, 1 rows, 2 foot, 3 done
        int row = 0;
        String pending;   // current not-yet-fully-sent fragment
        size_t pos = 0;   // bytes of `pending` already copied out
    };

    void HandleLs(AsyncWebServerRequest *request, bool sd)
    {
        Logger.Log_P(ILogger::LvlDebug, PSTR("Got LS request, SD = %d, free mem = %ld"), (int)sd,  esp_get_free_heap_size());
        if (!DoAuth(request))
            return;
#else // sync web server (ESP8266, or ESP32 + NO_ASYNC_WEB_SERVER)
    void HandleLs(bool sd)
    {
#if defined(ESP32)
        Logger.Log_P(ILogger::LvlDebug, PSTR("Got LS request, SD = %d, free mem = %ld"), (int)sd,  esp_get_free_heap_size());
#else        
        Logger.Log_P(ILogger::LvlDebug, PSTR("Got LS request, SD = %d, free mem = %ld"), (int)sd,  system_get_free_heap_size());
#endif        
        //String folder;
        if (!DoAuth())
            return;
#endif
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
        // Async: TRUE chunked stream. The page is generated on demand inside the
        // filler, so only one fragment (a row / the head) is buffered at a time —
        // peak memory is independent of file count. (Buffering the whole page in a
        // String/AsyncResponseStream needs one large contiguous block that OOM-panics
        // on a fragmented heap once the listing grows.) State (sorted list + render
        // position) lives in a shared_ptr captured by the filler; it is freed when the
        // stream finishes OR the client aborts — same pattern as SendFileResponse.
        auto st = std::make_shared<LsState>();
        st->sd = sd;
        if (sd)
            ListSdFiles(st->files);
        else
            ListSpiffsFiles(st->files);
        qsort(st->files.GetData(), st->files.Length(), sizeof(DirEntry), DirEntrySort);
        st->stats = GetFsStats(sd);
        Logger.Log_P(ILogger::LvlDebug, PSTR("LS: streaming %d files"), st->files.Length());

        FsBrowser *self = this;
        request->send(request->beginChunkedResponse("text/html; charset=utf-8",
            [self, st](uint8_t *buffer, size_t maxLen, size_t index) -> size_t
            {
                (void)index;
                size_t written = 0;
                while (written < maxLen)
                {
                    if (st->pos >= st->pending.length()) // current fragment drained → make the next
                    {
                        st->pending = String();
                        st->pos = 0;
                        StringStream ss(st->pending);
                        if (st->phase == 0) { self->renderLsHead(ss); st->phase = 1; }
                        else if (st->phase == 1)
                        {
                            if (st->row < st->files.Length()) { self->renderLsRow(ss, st->files[st->row], st->sd); st->row++; }
                            else st->phase = 2;
                        }
                        else if (st->phase == 2) { self->renderLsFoot(ss, st->stats); st->phase = 3; }
                        else break; // phase 3: whole page emitted
                        LIONWIFI_WDT_FEED();
                        if (st->pending.length() == 0) continue;
                    }
                    size_t avail = st->pending.length() - st->pos;
                    size_t n = avail < (maxLen - written) ? avail : (maxLen - written);
                    memcpy(buffer + written, st->pending.c_str() + st->pos, n);
                    written += n;
                    st->pos += n;
                }
                return written; // 0 → done, ends the stream
            }));
#else
        Array<DirEntry> files;
        if (sd)
            ListSdFiles(files); // SD listing is flat (root only)
        else
            ListSpiffsFiles(files);
        qsort(files.GetData(), files.Length(), sizeof(DirEntry), DirEntrySort);

        // Sync chunked-response start: CONTENT_LENGTH_UNKNOWN → "Transfer-Encoding:
        // chunked"; send() with an empty String writes only headers. ServerStream then
        // streams the chunks; terminated at the end. (send(), NOT send_P("").)
        _server.setContentLength(CONTENT_LENGTH_UNKNOWN);
        _server.send(200, __text_html__F, "");
        ServerStream out(_server);
        renderLsHead(out);
        for (int i = 0; i < files.Length(); i++)
            renderLsRow(out, files[i], sd);
        renderLsFoot(out, GetFsStats(sd));
        out.flush(); // emit the final partial chunk
#ifdef ESP32
        _server.sendContent(""); // ESP32 WebServer: terminate the chunked response
        Logger.Log_P(ILogger::LvlDebug, PSTR("Fully sent LS content, free mem = %ld"), esp_get_free_heap_size());
#else
        _server.chunkedResponseFinalize(); // ESP8266: terminate the chunked response
        Logger.Log_P(ILogger::LvlDebug, PSTR("Fully sent LS content, free mem = %ld"), system_get_free_heap_size());
#endif
#endif
    }

#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    void CloseUploadFiles()
    {
#if defined(USE_SD_CARD) && defined(SDFAT)
        if (_fsSdUploadFile)
            _fsSdUploadFile.close();
#endif
        if (_fsUploadFile)
            _fsUploadFile.close();
    }

    // The owner's client went away mid-upload: close the file and free the slot. After a
    // completed upload the slot is already free (FinishUploadAsync), so this is a no-op.
    void DropUpload(AsyncWebServerRequest *request)
    {
        if (request != _uploadOwner)
            return;
        CloseUploadFiles();
        _uploadOwner = nullptr;
        Logger.Log_P(ILogger::LvlWarning, PSTR("Upload aborted: client disconnected"));
    }

    // The route's onRequest: runs after the whole body, answers by THIS request's outcome.
    void FinishUploadAsync(AsyncWebServerRequest *request, bool sd)
    {
        if (request != _uploadOwner) // refused (or a POST without a file part)
        {
            request->send(409, __text_plain__F, F("409: upload refused: another upload is in progress"));
            return;
        }
        _uploadOwner = nullptr; // free for the next upload
        if (_uploadOk)
            request->redirect(sd ? F("/sd/ls") : F("/spiffs/ls"));
        else
            request->send(500, __text_plain__F, F("500: upload failed"));
    }

    void HandleFileUpload(bool sd, AsyncWebServerRequest *request, const String &filename, size_t index, uint8_t *data, size_t len, bool final)
    {
        if (!index && request != _uploadOwner) // first chunk: claim the slot
        {
            if (_uploadOwner)
            {
                uint32_t silent = millis() - _uploadLastMs;
                if (silent < UPLOAD_STALE_MS)
                {
                    Logger.Log_P(ILogger::LvlWarning, PSTR("Upload %s refused: another upload in progress"), filename.c_str());
                    return;
                }
                Logger.Log_P(ILogger::LvlWarning, PSTR("Upload %s takes over: previous one silent for %lu ms"),
                             filename.c_str(), (unsigned long)silent);
                CloseUploadFiles();
            }
            _uploadOwner = request;
            request->onDisconnect([this, request]() { DropUpload(request); });
        }
        if (request != _uploadOwner) // the rest of a refused upload
            return;
        _uploadLastMs = millis();
        if (!index) // first chunk: open the destination file
        {
            _uploadOk = false;
#ifdef USE_SD_CARD
            if (sd)
            {
                Logger.Log_P(ILogger::LvlInfo, PSTR("Upload start (SD): %s"), filename.c_str());
#ifdef SDFAT
                if (request->hasParam("folder"))
                    _fsSdUploadFile = SD.open(request->getParam("folder")->value() + filename, SD_FILE_WRITE);
                else
                    _fsSdUploadFile = SD.open(String(F("/")) + filename, SD_FILE_WRITE);
#else
                if (filename.startsWith("/"))
                    _fsUploadFile = SD.open(filename, SD_FILE_WRITE);
                else
                    _fsUploadFile = SD.open(String(F("/")) + filename, SD_FILE_WRITE);
#endif
            }
            else
#endif
            {
                Logger.Log_P(ILogger::LvlInfo, PSTR("Upload start: %s"), filename.c_str());
                if (filename.startsWith("/"))
                    _fsUploadFile = LIONWIFI_FS.open(filename, "w");
                else
                    _fsUploadFile = LIONWIFI_FS.open(String(F("/")) + filename, "w"); // create if it doesn't exist
            }
        }
#if defined(USE_SD_CARD) && defined(SDFAT)
        if (sd)
        {
            if (_fsSdUploadFile)
                _fsSdUploadFile.write(data, len); // Write the received bytes to the file
        }
        else
#endif
            if (_fsUploadFile)
            {
                size_t w = _fsUploadFile.write(data, len); // Write the received bytes to the file
                if (w != len) // FS full / write error — abort; reported as failure at final
                {
                    Logger.Log_P(ILogger::LvlError, PSTR("Upload: short write %u/%u, aborting"), (unsigned)w, (unsigned)len);
                    _fsUploadFile.close();
                }
            }
        if (final) // last chunk: close + record outcome. The HTTP response is sent
        {          // by the route's onRequest handler (an onUpload callback must not).
            size_t total = index + len;
#if defined(USE_SD_CARD) && defined(SDFAT)
            if (sd)
            {
                _uploadOk = (bool)_fsSdUploadFile;
                if (_fsSdUploadFile)
                    _fsSdUploadFile.close();
            }
            else
#endif
            {
                _uploadOk = (bool)_fsUploadFile;
                if (_fsUploadFile)
                    _fsUploadFile.close();
            }
            Logger.Log_P(_uploadOk ? ILogger::LvlInfo : ILogger::LvlError,
                         PSTR("Upload end: %s, %u bytes (%s)"), filename.c_str(), (unsigned)total, _uploadOk ? PSTR("OK") : PSTR("FAILED"));
        }
    }
#else // sync web server (ESP8266, or ESP32 + NO_ASYNC_WEB_SERVER)
    // Receives the file. MUST NOT send anything: see the comment on _uploadOk. The route's
    // onRequest handler does the answering (and the user-facing auth challenge).
    void HandleFileUpload(bool sd)
    {
        HTTPUpload &upload = _server.upload();
        if (upload.status == UPLOAD_FILE_START)
        {
            _uploadOk = false;
            // Credentials are checked without answering: an unauthenticated client must not
            // get a file written, but the 401 has to wait for onRequest.
            if (!IsAuthenticated())
            {
                Logger.Log_P(ILogger::LvlWarning, PSTR("Upload refused: not authenticated"));
                return;
            }
            String filename = upload.filename;
            if (!filename.startsWith("/")) // both SD (ESP32 VFS) and the internal FS need a leading '/'
                filename = "/" + filename;
            Logger.Log_P(ILogger::LvlInfo, PSTR("Upload start: %s"), filename.c_str());
#ifdef USE_SD_CARD
            if (sd)
                _fsUploadFile = SD.open(filename, SD_FILE_WRITE);
            else
#endif
                _fsUploadFile = LIONWIFI_FS.open(filename, "w"); // create if it doesn't exist
        }
        else if (upload.status == UPLOAD_FILE_WRITE)
        {
            if (_fsUploadFile)
            {
                size_t w = _fsUploadFile.write(upload.buf, upload.currentSize); // Write the received bytes to the file
                if (w != upload.currentSize) // FS full / write error — abort so UPLOAD_FILE_END reports failure
                {
                    Logger.Log_P(ILogger::LvlError, PSTR("handleFileUpload: short write %u/%u, aborting"), (unsigned)w, (unsigned)upload.currentSize);
                    _fsUploadFile.close();
                }
            }
        }
        else if (upload.status == UPLOAD_FILE_END)
        {
            _uploadOk = (bool)_fsUploadFile; // no open file = refused earlier (no auth, no space)
            if (_fsUploadFile)
                _fsUploadFile.close();
            Logger.Log_P(_uploadOk ? ILogger::LvlInfo : ILogger::LvlError,
                         PSTR("Upload end: %u bytes (%S)"), (unsigned)upload.totalSize,
                         _uploadOk ? F("OK") : F("FAILED"));
        }
        else if (upload.status == UPLOAD_FILE_ABORTED)
        {
            if (_fsUploadFile)
                _fsUploadFile.close();
            _uploadOk = false;
            Logger.Log_P(ILogger::LvlWarning, PSTR("Upload aborted"));
        }
    }

    // Answers an upload. Separate from the callback above because it runs from onRequest,
    // i.e. after the whole request body has been consumed — only there is it safe to send.
    void FinishUpload(bool sd)
    {
        if (!DoAuth()) // sending the 401 is fine here
            return;
        if (_uploadOk)
        {
#ifdef USE_SD_CARD
            _server.sendHeader(F("Location"), sd ? F("/sd/ls") : F("/spiffs/ls"));
#else
            _server.sendHeader(F("Location"), F("/spiffs/ls"));
#endif
            _server.send(303);
        }
        else
            _server.send(500, __text_plain__F, F("500: upload failed"));
    }
#endif

#ifdef LIONWIFI_COMMON_CSS
    // Printed once per boot, not per request: a browser asks for the sheet on every
    // page load, so a missing file would otherwise fill the log by itself.
    bool _commonCssMissingLogged = false;

    void LogCommonCssMissing()
    {
        if (_commonCssMissingLogged)
            return;
        _commonCssMissingLogged = true;
        Logger.Log_P(ILogger::LvlWarning,
                     PSTR("common css %s is NOT on the filesystem - serving the emergency minimum. Upload it: curl -F \"name=@common-styles.css\" <node>/spiffs/ls"),
                     LIONWIFI_COMMON_CSS_PATH);
    }

#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    void HandleCommonCss(AsyncWebServerRequest *request)
    {
        // exists() first: the async static path checks the file inside canHandle(),
        // and we need the same answer to decide between file and fallback.
        if (!LIONWIFI_FS.exists(LIONWIFI_COMMON_CSS_PATH))
        {
            LogCommonCssMissing();
            request->send(200, F("text/css"), F(LIONWIFI_COMMON_CSS_FALLBACK));
            return;
        }
        AsyncWebServerResponse *response = request->beginResponse(LIONWIFI_FS, LIONWIFI_COMMON_CSS_PATH, "text/css", false);
        response->addHeader(F("Cache-Control"), F("max-age=" LIONWIFI_COMMON_CSS_MAXAGE));
        request->send(response);
    }
#else
    void HandleCommonCss()
    {
        if (!Logger.TryLockFsSemaphore()) // no-op (true) on ESP8266; real lock on ESP32+WebServer
        {
            _server.send(429, __text_plain__F, F("Server Busy"));
            return;
        }
        File dataFile = LIONWIFI_FS.open(LIONWIFI_COMMON_CSS_PATH, "r");
        if (!dataFile)
        {
            Logger.UnlockFsSemaphore();
            LogCommonCssMissing();
            // 200, not 404: the page must stay readable, and the log already said why.
            _server.send(200, F("text/css"), F(LIONWIFI_COMMON_CSS_FALLBACK));
            return;
        }
        _server.sendHeader(F("Cache-Control"), F("max-age=" LIONWIFI_COMMON_CSS_MAXAGE));
        _server.streamFile(dataFile, F("text/css"));
        dataFile.close();
        Logger.UnlockFsSemaphore();
    }
#endif
#endif

    void AddRoutes()
    {
#ifdef USE_SD_CARD
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
        _server.on("/", [this](AsyncWebServerRequest *request) { HandleFileRead("/index.html", request); });
        _server.on("/sd/ls", HTTP_GET,
                   [this](AsyncWebServerRequest *request) { HandleLs(request, true); });
        _server.on(
            "/sd/ls", HTTP_POST,
            // onRequest runs after the upload: turn the recorded outcome into a response.
            [this](AsyncWebServerRequest *request) { FinishUploadAsync(request, true); },
            [this](AsyncWebServerRequest *request, const String &filename, size_t index, uint8_t *data, size_t len, bool final) { HandleFileUpload(true, request, filename, index, data, len, final); } // Receive and save the file
        );
#else
        _server.on("/", [this]() { HandleFileRead("/index.html"); });
        _server.on("/sd/ls", HTTP_GET,
                   [this]() { HandleLs(true); });
        _server.on(
            "/sd/ls", HTTP_POST,                  // if the client posts to the upload page
            [this]() { FinishUpload(true); },     // runs last: auth challenge + redirect/500
            [this]() { HandleFileUpload(true); }  // receives the file, answers nothing
        );
#endif
#endif
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
#ifndef USE_SD_CARD
        // SPIFFS/LittleFS-only build: serve the no-SD landing page at root.
        // (With USE_SD_CARD the root is registered above → /index.html.) Without
        // this, the ESP32-async build leaves "/" unhandled → onNotFound →
        // HandleFileRead("/") appends index.html → 404. Mirrors the sync branch.
        _server.on("/", [this](AsyncWebServerRequest *request) { HandleFileRead("/index_nosd.html", request); });
#endif
        _server.on("/spiffs/ls", HTTP_GET,
                   [this](AsyncWebServerRequest *request) { HandleLs(request, false); });
#ifndef NO_AUTH
        // Without auth there is nothing to log out of: the route would only answer an
        // empty 401, so it is not registered at all.
        _server.on("/logout", [this](AsyncWebServerRequest *request) {
            request->send(401, __text_plain__F, F("You are logged out"));
        });
#endif
        _server.on(
            "/spiffs/ls", HTTP_POST,
            // onRequest runs after the upload: turn the recorded outcome into a response.
            [this](AsyncWebServerRequest *request) { FinishUploadAsync(request, false); },
            [this](AsyncWebServerRequest *request, const String &filename, size_t index, uint8_t *data, size_t len, bool final) { HandleFileUpload(false, request, filename, index, data, len, final); } // Receive and save the file
        );
        _server.serveStatic("/favicon.ico", LIONWIFI_FS, "/favicon.ico");
#ifdef LIONWIFI_COMMON_CSS
        // Own route, not serveStatic(): it has to answer with the emergency minimum
        // when the file is absent, and serveStatic can only miss (here the miss would
        // fall through to the next handler, on the sync server into onNotFound).
        // No auth: a stylesheet is not a secret, and a 401 on it would leave every
        // page unstyled until the browser got around to asking with credentials.
        _server.on(LIONWIFI_COMMON_CSS_PATH, HTTP_GET,
                   [this](AsyncWebServerRequest *request) { HandleCommonCss(request); });
#endif
        _server.onNotFound([this](AsyncWebServerRequest *request) {
            if (!HandleFileRead(request->url(), request))
                request->send(404, __text_plain__F, F("404: Not Found")); // otherwise, respond with a 404 (Not Found) error
        });
#else // sync web server (ESP8266, or ESP32 + NO_ASYNC_WEB_SERVER)
        _server.on(__slash_favicon_ico__F, [this]() { HandleFileRead(__slash_favicon_ico__F, false); });
#ifdef LIONWIFI_COMMON_CSS
        // See the note in the async branch: own route, no auth, falls back to the
        // emergency minimum instead of 404.
        _server.on(F(LIONWIFI_COMMON_CSS_PATH), HTTP_GET, [this]() { HandleCommonCss(); });
#endif
        _server.on(F("/spiffs/ls"), HTTP_GET,
                   [this]() { HandleLs(false); });
#ifndef NO_AUTH // see the async branch
        _server.on(F("/logout"), [this]() {
            _server.send(401, __text_plain__F, F("You are logged out"));
        });
#endif
        _server.on(
            F("/spiffs/ls"), HTTP_POST,               // if the client posts to the upload page
            [this]() { FinishUpload(false); },     // runs last: auth challenge + redirect/500
            [this]() { HandleFileUpload(false); }  // receives the file, answers nothing
        );
        _server.onNotFound([this]() {
            // uri() is percent-encoded on the sync server — decode it so names
            // with spaces / UTF-8 match the real file (the async path decodes itself).
            HandleFileRead(_server.urlDecode(_server.uri()));
        });
        _server.on("/", [this]() { HandleFileRead(F("/index_nosd.html")); });
#endif
#if defined(ESP32) && !defined(NO_ASYNC_WEB_SERVER)
    // NOTE: no "/format" route on the ESP32 async path — formatting the FS
    // synchronously inside an async callback trips the task watchdog. Format
    // out-of-band (e.g. over serial / OTA) on ESP32 async builds.
#else
        _server.on(F("/format"), HTTP_GET, [this]() {
            if (!DoAuth()) return;
        Logger.Log_P(ILogger::LvlInfo, PSTR("Formatting file system"));
            LIONWIFI_FS.format();
            _server.send(200, __text_plain__F, F(LIONWIFI_FS_NAME " formatted"));
        Logger.Log_P(ILogger::LvlInfo, PSTR("Format complete"));
    });
#endif

    }
};
