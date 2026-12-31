// ShatteredShieldLauncher - GUI auto-update launcher (patch-only) for Shattered Shield.
//
// A small Win32 window: banner, status line, news panel, Discord / Website
// links, download progress, and a Play button. Dark theme with the game
// logo/loadscreen banner embedded as a resource (single-file exe). No extra
// dependencies beyond plain Win32 + WinHTTP + GDI+ + the vendored minizip.
//
// Behaviour:
//   1. On open, a WORKER THREAD reads the local version from version.txt in
//      the game dir (the dir containing this launcher exe), fetches the
//      latest version from
//      https://raw.githubusercontent.com/Bigfootzz/Shattered-Shield/lua-ui-framework/version.txt
//      and the news from .../news.txt (plain text). 15 second timeouts.
//      Play stays disabled while checking.
//   2. If local == remote, status says up to date and Play is enabled.
//   3. If remote is newer, patches are CHAINED: every intermediate
//      patch from local+1 up to remote is downloaded from
//      https://github.com/Bigfootzz/Shattered-Shield/releases/download/v<ver>/shattered-shield-v<ver>-patch.zip
//      and applied in order, verifying version.txt after each. A
//      patch is a single-step diff, so applying only the latest (the
//      old behaviour) silently skipped every asset/data change in
//      between while version.txt claimed current (Dec 15: old
//      Blasque model on a "latest" install).
//   3b. Cumulative catch-up fallback: if any chain step is missing
//      or fails, or the install is stamped current but sentinel
//      files are stale/missing (already-damaged installs), the full
//      latest zip is downloaded and extracted over the game dir
//      (ShatteredShield/ wrapper stripped, running launcher and
//      rpg.db skipped), then version.txt is verified.
//   4. Any failure (no network, bad version, download or install failure)
//      leaves Play enabled so the game can still launch as-is. The launcher
//      never blocks Play on a failed update.
//   5. Play launches shatteredshield.exe in the game dir and closes the
//      launcher. Discord / Website open their URLs in the default browser.
//
// Safety:
//   - The version string is validated against ^[0-9]+\.[0-9]+\.[0-9]+(-test)?$
//     before it is ever used to build a URL. Anything else -> Play as-is.
//   - The launcher never deletes the game exe, itself, or any file it did
//     not just overwrite via the patch. Zip entries containing ".." or an
//     absolute path are skipped.
//   - No secrets, tokens, or credentials. Public URLs only, no GitHub API.
//
// Test overrides (environment variables, default = the real URLs above):
//   SS_UPDATE_HOST  (default raw.githubusercontent.com)
//   SS_UPDATE_PORT  (default 443)
//   SS_UPDATE_PATH  (default /Bigfootzz/Shattered-Shield/lua-ui-framework/version.txt)
//   SS_UPDATE_HTTPS (default 1; set 0 for a local plain-HTTP test server)
//   SS_NEWS_HOST    (default raw.githubusercontent.com)
//   SS_NEWS_PORT    (default 443)
//   SS_NEWS_PATH    (default /Bigfootzz/Shattered-Shield/lua-ui-framework/news.txt)
//   SS_NEWS_HTTPS   (default 1; set 0 for a local plain-HTTP test server)
//   SS_PATCH_HOST   (default github.com)
//   SS_PATCH_PORT   (default 443)
//   SS_PATCH_HTTPS  (default 1; set 0 for a local plain-HTTP test server)
//   SS_PATCH_PATH_PREFIX (default /Bigfootzz/Shattered-Shield/releases/download/)
//   SS_AUTOPLAY     (default unset; set 1 to auto-click Play once it is
//                    enabled, for headless testing only)
//   SS_LAUNCHER_LOG (default unset; set 1 to write launcher.log in the
//                    game dir with the update flow events, for headless
//                    testing only)
// These exist only so the updater can be tested headlessly against a local
// server; they change nothing about the default (real) behaviour.
//
// Build (llvm-mingw, from src/launcher):
//   <llvm-mingw>/bin/x86_64-w64-mingw32-windres -i launcher.rc -o launcher.res -O coff
//   <llvm-mingw>/bin/x86_64-w64-mingw32-clang++ -O2 -std=c++17 -mwindows \
//     -static-libgcc -static-libstdc++ \
//     -Isrc/launcher/minizip -I<zlib-include> \
//     src/launcher/launcher.cpp src/launcher/launcher.res \
//     src/launcher/minizip/unzip.c src/launcher/minizip/ioapi.c \
//     <zlib>/libzlibstatic.a \
//     -lwinhttp -lcomctl32 -lshell32 -lgdiplus -ldwmapi -lole32 \
//     -o ShatteredShieldLauncher.exe
// Replace <zlib-include>/<zlib> with the zlib 1.3.1 prefix dir (headers in
// include/, libzlibstatic.a in lib/). -mwindows makes it a GUI-subsystem
// exe (no console window). -static-libgcc/-static-libstdc++ keep the C++
// runtime inside the exe so no libc++.dll / libunwind.dll is needed next
// to it. The banner PNG and window icon are embedded via launcher.rc, so
// the exe is still a single file.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <winhttp.h>
#include <commctrl.h>
#include <shellapi.h>
#include <objidl.h> // PROPID for gdiplus.h (excluded by WIN32_LEAN_AND_MEAN)
#include <gdiplus.h>
#include <dwmapi.h>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <string>

#include "minizip/unzip.h"
#include "resource.h"

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

using namespace Gdiplus;

// ---------------------------------------------------------------------------
// constants
// ---------------------------------------------------------------------------

// DISCORD_URL: permanent invite link (Ed supplied 2026-12-10; replaces the
// 30-day expiring invite). The URL is used in exactly one place
// (IDC_DISCORD handler).
#define DISCORD_URL "https://discord.gg/dFfgCAggRS"
#define WEBSITE_URL "https://bigfootzz.github.io/Shattered-Shield"

// Dark theme colours (gold/steel to match the logo).
#define COL_BG       RGB(16,16,20)    // window background
#define COL_PANEL    RGB(28,28,34)    // news panel background
#define COL_TEXT     RGB(224,224,218) // main text
#define COL_MUTED    RGB(158,158,150) // secondary text
#define COL_GOLD     RGB(212,170,70)  // gold accent (logo gold)
#define COL_PLAY     RGB(179,71,0)    // Play button fill (game orange 0xB34700)
#define COL_PLAY_DK  RGB(148,58,0)    // Play button pressed
#define COL_PLAY_BD  RGB(232,122,32)  // Play button border
#define COL_STEEL    RGB(52,56,66)    // Discord/Website button fill
#define COL_STEEL_DK RGB(40,43,52)    // steel button pressed
#define COL_STEEL_BD RGB(112,118,132) // steel button border
#define COL_DIS      RGB(44,44,50)    // disabled button fill
#define COL_DIS_TX   RGB(120,120,116) // disabled button text
#define COL_THUMB    RGB(104,104,116) // news scrollbar thumb (track is COL_PANEL)

// Layout (client area 660 x 586).
#define WIN_W       660
#define WIN_H       586
#define BANNER_H    330
#define MARGIN      16
#define STATUS_Y    340
#define NEWS_LBL_Y  366
#define NEWS_Y      386
#define NEWS_H      118
#define PROG_Y      512
#define PROG_H      16
#define BTN_Y       540
#define BTN_H       34

#define IDC_STATUS  101
#define IDC_NEWS    102
#define IDC_PROGRESS 103
#define IDC_DISCORD 104
#define IDC_WEBSITE 105
#define IDC_PLAY    106
#define IDC_NEWSLBL 107

// Worker thread -> UI thread messages.
#define WM_APP_STATUS  (WM_APP + 1) // lParam = new std::string* (UI frees)
#define WM_APP_NEWS    (WM_APP + 2) // lParam = new std::string* (UI frees)
#define WM_APP_PROGRESS (WM_APP + 3) // wParam = downloaded bytes, lParam = total (0 = unknown)
#define WM_APP_SHOW_PROGRESS (WM_APP + 4) // wParam = 1 show, 0 hide
#define WM_APP_ENABLE_PLAY (WM_APP + 5) // Play is ready; auto-clicks if SS_AUTOPLAY=1

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

static std::string trim(const std::string &s)
{
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        a++;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        b--;
    return s.substr(a, b - a);
}

static std::string envOr(const char *name, const char *def)
{
    char buf[1024];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf))
        return std::string(def);
    return std::string(buf);
}

static bool envSet1(const char *name)
{
    return envOr(name, "0") == "1";
}

static std::string exeDir()
{
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof(path));
    if (n == 0 || n >= sizeof(path))
        return ".";
    std::string s(path);
    size_t slash = s.find_last_of("\\/");
    if (slash == std::string::npos)
        return ".";
    return s.substr(0, slash);
}

static bool readFirstLine(const std::string &path, std::string &out)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    char buf[256];
    if (!fgets(buf, sizeof(buf), f))
    {
        fclose(f);
        return false;
    }
    fclose(f);
    out = trim(std::string(buf));
    return true;
}

// Version must look like 0.1.173 or 0.1.173-test. Nothing else is ever put
// into a URL.
static bool validVersion(const std::string &v)
{
    size_t i = 0;
    for (int part = 0; part < 3; part++)
    {
        size_t start = i;
        while (i < v.size() && v[i] >= '0' && v[i] <= '9')
            i++;
        if (i == start)
            return false; // empty numeric part
        if (part < 2)
        {
            if (i >= v.size() || v[i] != '.')
                return false;
            i++; // skip '.'
        }
    }
    if (i == v.size())
        return true;
    if (v.substr(i) == "-test")
        return true;
    return false;
}


// Parse "0.1.198" / "0.1.198-test" into numeric parts for ordering.
// Returns false for anything validVersion() would reject.
static bool parseVersion(const std::string &v, int parts[3], bool &test)
{
    test = false;
    if (!validVersion(v))
        return false;
    std::string core = v;
    if (core.size() > 5 && core.substr(core.size() - 5) == "-test")
    {
        test = true;
        core = core.substr(0, core.size() - 5);
    }
    size_t a = core.find('.');
    size_t b = core.find('.', a + 1);
    if (a == std::string::npos || b == std::string::npos)
        return false;
    parts[0] = atoi(core.substr(0, a).c_str());
    parts[1] = atoi(core.substr(a + 1, b - a - 1).c_str());
    parts[2] = atoi(core.substr(b + 1).c_str());
    return true;
}

static std::string formatVersion(int major, int minor, int patch, bool test)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%d.%d.%d%s", major, minor, patch, test ? "-test" : "");
    return std::string(buf);
}

static bool fileExists(const std::string &path)
{
    DWORD attr = GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool fileContains(const std::string &path, const std::string &needle)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    std::string body;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        body.append(buf, n);
    fclose(f);
    return body.find(needle) != std::string::npos;
}

// Sentinel check for installs stamped current by the old latest-only
// launcher while intermediate data never arrived. Keep this list to
// files whose absence/staleness is a known skipped-patch symptom.
static bool installLooksStale(const std::string &gameDir, std::string &why)
{
    if (!fileContains(gameDir + "\\data\\rpg\\npcs_rpg_01.cfg", "npcs/goblin_blasque"))
    {
        why = "Blasque NPC data";
        return true;
    }
    if (!fileExists(gameDir + "\\packages\\models\\npcs\\goblin_blasque\\char.iqm"))
    {
        why = "Blasque model";
        return true;
    }
    if (!fileExists(gameDir + "\\data\\lua\\ui\\tutorial_frame.lua"))
    {
        why = "tutorial";
        return true;
    }
    // Battleground maps (Dec 29, Ed): a stamped-current install kept
    // an old Riverbend while the world updated. The in-game BG map
    // auto-sync (protocol 289) heals this at join; this sentinel
    // heals it at launch via the full package too.
    if (!fileContains(gameDir + "\\packages\\base\\koth_riverbend_b1.cfg", "terrainwaterdeep"))
    {
        why = "Riverbend battleground map";
        return true;
    }
    if (!fileExists(gameDir + "\\packages\\base\\riverbend-polished-heightmap.png"))
    {
        why = "Riverbend terrain";
        return true;
    }
    // Mining/blacksmith assets (Dec 30, Ed .228 screenshot): an install
    // stamped current without the .227 patch contents had items.cfg
    // referencing bar/pickaxe icons and the pickaxe vwep that never
    // arrived. Any one missing means intermediate data was skipped.
    if (!fileExists(gameDir + "\\packages\\ui\\rpg\\icons\\icon_copper_bar.png") ||
        !fileExists(gameDir + "\\packages\\ui\\rpg\\icons\\icon_pickaxe.png") ||
        !fileExists(gameDir + "\\packages\\models\\playermodels\\vwep\\pickaxe\\iqm.cfg") ||
        !fileExists(gameDir + "\\packages\\models\\smithy\\hanging_sign\\iqm.cfg"))
    {
        why = "mining/blacksmith assets";
        return true;
    }
    // Glass UI skin (Dec 30, Ed .228): the glass menus shipped in .227
    // as replaced contents under the old window texture names, plus the
    // new window_glass/slot_glass textures and Lua frames referencing
    // slot_glass. A stamped-current install that skipped .227 kept the
    // old steel textures (every window steel, Social included) while
    // forced data/ brought the tightened glass layouts. The new-name
    // textures and the Lua reference only exist post-.227, so any one
    // absent means the glass tree never arrived.
    if (!fileExists(gameDir + "\\packages\\ui\\rpg\\windows\\window_glass.png") ||
        !fileExists(gameDir + "\\packages\\ui\\rpg\\slots\\slot_glass.png") ||
        !fileContains(gameDir + "\\data\\lua\\ui\\inventory_frame.lua", "slot_glass"))
    {
        why = "glass UI skin";
        return true;
    }
    return false;
}

// Edit controls want CRLF line endings; the news file uses LF.
static std::string toCRLF(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 16);
    for (size_t i = 0; i < s.size(); i++)
    {
        if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r'))
            out += "\r\n";
        else
            out += s[i];
    }
    return out;
}

// ---------------------------------------------------------------------------
// logging (only when SS_LAUNCHER_LOG=1, for headless testing)
// ---------------------------------------------------------------------------

static bool g_logEnabled = false;
static std::string g_logPath;

static void logLine(const char *fmt, ...)
{
    if (!g_logEnabled)
        return;
    FILE *f = fopen(g_logPath.c_str(), "ab");
    if (!f)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, f);
    fputc('\n', f);
    fclose(f);
}

// ---------------------------------------------------------------------------
// WinHTTP GET -> body string (version/news) or file (patch)
// ---------------------------------------------------------------------------

struct HttpResult
{
    DWORD status = 0; // HTTP status code, 0 = transport failure
    std::string body; // for small text responses
};

typedef void (*ProgressFn)(void *ctx, DWORD downloaded, DWORD total);

// Convert a narrow (UTF-8/ASCII) string to wide for the WinHTTP API,
// which is Unicode-only.
static std::wstring widen(const std::string &s)
{
    if (s.empty())
        return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    if (n <= 0)
        return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static bool httpGet(const std::string &host, int port, bool https,
                    const std::string &path, const std::string &outFile,
                    HttpResult &res, ProgressFn progress = NULL, void *progressCtx = NULL)
{
    res.status = 0;
    res.body.clear();

    std::wstring wAgent = widen("ShatteredShieldLauncher/1.0");
    std::wstring wHost = widen(host);
    std::wstring wPath = widen(path);

    HINTERNET hSession = WinHttpOpen(wAgent.c_str(),
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession)
        return false;

    // 15 second timeouts (resolve/connect/send/receive).
    WinHttpSetTimeouts(hSession, 15000, 15000, 15000, 15000);

    HINTERNET hConnect = WinHttpConnect(hSession, wHost.c_str(), (INTERNET_PORT)port, 0);
    if (!hConnect)
    {
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD flags = https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", wPath.c_str(), NULL,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            flags);
    if (!hRequest)
    {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    // Follow redirects (GitHub release downloads redirect to a CDN).
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy,
                     sizeof(redirectPolicy));

    BOOL ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (!ok)
    {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    ok = WinHttpReceiveResponse(hRequest, NULL);
    if (!ok)
    {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD status = 0;
    DWORD statusLen = sizeof(status);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen,
                        WINHTTP_NO_HEADER_INDEX);
    res.status = status;

    FILE *out = NULL;
    if (!outFile.empty())
    {
        out = fopen(outFile.c_str(), "wb");
        if (!out)
        {
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }
    }

    // Content-Length, for progress (0 if unknown).
    DWORD contentLen = 0;
    DWORD lenLen = sizeof(contentLen);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &contentLen, &lenLen,
                        WINHTTP_NO_HEADER_INDEX);

    DWORD total = 0;
    char buf[8192];
    for (;;)
    {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail))
            break;
        if (avail == 0)
            break;
        DWORD toRead = avail < sizeof(buf) ? avail : sizeof(buf);
        DWORD read = 0;
        if (!WinHttpReadData(hRequest, buf, toRead, &read) || read == 0)
            break;
        total += read;
        if (out)
            fwrite(buf, 1, read, out);
        else
            res.body.append(buf, read);
        if (progress)
            progress(progressCtx, total, contentLen);
    }

    if (out)
        fclose(out);

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
}

// ---------------------------------------------------------------------------
// minizip extraction
// ---------------------------------------------------------------------------

static bool makeDirsFor(const std::string &filePath)
{
    // Create every directory component of filePath except the file itself.
    size_t pos = 0;
    for (;;)
    {
        size_t slash = filePath.find_first_of("\\/", pos);
        if (slash == std::string::npos)
            return true;
        std::string dir = filePath.substr(0, slash);
        if (!dir.empty() && dir != "." && dir != "..")
            CreateDirectoryA(dir.c_str(), NULL); // fails if exists: fine
        pos = slash + 1;
    }
}

static bool extractZip(const std::string &zipPath, const std::string &destDir,
                       int *extractedOut, int *skippedOut,
                       bool stripWrapper = false, bool skipProtected = false)
{
    unzFile zf = unzOpen(zipPath.c_str());
    if (!zf)
        return false;

    int rc = unzGoToFirstFile(zf);
    int extracted = 0;
    int skipped = 0;
    while (rc == UNZ_OK)
    {
        char name[1024];
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zf, &info, name, sizeof(name), NULL, 0, NULL, 0) != UNZ_OK)
        {
            unzClose(zf);
            return false;
        }
        std::string entry(name);

        // Security: never let a zip entry escape the game dir.
        bool bad = false;
        if (entry.empty() || entry[0] == '/' || entry[0] == '\\' ||
            (entry.size() > 1 && entry[1] == ':'))
            bad = true;
        if (entry.find("..") != std::string::npos)
            bad = true;
        if (bad)
        {
            skipped++;
            rc = unzGoToNextFile(zf);
            continue;
        }

        // Full-zip catch-up: entries live under ShatteredShield/;
        // strip that wrapper so files land in the game dir itself.
        if (stripWrapper)
        {
            const std::string wrap = "ShatteredShield/";
            if (entry.compare(0, wrap.size(), wrap) == 0)
                entry = entry.substr(wrap.size());
            if (entry.empty())
            {
                rc = unzGoToNextFile(zf);
                continue;
            }
        }
        // Never overwrite the running launcher or the player DB.
        if (skipProtected &&
            (entry == "ShatteredShieldLauncher.exe" || entry == "rpg.db" ||
             entry == "patch-download.zip" || entry == "catchup-download.zip"))
        {
            skipped++;
            rc = unzGoToNextFile(zf);
            continue;
        }

        // Directories end in '/'.
        bool isDir = !entry.empty() && (entry.back() == '/' || entry.back() == '\\');
        std::string outPath = destDir + "\\" + entry;
        // Normalise '/' to '\' for Windows APIs.
        for (char &c : outPath)
            if (c == '/')
                c = '\\';

        if (isDir)
        {
            CreateDirectoryA(outPath.c_str(), NULL);
            extracted++;
            rc = unzGoToNextFile(zf);
            continue;
        }

        if (!makeDirsFor(outPath))
        {
            unzClose(zf);
            return false;
        }

        if (unzOpenCurrentFile(zf) != UNZ_OK)
        {
            unzClose(zf);
            return false;
        }

        FILE *out = fopen(outPath.c_str(), "wb");
        if (!out)
        {
            unzCloseCurrentFile(zf);
            unzClose(zf);
            return false;
        }

        char buf[16384];
        int n;
        while ((n = unzReadCurrentFile(zf, buf, sizeof(buf))) > 0)
            fwrite(buf, 1, (size_t)n, out);
        fclose(out);
        unzCloseCurrentFile(zf);
        extracted++;

        rc = unzGoToNextFile(zf);
    }

    unzClose(zf);
    if (extractedOut)
        *extractedOut = extracted;
    if (skippedOut)
        *skippedOut = skipped;
    return true;
}

// ---------------------------------------------------------------------------
// launch the game
// ---------------------------------------------------------------------------

static bool launchGame(const std::string &gameDir)
{
    std::string exe = gameDir + "\\shatteredshield.exe";
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));

    if (!CreateProcessA(exe.c_str(), NULL, NULL, NULL, FALSE, 0, NULL,
                        gameDir.c_str(), &si, &pi))
        return false;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

// ---------------------------------------------------------------------------
// banner image (embedded PNG resource, loaded via GDI+)
// ---------------------------------------------------------------------------

static Bitmap *g_banner = NULL;

static bool loadBanner(HINSTANCE hInst)
{
    HRSRC hrsrc = FindResourceA(hInst, MAKEINTRESOURCEA(IDR_BANNER), RT_RCDATA);
    if (!hrsrc)
        return false;
    HGLOBAL hglob = LoadResource(hInst, hrsrc);
    if (!hglob)
        return false;
    DWORD size = SizeofResource(hInst, hrsrc);
    const void *data = LockResource(hglob);
    if (!data || !size)
        return false;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!hMem)
        return false;
    void *dst = GlobalLock(hMem);
    memcpy(dst, data, size);
    GlobalUnlock(hMem);
    IStream *stream = NULL;
    if (CreateStreamOnHGlobal(hMem, TRUE, &stream) != S_OK)
    {
        GlobalFree(hMem);
        return false;
    }
    g_banner = Bitmap::FromStream(stream);
    stream->Release();
    return g_banner && g_banner->GetLastStatus() == Ok;
}

// ---------------------------------------------------------------------------
// worker thread: version check, news fetch, patch download/install
// ---------------------------------------------------------------------------

struct WorkerCtx
{
    HWND hwnd;
    std::string gameDir;
};

static void postStatus(HWND hwnd, const std::string &text)
{
    std::string *s = new std::string(text);
    PostMessageA(hwnd, WM_APP_STATUS, 0, (LPARAM)s);
}

static void postNews(HWND hwnd, const std::string &text)
{
    std::string *s = new std::string(text);
    PostMessageA(hwnd, WM_APP_NEWS, 0, (LPARAM)s);
}

static void downloadProgress(void *ctx, DWORD downloaded, DWORD total)
{
    HWND hwnd = (HWND)ctx;
    PostMessageA(hwnd, WM_APP_PROGRESS, (WPARAM)downloaded, (LPARAM)total);
}

static void fetchNews(HWND hwnd)
{
    std::string host = envOr("SS_NEWS_HOST", "raw.githubusercontent.com");
    int port = atoi(envOr("SS_NEWS_PORT", "443").c_str());
    std::string path = envOr("SS_NEWS_PATH",
                             "/Bigfootzz/Shattered-Shield/lua-ui-framework/news.txt");
    bool https = envOr("SS_NEWS_HTTPS", "1") != "0";

    HttpResult res;
    bool fetched = httpGet(host, port, https, path, "", res);
    if (!fetched || res.status != 200 || trim(res.body).empty())
    {
        logLine("news: unavailable (fetched=%d status=%lu)", (int)fetched, (unsigned long)res.status);
        postNews(hwnd, "News unavailable right now.");
        return;
    }
    logLine("news: fetched %u bytes", (unsigned)res.body.size());
    postNews(hwnd, trim(res.body));
}

static DWORD WINAPI UpdateThread(LPVOID param)
{
    WorkerCtx *ctx = (WorkerCtx *)param;
    HWND hwnd = ctx->hwnd;
    std::string gameDir = ctx->gameDir;
    delete ctx;

    logLine("check start, gameDir=%s", gameDir.c_str());

    std::string localVersion;
    std::string localPath = gameDir + "\\version.txt";
    bool haveLocal = readFirstLine(localPath, localVersion);

    if (!haveLocal)
    {
        logLine("no local version.txt");
        postStatus(hwnd, "No local version found. Play will launch the game as-is.");
        fetchNews(hwnd);
        PostMessageA(hwnd, WM_APP_ENABLE_PLAY, 0, 0);
        return 0;
    }

    logLine("local version=%s", localVersion.c_str());
    postStatus(hwnd, "Checking for updates...");

    std::string host = envOr("SS_UPDATE_HOST", "raw.githubusercontent.com");
    int port = atoi(envOr("SS_UPDATE_PORT", "443").c_str());
    std::string path = envOr("SS_UPDATE_PATH",
                             "/Bigfootzz/Shattered-Shield/lua-ui-framework/version.txt");
    bool https = envOr("SS_UPDATE_HTTPS", "1") != "0";

    HttpResult res;
    bool fetched = httpGet(host, port, https, path, "", res);
    if (!fetched || res.status != 200)
    {
        logLine("version check failed (fetched=%d status=%lu)", (int)fetched, (unsigned long)res.status);
        postStatus(hwnd, "Could not check for updates. You can still play.");
        fetchNews(hwnd);
        PostMessageA(hwnd, WM_APP_ENABLE_PLAY, 0, 0);
        return 0;
    }

    std::string remoteVersion = trim(res.body);
    size_t nl = remoteVersion.find_first_of("\r\n");
    if (nl != std::string::npos)
        remoteVersion = trim(remoteVersion.substr(0, nl));
    logLine("remote version=%s", remoteVersion.c_str());

    // News is independent of the update result; always show it.
    fetchNews(hwnd);

    int localParts[3] = {0, 0, 0}, remoteParts[3] = {0, 0, 0};
    bool localTest = false, remoteTest = false;
    bool haveLocalParts = parseVersion(localVersion, localParts, localTest);
    bool haveRemoteParts = parseVersion(remoteVersion, remoteParts, remoteTest);

    if (remoteVersion.empty() || !haveRemoteParts)
    {
        logLine("remote version invalid: %s", remoteVersion.c_str());
        postStatus(hwnd, "Latest version looks invalid. You can still play.");
        PostMessageA(hwnd, WM_APP_ENABLE_PLAY, 0, 0);
        return 0;
    }

    std::string patchHost = envOr("SS_PATCH_HOST", "github.com");
    int patchPort = atoi(envOr("SS_PATCH_PORT", "443").c_str());
    bool patchHttps = envOr("SS_PATCH_HTTPS", "1") != "0";
    std::string prefix = envOr("SS_PATCH_PATH_PREFIX",
                               "/Bigfootzz/Shattered-Shield/releases/download/");

    // Download + extract one release asset. Patch assets extract
    // as-is; the full zip strips its ShatteredShield/ wrapper and
    // skips the running launcher / player DB.
    auto installAsset = [&](const std::string &version, bool fullZip) -> bool {
        std::string assetPath = prefix + "v" + version +
            "/shattered-shield-v" + version + (fullZip ? ".zip" : "-patch.zip");
        std::string tmpZip = gameDir + (fullZip ? "\\catchup-download.zip" : "\\patch-download.zip");
        logLine("downloading %s", assetPath.c_str());
        PostMessageA(hwnd, WM_APP_SHOW_PROGRESS, 1, 0);
        HttpResult dl;
        bool ok = httpGet(patchHost, patchPort, patchHttps, assetPath, tmpZip, dl,
                          downloadProgress, (void *)hwnd);
        PostMessageA(hwnd, WM_APP_SHOW_PROGRESS, 0, 0);
        if (!ok || dl.status != 200)
        {
            logLine("download failed %s (ok=%d status=%lu)", assetPath.c_str(),
                    (int)ok, (unsigned long)dl.status);
            DeleteFileA(tmpZip.c_str());
            return false;
        }
        postStatus(hwnd, fullZip ? "Installing catch-up package..." : "Installing patch...");
        int extracted = 0, skipped = 0;
        bool installed = extractZip(tmpZip, gameDir, &extracted, &skipped, fullZip, fullZip);
        DeleteFileA(tmpZip.c_str());
        logLine("extracted %s: ok=%d files=%d skipped=%d", assetPath.c_str(),
                (int)installed, extracted, skipped);
        if (!installed)
            return false;
        std::string afterVersion;
        return readFirstLine(localPath, afterVersion) && afterVersion == version;
    };

    auto finishWith = [&](const std::string &status) {
        postStatus(hwnd, status);
        PostMessageA(hwnd, WM_APP_ENABLE_PLAY, 0, 0);
    };

    bool sameVersion = haveLocalParts &&
        localParts[0] == remoteParts[0] && localParts[1] == remoteParts[1] &&
        localParts[2] == remoteParts[2];
    bool remoteNewer = !haveLocalParts ||
        remoteParts[0] > localParts[0] ||
        (remoteParts[0] == localParts[0] && remoteParts[1] > localParts[1]) ||
        (remoteParts[0] == localParts[0] && remoteParts[1] == localParts[1] &&
         remoteParts[2] > localParts[2]);

    if (!remoteNewer && !sameVersion)
    {
        // Remote older than local: never patch backwards.
        logLine("remote older than local, no downgrade");
        finishWith("Version " + localVersion + " - up to date.");
        return 0;
    }

    if (sameVersion)
    {
        std::string why;
        if (!installLooksStale(gameDir, why))
        {
            logLine("up to date");
            finishWith("Version " + localVersion + " - up to date.");
            return 0;
        }
        // Stamped current but missing intermediate data: cumulative
        // catch-up from the full package of the same version.
        logLine("stale install detected (%s), catch-up %s", why.c_str(), remoteVersion.c_str());
        postStatus(hwnd, "Repairing missing game files (" + why + "). Downloading catch-up package...");
        if (installAsset(remoteVersion, true))
            finishWith("Repaired to version " + remoteVersion + ".");
        else
            finishWith("Repair download failed. You can still play the current version.");
        return 0;
    }

    postStatus(hwnd, "Update available: " + localVersion + " -> " + remoteVersion + ". Downloading patches...");
    logLine("update available %s -> %s", localVersion.c_str(), remoteVersion.c_str());

    // Chain every intermediate patch when the version line is a
    // simple patch-number sequence. Any break falls back to the
    // cumulative full package, which heals skipped data outright.
    bool chained = false;
    if (haveLocalParts && localParts[0] == remoteParts[0] &&
        localParts[1] == remoteParts[1] && localTest == remoteTest &&
        remoteParts[2] > localParts[2] && remoteParts[2] - localParts[2] <= 100)
    {
        chained = true;
        for (int v = localParts[2] + 1; v <= remoteParts[2]; v++)
        {
            std::string step = formatVersion(remoteParts[0], remoteParts[1], v, remoteTest);
            postStatus(hwnd, "Updating " + localVersion + " -> " + remoteVersion +
                             " (patch " + step + ")...");
            if (!installAsset(step, false))
            {
                logLine("patch chain broke at %s, cumulative fallback", step.c_str());
                chained = false;
                break;
            }
            localVersion = step;
        }
    }

    if (chained)
    {
        logLine("updated to %s via patch chain", remoteVersion.c_str());
        finishWith("Updated to version " + remoteVersion + ".");
        return 0;
    }

    postStatus(hwnd, "Downloading catch-up package for " + remoteVersion + "...");
    if (installAsset(remoteVersion, true))
    {
        logLine("updated to %s via cumulative catch-up", remoteVersion.c_str());
        finishWith("Updated to version " + remoteVersion + ".");
    }
    else
    {
        finishWith("Update download failed. You can still play the current version.");
    }
    PostMessageA(hwnd, WM_APP_ENABLE_PLAY, 0, 0);
    return 0;
}

// ---------------------------------------------------------------------------
// News panel scrollbar: transparent / dark.
//
// The edit control draws its own scrollbar with the light system theme, and
// WM_CTLCOLORSCROLLBAR is only sent for standalone scrollbar controls, so
// it cannot recolour the edit's built-in scrollbar. Instead the edit is
// subclassed and its non-client area is repainted: the scrollbar track is
// filled with the panel's rendered background colour (COL_BG, so it blends
// in, effectively transparent) and a subtle dark thumb is drawn from the
// real scroll position. The scrollbar keeps working exactly as before (drag, wheel, keys) because
// only its painting is overridden, never its hit-testing or messages.
// ---------------------------------------------------------------------------

static void paintNewsScrollbar(HWND hwnd)
{
    HDC hdc = GetWindowDC(hwnd);
    if (!hdc)
    {
        logLine("news scrollbar: GetWindowDC failed");
        return;
    }

    RECT wr;
    GetWindowRect(hwnd, &wr);

    SCROLLBARINFO sbi;
    memset(&sbi, 0, sizeof(sbi));
    sbi.cbSize = sizeof(sbi);
    if (!GetScrollBarInfo(hwnd, OBJID_VSCROLL, &sbi))
    {
        logLine("news scrollbar: GetScrollBarInfo failed");
        ReleaseDC(hwnd, hdc);
        return;
    }
    // rcScrollBar is in screen coords; the window DC is window-relative.
    RECT sb = sbi.rcScrollBar;
    OffsetRect(&sb, -wr.left, -wr.top);

    // Track: the panel's rendered background colour, so it disappears into
    // the news background (effectively transparent). The edit renders on
    // COL_BG, not COL_PANEL, so the track must match COL_BG to be invisible.
    HBRUSH trackBr = CreateSolidBrush(COL_BG);
    FillRect(hdc, &sb, trackBr);
    DeleteObject(trackBr);

    // Thumb: only when there is actually more news than fits.
    SCROLLINFO si;
    memset(&si, 0, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_ALL;
    if (GetScrollInfo(hwnd, SB_VERT, &si) &&
        (si.nMax - si.nMin + 1) > (int)si.nPage)
    {
        int arrowH = GetSystemMetrics(SM_CYVSCROLL);
        int trackTop = sb.top + arrowH;
        int trackBottom = sb.bottom - arrowH;
        int trackH = trackBottom - trackTop;
        int range = si.nMax - si.nMin + 1;
        int thumbH = trackH * (int)si.nPage / range;
        if (thumbH < 12)
            thumbH = 12;
        if (thumbH > trackH)
            thumbH = trackH;
        int maxPos = si.nMax - si.nMin - (int)si.nPage + 1;
        int thumbTop = trackTop;
        if (maxPos > 0)
            thumbTop = trackTop + (int)((si.nPos - si.nMin) * (trackH - thumbH) / maxPos);

        RECT thumb;
        thumb.left = sb.left + 3;
        thumb.right = sb.right - 3;
        thumb.top = thumbTop;
        thumb.bottom = thumbTop + thumbH;
        HBRUSH thumbBr = CreateSolidBrush(COL_THUMB);
        HRGN rgn = CreateRoundRectRgn(thumb.left, thumb.top, thumb.right, thumb.bottom, 6, 6);
        FillRgn(hdc, rgn, thumbBr);
        DeleteObject(rgn);
        DeleteObject(thumbBr);
    }
    ReleaseDC(hwnd, hdc);
}

static LRESULT CALLBACK NewsSubclassProc(HWND hwnd, UINT msg, WPARAM wParam,
                                         LPARAM lParam, UINT_PTR uIdSubclass,
                                         DWORD_PTR dwRefData)
{
    switch (msg)
    {
    case WM_NCPAINT:
    {
        static int ncPaintCount = 0;
        if (ncPaintCount < 3)
            logLine("news subclass: WM_NCPAINT #%d", ++ncPaintCount);
        DefSubclassProc(hwnd, msg, wParam, lParam);
        paintNewsScrollbar(hwnd);
        return 0;
    }
    case WM_PAINT:
    {
        // The edit repaints its scrollbar as part of its client paint after
        // the text changes (SetWindowText), which does not always go through
        // WM_NCPAINT. Re-paint the scrollbar dark after every client paint
        // so it stays dark once the news is in.
        LRESULT r = DefSubclassProc(hwnd, msg, wParam, lParam);
        paintNewsScrollbar(hwnd);
        return r;
    }
    case WM_VSCROLL:
    case WM_MOUSEWHEEL:
    {
        LRESULT r = DefSubclassProc(hwnd, msg, wParam, lParam);
        // Re-paint the frame so the thumb follows the new position.
        RedrawWindow(hwnd, NULL, NULL, RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW);
        return r;
    }
    case WM_NCDESTROY:
        RemoveWindowSubclass(hwnd, NewsSubclassProc, uIdSubclass);
        break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

static HWND g_hStatus = NULL;
static HWND g_hNewsLabel = NULL;
static HWND g_hNews = NULL;
static HWND g_hProgress = NULL;
static HWND g_hPlay = NULL;
static HFONT g_hFont = NULL;
static HFONT g_hFontBold = NULL;
static HBRUSH g_hBgBrush = NULL;
static HBRUSH g_hPanelBrush = NULL;
static std::string g_gameDir;

static void launchAndClose(HWND hwnd)
{
    logLine("play clicked, launching game");
    if (!launchGame(g_gameDir))
    {
        logLine("launch failed");
        SetWindowTextA(g_hStatus, "Could not launch shatteredshield.exe.");
        EnableWindow(g_hPlay, TRUE);
        return;
    }
    logLine("game launched");
    DestroyWindow(hwnd);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        g_hBgBrush = CreateSolidBrush(COL_BG);
        g_hPanelBrush = CreateSolidBrush(COL_PANEL);

        g_hFont = CreateFontA(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
        g_hFontBold = CreateFontA(-13, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
        if (!g_hFont)
            g_hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        if (!g_hFontBold)
            g_hFontBold = g_hFont;

        g_hStatus = CreateWindowExA(0, "STATIC", "Checking for updates...",
                                    WS_CHILD | WS_VISIBLE | SS_LEFT,
                                    MARGIN, STATUS_Y, WIN_W - 2 * MARGIN, 20,
                                    hwnd, (HMENU)IDC_STATUS, NULL, NULL);
        SendMessageA(g_hStatus, WM_SETFONT, (WPARAM)g_hFontBold, TRUE);

        g_hNewsLabel = CreateWindowExA(0, "STATIC", "News",
                                       WS_CHILD | WS_VISIBLE | SS_LEFT,
                                       MARGIN, NEWS_LBL_Y, 100, 16,
                                       hwnd, (HMENU)IDC_NEWSLBL, NULL, NULL);
        SendMessageA(g_hNewsLabel, WM_SETFONT, (WPARAM)g_hFontBold, TRUE);

        // News panel sized to fit ~7 lines; longer news scrolls.
        g_hNews = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "Loading news...",
                                  WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                                      ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                  MARGIN, NEWS_Y, WIN_W - 2 * MARGIN, NEWS_H,
                                  hwnd, (HMENU)IDC_NEWS, NULL, NULL);
        SendMessageA(g_hNews, WM_SETFONT, (WPARAM)g_hFont, TRUE);

        // Dark/transparent scrollbar (see NewsSubclassProc above).
        BOOL subOk = SetWindowSubclass(g_hNews, NewsSubclassProc, 0, 0);
        logLine("news subclass installed: %d", (int)subOk);

        // Progress bar is always visible (empty track when idle) so the
        // download state is obvious; it fills while a patch downloads.
        g_hProgress = CreateWindowExA(0, PROGRESS_CLASSA, NULL,
                                      WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                                      MARGIN, PROG_Y, WIN_W - 2 * MARGIN, PROG_H,
                                      hwnd, (HMENU)IDC_PROGRESS, NULL, NULL);
        SendMessageA(g_hProgress, PBM_SETBARCOLOR, 0, (LPARAM)COL_GOLD);
        SendMessageA(g_hProgress, PBM_SETBKCOLOR, 0, (LPARAM)COL_PANEL);
        SendMessageA(g_hProgress, PBM_SETRANGE32, 0, 100);
        SendMessageA(g_hProgress, PBM_SETPOS, 0, 0);

        CreateWindowExA(0, "BUTTON", "Discord",
                        WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                        MARGIN, BTN_Y, 120, BTN_H,
                        hwnd, (HMENU)IDC_DISCORD, NULL, NULL);
        CreateWindowExA(0, "BUTTON", "Website",
                        WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                        MARGIN + 130, BTN_Y, 120, BTN_H,
                        hwnd, (HMENU)IDC_WEBSITE, NULL, NULL);
        g_hPlay = CreateWindowExA(0, "BUTTON", "Play",
                                  WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_DISABLED,
                                  WIN_W - MARGIN - 136, BTN_Y, 136, BTN_H,
                                  hwnd, (HMENU)IDC_PLAY, NULL, NULL);

        // Kick off the background update check.
        WorkerCtx *ctx = new WorkerCtx();
        ctx->hwnd = hwnd;
        ctx->gameDir = g_gameDir;
        HANDLE hThread = CreateThread(NULL, 0, UpdateThread, ctx, 0, NULL);
        if (hThread)
            CloseHandle(hThread);
        return 0;
    }

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (g_banner)
        {
            Graphics g(hdc);
            g.DrawImage(g_banner, 0, 0, WIN_W, BANNER_H);
        }
        // Dark fill below the banner (children are clipped out).
        RECT rc;
        GetClientRect(hwnd, &rc);
        rc.top = BANNER_H;
        FillRect(hdc, &rc, g_hBgBrush);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    {
        HDC hdc = (HDC)wParam;
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, COL_BG);
        if ((HWND)lParam == g_hNewsLabel)
            SetTextColor(hdc, COL_GOLD);
        else
            SetTextColor(hdc, COL_TEXT);
        return (LRESULT)g_hBgBrush;
    }

    case WM_CTLCOLOREDIT:
    {
        HDC hdc = (HDC)wParam;
        SetBkColor(hdc, COL_PANEL);
        SetTextColor(hdc, COL_TEXT);
        return (LRESULT)g_hPanelBrush;
    }

    case WM_DRAWITEM:
    {
        LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
        bool isPlay = (dis->CtlID == IDC_PLAY);
        bool disabled = (dis->itemState & ODS_DISABLED) != 0;
        bool pressed = (dis->itemState & ODS_SELECTED) != 0;

        COLORREF fill;
        if (disabled)
            fill = COL_DIS;
        else if (isPlay)
            fill = pressed ? COL_PLAY_DK : COL_PLAY;
        else
            fill = pressed ? COL_STEEL_DK : COL_STEEL;

        HBRUSH br = CreateSolidBrush(fill);
        FillRect(dis->hDC, &dis->rcItem, br);
        DeleteObject(br);

        HPEN pen = CreatePen(PS_SOLID, 1, isPlay ? COL_PLAY_BD : COL_STEEL_BD);
        HPEN oldPen = (HPEN)SelectObject(dis->hDC, pen);
        HBRUSH oldBr = (HBRUSH)SelectObject(dis->hDC, GetStockObject(NULL_BRUSH));
        Rectangle(dis->hDC, dis->rcItem.left, dis->rcItem.top,
                  dis->rcItem.right, dis->rcItem.bottom);
        SelectObject(dis->hDC, oldBr);
        SelectObject(dis->hDC, oldPen);
        DeleteObject(pen);

        char text[64];
        GetWindowTextA(dis->hwndItem, text, sizeof(text));
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, disabled ? COL_DIS_TX : RGB(255,255,255));
        HFONT oldF = (HFONT)SelectObject(dis->hDC, isPlay ? g_hFontBold : g_hFont);
        DrawTextA(dis->hDC, text, -1, &dis->rcItem,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dis->hDC, oldF);
        if (dis->itemState & ODS_FOCUS)
        {
            RECT fr = dis->rcItem;
            InflateRect(&fr, -3, -3);
            DrawFocusRect(dis->hDC, &fr);
        }
        return TRUE;
    }

    case WM_APP_STATUS:
    {
        std::string *s = (std::string *)lParam;
        if (s)
        {
            SetWindowTextA(g_hStatus, s->c_str());
            delete s;
        }
        return 0;
    }

    case WM_APP_NEWS:
    {
        std::string *s = (std::string *)lParam;
        if (s)
        {
            SetWindowTextA(g_hNews, toCRLF(*s).c_str());
            delete s;
        }
        return 0;
    }

    case WM_APP_PROGRESS:
    {
        DWORD downloaded = (DWORD)wParam;
        DWORD total = (DWORD)lParam;
        if (total > 0)
        {
            SendMessageA(g_hProgress, PBM_SETRANGE32, 0, (LPARAM)total);
            SendMessageA(g_hProgress, PBM_SETPOS, (WPARAM)downloaded, 0);
            // Keep the status line showing the live percentage.
            char buf[128];
            int pct = (int)((downloaded * 100ULL) / total);
            snprintf(buf, sizeof(buf), "Downloading patch... %d%%", pct);
            SetWindowTextA(g_hStatus, buf);
        }
        else
        {
            // Unknown total: bounce within 0..100.
            SendMessageA(g_hProgress, PBM_SETRANGE32, 0, 100);
            SendMessageA(g_hProgress, PBM_SETPOS, (WPARAM)((downloaded / 1024) % 100), 0);
        }
        return 0;
    }

    case WM_APP_SHOW_PROGRESS:
        // Progress bar stays visible at all times; reset it when a new
        // download starts.
        if (wParam)
        {
            SendMessageA(g_hProgress, PBM_SETRANGE32, 0, 100);
            SendMessageA(g_hProgress, PBM_SETPOS, 0, 0);
        }
        return 0;

    case WM_APP_ENABLE_PLAY:
        EnableWindow(g_hPlay, TRUE);
        logLine("play enabled");
        if (envSet1("SS_AUTOPLAY"))
        {
            logLine("autoplay: clicking Play");
            launchAndClose(hwnd);
        }
        return 0;

    case WM_COMMAND:
    {
        int id = LOWORD(wParam);
        if (id == IDC_PLAY)
        {
            EnableWindow(g_hPlay, FALSE);
            launchAndClose(hwnd);
        }
        else if (id == IDC_DISCORD)
        {
            if ((INT_PTR)ShellExecuteA(NULL, "open", DISCORD_URL, NULL, NULL, SW_SHOWNORMAL) <= 32)
                SetWindowTextA(g_hStatus, "Could not open the Discord link.");
        }
        else if (id == IDC_WEBSITE)
        {
            if ((INT_PTR)ShellExecuteA(NULL, "open", WEBSITE_URL, NULL, NULL, SW_SHOWNORMAL) <= 32)
                SetWindowTextA(g_hStatus, "Could not open the website link.");
        }
        return 0;
    }

    case WM_DESTROY:
        if (g_hFont)
            DeleteObject(g_hFont);
        if (g_hFontBold && g_hFontBold != g_hFont)
            DeleteObject(g_hFontBold);
        if (g_hBgBrush)
            DeleteObject(g_hBgBrush);
        if (g_hPanelBrush)
            DeleteObject(g_hPanelBrush);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
    (void)hPrevInstance;
    (void)lpCmdLine;

    GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken = 0;
    GdiplusStartup(&gdiplusToken, &gdiplusInput, NULL);

    loadBanner(hInstance);

    g_gameDir = exeDir();
    g_logEnabled = envSet1("SS_LAUNCHER_LOG");
    if (g_logEnabled)
        g_logPath = g_gameDir + "\\launcher.log";

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_PROGRESS_CLASS;
    InitCommonControlsEx(&icc);

    const char *className = "ShatteredShieldLauncher";
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APPICON));
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); // WM_PAINT fills it dark
    wc.lpszClassName = className;
    RegisterClassA(&wc);

    // Client area WIN_W x WIN_H.
    RECT rc = { 0, 0, WIN_W, WIN_H };
    AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, FALSE);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    HWND hwnd = CreateWindowExA(0, className, "Shattered Shield",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                                x, y, w, h, NULL, NULL, hInstance, NULL);
    if (!hwnd)
    {
        if (g_banner)
            delete g_banner;
        GdiplusShutdown(gdiplusToken);
        return 1;
    }

    // Dark title bar on Windows 10+ (ignored on older Windows).
    BOOL darkTitle = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkTitle, sizeof(darkTitle));

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (g_banner)
        delete g_banner;
    GdiplusShutdown(gdiplusToken);
    return (int)msg.wParam;
}
