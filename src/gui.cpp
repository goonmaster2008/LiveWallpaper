// LiveWallpaper - modern configuration UI
//
// A single Direct2D window: video library with thumbnails on the left, preview
// and settings on the right. Thumbnails and metadata are decoded in a worker
// thread with Media Foundation and handed to the UI thread via WM_THUMB.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <commdlg.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <dxgiformat.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propidl.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <string>
#include <vector>

#include "gui.h"

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
static const wchar_t *GUI_CLASS = L"LiveWallpaperGuiWindow";
static const UINT WM_THUMB_READY = WM_APP + 40;

enum {
    ID_NONE = 0,
    ID_REFRESH = 1,
    ID_APPLY,
    ID_EXPLORER,
    ID_FOLDER,
    ID_ADD,
    ID_CLOSE,
    ID_MODE_FIT,
    ID_MODE_FILL,
    ID_MODE_STRETCH,
    ID_AUTO,
    ID_PAUSE,
    ID_ITEM = 1000
};

static const float PAD = 24.0f;
static const float HEADER_H = 96.0f;
static const float BOTTOM_H = 88.0f;
static const float RIGHT_W = 316.0f;
static const float GAP = 20.0f;
static const float CARD_H = 88.0f;
static const float CARD_GAP = 10.0f;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
namespace lwui {

static HWND       g_hwnd = nullptr;
static HINSTANCE  g_inst = nullptr;
static Host       g_host = {};
static bool       g_inited = false;
static bool       g_classReg = false;

static ID2D1Factory          *g_d2d = nullptr;
static IDWriteFactory        *g_dwrite = nullptr;
static ID2D1HwndRenderTarget *g_rt = nullptr;

static std::wstring g_logPath;
static std::wstring g_exeDir;
static std::wstring g_current;
static std::wstring g_libraryDir;
static int  g_mode = 0;
static int  g_paused = 0;
static int  g_autostart = 0;

struct Brushes {
    ID2D1SolidColorBrush *bg = nullptr;
    ID2D1SolidColorBrush *surface = nullptr;
    ID2D1SolidColorBrush *surfaceHover = nullptr;
    ID2D1SolidColorBrush *surfaceActive = nullptr;
    ID2D1SolidColorBrush *border = nullptr;
    ID2D1SolidColorBrush *borderStrong = nullptr;
    ID2D1SolidColorBrush *text = nullptr;
    ID2D1SolidColorBrush *muted = nullptr;
    ID2D1SolidColorBrush *muted2 = nullptr;
    ID2D1SolidColorBrush *accent = nullptr;
    ID2D1SolidColorBrush *accentHover = nullptr;
    ID2D1SolidColorBrush *accentBg = nullptr;
    ID2D1SolidColorBrush *white = nullptr;
    ID2D1SolidColorBrush *green = nullptr;
    ID2D1SolidColorBrush *greenBg = nullptr;
    ID2D1SolidColorBrush *amber = nullptr;
    ID2D1SolidColorBrush *amberBg = nullptr;
    ID2D1SolidColorBrush *black40 = nullptr;
    ID2D1SolidColorBrush *black70 = nullptr;
} g_b;

static IDWriteTextFormat *g_fTitle = nullptr;
static IDWriteTextFormat *g_fSub = nullptr;
static IDWriteTextFormat *g_fLabel = nullptr;
static IDWriteTextFormat *g_fCard = nullptr;
static IDWriteTextFormat *g_fMeta = nullptr;
static IDWriteTextFormat *g_fPrev = nullptr;
static IDWriteTextFormat *g_fPath = nullptr;
static IDWriteTextFormat *g_fBtn = nullptr;
static IDWriteTextFormat *g_fBadge = nullptr;
static IDWriteTextFormat *g_fIcon = nullptr;
static IDWriteTextFormat *g_fIconSm = nullptr;
static IDWriteTextFormat *g_fIconBig = nullptr;
static IDWriteTextFormat *g_fEmpty = nullptr;

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static void LogGui(const wchar_t *fmt, ...)
{
    if (g_logPath.empty()) return;
    FILE *f = _wfopen(g_logPath.c_str(), L"a");
    if (!f) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fwprintf(f, L"[%02d:%02d:%02d.%03d] [gui] ", st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fwprintf(f, L"\n");
    fclose(f);
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
static D2D1_COLOR_F Rgb(unsigned hex, float a = 1.0f)
{
    return D2D1::ColorF(((hex >> 16) & 0xFF) / 255.0f,
                        ((hex >> 8) & 0xFF) / 255.0f,
                        (hex & 0xFF) / 255.0f, a);
}

static std::wstring DirName(const std::wstring &path)
{
    size_t p = path.find_last_of(L"\\/");
    return (p == std::wstring::npos) ? std::wstring() : path.substr(0, p);
}

static std::wstring FileName(const std::wstring &path)
{
    size_t p = path.find_last_of(L"\\/");
    return (p == std::wstring::npos) ? path : path.substr(p + 1);
}

static std::wstring StripExt(const std::wstring &name)
{
    size_t p = name.find_last_of(L'.');
    return (p == std::wstring::npos) ? name : name.substr(0, p);
}

static bool SamePath(const std::wstring &a, const std::wstring &b)
{
    return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

static bool DirExists(const std::wstring &d)
{
    if (d.empty()) return false;
    DWORD a = GetFileAttributesW(d.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool IsVideoFile(const wchar_t *name)
{
    const wchar_t *ext = wcsrchr(name, L'.');
    if (!ext) return false;
    static const wchar_t *ex[] = {L".mp4", L".m4v", L".mkv", L".avi",
                                  L".wmv", L".webm", L".mov"};
    for (const wchar_t *e : ex)
        if (_wcsicmp(ext, e) == 0) return true;
    return false;
}

static std::wstring FormatDuration(LONGLONG hns)
{
    LONGLONG secs = hns > 0 ? hns / 10000000LL : 0;
    int h = (int)(secs / 3600);
    int m = (int)((secs % 3600) / 60);
    int s = (int)(secs % 60);
    wchar_t buf[32];
    if (h > 0) swprintf(buf, 32, L"%d:%02d:%02d", h, m, s);
    else       swprintf(buf, 32, L"%d:%02d", m, s);
    return buf;
}

static std::wstring FormatSize(unsigned long long bytes)
{
    if (bytes == 0) return L"";
    double mb = (double)bytes / (1024.0 * 1024.0);
    wchar_t buf[48];
    if (mb >= 1024.0) swprintf(buf, 48, L"%.1f GB", mb / 1024.0);
    else              swprintf(buf, 48, L"%.1f MB", mb);
    for (wchar_t *p = buf; *p; p++) if (*p == L'.') *p = L',';
    return buf;
}

static std::wstring FormatMeta(const struct Item &it);

// ---------------------------------------------------------------------------
// Data model
// ---------------------------------------------------------------------------
struct Item {
    std::wstring path;
    std::wstring name;
    int vw = 0, vh = 0;
    LONGLONG duration = 0;
    unsigned long long bytes = 0;
    std::vector<BYTE> pixels;       // top-down BGRA, thumbnail size
    int pw = 0, ph = 0;
    bool metaDone = false;
    bool failed = false;
    bool external = false;
    ID2D1Bitmap *bmp = nullptr;
    unsigned bmpGen = 0;
};

static std::vector<Item> g_items;
static int      g_selected = -1;
static int      g_scroll = 0;
static unsigned g_gen = 0;
static int      g_hot = ID_NONE;
static int      g_press = ID_NONE;
static bool     g_trackingLeave = false;

// Thumbnail worker
struct Job { int index; std::wstring path; unsigned gen; };
struct ThumbResult {
    unsigned gen = 0;
    int index = -1;
    bool ok = false;
    int vw = 0, vh = 0;
    LONGLONG duration = 0;
    unsigned long long bytes = 0;
    std::vector<BYTE> pixels;
    int pw = 0, ph = 0;
};

static std::deque<Job>   g_jobs;
static CRITICAL_SECTION  g_jobLock;
static bool              g_jobLockInit = false;
static HANDLE            g_jobEvent = nullptr;
static HANDLE            g_worker = nullptr;
static volatile LONG     g_workerStop = 0;

// ---------------------------------------------------------------------------
// Thumbnail decoding (worker thread)
// ---------------------------------------------------------------------------
static bool SetRgbType(IMFSourceReader *rd, int w, int h)
{
    IMFMediaType *t = nullptr;
    if (FAILED(MFCreateMediaType(&t))) return false;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    t->SetUINT64(MF_MT_FRAME_SIZE, ((UINT64)w << 32) | (UINT32)h);
    t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    HRESULT hr = rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                         nullptr, t);
    t->Release();
    return SUCCEEDED(hr);
}

// Decodes one representative frame into a small BGRA bitmap plus metadata.
static bool DecodeThumbnail(const std::wstring &path, ThumbResult *out)
{
    IMFAttributes *attrs = nullptr;
    if (FAILED(MFCreateAttributes(&attrs, 2))) return false;
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    IMFSourceReader *rd = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), attrs, &rd);
    attrs->Release();
    if (FAILED(hr) || !rd) {
        LogGui(L"thumb open failed 0x%08X '%ls'", hr, path.c_str());
        return false;
    }

    IMFSample *best = nullptr;
    IMFMediaType *cur = nullptr;
    IMFMediaBuffer *buf = nullptr;
    bool locked = false;
    bool ok = false;

    do {
        rd->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(rd->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                          TRUE))) break;

        UINT32 nw = 0, nh = 0;
        IMFMediaType *nat = nullptr;
        if (SUCCEEDED(rd->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                             0, &nat))) {
            UINT64 fs = 0;
            if (SUCCEEDED(nat->GetUINT64(MF_MT_FRAME_SIZE, &fs))) {
                nw = (UINT32)(fs >> 32);
                nh = (UINT32)(fs & 0xFFFFFFFF);
            }
            nat->Release();
        }
        if (!nw || !nh) break;
        out->vw = (int)nw;
        out->vh = (int)nh;

        PROPVARIANT pv; PropVariantInit(&pv);
        if (SUCCEEDED(rd->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE,
                                                   MF_PD_DURATION, &pv))) {
            if (pv.vt == VT_I8) out->duration = pv.hVal.QuadPart;
            PropVariantClear(&pv);
        }

        // Thumbnail target size: max 512 x 288, aspect preserved.
        int tw = 512;
        int th = (int)(512.0 * (double)nh / (double)nw + 0.5);
        if (th > 288) {
            th = 288;
            tw = (int)(288.0 * (double)nw / (double)nh + 0.5);
        }
        if (tw < 2) tw = 2;
        if (th < 2) th = 2;

        if (!SetRgbType(rd, tw, th)) {
            tw = (int)nw;
            th = (int)nh;
            if (!SetRgbType(rd, tw, th)) break;
        }

        // Pick a frame around the 0.5 s mark (or the first one for short clips).
        for (int i = 0; i < 90; i++) {
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            IMFSample *s = nullptr;
            hr = rd->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                &idx, &flags, &ts, &s);
            if (FAILED(hr)) break;
            if (s) {
                if (best) best->Release();
                best = s;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (ts >= 5000000LL) break;
        }
        if (!best) break;

        if (FAILED(rd->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                           &cur))) break;
        UINT64 fs = 0;
        if (FAILED(cur->GetUINT64(MF_MT_FRAME_SIZE, &fs))) break;
        int cw = (int)(fs >> 32);
        int ch = (int)(fs & 0xFFFFFFFF);
        if (cw <= 0 || ch <= 0) break;
        UINT32 ustride = 0;
        if (FAILED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &ustride)) || ustride == 0)
            ustride = (UINT32)cw * 4;
        INT32 stride = (INT32)ustride;

        if (FAILED(best->ConvertToContiguousBuffer(&buf)) || !buf) break;
        BYTE *data = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) break;
        locked = true;

        BITMAPINFO srcBmi;
        ZeroMemory(&srcBmi, sizeof(srcBmi));
        srcBmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        srcBmi.bmiHeader.biWidth = cw;
        srcBmi.bmiHeader.biHeight = (stride < 0) ? ch : -ch;
        srcBmi.bmiHeader.biPlanes = 1;
        srcBmi.bmiHeader.biBitCount = 32;
        srcBmi.bmiHeader.biCompression = BI_RGB;

        BITMAPINFO dstBmi;
        ZeroMemory(&dstBmi, sizeof(dstBmi));
        dstBmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        dstBmi.bmiHeader.biWidth = tw;
        dstBmi.bmiHeader.biHeight = -th;
        dstBmi.bmiHeader.biPlanes = 1;
        dstBmi.bmiHeader.biBitCount = 32;
        dstBmi.bmiHeader.biCompression = BI_RGB;

        void *bits = nullptr;
        HBITMAP hbm = CreateDIBSection(nullptr, &dstBmi, DIB_RGB_COLORS,
                                       &bits, nullptr, 0);
        if (hbm && bits) {
            HDC dc = CreateCompatibleDC(nullptr);
            if (dc) {
                HGDIOBJ old = SelectObject(dc, hbm);
                SetStretchBltMode(dc, HALFTONE);
                SetBrushOrgEx(dc, 0, 0, nullptr);
                int copied = StretchDIBits(dc, 0, 0, tw, th, 0, 0, cw, ch,
                                           data, &srcBmi, DIB_RGB_COLORS,
                                           SRCCOPY);
                SelectObject(dc, old);
                DeleteDC(dc);
                if (copied != (int)GDI_ERROR) {
                    out->pixels.assign((BYTE *)bits,
                        (BYTE *)bits + (size_t)tw * th * 4);
                    out->pw = tw;
                    out->ph = th;
                    out->ok = true;
                    ok = true;
                }
            }
            DeleteObject(hbm);
        }
    } while (false);

    if (locked && buf) buf->Unlock();
    if (buf) buf->Release();
    if (cur) cur->Release();
    if (best) best->Release();
    rd->Release();
    return ok;
}

static DWORD WINAPI WorkerProc(LPVOID)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        if (InterlockedCompareExchange(&g_workerStop, 1, 1) == 1) break;
        WaitForSingleObject(g_jobEvent, 250);
        for (;;) {
            if (InterlockedCompareExchange(&g_workerStop, 1, 1) == 1) break;
            Job job;
            EnterCriticalSection(&g_jobLock);
            if (g_jobs.empty()) {
                LeaveCriticalSection(&g_jobLock);
                break;
            }
            job = g_jobs.front();
            g_jobs.pop_front();
            LeaveCriticalSection(&g_jobLock);

            ThumbResult *res = new ThumbResult();
            res->gen = job.gen;
            res->index = job.index;
            WIN32_FILE_ATTRIBUTE_DATA fad;
            if (GetFileAttributesExW(job.path.c_str(), GetFileExInfoStandard, &fad)) {
                res->bytes = ((unsigned long long)fad.nFileSizeHigh << 32) |
                             fad.nFileSizeLow;
            }
            DecodeThumbnail(job.path, res);
            if (!g_hwnd || !PostMessageW(g_hwnd, WM_THUMB_READY, 0, (LPARAM)res))
                delete res;
        }
    }
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------------------
// Library
// ---------------------------------------------------------------------------
static std::wstring DefaultLibraryDir()
{
    if (!g_current.empty() && DirExists(DirName(g_current)))
        return DirName(g_current);
    wchar_t up[MAX_PATH] = {0};
    if (GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH)) {
        std::wstring v = std::wstring(up) + L"\\Videos";
        if (DirExists(v)) return v;
    }
    if (!g_exeDir.empty() && DirExists(g_exeDir + L"\\demo"))
        return g_exeDir + L"\\demo";
    return g_exeDir;
}

static int IndexOfPath(const std::wstring &p)
{
    for (size_t i = 0; i < g_items.size(); i++)
        if (SamePath(g_items[i].path, p)) return (int)i;
    return -1;
}

static void ReleaseItems()
{
    for (auto &it : g_items) {
        if (it.bmp) { it.bmp->Release(); it.bmp = nullptr; }
    }
    g_items.clear();
}

static void EnsureCurrentItem()
{
    if (g_current.empty() || IndexOfPath(g_current) >= 0) return;
    Item it;
    it.path = g_current;
    it.name = FileName(g_current);
    it.external = true;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(g_current.c_str(), GetFileExInfoStandard, &fad))
        it.bytes = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    g_items.insert(g_items.begin(), std::move(it));
}

static void QueueJob(int index)
{
    Job j;
    j.index = index;
    j.path = g_items[index].path;
    j.gen = g_gen;
    EnterCriticalSection(&g_jobLock);
    g_jobs.push_back(j);
    LeaveCriticalSection(&g_jobLock);
    if (g_jobEvent) SetEvent(g_jobEvent);
}

static void ScanLibrary()
{
    g_gen++;

    EnterCriticalSection(&g_jobLock);
    g_jobs.clear();
    LeaveCriticalSection(&g_jobLock);

    ReleaseItems();
    g_scroll = 0;

    std::wstring dir = g_libraryDir.empty() ? DefaultLibraryDir() : g_libraryDir;
    if (dir.empty()) dir = DefaultLibraryDir();
    g_libraryDir = dir;

    WIN32_FIND_DATAW fd;
    std::wstring pattern = dir + L"\\*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!IsVideoFile(fd.cFileName)) continue;
            Item it;
            it.path = dir + L"\\" + fd.cFileName;
            it.name = fd.cFileName;
            it.bytes = ((unsigned long long)fd.nFileSizeHigh << 32) |
                       fd.nFileSizeLow;
            g_items.push_back(std::move(it));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    std::sort(g_items.begin(), g_items.end(), [](const Item &a, const Item &b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    EnsureCurrentItem();

    int cur = IndexOfPath(g_current);
    g_selected = cur >= 0 ? cur : (g_items.empty() ? -1 : 0);

    for (size_t i = 0; i < g_items.size(); i++) QueueJob((int)i);
    LogGui(L"library '%ls' -> %d item(s), selected=%d", g_libraryDir.c_str(),
           (int)g_items.size(), g_selected);

    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------
struct Layout {
    float w = 0, h = 0;
    D2D1_RECT_F list = {};
    D2D1_RECT_F refresh = {};
    D2D1_RECT_F preview = {};
    D2D1_RECT_F apply = {};
    D2D1_RECT_F explorer = {};
    D2D1_RECT_F seg[3] = {};
    D2D1_RECT_F autoRow = {};
    D2D1_RECT_F pauseRow = {};
    D2D1_RECT_F folderChip = {};
    D2D1_RECT_F change = {};
    D2D1_RECT_F add = {};
    D2D1_RECT_F close = {};
    float cardStep = CARD_H + CARD_GAP;
    float rightX = 0, rightW = RIGHT_W;
};

static Layout ComputeLayout(float w, float h)
{
    Layout L;
    L.w = w;
    L.h = h;
    L.rightW = RIGHT_W;
    L.rightX = w - PAD - RIGHT_W;

    float leftW = w - PAD * 2 - RIGHT_W - GAP;
    if (leftW < 220) leftW = 220;
    L.list = D2D1::RectF(PAD, 126.0f, PAD + leftW, h - BOTTOM_H);
    L.refresh = D2D1::RectF(PAD + leftW - 30.0f, 90.0f,
                            PAD + leftW, 120.0f);

    L.preview = D2D1::RectF(L.rightX, 114.0f, L.rightX + RIGHT_W, 292.0f);
    L.apply = D2D1::RectF(L.rightX, 368.0f, L.rightX + RIGHT_W, 410.0f);
    L.explorer = D2D1::RectF(L.rightX, 418.0f, L.rightX + RIGHT_W, 450.0f);

    float segW = RIGHT_W / 3.0f;
    for (int i = 0; i < 3; i++) {
        L.seg[i] = D2D1::RectF(L.rightX + i * segW, 496.0f,
                               L.rightX + (i + 1) * segW, 530.0f);
    }
    L.autoRow = D2D1::RectF(L.rightX, 542.0f, L.rightX + RIGHT_W, 578.0f);
    L.pauseRow = D2D1::RectF(L.rightX, 584.0f, L.rightX + RIGHT_W, 620.0f);

    float buttonTop = h - 62.0f;
    L.close = D2D1::RectF(w - PAD - 104.0f, buttonTop, w - PAD, h - 26.0f);
    L.add = D2D1::RectF(L.close.left - 8.0f - 178.0f, buttonTop,
                        L.close.left - 8.0f, h - 26.0f);
    L.change = D2D1::RectF(L.add.left - 16.0f - 92.0f, buttonTop + 1.0f,
                           L.add.left - 16.0f, h - 27.0f);
    L.folderChip = D2D1::RectF(PAD, buttonTop, L.change.left - 12.0f, h - 26.0f);
    return L;
}

// ---------------------------------------------------------------------------
// Drawing helpers
// ---------------------------------------------------------------------------
static void Fill(ID2D1Brush *b, const D2D1_RECT_F &r)
{
    if (b) g_rt->FillRectangle(r, b);
}

static void RoundFill(ID2D1Brush *b, const D2D1_RECT_F &r, float rad)
{
    if (b) g_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), b);
}

static void RoundStroke(ID2D1Brush *b, const D2D1_RECT_F &r, float rad,
                        float width = 1.0f)
{
    if (b) g_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), b, width);
}

static void Text(const std::wstring &s, IDWriteTextFormat *fmt,
                 const D2D1_RECT_F &r, ID2D1Brush *brush,
                 DWRITE_TEXT_ALIGNMENT ha = DWRITE_TEXT_ALIGNMENT_LEADING,
                 bool vcenter = false, bool ellipsis = true,
                 DWRITE_WORD_WRAPPING wrap = DWRITE_WORD_WRAPPING_NO_WRAP)
{
    if (s.empty() || !fmt || !brush) return;
    float w = r.right - r.left;
    float h = r.bottom - r.top;
    if (w <= 1 || h <= 1) return;
    fmt->SetTextAlignment(ha);
    fmt->SetWordWrapping(wrap);
    IDWriteTextLayout *layout = nullptr;
    if (FAILED(g_dwrite->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt,
                                          w, h, &layout)))
        return;
    layout->SetWordWrapping(wrap);
    IDWriteInlineObject *sign = nullptr;
    if (ellipsis) {
        DWRITE_TRIMMING t = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        if (SUCCEEDED(g_dwrite->CreateEllipsisTrimmingSign(fmt, &sign)))
            layout->SetTrimming(&t, sign);
    }
    DWRITE_TEXT_METRICS m = {};
    layout->GetMetrics(&m);
    float y = r.top;
    if (vcenter) y = r.top + (h - m.height) * 0.5f;
    g_rt->DrawTextLayout(D2D1::Point2F(r.left, y), layout, brush,
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
    if (sign) sign->Release();
    layout->Release();
}

static void Icon(const wchar_t *glyph, const D2D1_RECT_F &r, ID2D1Brush *brush,
                 IDWriteTextFormat *fmt = nullptr)
{
    Text(glyph, fmt ? fmt : g_fIcon, r, brush, DWRITE_TEXT_ALIGNMENT_CENTER,
         true, false);
}

static void EnsureBitmap(Item &it)
{
    if (!g_rt || it.pixels.empty() || it.pw <= 0 || it.ph <= 0) return;
    if (it.bmp && it.bmpGen == g_gen) return;
    if (it.bmp) { it.bmp->Release(); it.bmp = nullptr; }
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    HRESULT hr = g_rt->CreateBitmap(D2D1::SizeU(it.pw, it.ph),
                                    it.pixels.data(), (UINT32)it.pw * 4,
                                    bp, &it.bmp);
    if (SUCCEEDED(hr)) it.bmpGen = g_gen;
}

static void DrawImageCover(Item &it, const D2D1_RECT_F &dst, float radius)
{
    EnsureBitmap(it);
    if (!it.bmp) {
        RoundFill(g_b.surfaceHover, dst, radius);
        D2D1_RECT_F ir = {dst.left, dst.top, dst.right, dst.bottom};
        Icon(L"\uE8B9", ir, g_b.muted2, g_fIconBig);
        return;
    }

    float dw = dst.right - dst.left;
    float dh = dst.bottom - dst.top;
    if (dw <= 1 || dh <= 1) return;
    float iw = (float)it.pw;
    float ih = (float)it.ph;
    float s = std::max(dw / iw, dh / ih);
    float sw = dw / s;
    float sh = dh / s;
    D2D1_RECT_F src = D2D1::RectF((iw - sw) * 0.5f, (ih - sh) * 0.5f,
                                  (iw + sw) * 0.5f, (ih + sh) * 0.5f);

    ID2D1RoundedRectangleGeometry *geo = nullptr;
    if (SUCCEEDED(g_d2d->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(dst, radius, radius), &geo)) && geo) {
        ID2D1Layer *layer = nullptr;
        if (SUCCEEDED(g_rt->CreateLayer(&layer)) && layer) {
            D2D1_LAYER_PARAMETERS lp =
                D2D1::LayerParameters(D2D1::InfiniteRect(), geo);
            g_rt->PushLayer(lp, layer);
            g_rt->DrawBitmap(it.bmp, dst, 1.0f,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
            g_rt->PopLayer();
            layer->Release();
        }
        geo->Release();
    } else {
        g_rt->DrawBitmap(it.bmp, dst, 1.0f,
                         D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
    }
}

static std::wstring FormatMeta(const Item &it)
{
    std::wstring meta;
    if (it.vw > 0 && it.vh > 0) {
        wchar_t buf[64];
        swprintf(buf, 64, L"%d × %d", it.vw, it.vh);
        meta = buf;
    }
    std::wstring dur = FormatDuration(it.duration);
    if (!dur.empty()) {
        if (!meta.empty()) meta += L"  ·  ";
        meta += dur;
    }
    std::wstring size = FormatSize(it.bytes);
    if (!size.empty()) {
        if (!meta.empty()) meta += L"  ·  ";
        meta += size;
    }
    return meta;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------
static bool ItemRect(int i, const Layout &L, D2D1_RECT_F *r)
{
    if (i < 0 || i >= (int)g_items.size()) return false;
    float y = L.list.top + (float)i * L.cardStep - (float)g_scroll;
    *r = D2D1::RectF(L.list.left, y, L.list.right, y + CARD_H);
    return r->bottom > L.list.top && r->top < L.list.bottom;
}

static void DrawCard(int index, const Layout &L, bool selected, bool hovered)
{
    Item &it = g_items[index];
    D2D1_RECT_F r;
    if (!ItemRect(index, L, &r)) return;

    bool active = SamePath(it.path, g_current);

    RoundFill(hovered ? g_b.surfaceHover : g_b.surface, r, 12.0f);
    if (selected) RoundStroke(g_b.accent, r, 12.0f, 1.6f);
    else          RoundStroke(g_b.border, r, 12.0f, 1.0f);

    D2D1_RECT_F thumb = D2D1::RectF(r.left + 10.0f, r.top + 10.0f,
                                    r.left + 130.0f, r.top + 78.0f);
    if (!it.pixels.empty()) DrawImageCover(it, thumb, 7.0f);
    else {
        RoundFill(g_b.surfaceHover, thumb, 7.0f);
    }

    float tx = r.left + 142.0f;
    float rightLimit = r.right - 12.0f;
    if (active) rightLimit -= 66.0f;

    Text(StripExt(it.name), g_fCard,
         D2D1::RectF(tx, r.top + 12.0f, rightLimit, r.top + 34.0f),
         g_b.text);

    std::wstring meta = FormatMeta(it);
    if (meta.empty()) meta = it.external ? L"Externes Video" : L"Wird geladen…";
    Text(meta, g_fMeta,
         D2D1::RectF(tx, r.top + 38.0f, rightLimit, r.top + 58.0f),
         g_b.muted);

    if (it.metaDone && it.failed) {
        Text(L"Vorschau nicht verfügbar", g_fMeta,
             D2D1::RectF(tx, r.top + 60.0f, rightLimit, r.top + 78.0f),
             g_b.muted2);
    }

    if (active) {
        D2D1_RECT_F badge = D2D1::RectF(r.right - 76.0f, r.top + 12.0f,
                                        r.right - 12.0f, r.top + 34.0f);
        RoundFill(g_b.accentBg, badge, 11.0f);
        Text(L"AKTIV", g_fBadge, badge, g_b.accent,
             DWRITE_TEXT_ALIGNMENT_CENTER, true, false);
    }
}

static void DrawScrollbar(const Layout &L)
{
    float viewH = L.list.bottom - L.list.top;
    float contentH = (float)g_items.size() * L.cardStep;
    if (contentH <= viewH + 1) return;

    float trackX = L.list.right - 3.0f;
    float thumbH = std::max(28.0f, viewH * viewH / contentH);
    float maxScroll = contentH - viewH;
    float t = maxScroll > 0 ? (float)g_scroll / maxScroll : 0.0f;
    float y = L.list.top + t * (viewH - thumbH);
    D2D1_RECT_F thumb = D2D1::RectF(trackX - 2.0f, y, trackX + 2.0f, y + thumbH);
    RoundFill(g_b.borderStrong, thumb, 2.0f);
}

static void DrawToggle(const D2D1_RECT_F &r, const wchar_t *label, bool on,
                       bool hovered)
{
    Text(label, g_fCard,
         D2D1::RectF(r.left, r.top, r.right - 56.0f, r.bottom),
         on ? g_b.text : g_b.muted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    float sw = 42.0f, sh = 24.0f;
    float sx = r.right - sw;
    float sy = r.top + ((r.bottom - r.top) - sh) * 0.5f;
    D2D1_RECT_F track = D2D1::RectF(sx, sy, sx + sw, sy + sh);
    RoundFill(on ? (hovered ? g_b.accentHover : g_b.accent) : g_b.borderStrong,
              track, sh * 0.5f);
    float knob = sh - 6.0f;
    float kx = on ? (sx + sw - knob - 3.0f) : (sx + 3.0f);
    D2D1_ELLIPSE e = D2D1::Ellipse(D2D1::Point2F(kx + knob * 0.5f,
                                                 sy + sh * 0.5f),
                                   knob * 0.5f, knob * 0.5f);
    g_rt->FillEllipse(e, g_b.white);
}

static void DrawButton(const D2D1_RECT_F &r, const wchar_t *label,
                       const wchar_t *glyph, bool primary, bool hovered,
                       bool enabled = true)
{
    if (primary) {
        RoundFill(enabled ? (hovered ? g_b.accentHover : g_b.accent)
                          : g_b.surfaceHover, r, 10.0f);
    } else {
        RoundFill(hovered ? g_b.surfaceHover : g_b.surface, r, 10.0f);
        RoundStroke(g_b.border, r, 10.0f, 1.0f);
    }

    ID2D1Brush *fg = primary ? g_b.white : (enabled ? g_b.text : g_b.muted2);
    float h = r.bottom - r.top;
    if (glyph) {
        D2D1_RECT_F ir = D2D1::RectF(r.left + 14.0f, r.top,
                                     r.left + 34.0f, r.bottom);
        Icon(glyph, ir, fg, g_fIconSm);
        Text(label, g_fBtn,
             D2D1::RectF(r.left + 38.0f, r.top, r.right - 12.0f, r.bottom),
             fg, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    } else {
        Text(label, g_fBtn, r, fg, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    }
    (void)h;
}

static void DrawHeader(const Layout &L)
{
    D2D1_RECT_F iconBox = D2D1::RectF(PAD, 26.0f, PAD + 44.0f, 70.0f);
    RoundFill(g_b.accent, iconBox, 12.0f);
    Icon(L"\uE768", iconBox, g_b.white, g_fIconBig);

    Text(L"Live Wallpaper", g_fTitle,
         D2D1::RectF(PAD + 58.0f, 22.0f, L.w - 200.0f, 50.0f), g_b.text,
         DWRITE_TEXT_ALIGNMENT_LEADING, true);
    Text(L"Wähle ein Video für deinen Desktop", g_fSub,
         D2D1::RectF(PAD + 58.0f, 50.0f, L.w - 200.0f, 70.0f), g_b.muted,
         DWRITE_TEXT_ALIGNMENT_LEADING, true);

    const wchar_t *status = g_current.empty() ? L"Kein Video" :
                            (g_paused ? L"Pausiert" : L"Läuft");
    ID2D1Brush *dot = g_current.empty() ? g_b.muted :
                      (g_paused ? g_b.amber : g_b.green);
    ID2D1Brush *pill = g_current.empty() ? g_b.surface :
                       (g_paused ? g_b.amberBg : g_b.greenBg);
    D2D1_RECT_F pr = D2D1::RectF(L.w - PAD - 112.0f, 32.0f,
                                 L.w - PAD, 62.0f);
    RoundFill(pill, pr, 15.0f);
    D2D1_ELLIPSE e = D2D1::Ellipse(D2D1::Point2F(pr.left + 20.0f, 47.0f),
                                   4.5f, 4.5f);
    g_rt->FillEllipse(e, dot);
    Text(status, g_fSub,
         D2D1::RectF(pr.left + 32.0f, pr.top, pr.right - 10.0f, pr.bottom),
         dot, DWRITE_TEXT_ALIGNMENT_LEADING, true);
}

static void DrawEmptyState(const Layout &L)
{
    D2D1_RECT_F r = L.list;
    float cy = r.top + 80.0f;
    D2D1_RECT_F ir = D2D1::RectF(r.left, cy, r.right, cy + 48.0f);
    Icon(L"\uE714", ir, g_b.muted2, g_fIconBig);
    Text(L"Keine Videos gefunden", g_fEmpty,
         D2D1::RectF(r.left, cy + 56.0f, r.right, cy + 82.0f), g_b.text,
         DWRITE_TEXT_ALIGNMENT_CENTER, true);
    Text(L"Wähle unten einen anderen Ordner oder füge ein Video hinzu.",
         g_fSub, D2D1::RectF(r.left, cy + 84.0f, r.right, cy + 106.0f),
         g_b.muted, DWRITE_TEXT_ALIGNMENT_CENTER, true);
}

static void DrawRightPanel(const Layout &L)
{
    Text(L"VORSCHAU", g_fLabel,
         D2D1::RectF(L.rightX, 96.0f, L.rightX + L.rightW, 112.0f),
         g_b.muted2, DWRITE_TEXT_ALIGNMENT_LEADING, true, false);

    Item *sel = (g_selected >= 0 && g_selected < (int)g_items.size())
                    ? &g_items[g_selected] : nullptr;

    if (sel) DrawImageCover(*sel, L.preview, 12.0f);
    else {
        RoundFill(g_b.surface, L.preview, 12.0f);
        RoundStroke(g_b.border, L.preview, 12.0f, 1.0f);
        Icon(L"\uE8B9", L.preview, g_b.muted2, g_fIconBig);
    }
    if (sel && sel->vw > 0 && sel->vh > 0) {
        wchar_t buf[48];
        swprintf(buf, 48, L"%d × %d", sel->vw, sel->vh);
        float bw = 96.0f, bh = 24.0f;
        D2D1_RECT_F badge = D2D1::RectF(L.preview.right - bw - 10.0f,
                                        L.preview.bottom - bh - 10.0f,
                                        L.preview.right - 10.0f,
                                        L.preview.bottom - 10.0f);
        RoundFill(g_b.black70, badge, 6.0f);
        Text(buf, g_fBadge, badge, g_b.white,
             DWRITE_TEXT_ALIGNMENT_CENTER, true, false);
    }

    std::wstring title = sel ? StripExt(sel->name) : L"Kein Video ausgewählt";
    Text(title, g_fPrev,
         D2D1::RectF(L.rightX, 302.0f, L.rightX + L.rightW, 324.0f), g_b.text);
    Text(sel ? FormatMeta(*sel) : L"", g_fMeta,
         D2D1::RectF(L.rightX, 326.0f, L.rightX + L.rightW, 344.0f), g_b.muted);
    Text(sel ? sel->path : L"", g_fPath,
         D2D1::RectF(L.rightX, 346.0f, L.rightX + L.rightW, 362.0f),
         g_b.muted2);

    bool isActive = sel && SamePath(sel->path, g_current);
    if (isActive) {
        RoundFill(g_b.surfaceHover, L.apply, 10.0f);
        RoundStroke(g_b.borderStrong, L.apply, 10.0f, 1.0f);
        Icon(L"\uE73E", D2D1::RectF(L.apply.left + 14.0f, L.apply.top,
                                    L.apply.left + 34.0f, L.apply.bottom),
             g_b.green, g_fIconSm);
        Text(L"Wallpaper aktiv", g_fBtn,
             D2D1::RectF(L.apply.left + 38.0f, L.apply.top,
                         L.apply.right - 12.0f, L.apply.bottom),
             g_b.text, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    } else {
        DrawButton(L.apply, L"Als Wallpaper setzen", L"\uE768", true,
                   g_hot == ID_APPLY, sel != nullptr);
    }

    DrawButton(L.explorer, L"Im Explorer anzeigen", L"\uE8B7", false,
               g_hot == ID_EXPLORER, sel != nullptr);

    Text(L"DARSTELLUNG", g_fLabel,
         D2D1::RectF(L.rightX, 476.0f, L.rightX + L.rightW, 492.0f),
         g_b.muted2, DWRITE_TEXT_ALIGNMENT_LEADING, true, false);

    const wchar_t *labels[3] = {L"Einpassen", L"Füllen", L"Strecken"};
    for (int i = 0; i < 3; i++) {
        bool on = (g_mode == i);
        bool hover = (g_hot == ID_MODE_FIT + i);
        RoundFill(on ? g_b.accent : (hover ? g_b.surfaceHover : g_b.surface),
                  L.seg[i], 8.0f);
        if (!on) RoundStroke(g_b.border, L.seg[i], 8.0f, 1.0f);
        Text(labels[i], g_fMeta, L.seg[i], on ? g_b.white : g_b.muted,
             DWRITE_TEXT_ALIGNMENT_CENTER, true);
    }

    DrawToggle(L.autoRow, L"Mit Windows starten", g_autostart != 0,
               g_hot == ID_AUTO);
    DrawToggle(L.pauseRow, L"Wiedergabe pausiert", g_paused != 0,
               g_hot == ID_PAUSE);
}

static void DrawFooter(const Layout &L)
{
    Fill(g_b.border, D2D1::RectF(PAD, L.h - BOTTOM_H, L.w - PAD,
                                 L.h - BOTTOM_H + 1.0f));

    Icon(L"\uE8B7", D2D1::RectF(L.folderChip.left, L.folderChip.top,
                                L.folderChip.left + 22.0f,
                                L.folderChip.bottom),
         g_b.muted, g_fIcon);

    std::wstring dir = g_libraryDir;
    Text(L"VIDEOORDNER  ", g_fLabel,
         D2D1::RectF(L.folderChip.left + 26.0f, L.folderChip.top,
                     L.folderChip.left + 26.0f + 100.0f, L.folderChip.bottom),
         g_b.muted2, DWRITE_TEXT_ALIGNMENT_LEADING, true, false);
    Text(dir, g_fPath,
         D2D1::RectF(L.folderChip.left + 126.0f, L.folderChip.top,
                     L.folderChip.right, L.folderChip.bottom),
         g_b.muted, DWRITE_TEXT_ALIGNMENT_LEADING, true);

    DrawButton(L.change, L"Ändern…", nullptr, false, g_hot == ID_FOLDER);
    DrawButton(L.add, L"Video hinzufügen…", L"\uE710", false, g_hot == ID_ADD);
    DrawButton(L.close, L"Schließen", nullptr, false, g_hot == ID_CLOSE);
}

static void DiscardDeviceResources();

static void Paint()
{
    if (!g_rt) return;
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    g_rt->Clear(Rgb(0x141519));

    D2D1_SIZE_F size = g_rt->GetSize();
    Layout L = ComputeLayout(size.width, size.height);

    DrawHeader(L);

    Text(L"VIDEOS", g_fLabel,
         D2D1::RectF(PAD, 96.0f, PAD + 120.0f, 112.0f), g_b.muted2,
         DWRITE_TEXT_ALIGNMENT_LEADING, true, false);
    wchar_t count[64];
    swprintf(count, 64, L"%d Video%s", (int)g_items.size(),
             g_items.size() == 1 ? L"" : L"s");
    Text(count, g_fSub,
         D2D1::RectF(PAD + 66.0f, 96.0f, PAD + 240.0f, 112.0f), g_b.muted,
         DWRITE_TEXT_ALIGNMENT_LEADING, true);

    bool refreshHot = (g_hot == ID_REFRESH);
    RoundFill(refreshHot ? g_b.surfaceHover : g_b.surface, L.refresh, 8.0f);
    Icon(L"\uE72C", L.refresh, refreshHot ? g_b.text : g_b.muted, g_fIconSm);

    if (g_items.empty()) {
        DrawEmptyState(L);
    } else {
        g_rt->PushAxisAlignedClip(L.list, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        int first = (int)(g_scroll / L.cardStep);
        int last = (int)((g_scroll + (L.list.bottom - L.list.top)) / L.cardStep) + 2;
        if (first < 0) first = 0;
        if (last > (int)g_items.size()) last = (int)g_items.size();
        for (int i = first; i < last; i++) {
            bool selected = (i == g_selected);
            bool hovered = (g_hot == ID_ITEM + i);
            DrawCard(i, L, selected, hovered);
        }
        g_rt->PopAxisAlignedClip();
        DrawScrollbar(L);
    }

    DrawRightPanel(L);
    DrawFooter(L);

    HRESULT hr = g_rt->EndDraw();
    if (hr == (HRESULT)D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
        InvalidateRect(g_hwnd, nullptr, FALSE);
    }
}

// ---------------------------------------------------------------------------
// Device resources
// ---------------------------------------------------------------------------
static void DiscardDeviceResources()
{
    for (auto &it : g_items) {
        if (it.bmp) { it.bmp->Release(); it.bmp = nullptr; }
        it.bmpGen = 0;
    }
    g_gen++;
    // Force re-creation through the brush set.
    struct Brushes *b = &g_b;
    ID2D1SolidColorBrush **slots[] = {
        &b->bg, &b->surface, &b->surfaceHover, &b->surfaceActive,
        &b->border, &b->borderStrong, &b->text, &b->muted, &b->muted2,
        &b->accent, &b->accentHover, &b->accentBg, &b->white, &b->green,
        &b->greenBg, &b->amber, &b->amberBg, &b->black40, &b->black70
    };
    for (auto **p : slots) {
        if (*p) { (*p)->Release(); *p = nullptr; }
    }
    if (g_rt) { g_rt->Release(); g_rt = nullptr; }
}

static bool CreateBrushes()
{
    struct Def { ID2D1SolidColorBrush **slot; D2D1_COLOR_F color; };
    Def defs[] = {
        {&g_b.bg,           Rgb(0x141519)},
        {&g_b.surface,      Rgb(0x1D1F24)},
        {&g_b.surfaceHover, Rgb(0x262A31)},
        {&g_b.surfaceActive,Rgb(0x20232A)},
        {&g_b.border,       Rgb(0x2A2E36)},
        {&g_b.borderStrong, Rgb(0x3A404B)},
        {&g_b.text,         Rgb(0xF2F4F8)},
        {&g_b.muted,        Rgb(0x98A0AC)},
        {&g_b.muted2,       Rgb(0x6E7683)},
        {&g_b.accent,       Rgb(0x6C7CFF)},
        {&g_b.accentHover,  Rgb(0x7D8BFF)},
        {&g_b.accentBg,     Rgb(0x6C7CFF, 0.16f)},
        {&g_b.white,        Rgb(0xFFFFFF)},
        {&g_b.green,        Rgb(0x43D17C)},
        {&g_b.greenBg,      Rgb(0x43D17C, 0.13f)},
        {&g_b.amber,        Rgb(0xFFC24B)},
        {&g_b.amberBg,      Rgb(0xFFC24B, 0.13f)},
        {&g_b.black40,      Rgb(0x000000, 0.40f)},
        {&g_b.black70,      Rgb(0x000000, 0.68f)},
    };
    for (auto &d : defs) {
        if (FAILED(g_rt->CreateSolidColorBrush(d.color, d.slot)))
            return false;
    }
    return true;
}

static bool CreateDeviceResources()
{
    if (g_rt) return true;
    if (!g_d2d) return false;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    D2D1_SIZE_U size = D2D1::SizeU((UINT32)std::max<LONG>(1, rc.right),
                                   (UINT32)std::max<LONG>(1, rc.bottom));
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN),
        96.0f, 96.0f);
    HRESULT hr = g_d2d->CreateHwndRenderTarget(
        props, D2D1::HwndRenderTargetProperties(g_hwnd, size), &g_rt);
    if (FAILED(hr)) {
        LogGui(L"CreateHwndRenderTarget failed 0x%08X", hr);
        g_rt = nullptr;
        return false;
    }
    g_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    if (!CreateBrushes()) {
        DiscardDeviceResources();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------
static void EnsureSelectionVisible(const Layout &L)
{
    if (g_selected < 0) return;
    float viewH = L.list.bottom - L.list.top;
    float top = (float)g_selected * L.cardStep;
    float bottom = top + CARD_H;
    if (top < (float)g_scroll) g_scroll = (int)top;
    else if (bottom > (float)g_scroll + viewH) g_scroll = (int)(bottom - viewH);
    if (g_scroll < 0) g_scroll = 0;
}

static void ClampScroll(const Layout &L)
{
    float content = (float)g_items.size() * L.cardStep;
    float view = L.list.bottom - L.list.top;
    int maxScroll = (int)std::max(0.0f, content - view);
    if (g_scroll > maxScroll) g_scroll = maxScroll;
    if (g_scroll < 0) g_scroll = 0;
}

static void ApplySelected()
{
    if (g_selected < 0 || g_selected >= (int)g_items.size()) return;
    const std::wstring path = g_items[g_selected].path;
    g_current = path;
    if (g_host.applyVideo) g_host.applyVideo(path.c_str());
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void RevealSelected()
{
    if (g_selected < 0 || g_selected >= (int)g_items.size()) return;
    std::wstring args = L"/select,\"" + g_items[g_selected].path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(),
                  nullptr, SW_SHOWNORMAL);
}

static void PickFolder()
{
    IFileOpenDialog *dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg));
    if (FAILED(hr) || !dlg) {
        LogGui(L"folder picker failed 0x%08X", hr);
        return;
    }
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM |
                    FOS_PATHMUSTEXIST);
    if (SUCCEEDED(dlg->Show(g_hwnd))) {
        IShellItem *item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                g_libraryDir = p;
                CoTaskMemFree(p);
                ScanLibrary();
                if (g_host.setLibraryDir)
                    g_host.setLibraryDir(g_libraryDir.c_str());
            }
            item->Release();
        }
    }
    dlg->Release();
}

static void AddVideo()
{
    wchar_t file[MAX_PATH * 4] = {0};
    if (!g_libraryDir.empty()) {
        wcsncpy(file, g_libraryDir.c_str(), MAX_PATH * 4 - 1);
    }
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter =
        L"Videos (*.mp4;*.mkv;*.avi;*.wmv;*.webm;*.mov)\0"
        L"*.mp4;*.mkv;*.avi;*.wmv;*.webm;*.mov\0"
        L"MP4-Videos (*.mp4)\0*.mp4\0All files (*.*)\0*.*\0\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH * 4;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    ofn.lpstrTitle = L"Video als Live Wallpaper wählen";
    if (!GetOpenFileNameW(&ofn)) return;

    g_current = file;
    if (g_host.applyVideo) g_host.applyVideo(file);
    int idx = IndexOfPath(file);
    if (idx < 0) {
        // Keep the new video visible even if it lives outside the library.
        EnsureCurrentItem();
        idx = IndexOfPath(file);
        if (idx >= 0) QueueJob(idx);
    }
    g_selected = idx;
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void Activate(int id)
{
    if (id >= ID_ITEM) {
        int index = id - ID_ITEM;
        if (index >= 0 && index < (int)g_items.size()) {
            g_selected = index;
            if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
        }
        return;
    }
    switch (id) {
    case ID_APPLY:    ApplySelected(); break;
    case ID_EXPLORER: RevealSelected(); break;
    case ID_FOLDER:   PickFolder(); break;
    case ID_ADD:      AddVideo(); break;
    case ID_CLOSE:    ShowWindow(g_hwnd, SW_HIDE); break;
    case ID_REFRESH:  ScanLibrary(); break;
    case ID_MODE_FIT:
    case ID_MODE_FILL:
    case ID_MODE_STRETCH: {
        int m = id - ID_MODE_FIT;
        if (m != g_mode) {
            g_mode = m;
            if (g_host.setMode) g_host.setMode(m);
            if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
        }
        break;
    }
    case ID_AUTO:
        g_autostart = !g_autostart;
        if (g_host.setAutostart) g_host.setAutostart(g_autostart);
        if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
        break;
    case ID_PAUSE:
        g_paused = !g_paused;
        if (g_host.setPaused) g_host.setPaused(g_paused);
        if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
        break;
    default:
        break;
    }
}

static int HitTest(int x, int y)
{
    if (!g_hwnd) return ID_NONE;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    Layout L = ComputeLayout((float)rc.right, (float)rc.bottom);

    auto inside = [&](const D2D1_RECT_F &r) {
        return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
    };

    if (inside(L.refresh)) return ID_REFRESH;
    if (inside(L.apply)) return ID_APPLY;
    if (inside(L.explorer)) return ID_EXPLORER;
    for (int i = 0; i < 3; i++)
        if (inside(L.seg[i])) return ID_MODE_FIT + i;
    if (inside(L.autoRow)) return ID_AUTO;
    if (inside(L.pauseRow)) return ID_PAUSE;
    if (inside(L.change)) return ID_FOLDER;
    if (inside(L.add)) return ID_ADD;
    if (inside(L.close)) return ID_CLOSE;

    if (inside(L.list)) {
        for (int i = 0; i < (int)g_items.size(); i++) {
            D2D1_RECT_F r;
            if (!ItemRect(i, L, &r)) continue;
            if (inside(r)) return ID_ITEM + i;
        }
    }
    return ID_NONE;
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
static LRESULT CALLBACK GuiWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        g_hwnd = h;
        CreateDeviceResources();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        if (CreateDeviceResources()) Paint();
        EndPaint(h, &ps);
        return 0;
    }

    case WM_SIZE:
        if (g_rt) {
            RECT rc;
            GetClientRect(h, &rc);
            g_rt->Resize(D2D1::SizeU((UINT32)std::max<LONG>(1, rc.right),
                                     (UINT32)std::max<LONG>(1, rc.bottom)));
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;

    case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lp;
        mmi->ptMinTrackSize.x = 1000;
        mmi->ptMinTrackSize.y = 720;
        return 0;
    }

    case WM_MOUSEMOVE: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        int hot = HitTest(x, y);
        if (hot != g_hot) {
            g_hot = hot;
            InvalidateRect(h, nullptr, FALSE);
        }
        if (!g_trackingLeave) {
            TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, h, 0};
            if (TrackMouseEvent(&tme)) g_trackingLeave = true;
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        g_trackingLeave = false;
        if (g_hot != ID_NONE) {
            g_hot = ID_NONE;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(h, &p);
            int id = HitTest(p.x, p.y);
            SetCursor(LoadCursorW(nullptr, id ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;

    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        g_press = HitTest(x, y);
        if (g_press) {
            SetCapture(h);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        int id = HitTest(x, y);
        if (GetCapture() == h) ReleaseCapture();
        int pressed = g_press;
        g_press = ID_NONE;
        if (pressed && pressed == id) Activate(id);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        int id = HitTest(x, y);
        if (id >= ID_ITEM) {
            g_selected = id - ID_ITEM;
            ApplySelected();
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        RECT rc;
        GetClientRect(h, &rc);
        Layout L = ComputeLayout((float)rc.right, (float)rc.bottom);
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(h, &p);
        if (p.x >= L.list.left && p.x < L.list.right &&
            p.y >= L.list.top && p.y < L.list.bottom) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            g_scroll -= (delta / WHEEL_DELTA) * 98;
            ClampScroll(L);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }

    case WM_KEYDOWN: {
        RECT rc;
        GetClientRect(h, &rc);
        Layout L = ComputeLayout((float)rc.right, (float)rc.bottom);
        if (wp == VK_ESCAPE) { ShowWindow(h, SW_HIDE); return 0; }
        if (wp == VK_RETURN) { ApplySelected(); return 0; }
        if (wp == VK_SPACE) { Activate(ID_PAUSE); return 0; }
        if (wp == VK_DOWN && g_selected + 1 < (int)g_items.size()) {
            g_selected++;
            EnsureSelectionVisible(L);
            InvalidateRect(h, nullptr, FALSE);
        }
        if (wp == VK_UP && g_selected > 0) {
            g_selected--;
            EnsureSelectionVisible(L);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }

    case WM_THUMB_READY: {
        ThumbResult *res = (ThumbResult *)lp;
        if (res) {
            if (res->gen == g_gen && res->index >= 0 &&
                res->index < (int)g_items.size()) {
                Item &it = g_items[res->index];
                it.vw = res->vw;
                it.vh = res->vh;
                it.duration = res->duration;
                if (res->bytes) it.bytes = res->bytes;
                it.pixels = std::move(res->pixels);
                it.pw = res->pw;
                it.ph = res->ph;
                it.metaDone = true;
                it.failed = !res->ok;
                InvalidateRect(h, nullptr, FALSE);
            }
            delete res;
        }
        return 0;
    }

    case WM_CLOSE:
        ShowWindow(h, SW_HIDE);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Text formats / init
// ---------------------------------------------------------------------------
static bool MakeFormat(const wchar_t *family, DWRITE_FONT_WEIGHT weight,
                       float size, IDWriteTextFormat **out)
{
    return SUCCEEDED(g_dwrite->CreateTextFormat(
        family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, size, L"de-de", out));
}

static bool CreateTextFormats()
{
    if (!MakeFormat(L"Segoe UI", (DWRITE_FONT_WEIGHT)600, 21.0f, &g_fTitle)) return false;
    if (!MakeFormat(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 12.5f, &g_fSub)) return false;
    if (!MakeFormat(L"Segoe UI", (DWRITE_FONT_WEIGHT)600, 10.5f, &g_fLabel)) return false;
    if (!MakeFormat(L"Segoe UI", (DWRITE_FONT_WEIGHT)600, 13.5f, &g_fCard)) return false;
    if (!MakeFormat(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.5f, &g_fMeta)) return false;
    if (!MakeFormat(L"Segoe UI", (DWRITE_FONT_WEIGHT)600, 15.0f, &g_fPrev)) return false;
    if (!MakeFormat(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, &g_fPath)) return false;
    if (!MakeFormat(L"Segoe UI", (DWRITE_FONT_WEIGHT)600, 13.0f, &g_fBtn)) return false;
    if (!MakeFormat(L"Segoe UI", (DWRITE_FONT_WEIGHT)700, 10.0f, &g_fBadge)) return false;
    if (!MakeFormat(L"Segoe MDL2 Assets", DWRITE_FONT_WEIGHT_NORMAL, 15.0f, &g_fIcon)) return false;
    if (!MakeFormat(L"Segoe MDL2 Assets", DWRITE_FONT_WEIGHT_NORMAL, 12.0f, &g_fIconSm)) return false;
    if (!MakeFormat(L"Segoe MDL2 Assets", DWRITE_FONT_WEIGHT_NORMAL, 34.0f, &g_fIconBig)) return false;
    if (!MakeFormat(L"Segoe UI", (DWRITE_FONT_WEIGHT)600, 14.0f, &g_fEmpty)) return false;
    return true;
}

bool Init(HINSTANCE inst, const Host &host)
{
    g_inst = inst;
    g_host = host;
    if (host.exeDir) {
        g_exeDir = host.exeDir();
        if (!g_exeDir.empty()) g_logPath = g_exeDir + L"\\LiveWallpaper.log";
    }

    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d);
    if (FAILED(hr) || !g_d2d) {
        LogGui(L"D2D1CreateFactory failed 0x%08X", hr);
        return false;
    }
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                             __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown **>(&g_dwrite));
    if (FAILED(hr) || !g_dwrite) {
        LogGui(L"DWriteCreateFactory failed 0x%08X", hr);
        return false;
    }
    if (!CreateTextFormats()) {
        LogGui(L"CreateTextFormat failed");
        return false;
    }

    InitializeCriticalSection(&g_jobLock);
    g_jobLockInit = true;
    g_jobEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_worker = CreateThread(nullptr, 0, WorkerProc, nullptr, 0, nullptr);

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = GuiWndProc;
    wc.hInstance = inst;
    wc.lpszClassName = GUI_CLASS;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = nullptr;
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    if (!RegisterClassW(&wc)) {
        LogGui(L"RegisterClass failed %lu", GetLastError());
        return false;
    }
    g_classReg = true;
    g_inited = true;
    LogGui(L"UI initialised");
    return true;
}

void Shutdown()
{
    if (!g_inited) return;
    InterlockedExchange(&g_workerStop, 1);
    if (g_jobEvent) SetEvent(g_jobEvent);
    if (g_worker) {
        WaitForSingleObject(g_worker, 4000);
        CloseHandle(g_worker);
        g_worker = nullptr;
    }
    if (g_jobEvent) { CloseHandle(g_jobEvent); g_jobEvent = nullptr; }

    if (g_hwnd) {
        DestroyWindow(g_hwnd);
        g_hwnd = nullptr;
    }
    ReleaseItems();
    DiscardDeviceResources();

    if (g_jobLockInit) {
        EnterCriticalSection(&g_jobLock);
        g_jobs.clear();
        LeaveCriticalSection(&g_jobLock);
        DeleteCriticalSection(&g_jobLock);
        g_jobLockInit = false;
    }

    IDWriteTextFormat **fmts[] = {
        &g_fTitle, &g_fSub, &g_fLabel, &g_fCard, &g_fMeta, &g_fPrev,
        &g_fPath, &g_fBtn, &g_fBadge, &g_fIcon, &g_fIconSm, &g_fIconBig,
        &g_fEmpty
    };
    for (auto **p : fmts) if (*p) { (*p)->Release(); *p = nullptr; }

    if (g_dwrite) { g_dwrite->Release(); g_dwrite = nullptr; }
    if (g_d2d) { g_d2d->Release(); g_d2d = nullptr; }
    if (g_classReg) { UnregisterClassW(GUI_CLASS, g_inst); g_classReg = false; }
    g_inited = false;
}

void SetState(const wchar_t *currentVideo, int mode, int paused,
              int autostart, const wchar_t *libraryDir)
{
    g_current = currentVideo ? currentVideo : L"";
    g_mode = (mode >= 0 && mode <= 2) ? mode : 0;
    g_paused = paused ? 1 : 0;
    g_autostart = autostart ? 1 : 0;

    std::wstring lib = libraryDir ? libraryDir : L"";
    bool libChanged = !lib.empty() && !SamePath(lib, g_libraryDir);
    if (libChanged) g_libraryDir = lib;

    if (g_hwnd) {
        if (libChanged) {
            ScanLibrary();
        } else {
            // Keep the "active" badge and current item in sync.
            if (IndexOfPath(g_current) >= 0 && g_selected < 0)
                g_selected = IndexOfPath(g_current);
            InvalidateRect(g_hwnd, nullptr, FALSE);
        }
    } else if (!g_inited) {
        g_libraryDir = lib;
    } else {
        g_libraryDir = lib;
    }
}

void Show()
{
    if (!g_inited) return;

    if (!g_hwnd) {
        RECT wa;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        int w = 1120, h = 720;
        int x = wa.left + ((wa.right - wa.left) - w) / 2;
        int y = wa.top + ((wa.bottom - wa.top) - h) / 2;
        g_hwnd = CreateWindowExW(WS_EX_APPWINDOW, GUI_CLASS, L"Live Wallpaper",
                                 WS_OVERLAPPEDWINDOW, x, y, w, h,
                                 nullptr, nullptr, g_inst, nullptr);
        if (!g_hwnd) {
            LogGui(L"CreateWindow failed %lu", GetLastError());
            return;
        }
        BOOL dark = TRUE;
        DwmSetWindowAttribute(g_hwnd, 20, &dark, sizeof(dark));
        DwmSetWindowAttribute(g_hwnd, 19, &dark, sizeof(dark));
        ScanLibrary();
    }

    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
    SetFocus(g_hwnd);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

} // namespace lwui
