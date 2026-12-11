/*
 * Universal Font Changer - lightweight portable Win32 system-font changer.
 *
 * Clean-room C re-implementation of the approach used by
 * https://github.com/karnyadavdev/FontWizard (MIT):
 *
 *   1. Re-label the user's static .ttf with the identity of the Windows
 *      system font it replaces (segoeui.ttf, segoeuib.ttf, ...), see ttf.c.
 *   2. Back up the pristine originals (own backup folder / WinSxS).
 *   3. Stage the rebuilt fonts next to the originals and register
 *      MoveFileEx(..., DELAY_UNTIL_REBOOT | REPLACE_EXISTING) swaps, which
 *      Session Manager performs at the next boot, before anything holds the
 *      files open.
 *   4. Set FontSubstitutes, purge the font caches, broadcast WM_FONTCHANGE.
 *
 * Restore re-schedules the pristine originals the same way.
 *
 * Portable: no installer, no CRT-heavy dependencies. State, backups and the
 * log live in "UniversalFontChanger_data" next to the .exe.
 *
 * Command line (silent, writes UniversalFontChanger_data\log.txt, exit code 0 = ok):
 *     UniversalFontChanger.exe /apply "C:\fonts\MyFont-Regular.ttf" [/mono "C:\fonts\MyMono.ttf"]
 *     UniversalFontChanger.exe /restore
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <strsafe.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include "ttf.h"

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#endif

#define APP_NAME     L"Universal Font Changer"
#define APP_VERSION  L"1.0"
#define MIN_ORIGINAL_BYTES 50000
#define MAX_JOBS     48

/* ===================================================================== */
/* slots                                                                  */
/* ===================================================================== */
enum { NSLOTS = 16, NSEGOE = 12, MONO0 = 12 };

typedef struct { const wchar_t *label, *file; int weight, italic; } SlotDef;
static const SlotDef SLOT[NSLOTS] = {
    { L"Segoe UI Regular",          L"segoeui.ttf",  400, 0 },
    { L"Segoe UI Bold",             L"segoeuib.ttf", 700, 0 },
    { L"Segoe UI Italic",           L"segoeuii.ttf", 400, 1 },
    { L"Segoe UI Bold Italic",      L"segoeuiz.ttf", 700, 1 },
    { L"Segoe UI Light",            L"segoeuil.ttf", 300, 0 },
    { L"Segoe UI Semilight",        L"segoeuisl.ttf", 350, 0 },
    { L"Segoe UI Semibold",         L"seguisb.ttf",  600, 0 },
    { L"Segoe UI Black",            L"seguibl.ttf",  900, 0 },
    { L"Segoe UI Black Italic",     L"seguibli.ttf", 900, 1 },
    { L"Segoe UI Light Italic",     L"seguili.ttf",  300, 1 },
    { L"Segoe UI Semibold Italic",  L"seguisbi.ttf", 600, 1 },
    { L"Segoe UI Semilight Italic", L"seguisli.ttf", 350, 1 },
    { L"Consolas Regular",          L"consola.ttf",  400, 0 },
    { L"Consolas Bold",             L"consolab.ttf", 700, 0 },
    { L"Consolas Italic",           L"consolai.ttf", 400, 1 },
    { L"Consolas Bold Italic",      L"consolaz.ttf", 700, 1 },
};

/* other system files that are rebuilt / restored together with the slots */
static const wchar_t *EXTRA[] = {
    L"SegUIVar.ttf", L"tahoma.ttf", L"tahomabd.ttf", L"micross.ttf",
    L"lucon.ttf", L"CascadiaCode.ttf", L"CascadiaMono.ttf"
};
#define NEXTRA ((int)(sizeof EXTRA / sizeof EXTRA[0]))

enum { ORG_NONE = 0, ORG_AUTO = 1, ORG_MANUAL = 2, ORG_PRIMARY = 3, ORG_FALLBACK = 4 };
typedef struct { wchar_t path[MAX_PATH]; int origin; } SlotSel;

static SlotSel g_sel[NSLOTS];
static wchar_t g_regular[MAX_PATH];   /* chosen "regular" UI font */
static wchar_t g_mono[MAX_PATH];      /* chosen optional monospace font */

/* ===================================================================== */
/* globals / paths                                                        */
/* ===================================================================== */
static HINSTANCE g_inst;
static HWND g_hwnd;                   /* NULL in headless mode */
static wchar_t g_exeDir[MAX_PATH], g_dataDir[MAX_PATH], g_backupDir[MAX_PATH];
static wchar_t g_winDir[MAX_PATH], g_sysDir[MAX_PATH], g_fontsDir[MAX_PATH];
static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static volatile LONG g_busy;
static int g_pendingRestart;

#define WM_APP_LOG      (WM_APP + 1)
#define WM_APP_PROGRESS (WM_APP + 2)
#define WM_APP_DONE     (WM_APP + 3)

/* ===================================================================== */
/* small utilities                                                        */
/* ===================================================================== */
static wchar_t *dupw(const wchar_t *s)
{
    size_t n = wcslen(s) + 1;
    wchar_t *d = (wchar_t *)malloc(n * sizeof(wchar_t));
    if (d) memcpy(d, s, n * sizeof(wchar_t));
    return d;
}

static void join(wchar_t *out, const wchar_t *a, const wchar_t *b)
{
    StringCchCopyW(out, MAX_PATH, a);
    size_t n = wcslen(out);
    if (n && out[n - 1] != L'\\') StringCchCatW(out, MAX_PATH, L"\\");
    StringCchCatW(out, MAX_PATH, b);
}

static const wchar_t *base_name(const wchar_t *p)
{
    const wchar_t *s = wcsrchr(p, L'\\');
    return s ? s + 1 : p;
}

static void u8_to_w(const char *s, wchar_t *out, int cch)
{
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cch) == 0) out[0] = 0;
}

static int file_exists(const wchar_t *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

static void ensure_dir(const wchar_t *p) { CreateDirectoryW(p, NULL); }

/* ---- logging ---------------------------------------------------------- */
static void log_to_file(const wchar_t *text)
{
    if (g_logFile == INVALID_HANDLE_VALUE) {
        wchar_t path[MAX_PATH];
        ensure_dir(g_dataDir);
        join(path, g_dataDir, L"log.txt");
        g_logFile = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_logFile == INVALID_HANDLE_VALUE) return;
    }
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t line[1200];
    StringCchPrintfW(line, 1200, L"%04u-%02u-%02u %02u:%02u:%02u  %s\r\n",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, text);
    char u8[4800];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, u8, sizeof u8, NULL, NULL);
    DWORD wr;
    if (n > 1) WriteFile(g_logFile, u8, (DWORD)(n - 1), &wr, NULL);
}

static void log_w(const wchar_t *fmt, ...)
{
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    StringCchVPrintfW(buf, 1024, fmt, ap);
    va_end(ap);
    log_to_file(buf);
    if (g_hwnd) {
        wchar_t *c = dupw(buf);
        if (c && !PostMessageW(g_hwnd, WM_APP_LOG, 0, (LPARAM)c)) free(c);
    }
}

static void progress(int pct)
{
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_PROGRESS, (WPARAM)pct, 0);
}

/* ---- process helper --------------------------------------------------- */
static DWORD run_hidden(wchar_t *cmdline, DWORD timeout_ms)
{
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, g_sysDir, &si, &pi))
        return (DWORD)-1;
    DWORD code = (DWORD)-1;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code;
}

/* ---- file mapping / IO ------------------------------------------------ */
typedef struct { HANDLE hf, hm; const uint8_t *p; size_t len; } MFile;

static void mf_close(MFile *m)
{
    if (m->p) UnmapViewOfFile(m->p);
    if (m->hm) CloseHandle(m->hm);
    if (m->hf && m->hf != INVALID_HANDLE_VALUE) CloseHandle(m->hf);
    memset(m, 0, sizeof *m);
}

static int mf_open(const wchar_t *path, MFile *m)
{
    memset(m, 0, sizeof *m);
    m->hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (m->hf == INVALID_HANDLE_VALUE) { m->hf = NULL; return 0; }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(m->hf, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (256LL << 20)) { mf_close(m); return 0; }
    m->hm = CreateFileMappingW(m->hf, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!m->hm) { mf_close(m); return 0; }
    m->p = (const uint8_t *)MapViewOfFile(m->hm, FILE_MAP_READ, 0, 0, 0);
    if (!m->p) { mf_close(m); return 0; }
    m->len = (size_t)sz.QuadPart;
    return 1;
}

static int write_file(const wchar_t *path, const uint8_t *buf, size_t len)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = 1;
    size_t off = 0;
    while (off < len) {
        DWORD chunk = (DWORD)((len - off) > (1u << 20) ? (1u << 20) : (len - off)), wr = 0;
        if (!WriteFile(h, buf + off, chunk, &wr, NULL) || wr == 0) { ok = 0; break; }
        off += wr;
    }
    if (ok && !FlushFileBuffers(h)) ok = 0;
    CloseHandle(h);
    if (!ok) DeleteFileW(path);
    return ok;
}

static uint64_t fnv64(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

static int hash_file(const wchar_t *path, uint64_t *out)
{
    MFile m;
    if (!mf_open(path, &m)) return 0;
    *out = fnv64(m.p, m.len);
    mf_close(&m);
    return 1;
}

static int inspect_file(const wchar_t *path, TtfInfo *ti, char *err, size_t en)
{
    MFile m;
    if (!mf_open(path, &m)) { snprintf(err, en, "Cannot open or map the file."); return 0; }
    int ok = ttf_inspect(m.p, m.len, ti, err, en);
    if (ok && ti->is_cff) { snprintf(err, en, "OpenType/CFF (.otf) fonts are not supported. Use a TrueType (.ttf) font."); ok = 0; }
    if (ok && ti->is_variable) { snprintf(err, en, "Variable fonts are not supported. Use a static .ttf font."); ok = 0; }
    mf_close(&m);
    return ok;
}

/* ===================================================================== */
/* system checks                                                          */
/* ===================================================================== */
static int is_admin(void)
{
    HANDLE tok; TOKEN_ELEVATION te; DWORD sz; int r = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenElevation, &te, sizeof te, &sz)) r = te.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return r;
}

static DWORD os_build(DWORD *major)
{
    typedef LONG (WINAPI *Fn)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW v; memset(&v, 0, sizeof v); v.dwOSVersionInfoSize = sizeof v;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    Fn f = nt ? (Fn)GetProcAddress(nt, "RtlGetVersion") : NULL;
    if (f && f(&v) == 0) { *major = v.dwMajorVersion; return v.dwBuildNumber; }
    *major = 0; return 0;
}

static int preflight(wchar_t *msg, int cch)
{
    DWORD major; DWORD build = os_build(&major);
    if (!is_admin()) { StringCchCopyW(msg, cch, L"Run Universal Font Changer as Administrator."); return 0; }
    if (major < 10 || build < 10240) {
        StringCchCopyW(msg, cch, L"Windows 10 (build 10240 or newer) or Windows 11 is required."); return 0;
    }
    ULARGE_INTEGER avail, tot, fre;
    if (GetDiskFreeSpaceExW(g_fontsDir, &avail, &tot, &fre) && avail.QuadPart < (128ULL << 20)) {
        StringCchCopyW(msg, cch, L"Less than 128 MB free on the system drive."); return 0;
    }
    return 1;
}

static const wchar_t *arch_prefix(void)
{
    SYSTEM_INFO si; GetNativeSystemInfo(&si);
    if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64) return L"arm64_";
    if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL) return L"x86_";
    return L"amd64_";
}

/* ===================================================================== */
/* authenticity of original system fonts                                  */
/* ===================================================================== */
typedef struct { const wchar_t *file; const char *family, *mfr; int g11, g10, weight, italic; } Expected;
static const Expected EXP[] = {
    { L"segoeui.ttf",  "segoe ui", "microsoft", 4650, 2100, 400, 0 },
    { L"segoeuib.ttf", "segoe ui", "microsoft", 4650, 2100, 700, 0 },
    { L"segoeuii.ttf", "segoe ui", "microsoft", 3050, 2050, 400, 1 },
    { L"segoeuiz.ttf", "segoe ui", "microsoft", 3050, 2050, 700, 1 },
    { L"segoeuil.ttf", "segoe ui", "microsoft", 4650, 2100, 300, 0 },
    { L"segoeuisl.ttf","segoe ui", "microsoft", 4650, 2100, 350, 0 },
    { L"seguisb.ttf",  "segoe ui", "microsoft", 4650, 2100, 600, 0 },
    { L"seguibl.ttf",  "segoe ui", "microsoft", 2150, 1500, 900, 0 },
    { L"seguibli.ttf", "segoe ui", "microsoft", 2150, 1500, 900, 1 },
    { L"seguili.ttf",  "segoe ui", "microsoft", 3050, 2050, 300, 1 },
    { L"seguisbi.ttf", "segoe ui", "microsoft", 3050, 2050, 600, 1 },
    { L"seguisli.ttf", "segoe ui", "microsoft", 3050, 2050, 350, 1 },
    { L"seguivar.ttf", "segoe ui variable", "microsoft", 2250, 2250, -1, -1 },
    { L"consola.ttf",  "consolas", "microsoft", 2727, 2727, 400, 0 },
    { L"consolab.ttf", "consolas", "microsoft", 2647, 2647, 700, 0 },
    { L"consolai.ttf", "consolas", "microsoft", 2735, 2735, 400, 1 },
    { L"consolaz.ttf", "consolas", "microsoft", 2655, 2655, 700, 1 },
    { L"lucon.ttf",    "lucida console", NULL, 650, 650, -1, -1 },
    { L"tahoma.ttf",   "tahoma", "microsoft", 3000, 3000, 400, 0 },
    { L"tahomabd.ttf", "tahoma", "microsoft", 3000, 3000, 700, 0 },
    { L"micross.ttf",  "microsoft sans serif", "microsoft", 3000, 3000, 400, 0 },
    { L"cascadiacode.ttf", "cascadia code", NULL, 1400, 1400, -1, -1 },
    { L"cascadiamono.ttf", "cascadia mono", NULL, 1400, 1400, -1, -1 },
};

static void lower_ascii(char *s) { for (; *s; s++) if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + 32); }

/* Heuristic check that `path` really is the stock Microsoft font `name`. */
static int is_authentic(const wchar_t *name, const wchar_t *path)
{
    const Expected *e = NULL;
    for (size_t i = 0; i < sizeof EXP / sizeof EXP[0]; i++)
        if (_wcsicmp(EXP[i].file, name) == 0) { e = &EXP[i]; break; }
    MFile m; TtfInfo ti; char err[128];
    if (!mf_open(path, &m)) { log_w(L"  [%s] cannot open %s", name, path); return 0; }
    if (m.len < MIN_ORIGINAL_BYTES) { mf_close(&m); log_w(L"  [%s] too small: %s", name, path); return 0; }
    int ok = ttf_inspect(m.p, m.len, &ti, err, sizeof err);
    mf_close(&m);
    if (!ok) { log_w(L"  [%s] unreadable font: %s", name, path); return 0; }
    if (!e) return 1;
    DWORD major; DWORD build = os_build(&major);
    int floor = ((build >= 22000) ? e->g11 : e->g10) * 7 / 10;   /* 70%: tolerate other Windows builds */
    char fam[160], mfr[160];
    strncpy(fam, ti.family, sizeof fam - 1); fam[sizeof fam - 1] = 0; lower_ascii(fam);
    strncpy(mfr, ti.manufacturer, sizeof mfr - 1); mfr[sizeof mfr - 1] = 0; lower_ascii(mfr);
    if (strncmp(fam, e->family, strlen(e->family)) != 0) { log_w(L"  [%s] rejected: family '%S' != '%S' (%s)", name, ti.family, e->family, path); return 0; }
    if (e->mfr && !strstr(mfr, e->mfr)) { log_w(L"  [%s] rejected: manufacturer '%S' (%s)", name, ti.manufacturer, path); return 0; }
    if (ti.num_glyphs < floor) { log_w(L"  [%s] rejected: only %d glyphs, need %d (%s)", name, ti.num_glyphs, floor, path); return 0; }
    if (e->weight >= 0 && abs(ti.weight - e->weight) > 100) { log_w(L"  [%s] rejected: weight %d (%s)", name, ti.weight, path); return 0; }
    if (e->italic >= 0 && ti.italic != e->italic) { log_w(L"  [%s] rejected: italic flag mismatch (%s)", name, path); return 0; }
    return 1;
}

static void state_get(const wchar_t *sect, const wchar_t *key, wchar_t *out, int cch);
static void hex64(uint64_t v, wchar_t *out);

/* ---- WinSxS component-store search ----------------------------------- */
typedef struct { wchar_t path[MAX_PATH]; wchar_t name[40]; unsigned v[4]; ULONGLONG size; } SxsCand;
static SxsCand *g_sxs; static int g_nsxs, g_capsxs; static int g_sxsScanned;

static int parse_ver(const wchar_t *dirname, unsigned v[4])
{
    wchar_t tmp[MAX_PATH]; StringCchCopyW(tmp, MAX_PATH, dirname);
    for (wchar_t *tok = tmp; tok && *tok;) {
        wchar_t *us = wcschr(tok, L'_');
        if (us) *us = 0;
        unsigned a, b, c, d; wchar_t tail = 0;
        if (swscanf(tok, L"%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4) { v[0] = a; v[1] = b; v[2] = c; v[3] = d; return 1; }
        tok = us ? us + 1 : NULL;
    }
    return 0;
}

static int is_known_name(const wchar_t *n)
{
    for (int i = 0; i < NSLOTS; i++) if (_wcsicmp(SLOT[i].file, n) == 0) return 1;
    for (int i = 0; i < NEXTRA; i++) if (_wcsicmp(EXTRA[i], n) == 0) return 1;
    return 0;
}

static void sxs_scan(void)
{
    if (g_sxsScanned) return;
    g_sxsScanned = 1;
    log_w(L"Searching the Windows component store for original fonts (one-time, can take a while)...");
    wchar_t root[MAX_PATH], pat[MAX_PATH];
    join(root, g_winDir, L"WinSxS");
    join(pat, root, L"*");
    const wchar_t *pre = arch_prefix(); size_t prelen = wcslen(pre);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (_wcsnicmp(fd.cFileName, pre, prelen) != 0) continue;
        wchar_t dir[MAX_PATH], pat2[MAX_PATH];
        join(dir, root, fd.cFileName);
        join(pat2, dir, L"*.ttf");
        WIN32_FIND_DATAW f2;
        HANDLE h2 = FindFirstFileW(pat2, &f2);
        if (h2 == INVALID_HANDLE_VALUE) continue;
        do {
            if ((f2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_known_name(f2.cFileName)) continue;
            if (g_nsxs == g_capsxs) {
                int nc = g_capsxs ? g_capsxs * 2 : 64;
                SxsCand *t = (SxsCand *)realloc(g_sxs, (size_t)nc * sizeof *t);
                if (!t) continue;
                g_sxs = t; g_capsxs = nc;
            }
            SxsCand *c = &g_sxs[g_nsxs++];
            memset(c, 0, sizeof *c);
            join(c->path, dir, f2.cFileName);
            StringCchCopyW(c->name, 40, f2.cFileName);
            parse_ver(fd.cFileName, c->v);
            c->size = ((ULONGLONG)f2.nFileSizeHigh << 32) | f2.nFileSizeLow;
        } while (FindNextFileW(h2, &f2));
        FindClose(h2);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    log_w(L"Component store scan found %d candidate font files.", g_nsxs);
}

static int ver_cmp(const SxsCand *a, const SxsCand *b)
{
    for (int i = 0; i < 4; i++) if (a->v[i] != b->v[i]) return a->v[i] < b->v[i] ? -1 : 1;
    return a->size < b->size ? -1 : a->size > b->size;
}

static int sxs_find(const wchar_t *name, wchar_t *out)
{
    sxs_scan();
    const SxsCand *best = NULL;
    for (int i = 0; i < g_nsxs; i++) {
        const SxsCand *c = &g_sxs[i];
        if (_wcsicmp(c->name, name) != 0) continue;
        if (best && ver_cmp(c, best) <= 0) continue;
        if (!is_authentic(name, c->path)) continue;
        best = c;
    }
    if (!best) return 0;
    StringCchCopyW(out, MAX_PATH, best->path);
    return 1;
}

/* Locate a verified pristine copy of system font `name`. */
static int find_original(const wchar_t *name, wchar_t *out)
{
    wchar_t mine[MAX_PATH];
    join(mine, g_backupDir, name);
    if (file_exists(mine) && is_authentic(name, mine)) { StringCchCopyW(out, MAX_PATH, mine); return 1; }

    wchar_t pd[MAX_PATH], other[MAX_PATH];     /* backups made by the Python Font Wizard */
    DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    if (n && n < MAX_PATH) {
        wchar_t sub[MAX_PATH];
        join(sub, pd, L"Font Wizard\\backup");
        join(other, sub, name);
        if (file_exists(other) && is_authentic(name, other)) {
            ensure_dir(g_dataDir); ensure_dir(g_backupDir);
            if (CopyFileW(other, mine, FALSE)) StringCchCopyW(out, MAX_PATH, mine);
            else StringCchCopyW(out, MAX_PATH, other);
            return 1;
        }
    }
    wchar_t sxs[MAX_PATH];
    if (sxs_find(name, sxs)) {
        ensure_dir(g_dataDir); ensure_dir(g_backupDir);
        if (CopyFileW(sxs, mine, FALSE) && is_authentic(name, mine)) StringCchCopyW(out, MAX_PATH, mine);
        else StringCchCopyW(out, MAX_PATH, sxs);
        return 1;
    }

    /* Last resort: the live system file, if this tool never installed over it. */
    wchar_t live[MAX_PATH]; join(live, g_fontsDir, name);
    uint64_t hl;
    if (file_exists(live) && hash_file(live, &hl)) {
        wchar_t rec[40], cur[20]; state_get(L"installed", name, rec, 40); hex64(hl, cur);
        if (!(rec[0] && _wcsicmp(rec, cur) == 0) && is_authentic(name, live)) {
            ensure_dir(g_dataDir); ensure_dir(g_backupDir);
            if (CopyFileW(live, mine, FALSE) && is_authentic(name, mine)) { log_w(L"Backed up the live %s as the original.", name); StringCchCopyW(out, MAX_PATH, mine); return 1; }
        }
    }
    log_w(L"No verified original found for %s.", name);
    return 0;
}

/* ===================================================================== */
/* registry / cache helpers                                               */
/* ===================================================================== */
static const wchar_t *SESSION_KEY = L"SYSTEM\\CurrentControlSet\\Control\\Session Manager";
static const wchar_t *PENDING_VAL = L"PendingFileRenameOperations";

static void normalize_pending(const wchar_t *in, wchar_t *out, size_t cch)
{
    StringCchCopyW(out, cch, in);
    for (;;) {
        if (out[0] == L'!') memmove(out, out + 1, (wcslen(out)) * sizeof(wchar_t));
        else if (_wcsnicmp(out, L"\\??\\", 4) == 0) memmove(out, out + 4, (wcslen(out) - 3) * sizeof(wchar_t));
        else break;
    }
    for (wchar_t *p = out; *p; p++) { if (*p == L'/') *p = L'\\'; *p = (wchar_t)towlower(*p); }
}

static int is_fw_pending_path(const wchar_t *raw)
{
    if (!raw || !raw[0]) return 0;
    wchar_t n[MAX_PATH * 2]; normalize_pending(raw, n, MAX_PATH * 2);
    const wchar_t *b = wcsrchr(n, L'\\'); b = b ? b + 1 : n;
    if (wcsncmp(b, L"staged_replace_", 15) != 0 && wcsncmp(b, L"staged_restore_", 15) != 0) return 0;
    return wcsstr(n, L"\\fonts\\") != NULL;
}

/* Remove only our own staged_replace_/staged_restore_ entries. */
static void purge_fw_pending(void)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, SESSION_KEY, 0, KEY_READ | KEY_WRITE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return;
    DWORD type = 0, cb = 0;
    if (RegQueryValueExW(k, PENDING_VAL, NULL, &type, NULL, &cb) != ERROR_SUCCESS || type != REG_MULTI_SZ || cb < 4) { RegCloseKey(k); return; }
    wchar_t *buf = (wchar_t *)calloc(1, cb + 8);
    if (!buf) { RegCloseKey(k); return; }
    DWORD cb2 = cb;
    if (RegQueryValueExW(k, PENDING_VAL, NULL, &type, (LPBYTE)buf, &cb2) != ERROR_SUCCESS) { free(buf); RegCloseKey(k); return; }
    size_t cnt = cb2 / sizeof(wchar_t);

    /* split on NULs, keeping empty strings (they are real "delete" markers) */
    size_t cap = 64, nt = 0;
    wchar_t **tok = (wchar_t **)malloc(cap * sizeof *tok);
    size_t i = 0;
    while (tok && i < cnt) {
        size_t j = i; while (j < cnt && buf[j]) j++;
        if (nt == cap) { cap *= 2; wchar_t **t = (wchar_t **)realloc(tok, cap * sizeof *tok); if (!t) { nt = 0; break; } tok = t; }
        tok[nt++] = buf + i;
        i = j + 1;
    }
    while (nt && tok[nt - 1][0] == 0) nt--;          /* strip terminator empties */
    if (tok && nt) {
        int odd = (nt & 1);                            /* last op was a delete: its empty dst was stripped */
        size_t pairs = (nt + (size_t)odd) / 2, kept = 0, changed = 0;
        size_t outcnt = 0;
        wchar_t *nb = (wchar_t *)calloc(cnt + 4, sizeof(wchar_t));
        if (nb) {
            static const wchar_t empty[] = L"";
            for (size_t p = 0; p < pairs; p++) {
                const wchar_t *s = tok[2 * p];
                const wchar_t *d = (2 * p + 1 < nt) ? tok[2 * p + 1] : empty;
                if (is_fw_pending_path(s) || is_fw_pending_path(d)) { changed = 1; continue; }
                size_t ls = wcslen(s), ld = wcslen(d);
                memcpy(nb + outcnt, s, ls * sizeof(wchar_t)); outcnt += ls; nb[outcnt++] = 0;
                memcpy(nb + outcnt, d, ld * sizeof(wchar_t)); outcnt += ld; nb[outcnt++] = 0;
                kept++;
            }
            if (changed) {
                if (kept) { nb[outcnt++] = 0; RegSetValueExW(k, PENDING_VAL, 0, REG_MULTI_SZ, (const BYTE *)nb, (DWORD)(outcnt * sizeof(wchar_t))); }
                else RegDeleteValueW(k, PENDING_VAL);
            }
            free(nb);
        }
    }
    free(tok); free(buf); RegCloseKey(k);
}

static void cleanup_staged(void)
{
    const wchar_t *pats[2] = { L"staged_replace_*", L"staged_restore_*" };
    for (int i = 0; i < 2; i++) {
        wchar_t pat[MAX_PATH]; join(pat, g_fontsDir, pats[i]);
        WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wchar_t p[MAX_PATH]; join(p, g_fontsDir, fd.cFileName);
            SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(p);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

static int staged_exist(void)
{
    const wchar_t *pats[2] = { L"staged_replace_*", L"staged_restore_*" };
    for (int i = 0; i < 2; i++) {
        wchar_t pat[MAX_PATH]; join(pat, g_fontsDir, pats[i]);
        WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) { FindClose(h); return 1; }
    }
    return 0;
}

static void set_reg_sz(HKEY k, const wchar_t *name, const wchar_t *val)
{
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
}

static const wchar_t *SUBST_KEY = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes";

static void ensure_font_substitutes(void)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, SUBST_KEY, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
        log_w(L"Warning: could not open FontSubstitutes."); return;
    }
    wchar_t var[MAX_PATH]; join(var, g_fontsDir, L"SegUIVar.ttf");
    const wchar_t *vt = file_exists(var) ? L"Segoe UI Variable" : L"Segoe UI";
    set_reg_sz(k, L"MS Shell Dlg", L"Segoe UI");
    set_reg_sz(k, L"MS Shell Dlg 2", L"Segoe UI");
    set_reg_sz(k, L"MS Sans Serif", L"Segoe UI");
    set_reg_sz(k, L"Microsoft Sans Serif", L"Segoe UI");
    set_reg_sz(k, L"Tahoma", L"Segoe UI");
    set_reg_sz(k, L"Segoe WPC", L"Segoe UI");
    set_reg_sz(k, L"Segoe UI Variable Text", vt);
    set_reg_sz(k, L"Segoe UI Variable Display", vt);
    set_reg_sz(k, L"Segoe UI Variable Small", vt);
    set_reg_sz(k, L"Cascadia Code", L"Consolas");
    set_reg_sz(k, L"Cascadia Mono", L"Consolas");
    RegCloseKey(k);
}

static void remove_font_substitutes(void)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, SUBST_KEY, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return;
    set_reg_sz(k, L"MS Shell Dlg", L"Microsoft Sans Serif");
    set_reg_sz(k, L"MS Shell Dlg 2", L"Tahoma");
    static const wchar_t *del[] = { L"MS Sans Serif", L"Microsoft Sans Serif", L"Tahoma", L"Segoe WPC", L"Segoe WPC Semibold",
        L"Segoe UI Variable Text", L"Segoe UI Variable Display", L"Segoe UI Variable Small", L"Cascadia Code", L"Cascadia Mono" };
    for (size_t i = 0; i < sizeof del / sizeof del[0]; i++) RegDeleteValueW(k, del[i]);
    RegCloseKey(k);
}

static void delete_or_schedule(const wchar_t *p)
{
    SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
    if (!DeleteFileW(p)) MoveFileExW(p, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
}

static void purge_dir_dat(const wchar_t *dir)
{
    wchar_t pat[MAX_PATH]; join(pat, dir, L"*.dat");
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { wchar_t p[MAX_PATH]; join(p, dir, fd.cFileName); delete_or_schedule(p); } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void purge_font_cache(void)
{
    wchar_t cmd[MAX_PATH + 64], exe[MAX_PATH];
    join(exe, g_sysDir, L"sc.exe");
    StringCchPrintfW(cmd, MAX_PATH + 64, L"\"%s\" stop FontCache", exe);
    run_hidden(cmd, 20000);
    Sleep(1200);
    wchar_t p[MAX_PATH];
    join(p, g_sysDir, L"FNTCACHE.DAT"); if (file_exists(p)) delete_or_schedule(p);
    join(p, g_winDir, L"ServiceProfiles\\LocalService\\AppData\\Local\\FontCache"); purge_dir_dat(p);
    wchar_t la[MAX_PATH];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) { join(p, la, L"FontCache"); purge_dir_dat(p); }
    StringCchPrintfW(cmd, MAX_PATH + 64, L"\"%s\" start FontCache", exe);
    run_hidden(cmd, 20000);
    DWORD_PTR res;
    SendMessageTimeoutW(HWND_BROADCAST, WM_FONTCHANGE, 0, 0, SMTO_ABORTIFHUNG, 5000, &res);
}

static void grant_access(const wchar_t *path, int take_owner)
{
    wchar_t cmd[2 * MAX_PATH + 160], exe[MAX_PATH];
    if (take_owner) {
        join(exe, g_sysDir, L"takeown.exe");
        StringCchPrintfW(cmd, 2 * MAX_PATH + 160, L"\"%s\" /F \"%s\" /A", exe, path);
        run_hidden(cmd, 30000);
    }
    join(exe, g_sysDir, L"icacls.exe");
    StringCchPrintfW(cmd, 2 * MAX_PATH + 160,
                     L"\"%s\" \"%s\" /grant *S-1-5-18:F *S-1-5-32-544:F *S-1-15-2-1:RX *S-1-15-2-2:RX *S-1-5-32-545:RX /c",
                     exe, path);
    run_hidden(cmd, 30000);
}

/* ===================================================================== */
/* persistent state (small INI next to the exe)                           */
/* ===================================================================== */
static void state_path(wchar_t *p) { join(p, g_dataDir, L"state.ini"); }

static void hex64(uint64_t v, wchar_t *out)
{
    StringCchPrintfW(out, 20, L"%08x%08x", (unsigned)(v >> 32), (unsigned)(v & 0xFFFFFFFFu));
}

static void state_set(const wchar_t *sect, const wchar_t *key, const wchar_t *val)
{
    wchar_t p[MAX_PATH]; ensure_dir(g_dataDir); state_path(p);
    WritePrivateProfileStringW(sect, key, val, p);
}

static void state_get(const wchar_t *sect, const wchar_t *key, wchar_t *out, int cch)
{
    wchar_t p[MAX_PATH]; state_path(p);
    GetPrivateProfileStringW(sect, key, L"", out, (DWORD)cch, p);
}

static void state_stamp(const wchar_t *status)
{
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t t[40];
    StringCchPrintfW(t, 40, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    state_set(L"install", L"status", status);
    state_set(L"install", L"time", t);
}

/* Human-readable description of what is currently installed. */
static const wchar_t *detect_state(void)
{
    if (staged_exist()) return L"font change scheduled - restart Windows to finish";
    wchar_t live[MAX_PATH], bak[MAX_PATH]; uint64_t hl = 0, hb = 0;
    join(live, g_fontsDir, L"segoeui.ttf");
    if (!hash_file(live, &hl)) return L"unknown";
    join(bak, g_backupDir, L"segoeui.ttf");
    if (file_exists(bak) && hash_file(bak, &hb)) return hl == hb ? L"original Windows fonts" : L"customized";
    wchar_t rec[40], cur[20]; state_get(L"installed", L"segoeui.ttf", rec, 40); hex64(hl, cur);
    if (rec[0] && _wcsicmp(rec, cur) == 0) return L"customized";
    return L"no backup yet (assumed original)";
}

/* ===================================================================== */
/* font selection model (UI independent)                                  */
/* ===================================================================== */
typedef struct { wchar_t path[MAX_PATH]; int weight, italic; } FontRec;

static int scan_family(const wchar_t *ref, const TtfInfo *ri, FontRec **out)
{
    *out = NULL;
    wchar_t dir[MAX_PATH]; StringCchCopyW(dir, MAX_PATH, ref);
    wchar_t *sl = wcsrchr(dir, L'\\'); if (!sl) return 0; *sl = 0;
    wchar_t pat[MAX_PATH]; join(pat, dir, L"*.ttf");
    int cap = 32, n = 0;
    FontRec *v = (FontRec *)malloc((size_t)cap * sizeof *v);
    if (!v) return 0;
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { free(v); return 0; }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        wchar_t p[MAX_PATH]; join(p, dir, fd.cFileName);
        TtfInfo ti; char err[128];
        if (!inspect_file(p, &ti, err, sizeof err)) continue;
        if (_stricmp(ti.family, ri->family) != 0) continue;
        if (n == cap) { cap *= 2; FontRec *t = (FontRec *)realloc(v, (size_t)cap * sizeof *v); if (!t) break; v = t; }
        StringCchCopyW(v[n].path, MAX_PATH, p); v[n].weight = ti.weight; v[n].italic = ti.italic; n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    *out = v;
    return n;
}

/* Fill slots [first, last] from siblings of `primary` (same folder + family). */
static void autodetect(const wchar_t *primary, const TtfInfo *pi, int first, int last)
{
    FontRec *recs; int n = scan_family(primary, pi, &recs);
    for (int i = first; i <= last; i++) {
        if (g_sel[i].origin == ORG_MANUAL) continue;
        if (i == first) { StringCchCopyW(g_sel[i].path, MAX_PATH, primary); g_sel[i].origin = ORG_PRIMARY; continue; }
        int found = -1;
        for (int r = 0; r < n; r++)
            if (recs[r].weight == SLOT[i].weight && recs[r].italic == SLOT[i].italic) { found = r; break; }
        if (found >= 0) { StringCchCopyW(g_sel[i].path, MAX_PATH, recs[found].path); g_sel[i].origin = ORG_AUTO; }
        else { StringCchCopyW(g_sel[i].path, MAX_PATH, primary); g_sel[i].origin = ORG_FALLBACK; }
    }
    free(recs);
}

static int set_regular(const wchar_t *path, TtfInfo *ti, char *err, size_t en)
{
    if (!inspect_file(path, ti, err, en)) return 0;
    StringCchCopyW(g_regular, MAX_PATH, path);
    for (int i = 0; i < NSEGOE; i++) g_sel[i].origin = ORG_NONE;     /* a new family resets manual picks */
    autodetect(path, ti, 0, NSEGOE - 1);
    return 1;
}

static int set_mono(const wchar_t *path, TtfInfo *ti, char *err, size_t en)
{
    if (!inspect_file(path, ti, err, en)) return 0;
    StringCchCopyW(g_mono, MAX_PATH, path);
    for (int i = MONO0; i < NSLOTS; i++) g_sel[i].origin = ORG_NONE;
    autodetect(path, ti, MONO0, NSLOTS - 1);
    return 1;
}

static void clear_mono(void)
{
    g_mono[0] = 0;
    for (int i = MONO0; i < NSLOTS; i++) { g_sel[i].path[0] = 0; g_sel[i].origin = ORG_NONE; }
}

static int set_slot_manual(int i, const wchar_t *path, char *err, size_t en)
{
    TtfInfo ti;
    if (!inspect_file(path, &ti, err, en)) return 0;
    StringCchCopyW(g_sel[i].path, MAX_PATH, path); g_sel[i].origin = ORG_MANUAL;
    return 1;
}

static void reset_slot(int i)
{
    const wchar_t *prim = (i < MONO0) ? g_regular : g_mono;
    int first = (i < MONO0) ? 0 : MONO0, last = (i < MONO0) ? NSEGOE - 1 : NSLOTS - 1;
    if (!prim[0] || i == first) return;
    TtfInfo ti; char err[128];
    if (!inspect_file(prim, &ti, err, sizeof err)) return;
    g_sel[i].origin = ORG_NONE;
    autodetect(prim, &ti, first, last);
}

/* ===================================================================== */
/* apply / restore                                                        */
/* ===================================================================== */
typedef struct {
    wchar_t sys[40];
    wchar_t src[MAX_PATH];
    wchar_t donor[MAX_PATH];
    wchar_t staged[MAX_PATH];
    wchar_t target[MAX_PATH];
    int core, skip;
    uint64_t hash;
} Job;

static void add_job(Job *jobs, int *n, const wchar_t *sys, const wchar_t *src, int core)
{
    if (*n >= MAX_JOBS || !src || !src[0]) return;
    wchar_t t[MAX_PATH]; join(t, g_fontsDir, sys);
    if (!file_exists(t)) { log_w(L"Note: %s is not present on this system; skipped.", sys); return; }
    Job *j = &jobs[(*n)++];
    memset(j, 0, sizeof *j);
    StringCchCopyW(j->sys, 40, sys); StringCchCopyW(j->src, MAX_PATH, src);
    StringCchCopyW(j->target, MAX_PATH, t);
    wchar_t s[80]; StringCchPrintfW(s, 80, L"staged_replace_%s", sys); join(j->staged, g_fontsDir, s);
    j->core = core;
}

static int build_jobs(Job *jobs)
{
    int n = 0;
    const wchar_t *reg = g_sel[0].path;
    for (int i = 0; i < NSEGOE; i++) add_job(jobs, &n, SLOT[i].file, g_sel[i].path[0] ? g_sel[i].path : reg, 1);
    add_job(jobs, &n, L"SegUIVar.ttf", reg, 1);
    add_job(jobs, &n, L"tahoma.ttf", reg, 0);
    add_job(jobs, &n, L"tahomabd.ttf", g_sel[1].path[0] ? g_sel[1].path : reg, 0);
    add_job(jobs, &n, L"micross.ttf", reg, 0);
    if (g_sel[MONO0].path[0]) {
        for (int i = MONO0; i < NSLOTS; i++) add_job(jobs, &n, SLOT[i].file, g_sel[i].path[0] ? g_sel[i].path : g_sel[MONO0].path, 0);
        add_job(jobs, &n, L"lucon.ttf", g_sel[MONO0].path, 0);
        add_job(jobs, &n, L"CascadiaCode.ttf", g_sel[MONO0].path, 0);
        add_job(jobs, &n, L"CascadiaMono.ttf", g_sel[MONO0].path, 0);
    }
    return n;
}

static void drop_staged(Job *jobs, int n)
{
    for (int i = 0; i < n; i++) { if (jobs[i].staged[0]) { SetFileAttributesW(jobs[i].staged, FILE_ATTRIBUTE_NORMAL); DeleteFileW(jobs[i].staged); } }
}

static int op_apply(wchar_t *msg, int cch)
{
    static Job jobs[MAX_JOBS];
    msg[0] = 0;
    if (!preflight(msg, cch)) return 0;
    if (!g_regular[0] || !g_sel[0].path[0]) { StringCchCopyW(msg, cch, L"Choose a regular font first."); return 0; }

    int n = build_jobs(jobs);
    log_w(L"Planning %d system font files.", n);
    progress(3);

    /* 1) pristine originals (all-or-nothing for the core Segoe files) */
    wchar_t missing[512]; missing[0] = 0; int nmiss = 0;
    for (int i = 0; i < n; i++) {
        progress(5 + 25 * i / (n ? n : 1));
        if (find_original(jobs[i].sys, jobs[i].donor)) continue;
        if (jobs[i].core) { nmiss++; if (wcslen(missing) < 440) { StringCchCatW(missing, 512, jobs[i].sys); StringCchCatW(missing, 512, L" "); } }
        else { jobs[i].skip = 1; log_w(L"Skipping %s: no verified original found.", jobs[i].sys); }
    }
    if (nmiss) {
        StringCchPrintfW(msg, cch, L"No verified original backup for core font(s): %s\r\n"
                         L"Run 'sfc /scannow' (or 'DISM /Online /Cleanup-Image /RestoreHealth') in an Administrator "
                         L"terminal to repair the system fonts, then try again. Nothing was changed.", missing);
        return 0;
    }

    purge_fw_pending();
    cleanup_staged();

    /* 2) build + verify + stage (nothing is scheduled until all succeed) */
    int built = 0;
    for (int i = 0; i < n; i++) {
        Job *j = &jobs[i];
        if (j->skip) continue;
        progress(30 + 40 * i / (n ? n : 1));
        MFile ms, md; char err[256] = "";
        if (!mf_open(j->src, &ms)) { StringCchPrintfW(msg, cch, L"Cannot read font file:\r\n%s", j->src); drop_staged(jobs, n); return 0; }
        if (!mf_open(j->donor, &md)) { mf_close(&ms); StringCchPrintfW(msg, cch, L"Cannot read original %s", j->sys); drop_staged(jobs, n); return 0; }
        uint8_t *out = NULL; size_t outlen = 0;
        int ok = ttf_build_identity(ms.p, ms.len, md.p, md.len, &out, &outlen, err, sizeof err);
        if (ok) ok = ttf_verify_identity(out, outlen, md.p, md.len, err, sizeof err);
        if (ok) { j->hash = fnv64(out, outlen); ok = write_file(j->staged, out, outlen); if (!ok) snprintf(err, sizeof err, "Could not write the staged file (disk full or access denied)."); }
        ttf_free(out);
        if (ok) {                                   /* re-read what is on disk and verify it again */
            MFile mv;
            ok = mf_open(j->staged, &mv);
            if (ok) { ok = ttf_verify_identity(mv.p, mv.len, md.p, md.len, err, sizeof err); mf_close(&mv); }
            else snprintf(err, sizeof err, "Staged file could not be re-read.");
        }
        mf_close(&ms); mf_close(&md);
        if (!ok) {
            wchar_t e[300]; u8_to_w(err, e, 300);
            StringCchPrintfW(msg, cch, L"Could not build %s from\r\n%s\r\n\r\n%s\r\nNothing was changed.", j->sys, j->src, e);
            drop_staged(jobs, n);
            return 0;
        }
        built++;
        log_w(L"Built %s", j->sys);
    }

    /* 3) permissions, then register the boot-time swaps */
    progress(72);
    for (int i = 0; i < n; i++) {
        if (jobs[i].skip) continue;
        grant_access(jobs[i].target, 1);
        grant_access(jobs[i].staged, 0);
        progress(72 + 16 * i / (n ? n : 1));
    }
    int sched = 0;
    for (int i = 0; i < n; i++) {
        if (jobs[i].skip) continue;
        if (!MoveFileExW(jobs[i].staged, jobs[i].target, MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING)) {
            DWORD e = GetLastError();
            purge_fw_pending(); drop_staged(jobs, n);
            StringCchPrintfW(msg, cch, L"Windows could not schedule the replacement of %s (error %lu). Nothing was changed.", jobs[i].sys, e);
            return 0;
        }
        sched++;
    }

    /* 4) substitutes, caches, state */
    progress(90);
    ensure_font_substitutes();
    purge_font_cache();
    state_stamp(L"pending_reboot_apply");
    for (int i = 0; i < n; i++) {
        if (jobs[i].skip) continue;
        wchar_t h[20]; hex64(jobs[i].hash, h); state_set(L"installed", jobs[i].sys, h);
    }
    progress(100);
    g_pendingRestart = 1;
    StringCchPrintfW(msg, cch, L"%d font files scheduled. Restart Windows (Restart, not Shut down) to finish applying your font.", sched);
    log_w(L"Done: %d scheduled (%d built).", sched, built);
    return 1;
}

static int op_restore(wchar_t *msg, int cch)
{
    static Job jobs[MAX_JOBS];
    msg[0] = 0;
    wchar_t pf[256];
    if (!is_admin()) { StringCchCopyW(msg, cch, L"Run Universal Font Changer as Administrator."); return 0; }
    (void)pf;

    purge_fw_pending();
    cleanup_staged();

    wchar_t names[NSLOTS + 8][40]; int nn = 0;
    for (int i = 0; i < NSLOTS; i++) StringCchCopyW(names[nn++], 40, SLOT[i].file);
    for (int i = 0; i < NEXTRA; i++) StringCchCopyW(names[nn++], 40, EXTRA[i]);

    int n = 0, nmissing = 0, nsame = 0;
    wchar_t missing[512]; missing[0] = 0;
    for (int i = 0; i < nn && n < MAX_JOBS; i++) {
        progress(5 + 40 * i / nn);
        wchar_t t[MAX_PATH]; join(t, g_fontsDir, names[i]);
        if (!file_exists(t)) continue;
        wchar_t orig[MAX_PATH];
        if (!find_original(names[i], orig)) {
            nmissing++; if (wcslen(missing) < 440) { StringCchCatW(missing, 512, names[i]); StringCchCatW(missing, 512, L" "); }
            log_w(L"No verified original available for %s.", names[i]);
            continue;
        }
        uint64_t hl = 0, ho = 1;
        if (hash_file(t, &hl) && hash_file(orig, &ho) && hl == ho) { nsame++; continue; }
        Job *j = &jobs[n++]; memset(j, 0, sizeof *j);
        StringCchCopyW(j->sys, 40, names[i]); StringCchCopyW(j->donor, MAX_PATH, orig); StringCchCopyW(j->target, MAX_PATH, t);
        wchar_t s[80]; StringCchPrintfW(s, 80, L"staged_restore_%s", names[i]); join(j->staged, g_fontsDir, s);
    }

    if (nsame) log_w(L"%d font files are already original.", nsame);
    if (n == 0) {
        if (nmissing) {
            StringCchPrintfW(msg, cch, L"No verified original fonts were found for: %s\r\n"
                             L"Run 'sfc /scannow' or 'DISM /Online /Cleanup-Image /RestoreHealth' in an Administrator terminal.", missing);
            return 0;
        }
        remove_font_substitutes();
        state_stamp(L"clean");
        StringCchCopyW(msg, cch, L"Original Windows fonts are already active. Nothing to restore.");
        progress(100);
        return 1;
    }

    for (int i = 0; i < n; i++) {
        progress(45 + 25 * i / n);
        if (!CopyFileW(jobs[i].donor, jobs[i].staged, FALSE)) {
            StringCchPrintfW(msg, cch, L"Could not stage %s for restore (disk full or access denied). Nothing was changed.", jobs[i].sys);
            drop_staged(jobs, n); return 0;
        }
        uint64_t a = 0, b = 1;
        if (!hash_file(jobs[i].staged, &a) || !hash_file(jobs[i].donor, &b) || a != b) {
            StringCchPrintfW(msg, cch, L"Staged copy of %s failed verification. Nothing was changed.", jobs[i].sys);
            drop_staged(jobs, n); return 0;
        }
    }
    for (int i = 0; i < n; i++) { grant_access(jobs[i].target, 1); grant_access(jobs[i].staged, 0); progress(70 + 15 * i / n); }
    for (int i = 0; i < n; i++) {
        if (!MoveFileExW(jobs[i].staged, jobs[i].target, MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING)) {
            DWORD e = GetLastError();
            purge_fw_pending(); drop_staged(jobs, n);
            StringCchPrintfW(msg, cch, L"Windows could not schedule the restore of %s (error %lu). Nothing was changed.", jobs[i].sys, e);
            return 0;
        }
    }
    progress(88);
    remove_font_substitutes();
    purge_font_cache();
    state_stamp(L"pending_reboot_restore");
    g_pendingRestart = 1;
    if (nmissing) StringCchPrintfW(msg, cch, L"%d original fonts scheduled for restore, but no verified original was found for: %s\r\nRun 'sfc /scannow' for those, then Restart.", n, missing);
    else StringCchPrintfW(msg, cch, L"%d original fonts scheduled for restore. Restart Windows (Restart, not Shut down) to finish.", n);
    progress(100);
    return 1;
}

/* ===================================================================== */
/* GUI                                                                    */
/* ===================================================================== */
enum {
    IDC_STATUS = 100, IDC_LBL_REG, IDC_ED_REG, IDC_BTN_REG, IDC_LBL_MONO, IDC_ED_MONO, IDC_BTN_MONO, IDC_BTN_MONOCLR,
    IDC_LIST, IDC_HINT, IDC_PREVIEW, IDC_APPLY, IDC_RESTORE, IDC_RESTART, IDC_PROG, IDC_LOG
};
static HWND hStatus, hLblReg, hEdReg, hBtnReg, hLblMono, hEdMono, hBtnMono, hBtnMonoClr, hList, hHint, hPrev,
            hApply, hRestore, hRestart, hProg, hLog;
static HFONT g_uiFont, g_prevFont;
static wchar_t g_prevPath[MAX_PATH];
static UINT g_dpi = 96;

static int S(int v) { return MulDiv(v, (int)g_dpi, 96); }

static void make_fonts(void)
{
    typedef BOOL (WINAPI *SPIFD)(UINT, UINT, PVOID, UINT, UINT);
    NONCLIENTMETRICSW ncm; memset(&ncm, 0, sizeof ncm); ncm.cbSize = sizeof ncm;
    HMODULE u = GetModuleHandleW(L"user32.dll");
    SPIFD f = u ? (SPIFD)GetProcAddress(u, "SystemParametersInfoForDpi") : NULL;
    int ok = f ? f(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, g_dpi) : SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    if (g_uiFont) DeleteObject(g_uiFont);
    g_uiFont = ok ? CreateFontIndirectW(&ncm.lfMessageFont) : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
}

static BOOL CALLBACK set_font_cb(HWND h, LPARAM lp)
{
    if (h != hPrev) SendMessageW(h, WM_SETFONT, (WPARAM)lp, TRUE);
    return TRUE;
}

static void update_preview(const wchar_t *path, const TtfInfo *ti)
{
    if (g_prevPath[0]) { RemoveFontResourceExW(g_prevPath, FR_PRIVATE, 0); g_prevPath[0] = 0; }
    if (g_prevFont) { SendMessageW(hPrev, WM_SETFONT, 0, FALSE); DeleteObject(g_prevFont); g_prevFont = NULL; }
    if (path && ti) {
        if (AddFontResourceExW(path, FR_PRIVATE, 0) > 0) {
            StringCchCopyW(g_prevPath, MAX_PATH, path);
            wchar_t fam[160]; u8_to_w(ti->family_gdi, fam, 160);
            g_prevFont = CreateFontW(-S(22), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, fam);
        }
    }
    if (g_prevFont) SendMessageW(hPrev, WM_SETFONT, (WPARAM)g_prevFont, TRUE);
    SetWindowTextW(hPrev, path ? L"The quick brown fox jumps over the lazy dog  0123456789" : L"(choose a font to preview it here)");
}

static void refresh_status(void)
{
    DWORD major; DWORD b = os_build(&major);
    wchar_t t[400];
    StringCchPrintfW(t, 400, L"Windows %s (build %lu)   |   %s   |   System fonts: %s",
                     b >= 22000 ? L"11" : L"10", b, is_admin() ? L"Administrator" : L"NOT elevated", detect_state());
    SetWindowTextW(hStatus, t);
}

static void refresh_list(void)
{
    for (int i = 0; i < NSLOTS; i++) {
        const wchar_t *src, *tag;
        if (!g_sel[i].path[0]) { src = (i >= MONO0) ? L"(unchanged)" : L"-"; tag = L""; }
        else { src = base_name(g_sel[i].path); }
        switch (g_sel[i].origin) {
            case ORG_PRIMARY: tag = L"  [primary]"; break;
            case ORG_AUTO: tag = L"  [auto-detected]"; break;
            case ORG_MANUAL: tag = L"  [manual]"; break;
            case ORG_FALLBACK: tag = L"  [uses primary]"; break;
            default: tag = L""; break;
        }
        wchar_t cell[MAX_PATH + 32]; StringCchPrintfW(cell, MAX_PATH + 32, L"%s%s", src, tag);
        ListView_SetItemText(hList, i, 2, cell);
    }
}

static void layout(HWND h)
{
    RECT rc; GetClientRect(h, &rc);
    int W = rc.right, H = rc.bottom, m = S(12), gap = S(8), rh = S(24), bw = S(96), y = m;
    MoveWindow(hStatus, m, y, W - 2 * m, S(20), TRUE); y += S(28);
    MoveWindow(hLblReg, m, y, W - 2 * m, S(18), TRUE); y += S(20);
    MoveWindow(hEdReg, m, y, W - 2 * m - bw - gap, rh, TRUE);
    MoveWindow(hBtnReg, W - m - bw, y, bw, rh, TRUE); y += rh + S(10);
    MoveWindow(hLblMono, m, y, W - 2 * m, S(18), TRUE); y += S(20);
    MoveWindow(hEdMono, m, y, W - 2 * m - 2 * bw - 2 * gap, rh, TRUE);
    MoveWindow(hBtnMono, W - m - 2 * bw - gap, y, bw, rh, TRUE);
    MoveWindow(hBtnMonoClr, W - m - bw, y, bw, rh, TRUE); y += rh + S(10);
    int listH = S(250);
    MoveWindow(hList, m, y, W - 2 * m, listH, TRUE);
    int lw = W - 2 * m - GetSystemMetrics(SM_CXVSCROLL) - S(4);
    ListView_SetColumnWidth(hList, 0, lw * 32 / 100);
    ListView_SetColumnWidth(hList, 1, lw * 16 / 100);
    ListView_SetColumnWidth(hList, 2, lw - lw * 32 / 100 - lw * 16 / 100);
    y += listH + S(4);
    MoveWindow(hHint, m, y, W - 2 * m, S(18), TRUE); y += S(24);
    MoveWindow(hPrev, m, y, W - 2 * m, S(46), TRUE); y += S(54);
    int b3 = (W - 2 * m - 2 * gap) / 3;
    MoveWindow(hApply, m, y, b3, S(32), TRUE);
    MoveWindow(hRestore, m + b3 + gap, y, b3, S(32), TRUE);
    MoveWindow(hRestart, m + 2 * (b3 + gap), y, b3, S(32), TRUE); y += S(40);
    MoveWindow(hProg, m, y, W - 2 * m, S(14), TRUE); y += S(22);
    int lh = H - y - m; if (lh < S(60)) lh = S(60);
    MoveWindow(hLog, m, y, W - 2 * m, lh, TRUE);
}

static void append_log(const wchar_t *t)
{
    int len = GetWindowTextLengthW(hLog);
    SendMessageW(hLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessageW(hLog, EM_REPLACESEL, FALSE, (LPARAM)t);
    SendMessageW(hLog, EM_REPLACESEL, FALSE, (LPARAM)L"\r\n");
}

static void set_busy(int busy)
{
    g_busy = busy;
    HWND c[] = { hBtnReg, hBtnMono, hBtnMonoClr, hList, hApply, hRestore, hRestart };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) EnableWindow(c[i], !busy);
    if (!busy) EnableWindow(hRestart, g_pendingRestart);
}

static int pick_file(HWND owner, wchar_t *out, const wchar_t *title)
{
    wchar_t buf[MAX_PATH]; buf[0] = 0;
    OPENFILENAMEW o; memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o; o.hwndOwner = owner;
    o.lpstrFilter = L"TrueType fonts (*.ttf)\0*.ttf\0All files\0*.*\0";
    o.lpstrFile = buf; o.nMaxFile = MAX_PATH; o.lpstrTitle = title;
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&o)) return 0;
    StringCchCopyW(out, MAX_PATH, buf);
    return 1;
}

static void show_err(HWND h, const char *err)
{
    wchar_t e[300]; u8_to_w(err, e, 300);
    MessageBoxW(h, e, APP_NAME, MB_ICONWARNING | MB_OK);
}

static void on_choose_regular(HWND h)
{
    wchar_t p[MAX_PATH]; TtfInfo ti; char err[256];
    if (!pick_file(h, p, L"Choose the Regular .ttf of your font")) return;
    if (!set_regular(p, &ti, err, sizeof err)) { show_err(h, err); return; }
    SetWindowTextW(hEdReg, p);
    update_preview(p, &ti);
    refresh_list();
    log_w(L"Selected font: %S (%s)", ti.full[0] ? ti.full : ti.family, base_name(p));
}

static void on_choose_mono(HWND h)
{
    wchar_t p[MAX_PATH]; TtfInfo ti; char err[256];
    if (!pick_file(h, p, L"Choose a monospace .ttf (Consolas replacement)")) return;
    if (!set_mono(p, &ti, err, sizeof err)) { show_err(h, err); return; }
    if (!ti.monospace && MessageBoxW(h, L"This font does not look monospaced. Use it for Consolas / Lucida Console / Cascadia anyway?",
                                     APP_NAME, MB_ICONQUESTION | MB_YESNO) != IDYES) { clear_mono(); SetWindowTextW(hEdMono, L""); refresh_list(); return; }
    SetWindowTextW(hEdMono, p);
    refresh_list();
}

static void on_list_pick(HWND h, int row)
{
    if (row < 0 || row >= NSLOTS) return;
    if (row < MONO0 && !g_regular[0]) { MessageBoxW(h, L"Choose the Regular font first.", APP_NAME, MB_OK | MB_ICONINFORMATION); return; }
    if (row >= MONO0 && !g_mono[0]) { MessageBoxW(h, L"Choose a monospace font first (or leave Consolas unchanged).", APP_NAME, MB_OK | MB_ICONINFORMATION); return; }
    wchar_t p[MAX_PATH]; char err[256];
    wchar_t title[120]; StringCchPrintfW(title, 120, L"Font for %s", SLOT[row].label);
    if (!pick_file(h, p, title)) return;
    if (!set_slot_manual(row, p, err, sizeof err)) { show_err(h, err); return; }
    refresh_list();
}

static DWORD WINAPI worker(LPVOID p)
{
    int kind = (int)(INT_PTR)p;
    wchar_t *msg = (wchar_t *)calloc(2048, sizeof(wchar_t));
    int ok = msg ? (kind == 0 ? op_apply(msg, 2048) : op_restore(msg, 2048)) : 0;
    if (!PostMessageW(g_hwnd, WM_APP_DONE, (WPARAM)ok, (LPARAM)msg)) free(msg);
    return 0;
}

static void start_op(HWND h, int kind)
{
    if (kind == 0) {
        if (!g_regular[0]) { MessageBoxW(h, L"Choose a Regular .ttf font first.", APP_NAME, MB_OK | MB_ICONINFORMATION); return; }
        wchar_t q[900];
        StringCchPrintfW(q, 900,
            L"This replaces Windows system font files (Segoe UI, Segoe UI Variable, Tahoma, Microsoft Sans Serif%s) "
            L"at the next restart.\r\n\r\nOriginals are backed up to:\r\n%s\r\nand can be brought back with 'Restore original' "
            L"(or 'sfc /scannow').\r\n\r\nCreating a System Restore point first is recommended. Continue?",
            g_mono[0] ? L", Consolas, Lucida Console, Cascadia" : L"", g_backupDir);
        if (MessageBoxW(h, q, APP_NAME, MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
    } else {
        if (MessageBoxW(h, L"Schedule the original Windows fonts to be put back at the next restart?", APP_NAME,
                        MB_ICONQUESTION | MB_YESNO) != IDYES) return;
    }
    SetWindowTextW(hLog, L"");
    SendMessageW(hProg, PBM_SETPOS, 0, 0);
    set_busy(1);
    HANDLE t = CreateThread(NULL, 0, worker, (LPVOID)(INT_PTR)kind, 0, NULL);
    if (t) CloseHandle(t); else { set_busy(0); MessageBoxW(h, L"Could not start the worker thread.", APP_NAME, MB_ICONERROR); }
}

static void do_restart(HWND h)
{
    if (MessageBoxW(h, L"Restart Windows now? Save your work first.", APP_NAME, MB_ICONQUESTION | MB_YESNO) != IDYES) return;
    HANDLE tok; TOKEN_PRIVILEGES tp;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        LookupPrivilegeValueW(NULL, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid);
        tp.PrivilegeCount = 1; tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
        CloseHandle(tok);
    }
    if (!ExitWindowsEx(EWX_REBOOT, SHTDN_REASON_MAJOR_OPERATINGSYSTEM | SHTDN_REASON_MINOR_RECONFIG | SHTDN_REASON_FLAG_PLANNED))
        MessageBoxW(h, L"Windows refused the restart request. Please restart manually.", APP_NAME, MB_ICONWARNING);
}

static HWND mk(const wchar_t *cls, const wchar_t *txt, DWORD style, DWORD ex, HWND parent, int id)
{
    return CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, parent, (HMENU)(INT_PTR)id, g_inst, NULL);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE: {
        typedef UINT (WINAPI *GDFW)(HWND);
        HMODULE u = GetModuleHandleW(L"user32.dll");
        GDFW gd = u ? (GDFW)GetProcAddress(u, "GetDpiForWindow") : NULL;
        g_dpi = gd ? gd(h) : 96; if (!g_dpi) g_dpi = 96;
        hStatus = mk(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 0, h, IDC_STATUS);
        hLblReg = mk(L"STATIC", L"UI font  -  choose the Regular .ttf (siblings in the same folder are detected automatically)", SS_LEFT, 0, h, IDC_LBL_REG);
        hEdReg = mk(L"EDIT", L"", ES_READONLY | ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, h, IDC_ED_REG);
        hBtnReg = mk(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 0, h, IDC_BTN_REG);
        hLblMono = mk(L"STATIC", L"Monospace font (optional)  -  replaces Consolas, Lucida Console, Cascadia; leave empty to keep them", SS_LEFT, 0, h, IDC_LBL_MONO);
        hEdMono = mk(L"EDIT", L"", ES_READONLY | ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, h, IDC_ED_MONO);
        hBtnMono = mk(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 0, h, IDC_BTN_MONO);
        hBtnMonoClr = mk(L"BUTTON", L"Clear", BS_PUSHBUTTON | WS_TABSTOP, 0, h, IDC_BTN_MONOCLR);
        hList = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP | WS_BORDER, 0, h, IDC_LIST);
        ListView_SetExtendedListViewStyle(hList, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        LVCOLUMNW col; memset(&col, 0, sizeof col); col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.cx = 100; col.pszText = L"Windows font style"; ListView_InsertColumn(hList, 0, &col);
        col.pszText = L"System file"; ListView_InsertColumn(hList, 1, &col);
        col.pszText = L"Replacement"; ListView_InsertColumn(hList, 2, &col);
        for (int i = 0; i < NSLOTS; i++) {
            LVITEMW it; memset(&it, 0, sizeof it); it.mask = LVIF_TEXT; it.iItem = i; it.pszText = (LPWSTR)SLOT[i].label;
            ListView_InsertItem(hList, &it);
            ListView_SetItemText(hList, i, 1, (LPWSTR)SLOT[i].file);
        }
        hHint = mk(L"STATIC", L"Double-click a row to pick a different font for that style. Press Delete to reset it to auto-detect.", SS_LEFT, 0, h, IDC_HINT);
        hPrev = mk(L"STATIC", L"", SS_LEFT | SS_CENTERIMAGE | SS_NOPREFIX, WS_EX_STATICEDGE, h, IDC_PREVIEW);
        hApply = mk(L"BUTTON", L"Apply font", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, h, IDC_APPLY);
        hRestore = mk(L"BUTTON", L"Restore original", BS_PUSHBUTTON | WS_TABSTOP, 0, h, IDC_RESTORE);
        hRestart = mk(L"BUTTON", L"Restart Windows", BS_PUSHBUTTON | WS_TABSTOP, 0, h, IDC_RESTART);
        hProg = mk(PROGRESS_CLASSW, L"", PBS_SMOOTH, 0, h, IDC_PROG);
        hLog = mk(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, WS_EX_CLIENTEDGE, h, IDC_LOG);
        make_fonts();
        EnumChildWindows(h, set_font_cb, (LPARAM)g_uiFont);
        update_preview(NULL, NULL);
        refresh_list(); refresh_status();
        EnableWindow(hRestart, FALSE);
        if (!is_admin()) { EnableWindow(hApply, FALSE); EnableWindow(hRestore, FALSE); }
        layout(h);
        log_w(L"%s %s ready. Backups and log: %s", APP_NAME, APP_VERSION, g_dataDir);
        return 0;
    }
    case WM_SIZE: if (hLog) layout(h); return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)l; mm->ptMinTrackSize.x = S(640); mm->ptMinTrackSize.y = S(700); return 0;
    }
    case WM_DPICHANGED: {
        g_dpi = HIWORD(w);
        RECT *r = (RECT *)l;
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        make_fonts(); EnumChildWindows(h, set_font_cb, (LPARAM)g_uiFont);
        layout(h);
        return 0;
    }
    case WM_COMMAND:
        if (g_busy) return 0;
        switch (LOWORD(w)) {
        case IDC_BTN_REG: on_choose_regular(h); break;
        case IDC_BTN_MONO: on_choose_mono(h); break;
        case IDC_BTN_MONOCLR: clear_mono(); SetWindowTextW(hEdMono, L""); refresh_list(); break;
        case IDC_APPLY: start_op(h, 0); break;
        case IDC_RESTORE: start_op(h, 1); break;
        case IDC_RESTART: do_restart(h); break;
        }
        return 0;
    case WM_NOTIFY: {
        NMHDR *nh = (NMHDR *)l;
        if (nh->idFrom == IDC_LIST && !g_busy) {
            if (nh->code == NM_DBLCLK) on_list_pick(h, ((NMITEMACTIVATE *)l)->iItem);
            else if (nh->code == LVN_KEYDOWN && ((NMLVKEYDOWN *)l)->wVKey == VK_DELETE) {
                int sel = ListView_GetNextItem(hList, -1, LVNI_SELECTED);
                if (sel >= 0) { reset_slot(sel); refresh_list(); }
            }
        }
        return 0;
    }
    case WM_APP_LOG: { wchar_t *t = (wchar_t *)l; if (t) { append_log(t); free(t); } return 0; }
    case WM_APP_PROGRESS: SendMessageW(hProg, PBM_SETPOS, w, 0); return 0;
    case WM_APP_DONE: {
        wchar_t *t = (wchar_t *)l;
        set_busy(0);
        refresh_status();
        if (t) {
            append_log(t);
            MessageBoxW(h, t, APP_NAME, (w ? MB_ICONINFORMATION : MB_ICONERROR) | MB_OK);
            free(t);
        }
        return 0;
    }
    case WM_CLOSE:
        if (g_busy) { MessageBoxW(h, L"An operation is still running. Please wait for it to finish.", APP_NAME, MB_ICONINFORMATION); return 0; }
        DestroyWindow(h); return 0;
    case WM_DESTROY:
        update_preview(NULL, NULL);
        if (g_uiFont) DeleteObject(g_uiFont);
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* ===================================================================== */
/* entry                                                                  */
/* ===================================================================== */
static void init_paths(void)
{
    GetModuleFileNameW(NULL, g_exeDir, MAX_PATH);
    wchar_t *s = wcsrchr(g_exeDir, L'\\'); if (s) *s = 0;
    join(g_dataDir, g_exeDir, L"UniversalFontChanger_data");
    join(g_backupDir, g_dataDir, L"backup");
    GetWindowsDirectoryW(g_winDir, MAX_PATH);
    GetSystemDirectoryW(g_sysDir, MAX_PATH);
    join(g_fontsDir, g_winDir, L"Fonts");
}

static int run_headless(int argc, wchar_t **argv)
{
    wchar_t msg[2048]; int ok = 0;
    if (argc >= 2 && _wcsicmp(argv[1], L"/restore") == 0) {
        ok = op_restore(msg, 2048);
    } else if (argc >= 3 && _wcsicmp(argv[1], L"/apply") == 0) {
        TtfInfo ti; char err[256]; wchar_t e[300];
        if (!set_regular(argv[2], &ti, err, sizeof err)) { u8_to_w(err, e, 300); log_w(L"Invalid font: %s", e); return 2; }
        if (argc >= 5 && _wcsicmp(argv[3], L"/mono") == 0 && !set_mono(argv[4], &ti, err, sizeof err)) {
            u8_to_w(err, e, 300); log_w(L"Invalid monospace font: %s", e); return 2;
        }
        ok = op_apply(msg, 2048);
    } else {
        return -1;
    }
    log_w(L"%s", msg);
    return ok ? 0 : 1;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    g_inst = inst;
    init_paths();

    int argc = 0; wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2) {
        int rc = run_headless(argc, argv);
        if (rc >= 0) { LocalFree(argv); return rc; }
    }
    if (argv) LocalFree(argv);

    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&ic);

    WNDCLASSEXW wc; memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc; wc.lpfnWndProc = wndproc; wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"UniversalFontChangerWnd";
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, APP_NAME L" " APP_VERSION, WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, 780, 780, NULL, NULL, inst, NULL);
    if (!g_hwnd) return 1;
    {   /* size for the monitor's DPI */
        RECT r; GetWindowRect(g_hwnd, &r);
        SetWindowPos(g_hwnd, NULL, r.left, r.top, S(780), S(780), SWP_NOZORDER | SWP_NOACTIVATE);
    }
    ShowWindow(g_hwnd, show); UpdateWindow(g_hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(g_hwnd, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    if (g_logFile != INVALID_HANDLE_VALUE) CloseHandle(g_logFile);
    return (int)msg.wParam;
}
