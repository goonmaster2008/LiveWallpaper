// LiveWallpaper - desktop video wallpaper engine
// Target: Windows 10 Enterprise LTSC 2019 (build 17763, x64)
// Rendering: Media Foundation Source Reader decodes to RGB32, frames are
//            blitted with GDI. The EVR is deliberately not used: on this
//            system EVR/MFPlay presents a black surface even in a plain
//            top-level window, so a software frame pump is the reliable path.
// Placement: top-level popup inserted directly below the desktop icon host.
//
// Architecture:
//   g_ctrl     - invisible, top-level controller: tray, timer, all messages.
//                It is never reparented, so it survives Explorer restarts.
//   g_videoWnd - top-level popup that sits directly behind the icon host.
//                Explorer may destroy the desktop layers; the timer recreates
//                and reasserts the window and reloads the video automatically.
//   decoder    - worker thread reading samples from IMFSourceReader; the UI
//                thread paints the newest frame in WM_PAINT.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <mfapi.h>
#include <mfplay.h>
#include <mfreadwrite.h>
#include <evr.h>
#include <propidl.h>
#include <cstdio>
#include <cstdarg>
#include <cwchar>
#include <cstring>
#include <string>
#include <vector>

#include "gui.h"

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
static const wchar_t *CTRL_CLASS  = L"LiveWallpaperEngineControl";
static const wchar_t *VIDEO_CLASS = L"LiveWallpaperEngineVideo";
static const wchar_t *MUTEX_NAME  = L"LiveWallpaperEngine_SingleInstance_v1";

static const UINT WM_TRAY      = WM_APP + 1;
static const UINT WM_LOOP      = WM_APP + 2;
static const UINT WM_VIDEOSIZE = WM_APP + 3;
static const UINT WM_PLAYERROR = WM_APP + 4;
static const UINT WM_SETFILE   = WM_APP + 5;

static const UINT IDM_SELECT   = 100;
static const UINT IDM_PAUSE    = 101;
static const UINT IDM_RELOAD   = 102;
static const UINT IDM_EDITINI  = 103;
static const UINT IDM_EXIT     = 104;
static const UINT IDM_SETTINGS = 105;

enum FitMode { FIT_LETTERBOX = 0, FIT_FILL = 1, FIT_STRETCH = 2 };

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
static HWND   g_ctrl       = nullptr;
static HWND   g_videoWnd   = nullptr;
static HWND   g_parent     = nullptr;

// Software frame pump: IMFSourceReader -> RGB32 -> GDI blit.
static IMFSourceReader *g_reader       = nullptr;
static HANDLE  g_decodeThread         = nullptr;
static HANDLE  g_stopEvent            = nullptr;
static volatile LONG g_stopRequest    = 0;
static CRITICAL_SECTION g_frameLock;
static bool    g_frameLockInit        = false;
static std::vector<BYTE> g_frame;      // top-down 32-bit BGRA
static int     g_frameW               = 0;
static int     g_frameH               = 0;
static bool    g_haveFrame            = false;

static bool   g_loop      = true;
static bool   g_muted     = true;
static bool   g_paused    = false;
static float  g_volume    = 1.0f;
static int    g_mode      = FIT_LETTERBOX;
static int    g_vw        = 0;
static int    g_vh        = 0;
static std::wstring g_video;
static std::wstring g_library;
static std::wstring g_iniPath;
static std::wstring g_logPath;
static std::wstring g_handoffPath;
static std::wstring g_exeDir;

// Implemented after the playback code; used from LoadVideo as well.
static void SyncUi();

// MinGW does not ship mftranscode.h, so define the few GUIDs we need here.
static const GUID GUID_MF_TRANSCODE_CONTAINERTYPE = {
    0x150ff23f, 0x4abc, 0x478b, {0xac,0x4f,0xe1,0x91,0x6f,0xba,0x1c,0xca}};
static const GUID GUID_MFTranscodeContainerType_MPEG4 = {
    0xdc6cd05d, 0xb9d0, 0x40ef, {0xbd,0x35,0xfa,0x62,0x2c,0x1a,0xb2,0x8a}};
static const GUID GUID_MF_SINK_WRITER_DISABLE_THROTTLING = {
    0x08b845d8, 0x2b74, 0x4afe, {0x9d,0x53,0xbe,0x16,0xd2,0xd5,0xae,0x4f}};

// ---------------------------------------------------------------------------
// Logging  (%ls for wide strings - MinGW's fwprintf treats %s as char*)
// ---------------------------------------------------------------------------
static void Log(const wchar_t *fmt, ...)
{
    if (g_logPath.empty()) return;
    FILE *f = _wfopen(g_logPath.c_str(), L"a");
    if (!f) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fwprintf(f, L"[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond,
             st.wMilliseconds);
    va_list ap; va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fwprintf(f, L"\n");
    fclose(f);
}


// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------
static std::wstring DirName(const std::wstring &path)
{
    size_t p = path.find_last_of(L"\\/");
    return (p == std::wstring::npos) ? std::wstring() : path.substr(0, p);
}

static void WriteConfig()
{
    WritePrivateProfileStringW(L"wallpaper", L"video", g_video.c_str(),
                               g_iniPath.c_str());
    WritePrivateProfileStringW(L"wallpaper", L"mode",
        (g_mode == FIT_FILL) ? L"fill" :
        (g_mode == FIT_STRETCH) ? L"stretch" : L"fit", g_iniPath.c_str());
    wchar_t buf[32];
    swprintf(buf, 32, L"%d", g_muted ? 1 : 0);
    WritePrivateProfileStringW(L"wallpaper", L"mute", buf, g_iniPath.c_str());
    swprintf(buf, 32, L"%d", (int)(g_volume * 100.0f + 0.5f));
    WritePrivateProfileStringW(L"wallpaper", L"volume", buf, g_iniPath.c_str());
    swprintf(buf, 32, L"%d", g_loop ? 1 : 0);
    WritePrivateProfileStringW(L"wallpaper", L"loop", buf, g_iniPath.c_str());
    WritePrivateProfileStringW(L"wallpaper", L"library", g_library.c_str(),
                               g_iniPath.c_str());
}

static void ReadConfig()
{
    wchar_t buf[MAX_PATH * 2];
    GetPrivateProfileStringW(L"wallpaper", L"video", L"", buf,
                             ARRAYSIZE(buf), g_iniPath.c_str());
    g_video = buf;

    GetPrivateProfileStringW(L"wallpaper", L"mode", L"fit", buf,
                             ARRAYSIZE(buf), g_iniPath.c_str());
    if (_wcsicmp(buf, L"fill") == 0)         g_mode = FIT_FILL;
    else if (_wcsicmp(buf, L"stretch") == 0) g_mode = FIT_STRETCH;
    else                                     g_mode = FIT_LETTERBOX;

    int v = GetPrivateProfileIntW(L"wallpaper", L"mute", 1, g_iniPath.c_str());
    g_muted = (v != 0);
    v = GetPrivateProfileIntW(L"wallpaper", L"volume", 100, g_iniPath.c_str());
    g_volume = (float)(v < 0 ? 0 : (v > 100 ? 100 : v)) / 100.0f;
    v = GetPrivateProfileIntW(L"wallpaper", L"loop", 1, g_iniPath.c_str());
    g_loop = (v != 0);

    GetPrivateProfileStringW(L"wallpaper", L"library", L"", buf,
                             ARRAYSIZE(buf), g_iniPath.c_str());
    g_library = buf;
}

// ---------------------------------------------------------------------------
// Desktop embedding
// ---------------------------------------------------------------------------
static bool IsClass(HWND h, const wchar_t *cls)
{
    wchar_t name[64];
    int n = GetClassNameW(h, name, ARRAYSIZE(name));
    return n > 0 && _wcsicmp(name, cls) == 0;
}

// The desktop on build 17763 has two relevant layers:
//   icon host WorkerW  - contains SHELLDLL_DefView (desktop icons)
//   background WorkerW - full-screen sibling directly below the icon host
// The video becomes a child of the background WorkerW. That layer is composed
// above the static wallpaper but below the icons, which is exactly what a live
// wallpaper needs. (EVR could not present into it; GDI painting can.)
static HWND FindDesktopWorkerW()
{
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return nullptr;

    struct Ctx { HWND progman; HWND background; } ctx = {progman, nullptr};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        Ctx *c = (Ctx *)lp;
        if (!IsClass(h, L"WorkerW")) return TRUE;
        if (FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr)
            return TRUE;                      // the icon host, not our layer
        if (GetParent(h) != c->progman &&
            GetAncestor(h, GA_PARENT) != c->progman) return TRUE;

        RECT r;
        if (!IsWindowVisible(h) || !GetWindowRect(h, &r)) return TRUE;
        if ((r.right - r.left) < GetSystemMetrics(SM_CXSCREEN) ||
            (r.bottom - r.top) < GetSystemMetrics(SM_CYSCREEN)) return TRUE;

        c->background = h;
        return FALSE;
    }, (LPARAM)&ctx);

    return ctx.background;
}

// Blit the newest decoded frame (top-down 32-bit BGRA) into the window.
static void PaintVideo(HDC hdc, int cx, int cy)
{
    bool have = false;
    if (g_frameLockInit) EnterCriticalSection(&g_frameLock);
    if (g_haveFrame && g_frameW > 0 && g_frameH > 0 && !g_frame.empty())
        have = true;

    if (have) {
        BITMAPINFO bmi; ZeroMemory(&bmi, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = g_frameW;
        bmi.bmiHeader.biHeight = -g_frameH;   // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(hdc, COLORONCOLOR);
        if (cx == g_frameW && cy == g_frameH) {
            SetDIBitsToDevice(hdc, 0, 0, cx, cy, 0, 0, 0, g_frameH,
                              &g_frame[0], &bmi, DIB_RGB_COLORS);
        } else {
            StretchDIBits(hdc, 0, 0, cx, cy, 0, 0, g_frameW, g_frameH,
                          &g_frame[0], &bmi, DIB_RGB_COLORS, SRCCOPY);
        }
    } else {
        RECT r = {0, 0, cx, cy};
        FillRect(hdc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
    }

    if (g_frameLockInit) LeaveCriticalSection(&g_frameLock);
}

static LRESULT CALLBACK VideoWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;   // WM_PAINT paints everything

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        PaintVideo(hdc, r.right - r.left, r.bottom - r.top);
        EndPaint(h, &ps);
        return 0;
    }

    case WM_SIZE:
        InvalidateRect(h, nullptr, FALSE);
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void ApplyGeometry();

static void EnsureVideoWindow(HINSTANCE hInst)
{
    if (IsWindow(g_videoWnd)) return;

    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc; ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc = VideoWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = VIDEO_CLASS;
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        RegisterClassW(&wc);
        registered = true;
    }

    int sx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int sy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    g_videoWnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        VIDEO_CLASS, L"Live Wallpaper Video",
        WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        sx, sy, sw, sh, nullptr, nullptr, hInst, nullptr);
    Log(L"Video window created: %p", g_videoWnd);
    g_parent = nullptr;
    ApplyGeometry();
}

static void EmbedInDesktop(HINSTANCE hInst)
{
    EnsureVideoWindow(hInst);
    if (!IsWindow(g_videoWnd)) return;

    HWND host = FindDesktopWorkerW();
    if (!host) { Log(L"Place failed: no background WorkerW"); return; }

    HWND current = GetAncestor(g_videoWnd, GA_PARENT);
    if (current != host) {
        SetParent(g_videoWnd, host);
        Log(L"Desktop host: background WorkerW %p (was %p)", host, current);
    }

    // A real child window is clipped by the WorkerW and painted below the
    // icons. SetParent alone leaves the window as an owned popup, so the
    // style has to be rewritten afterwards.
    LONG_PTR style = GetWindowLongPtrW(g_videoWnd, GWL_STYLE);
    LONG_PTR want = (style & ~(LONG_PTR)WS_POPUP) | WS_CHILD | WS_VISIBLE;
    if (want != style) {
        SetWindowLongPtrW(g_videoWnd, GWL_STYLE, want);
        SetWindowPos(g_videoWnd, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    g_parent = host;
    ShowWindow(g_videoWnd, SW_SHOW);
    ApplyGeometry();
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------
static void ApplyGeometry()
{
    if (!IsWindow(g_videoWnd)) return;

    // As a child of the background WorkerW, coordinates are parent-client.
    int sx = 0, sy = 0;
    int sw = 0, sh = 0;
    HWND parent = GetAncestor(g_videoWnd, GA_PARENT);
    RECT cr;
    if (parent && parent != GetDesktopWindow() && IsWindow(parent) &&
        GetClientRect(parent, &cr) && cr.right > 0 && cr.bottom > 0) {
        sw = cr.right;
        sh = cr.bottom;
    } else {
        sx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        sy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (sw <= 0 || sh <= 0) {
            sw = GetSystemMetrics(SM_CXSCREEN);
            sh = GetSystemMetrics(SM_CYSCREEN);
        }
    }

    int vw = g_vw > 0 ? g_vw : sw;
    int vh = g_vh > 0 ? g_vh : sh;
    int x, y, w, h;

    if (g_mode == FIT_STRETCH) {
        x = sx; y = sy; w = sw; h = sh;
    } else {
        double scale = (g_mode == FIT_FILL)
            ? ((double)sw / vw > (double)sh / vh ? (double)sw / vw : (double)sh / vh)
            : ((double)sw / vw < (double)sh / vh ? (double)sw / vw : (double)sh / vh);
        w = (int)(vw * scale + 0.5);
        h = (int)(vh * scale + 0.5);
        x = sx + (sw - w) / 2;
        y = sy + (sh - h) / 2;
    }
    // Keep the child at the top of its parent's child z-order.
    SetWindowPos(g_videoWnd, HWND_TOP, x, y, w, h,
                 SWP_NOACTIVATE);
}

// ---------------------------------------------------------------------------
// Video-only MP4 workaround
// MFPlay on build 17763 fails with MF_E_INVALIDTYPE on MP4 files that have a
// video stream but no audio stream. We remux those once into a cached MP4 with
// a silent AAC track (video is stream-copied, so no quality loss).
// ---------------------------------------------------------------------------
static bool FileHasAudio(const std::wstring &path)
{
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return true;                     // let MFPlay report the real error
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return true; }
    long size = ftell(f);
    if (size < 0 || size > 128L * 1024 * 1024) { fclose(f); return true; }
    rewind(f);
    std::string data((size_t)size, '\0');
    size_t n = fread(&data[0], 1, (size_t)size, f);
    fclose(f);
    data.resize(n);
    return data.find("mp4a") != std::string::npos ||
           data.find("soun") != std::string::npos;
}

static std::wstring CachePathFor(const std::wstring &path)
{
    unsigned long long h = 1469598103934665603ULL; // FNV-1a offset basis
    for (wchar_t c : path) {
        h ^= (unsigned short)c;
        h *= 1099511628211ULL;
    }
    wchar_t name[64];
    swprintf(name, 64, L"wallpaper_%016llx.mp4", h);
    std::wstring dir = g_exeDir + L"\\cache";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\" + name;
}

// 1024 stereo 16-bit samples @ 48 kHz = one AAC frame.
static const DWORD SILENCE_BYTES = 1024 * 2 * 2;
static const LONGLONG SILENCE_STEP_100NS =
    (LONGLONG)1024 * 10000000 / 48000;  // 213333 (21.33 ms)

static bool WriteSilence(IMFSinkWriter *writer, DWORD stream,
                         LONGLONG startTime, LONGLONG duration)
{
    IMFSample *sample = nullptr;
    IMFMediaBuffer *buffer = nullptr;
    BYTE *data = nullptr;
    if (FAILED(MFCreateSample(&sample))) return false;
    if (FAILED(MFCreateMemoryBuffer(SILENCE_BYTES, &buffer))) {
        sample->Release(); return false;
    }
    if (FAILED(buffer->Lock(&data, nullptr, nullptr))) {
        buffer->Release(); sample->Release(); return false;
    }
    memset(data, 0, SILENCE_BYTES);
    buffer->Unlock();
    buffer->SetCurrentLength(SILENCE_BYTES);
    if (FAILED(sample->AddBuffer(buffer))) {
        buffer->Release(); sample->Release(); return false;
    }
    sample->SetSampleTime(startTime);
    sample->SetSampleDuration(duration);
    HRESULT hr = writer->WriteSample(stream, sample);
    if (FAILED(hr)) Log(L"WriteSilence: WriteSample hr=0x%08X", hr);
    sample->Release();       // releases the buffer too
    buffer->Release();
    return SUCCEEDED(hr);
}

// Some MP4 sources return 0 for MF_PD_DURATION. Derive the timeline from the
// actual video samples instead (this is a read-only pass over the source).
static LONGLONG GetVideoDuration(const std::wstring &path)
{
    IMFSourceReader *reader = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader);
    if (FAILED(hr)) {
        Log(L"Duration probe: open failed hr=0x%08X", hr);
        return 0;
    }

    LONGLONG reported = 0;
    PROPVARIANT pv; PropVariantInit(&pv);
    if (SUCCEEDED(reader->GetPresentationAttribute(
            MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_I8) reported = pv.hVal.QuadPart;
        PropVariantClear(&pv);
    }

    LONGLONG derived = 0, prevTs = 0;
    bool have = false;
    for (;;) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = nullptr;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                0, &idx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            Log(L"Duration probe: ReadSample hr=0x%08X", hr);
            break;
        }
        if (sample) {
            LONGLONG sd = 0;
            sample->GetSampleDuration(&sd);
            if (sd <= 0) sd = have ? (ts - prevTs) : 333333;
            if (sd <= 0) sd = 333333;
            if (!have || ts + sd > derived) derived = ts + sd;
            prevTs = ts;
            have = true;
            sample->Release();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    reader->Release();

    LONGLONG duration = reported > derived ? reported : derived;
    Log(L"Duration probe: reported=%lld derived=%lld -> %lld",
        reported, derived, duration);
    return duration;
}

static bool AddSilentAudio(const std::wstring &in, const std::wstring &out)
{
#define TRY(expr) do { hr = (expr); if (FAILED(hr)) { \
        Log(L"remux failed at line %d hr=0x%08X", __LINE__, hr); goto done; } } while (0)

    IMFSourceReader *reader = nullptr;
    IMFSinkWriter *writer = nullptr;
    IMFMediaType *videoType = nullptr, *audioType = nullptr, *pcmType = nullptr;
    IMFAttributes *attrs = nullptr;
    DWORD vstream = 0, astream = 0;
    HRESULT hr = S_OK;
    bool ok = false;
    LONGLONG audioTime = 0, lastVideoEnd = 0, target = 0;

    const LONGLONG duration = GetVideoDuration(in);

    TRY(MFCreateAttributes(&attrs, 2));
    TRY(attrs->SetGUID(GUID_MF_TRANSCODE_CONTAINERTYPE,
                       GUID_MFTranscodeContainerType_MPEG4));
    TRY(attrs->SetUINT32(GUID_MF_SINK_WRITER_DISABLE_THROTTLING, TRUE));

    TRY(MFCreateSourceReaderFromURL(in.c_str(), nullptr, &reader));
    TRY(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &videoType));
    TRY(MFCreateSinkWriterFromURL(out.c_str(), nullptr, attrs, &writer));
    TRY(writer->AddStream(videoType, &vstream));

    // AAC-LC, 48 kHz, stereo. The USER_DATA blob is the HEAACWAVEINFO tail
    // followed by AudioSpecificConfig() for AAC-LC / 48 kHz / 2 channels
    // (0x11 0x90). Without it the MP4 sink rejects WriteSample.
    static const BYTE aacUserData[] = {
        0x00, 0x00, 0x29, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x11, 0x90
    };
    TRY(MFCreateMediaType(&audioType));
    TRY(audioType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
    TRY(audioType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC));
    TRY(audioType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2));
    TRY(audioType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000));
    TRY(audioType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
    TRY(audioType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000));
    TRY(audioType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0));
    TRY(audioType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29));
    TRY(audioType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 1));
    TRY(audioType->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
    TRY(audioType->SetBlob(MF_MT_USER_DATA, aacUserData, sizeof(aacUserData)));
    TRY(writer->AddStream(audioType, &astream));

    TRY(MFCreateMediaType(&pcmType));
    TRY(pcmType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
    TRY(pcmType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM));
    TRY(pcmType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2));
    TRY(pcmType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000));
    TRY(pcmType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
    TRY(pcmType->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
    TRY(writer->SetInputMediaType(astream, pcmType, nullptr));

    TRY(writer->BeginWriting());

    // Always emit one frame so the output has a valid audio stream even for
    // very short videos. Then write enough frames to cover each video frame.
    if (!WriteSilence(writer, astream, audioTime, SILENCE_STEP_100NS)) {
        Log(L"remux: initial WriteSilence failed"); goto done;
    }
    audioTime += SILENCE_STEP_100NS;

    for (;;) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = nullptr;
        TRY(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                               0, &idx, &flags, &ts, &sample));
        if (sample) {
            LONGLONG sd = 0;
            sample->GetSampleDuration(&sd);
            if (sd <= 0) sd = 333333;
            if (ts + sd > lastVideoEnd) lastVideoEnd = ts + sd;

            // Advance in whole AAC frames; a slight overrun is harmless.
            while (audioTime <= ts) {
                if (!WriteSilence(writer, astream, audioTime, SILENCE_STEP_100NS)) {
                    Log(L"remux: WriteSilence failed");
                    sample->Release(); goto done;
                }
                audioTime += SILENCE_STEP_100NS;
            }
            TRY(writer->WriteSample(vstream, sample));
            sample->Release();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }

    target = duration > 0 ? duration : lastVideoEnd;
    while (audioTime < target) {
        if (!WriteSilence(writer, astream, audioTime, SILENCE_STEP_100NS)) {
            Log(L"remux: final WriteSilence failed"); goto done;
        }
        audioTime += SILENCE_STEP_100NS;
    }

    hr = writer->Finalize();
    ok = SUCCEEDED(hr);
    Log(L"Remux complete: %ls audio_end=%lld target=%lld hr=0x%08X",
        out.c_str(), audioTime, target, hr);

done:
    if (attrs) attrs->Release();
    if (videoType) videoType->Release();
    if (audioType) audioType->Release();
    if (pcmType) pcmType->Release();
    if (writer) writer->Release();
    if (reader) reader->Release();
    if (!ok) DeleteFileW(out.c_str());
    return ok;
#undef TRY
}

static std::wstring MakePlayable(const std::wstring &path)
{
    if (path.empty() || FileHasAudio(path)) return path;
    std::wstring cache = CachePathFor(path);
    if (GetFileAttributesW(cache.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log(L"Video has no audio track - remuxing to '%ls'", cache.c_str());
        if (!AddSilentAudio(path, cache)) return path;
    }
    return cache;
}

// ---------------------------------------------------------------------------
// Playback - software frame pump
//
// EVR/MFPlay presents a black surface on this system (verified in a plain
// top-level test window), so we decode with IMFSourceReader into RGB32 and
// paint the frames ourselves with StretchDIBits.
// ---------------------------------------------------------------------------
static int    g_srcW    = 0;      // decoded frame size
static int    g_srcH    = 0;
static int    g_srcStride = 0;    // bytes, may be negative (bottom-up)
static std::wstring g_pendingPath;

static bool OpenReader(const std::wstring &path)
{
    IMFAttributes *attrs = nullptr;
    HRESULT hr = MFCreateAttributes(&attrs, 2);
    if (SUCCEEDED(hr))
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    hr = MFCreateSourceReaderFromURL(path.c_str(), attrs, &g_reader);
    if (attrs) attrs->Release();
    if (FAILED(hr)) { Log(L"Reader open failed hr=0x%08X", hr); return false; }

    g_reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = g_reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) { Log(L"Stream selection failed hr=0x%08X", hr); return false; }

    IMFMediaType *native = nullptr;
    UINT32 nw = 0, nh = 0;
    hr = g_reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native);
    if (SUCCEEDED(hr)) {
        UINT64 size = 0;
        if (SUCCEEDED(native->GetUINT64(MF_MT_FRAME_SIZE, &size))) {
            nw = (UINT32)(size >> 32);
            nh = (UINT32)(size & 0xFFFFFFFF);
        }
        native->Release();
    }
    Log(L"Native video %ux%u", nw, nh);
    if (!nw || !nh) { Log(L"Source has no video stream"); return false; }

    IMFMediaType *out = nullptr;
    hr = MFCreateMediaType(&out);
    if (FAILED(hr)) return false;
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    out->SetUINT64(MF_MT_FRAME_SIZE, ((UINT64)nw << 32) | nh);
    out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = g_reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                       nullptr, out);
    out->Release();
    if (FAILED(hr)) { Log(L"RGB32 output rejected hr=0x%08X", hr); return false; }

    IMFMediaType *cur = nullptr;
    hr = g_reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
    if (FAILED(hr)) { Log(L"Current type failed hr=0x%08X", hr); return false; }

    UINT64 size = 0;
    cur->GetUINT64(MF_MT_FRAME_SIZE, &size);
    g_srcW = (int)(size >> 32);
    g_srcH = (int)(size & 0xFFFFFFFF);

    UINT32 stride = 0;
    if (FAILED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)))
        stride = (UINT32)(g_srcW * 4);
    g_srcStride = (int)stride;
    cur->Release();

    if (g_srcStride == 0) g_srcStride = g_srcW * 4;
    if (g_srcStride < 0 && -g_srcStride < g_srcW * 4) g_srcStride = -g_srcStride;
    Log(L"Decoding RGB32 %dx%d stride=%d", g_srcW, g_srcH, g_srcStride);
    if (g_srcW <= 0 || g_srcH <= 0) return false;

    if (g_ctrl) PostMessageW(g_ctrl, WM_VIDEOSIZE, (WPARAM)g_srcW, (LPARAM)g_srcH);
    return true;
}

static void PublishFrame(IMFSample *sample)
{
    IMFMediaBuffer *buf = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) {
        Log(L"ConvertToContiguousBuffer failed");
        return;
    }

    BYTE *data = nullptr; DWORD len = 0;
    if (FAILED(buf->Lock(&data, nullptr, &len))) { buf->Release(); return; }

    const int w = g_srcW, h = g_srcH;
    const int stride = g_srcStride;
    const int rowBytes = w * 4;
    const size_t need = (size_t)(stride < 0 ? -stride : stride) * (size_t)(h - 1) + rowBytes;
    if (w > 0 && h > 0 && data && len >= need) {
        EnterCriticalSection(&g_frameLock);
        if (g_frameW != w || g_frameH != h) {
            g_frameW = w;
            g_frameH = h;
            g_frame.resize((size_t)w * h * 4);
        }
        const bool bottomUp = (stride < 0);
        const int step = bottomUp ? -stride : stride;
        const BYTE *src = data + (bottomUp ? (ptrdiff_t)(h - 1) * step : 0);
        BYTE *dst = &g_frame[0];
        for (int y = 0; y < h; y++) {
            memcpy(dst + (size_t)y * rowBytes, src, rowBytes);
            src += bottomUp ? -step : step;
        }
        g_haveFrame = true;
        LeaveCriticalSection(&g_frameLock);
    } else {
        Log(L"Unexpected frame buffer len=%lu (want %d)", len, rowBytes * h);
    }

    buf->Unlock();
    buf->Release();
}

static DWORD WINAPI DecodeThreadProc(LPVOID)
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    if (!OpenReader(g_pendingPath)) {
        Log(L"Decoder thread: cannot open '%ls'", g_pendingPath.c_str());
        if (g_reader) { g_reader->Release(); g_reader = nullptr; }
        return 1;
    }
    Log(L"Decoder started for '%ls'", g_pendingPath.c_str());

    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    bool baseSet = false;
    LONGLONG baseTs = 0;

    for (;;) {
        if (InterlockedCompareExchange(&g_stopRequest, 1, 1) == 1) break;

        if (g_paused) {
            baseSet = false;
            Sleep(50);
            continue;
        }

        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = nullptr;
        hr = g_reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                  &idx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            Log(L"ReadSample failed hr=0x%08X", hr);
            break;
        }

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (sample) { sample->Release(); sample = nullptr; }
            if (!g_loop) { Sleep(100); baseSet = false; continue; }
            PROPVARIANT pv; PropVariantInit(&pv);
            pv.vt = VT_I8; pv.hVal.QuadPart = 0;
            HRESULT seek = g_reader->SetCurrentPosition(GUID_NULL, pv);
            Log(L"Loop restart hr=0x%08X", seek);
            baseSet = false;
            if (FAILED(seek)) break;
            continue;
        }

        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            Log(L"Source type changed");
        }

        if (!sample) continue;

        // Pace playback against the sample timestamps.
        LONGLONG waitHns = 0;
        if (!baseSet) {
            QueryPerformanceCounter(&start);
            baseTs = ts;
            baseSet = true;
        } else {
            QueryPerformanceCounter(&now);
            LONGLONG elapsed = (now.QuadPart - start.QuadPart) * 10000000LL / freq.QuadPart;
            LONGLONG due = ts - baseTs;
            if (due > elapsed) waitHns = due - elapsed;
        }
        while (waitHns > 0 && !g_stopRequest) {
            LONGLONG slice = waitHns > 200000LL ? 200000LL : waitHns; // max 20 ms
            Sleep((DWORD)(slice / 10000));
            waitHns -= slice;
        }

        PublishFrame(sample);
        sample->Release();
        if (IsWindow(g_videoWnd)) InvalidateRect(g_videoWnd, nullptr, FALSE);
    }

    if (g_reader) { g_reader->Release(); g_reader = nullptr; }
    Log(L"Decoder thread stopped");
    CoUninitialize();
    return 0;
}

static void StopDecoder()
{
    if (g_decodeThread) {
        InterlockedExchange(&g_stopRequest, 1);
        if (g_stopEvent) SetEvent(g_stopEvent);
        WaitForSingleObject(g_decodeThread, 5000);
        CloseHandle(g_decodeThread);
        g_decodeThread = nullptr;
    }
    InterlockedExchange(&g_stopRequest, 0);
    if (g_stopEvent) { CloseHandle(g_stopEvent); g_stopEvent = nullptr; }
    if (g_reader) { g_reader->Release(); g_reader = nullptr; }
}

static void LoadVideo(const std::wstring &path)
{
    g_video = path;
    g_vw = g_vh = 0;
    ApplyGeometry();

    StopDecoder();
    if (g_frameLockInit) {
        EnterCriticalSection(&g_frameLock);
        g_haveFrame = false;
        g_frameW = g_frameH = 0;
        LeaveCriticalSection(&g_frameLock);
    }

    if (path.empty()) return;

    EnsureVideoWindow((HINSTANCE)GetWindowLongPtrW(g_ctrl, GWLP_HINSTANCE));
    if (!IsWindow(g_videoWnd)) return;

    if (!g_frameLockInit) {
        InitializeCriticalSection(&g_frameLock);
        g_frameLockInit = true;
    }

    g_pendingPath = MakePlayable(path);
    Log(L"Playable path: '%ls'", g_pendingPath.c_str());

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_paused = false;
    WriteConfig();

    g_decodeThread = CreateThread(nullptr, 0, DecodeThreadProc, nullptr, 0, nullptr);
    Log(L"LoadVideo '%ls' thread=%p", path.c_str(), g_decodeThread);
    SyncUi();
}

// ---------------------------------------------------------------------------
// GUI integration (Direct2D settings window)
// ---------------------------------------------------------------------------
static std::wstring ExePath()
{
    wchar_t exe[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    return exe;
}

static bool AutostartEnabled()
{
    wchar_t buf[1024] = {0};
    DWORD n = sizeof(buf);
    LSTATUS st = RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        L"LiveWallpaper", RRF_RT_REG_SZ, nullptr, buf, &n);
    return st == ERROR_SUCCESS && buf[0] != 0;
}

static void SetAutostartEnabled(bool on)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    if (on) {
        std::wstring cmd = L"\"" + ExePath() + L"\"";
        RegSetValueExW(key, L"LiveWallpaper", 0, REG_SZ,
                       (const BYTE *)cmd.c_str(),
                       (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        Log(L"Autostart enabled");
    } else {
        RegDeleteValueW(key, L"LiveWallpaper");
        Log(L"Autostart disabled");
    }
    RegCloseKey(key);
}

static void SyncUi()
{
    lwui::SetState(g_video.c_str(), g_mode, g_paused ? 1 : 0,
                   AutostartEnabled() ? 1 : 0, g_library.c_str());
}

static void UiApplyVideo(const wchar_t *path)
{
    if (path && *path) LoadVideo(path);
}

static void UiSetMode(int mode)
{
    if (mode < FIT_LETTERBOX || mode > FIT_STRETCH) return;
    g_mode = mode;
    WriteConfig();
    ApplyGeometry();
    if (IsWindow(g_videoWnd)) InvalidateRect(g_videoWnd, nullptr, FALSE);
    SyncUi();
}

static void UiSetPaused(int paused)
{
    g_paused = (paused != 0);
    SyncUi();
}

static void UiSetAutostart(int on)
{
    SetAutostartEnabled(on != 0);
    SyncUi();
}

static void UiSetLibrary(const wchar_t *dir)
{
    if (!dir || !*dir) return;
    g_library = dir;
    WriteConfig();
    SyncUi();
}

static void UiExit()
{
    if (g_ctrl) PostMessageW(g_ctrl, WM_CLOSE, 0, 0);
}

static const wchar_t *UiExeDir()
{
    return g_exeDir.c_str();
}

// ---------------------------------------------------------------------------
// Tray menu
// ---------------------------------------------------------------------------
static void ShowTrayMenu()
{
    POINT pt; GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"Einstellungen…");
    AppendMenuW(menu, MF_STRING, IDM_SELECT, L"Video wählen…");
    AppendMenuW(menu, MF_STRING, IDM_PAUSE, g_paused ? L"Fortsetzen" : L"Pausieren");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_RELOAD, L"Konfiguration neu laden");
    AppendMenuW(menu, MF_STRING, IDM_EDITINI, L"config.ini bearbeiten");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Beenden");

    SetForegroundWindow(g_ctrl);
    BOOL cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                              pt.x, pt.y, 0, g_ctrl, nullptr);
    DestroyMenu(menu);
    PostMessageW(g_ctrl, WM_NULL, 0, 0);

    switch (cmd) {
    case IDM_SETTINGS:
        SyncUi();
        lwui::Show();
        break;
    case IDM_SELECT: {
        wchar_t file[MAX_PATH * 4] = {0};
        if (!g_video.empty()) wcsncpy(file, g_video.c_str(), MAX_PATH * 4 - 1);
        OPENFILENAMEW ofn;
        ZeroMemory(&ofn, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_ctrl;
        ofn.lpstrFilter =
            L"Video files (*.mp4;*.mkv;*.avi;*.wmv;*.webm)\0"
            L"*.mp4;*.mkv;*.avi;*.wmv;*.webm\0All files (*.*)\0*.*\0\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH * 4;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
        ofn.lpstrTitle = L"Choose live wallpaper video";
        if (GetOpenFileNameW(&ofn)) LoadVideo(file);
        break;
    }
    case IDM_PAUSE:
        if (g_decodeThread) g_paused = !g_paused;
        SyncUi();
        break;
    case IDM_RELOAD:
        ReadConfig(); ApplyGeometry(); LoadVideo(g_video);
        break;
    case IDM_EDITINI:
        ShellExecuteW(nullptr, L"open", g_iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case IDM_EXIT:
        PostMessageW(g_ctrl, WM_CLOSE, 0, 0);
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Controller window procedure
// ---------------------------------------------------------------------------
static LRESULT CALLBACK CtrlWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static HINSTANCE inst = nullptr;

    switch (msg) {
    case WM_CREATE:
        g_ctrl = h;
        inst = ((CREATESTRUCTW *)lp)->hInstance;
        {
            // Undocumented message: tells explorer to create the WorkerW layers.
            HWND progman = FindWindowW(L"Progman", nullptr);
            if (progman)
                SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);
        }
        EmbedInDesktop(inst);
        SetTimer(h, 1, 2000, nullptr); // detect explorer rebuilding WorkerW
        break;

    case WM_TIMER:
        if (wp == 1) {
            if (!IsWindow(g_videoWnd)) {
                Log(L"Video window vanished - recreating");
                g_videoWnd = nullptr;
                g_parent = nullptr;
                EmbedInDesktop(inst);
                LoadVideo(g_video);
            } else {
                // Explorer may rebuild the desktop layers; re-embed when the
                // parent WorkerW changed or disappeared.
                HWND host = FindDesktopWorkerW();
                if (!host) break;
                if (GetAncestor(g_videoWnd, GA_PARENT) != host) {
                    Log(L"Desktop layers changed - re-embedding");
                    EmbedInDesktop(inst);
                }
            }
        }
        break;

    case WM_VIDEOSIZE:
        g_vw = (int)wp; g_vh = (int)lp;
        ApplyGeometry();
        Log(L"Video size %dx%d", g_vw, g_vh);
        break;

    case WM_LOOP:
        break;

    case WM_PLAYERROR:
        Log(L"Playback event error 0x%08X", (HRESULT)wp);
        break;

    case WM_SETFILE: {
        // Path arrives through a handoff file: pointers cannot be marshalled
        // between processes with SendMessage/PostMessage.
        FILE *f = _wfopen(g_handoffPath.c_str(), L"r");
        if (f) {
            wchar_t buf[MAX_PATH * 4] = {0};
            if (fgetws(buf, ARRAYSIZE(buf), f)) {
                size_t n = wcscspn(buf, L"\r\n");
                buf[n] = 0;
                if (n) LoadVideo(buf);
            }
            fclose(f);
            DeleteFileW(g_handoffPath.c_str());
        }
        break;
    }

    case WM_TRAY:
        if (LOWORD(lp) == WM_RBUTTONUP) {
            ShowTrayMenu();
        } else if (LOWORD(lp) == WM_LBUTTONUP ||
                   LOWORD(lp) == WM_LBUTTONDBLCLK) {
            SyncUi();
            lwui::Show();
        }
        break;

    case WM_DISPLAYCHANGE:
        ApplyGeometry();
        break;

    case WM_CLOSE:
        DestroyWindow(h);
        break;

    case WM_DESTROY: {
        NOTIFYICONDATAW nid; ZeroMemory(&nid, sizeof(nid));
        nid.cbSize = sizeof(nid); nid.hWnd = h; nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        KillTimer(h, 1);
        StopDecoder();
        if (g_frameLockInit) {
            DeleteCriticalSection(&g_frameLock);
            g_frameLockInit = false;
        }
        PostQuitMessage(0);
        break;
    }

    default:
        return DefWindowProcW(h, msg, wp, lp);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_exeDir = DirName(exe);
    g_iniPath = g_exeDir + L"\\config.ini";
    g_logPath = g_exeDir + L"\\LiveWallpaper.log";
    g_handoffPath = g_exeDir + L"\\handoff.txt";

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring argFile;
    bool showSettings = false;
    if (argv && argc > 1) {
        if (_wcsicmp(argv[1], L"--settings") == 0 ||
            _wcsicmp(argv[1], L"/settings") == 0)
            showSettings = true;
        else
            argFile = argv[1];
    }
    if (argv) LocalFree(argv);

    // Single instance: hand the new path to the running instance via a file.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, MUTEX_NAME);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(CTRL_CLASS, nullptr); // controller is top-level
        if (other) {
            if (!argFile.empty()) {
                FILE *f = _wfopen(g_handoffPath.c_str(), L"w");
                if (f) { fwprintf(f, L"%ls\n", argFile.c_str()); fclose(f); }
                PostMessageW(other, WM_SETFILE, 0, 0);
            }
            CloseHandle(mutex);
            return 0;
        }
        // Stale mutex: continue as primary.
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT hr = MFStartup(MF_VERSION);
    Log(L"MFStartup hr=0x%08X", hr);

    ReadConfig();
    if (!argFile.empty()) { g_video = argFile; WriteConfig(); }

    if (g_library.empty()) {
        std::wstring dir = g_video.empty() ? std::wstring() : DirName(g_video);
        if (dir.empty() ||
            GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) {
            wchar_t up[MAX_PATH] = {0};
            if (GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH))
                dir = std::wstring(up) + L"\\Videos";
            if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES)
                dir = g_exeDir + L"\\demo";
        }
        g_library = dir;
    }

    WNDCLASSW wc; ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = CtrlWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = CTRL_CLASS;
    if (!RegisterClassW(&wc)) { Log(L"RegisterClass failed %lu", GetLastError()); return 1; }

    // Invisible controller - never reparented, always a normal top-level window.
    HWND ctrl = CreateWindowExW(0, CTRL_CLASS, L"Live Wallpaper", WS_POPUP,
                                0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!ctrl) { Log(L"CreateWindow failed %lu", GetLastError()); return 1; }

    NOTIFYICONDATAW nid; ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = ctrl;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, ARRAYSIZE(nid.szTip), L"Live Wallpaper - Klick für Einstellungen");
    Shell_NotifyIconW(NIM_ADD, &nid);

    lwui::Host host;
    host.applyVideo = UiApplyVideo;
    host.setMode = UiSetMode;
    host.setPaused = UiSetPaused;
    host.setAutostart = UiSetAutostart;
    host.setLibraryDir = UiSetLibrary;
    host.exitApp = UiExit;
    host.exeDir = UiExeDir;
    if (!lwui::Init(hInst, host)) Log(L"GUI init failed");
    SyncUi();

    if (!g_video.empty()) LoadVideo(g_video);

    if (showSettings || g_video.empty() ||
        GetFileAttributesW(g_video.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log(L"Opening settings window");
        lwui::Show();
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    StopDecoder();
    lwui::Shutdown();
    MFShutdown();
    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return 0;
}
